#include "photocraft/photocraft_panel.h"

#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <utility>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QImage>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QRegularExpression>

#include "canvas/canvas_actions.h"
#include "engine/json.h"
#include "engine/list_map.h"
#include "engine/model_name.h"
#include "engine/paths.h"
#include "open_outside.h"
#include "photocraft/photocraft_json.h"
#include "photocraft/photocraft_theme.h"
#include "workflow/image_inputs.h"
#include "workflow/model_downloads.h"

namespace fugue {

using namespace photocraft;

namespace {

constexpr int kStartGraceMs = 20000; // how long PhotoCraft may take to answer after `launch` has answered
constexpr int kFrameBox = 512;       // the largest side of a kept preview frame
constexpr int kThumbBox = 600;       // the largest side of a kept variation picture: the review view shows the chosen one 274 px wide, twice that on a 2x screen

// A name or a file that is the person's or the companion's, kept in place inside a sentence of another direction (first strong isolate).
QString isolated(const QString &text) { return QString(QChar(0x2068)) + text + QString(QChar(0x2069)); }

// A run's time, "24.8 s", its number and unit never on two lines (owner's screenshot, 2026-12-08: the "s" sat alone under the caption).
QString secondsText(double seconds) {
    return PhotoCraftPanel::tr("%1 s").arg(QString::number(seconds, 'f', 1)).replace(QLatin1Char(' '), QChar(QChar::Nbsp));
}

QString oneLineOf(const QByteArray &text) {
    const QStringList lines = QString::fromUtf8(text).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (qsizetype i = lines.size() - 1; i >= 0; --i)
        if (!lines.at(i).trimmed().isEmpty()) {
            const QString line = lines.at(i).trimmed();
            return line.size() > 300 ? line.left(300) + QChar(0x2026) : line;
        }
    return {};
}

} // namespace

ModelsReadiness readinessOfAction(CanvasActions &actions, const QString &action, const QString &model) {
    ModelsReadiness out;
    for (const QVariant &row : actions.actions()) {
        const QVariantMap map = row.toMap();
        if (map.value(QStringLiteral("id")).toString() != action)
            continue;
        if (actions.downloading()) {
            out.kind = ModelsReadiness::Kind::Downloading;
            out.progress = actions.downloadProgress();
            return out;
        }
        if (map.value(QStringLiteral("broken")).toBool()) {
            out.kind = ModelsReadiness::Kind::Broken;
            out.reason = map.value(QStringLiteral("reason")).toString();
        } else if (map.value(QStringLiteral("packMissing")).toBool()) {
            out.kind = ModelsReadiness::Kind::Broken;
            out.packMissing = true; // the panel words it with the action's name (modelsText)
        } else if (const QVariantMap with = actions.missingWithModel(action, model); with.value(QStringLiteral("missing")).toInt() > 0) {
            // As a command line runs the action: the file chosen, or its own model, and not what the task bar's Advanced popover remembers.
            out.kind = ModelsReadiness::Kind::Missing;
            out.missing = with.value(QStringLiteral("missing")).toInt();
            out.size = with.value(QStringLiteral("size")).toString();
            out.license = actions.licenseWithModel(action, model);
            out.canFetch = !with.value(QStringLiteral("download")).toString().isEmpty();
        } else {
            out.kind = ModelsReadiness::Kind::Ready;
        }
        return out;
    }
    out.kind = ModelsReadiness::Kind::Broken;
    out.reason = QObject::tr("Fugue has no action named %1.").arg(action);
    return out;
}

PhotoCraftPanel::PhotoCraftPanel(QObject *parent) : QObject(parent), m_places(new PhotoCraftPlaces(this)) {
    connect(m_places, &PhotoCraftPlaces::changed, this, &PhotoCraftPanel::changed);
    connect(m_places, &PhotoCraftPlaces::answered, this, [this](bool yes) {
        if (yes)
            generate(); // the yes is in the run's flags
    });
    connect(this, &PhotoCraftPanel::finished, m_places, &PhotoCraftPlaces::refresh);
    connect(this, &PhotoCraftPanel::finished, this, &PhotoCraftPanel::tellPhotoCraft);
    m_doorsRestart.setSingleShot(true);
    m_doorsRestart.setInterval(kDoorsRestartMs);
    connect(&m_doorsRestart, &QTimer::timeout, this, &PhotoCraftPanel::startDoors);
    m_poll.setInterval(1000);
    connect(&m_poll, &QTimer::timeout, this, &PhotoCraftPanel::refresh);
    m_statusLimit.setSingleShot(true);
    connect(&m_statusLimit, &QTimer::timeout, this, [this] {
        if (!m_statusProcess)
            return;
        abortStatus();
        dispatch(Event::ofText(Ev::StatusFailed, tr("PhotoCraft could not be asked: the companion did not answer in %n seconds.", "", kStatusLimitMs / 1000)));
    });
    m_launchLimit.setSingleShot(true);
    connect(&m_launchLimit, &QTimer::timeout, this, [this] {
        if (!m_launchProcess)
            return;
        dropProcess(m_launchProcess);
        dispatch(Event::ofText(Ev::LaunchFailed, tr("PhotoCraft did not start in %n seconds.", "", kLaunchLimitMs / 1000)));
    });
    m_actionsLimit.setSingleShot(true);
    connect(&m_actionsLimit, &QTimer::timeout, this, [this] {
        if (m_actionsProcess)
            actionsFailed(tr("The companion did not answer in %n seconds.", "", kActionsLimitMs / 1000));
    });
    m_cancelLimit.setSingleShot(true);
    m_cancelLimit.setInterval(kCancelLimitMs);
    connect(&m_cancelLimit, &QTimer::timeout, this, [this] {
        if (m_fillProcess && m_fillProcess->processId() > 0)
            ::killpg(pid_t(m_fillProcess->processId()), SIGKILL); // asked to stop and did not
    });
}

PhotoCraftPanel::~PhotoCraftPanel() {
    m_poll.stop();
    m_doorsRestart.stop();
    if (QProcess *doors = std::exchange(m_doorsProcess, nullptr)) {
        doors->disconnect(this);
        doors->closeWriteChannel(); // the end of its input: it takes Fugue's rows out of PhotoCraft and ends
        if (!doors->waitForFinished(3000)) {
            doors->kill();
            doors->waitForFinished(1000);
        }
    }
    if (m_fillProcess) {
        QProcess *fill = m_fillProcess;
        m_fillProcess = nullptr;
        fill->disconnect(this);
        if (fill->state() != QProcess::NotRunning) {
            if (fill->processId() > 0)
                ::killpg(pid_t(fill->processId()), SIGINT); // the way Ctrl+C asks: the fill leaves the document as it was
            if (!fill->waitForFinished(3000)) {
                if (fill->processId() > 0)
                    ::killpg(pid_t(fill->processId()), SIGKILL);
                fill->waitForFinished(1000);
            }
        }
    }
    for (QProcess *process : {m_statusProcess, m_launchProcess, m_actionsProcess, m_settleProcess})
        if (process) {
            process->disconnect(this);
            process->kill();
            process->waitForFinished(1000);
        }
}

void PhotoCraftPanel::setPollInterval(int ms) { m_poll.setInterval(qMax(10, ms)); }

void PhotoCraftPanel::setReadiness(std::function<ModelsReadiness(const QString &, const QString &)> read,
                                   std::function<void(const QString &, const QString &)> fetch) {
    // Not read here: the models of every action are looked for on disk when somebody first looks, and the window may never be shown.
    m_readModels = std::move(read);
    m_fetchModels = std::move(fetch);
}

void PhotoCraftPanel::setHistory(std::function<QStringList(const QString &)> read, std::function<void(const QString &, const QString &)> remember) {
    m_readHistory = std::move(read);
    m_remember = std::move(remember);
}

void PhotoCraftPanel::readModels() {
    const ShownAction *action = selected();
    const QString chosen = action ? chosenModel(*action) : QString();
    m_models = m_readModels && action ? m_readModels(fugueActionOf(*action), chosen) : ModelsReadiness();
    // The Model chooser's list is read with the models (a folder walk and the catalog: not at each keystroke of the prompt).
    m_modelRows = action && modelInputOf(*action) && m_listModels ? m_listModels(fugueActionOf(*action)) : QVariantList();
    // A file chosen that Fugue no longer lists (deleted, or its folder taken out of the settings) is one `canvas act --set model=` refuses:
    // the panel says so instead of reading as ready, and the person chooses another.
    const auto listed = [&] {
        return std::any_of(m_modelRows.cbegin(), m_modelRows.cend(), [&](const QVariant &row) { return row.toMap().value(QStringLiteral("value")).toString() == chosen; });
    };
    if (!chosen.isEmpty() && m_listModels && (m_models.kind == ModelsReadiness::Kind::Ready || m_models.kind == ModelsReadiness::Kind::Missing) && !listed()) {
        m_models = ModelsReadiness();
        m_models.kind = ModelsReadiness::Kind::Broken;
        m_models.reason = tr("%1 is no longer in Fugue's model folders. Choose another Model.").arg(modelDisplayName(chosen));
    }
    m_places->setLabel(action ? action->label : QString());
    // Where it can run follows what runs: the action and the Model chooser's file under its input's key (the companion sends it as `--set <key>=`, so does this).
    m_places->setAction(action ? fugueActionOf(*action) : QString(), chosen.isEmpty() ? QStringList() : QStringList{modelInputOf(*action)->name + QLatin1Char('=') + chosen});
}

void PhotoCraftPanel::readinessChanged() {
    rebuildRows();
    readModels();
    emit changed();
}

void PhotoCraftPanel::setChoicePath(const QString &path) {
    m_choicePath = path;
    if (path.isEmpty())
        return;
    if (const Result<QJsonObject> read = readJsonObject(path)) {
        m_wanted = read->value(QStringLiteral("action")).toString();
        m_variationCount = qMax(1, read->value(QStringLiteral("variations")).toInt(1));
        m_optionsOpen = read->value(QStringLiteral("options")).toBool(false);
        const QJsonObject files = read->value(QStringLiteral("files")).toObject();
        for (auto it = files.begin(); it != files.end(); ++it)
            if (QDir::isAbsolutePath(it.value().toString()))
                m_files.insert(it.key(), it.value().toString());
    }
}

void PhotoCraftPanel::saveChoice() const {
    if (m_choicePath.isEmpty())
        return;
    QJsonObject kept{{"variations", m_variationCount}, {"options", m_optionsOpen}};
    if (!m_wanted.isEmpty())
        kept.insert(QStringLiteral("action"), m_wanted);
    if (!m_files.isEmpty()) {
        QJsonObject files;
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            files.insert(it.key(), it.value());
        kept.insert(QStringLiteral("files"), files);
    }
    writeJsonFile(m_choicePath, kept);
}

// --- what the window says -----------------------------------------------------------------------------------------

QString PhotoCraftPanel::phaseName() const {
    switch (m_state.phase) {
    case Phase::Checking: return QStringLiteral("checking");
    case Phase::Unavailable: return QStringLiteral("unavailable");
    case Phase::NotRunning: return QStringLiteral("not-running");
    case Phase::Starting: return QStringLiteral("starting");
    case Phase::NoDocument: return QStringLiteral("no-document");
    case Phase::NoSelection: return QStringLiteral("no-selection");
    case Phase::Ready: return QStringLiteral("ready");
    case Phase::Running: return QStringLiteral("running");
    case Phase::Choosing: return QStringLiteral("choosing");
    case Phase::Settling: return QStringLiteral("settling");
    case Phase::Finished: return QStringLiteral("finished");
    }
    return {};
}

namespace {

// What the companion's status code says of PhotoCraft while it cannot be used: not running (Start PhotoCraft is the way), or running but in a
// state Fugue cannot work with (Check again is, and Start PhotoCraft never is).
bool photoCraftRuns(const StatusReply &status) {
    return !status.code.isEmpty() && status.code != QLatin1String("not_launched");
}

// PhotoCraft's settings file as the person finds it: ~/.config/photocraft/config.toml, or in PHOTOCRAFT_CONFIG_DIR.
QString photoCraftConfigFile() {
    const QString path = photoCraftConfigFolder() + QStringLiteral("/config.toml");
    const QString home = QDir::homePath();
    return path.startsWith(home + QLatin1Char('/')) ? QStringLiteral("~") + path.mid(home.size()) : path;
}

} // namespace

QString PhotoCraftPanel::statusLine() const {
    const StatusReply &status = m_state.status;
    switch (m_state.phase) {
    case Phase::Checking:
        return tr("Looking for PhotoCraft…");
    case Phase::Unavailable:
        return tr("Fugue cannot reach PhotoCraft");
    case Phase::NotRunning:
        if (!m_state.launchError.isEmpty())
            return tr("PhotoCraft did not start");
        if (!photoCraftRuns(status))
            return tr("PhotoCraft is not open");
        if (status.code == QLatin1String("agent_link_off"))
            return tr("PhotoCraft has not let Fugue in");
        if (status.code == QLatin1String("unsupported_version"))
            return tr("Fugue does not work with this PhotoCraft");
        if (status.code == QLatin1String("not_answering"))
            return tr("PhotoCraft is not answering");
        return tr("PhotoCraft turned Fugue away"); // refused, or a code this version does not know: its words are the Details
    case Phase::Starting:
        return tr("Starting PhotoCraft…");
    case Phase::NoDocument:
    case Phase::NoSelection:
    case Phase::Ready:
    case Phase::Running:
    case Phase::Choosing:
    case Phase::Settling:
    case Phase::Finished:
        break;
    }
    return {};
}

QString PhotoCraftPanel::documentLine() const {
    switch (m_state.phase) {
    case Phase::Checking:
        return tr("looking for PhotoCraft");
    case Phase::Unavailable:
    case Phase::NotRunning:
    case Phase::Starting:
        return tr("not connected");
    default:
        break;
    }
    const StatusReply &status = m_state.status;
    if (!status.document)
        return tr("no picture open");
    const QString name = isolated(status.document->name);
    return status.selection ? tr("%1 · %2 × %3").arg(name).arg(status.selection->width).arg(status.selection->height)
                            : tr("%1 · no selection").arg(name);
}

bool PhotoCraftPanel::statusIsProblem() const {
    return m_state.phase == Phase::Unavailable || m_state.phase == Phase::NotRunning;
}

// The empty state's plain line (spec 4.4): what to do, in words a person reads; anything a machine says is for the Details.
QString PhotoCraftPanel::statusHint() const {
    const StatusReply &status = m_state.status;
    switch (m_state.phase) {
    case Phase::Unavailable:
        if (m_lookup.found())
            return tr("PhotoCraft did not answer.");
        if (m_lookup.source == Source::Bundled)
            return tr("The PhotoCraft companion needs Python 3.10 or newer.");
        return tr("The PhotoCraft companion is missing.");
    case Phase::NotRunning:
        if (!m_state.launchError.isEmpty())
            return tr("Fugue could not open PhotoCraft.");
        if (!photoCraftRuns(status))
            return tr("Fugue works on the picture open in PhotoCraft.");
        // PhotoCraft 0.24 has no switch for agents in its window on Linux (photocraft#18201): the setting is a line of its config file, which
        // PhotoCraft rewrites while it runs. Fugue names the file and leaves it to the person: it never writes PhotoCraft's settings.
        if (status.code == QLatin1String("agent_link_off"))
            return tr("Close PhotoCraft, set connectAgents = true in the [integrations] section of %1, then open PhotoCraft again.")
                .arg(isolated(photoCraftConfigFile()));
        if (status.code == QLatin1String("unsupported_version"))
            return status.version.isEmpty() ? tr("Update PhotoCraft, or update Fugue.")
                                            : tr("This is PhotoCraft %1. Update PhotoCraft, or update Fugue.").arg(status.version);
        if (status.code == QLatin1String("not_answering"))
            return tr("PhotoCraft is open but did not answer Fugue.");
        return tr("PhotoCraft did not let Fugue work on the picture.");
    case Phase::Checking:
    case Phase::Starting:
    case Phase::NoDocument:
    case Phase::NoSelection:
    case Phase::Ready:
    case Phase::Running:
    case Phase::Choosing:
    case Phase::Settling:
    case Phase::Finished:
        break;
    }
    return {};
}

// The machine's own words, for the empty state's Details: the companion's reason, a launch error, where the companion is looked for.
QString PhotoCraftPanel::statusDetails() const {
    const StatusReply &status = m_state.status;
    switch (m_state.phase) {
    case Phase::Unavailable:
        if (m_lookup.found())
            return m_state.reason;
        return m_state.reason.isEmpty() ? hintToInstall(m_lookup) : m_state.reason + QLatin1Char('\n') + hintToInstall(m_lookup);
    case Phase::NotRunning:
        if (!m_state.launchError.isEmpty())
            return m_state.launchError;
        // agent_link_off's reason says what statusHint says; the others (a version, a refusal, an unknown code) carry what Fugue cannot word.
        return photoCraftRuns(status) && status.code != QLatin1String("agent_link_off") ? status.reason : QString();
    default:
        return {};
    }
}

bool PhotoCraftPanel::canStart() const {
    if (m_state.phase == Phase::Starting)
        return true;
    return m_state.phase == Phase::NotRunning && (!m_state.launchError.isEmpty() || !photoCraftRuns(m_state.status));
}

QString PhotoCraftPanel::recheckText() const {
    if (m_state.phase == Phase::Unavailable)
        return tr("Try again");
    return m_state.phase == Phase::NotRunning && !canStart() ? tr("Check again") : QString();
}

QString PhotoCraftPanel::hintToInstall(const Lookup &lookup) const {
    switch (lookup.source) {
    case Source::Path:
        return tr("Install fugue-photocraft (github.com/bmaltais/fugue-photocraft) and put it on your PATH, or name its command in %1 (settings.json) or in %2.")
            .arg(QLatin1String(kSettingKey), QLatin1String(kEnvironmentVariable));
    case Source::Bundled:
        return tr("Install Python 3.10 or newer so that python3 on your PATH is it, or install fugue-photocraft (github.com/bmaltais/fugue-photocraft) and name its command in %1 (settings.json) or in %2.")
            .arg(QLatin1String(kSettingKey), QLatin1String(kEnvironmentVariable));
    case Source::Environment:
        return tr("Name a program that exists in the environment variable %1, or take it away to look for fugue-photocraft on your PATH.")
            .arg(QLatin1String(kEnvironmentVariable));
    case Source::Setting:
        return tr("Name a program that exists in %1 (settings.json), or take it away to look for fugue-photocraft on your PATH.")
            .arg(QLatin1String(kSettingKey));
    }
    return {};
}

QString PhotoCraftPanel::whyNotFound(const Lookup &lookup) const {
    switch (lookup.source) {
    case Source::Path:
        return tr("The PhotoCraft companion is not installed.");
    case Source::Bundled:
        return lookup.problem == Problem::OldPython
                   ? tr("The PhotoCraft companion needs Python 3.10 or newer, and python3 here is %1.").arg(lookup.pythonVersion)
                   : tr("The PhotoCraft companion needs Python 3.10 or newer, and python3 was not found.");
    case Source::Environment:
        return tr("%1 names “%2”, which is not there.").arg(QLatin1String(kEnvironmentVariable), lookup.program);
    case Source::Setting:
        return tr("%1 names “%2”, which is not there.").arg(QLatin1String(kSettingKey), lookup.program);
    }
    return {};
}

// Why a status could not be read, with the companion's words when it said any (never a trailing colon and space).
QString PhotoCraftPanel::couldNotAsk(const QString &why) const {
    return why.trimmed().isEmpty() ? tr("PhotoCraft could not be asked.") : tr("PhotoCraft could not be asked: %1").arg(why.trimmed());
}

QString PhotoCraftPanel::companion() const { return m_lookup.found() ? m_lookup.argv.join(QLatin1Char(' ')) : QString(); }

QString PhotoCraftPanel::blocker() const {
    switch (m_state.phase) {
    case Phase::Checking: return tr("Looking for PhotoCraft…");
    case Phase::Unavailable: return tr("The PhotoCraft companion cannot be reached.");
    case Phase::NotRunning: return tr("Start PhotoCraft first.");
    case Phase::Starting: return tr("PhotoCraft is starting…");
    case Phase::NoDocument: return tr("Open a picture in PhotoCraft.");
    case Phase::NoSelection: return tr("Select an area in PhotoCraft.");
    case Phase::Running: return tr("A run is going.");
    case Phase::Choosing: return tr("Keep or discard the variations first.");
    case Phase::Settling: return tr("Working on the variations…");
    case Phase::Finished: return tr("Reading PhotoCraft again…");
    case Phase::Ready: break;
    }
    const ShownAction *action = selected();
    if (!action) {
        if (m_listing == Listing::Failed)
            return tr("The companion's actions could not be read.");
        return m_listing == Listing::Ready ? tr("The companion has no action Fugue knows.") : tr("Reading what the companion can do…");
    }
    if (m_fillProcess)
        return tr("The last run is still finishing.");
    if (const QString why = m_places->blocker(); !why.isEmpty())
        return why; // the place it runs on does not answer, or lacks models it cannot get
    switch (localModels()) {
    case ModelsReadiness::Kind::Missing: return tr("Get the models first.");
    case ModelsReadiness::Kind::Downloading: return tr("The models are downloading.");
    case ModelsReadiness::Kind::Broken: return tr("%1 cannot run.").arg(action->label); // the models line above says why
    case ModelsReadiness::Kind::Unknown:
    case ModelsReadiness::Kind::Ready: break;
    }
    if (action->row.prompt == Need::Required && prompt().trimmed().isEmpty())
        return action->promptBlocker.isEmpty() ? tr("Describe what to put in the selection.") : action->promptBlocker;
    if (!m_fileError.isEmpty())
        return m_fileError;
    return fileBlocker(*action);
}

// An own workflow's picture that the run cannot have: a file kept from before that is gone, or none where the run needs one (its switch on).
QString PhotoCraftPanel::fileBlocker(const ShownAction &action) const {
    for (const ShownInput &input : action.inputs) {
        if (!input.file || !appliesNow(action, input))
            continue;
        const QString path = choiceOf(action, input);
        if (!path.isEmpty() && !QFileInfo(path).isFile())
            return tr("The picture %1 is no longer there.").arg(QFileInfo(path).fileName());
        if (!path.isEmpty() || !input.fileNeeded)
            continue;
        bool on = input.fileSwitch.isEmpty();
        for (const ShownInput &other : action.inputs)
            if (other.name == input.fileSwitch)
                on = choiceOf(action, other) == QLatin1String("true");
        if (on)
            return tr("Choose a picture for %1.").arg(input.label);
    }
    return {};
}

void PhotoCraftPanel::setPrompt(const QString &text) {
    if (text == prompt())
        return;
    m_prompts.insert(action(), text);
    m_historyStep = -1; // the person typed: what Up brings back next is the newest again
    emit changed();
    forgetCaption();
}

bool PhotoCraftPanel::stepHistory(bool older) {
    const ShownAction *action = selected();
    if (!m_readHistory || !action || action->row.prompt == Need::None || running() || deciding())
        return false;
    const QStringList list = m_readHistory(fugueActionOf(*action));
    // The task bar's rule: stepping goes on only while the field is empty or shows the prompt it brought back.
    const bool shows = m_historyStep >= 0 && m_historyStep < list.size() && prompt() == list.at(m_historyStep);
    if (list.isEmpty() || (!prompt().isEmpty() && !shows))
        return false;
    m_historyStep = qBound(-1, (shows ? m_historyStep : -1) + (older ? 1 : -1), int(list.size()) - 1);
    m_prompts.insert(action->row.name, m_historyStep < 0 ? QString() : list.at(m_historyStep));
    emit changed();
    forgetCaption();
    return true;
}

QString PhotoCraftPanel::seedText() const { return m_seedFixed ? QString::number(m_seed) : QString(); }

QString PhotoCraftPanel::runWords() const {
    if (!running())
        return {};
    const Running &run = m_state.run;
    if (run.cancelling)
        return tr("Cancelling…");
    switch (run.step) {
    case Step::HandingOut: return tr("Sending the picture…");
    case Step::Generating:
        // The companion's count is an estimate and may be missing: a step is said only with its total. With variations it says which one it is on
        // ("Variation 2 of 3", as the strip names them), and the step is that variation's.
        if (run.variations > 1)
            return run.of > 0 && run.at > 0 ? tr("Variation %1 of %2 · step %3 of %4").arg(run.variation).arg(run.variations).arg(run.at).arg(run.of)
                                            : tr("Variation %1 of %2…").arg(run.variation).arg(run.variations);
        return run.of > 0 && run.at > 0 ? tr("Fugue is working · step %1 of %2").arg(run.at).arg(run.of) : tr("Fugue is working…");
    case Step::HandingBack: return tr("Placing the result…");
    }
    return {};
}

qreal PhotoCraftPanel::progress() const {
    if (!running() || m_state.run.step != Step::Generating || m_state.run.of <= 0)
        return -1;
    const qreal within = qBound<qreal>(0, qreal(m_state.run.at) / m_state.run.of, 1);
    // The steps count one variation's frames and begin again with the next: the bar is the share of all of them, so it never goes back.
    if (m_state.run.variations > 1)
        return qBound<qreal>(0, (m_state.run.variation - 1 + within) / m_state.run.variations, 1);
    return within;
}

QUrl PhotoCraftPanel::preview() const {
    return running() && !m_frameFile.isEmpty() ? QUrl::fromLocalFile(m_frameFile) : QUrl();
}

QString PhotoCraftPanel::resultKind() const {
    if (deciding())
        return {}; // the strip says it
    switch (m_state.last.outcome) {
    case Outcome::None: return {};
    case Outcome::Done: return QStringLiteral("done");
    case Outcome::Failed: return QStringLiteral("failed");
    case Outcome::Cancelled: return QStringLiteral("cancelled");
    }
    return {};
}

QString PhotoCraftPanel::resultText() const {
    const FillResult &last = m_state.last;
    switch (last.outcome) {
    case Outcome::None:
        return {};
    case Outcome::Done:
        return resultWords();
    case Outcome::Failed:
        return last.reason.isEmpty() ? tr("The action did not finish.") : last.reason;
    case Outcome::Cancelled:
        return tr("Cancelled. The picture is as it was.");
    }
    return {};
}

QVariantMap PhotoCraftPanel::reasonWords(const QString &reason) const {
    const QString text = reason.trimmed();
    static const QRegularExpression end(QStringLiteral("[.!?…](\\s|$)"));
    const QRegularExpressionMatch stop = end.match(text);
    const QString first = stop.hasMatch() ? text.left(stop.capturedStart() + 1) : text;
    // A path, a URL, a setting or an environment variable's name (FUGUE_BIN, not a camera's IMG_2041), code or a traceback: a machine's words.
    static const QRegularExpression machine(QStringLiteral("[/\\\\=`<>{}]|--\\w|\\b[A-Z][A-Z0-9]*_[A-Z][A-Z0-9_]*\\b|Traceback|[A-Za-z]*[Ee]rror:|\\.py\\b"));
    const bool plain = !first.isEmpty() && first.size() <= 160 && !machine.match(first).hasMatch();
    return QVariantMap{{QStringLiteral("line"), plain ? first : QString()}, {QStringLiteral("details"), (plain ? text.mid(first.size()) : text).trimmed()}};
}

QString PhotoCraftPanel::failureLine() const {
    const FillResult &last = m_state.last;
    if (last.outcome != Outcome::Failed || deciding())
        return {};
    const QString said = reasonWords(last.reason).value(QStringLiteral("line")).toString();
    // The run finished and only putting it in the picture was refused: the companion's own words, never "did not finish".
    if (last.code == QLatin1String("not_pasted"))
        return said.isEmpty() ? tr("Fugue's result is ready, but it was not put in the picture.") : said;
    // A keep or a discard the document no longer allows: the variations are in the picture, so never "not put in the picture".
    if (last.code == QLatin1String("moved"))
        return said.isEmpty() ? tr("Fugue could not do that to the variations.") : said;
    const auto row = std::find_if(m_actions.cbegin(), m_actions.cend(), [&](const ShownAction &a) { return a.row.name == last.request.action; });
    // A door's run, refused because another picture became the active one between the pick and the start: nothing was done to either.
    if (last.code == QLatin1String("document_changed"))
        return row != m_actions.cend() ? tr("You switched pictures before %1 started. Pick it again.").arg(row->label)
                                       : tr("You switched pictures before Fugue started. Pick it again.");
    const QString what = row != m_actions.cend() ? tr("%1 did not finish.").arg(row->label) : tr("The action did not finish.");
    return said.isEmpty() ? what : what + QLatin1Char(' ') + said;
}

QString PhotoCraftPanel::failureDetails() const {
    if (m_state.last.outcome != Outcome::Failed || deciding())
        return {};
    // The code Fugue or the companion gave goes with the words: the plain line is the same for several (model_missing and
    // capability_unavailable here both say "No model on this computer can run …"), and the code tells them apart.
    // A switched picture's line is the window's own, so the companion's words, which name both pictures, are all details.
    const QString details = m_state.last.code == QLatin1String("document_changed")
                                ? m_state.last.reason.trimmed()
                                : reasonWords(m_state.last.reason).value(QStringLiteral("details")).toString();
    const QString code = m_state.last.code.isEmpty() ? QString() : tr("Code: %1").arg(m_state.last.code);
    return details.isEmpty() || code.isEmpty() ? details + code : details + QLatin1Char('\n') + code;
}

QString PhotoCraftPanel::runCaption() const {
    if (!running() && !deciding())
        return {};
    const Request &request = m_state.request;
    QString text = request.prompt.isEmpty() ? QString() : tr("“%1”").arg(isolated(request.prompt));
    if (text.isEmpty()) {
        const auto row = std::find_if(m_actions.cbegin(), m_actions.cend(), [&](const ShownAction &a) { return a.row.name == request.action; });
        text = row != m_actions.cend() ? row->label : QString();
    }
    return request.count > 1 && running() ? tr("%1 · %n variations", "", request.count).arg(text) : text;
}

void PhotoCraftPanel::forgetCaption() {
    if (m_state.last.outcome == Outcome::Done || m_state.last.outcome == Outcome::Cancelled)
        dispatch(Event::plain(Ev::ResultDismissed));
}

// What a finished run says, by how its action answers (a layer, a grown canvas, another picture) and by what was asked, with the time.
QString PhotoCraftPanel::resultWords() const {
    const FillResult &last = m_state.last;
    switch (last.settled) {
    case Settled::Kept: return tr("Kept variation %1 as the layer “%2”.").arg(last.keptIndex).arg(isolated(last.layer));
    case Settled::KeptAll: return tr("Kept all %n variations in the group “%1”.", "", last.keptCount).arg(isolated(last.layer));
    case Settled::Discarded: return tr("Discarded the variations. The picture is as it was.");
    case Settled::None: break;
    }
    // No layer, file or prompt in it, which gave way mid-word beside the primary (2026-12-08: "Opened “photo...oCraft"). PhotoCraft shows the
    // new layer, picture or selection itself.
    const QString seconds = secondsText(last.seconds.total());
    switch (last.request.result) {
    case ResultKind::Layer:
        return tr("Added a layer · %1").arg(seconds);
    case ResultKind::Document:
        return last.documents > 1 ? tr("Opened %n pictures · %1", "", last.documents).arg(seconds) : tr("Opened in PhotoCraft · %1").arg(seconds);
    case ResultKind::Selection:
        return last.request.prompt.isEmpty() ? tr("Selected the subject · %1").arg(seconds) : tr("Selected by words · %1").arg(seconds);
    case ResultKind::Grow: {
        QString side, amount, shape, way;
        for (const InputChoice &input : last.request.inputs) {
            if (input.name == QLatin1String("side"))
                side = wordsOfChoice(input.name, input.value, true);
            else if (input.name == QLatin1String("amount"))
                amount = wordsOfChoice(input.name, input.value, true);
            else if (input.name == QLatin1String("ratio") && input.value != QLatin1String("none"))
                shape = wordsOfChoice(input.name, input.value, true);
            else if (input.name == QLatin1String("orientation"))
                way = wordsOfChoice(input.name, input.value, true);
        }
        if (!shape.isEmpty()) // only the inputs that were sent are here, so a way round is there only for a shape that has two
            return way.isEmpty() ? tr("Expanded to %1 · %2").arg(shape, seconds) : tr("Expanded to %1, %2 · %3").arg(shape, way, seconds);
        return side.isEmpty() || amount.isEmpty() ? tr("Expanded the canvas · %1").arg(seconds)
                                                  : tr("Expanded %1 by %2 · %3").arg(side, amount, seconds);
    }
    }
    return {};
}

QString PhotoCraftPanel::modelsKind() const {
    switch (localModels()) { // placed elsewhere, the place says it (Run on), not this computer's files
    case ModelsReadiness::Kind::Unknown: return QStringLiteral("unknown");
    case ModelsReadiness::Kind::Ready: return QStringLiteral("ready");
    case ModelsReadiness::Kind::Missing: return QStringLiteral("missing");
    case ModelsReadiness::Kind::Downloading: return QStringLiteral("downloading");
    case ModelsReadiness::Kind::Broken: return QStringLiteral("broken");
    }
    return {};
}

QString PhotoCraftPanel::modelsText() const {
    switch (localModels()) {
    case ModelsReadiness::Kind::Unknown:
        return {};
    case ModelsReadiness::Kind::Ready:
        return tr("The models for %1 are here.").arg(selected() ? selected()->label : QString());
    case ModelsReadiness::Kind::Missing: {
        QString text = tr("%1 needs %n models (%2) the first time.", "", m_models.missing).arg(selected() ? selected()->label : QString(), m_models.size);
        if (!m_models.license.isEmpty())
            text += QLatin1Char(' ') + m_models.license;
        return text;
    }
    case ModelsReadiness::Kind::Downloading:
        return tr("Downloading %1").arg(m_models.progress).trimmed(); // "Downloading 2 of 3 · 4.1 of 8.7 GB", no file name
    case ModelsReadiness::Kind::Broken:
        if (m_models.packMissing) // where the task bar's Install… leads; this window has no Settings of its own
            return tr("%1 needs its pack. Install it in Fugue › Settings › Packs.").arg(selected() ? selected()->label : QString());
        return m_models.reason;
    }
    return {};
}

bool PhotoCraftPanel::canGetReady() const {
    return localModels() == ModelsReadiness::Kind::Missing && m_models.canFetch && static_cast<bool>(m_fetchModels) && selected();
}

// This computer's models as they bear on the run: all of it for Automatic and This computer; for a place that runs it elsewhere only what is
// wrong wherever it runs (Broken: the action, a pack, a model file no longer listed), as the files here are not what it reads.
ModelsReadiness::Kind PhotoCraftPanel::localModels() const {
    if (m_places->localModelsMatter() || m_models.kind == ModelsReadiness::Kind::Broken)
        return m_models.kind;
    return ModelsReadiness::Kind::Unknown;
}

// --- the state ----------------------------------------------------------------------------------------------------

void PhotoCraftPanel::dispatch(const Event &event) {
    const State before = m_state;
    const State next = transition(before, event);
    if (sameState(before, next))
        return;
    m_state = next;
    m_places->setBusy(running() || deciding()); // where it can run is not asked while a run goes
    emit changed();
    if (before.phase == Phase::Running && (next.phase == Phase::Finished || next.phase == Phase::Choosing)) {
        emit finished(next.phase == Phase::Choosing ? QStringLiteral("done") : resultKind());
        // PhotoCraft is read again at once: the picture and the selection may have changed under the fill.
        QTimer::singleShot(0, this, &PhotoCraftPanel::requestStatus);
    }
    if (before.phase == Phase::Settling && next.phase == Phase::Finished) {
        emit finished(resultKind());
        QTimer::singleShot(0, this, &PhotoCraftPanel::requestStatus);
    }
    if (next.phase == Phase::Finished && (before.phase == Phase::Running || before.phase == Phase::Settling))
        QTimer::singleShot(0, this, &PhotoCraftPanel::rebuildRows); // an own workflow saved or deleted while it ran
    if (before.phase == Phase::Settling && next.phase == Phase::Choosing)
        QTimer::singleShot(0, this, &PhotoCraftPanel::requestStatus); // the polls waited while the companion worked
    if (!deciding())
        dropThumbnails(); // the variations are over: their pictures go
}

void PhotoCraftPanel::setActive(bool active) {
    if (active == m_active)
        return;
    m_active = active;
    m_places->setActive(active);
    if (active) {
        startDoors(); // from the first time the window is shown on, for as long as Fugue runs
        m_poll.start();
        QTimer::singleShot(0, this, &PhotoCraftPanel::refresh);
        readModels(); // the first time somebody looks
    } else {
        m_poll.stop();
    }
    emit changed();
}

void PhotoCraftPanel::refresh() {
    if (m_statusProcess || m_launchProcess || m_actionsProcess || m_settleProcess || running())
        return;
    requestStatus();
}

QProcess *PhotoCraftPanel::makeProcess(bool ownGroup) {
    auto *process = new QProcess(this);
    process->setProcessEnvironment(companionEnvironment(QProcessEnvironment::systemEnvironment(),
                                                        m_fugueBin.isEmpty() ? QCoreApplication::applicationFilePath() : m_fugueBin));
    process->setStandardInputFile(QProcess::nullDevice());
    if (ownGroup)
        process->setChildProcessModifier([] { ::setpgid(0, 0); }); // its own group: Cancel signals a wrapper and what it started alike
    return process;
}

void PhotoCraftPanel::dropProcess(QProcess *&process) {
    if (!process)
        return;
    QProcess *gone = process;
    process = nullptr;
    gone->disconnect(this);
    if (gone->state() != QProcess::NotRunning) {
        gone->kill();
        gone->waitForFinished(1000); // SIGKILL ends it at once: reaped here, so the QProcess never goes while its child runs
    }
    gone->deleteLater();
}

// --- doors from PhotoCraft (#847 slice 4) -------------------------------------------------------------------------

void PhotoCraftPanel::setFocused(bool focused) {
    if (focused == m_focused)
        return;
    m_focused = focused;
    emit changed();
}

void PhotoCraftPanel::startDoors() {
    if (m_doorsProcess || !askFor())
        return;
    QProcess *process = makeProcess(false);
    process->setStandardInputFile(QString()); // a pipe: notices go in, and its end tells the companion that Fugue is gone
    process->setStandardErrorFile(QProcess::nullDevice());
    m_doorsProcess = process;
    m_doorsBuffer.clear();
    connect(process, &QProcess::readyReadStandardOutput, this, &PhotoCraftPanel::readDoors);
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus how) {
        if (process != m_doorsProcess)
            return;
        dropProcess(m_doorsProcess);
        if (how == QProcess::NormalExit && code == 2) { // argparse's usage error: a companion without `doors`, not asked again
            olderCompanion();
            return;
        }
        m_doorsRestart.start();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_doorsProcess)
            return;
        dropProcess(m_doorsProcess);
        m_doorsRestart.start();
    });
    process->start(m_lookup.argv.first(), m_lookup.argv.mid(1) + QStringList{QStringLiteral("doors"), QStringLiteral("--json")});
}

