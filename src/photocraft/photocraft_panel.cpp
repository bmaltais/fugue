#include "photocraft/photocraft_panel.h"

#include <signal.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QProcessEnvironment>
#include <QRandomGenerator>

#include "canvas/canvas_actions.h"
#include "engine/list_map.h"
#include "photocraft/photocraft_json.h"

namespace fugue {

using namespace photocraft;

namespace {

constexpr int kStartGraceMs = 20000; // how long PhotoCraft may take to answer after `launch` has answered
constexpr int kFrameBox = 512;       // the largest side of a kept preview frame

// A name or a file that is the person's or the companion's, kept in place inside a sentence of another direction (first strong isolate).
QString isolated(const QString &text) { return QString(QChar(0x2068)) + text + QString(QChar(0x2069)); }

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

ModelsReadiness readinessOfAction(CanvasActions &actions, const QString &action) {
    ModelsReadiness out;
    for (const QVariant &row : actions.actions()) {
        const QVariantMap map = row.toMap();
        if (map.value(QStringLiteral("id")).toString() != action)
            continue;
        if (actions.downloading()) {
            out.kind = ModelsReadiness::Kind::Downloading;
            out.progress = actions.downloadText();
            return out;
        }
        if (map.value(QStringLiteral("broken")).toBool()) {
            out.kind = ModelsReadiness::Kind::Broken;
            out.reason = map.value(QStringLiteral("reason")).toString();
        } else if (map.value(QStringLiteral("packMissing")).toBool()) {
            out.kind = ModelsReadiness::Kind::Broken;
            out.reason = map.value(QStringLiteral("packText")).toString();
        } else if (map.value(QStringLiteral("missing")).toInt() > 0) {
            out.kind = ModelsReadiness::Kind::Missing;
            out.missing = map.value(QStringLiteral("missing")).toInt();
            out.size = map.value(QStringLiteral("size")).toString();
            out.license = actions.downloadLicense(action);
            out.canFetch = !map.value(QStringLiteral("download")).toString().isEmpty();
        } else {
            out.kind = ModelsReadiness::Kind::Ready;
        }
        return out;
    }
    out.kind = ModelsReadiness::Kind::Broken;
    out.reason = QObject::tr("Fugue has no action named %1.").arg(action);
    return out;
}

PhotoCraftPanel::PhotoCraftPanel(QObject *parent) : QObject(parent) {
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
    m_cancelLimit.setSingleShot(true);
    m_cancelLimit.setInterval(kCancelLimitMs);
    connect(&m_cancelLimit, &QTimer::timeout, this, [this] {
        if (m_fillProcess && m_fillProcess->processId() > 0)
            ::killpg(pid_t(m_fillProcess->processId()), SIGKILL); // asked to stop and did not
    });
}

PhotoCraftPanel::~PhotoCraftPanel() {
    m_poll.stop();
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
    for (QProcess *process : {m_statusProcess, m_launchProcess})
        if (process) {
            process->disconnect(this);
            process->kill();
            process->waitForFinished(1000);
        }
}

void PhotoCraftPanel::setPollInterval(int ms) { m_poll.setInterval(qMax(10, ms)); }

void PhotoCraftPanel::setReadiness(std::function<ModelsReadiness()> read, std::function<void()> fetch) {
    // Not read here: the models of every action are looked for on disk when somebody first looks, and the window may never be shown.
    m_readModels = std::move(read);
    m_fetchModels = std::move(fetch);
}

void PhotoCraftPanel::readinessChanged() {
    m_models = m_readModels ? m_readModels() : ModelsReadiness();
    emit changed();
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
    case Phase::Finished: return QStringLiteral("finished");
    }
    return {};
}

QString PhotoCraftPanel::statusLine() const {
    const StatusReply &status = m_state.status;
    switch (m_state.phase) {
    case Phase::Checking:
        return tr("Looking for PhotoCraft…");
    case Phase::Unavailable:
        return m_state.reason;
    case Phase::NotRunning:
        if (!m_state.launchError.isEmpty())
            return tr("PhotoCraft could not be started: %1").arg(m_state.launchError);
        // By the companion's code, in this window's own words. A code this version does not know, or none (an older companion), shows the
        // companion's reason as it is.
        if (status.code == QLatin1String("not_launched") || (status.reason.isEmpty() && status.code.isEmpty()))
            return tr("PhotoCraft is not running with Fugue.");
        if (status.code == QLatin1String("not_answering"))
            return tr("PhotoCraft is not answering.");
        if (status.code == QLatin1String("unsupported_version"))
            return tr("This version of PhotoCraft is not supported.");
        if (status.code == QLatin1String("refused"))
            return tr("PhotoCraft refused the request.");
        return status.reason.isEmpty() ? tr("PhotoCraft is not running with Fugue.") : status.reason;
    case Phase::Starting:
        return tr("Starting PhotoCraft…");
    case Phase::NoDocument:
    case Phase::NoSelection:
    case Phase::Ready:
    case Phase::Running:
    case Phase::Finished:
        break;
    }
    QStringList parts{status.version.isEmpty() ? tr("PhotoCraft") : tr("PhotoCraft %1").arg(status.version)};
    if (!status.document)
        parts << tr("no picture open");
    else {
        parts << isolated(status.document->name);
        parts << (status.selection ? tr("selection %1 × %2").arg(status.selection->width).arg(status.selection->height) : tr("nothing selected"));
    }
    return parts.join(QStringLiteral(" · "));
}

bool PhotoCraftPanel::statusIsProblem() const {
    return m_state.phase == Phase::Unavailable || m_state.phase == Phase::NotRunning;
}

QString PhotoCraftPanel::statusHint() const {
    if (m_state.phase == Phase::NotRunning && m_state.launchError.isEmpty()) {
        // The companion's own reason says more only for a PhotoCraft that is there but unusable in a way the window cannot word: a version it
        // does not support (which one), a refusal (what it said). The rest is worded by the code alone (and an unknown code shows the reason as
        // the status line itself).
        const StatusReply &status = m_state.status;
        const bool says = status.code == QLatin1String("refused") || status.code == QLatin1String("unsupported_version");
        return says ? status.reason : QString();
    }
    if (m_state.phase != Phase::Unavailable || m_lookup.found())
        return {};
    return hintToInstall(m_lookup);
}

QString PhotoCraftPanel::hintToInstall(const Lookup &lookup) const {
    switch (lookup.source) {
    case Source::Path:
        return tr("Install fugue-photocraft (github.com/bmaltais/fugue-photocraft) and put it on your PATH, or name its command in %1 (settings.json) or in %2.")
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
    case Source::Environment:
        return tr("%1 names “%2”, which is not there.").arg(QLatin1String(kEnvironmentVariable), lookup.program);
    case Source::Setting:
        return tr("%1 names “%2”, which is not there.").arg(QLatin1String(kSettingKey), lookup.program);
    }
    return {};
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
    case Phase::Running: return tr("A fill is going.");
    case Phase::Finished: return tr("Reading PhotoCraft again…");
    case Phase::Ready: break;
    }
    if (m_fillProcess)
        return tr("The last fill is still finishing.");
    switch (m_models.kind) {
    case ModelsReadiness::Kind::Missing: return tr("Get the models first.");
    case ModelsReadiness::Kind::Downloading: return tr("The models are downloading.");
    case ModelsReadiness::Kind::Broken: return m_models.reason.isEmpty() ? tr("Generative fill cannot run.") : m_models.reason;
    case ModelsReadiness::Kind::Unknown:
    case ModelsReadiness::Kind::Ready: break;
    }
    if (m_prompt.trimmed().isEmpty())
        return tr("Describe what to put in the selection.");
    return {};
}