// No rows in PhotoCraft is said when the person's own companion is older than this Fugue; the bundled one always has `doors`.
void PhotoCraftPanel::olderCompanion() {
    switch (m_lookup.source) {
    case photocraft::Source::Path:
        m_doorsProblem = tr("The fugue-photocraft at %1 is older than this Fugue, so PhotoCraft's Filter menu has no Fugue rows. Update or remove it.")
                             .arg(m_lookup.argv.first());
        break;
    case photocraft::Source::Setting:
        m_doorsProblem = tr("The companion that %1 (settings.json) names, %2, is older than this Fugue, so PhotoCraft's Filter menu has no Fugue rows. "
                            "Update it, or change %1.")
                             .arg(QLatin1String(photocraft::kSettingKey), companion());
        break;
    case photocraft::Source::Environment:
        m_doorsProblem = tr("The companion that %1 names, %2, is older than this Fugue, so PhotoCraft's Filter menu has no Fugue rows. "
                            "Update it, or change %1.")
                             .arg(QLatin1String(photocraft::kEnvironmentVariable), companion());
        break;
    case photocraft::Source::Bundled:
        return;
    }
    emit changed();
}

void PhotoCraftPanel::dismissDoorsProblem() {
    m_doorsProblem.clear();
    emit changed();
}

void PhotoCraftPanel::readDoors() {
    if (!m_doorsProcess)
        return;
    m_doorsBuffer += m_doorsProcess->readAllStandardOutput();
    for (qsizetype end = m_doorsBuffer.indexOf('\n'); end >= 0; end = m_doorsBuffer.indexOf('\n')) {
        const QJsonObject line = QJsonDocument::fromJson(m_doorsBuffer.left(end)).object();
        m_doorsBuffer.remove(0, end + 1);
        if (line.value(QStringLiteral("event")).toString() == QLatin1String("door"))
            openDoor(line.value(QStringLiteral("door")).toString(), line.value(QStringLiteral("document")).toString());
    }
}

// An action's door runs it with what is chosen for it, no words; "panel" (Fugue…), or an action that cannot run now, brings the window, which
// says why. The run is for the document it was picked in: one switched to meanwhile is not worked on.
void PhotoCraftPanel::openDoor(const QString &door, const QString &document) {
    const bool known = std::any_of(m_actions.cbegin(), m_actions.cend(), [&](const ShownAction &a) { return a.row.name == door; });
    if (known && !running() && !deciding()) {
        selectAction(door);
        if (action() == door && generate(document))
            return;
    }
    emit raiseRequested();
}

// A run that ended while the window did not have the keyboard is told where the person is: one notice in PhotoCraft. Its title only: 0.24.3
// draws a notice's other lines pale on white. A cancel was asked in this window, so it is not told.
void PhotoCraftPanel::tellPhotoCraft(const QString &outcome) {
    if (m_focused || !m_doorsProcess || m_doorsProcess->state() != QProcess::Running)
        return;
    const ShownAction *shown = selected();
    const QString label = shown ? shown->label : tr("The action");
    QString title;
    QString tone = QStringLiteral("good");
    if (outcome == QLatin1String("done")) {
        title = deciding() ? tr("Fugue: %1 done. Choose a variation in Fugue.").arg(label) : tr("Fugue: %1 done").arg(label);
    } else if (outcome == QLatin1String("failed")) {
        const QString why = failureLine(); // the window's own line, which names the action ("Remove did not finish. …")
        title = why.isEmpty() ? tr("Fugue: %1 failed").arg(label) : tr("Fugue: %1").arg(why);
        tone = QStringLiteral("bad");
    } else {
        return;
    }
    const QJsonObject note{{QStringLiteral("notice"), QJsonObject{{QStringLiteral("title"), title}, {QStringLiteral("tone"), tone}}}};
    m_doorsProcess->write(QJsonDocument(note).toJson(QJsonDocument::Compact) + '\n');
}