void PhotoCraftPanel::setPrompt(const QString &text) {
    if (text == m_prompt)
        return;
    m_prompt = text;
    emit changed();
}

QString PhotoCraftPanel::seedText() const { return m_seedFixed ? QString::number(m_seed) : QString(); }

QVariantMap PhotoCraftPanel::seedSteps() const {
    if (!m_seedFixed || running())
        return {{"shown", false}, {"down", false}, {"up", false}};
    const SeedRange range = seedRange(std::nullopt, std::nullopt);
    return {{"shown", true}, {"down", m_seed > range.low}, {"up", m_seed < range.high}};
}

QString PhotoCraftPanel::runWords() const {
    if (!running())
        return {};
    const Running &run = m_state.run;
    if (run.cancelling)
        return tr("Cancelling…");
    switch (run.step) {
    case Step::HandingOut: return tr("Sending the picture…");
    case Step::Generating:
        // The companion's count is an estimate and may be missing: a step is said only with its total.
        return run.of > 0 && run.at > 0 ? tr("Fugue is working · step %1 of %2").arg(run.at).arg(run.of) : tr("Fugue is working…");
    case Step::HandingBack: return tr("Placing the layer…");
    }
    return {};
}

qreal PhotoCraftPanel::progress() const {
    if (!running() || m_state.run.step != Step::Generating || m_state.run.of <= 0)
        return -1;
    return qBound<qreal>(0, qreal(m_state.run.at) / m_state.run.of, 1);
}