bool PhotoCraftPanel::askFor() {
    m_lookup = findCompanion(qEnvironmentVariable(kEnvironmentVariable), m_setting ? m_setting() : QString(), m_searchPaths,
                           m_bundledFolder ? *m_bundledFolder : bundledCompanionFolder());
    if (m_lookup.found())
        return true;
    dispatch(Event::ofText(Ev::NoCompanion, whyNotFound(m_lookup)));
    return false;
}

void PhotoCraftPanel::abortStatus() {
    m_statusLimit.stop();
    dropProcess(m_statusProcess);
}

void PhotoCraftPanel::requestStatus() {
    if (m_statusProcess || m_launchProcess || m_actionsProcess || m_settleProcess || running())
        return;
    if (!askFor())
        return;
    // What the companion can do is asked first, once for each companion: the form is built from it, and a status reads against its choice.
    if (m_lookup.argv != m_actionsFrom) {
        requestActions();
        return;
    }
    QProcess *process = makeProcess(false);
    m_statusProcess = process;
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus how) {
        if (process == m_statusProcess)
            endStatus(code, how);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_statusProcess)
            return;
        const QString why = process->errorString();
        abortStatus();
        dispatch(Event::ofText(Ev::StatusFailed, couldNotAsk(why)));
    });
    process->start(m_lookup.argv.first(), m_lookup.argv.mid(1) + QStringList{QStringLiteral("status"), QStringLiteral("--json")});
    m_statusLimit.start(kStatusLimitMs);
}

void PhotoCraftPanel::endStatus(int exitCode, QProcess::ExitStatus how) {
    QProcess *process = m_statusProcess;
    const QByteArray out = process->readAllStandardOutput();
    const QByteArray err = process->readAllStandardError();
    abortStatus();
    if (how != QProcess::NormalExit || exitCode != 0) {
        const QString said = oneLineOf(err);
        dispatch(Event::ofText(Ev::StatusFailed, couldNotAsk(said.isEmpty() ? tr("The companion ended with code %1.").arg(exitCode) : said)));
        return;
    }
    QString why;
    const std::optional<StatusReply> reply = parseStatus(out, &why);
    if (!reply) {
        dispatch(Event::ofText(Ev::StatusFailed, couldNotAsk(why)));
        return;
    }
    // PhotoCraft is slow to open its control channel after `launch`: it is still starting until it answers or the time is up.
    if (m_state.phase == Phase::Starting && !reply->connected) {
        if (m_startedAt.isValid() && m_startedAt.elapsed() > kStartGraceMs)
            dispatch(Event::ofText(Ev::LaunchFailed, tr("The control channel did not open in %n seconds.", "", kStartGraceMs / 1000)));
        return;
    }
    dispatch(Event::ofStatus(*reply));
}

void PhotoCraftPanel::start() {
    if (m_state.phase != Phase::NotRunning || !canStart() || m_launchProcess)
        return;
    abortStatus();
    if (!askFor())
        return;
    dispatch(Event::plain(Ev::Launch));
    m_launchOut.clear();
    m_launchErr.clear();
    QProcess *process = makeProcess(false);
    m_launchProcess = process;
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] { if (process == m_launchProcess) m_launchOut += process->readAllStandardOutput(); });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] { if (process == m_launchProcess) m_launchErr += process->readAllStandardError(); });
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus how) {
        if (process == m_launchProcess)
            endLaunch(code, how);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_launchProcess)
            return;
        const QString why = process->errorString();
        m_launchLimit.stop();
        dropProcess(m_launchProcess);
        dispatch(Event::ofText(Ev::LaunchFailed, why));
    });
    process->start(m_lookup.argv.first(), m_lookup.argv.mid(1) + QStringList{QStringLiteral("launch"), QStringLiteral("--json")});
    m_launchLimit.start(kLaunchLimitMs);
}

void PhotoCraftPanel::endLaunch(int exitCode, QProcess::ExitStatus how) {
    QProcess *process = m_launchProcess;
    m_launchOut += process->readAllStandardOutput();
    m_launchErr += process->readAllStandardError();
    m_launchLimit.stop();
    dropProcess(m_launchProcess);
    QString why;
    std::optional<LaunchReply> reply;
    if (how == QProcess::NormalExit)
        reply = parseLaunch(m_launchOut, exitCode, oneLineOf(m_launchErr), &why);
    else
        why = tr("The companion stopped.");
    if (!reply) {
        dispatch(Event::ofText(Ev::LaunchFailed, why));
        return;
    }
    dispatch(Event::plain(Ev::Launched));
    m_startedAt.start();
    requestStatus(); // and again with each poll, until PhotoCraft answers
}

bool PhotoCraftPanel::generate(const QString &document) {
    if (!canGenerate())
        return false;
    abortStatus();
    dropThumbnails();
    if (!askFor())
        return false;
    const ShownAction &action = *selected();
    if (m_places->mustAsk(action.label))
        return false; // a monthly budget or sending the picture off this computer: the window asks, and a yes comes back here
    if (m_remember && action.row.prompt != Need::None && !prompt().trimmed().isEmpty())
        m_remember(fugueActionOf(action), prompt().trimmed());
    m_historyStep = -1;
    // An own workflow goes by the companion's generic route (slice 5 D3): what it runs, makes and asks of the selection, and its name.
    const bool own = action.place == ActionPlace::Own;
    QStringList arguments{QStringLiteral("run"), own ? QString::fromLatin1(kWorkflowRoute) : action.row.name};
    if (own) {
        // `--title=` keeps a name that starts with "-" a value (argparse would read it as a flag).
        arguments << QStringLiteral("--fugue-action") << action.row.fugueAction << QStringLiteral("--result") << wordOf(resultOf(action))
                  << QStringLiteral("--selection") << wordOf(action.row.selection) << QStringLiteral("--title=") + action.label;
    }
    Request request;
    request.action = action.row.name;
    request.prompt = action.row.prompt != Need::None ? prompt().trimmed() : QString();
    request.result = resultOf(action);
    if (action.row.prompt != Need::None && !prompt().trimmed().isEmpty())
        arguments << QStringLiteral("--prompt") << prompt().trimmed();
    if (action.row.seed && m_seedFixed)
        arguments << QStringLiteral("--seed") << QString::number(m_seed);
    if (showsVariations() && variationCount() > 1) {
        arguments << QStringLiteral("--count") << QString::number(variationCount());
        request.count = variationCount();
    }
    for (const ShownInput &input : action.inputs) {
        if (!appliesNow(action, input))
            continue; // the companion sends nothing for it either
        QString value = choiceOf(action, input);
        if ((input.numeric && value == input.def) || ((input.model || input.file) && value.isEmpty()))
            continue; // the companion's own default: nothing is said, as when the row has no such input
        if (own && input.percent)
            value = QString::number(value.toInt() / 100.0); // Fugue's strength is 0 to 1
        arguments << (own ? QStringLiteral("--set") : QStringLiteral("--input")) << input.name + QLatin1Char('=') + value; // an own one's: Fugue's key
        request.inputs.append({input.name, value});
    }
    if (!document.isEmpty())
        arguments << QStringLiteral("--document") << document;
    arguments << m_places->arguments(); // where it runs, and the yes to what that asked (Fugue's own flags)
    arguments << QStringLiteral("--json");
    m_fillBuffer.clear();
    m_fillErr.clear();
    m_cancelAsked = false;
    dropFrames();
    dispatch(Event::ofRequest(request));
    QProcess *process = makeProcess(true);
    m_fillProcess = process;
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] { if (process == m_fillProcess) readFillOutput(); });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] {
        if (process != m_fillProcess)
            return;
        m_fillErr += process->readAllStandardError();
        if (m_fillErr.size() > 8192)
            m_fillErr = m_fillErr.right(4096);
    });
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus how) {
        if (process == m_fillProcess)
            endFill(code, how);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_fillProcess)
            return;
        FillResult result;
        result.outcome = Outcome::Failed;
        result.reason = tr("The companion could not be started: %1").arg(process->errorString());
        dropProcess(m_fillProcess);
        dispatch(Event::ofResult(result));
    });
    process->start(m_lookup.argv.first(), m_lookup.argv.mid(1) + arguments);
    return true;
}