QUrl PhotoCraftPanel::preview() const {
    return running() && !m_frameFile.isEmpty() ? QUrl::fromLocalFile(m_frameFile) : QUrl();
}

QString PhotoCraftPanel::resultKind() const {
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
    case Outcome::Done: {
        const QString seconds = QString::number(last.seconds.total(), 'f', 1);
        return last.layer.isEmpty() ? tr("Added a layer · %1 s").arg(seconds) : tr("Added layer “%1” · %2 s").arg(isolated(last.layer), seconds);
    }
    case Outcome::Failed:
        return last.reason.isEmpty() ? tr("The fill did not finish.") : last.reason;
    case Outcome::Cancelled:
        return tr("Cancelled. The picture is as it was.");
    }
    return {};
}

QString PhotoCraftPanel::modelsKind() const {
    switch (m_models.kind) {
    case ModelsReadiness::Kind::Unknown: return QStringLiteral("unknown");
    case ModelsReadiness::Kind::Ready: return QStringLiteral("ready");
    case ModelsReadiness::Kind::Missing: return QStringLiteral("missing");
    case ModelsReadiness::Kind::Downloading: return QStringLiteral("downloading");
    case ModelsReadiness::Kind::Broken: return QStringLiteral("broken");
    }
    return {};
}

QString PhotoCraftPanel::modelsText() const {
    switch (m_models.kind) {
    case ModelsReadiness::Kind::Unknown:
        return {};
    case ModelsReadiness::Kind::Ready:
        return tr("The models for Generative fill are here.");
    case ModelsReadiness::Kind::Missing: {
        QString text = tr("Generative fill needs %n models, %1.", "", m_models.missing).arg(m_models.size);
        if (!m_models.license.isEmpty())
            text += QLatin1Char(' ') + m_models.license;
        return text;
    }
    case ModelsReadiness::Kind::Downloading:
        return tr("Downloading %1").arg(m_models.progress);
    case ModelsReadiness::Kind::Broken:
        return m_models.reason;
    }
    return {};
}

bool PhotoCraftPanel::canGetReady() const {
    return m_models.kind == ModelsReadiness::Kind::Missing && m_models.canFetch && static_cast<bool>(m_fetchModels);
}

// --- the state ----------------------------------------------------------------------------------------------------

void PhotoCraftPanel::dispatch(const Event &event) {
    const State before = m_state;
    const State next = transition(before, event);
    if (sameState(before, next))
        return;
    m_state = next;
    emit changed();
    if (before.phase == Phase::Running && next.phase == Phase::Finished) {
        emit finished(resultKind());
        // PhotoCraft is read again at once: the picture and the selection may have changed under the fill.
        QTimer::singleShot(0, this, &PhotoCraftPanel::requestStatus);
    }
}