void PhotoCraftPanel::readFillOutput() {
    if (!m_fillProcess)
        return;
    m_fillBuffer += m_fillProcess->readAllStandardOutput();
    qsizetype newline;
    while ((newline = m_fillBuffer.indexOf('\n')) >= 0) {
        const QByteArray line = m_fillBuffer.left(newline);
        m_fillBuffer.remove(0, newline + 1);
        handleFillLine(line);
    }
}

void PhotoCraftPanel::handleFillLine(const QByteArray &line) {
    if (line.trimmed().isEmpty())
        return;
    const FillLine parsed = parseFillLine(line);
    switch (parsed.kind) {
    case FillLine::Kind::Ignored:
        return;
    case FillLine::Kind::Bad:
        dispatch(Event::ofText(Ev::FillBadLine, parsed.why));
        return;
    case FillLine::Kind::Event:
        break;
    }
    // The frame is read now: the companion takes its preview files away when the fill ends, so a later read of a path may find nothing.
    if (parsed.event.kind == Ev::FillProgress && !parsed.event.preview.isEmpty())
        keepFrame(parsed.event.preview);
    Event event = parsed.event;
    // The variations' pictures are the companion's, kept until a keep or a discard: copies are taken so the strip never shows a file that is gone.
    if (event.kind == Ev::FillEnd && event.result.variations.items.size() > 1)
        keepThumbnails(event.result.variations);
    dispatch(event);
}

void PhotoCraftPanel::keepThumbnails(Variations &variations) {
    for (Variation &item : variations.items) {
        QImage image = item.preview.isEmpty() ? QImage() : QImage(item.preview);
        item.preview.clear(); // none unless a copy is made: the strip shows the number alone
        if (image.isNull() || !m_frames.isValid())
            continue;
        if (image.width() > kThumbBox || image.height() > kThumbBox)
            image = image.scaled(kThumbBox, kThumbBox, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        const QString file = m_frames.filePath(QStringLiteral("variation-%1.png").arg(++m_thumbCount));
        if (!image.save(file, "PNG"))
            continue;
        item.preview = file;
        m_thumbnails.append(file);
    }
}

void PhotoCraftPanel::dropThumbnails() {
    for (const QString &file : std::as_const(m_thumbnails))
        QFile::remove(file);
    m_thumbnails.clear();
}

void PhotoCraftPanel::keepFrame(const QString &path) {
    QImage image(path);
    if (image.isNull() || !m_frames.isValid())
        return; // gone, or not a picture: there is no preview, which is no error
    if (image.width() > kFrameBox || image.height() > kFrameBox)
        image = image.scaled(kFrameBox, kFrameBox, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    const QString file = m_frames.filePath(QStringLiteral("frame-%1.png").arg(++m_frameCount));
    if (!image.save(file, "PNG"))
        return;
    const QString old = m_frameFile;
    m_frameFile = file;
    if (!old.isEmpty())
        QFile::remove(old);
}

void PhotoCraftPanel::dropFrames() {
    if (!m_frameFile.isEmpty())
        QFile::remove(m_frameFile);
    m_frameFile.clear();
}

void PhotoCraftPanel::endFill(int exitCode, QProcess::ExitStatus how) {
    QProcess *process = m_fillProcess;
    m_fillErr += process->readAllStandardError();
    readFillOutput();
    if (!m_fillBuffer.trimmed().isEmpty()) // a last line with no newline
        handleFillLine(m_fillBuffer);
    m_fillBuffer.clear();
    m_cancelLimit.stop();
    dropProcess(m_fillProcess);
    if (!running())
        return; // it said how it ended
    // It ended with no ending line: cancelled when it was asked to be, else failed, in the companion's own last words when it said any.
    FillResult result;
    if (m_cancelAsked) {
        result.outcome = Outcome::Cancelled;
    } else {
        result.outcome = Outcome::Failed;
        const QString said = oneLineOf(m_fillErr);
        result.reason = !said.isEmpty() ? said
            : how != QProcess::NormalExit ? tr("The companion stopped without a result.")
                                          : tr("The companion ended with code %1 and no result.").arg(exitCode);
    }
    dispatch(Event::ofResult(result));
}

void PhotoCraftPanel::cancel() {
    if (!running() || m_state.run.cancelling)
        return;
    m_cancelAsked = true;
    dispatch(Event::plain(Ev::CancelAsked));
    if (m_fillProcess && m_fillProcess->processId() > 0) {
        ::killpg(pid_t(m_fillProcess->processId()), SIGINT);
        m_cancelLimit.start();
    }
}

void PhotoCraftPanel::getReady() {
    if (canGetReady())
        m_fetchModels(fugueActionOf(*selected()), chosenModel(*selected()));
}

void PhotoCraftPanel::dismissResult() { dispatch(Event::plain(Ev::ResultDismissed)); }

void PhotoCraftPanel::showSavedFile() {
    const QString saved = m_state.last.savedTo;
    if (saved.isEmpty())
        return;
    const QFileInfo info(saved);
    const QUrl folder = QUrl::fromLocalFile(info.isDir() ? info.absoluteFilePath() : info.absolutePath());
    if (m_opener)
        m_opener(folder);
    else
        fugue::openOutside(folder);
}

// --- the variations ---------------------------------------------------------------------------------------------------

void PhotoCraftPanel::pickVariation(int index) {
    const Variations &variations = m_state.last.variations;
    if (m_state.phase != Phase::Choosing || index < 1 || index > variations.items.size() || index == variations.visible)
        return;
    settle({SettleKind::Pick, index});
}

void PhotoCraftPanel::keepVariation(int index) {
    const Variations &variations = m_state.last.variations;
    if (index == 0)
        index = variations.visible;
    if (m_state.phase != Phase::Choosing || index < 1 || index > variations.items.size())
        return;
    settle({SettleKind::Keep, index});
}

void PhotoCraftPanel::keepAllVariations() {
    if (m_state.phase == Phase::Choosing)
        settle({SettleKind::KeepAll, 0});
}

void PhotoCraftPanel::discardVariations() {
    if (m_state.phase == Phase::Choosing)
        settle({SettleKind::Discard, 0});
}

void PhotoCraftPanel::settle(const SettleAsk &ask) {
    if (m_state.phase != Phase::Choosing || m_settleProcess)
        return;
    abortStatus();
    const QString job = m_state.last.variations.job;
    dispatch(Event::ofAsk(ask));
    if (!askFor()) { // the companion is gone: the variations stay, and the window says so
        SettleAnswer answer;
        answer.reason = whyNotFound(m_lookup);
        answer.code = QStringLiteral("failed");
        dispatch(Event::ofAnswer(answer));
        return;
    }
    QStringList arguments;
    switch (ask.kind) {
    case SettleKind::Pick: arguments = {QStringLiteral("pick"), job, QString::number(ask.index)}; break;
    case SettleKind::Keep: arguments = {QStringLiteral("keep"), job, QString::number(ask.index)}; break;
    case SettleKind::KeepAll: arguments = {QStringLiteral("keep"), job, QStringLiteral("all")}; break;
    case SettleKind::Discard: arguments = {QStringLiteral("discard"), job}; break;
    }
    arguments << QStringLiteral("--json");
    m_settleOut.clear();
    m_settleErr.clear();
    QProcess *process = makeProcess(false);
    m_settleProcess = process;
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] { if (process == m_settleProcess) m_settleOut += process->readAllStandardOutput(); });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] { if (process == m_settleProcess) m_settleErr += process->readAllStandardError(); });
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus how) {
        if (process == m_settleProcess)
            endSettle(code, how);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_settleProcess)
            return;
        SettleAnswer answer;
        answer.reason = tr("The companion could not be started: %1").arg(process->errorString());
        answer.code = QStringLiteral("failed");
        dropSettle();
        dispatch(Event::ofAnswer(answer));
    });
    process->start(m_lookup.argv.first(), m_lookup.argv.mid(1) + arguments);
}

void PhotoCraftPanel::dropSettle() { dropProcess(m_settleProcess); }

void PhotoCraftPanel::endSettle(int exitCode, QProcess::ExitStatus how) {
    QProcess *process = m_settleProcess;
    m_settleOut += process->readAllStandardOutput();
    m_settleErr += process->readAllStandardError();
    dropSettle();
    SettleAnswer answer;
    if (how != QProcess::NormalExit) {
        answer.reason = tr("The companion stopped without an answer.");
        answer.code = QStringLiteral("failed");
    } else {
        answer = parseSettle(m_settleOut, exitCode, oneLineOf(m_settleErr));
    }
    dispatch(Event::ofAnswer(answer));
}

// --- the actions ----------------------------------------------------------------------------------------------------

const ShownAction *PhotoCraftPanel::selected() const {
    for (const ShownAction &action : m_actions)
        if (action.row.name == m_wanted)
            return &action;
    return m_actions.isEmpty() ? nullptr : &m_actions.first();
}