void PhotoCraftPanel::setActive(bool active) {
    if (active == m_active)
        return;
    m_active = active;
    if (active) {
        m_poll.start();
        QTimer::singleShot(0, this, &PhotoCraftPanel::refresh);
        if (m_readModels)
            m_models = m_readModels(); // the first time somebody looks
    } else {
        m_poll.stop();
    }
    emit changed();
}

void PhotoCraftPanel::refresh() {
    if (m_statusProcess || m_launchProcess || running())
        return;
    requestStatus();
}

QProcess *PhotoCraftPanel::makeProcess(bool ownGroup) {
    auto *process = new QProcess(this);
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    // The companion runs this Fugue, not an older one that happens to be on PATH.
    environment.insert(QStringLiteral("FUGUE_BIN"), m_fugueBin.isEmpty() ? QCoreApplication::applicationFilePath() : m_fugueBin);
    process->setProcessEnvironment(environment);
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
    if (gone->state() != QProcess::NotRunning)
        gone->kill();
    gone->deleteLater();
}

bool PhotoCraftPanel::askFor() {
    m_lookup = findCompanion(qEnvironmentVariable(kEnvironmentVariable), m_setting ? m_setting() : QString(), m_searchPaths);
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
    if (m_statusProcess || m_launchProcess || running())
        return;
    if (!askFor())
        return;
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
        dispatch(Event::ofText(Ev::StatusFailed, tr("PhotoCraft could not be asked: %1").arg(why)));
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
        dispatch(Event::ofText(Ev::StatusFailed, tr("PhotoCraft could not be asked: %1")
                                                      .arg(said.isEmpty() ? tr("The companion ended with code %1.").arg(exitCode) : said)));
        return;
    }
    QString why;
    const std::optional<StatusReply> reply = parseStatus(out, &why);
    if (!reply) {
        dispatch(Event::ofText(Ev::StatusFailed, tr("PhotoCraft could not be asked: %1").arg(why)));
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
    if (m_state.phase != Phase::NotRunning || m_launchProcess)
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

bool PhotoCraftPanel::generate() {
    if (!canGenerate())
        return false;
    abortStatus();
    if (!askFor())
        return false;
    QStringList arguments{QStringLiteral("fill"), QStringLiteral("--prompt"), m_prompt.trimmed()};
    if (m_seedFixed)
        arguments << QStringLiteral("--seed") << QString::number(m_seed);
    arguments << QStringLiteral("--json");
    m_fillBuffer.clear();
    m_fillErr.clear();
    m_cancelAsked = false;
    dropFrames();
    dispatch(Event::plain(Ev::FillStart));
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
    dispatch(parsed.event);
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
        m_fetchModels();
}

void PhotoCraftPanel::showSavedFile() {
    const QString saved = m_state.last.savedTo;
    if (saved.isEmpty())
        return;
    const QFileInfo info(saved);
    const QUrl folder = QUrl::fromLocalFile(info.isDir() ? info.absoluteFilePath() : info.absolutePath());
    if (m_opener)
        m_opener(folder);
    else
        QDesktopServices::openUrl(folder);
}

// --- the seed -----------------------------------------------------------------------------------------------------

void PhotoCraftPanel::setSeedMode(const QString &mode) {
    const bool fixed = mode == QLatin1String("fixed");
    if (running() || (mode != QLatin1String("fixed") && mode != QLatin1String("random")) || fixed == m_seedFixed)
        return;
    m_seedFixed = fixed;
    if (fixed && m_seed == 0)
        m_seed = QRandomGenerator::global()->bounded(1, 2147483647); // the field shows a number to start from
    emit changed();
}

void PhotoCraftPanel::setSeedText(const QString &digits) {
    if (!m_seedFixed || running())
        return;
    bool ok = false;
    const qint64 value = digits.trimmed().toLongLong(&ok);
    if (!ok || value < 0 || value > kMaxSeed)
        return; // not a seed: the field keeps what it had
    if (value == m_seed)
        return;
    m_seed = value;
    emit changed();
}

void PhotoCraftPanel::rollSeed() {
    if (!m_seedFixed || running())
        return;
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