QString PhotoCraftPanel::actionsKind() const {
    if (!m_actions.isEmpty())
        return QStringLiteral("ready");
    if (m_listing == Listing::Failed)
        return QStringLiteral("failed");
    return m_listing == Listing::Ready ? QStringLiteral("none") : QStringLiteral("loading");
}

QString PhotoCraftPanel::actionsProblem() const {
    if (m_listing == Listing::Failed)
        return m_actionsWhy;
    if (m_listing == Listing::Ready && m_actions.isEmpty())
        return tr("This companion offers no action Fugue knows. Update fugue-photocraft.");
    return {};
}

QVariantList PhotoCraftPanel::actionOptions() const {
    QVariantList options;
    for (const ShownAction &action : m_actions)
        options.append(QVariantMap{{"value", action.row.name}, {"text", action.label}, {"short", action.shortLabel}, {"glyph", action.glyph},
                                   {"group", action.place == ActionPlace::Bar ? QStringLiteral("bar") : action.place == ActionPlace::Make ? QStringLiteral("make")
                                             : action.place == ActionPlace::Select ? QStringLiteral("select")
                                             : action.place == ActionPlace::Picture ? QStringLiteral("picture") : QStringLiteral("own")}});
    return options;
}

QString PhotoCraftPanel::action() const { return selected() ? selected()->row.name : QString(); }
bool PhotoCraftPanel::showsPrompt() const { return selected() && selected()->row.prompt != Need::None; }
// A needed prompt says what it is for (Fill: what goes in the selection); one that is only allowed says it may be left empty.
QString PhotoCraftPanel::promptLabel() const {
    if (selected() && !selected()->promptLabel.isEmpty())
        return selected()->promptLabel;
    return selected() && selected()->row.prompt == Need::Optional ? tr("Describe it (optional)") : tr("What to put in the selection");
}
bool PhotoCraftPanel::showsSeed() const { return selected() && selected()->row.seed; }

// Where an action that makes a selection looks: Select by words in the area when there is one (the PhotoCraft selection), else the whole picture;
// Select subject always the whole picture. Empty for any other action.
QString PhotoCraftPanel::scopeHint() const {
    const ShownAction *action = selected();
    if (!action || resultOf(*action) != ResultKind::Selection)
        return {};
    if (action->row.selection == Need::None)
        return tr("Looks at the whole picture. The selection there is replaced.");
    return m_state.status.selection ? tr("Looks only in the selection. What it finds replaces the selection.")
                                    : tr("Looks in the whole picture. Select an area first to look only there.");
}

QString PhotoCraftPanel::generateTip() const {
    if (!canGenerate())
        return blocker();
    const ShownAction *action = selected();
    return action->row.prompt != Need::None ? tr("%1 in PhotoCraft (Enter)").arg(action->label) : tr("%1 in PhotoCraft").arg(action->label);
}

QString PhotoCraftPanel::choiceOf(const ShownAction &action, const ShownInput &input) const {
    if (input.file)
        return m_files.value(action.row.name + QLatin1Char('/') + input.name); // a path, "" for none
    const QString chosen = m_choices.value(action.row.name + QLatin1Char('/') + input.name);
    if (input.model)
        return chosen; // a file's name, or "": the action's own
    if (input.numeric) {
        bool ok = false;
        const int number = chosen.toInt(&ok);
        return ok && number >= input.low && number <= input.high ? QString::number(number) : input.def;
    }
    const QList<ShownChoice> offered = choicesOf(action, input);
    for (const ShownChoice &choice : offered)
        if (choice.value == chosen)
            return chosen;
    for (const ShownChoice &choice : offered)
        if (choice.value == input.def)
            return input.def;
    return offered.first().value; // the default is not offered here (another method): the first is
}

bool PhotoCraftPanel::appliesNow(const ShownAction &action, const ShownInput &input) const {
    if (input.onlyWhen.isEmpty())
        return true;
    for (const ShownInput &other : action.inputs)
        if (other.name == input.onlyWhen)
            return input.onlyWhenChoices.contains(choiceOf(action, other));
    return true; // the input it waits on has no words here: the companion's defaults stand, so this one is shown
}

QList<ShownChoice> PhotoCraftPanel::choicesOf(const ShownAction &action, const ShownInput &input) const {
    if (input.numeric)
        return {};
    if (input.follows.isEmpty())
        return input.choices;
    for (const ShownInput &other : action.inputs)
        if (other.name == input.follows && other.follows.isEmpty()) // one step: an input that follows a follower is not followed
            return input.choicesBy.value(choiceOf(action, other), input.choices);
    return input.choices;
}

// How the run answers: the chosen result's (an input with `results`), else the row's.
ResultKind PhotoCraftPanel::resultOf(const ShownAction &action) const {
    for (const ShownInput &input : action.inputs)
        if (!input.results.isEmpty())
            return input.results.value(choiceOf(action, input), action.row.result);
    return action.row.result;
}

QString PhotoCraftPanel::fugueActionOf(const ShownAction &action) const {
    for (const ShownInput &input : action.inputs)
        if (!input.fugueActions.isEmpty())
            return input.fugueActions.value(choiceOf(action, input), action.row.fugueAction);
    return action.row.fugueAction;
}

QVariantList PhotoCraftPanel::inputs() const {
    QVariantList out;
    const ShownAction *action = selected();
    if (!action)
        return out;
    for (const ShownInput &input : action->inputs) {
        if (!appliesNow(*action, input) || input.model) // the Model is not a chooser of words: `modelInput` and `modelChoices`
            continue;
        QVariantList options;
        for (const ShownChoice &choice : choicesOf(*action, input))
            options.append(QVariantMap{{"value", choice.value}, {"text", choice.text}});
        const QString current = choiceOf(*action, input);
        out.append(QVariantMap{{"name", input.name}, {"label", input.label}, {"options", options}, {"current", current},
                               {"numeric", input.numeric}, {"percent", input.percent}, {"low", input.low}, {"high", input.high},
                               {"advanced", input.advanced}, {"file", input.file}, {"fileName", input.file ? QFileInfo(current).fileName() : QString()},
                               {"missing", input.file && !current.isEmpty() && !QFileInfo(current).isFile()}});
    }
    return out;
}

const ShownInput *PhotoCraftPanel::modelInputOf(const ShownAction &action) const {
    for (const ShownInput &input : action.inputs)
        if (input.model && appliesNow(action, input))
            return &input;
    return nullptr;
}

QString PhotoCraftPanel::chosenModel(const ShownAction &action) const {
    const ShownInput *input = modelInputOf(action);
    return input ? choiceOf(action, *input) : QString();
}

// The chooser's closed state: the file chosen, or the action's own model when none is. A file Fugue no longer lists (deleted since) still says its name.
QVariantMap PhotoCraftPanel::modelInput() const {
    const ShownAction *action = selected();
    const ShownInput *input = action ? modelInputOf(*action) : nullptr;
    if (!input)
        return {};
    const QString value = choiceOf(*action, *input);
    QString text = tr("Default");
    for (const QVariant &row : modelChoices()) {
        const QVariantMap map = row.toMap();
        if (map.value(QStringLiteral("own")).toBool() && value.isEmpty())
            text = tr("%1 (default)").arg(map.value(QStringLiteral("title")).toString());
        if (!value.isEmpty() && map.value(QStringLiteral("value")).toString() == value)
            text = map.value(QStringLiteral("title")).toString();
    }
    if (!value.isEmpty() && text == tr("Default"))
        text = modelDisplayName(value);
    return QVariantMap{{"name", input->name}, {"label", input->label}, {"value", value}, {"text", text}, {"own", value.isEmpty()}};
}

QVariantList PhotoCraftPanel::modelChoices() const {
    const ShownAction *action = selected();
    if (!action || !modelInputOf(*action))
        return {};
    const QString value = chosenModel(*action);
    QVariantList out;
    for (const QVariant &row : m_modelRows) {
        QVariantMap map = row.toMap();
        const bool here = map.value(QStringLiteral("here")).toBool();
        const qint64 size = map.value(QStringLiteral("size")).toLongLong();
        const QString sizeText = size > 0 ? ModelDownloads::sizeText(size) : QString();
        // "4.1 GB" for a file that is here; "Download, 4.3 GB" for one that is not (nothing is fetched until Get ready).
        map.insert(QStringLiteral("detail"), here ? sizeText : sizeText.isEmpty() ? tr("Download") : tr("Download, %1").arg(sizeText));
        map.insert(QStringLiteral("checked"), map.value(QStringLiteral("value")).toString() == value);
        out.append(map);
    }
    return out;
}

bool PhotoCraftPanel::showsVariations() const { return selected() && selected()->row.countMax > 1; }
int PhotoCraftPanel::variationsMax() const { return selected() ? selected()->row.countMax : 1; }
int PhotoCraftPanel::variationCount() const { return showsVariations() ? qBound(1, m_variationCount, variationsMax()) : 1; }

void PhotoCraftPanel::setVariationCount(int count) {
    if (!showsVariations() || running() || deciding() || count < 1 || count > variationsMax() || count == m_variationCount)
        return;
    m_variationCount = count;
    saveChoice();
    emit changed();
}

QString PhotoCraftPanel::primaryText() const {
    if (m_places->fetchesOnRun())
        return tr("Download and run");
    if (canGetReady())
        return m_models.size.isEmpty() ? tr("Download") : tr("Download %1").arg(m_models.size);
    const ShownAction *action = selected();
    if (!action)
        return tr("Generate");
    return variationCount() > 1 ? tr("%1 %2", "the action's verb and how many variations: Generate 3").arg(action->verb).arg(variationCount()) : action->verb;
}

void PhotoCraftPanel::setOptionsOpen(bool open) {
    if (open == m_optionsOpen)
        return;
    m_optionsOpen = open;
    saveChoice();
    emit changed();
}

// What Options holds that is not at its default, in the order of its rows: "Strength 80% · Seed 42 · FLUX.2 Klein 4B · Q8_0 · gx10".
QString PhotoCraftPanel::optionsSummary() const {
    const ShownAction *action = selected();
    if (!action)
        return {};
    QStringList parts;
    for (const ShownInput &input : action->inputs) {
        if (!input.advanced || input.model || !appliesNow(*action, input))
            continue;
        const QString value = choiceOf(*action, input);
        if (input.file) {
            if (!value.isEmpty())
                parts << QFileInfo(value).fileName();
        } else if (value != input.def) {
            QString shown = value;
            for (const ShownChoice &choice : choicesOf(*action, input))
                if (choice.value == value)
                    shown = choice.text;
            parts << (input.percent ? tr("%1 %2%").arg(input.label, shown) : tr("%1 %2", "an option and its value: Steps 8").arg(input.label, shown));
        }
    }
    if (action->row.seed && m_seedFixed)
        parts << tr("Seed %1").arg(m_seed);
    if (const QVariantMap model = modelInput(); !model.isEmpty() && !model.value(QStringLiteral("own")).toBool())
        parts << model.value(QStringLiteral("text")).toString();
    if (m_places->shown() && m_places->current() != QLatin1String("auto"))
        for (const QVariant &row : m_places->options())
            if (row.toMap().value(QStringLiteral("value")).toString() == m_places->current())
                parts << row.toMap().value(QStringLiteral("text")).toString();
    return parts.join(QStringLiteral(" · "));
}

QVariantList PhotoCraftPanel::variationRows() const {
    QVariantList rows;
    if (!deciding())
        return rows;
    const Variations &variations = m_state.last.variations;
    for (const Variation &item : variations.items) {
        const bool shown = item.index == variations.visible;
        const QString tip = item.seed >= 0 ? tr("Variation %1 of %2 · seed %3").arg(item.index).arg(variations.items.size()).arg(item.seed)
                                           : tr("Variation %1 of %2").arg(item.index).arg(variations.items.size());
        rows.append(QVariantMap{{"index", item.index},
                                {"seed", item.seed >= 0 ? tr("seed %1").arg(item.seed) : QString()},
                                {"preview", item.preview.isEmpty() ? QUrl() : QUrl::fromLocalFile(item.preview)},
                                {"shown", shown},
                                {"text", QString::number(item.index)},
                                {"tip", tip},
                                {"name", shown ? tr("Variation %1 of %2, shown").arg(item.index).arg(variations.items.size()) : tip}});
    }
    return rows;
}

QString PhotoCraftPanel::variationsTitle() const {
    if (!deciding())
        return {};
    const Variations &variations = m_state.last.variations;
    return tr("Variation %1 of %2").arg(variations.visible).arg(variations.items.size());
}

QString PhotoCraftPanel::settleWords() const {
    if (!settling())
        return {};
    switch (m_state.settle.kind) {
    case SettleKind::Pick: return tr("Showing variation %1…").arg(m_state.settle.index);
    case SettleKind::Keep: return tr("Keeping variation %1…").arg(m_state.settle.index);
    case SettleKind::KeepAll: return tr("Keeping all the variations…");
    case SettleKind::Discard: return tr("Discarding the variations…");
    }
    return {};
}

// What the chosen action asks of a selection is told to the state; the models of the action are asked again.
void PhotoCraftPanel::actionChanged() {
    m_historyStep = -1;
    dispatch(Event::ofNeed(selected() ? selected()->row.selection : Need::Required));
    readModels();
    emit changed();
}

void PhotoCraftPanel::selectAction(const QString &name) {
    if (running() || deciding() || name == action())
        return;
    for (const ShownAction &candidate : m_actions)
        if (candidate.row.name == name) {
            m_wanted = name;
            m_fileError.clear();
            saveChoice();
            actionChanged();
            forgetCaption();
            return;
        }
}

void PhotoCraftPanel::setInput(const QString &name, const QString &value) {
    const ShownAction *action = selected();
    if (!action || running() || deciding())
        return;
    for (const ShownInput &input : action->inputs) {
        if (input.name != name)
            continue;
        if (input.model) {
            // A file Fugue lists for this action, or "" for its own: nothing else is a choice.
            bool listed = value.isEmpty();
            for (const QVariant &row : modelChoices())
                listed = listed || row.toMap().value(QStringLiteral("value")).toString() == value;
            if (!listed)
                return;
            m_choices.insert(action->row.name + QLatin1Char('/') + name, value);
            readModels(); // another model is another set of files to have
            emit changed();
            return;
        }
        if (input.file) {
            // A picture's file: an absolute path or a file URL (the file dialog's answer), "" to take it away. It is taken into Fugue's inputs
            // folder as the window's Load Image takes a picture (storeImageFile), so a run may read it wherever it was. Kept across opens.
            const QString path = value.startsWith(QLatin1String("file:")) ? QUrl(value).toLocalFile() : value;
            if (!path.isEmpty() && !QDir::isAbsolutePath(path))
                return;
            const QString key = action->row.name + QLatin1Char('/') + name;
            m_fileError.clear();
            if (path.isEmpty()) {
                m_files.remove(key);
            } else if (const Result<QString> stored = storeImageFile(path, inputsDir(), FileRoots::forInputs())) {
                m_files.insert(key, stored.value());
            } else {
                m_fileError = tr("Could not take the picture: %1").arg(stored.error().message);
                emit changed();
                return;
            }
            saveChoice();
            emit changed();
            return;
        }
        if (input.numeric) {
            bool ok = false;
            const int number = value.trimmed().toInt(&ok);
            if (!ok || number < input.low || number > input.high)
                return; // not a number in range: the field keeps what it had
            m_choices.insert(action->row.name + QLatin1Char('/') + name, QString::number(number));
            emit changed();
            return;
        }
        for (const ShownChoice &choice : choicesOf(*action, input))
            if (choice.value == value) {
                m_choices.insert(action->row.name + QLatin1Char('/') + name, value);
                if (!input.fugueActions.isEmpty())
                    readModels(); // another method is another action, with its own models
                emit changed();
                return;
            }
    }
}

void PhotoCraftPanel::refreshActions() {
    abortActions();
    m_actionsFrom.clear();
    QTimer::singleShot(0, this, &PhotoCraftPanel::refresh);
}

void PhotoCraftPanel::abortActions() {
    m_actionsLimit.stop();
    dropProcess(m_actionsProcess);
}

void PhotoCraftPanel::requestActions() {
    m_actionsFrom = m_lookup.argv;
    m_listing = Listing::Loading;
    QProcess *process = makeProcess(false);
    m_actionsProcess = process;
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus how) {
        if (process == m_actionsProcess)
            endActions(code, how);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && process == m_actionsProcess)
            actionsFailed(process->errorString());
    });
    process->start(m_lookup.argv.first(), m_lookup.argv.mid(1) + QStringList{QStringLiteral("actions"), QStringLiteral("--json")});
    m_actionsLimit.start(kActionsLimitMs);
    emit changed();
}

void PhotoCraftPanel::endActions(int exitCode, QProcess::ExitStatus how) {
    QProcess *process = m_actionsProcess;
    const QByteArray out = process->readAllStandardOutput();
    const QByteArray err = process->readAllStandardError();
    abortActions();
    if (how != QProcess::NormalExit || exitCode != 0) {
        const QString said = oneLineOf(err);
        actionsFailed(said.isEmpty() ? tr("The companion ended with code %1.").arg(exitCode) : said);
        return;
    }
    QString why;
    const std::optional<QList<ActionRow>> rows = parseActions(out, &why);
    if (!rows) {
        actionsFailed(why);
        return;
    }
    m_rows = *rows;
    buildActions();
    m_listing = Listing::Ready;
    m_actionsWhy.clear();
    dispatch(Event::ofNeed(selected() ? selected()->row.selection : Need::Required));
    if (m_active)
        readModels();
    emit changed();
    requestStatus(); // the first status, now that the choice of action is known
}

void PhotoCraftPanel::rebuildRows() {
    if (m_listing != Listing::Ready || running() || deciding())
        return; // the list holds still while a run or its variations need their row
    buildActions();
    dispatch(Event::ofNeed(selected() ? selected()->row.selection : Need::Required));
}

void PhotoCraftPanel::buildActions() {
    m_actions = shownActions(m_rows);
    const bool route = std::any_of(m_rows.cbegin(), m_rows.cend(), [](const ActionRow &row) { return row.name == QLatin1String(kWorkflowRoute); });
    if (route && m_listOwn)
        m_actions += ownActions(m_listOwn(), m_rows, m_registry);
}

void PhotoCraftPanel::actionsFailed(const QString &why) {
    abortActions();
    m_rows.clear();
    m_actions.clear();
    m_listing = Listing::Failed;
    m_actionsWhy = tr("The companion's actions could not be read: %1").arg(why);
    actionChanged();
    requestStatus();
}

// --- the seed -----------------------------------------------------------------------------------------------------

void PhotoCraftPanel::setSeedText(const QString &digits) {
    if (running())
        return;
    if (digits.trimmed().isEmpty()) { // empty: random again
        if (m_seedFixed) {
            m_seedFixed = false;
            emit changed();
        }
        return;
    }
    bool ok = false;
    const qint64 typed = digits.trimmed().toLongLong(&ok);
    if (!ok || typed < 0)
        return; // not a seed: the field keeps what it had
    // Past the largest seed (the field takes 16 digits, 2^53 - 1 has 16): the largest, and the field shows it rather than a number never sent.
    const qint64 value = std::min(typed, kMaxSeed);
    if (value == m_seed && m_seedFixed && value == typed)
        return;
    m_seed = value;
    m_seedFixed = true;
    emit changed();
}

void PhotoCraftPanel::rollSeed() {
    if (running())
        return;
    m_seedFixed = true;
    m_seed = QRandomGenerator::global()->bounded(1, 2147483647);
    emit changed();
}

bool PhotoCraftPanel::stepSeed(int steps) {
    if (!m_seedFixed || running() || steps == 0)
        return false;
    const qint64 next = steppedSeed(m_seed, steps, seedRange(std::nullopt, std::nullopt));
    if (next == m_seed)
        return false;
    m_seed = next;
    emit changed();
    return true;
}

} // namespace fugue
