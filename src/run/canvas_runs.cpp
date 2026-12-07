#include "run/canvas_runs.h"

#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QFileInfo>
#include <QSizeF>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/budget_check.h"
#include "engine/cost_estimate.h"
#include "engine/file_roots.h"
#include "engine/freeze.h"
#include "engine/groups.h"
#include "engine/media.h"
#include "engine/paths.h"
#include "engine/run_times.h"
#include "nodes/picture_sizes.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "workflow/workflows.h"

namespace fugue {

namespace {

QString topOf(const QString &path) { return path.section('/', 0, 0); }

// The path ids from the outermost group instance down to the node: "g7", "g7/inner3",
// "g7/inner3/s2". Each level keeps its own view, so a group shows what its inside does and,
// entered, its inner nodes show their own.
// "1024 \u00d7 1024", how a picture's size reads on a node (a measured one in its chip, a predicted one in its footer).
QString sizeText(int width, int height) { return QStringLiteral("%1 \u00d7 %2").arg(width).arg(height); }

// Whole gigabytes from 10 up, one decimal below (the estimate is about a tenth either way).
QString gbText(double mb) {
    const double value = mb / 1024.0;
    return value >= 10 ? QString::number(qRound(value)) : QString::number(value, 'f', 1);
}

// A path under the home folder as "~/...", as a person reads it.
QString tildePath(const QString &path) {
    const QString home = QDir::homePath();
    return path == home ? QStringLiteral("~") : path.startsWith(home + QLatin1Char('/')) ? QLatin1Char('~') + path.mid(home.size()) : path;
}

// The size a node's check predicted for its picture (#601): `sizes` is {"<output>": [width, height]}. The output the node is
// known by, the picture first, then the latent, then a mask; none when it predicted nothing.
QString predictedText(const QJsonObject &sizes) {
    for (const char *port : {"image", "latent", "mask"}) {
        const QJsonArray size = sizes.value(QLatin1String(port)).toArray();
        if (size.size() == 2 && size.at(0).toInt() > 0 && size.at(1).toInt() > 0)
            return sizeText(size.at(0).toInt(), size.at(1).toInt());
    }
    return {};
}

// How much of a text being written its card's overlay gets: more than it can show, and little to lay out ten times a second.
constexpr qsizetype kLiveTextShown = 1200;

QStringList levelsOf(const QString &path) {
    QStringList levels;
    const QStringList parts = path.split('/');
    for (qsizetype i = 1; i <= parts.size(); ++i)
        levels << QStringList(parts.mid(0, i)).join('/');
    return levels;
}

// The errors of 8.5: nothing can serve the node's capability, its model is not running or
// missing, its provider cannot be reached or is not configured. The node shows what is
// missing and how to fix it.
bool cannotRunNow(const Error &error) {
    static const QStringList codes{"capability_unavailable", "model_not_running", "model_missing",
                                   "provider_unreachable", "unknown_provider"};
    return codes.contains(error.code);
}

// What a node says of an error: its message, and for the errors of 8.5 the fix too.
QString shownMessage(const Error &error) {
    if (!cannotRunNow(error) || error.hint.isEmpty())
        return error.message;
    return error.message + QLatin1Char(' ') + error.hint;
}

// The image in a slot that shows text: one transparent pixel.
constexpr const char *kBlank = "data:image/png;base64,"
                               "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNkYAAAAAYAAjCB0C8AAAAASUVORK5CYII=";

// The player of a video or a sound, from its thumbnail (run_service's mediaLabel): what the node's MediaView plays, and for a
// video the frames and rate Video Frame's face counts with (engine/frame_pick.h).
QVariantMap playerOf(const QJsonObject &thumbnail) {
    return {{"type", thumbnail.value("type").toString()},
            {"url", QUrl::fromLocalFile(thumbnail.value("mediaPath").toString()).toString()},
            {"label", thumbnail.value("label").toString()},
            {"width", thumbnail.value("width").toInt()},
            {"height", thumbnail.value("height").toInt()},
            {"duration", thumbnail.value("duration").toDouble()},
            {"frames", thumbnail.value("frames").toInteger()},
            {"fps", thumbnail.value("fps").toDouble()}};
}

bool isImagePath(const QString &path) {
    static const QStringList extensions{"png", "jpg", "jpeg", "webp", "gif", "bmp", "tif", "tiff", "avif"};
    return extensions.contains(QFileInfo(path).suffix().toLower());
}

// The last value on an output port as its chip shows it (docs/canvas-look.md 4.5): numbers,
// on/off and the first line of a text. Media and resources have their own displays.
QString chipText(const QJsonValue &value) {
    if (value.isBool())
        return value.toBool() ? CanvasRuns::tr("on") : CanvasRuns::tr("off");
    if (value.isDouble()) {
        const double d = value.toDouble();
        if (std::abs(d) < 9007199254740992.0 && d == std::floor(d))
            return QString::number(qint64(d));
        return QString::number(d, 'g', 6);
    }
    if (value.isString()) {
        const QString line = value.toString().section('\n', 0, 0);
        return line.size() > 40 ? line.left(39) + QChar(0x2026) : line;
    }
    return {};
}

// The longest text kept whole per output (the text window shows it; the card's slot keeps its own, shorter excerpt).
constexpr int maxResultText = 200000;

// The output a list result is shown from: the picture outputs' order of the single value (image, file, then any), else the first list
// of values, when the item events told of as many (`told`). `key` is empty when the event holds no list of two or more items.
struct ListOf {
    QString key;
    QJsonArray values;     // the output's items
    QJsonArray thumbnails; // theirs, in the same order (empty when none has one)
};

ListOf listOf(const QJsonObject &event, int told) {
    const QJsonObject thumbnails = event.value("itemThumbnails").toObject();
    QStringList order{"image", "file"};
    for (const QString &key : thumbnails.keys())
        order << key;
    for (const QString &key : std::as_const(order))
        if (thumbnails.contains(key)) {
            const QJsonArray values = event.value("outputs").toObject().value(key).toArray();
            const QJsonArray shown = event.value("shown").toObject().value(key).toArray();
            const QJsonArray &use = values.size() >= 2 ? values : shown;
            if (use.size() >= 2)
                return {key, use, thumbnails.value(key).toArray()};
        }
    for (const char *part : {"outputs", "shown"}) {
        const QJsonObject values = event.value(QLatin1String(part)).toObject();
        for (auto it = values.begin(); it != values.end(); ++it)
            // Only a list the node's own item events told of (`told` items): an array on a node with a single output is not its items.
            if (it.value().isArray() && it.value().toArray().size() >= 2 && it.value().toArray().size() == told)
                return {it.key(), it.value().toArray(), {}};
    }
    return {};
}

} // namespace

namespace {
// The seed literals of a document's top-level nodes, {node: {input: number}}: what an Increment (or fixed) seed holds, which a run does not
// record in `auto` (a randomized one it does).
QJsonObject seedLiterals(const Document &document, const Registry *registry) {
    QJsonObject all;
    if (!registry)
        return all;
    for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it) {
        const NodeType *type = registry->nodeTypeFor(it->type, it->version.major);
        if (!type)
            continue;
        QJsonObject inputs;
        for (const InputSpec &spec : type->inputs) {
            const InputValue value = it->inputs.value(spec.name);
            if (spec.widget() == QLatin1String("seed") && value.kind() == InputValue::Kind::Literal && value.literal().isDouble())
                inputs.insert(spec.name, value.literal());
        }
        if (!inputs.isEmpty())
            all.insert(it.key(), inputs);
    }
    return all;
}
} // namespace

CanvasRuns::CanvasRuns(CanvasModel *canvas, Workflows *workflows, RunService *service, const Registry *registry,
                       QObject *parent)
    : QObject(parent), m_canvas(canvas), m_workflows(workflows), m_service(service), m_registry(registry) {
    connect(m_service, &RunService::filePreviewed, this, &CanvasRuns::onFilePreviewed);
    // A new document's cards are made while its reset is under way, before documentReset says
    // so (showTab), so they are counted from the reset's start.
    connect(m_canvas->nodes(), &QAbstractItemModel::modelAboutToBeReset, this, [this] { m_rowsMade.clear(); });
    connect(m_canvas, &CanvasModel::rowsMade, this, [this](const QString &node) {
        m_rowsMade.insert(node);
        requestInputPreview(keyFor(node));
    });
    connect(m_service, &RunService::event, this, &CanvasRuns::onEvent);
    connect(m_service, &RunService::checked, this, &CanvasRuns::onChecked);
    using Kind = QuestionLedger::Kind;
    connect(m_service, &RunService::remoteConsentNeeded, this, [this](const QString &run, const QJsonArray &services, int revision) {
        m_questions.offer(Kind::Remote, run, services, revision);
    });
    connect(m_service, &RunService::budgetQuestionNeeded, this, [this](const QString &run, const QJsonArray &services, int revision) {
        m_questions.offer(Kind::Budget, run, services, revision);
    });
    connect(m_service, &RunService::addonQuestionNeeded, this, [this](const QString &run, const QString &text, int revision) {
        m_questions.offer(Kind::Addon, run, QJsonObject{{"text", text}}, revision);
    });
    connect(m_service, &RunService::hostDownloadsNeeded, this, [this](const QString &run, const QJsonObject &plan, int revision) {
        m_questions.offer(Kind::Download, run, plan, revision);
    });
    connect(m_service, &RunService::event, this, [this](const QString &run, const QJsonObject &event) {
        const QString kind = event.value("event").toString();
        if (kind == QLatin1String("run.downloading"))
            m_questions.noteDownloading(run, event);
        else if (kind == QLatin1String("run.queued") || kind == QLatin1String("run.started"))
            m_questions.leftWaiting(run); // on its way: the download question is over
        else if (kind == QLatin1String("run.done"))
            m_questions.finished(run); // a run that ended without an answer (cancelled while it waited) takes its questions away
    });
    connect(&m_questions, &QuestionLedger::changed, this, [this](Kind kind) {
        switch (kind) {
        case Kind::Remote:
            emit remoteQuestionChanged();
            break;
        case Kind::Budget:
            emit budgetQuestionChanged();
            break;
        case Kind::Download:
            emit downloadQuestionChanged();
            break;
        case Kind::Addon:
            emit addonQuestionChanged();
            break;
        }
    });
    for (const auto signal : {&CanvasRuns::remoteQuestionChanged, &CanvasRuns::budgetQuestionChanged, &CanvasRuns::downloadQuestionChanged, &CanvasRuns::addonQuestionChanged})
        connect(this, signal, this, &CanvasRuns::askingChanged);
    connect(this, &CanvasRuns::askingChanged, this, &CanvasRuns::runTimeChanged); // runTime() says "waiting for your answer"
    m_checkTimer.setSingleShot(true);
    m_checkTimer.setInterval(300);
    connect(&m_checkTimer, &QTimer::timeout, this, &CanvasRuns::checkNow);
    m_clockTimer.setInterval(1000);
    connect(&m_clockTimer, &QTimer::timeout, this, &CanvasRuns::tickClock);
    m_progressTimer.setSingleShot(true);
    m_progressTimer.setInterval(33);
    connect(&m_progressTimer, &QTimer::timeout, this, &CanvasRuns::flushProgress);
    m_textTimer.setSingleShot(true);
    m_textTimer.setInterval(100); // at most ten redraws a second, whatever how many nodes write
    connect(&m_textTimer, &QTimer::timeout, this, &CanvasRuns::flushText);
    connect(m_canvas, &CanvasModel::edited, this, [this] {
        TabRuns &runs = m_tabs[currentTab()];
        ++runs.edits;
        runs.checkKeys.clear(); // of the document before the edit
        scheduleCheck(true);
        refreshInputs();
    });
    // A wire added or removed shifts the rows the running dots point at: they are made again.
    for (auto signal : {&QAbstractItemModel::rowsInserted, &QAbstractItemModel::rowsRemoved})
        connect(m_canvas->links(), signal, this, [this] { if (!m_running.isEmpty()) emit runningNodesChanged(); });
    connect(m_canvas->links(), &QAbstractItemModel::modelReset, this, [this] { if (!m_running.isEmpty()) emit runningNodesChanged(); });
    // The picture mode changed (Settings, the View menu): the slots come or go.
    connect(m_canvas, &CanvasModel::pictureModeChanged, this, &CanvasRuns::refreshInputs);
    // The card shows another item of a list result: its slot is that item's (12.7).
    connect(m_canvas, &CanvasModel::itemChanged, this, [this](const QString &node) { show(m_shownTab, keyFor(node)); });
    connect(m_canvas, &CanvasModel::documentReset, this, &CanvasRuns::showTab);
    // The documents hold the results they are frozen to (10.4 has the table). Nothing here can fail an edit: what cannot be written is left.
    connect(m_canvas, &CanvasModel::frozenKeysJoined, this, [this](const QSet<QString> &keys) { holdFrozen(m_workflows->current(), keys); });
    connect(m_workflows, &Workflows::currentChanged, this, [this](int, int index) {
        if (index >= 0)
            holdFrozen(index, m_workflows->frozenKeysOf(index)); // a document opened, among them
    });
    connect(m_workflows, &Workflows::tabSaved, this, [this](int index) {
        ResultCache cache(m_service->cacheRoot());
        const Holder holder = m_workflows->holderOf(index);
        QSet<QString> keys;
        for (int i = 0; i < m_workflows->count(); ++i) // another tab may have the file open (Save As over it)
            if (m_workflows->holderOf(i).id == holder.id)
                keys.unite(m_workflows->frozenKeysOf(i));
        letGoExcept(cache, untitledHolder(tabId(index)), settleHolder(cache, holder, keys));
    });
    connect(m_workflows, &Workflows::holderRenamed, this, [this](const Holder &was, const Holder &now) {
        ResultCache cache(m_service->cacheRoot());
        moveHolder(cache, was, now);
    });
    for (int i = 0; i < m_workflows->count(); ++i)
        holdFrozen(i, m_workflows->frozenKeysOf(i));
    connect(m_workflows, &Workflows::currentChanged, this, &CanvasRuns::showTab);
    // A closed tab keeps no mark; the tabs opened, closed or moved change the map.
    connect(m_workflows, &Workflows::tabClosed, this, [this](const QString &id) { m_endedMark.remove(id); });
    connect(m_workflows, &Workflows::tabsChanged, this, &CanvasRuns::noteTabStates);
    showTab();
}

CanvasRuns::~CanvasRuns() = default;

void CanvasRuns::setError(NodeView &view, const Error &error, const QString &path, bool inner) const {
    const QString prefix = inner ? path + QStringLiteral(": ") : QString();
    view.fromCheck = false; // a run's error; onChecked marks the ones a check made
    view.error = prefix + shownMessage(error);
    view.errorDetail.clear();
    view.pack.clear();
    if (error.code != QLatin1String("unknown_node_type") || error.pack.isEmpty())
        return;
    // A node of a pack that is not installed: the card says which pack, in words; the technical
    // text, with the inner node's id, is the tooltip's.
    const QVariantMap need = m_workflows->packNeed(error.pack);
    if (need.isEmpty())
        return;
    view.errorDetail = prefix + error.message + (error.hint.isEmpty() ? QString() : QLatin1Char(' ') + error.hint);
    view.error = need.value("text").toString();
    view.pack = QVariantMap{{"id", need.value("id")}, {"name", need.value("name")},
                            {"text", need.value("text")}, {"installable", need.value("installable")}};
}

void CanvasRuns::registerCommands(CommandRegistry &commands) {
    m_commands = &commands;
    commands.setHandler(QStringLiteral("run.start"), [this] { start(false); });
    commands.setHandler(QStringLiteral("run.start-first"), [this] { start(true); });
    commands.setHandler(QStringLiteral("run.to-here"), [this] { runToSelected(); });
    commands.setHandler(QStringLiteral("run.from-here"), [this] { runFromSelected(); });
    commands.setHandler(QStringLiteral("run.cancel"), [this] { cancel(); });
    commands.setHandler(QStringLiteral("node.freeze"), [this] { toggleFreeze(); });
    commands.setLabelWhen(QStringLiteral("node.freeze"), [this] { return freezeThaws() ? QString::fromUtf8(QT_TRANSLATE_NOOP("Command", "Unfreeze")) : QString(); });
    setContext();
}

QString CanvasRuns::tabId(int index) const { return m_workflows->tabs().value(index).toMap().value("id").toString(); }

void CanvasRuns::holdFrozen(int index, const QSet<QString> &keys) const {
    if (index < 0 || keys.isEmpty())
        return;
    const Holder holder = m_workflows->holderOf(index);
    ResultCache cache(m_service->cacheRoot());
    for (const QString &key : keys)
        cache.hold(key, holder); // no record: nothing to hold, and the run warns
}

CanvasRuns::FreezePlan CanvasRuns::freezePlan() const {
    FreezePlan plan;
    const TabRuns runs = m_tabs.value(currentTab());
    const ResultCache cache(m_service->cacheRoot());
    const Document whole = m_canvas->document();
    const Document shown = m_canvas->scopeDocument();
    for (const QString &id : m_canvas->selectedIds()) {
        const Node node = shown.graph.nodes.value(id);
        if (!node.frozen.isEmpty()) {
            plan.frozen << id;
            if (frozenIsThere(node.frozen, recordType(node, m_registry), cache))
                continue; // its result is gone: it can be frozen again
        }
        const QString path = keyFor(id);
        const FreezeChoice choice = chooseFreeze({&whole, path, runs.nodes.value(path).key, runs.checkKeys.value(path)}, m_registry, cache);
        if (choice.ok()) {
            plan.freeze.insert(id, choice.key);
        } else {
            const QString words = QCoreApplication::translate("Freeze", choice.words.toUtf8().constData());
            plan.refused << (choice.host.isEmpty() ? words : words.arg(choice.host));
        }
    }
    return plan;
}

bool CanvasRuns::freezeThaws() const {
    const Document shown = m_canvas->scopeDocument();
    const QStringList ids = m_canvas->selectedIds();
    // Nothing is read for a selection with no frozen node.
    return std::any_of(ids.cbegin(), ids.cend(), [&](const QString &id) { return !shown.graph.nodes.value(id).frozen.isEmpty(); }) &&
           freezePlan().thaws();
}

void CanvasRuns::toggleFreeze() {
    if (currentTab().isEmpty() || m_canvas->selectedIds().isEmpty())
        return;
    const FreezePlan plan = freezePlan();
    if (plan.thaws()) {
        QMap<QString, QString> thaw;
        for (const QString &id : plan.frozen)
            thaw.insert(id, QString());
        m_canvas->setFrozenKeys(thaw, tr("Unfreeze"));
        return;
    }
    m_canvas->setFrozenKeys(plan.freeze, tr("Freeze"));
    if (plan.refused.isEmpty())
        return;
    // One node: its own words. Several: how many could not, and the first reason.
    m_workflows->notify(m_canvas->selectedIds().size() == 1 ? plan.refused.first()
                                                            : tr("%n nodes could not be frozen. %1", nullptr, int(plan.refused.size())).arg(plan.refused.first()));
}

QString CanvasRuns::currentTab() const {
    return m_workflows->tabs().value(m_workflows->current()).toMap().value("id").toString();
}

QString CanvasRuns::start(bool first) { return startRun({}, first); }

QString CanvasRuns::runToSelected() {
    const QStringList selected = m_canvas->selectedIds();
    return selected.size() == 1 ? startRun(keyFor(selected.first()), false) : QString();
}

QString CanvasRuns::runFromSelected() {
    const QStringList selected = m_canvas->selectedIds();
    return selected.size() == 1 ? startRun({}, false, keyFor(selected.first())) : QString();
}

QString CanvasRuns::startRun(const QString &target, bool first, const QString &from, const QList<InputOverride> &extra,
                             const QJsonObject &resolved, bool once) {
    const QString tab = currentTab();
    if (tab.isEmpty())
        return {};
    // Run from here: what to hold is worked out once for the batch (a compile); each run holds it in the document as it is then.
    WidgetEdit::HeldSeeds held;
    if (!from.isEmpty()) {
        // "Seed used" as each node showed it last, by path id: the nodes inside groups too.
        const QHash<QString, NodeView> &views = m_tabs[tab].nodes;
        // A Continue knows what the paused run drew (node.waiting's `auto`), also for a node with no seed output (a Sampler).
        const auto seedUsed = [&views, &resolved](const QString &path, const QString &input) -> std::optional<double> {
            if (const QJsonValue drawn = resolved.value(path).toObject().value(input); drawn.isDouble())
                return drawn.toDouble();
            bool ok = false;
            const double seed = views.value(path).values.value(input).toString().toDouble(&ok);
            return ok ? std::optional<double>(seed) : std::nullopt;
        };
        held = m_canvas->widgets()->seedsToHold(from, seedUsed);
    }
    // The last run's mark goes with the person's next start; the later runs of a batch, queued at once, are not "the next start".
    m_endedMark.remove(tab);
    QString firstId;
    const int runs = once ? 1 : m_batch; // a Continue is one run, whatever the batch
    const QString batch = runs > 1 ? newRunId() : QString(); // the runs of one click are alike: one question about the month's budget covers them
    for (int i = 0; i < runs; ++i) {
        const QString id = startOne(tab, target, first, from, held, extra, batch, runs);
        if (firstId.isEmpty())
            firstId = id;
    }
    return firstId;
}

// The hashes written in a Choose Images node's `picks`.
QStringList CanvasRuns::picksOf(const QString &row) const {
    QStringList picks;
    for (const QJsonValue &pick : QJsonDocument::fromJson(m_canvas->widgets()->value(row, QStringLiteral("picks")).toString().toUtf8()).array())
        picks << pick.toString();
    return picks;
}

bool CanvasRuns::togglePick(const QString &row, int index) {
    const QString tab = currentTab();
    const QString key = keyFor(row);
    const auto found = m_tabs.value(tab).nodes.constFind(key);
    if (found == m_tabs.value(tab).nodes.constEnd() || found->state != QLatin1String("waiting")
        || m_nodeInfo.value(key).waits != QLatin1String("choose") || index < 0 || index >= found->items.size() || found->items.at(index).hash.isEmpty())
        return false;
    const QString hash = found->items.at(index).hash;
    QStringList picks = picksOf(row);
    if (!picks.removeOne(hash))
        picks << hash;
    // Only the hashes of what the node holds are kept, so the answer does not collect the pictures of old runs.
    picks.erase(std::remove_if(picks.begin(), picks.end(), [&](const QString &pick) { return !found->held.contains(pick); }), picks.end());
    picks.removeDuplicates();
    const QString written = m_canvas->widgets()->setText(row, QStringLiteral("picks"), QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(picks)).toJson(QJsonDocument::Compact)));
    if (!written.isEmpty())
        return false;
    show(tab, key);
    return true;
}

QString CanvasRuns::continueNode(const QString &row) {
    const QString tab = currentTab();
    const QString key = keyFor(row);
    const auto found = m_tabs.value(tab).nodes.constFind(key);
    const QString waits = m_nodeInfo.value(key).waits;
    if (found == m_tabs.value(tab).nodes.constEnd() || found->state != QLatin1String("waiting") || waits.isEmpty() || found->held.isEmpty())
        return {};
    if (waits != QLatin1String("choose")) { // Pause, and Video Frame with its frame picked on its face: the value it holds is approved
        if (!m_canvas->widgets()->setText(row, QStringLiteral("approved"), found->held.first()).isEmpty())
            return {};
    } else {
        QStringList picks = picksOf(row);
        picks.erase(std::remove_if(picks.begin(), picks.end(), [&](const QString &pick) { return !found->held.contains(pick); }), picks.end());
        if (picks.isEmpty() && found->held.size() == 1)
            picks = found->held; // one picture: nothing to choose, Continue takes it
        if (picks.isEmpty())
            return {};
        if (!m_canvas->widgets()->setText(row, QStringLiteral("picks"), QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(picks)).toJson(QJsonDocument::Compact))).isEmpty())
            return {};
    }
    // Run from here on the node, with the seeds before it held (3.4) and the node told to use the answer written in it, for this run only.
    // What the paused run drew before the node is written back as overrides too, so the pictures looked at are the ones that go on. The
    // canvas is where the person edits, so only what is still as it was at the pause is held: a randomized seed that is still Auto, a
    // seed literal (Increment) that has not changed since, and a node that is still there. A seed the person changed takes effect, the
    // pictures change, and the node waits again.
    const Document doc = m_canvas->document();
    const QJsonObject nowSeeds = seedLiterals(doc, m_registry);
    QJsonObject hold;
    const auto put = [&](const QString &path, const QString &input, const QJsonValue &value) {
        QJsonObject inputs = hold.value(path).toObject();
        inputs.insert(input, value);
        hold.insert(path, inputs);
    };
    for (auto node = found->resolved.begin(); node != found->resolved.end(); ++node) {
        const QString top = node.key().section(QLatin1Char('/'), 0, 0);
        if (!doc.graph.nodes.contains(top))
            continue; // the node is gone (grouped, deleted): an override for it would fail the compile
        const QJsonObject inputs = node.value().toObject();
        for (auto input = inputs.begin(); input != inputs.end(); ++input) {
            if (node.key() == top && doc.graph.nodes.value(top).inputs.value(input.key()).kind() != InputValue::Kind::Auto)
                continue; // no longer randomized: the person's value (or an Increment's, below) is the one
            put(node.key(), input.key(), input.value());
        }
    }
    for (auto node = found->sent.begin(); node != found->sent.end(); ++node) {
        const QJsonObject inputs = node.value().toObject();
        for (auto input = inputs.begin(); input != inputs.end(); ++input) {
            const QJsonValue then = found->atPause.value(node.key()).toObject().value(input.key());
            const QJsonValue now = nowSeeds.value(node.key()).toObject().value(input.key());
            if (!now.isUndefined() && now == then)
                put(node.key(), input.key(), input.value());
        }
    }
    QList<InputOverride> given;
    for (auto node = hold.begin(); node != hold.end(); ++node) {
        const QJsonObject inputs = node.value().toObject();
        for (auto input = inputs.begin(); input != inputs.end(); ++input)
            given.append(InputOverride{node.key(), input.key(), InputValue::fromJson(input.value())});
    }
    given.append(InputOverride{key, QStringLiteral("resume"), InputValue::literal(QStringLiteral("stored"))});
    // The node leaves "waiting" at once: its Continue is gone until the run says where it is (a second press starts nothing), and comes
    // back when the run ends without a word from the node.
    TabRuns &runs = m_tabs[tab];
    runs.nodes[key].state = QStringLiteral("stale");
    m_startingContinue = true;
    const QString id = startRun({}, false, key, given, hold, true);
    m_startingContinue = false;
    runs.nodes[key].continuing = id;
    show(tab, key);
    noteWaiting();
    return id;
}

int CanvasRuns::waitingCount() const {
    int count = 0;
    const TabRuns runs = m_tabs.value(m_shownTab);
    for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it)
        if (!rowFor(it.key()).isEmpty() && it->state == QLatin1String("waiting"))
            ++count;
    return count;
}

QString CanvasRuns::clockLine() const {
    const RunClock &clock = m_tabs.value(m_shownTab).clock;
    return clock.running() || clock.ended() ? clock.line(!clock.running() && waitingCount() > 0) : QString();
}

void CanvasRuns::setClockSource(RunClock::Now now) {
    m_clockNow = std::move(now);
}

// The pill's clock moves once a second while a run goes; the timer rests when none does.
void CanvasRuns::tickClock() {
    if (m_going.isEmpty())
        m_clockTimer.stop();
    if (m_tabs.value(m_shownTab).clock.running()) {
        emit clockChanged();
        emit runTimeChanged(); // the time left moves with the clock
    }
}

void CanvasRuns::noteWaiting() {
    const int now = waitingCount();
    if (now == m_waitingTold)
        return;
    m_waitingTold = now;
    emit waitingChanged();
    emit clockChanged(); // "Waiting for you · 0:42" or the plain total
}

void CanvasRuns::setBatch(int batch) {
    batch = std::clamp(batch, 1, maxBatch);
    if (batch == m_batch)
        return;
    m_batch = batch;
    emit batchChanged();
    emit runCostChanged(); // the figure is the click's: that many runs
}

bool CanvasRuns::showResults(const QString &run, const QString &workflow) {
    const QString tab = currentTab();
    if (tab.isEmpty() || workflow.isEmpty() || workflow != m_workflows->pathOf(m_workflows->current()))
        return false;
    // What the tab showed of an earlier run goes; the run's own results take its place.
    TabRuns &runs = m_tabs[tab];
    runs.errors.clear();
    ++runs.epoch;
    m_checkFromEdit = false;
    m_tabOf.insert(run, tab);
    m_service->replay(run);
    if (tab == m_shownTab)
        emit errorsChanged();
    return true;
}

QString CanvasRuns::startOne(const QString &tab, const QString &target, bool first, const QString &from,
                             const WidgetEdit::HeldSeeds &toHold, const QList<InputOverride> &extra, const QString &batch, int batchRuns) {
    RunRequest request;
    // Run from here: the run's copy has the seeds before the node as their shown results; the canvas's document stays as it is.
    QSet<QString> held;
    request.document = from.isEmpty() ? m_canvas->document() : m_canvas->widgets()->withHeldSeeds(toHold, &held);
    request.from = from;
    request.overrides = WidgetEdit::heldOverrides(toHold) + extra;
    request.workflow = m_workflows->pathOf(m_workflows->current());
    request.target = target;
    request.entered = m_canvas->scopePath();
    request.first = first;
    request.noPictures = noPictures();
    // A run of a tab may go in the lane of one RunPod instance or paired helper, beside a run of this computer (spec 9.2); two runs of
    // one tab never go at once, whatever their lanes (the key of the tab: RunRequest::serial). Batch and Continue are runs of the tab.
    request.lanes = true;
    request.serial = tab;
    request.batch = batch;
    request.batchRuns = batchRuns;
    const QString id = m_service->start(request);
    // The seeds this run was sent: a Continue holds them (an Increment seed is no output and no `auto`), and the check after a
    // Continue uses its answers.
    m_sentSeeds.insert(id, seedLiterals(request.document, m_registry));
    if (m_startingContinue)
        m_continueRuns.insert(id);
    else
        m_continued.remove(tab);
    // The run has the numbers shown; the next one gets the next (spec 6.2).
    m_canvas->widgets()->advanceSeedsExcept(held);
    // The run is newer than any edit so far, the seeds' own included: the check after it
    // keeps the run's errors (they go with the next edit). A check due from an edit before
    // the run cleared them when it landed after a short run.
    m_checkFromEdit = false;
    m_tabOf.insert(id, tab);
    if (first) {
        // After the runs going and the ones already started ahead, as the queue sorts them.
        int at = 0;
        while (at < m_order.size() && (goingOf(m_order.at(at)) || m_first.contains(m_order.at(at))))
            ++at;
        m_order.insert(at, id);
        m_first.insert(id);
    } else {
        m_order.append(id);
    }
    // The time left counts down only for a plain full run of the graph the shown estimate was made on: nothing targeted, from a node,
    // run first, or held; no edit since that check; and no other run ahead of it.
    if (target.isEmpty() && from.isEmpty() && !first && toHold.isEmpty() && extra.isEmpty() && m_order.size() == 1 && !m_checkTimer.isActive() &&
        m_asked.tab.isEmpty() && m_tabs.value(tab).time.contains("nodes"))
        m_countdown.insert(id);
    TabRuns &runs = m_tabs[tab];
    ++runs.busy;
    ++runs.epoch;
    // A new run starts without the last one's errors.
    runs.errors.clear();
    runs.checkErrors.clear(); // and without the last check's: the next check lists what is still wrong
    for (auto it = runs.nodes.begin(); it != runs.nodes.end(); ++it) {
        if (!it->error.isEmpty() || it->state == QLatin1String("error")) {
            it->clearError(); // a check's error too: the run's own, if it fails, is not the check's to erase
            if (it->state == QLatin1String("error"))
                it->state = QStringLiteral("stale");
            for (auto inner = it->inner.begin(); inner != it->inner.end(); ++inner)
                if (inner.value() == QLatin1String("error"))
                    inner.value() = QStringLiteral("stale");
            show(tab, it.key());
        }
    }
    if (tab == m_shownTab)
        emit errorsChanged();
    setContext();
    emit changed();
    noteTabStates();
    return id;
}

// The shown tab's run: the one going, else the last of its waiting ones. A tab with no run of its own cancels the first run going in the
// window, else the last waiting one (what the pill shows).
void CanvasRuns::cancel() {
    if (const Going *mine = goingOfTab(m_shownTab)) {
        m_service->cancel(mine->run);
        return;
    }
    for (auto it = m_order.crbegin(); it != m_order.crend(); ++it)
        if (m_tabOf.value(*it) == m_shownTab) {
            m_service->cancel(*it);
            return;
        }
    if (!m_going.isEmpty())
        m_service->cancel(m_going.first().run);
    else if (!m_order.isEmpty())
        m_service->cancel(m_order.last());
}

CanvasRuns::Going *CanvasRuns::goingOf(const QString &run) {
    for (Going &each : m_going)
        if (each.run == run)
            return &each;
    return nullptr;
}

const CanvasRuns::Going *CanvasRuns::goingOfTab(const QString &tab) const {
    for (const Going &each : m_going)
        if (each.tab == tab)
            return &each;
    return nullptr;
}

bool CanvasRuns::hasRuns(const QString &tab) const {
    return std::any_of(m_order.cbegin(), m_order.cend(), [&](const QString &run) { return m_tabOf.value(run) == tab; });
}

const CanvasRuns::Going *CanvasRuns::pillRun() const {
    if (const Going *mine = goingOfTab(m_shownTab))
        return mine;
    if (hasRuns(m_shownTab) || m_going.isEmpty())
        return nullptr;
    return &m_going.first();
}

int CanvasRuns::otherRuns() const {
    return int(std::count_if(m_order.cbegin(), m_order.cend(), [&](const QString &run) { return m_tabOf.value(run) != m_shownTab; }));
}

void CanvasRuns::setContext() {
    if (m_commands)
        m_commands->setContextActive(QStringLiteral("run"), busy());
}

QString CanvasRuns::aggregate(const NodeView &view) {
    if (view.inner.isEmpty())
        return view.state;
    if (view.state == QLatin1String("error"))
        return view.state;
    bool stale = false, cached = true;
    for (const QString &state : view.inner) {
        if (state == QLatin1String("error") || state == QLatin1String("running"))
            return state;
        stale |= state == QLatin1String("stale");
        cached &= state == QLatin1String("cached") || state == QLatin1String("frozen");
    }
    return stale ? QStringLiteral("stale") : cached ? QStringLiteral("cached") : view.state;
}

// A group's progress is its inside's (5.6): the share of its nodes done, the running one counted
// by its own progress.
qreal CanvasRuns::progressOf(const NodeView &view) {
    if (view.inner.isEmpty())
        return view.progress;
    if (aggregate(view) != QLatin1String("running"))
        return -1;
    qreal done = 0;
    for (const QString &state : view.inner)
        if (state != QLatin1String("running") && state != QLatin1String("stale") && !state.isEmpty())
            done += 1;
    return std::clamp((done + std::max<qreal>(0, view.progress)) / qreal(view.inner.size()), 0.0, 1.0);
}

QString CanvasRuns::keyFor(const QString &node) const {
    const QString scope = m_canvas->scopePath();
    return scope.isEmpty() ? node : scope + QLatin1Char('/') + node;
}

QString CanvasRuns::rowFor(const QString &key) const {
    const QString scope = m_canvas->scopePath();
    const QString rest = scope.isEmpty() ? key : key.startsWith(scope + QLatin1Char('/')) ? key.mid(scope.size() + 1) : QString();
    return rest.contains('/') ? QString() : rest;
}

QString CanvasRuns::nodeTitle(const QString &tab, const QString &path) const {
    if (tab != m_shownTab)
        return path;
    // The node as the level shown has it: itself, or the group instance holding it.
    for (const QString &level : levelsOf(path)) {
        const QString row = rowFor(level);
        if (row.isEmpty())
            continue;
        const QString title = m_canvas->nodeTitle(row);
        if (title.isEmpty())
            return path;
        return level == path ? title : title + QStringLiteral(" › ") + path.mid(level.size() + 1);
    }
    return path;
}

// The file a node's file input names, whose preview it shows before it runs: Load Image's picture, Load Video's video.
QString CanvasRuns::inputFileOf(const NodeInfo &info) {
    return info.imageFile.isEmpty() ? info.videoFile : info.imageFile;
}

// The picture arriving at a Crop's image input (#73).
CanvasRuns::Picture CanvasRuns::cropSource(const QString &tab, const QString &node) const {
    return pictureOf(tab, m_nodeInfo.value(node).cropFrom);
}

// A picture's identity as the canvas sees it: the name its thumbnail is kept under, which is the hash of the picture's
// content (a file without one: of its path, time and size). The same pixels from a cache hit give the same name.
// (The file preview of a Load Image before it runs has none: its name is made another way than a result's.)
QString CanvasRuns::pictureId(const QString &thumbnailUrl) {
    const QString file = QUrl(thumbnailUrl).toLocalFile();
    return file.isEmpty() ? QString() : QFileInfo(file).completeBaseName().section(QLatin1Char('-'), 0, 0);
}

// The picture a node `from` shows: its result, else the image of its input file.
CanvasRuns::Picture CanvasRuns::pictureOf(const QString &tab, const QString &from) const {
    const auto nodes = m_tabs.value(tab).nodes;
    const auto found = nodes.constFind(from);
    if (from.isEmpty() || found == nodes.constEnd())
        return {};
    // A node whose result is a list gives the item its card shows (a mapped Crop draws over that one).
    if (found->items.size() >= 2) {
        const ItemView &chosen = selectedItem(*found, rowFor(from));
        if (!chosen.thumbnail.isEmpty() && chosen.width > 0 && chosen.height > 0)
            return {chosen.thumbnail, chosen.imagePath, chosen.width, chosen.height, pictureId(chosen.thumbnail)};
    }
    if (!found->thumbnail.isEmpty() && found->text.isEmpty() && found->thumbnailWidth > 0 && found->thumbnailHeight > 0)
        return {found->thumbnail, found->imagePath, found->thumbnailWidth, found->thumbnailHeight,
                found->live ? QString() : pictureId(found->thumbnail)};
    // The file stands in before a run, unless the node crops or resizes it: a follower's numbers are pixels of the picture it gets.
    if (!found->inputThumbnail.isEmpty() && !found->inputMissing && !m_nodeInfo.value(from).reshapes)
        return {found->inputThumbnail, expandHome(m_nodeInfo.value(from).imageFile), found->inputWidth, found->inputHeight, {}};
    return {};
}

QVariantMap CanvasRuns::videoOf(const QString &tab, const QString &from) const {
    const auto nodes = m_tabs.value(tab).nodes;
    const auto found = nodes.constFind(from);
    if (from.isEmpty() || found == nodes.constEnd())
        return {};
    const QVariantMap media = found->items.size() >= 2 ? selectedItem(*found, rowFor(from)).media
                              : !found->media.isEmpty() ? found->media
                                                        : found->inputMedia;
    return media.value("type") == QLatin1String("video") ? media : QVariantMap();
}

CanvasRuns::Photo CanvasRuns::photoOf(const QString &tab, const QString &node) const {
    const NodeInfo info = m_nodeInfo.value(node);
    Photo photo;
    if (info.overlayFrom.isEmpty())
        return photo;
    photo.source = info.overlayFrom + QLatin1Char('.') + info.overlayPort;
    photo.picture = pictureOf(tab, info.overlayFrom).id;
    photo.file = m_nodeInfo.value(info.overlayFrom).imageFile;
    const QString feeding = aggregate(m_tabs.value(tab).nodes.value(info.overlayFrom));
    photo.stale = feeding == QLatin1String("stale") || feeding == QLatin1String("running");
    return photo;
}

bool CanvasRuns::cloudMatches(NodeView &view, const Photo &now) {
    if (view.cloudSource != now.source || view.cloudFile != now.file || now.stale)
        return false;
    if (view.cloudPicture.isEmpty())
        view.cloudPicture = now.picture; // a cloud read from the cache before the photo's picture was known
    return view.cloudPicture == now.picture || now.picture.isEmpty();
}

void CanvasRuns::show(const QString &tab, const QString &node) {
    if (tab != m_shownTab)
        return;
    // A Crop shows its input's picture: it follows the node that feeds it (a DAG, so this ends). The followers are collected first:
    // showing one may lead to an edit that reads the nodes again and rebuilds m_nodeInfo (the crashes of 2026-11-30), so no
    // iterator into it is held across the call.
    QStringList followers;
    for (auto it = m_nodeInfo.cbegin(); it != m_nodeInfo.cend(); ++it)
        if ((it->followsInput() && it->cropFrom == node) || (it->views && it->overlayFrom == node) || (it->picksFrame && it->videoFrom == node))
            followers << it.key();
    for (const QString &follower : std::as_const(followers))
        show(tab, follower);
    // `node` is a path id; only the nodes of the level shown have a card.
    const QString row = rowFor(node);
    if (row.isEmpty())
        return;
    bool cloudHidden = false;
    const NodeView view = [&] {
        NodeView found = m_tabs.value(tab).nodes.value(node);
        // A 3D view whose photo is not the one its cloud was made from has no cloud to show: Make 3D comes back (spec 14.6).
        // The cloud is kept, so the same photo linked again shows it.
        if (!found.points.isEmpty() && m_nodeInfo.value(node).views) {
            NodeView &kept = m_tabs[tab].nodes[node];
            if (!cloudMatches(kept, photoOf(tab, node))) {
                found.points.clear();
                cloudHidden = true;
            }
        }
        return found;
    }();
    QVariantMap state{{"state", aggregate(view)}, {"progress", progressOf(view)}, {"seconds", view.seconds},
                      {"error", view.error},      {"warnings", view.warnings}, {"values", view.values}, {"texts", view.texts}, {"textKey", view.textKey},
                      {"notice", view.notice},    {"errorDetail", view.errorDetail}, {"errorPack", view.pack}, {"runsOn", view.runsOn}};
    const auto image = [&](const QString &url, int width, int height, const QString &file) {
        const QString size = sizeText(width, height);
        state.insert("thumbnail", url);
        state.insert("thumbnailAspect", qreal(height) / width);
        state.insert("thumbnailSize", QSizeF(width, height));
        state.insert("thumbnailInfo", size);
        state.insert("thumbnailFile", file);
    };
    const auto text = [&](const QString &shown, qreal aspect, bool dim) {
        state.insert("thumbnail", QString::fromLatin1(kBlank));
        state.insert("thumbnailAspect", aspect);
        state.insert("thumbnailText", shown);
        state.insert("thumbnailDim", dim);
    };
    // The strip of a list result (12.7): a thumbnail and a state for each item, and the one the card has selected.
    // A node whose picture is hidden (#263) shows no strip either: its items have no thumbnails made.
    if (view.items.size() >= 2 && (m_nodeInfo.value(node).picture || m_nodeInfo.value(node).followsInput() || view.state == QLatin1String("waiting"))) {
        QVariantList items;
        const bool chooses = view.state == QLatin1String("waiting") && m_nodeInfo.value(node).waits == QLatin1String("choose");
        const QStringList picks = chooses ? picksOf(row) : QStringList();
        for (const ItemView &item : view.items) {
            QVariantMap entry{{"state", item.state}, {"thumbnail", item.thumbnail}, {"text", item.text}};
            // Choose Images (#784): a click on a cell picks it, and the strip rings the picked ones.
            if (chooses)
                entry.insert("picked", !item.hash.isEmpty() && picks.contains(item.hash));
            items.append(entry);
        }
        state.insert("items", items);
        state.insert("item", std::clamp(m_canvas->itemChoice(row), 0, int(view.items.size()) - 1));
    }
    // One slot (docs/canvas-look.md 4.5, 4.6): the last result, else the input file's image
    // (Load Image before it runs), else a dimmed placeholder on a node made to show one.
    const NodeInfo info = m_nodeInfo.value(node);
    const Picture cropped = info.followsInput() ? cropSource(tab, node) : Picture{};
    // A node whose picture the mode hides still shows the live frame of its running step (or of a
    // running node inside a group), unless its own override hides it. The frame is an overlay beside
    // the card, never a slot in it: a live frame never changes the layout.
    const bool liveHidden = !info.picture && !info.hideOverride && view.live && !view.thumbnail.isEmpty()
                            && view.thumbnailWidth > 0 && view.thumbnailHeight > 0 && aggregate(view) == QLatin1String("running");
    if (liveHidden) {
        state.insert("liveFrame", view.thumbnail);
        state.insert("liveAspect", qreal(view.thumbnailHeight) / view.thumbnailWidth);
    } else if (!info.picture) {
        // Hidden (#263): no slot, so the node is as short as its rows.
    } else if (info.followsInput()) {
        // A Crop shows what arrives at its input, never its own result: the frame is drawn over it.
        // So does a node that paints a mask over an input (Paint Mask), the mask drawn over it.
        if (cropped.width > 0 && cropped.height > 0)
        {
            image(cropped.thumbnail, cropped.width, cropped.height, {});
            if (!m_tabs.value(tab).nodes.value(info.cropFrom).replayed) // an old run's picture resets no frame
                state.insert("thumbnailId", cropped.id);
        }
        else
            text(tr("No picture yet"), 0.5, true);
    } else if (!view.items.isEmpty() && selectedItem(view, row).state != QLatin1String("pending")
               && selectedItem(view, row).state != QLatin1String("running")) {
        // A list result (2.7): the slot shows the item the card has selected; its strip is under it.
        const ItemView &chosen = selectedItem(view, row);
        if (!chosen.thumbnail.isEmpty() && chosen.width > 0 && chosen.height > 0) {
            image(chosen.thumbnail, chosen.width, chosen.height, info.savesFile ? chosen.file : QString());
        } else if (!chosen.text.isEmpty()) {
            const bool sound = chosen.media.value("type") == QLatin1String("audio");
            text(chosen.text, sound ? 0.25 : 0.5, false);
            if (!chosen.media.isEmpty()) {
                QVariantMap media = chosen.media;
                media.insert("file", info.savesFile ? chosen.file : QString());
                state.insert("media", media);
            }
        } else {
            text(tr("No picture"), 0.5, true);
        }
    } else if (const auto rect = nodes::picturesize::parseCrop(info.crop);
               rect && !view.inputThumbnail.isEmpty() && view.inputWidth > 0 && view.inputHeight > 0
               && (info.loadsImage || (view.thumbnail.isEmpty() && view.text.isEmpty()))) {
        // A node that crops its own file shows the whole file, the part kept framed: a Load Image after a run too (its
        // result, cut, is what the links get), a group only until it has a result of its own.
        image(view.inputThumbnail, view.inputWidth, view.inputHeight, {});
        state.insert("thumbnailCrop", QRectF(nodes::picturesize::cropped({view.inputWidth, view.inputHeight}, *rect)));
    } else if (!view.thumbnail.isEmpty() && view.thumbnailWidth > 0 && view.thumbnailHeight > 0)
        image(view.thumbnail, view.thumbnailWidth, view.thumbnailHeight, view.thumbnailFile);
    else if (!view.text.isEmpty()) {
        // A video or a sound gets a player: the slot is shaped for it (a bar for a sound).
        const bool sound = view.media.value("type") == QLatin1String("audio");
        text(view.text, sound ? 0.25 : view.textAspect, false);
        if (!view.media.isEmpty())
            state.insert("media", view.media);
    } else if (!view.inputThumbnail.isEmpty())
        image(view.inputThumbnail, view.inputWidth, view.inputHeight, {});
    else if (view.inputMissing)
        text(tr("File not found"), 0.5, true);
    else if (info.showsResult) // the slot stays while the node runs, empty: a node keeps its size through a run
        text(aggregate(view) == QLatin1String("running") ? QString() : tr("No result yet"), 0.5, true);
    else if (info.views)
        text(info.splats ? tr("No 3D object yet") : tr("No point cloud yet"), 0.75, true); // the slot of a 3D view before its cloud: the face's Make 3D (spec 14.6)
    // Video Frame: the video at its input, for the face that picks the frame; its slot is there before a run too, shaped as the video.
    // A waiting one shows its face whatever the picture mode, as a waiting node shows what it holds (9.10).
    if (info.picksFrame && (info.picture || view.state == QLatin1String("waiting"))) {
        const QVariantMap video = videoOf(tab, info.videoFrom);
        if (!video.isEmpty()) {
            state.insert("frameVideo", video);
            if (!state.contains("thumbnail"))
                text({}, video.value("width").toInt() > 0 ? video.value("height").toReal() / video.value("width").toReal() : 0.5, true);
        } else if (!state.contains("thumbnail")) {
            text(tr("No video yet"), 0.5, true);
        }
    }
    // The end of the answer a text node is writing (#837), in the same overlay as a live frame: never in the card.
    if (const auto found = m_tabs.constFind(tab); found != m_tabs.cend() && !info.hideOverride) {
        if (const LiveText writing = found->writing.of(node); !writing.isEmpty()) {
            state.insert("liveText", writing.tail(kLiveTextShown));
            state.insert("liveStage", writing.stage);
        }
    }
    if (cloudHidden) {
        for (const char *key : {"thumbnail", "thumbnailAspect", "thumbnailSize", "thumbnailInfo", "thumbnailFile"})
            state.remove(QLatin1String(key));
        text(info.splats ? tr("No 3D object yet") : tr("No point cloud yet"), 0.75, true);
    }
    // The photo of the cloud a 3D view holds, and which result it is: the model resets a camera set for another one (spec 14.6).
    // An old run shown again resets nothing, and neither does a cloud that names no photo (an older Fugue's).
    if (info.views && !view.points.isEmpty() && !view.replayed && !view.cloudPhoto.isEmpty()) {
        state.insert("viewPhoto", view.cloudPhoto);
        state.insert("viewRun", view.cloudRuns);
    }
    // A 3D view (spec 14.6): its viewport, once it made a cloud, with the photo at its image input for the overlay.
    if (info.picture && info.views && !view.points.isEmpty()) {
        QVariantMap viewport{{"overlay", pictureOf(tab, info.overlayFrom).thumbnail}};
        if (view.splatPose.isEmpty()) {
            viewport.insert("points", view.points);
        } else {
            QVariantMap splat = view.splatPose;
            splat.insert("file", view.points);
            viewport.insert("splat", splat);
        }
        state.insert("viewport", viewport);
    }
    if (info.picture && info.compares && !view.compare.isEmpty()) {
        QVariantMap compare = view.compare;
        compare.insert("labelA", info.labelA);
        compare.insert("labelB", info.labelB);
        state.insert("compare", compare);
    }
    // A size known before a run (#601) shows where the chip does not already say it: no measured size, a chip that measures the
    // node's input (Crop, Paint Mask), or a node that would run again whose last result is another size (an edit moved it).
    FooterFacts facts;
    facts.state = aggregate(view);
    facts.addonWait = view.addonWait;
    if (!view.predictedSize.isEmpty()) {
        const QString measured = state.value("thumbnailInfo").toString();
        if (measured.isEmpty() || info.followsInput() || (info.reshapes && measured != view.predictedSize) || (facts.state == QLatin1String("stale") && measured != view.predictedSize))
            facts.size = view.predictedSize;
    }
    // The footer (#758): what is known of the node's work, from the run and the last check (added up once per check, footerSums).
    facts.seconds = view.seconds;
    {
        static const TabRuns none;
        const auto found = m_tabs.constFind(tab);
        const TabRuns &runs = found != m_tabs.cend() ? *found : none;
        const auto sums = runs.footer.constFind(node);
        if (sums != runs.footer.cend()) {
            // A node (or group) that would run says what that takes; a cached one, what its work took.
            const bool willRun = facts.state == QLatin1String("stale") || facts.state == QLatin1String("running");
            if (willRun ? sums->staleTimed : sums->timed) {
                facts.expected = willRun ? sums->staleSeconds : sums->seconds;
                facts.expectedAtLeast = willRun && sums->missing;
            }
            facts.heldMb = sums->heldMb;
            facts.measuredMb = sums->measuredMb;
            for (const qint64 mb : sums->files)
                facts.modelMb += mb;
            facts.place = sums->place;
        }
    }
    if (info.savesFile) {
        const QVariantMap media = state.value("media").toMap();
        facts.saved = !media.isEmpty() ? QUrl(media.value("url").toString()).toLocalFile()
                      : !view.items.isEmpty() ? selectedItem(view, row).imagePath
                                              : view.imagePath;
    }
    const QVariantMap footer = footerView(facts);
    state.insert("footer", footer.value("parts"));
    state.insert("footerTip", footer.value("tip"));
    // The run ended at this node (9.10): what it asks of you, and the Continue that answers. A Choose Images with more than one picture
    // needs a pick first (a click on its strip); with one, Continue takes it.
    if (view.state == QLatin1String("waiting") && !info.waits.isEmpty()) {
        QString say = tr("Waiting for you");
        QString label = tr("Continue");
        bool enabled = true;
        if (info.waits == QLatin1String("frame")) {
            say = tr("Step to the frame");
            label = tr("Use this frame");
        } else if (info.waits == QLatin1String("choose") && view.held.size() > 1) {
            const QStringList picks = picksOf(row);
            const int picked = int(std::count_if(view.held.cbegin(), view.held.cend(), [&](const QString &hash) { return picks.contains(hash); }));
            say = picked == 0 ? tr("Click the ones to keep") : tr("%1 of %2 picked").arg(picked).arg(view.held.size());
            enabled = picked > 0;
        }
        state.insert("action", QVariantMap{{"text", say}, {"label", label}, {"enabled", enabled}});
    }
    // While a node runs, what its slot shows is the last run's, at half strength, until this
    // run's preview comes.
    if (state.contains("thumbnail") && aggregate(view) == QLatin1String("running") && !view.live)
        state.insert("thumbnailDim", true);
    m_pendingProgress.remove(node);
    // A check after each edit restates every node; only the ones that changed are laid out.
    auto shown = m_shown.find(node);
    if (shown != m_shown.end() && shown.value() == state)
        return;
    m_shown.insert(node, state);
    if (m_collecting)
        m_collected.insert(row, state);
    else
        m_canvas->setRunState(row, state);
}

void CanvasRuns::showTab() {
    m_shownTab = currentTab();
    m_endedMark.remove(m_shownTab); // viewed: its done and failed marks have been seen
    // A node that waited in a document since replaced is no longer a waiting one: the tab's mark, read from these states once it is in the
    // background, must not outlive the nodes it was about.
    {
        const Document whole = m_canvas->document();
        for (auto it = m_tabs[m_shownTab].nodes.begin(); it != m_tabs[m_shownTab].nodes.end(); ++it)
            if (it->state == QLatin1String("waiting") && !whole.graph.nodes.contains(topOf(it.key())))
                it->state = QStringLiteral("stale");
    }
    noteRunsOn();
    readNodes();
    // The cards made already asked with the last tab's files.
    for (const QString &node : std::as_const(m_rowsMade))
        requestInputPreview(keyFor(node));
    m_pendingProgress.clear();
    m_shown.clear();
    // Every card's state in one pass: a node keeps its footer and picture until its new state replaces them, rather than being
    // emptied and filled again (a level entered or left, a tab switched).
    const TabRuns runs = m_tabs.value(m_shownTab);
    m_collecting = true;
    m_collected.clear();
    for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it)
        show(m_shownTab, it.key());
    m_collecting = false;
    m_canvas->setRunStates(std::exchange(m_collected, {}));
    m_running = runningNodes();
    emit runningNodesChanged();
    emit errorsChanged();
    emit gpuMemoryChanged();
    emit runTimeChanged();
    emit runCostChanged();
    emit clockChanged();
    // The pill is of the shown tab's run: what it reads (running, the other runs, the node, the progress) is another's now.
    emit changed();
    emit progressChanged();
    noteWaiting();
    noteTabStates();
    scheduleCheck(false);
}

void CanvasRuns::flushProgress() {
    for (auto it = m_pendingProgress.cbegin(); it != m_pendingProgress.cend(); ++it) {
        if (const QString row = rowFor(it.key()); !row.isEmpty())
            m_canvas->setRunProgress(row, it.value());
        if (auto shown = m_shown.find(it.key()); shown != m_shown.end())
            shown->insert("progress", it.value());
    }
    m_pendingProgress.clear();
    emit progressChanged();
}

void CanvasRuns::flushText() {
    const QSet<QString> pending = std::exchange(m_pendingText, {});
    LiveTexts texts; // a copy: nothing of the tabs is held while the cards change
    if (const auto found = m_tabs.constFind(m_shownTab); found != m_tabs.cend())
        texts = found->writing;
    for (const QString &node : pending) {
        const QString row = rowFor(node);
        if (row.isEmpty() || m_nodeInfo.value(node).hideOverride)
            continue;
        const LiveText writing = texts.of(node);
        const QString text = writing.tail(kLiveTextShown);
        m_canvas->setLiveText(row, text, writing.stage);
        if (auto shown = m_shown.find(node); shown != m_shown.end()) {
            shown->insert("liveText", text);
            shown->insert("liveStage", writing.stage);
        }
    }
}

void CanvasRuns::onEvent(const QString &run, const QJsonObject &event) {
    const QString kind = event.value("event").toString();
    // A run of no tab (a canvas action's, canvas/canvas_actions.h) is not this one's to show. A late warning may come after the run ended.
    const bool late = kind == QLatin1String("run.warnings") && !m_tabOf.contains(run) && m_endedTabOf.contains(run);
    if (!m_tabOf.contains(run) && !late)
        return;
    const QString tab = late ? m_endedTabOf.value(run) : m_tabOf.value(run);
    if (late) { // its tab may be closed: the warning then stays with the run (its events), and no tab entry is made for it
        const QVariantList open = m_workflows->tabs();
        if (!m_tabs.contains(tab) || std::none_of(open.cbegin(), open.cend(), [&](const QVariant &each) { return each.toMap().value("id").toString() == tab; }))
            return;
    }
    TabRuns &runs = m_tabs[tab];
    const QString path = event.value("node").toString();

    if (kind == QLatin1String("run.started")) {
        if (!goingOf(run) && m_order.contains(run)) { // a run shown again from its folder (replay) is not going
            Going started;
            started.run = run;
            started.tab = tab;
            m_going.append(started);
            emit progressChanged();
        }
        // The time a run took counts from here, so a wait in the queue is not in it. A run shown again from its folder (replay)
        // is not one of the window's: it has no clock.
        if (m_order.contains(run)) {
            runs.clock = RunClock(m_clockNow);
            runs.clock.start();
            runs.timeAtStart = m_countdown.contains(run) ? runs.time : QJsonObject(); // the time left counts down from what the check said
            if (tab == m_shownTab)
                emit runTimeChanged(); // "about 40 s" becomes "40 s left" (or elapsed time only)
            m_clockTimer.start();
            if (tab == m_shownTab)
                emit clockChanged();
        }
        // The pictures shown are the last run's again until this run's previews come (a group's too).
        for (NodeView &view : runs.nodes)
            view.live = false;
        emit changed();
        return;
    }
    if (kind == QLatin1String("run.warnings")) {
        // Said after the run began, or after it ended (#814: a host hashed a file the run read by name, and it is another): on the nodes.
        for (const QJsonValue &value : event.value("errors").toArray()) {
            const Error error = Error::fromJson(value.toObject());
            for (const QString &level : error.node.isEmpty() ? QStringList() : levelsOf(error.node))
                if (!runs.nodes[level].warnings.contains(error.message)) {
                    runs.nodes[level].warnings << error.message;
                    show(tab, level);
                }
        }
        emit changed();
        return;
    }
    // The answer a text node writes (#837). What ends it (the node's end, the run's) is one of the events below, which show the node again.
    if (kind != QLatin1String("run.done") || goingOf(run)) // not a queued run that was cancelled
        runs.writing.take(event);
    if (kind == QLatin1String("node.text")) {
        if (tab == m_shownTab)
            for (const QString &level : levelsOf(path))
                m_pendingText.insert(level);
        if (!m_pendingText.isEmpty() && !m_textTimer.isActive())
            m_textTimer.start();
        return;
    }
    if (kind == QLatin1String("run.done")) {
        const QString status = event.value("status").toString();
        for (const QJsonValue &value : event.value("errors").toArray()) {
            const Error error = Error::fromJson(value.toObject());
            const QString shown = topOf(error.node);
            if (error.severity == Error::Severity::Warning) {
                for (const QString &level : error.node.isEmpty() ? QStringList() : levelsOf(error.node))
                    if (!runs.nodes[level].warnings.contains(error.message)) {
                        runs.nodes[level].warnings << error.message;
                        show(tab, level);
                    }
                continue;
            }
            // The scheduler's node errors came as node.error already; the compiler's did not.
            const bool listed = std::any_of(runs.errors.cbegin(), runs.errors.cend(), [&](const QVariant &e) {
                return e.toMap().value("node") == error.node && e.toMap().value("code") == error.code;
            });
            if (listed)
                continue;
            runs.errors << QVariantMap{{"node", error.node}, {"shown", shown}, {"message", error.message},
                                       {"code", error.code}, {"hint", error.hint}};
            // The error shows on the node and on every group holding it (5.6).
            for (const QString &level : error.node.isEmpty() ? QStringList() : levelsOf(error.node)) {
                NodeView &view = runs.nodes[level];
                view.state = QStringLiteral("error");
                setError(view, error, error.node, level != error.node);
                show(tab, level);
            }
        }
        // A Continue that ended without a word from its node (a compile error, a cancel, a failure before it): the node still waits.
        for (auto it = runs.nodes.begin(); it != runs.nodes.end(); ++it)
            if (it->continuing == run) {
                it->continuing.clear();
                if (it->state == QLatin1String("stale") || it->state == QLatin1String("running"))
                    it->state = QStringLiteral("waiting");
                show(tab, it.key());
            }
        if (m_continueRuns.remove(run) && status == QLatin1String("ok"))
            m_continued.insert(tab, true);
        // Whatever was still running when the run ended would run again.
        for (auto it = runs.nodes.begin(); it != runs.nodes.end(); ++it) {
            bool changedHere = false;
            if (it->state == QLatin1String("running")) {
                it->state = QStringLiteral("stale");
                changedHere = true;
            }
            for (auto in = it->inner.begin(); in != it->inner.end(); ++in)
                if (in.value() == QLatin1String("running")) {
                    in.value() = QStringLiteral("stale");
                    changedHere = true;
                }
            if (changedHere) {
                it->progress = -1;
                show(tab, it.key());
            }
        }
        runs.lastStatus = status;
        if (runs.clock.running() && m_order.contains(run)) {
            runs.clock.stop(status);
            runs.timeAtStart = {};
            if (tab == m_shownTab) {
                emit clockChanged();
                emit runTimeChanged();
            }
        }
        m_countdown.remove(run);
        const bool windowRun = m_order.removeAll(run) > 0; // a replay of a stored run is none of the window's
        if (windowRun)
            --runs.busy;
        // A check asked while the run went saw the graph half run (what it made not yet stored): it is not shown over what the run left.
        // The check asked below is.
        ++runs.epoch;
        // How it ended, for the tab strip: kept until the tab is viewed (the shown one is, at once) or the person starts again, and none for
        // a closed tab. A batch queues all its runs at once and each ends here: a failed one stays whatever the later ones do, and a
        // cancelled one leaves the mark as it was.
        const QVariantList open = m_workflows->tabs();
        if (windowRun && status != QLatin1String("cancelled")) {
            const bool isOpen = std::any_of(open.cbegin(), open.cend(), [&](const QVariant &each) { return each.toMap().value("id").toString() == tab; });
            if (!isOpen || tab == m_shownTab)
                m_endedMark.remove(tab);
            else if (status != QLatin1String("ok"))
                m_endedMark.insert(tab, QStringLiteral("failed"));
            else if (!m_endedMark.contains(tab))
                m_endedMark.insert(tab, QStringLiteral("done"));
        }
        m_first.remove(run);
        if (m_endedTabOf.size() >= 32)
            m_endedTabOf.clear();
        m_endedTabOf.insert(run, m_tabOf.take(run));
        if (goingOf(run)) {
            m_going.removeIf([&](const Going &each) { return each.run == run; });
            emit progressChanged();
        }
        setContext();
        emit changed();
        if (tab == m_shownTab) {
            emit errorsChanged();
            updateRunning();
        }
        noteTabStates();
        emit finished(run, status);
        // What a run did not reach (a run to a node, an early failure) was cleared at its start: the check lists it again, and keeps
        // the run's own errors (it is not from an edit).
        scheduleCheck(false);
        return;
    }
    if (path.isEmpty())
        return;

    const QStringList levels = levelsOf(path);
    if (kind == QLatin1String("node.progress")) {
        // A job held back until the host's add-on is there (#997): the wait is no progress of the node, and no part of its time.
        const bool addonWait = event.value("stage").toString() == QLatin1String("addon");
        for (const QString &top : levels) {
            NodeView &view = runs.nodes[top];
            view.notice.clear();
            view.progress = addonWait ? -1 : event.value("value").toDouble();
            if (view.addonWait != addonWait) {
                view.addonWait = addonWait;
                show(tab, top); // its footer says it waits, or its time again
            }
            if (tab == m_shownTab)
                m_pendingProgress.insert(top, progressOf(view));
            // A mapped node says which item it is on (9.4): its strip marks it, and its card reads "2 of 4".
            if (event.contains("items") && (top == path || m_nodeInfo.value(top).resultFrom == path) && takeItems(view, top, kind, event))
                show(tab, top);
        }
        // This run's own record, by its id: another run going at once may be on a node of the same path id.
        if (Going *going = goingOf(run); going && path == going->nodePath) {
            going->progress = addonWait ? -1 : event.value("value").toDouble();
            going->message = event.value("message").toString();
            if (going->addonWait != addonWait) {
                going->addonWait = addonWait;
                if (tab == m_shownTab)
                    emit runTimeChanged();
            }
            if (event.contains("items") && event.value("items").toInt() >= 2) {
                going->item = event.value("item").toInt(-1);
                going->items = event.value("items").toInt();
            }
        }
        if (!m_progressTimer.isActive())
            m_progressTimer.start();
        return; // the canvas gets it with the next flush
    }
    static const QStringList known{"node.running", "node.item", "node.preview", "node.done", "node.cached", "node.waiting", "node.skipped", "node.error"};
    if (!known.contains(kind))
        return;
    if (kind == QLatin1String("node.running")) {
        if (Going *going = goingOf(run)) {
            going->nodePath = path;
            going->node = nodeTitle(tab, path);
            going->progress = -1;
            going->message.clear();
            going->item = -1;
            going->items = 0;
            if (std::exchange(going->addonWait, false) && tab == m_shownTab)
                emit runTimeChanged();
        }
        emit progressChanged();
    } else if (kind == QLatin1String("node.error")) {
        const Error error = Error::fromJson(event.value("error").toObject());
        runs.errors << QVariantMap{{"node", path}, {"shown", topOf(path)}, {"message", error.message},
                                   {"code", error.code}, {"hint", error.hint}};
        if (tab == m_shownTab)
            emit errorsChanged();
    }
    // Each level holding the node takes the event: the node itself, and each group around it
    // as its inside's state.
    for (const QString &top : levels) {
        const bool inner = top != path;
        NodeView &view = runs.nodes[top];
        // A run that reaches the node knows better than the last check: it runs, or its error
        // says what is missing.
        view.notice.clear();
        view.addonWait = false; // its end, or its start, is no wait for the add-on
        // The node's own end says where it is and the Continue's pending state is over; running and a cancel's skip do not (a cancelled
        // Continue leaves the node waiting).
        if (!inner && (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached") || kind == QLatin1String("node.waiting")
                       || kind == QLatin1String("node.error")
                       || (kind == QLatin1String("node.skipped") && event.value("reason") != QLatin1String("cancelled"))))
            view.continuing.clear();
        auto setState = [&](const QString &state) {
            if (inner)
                view.inner.insert(path, state);
            else
                view.state = state;
        };
        if (kind == QLatin1String("node.running")) {
            setState(QStringLiteral("running"));
            view.progress = -1;
            if (!inner)
                view.live = false;
            // The last run's items stay until this run's first item event or progress makes placeholders.
            if (!inner || m_nodeInfo.value(top).resultFrom == path) {
                view.itemsStale = !view.items.isEmpty();
                view.runningItem = -1;
            }
        } else if (kind == QLatin1String("node.item")) {
            // One item of a mapped node ended, or was served from the cache (9.4): the strip fills as they come.
            if (!inner || m_nodeInfo.value(top).resultFrom == path)
                takeItems(view, top, kind, event);
        } else if (kind == QLatin1String("node.preview")) {
            const QJsonObject thumbnail = event.value("thumbnails").toObject().value("preview").toObject();
            // A group's card shows its inside's frame as its picture while that runs, until the
            // group's own result replaces it.
            if (thumbnail.isEmpty())
                continue;
            view.thumbnail = thumbnail.value("url").toString();
            view.thumbnailWidth = thumbnail.value("width").toInt();
            view.thumbnailHeight = thumbnail.value("height").toInt();
            view.imagePath = thumbnail.value("source").toString();
            view.live = true;
        } else if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached") || kind == QLatin1String("node.waiting")) {
            // node.waiting (9.10): the run ended at a Pause or Choose Images, which shows what it holds as a sink does, and waits for you.
            const bool waiting = kind == QLatin1String("node.waiting");
            setState(waiting ? QStringLiteral("waiting") : event.value("frozen").toBool() ? QStringLiteral("frozen") : QStringLiteral("cached"));
            if (!inner) {
                if (waiting) {
                    view.sent = m_sentSeeds.value(run);
                    view.atPause = seedLiterals(m_canvas->document(), m_registry);
                }
                view.resolved = event.value("auto").toObject();
                view.held.clear();
                for (const QJsonValue &hash : event.value("held").toArray())
                    view.held << hash.toString();
            }
            view.progress = -1;
            if (!inner && !waiting)
                view.key = event.value("key").toString();
            if (event.value("frozen").toBool()) // an untitled document's run: the scheduler knows no file that holds it
                for (int i = 0; i < m_workflows->count(); ++i)
                    if (const QString key = event.value("key").toString(); tabId(i) == tab && m_workflows->frozenKeysOf(i).contains(key))
                        holdFrozen(i, {key});
            if (!inner || m_nodeInfo.value(top).resultFrom == path)
                takeItems(view, top, kind, event);
            if (kind == QLatin1String("node.done")) {
                const qreal seconds = event.value("seconds").toDouble();
                if (inner) {
                    view.innerSeconds.insert(path, seconds);
                    qreal sum = 0;
                    for (const qreal s : std::as_const(view.innerSeconds))
                        sum += s;
                    view.seconds = sum;
                } else {
                    view.seconds = seconds;
                }
            }
            if (!inner) {
                view.replayed = !m_order.contains(run);
                // A mask painted on the node's file goes when the run found the file written over.
                if (!view.replayed && !waiting && tab == m_shownTab && !m_nodeInfo.value(top).imageFile.isEmpty()) {
                    m_canvas->pictureRan(top);
                    // The slot of a cropping node stays the file: read it again, as the run did (it may be written over).
                    if (!m_nodeInfo.value(top).crop.isEmpty())
                        requestInputPreview(top);
                }
                const QJsonObject outputs = event.value("outputs").toObject();
                // A 3D view's cloud (spec 2.6, 14.6): the file of its fugue/points output.
                view.points.clear();
                view.splatPose.clear();
                view.cloudPhoto.clear();
                ++view.cloudRuns;
                {
                    const Photo photo = photoOf(tab, top);
                    view.cloudSource = photo.source;
                    view.cloudPicture = photo.picture;
                    view.cloudFile = photo.file;
                }
                for (auto it = outputs.begin(); it != outputs.end(); ++it)
                    if (const QString data = it.value().toObject().value("data").toString();
                        data == QLatin1String("fugue/points") || data == QLatin1String("fugue/splat")) {
                        const QJsonObject meta = it.value().toObject().value("meta").toObject();
                        view.points = it.value().toObject().value("path").toString();
                        view.cloudPhoto = meta.value("photo").toString();
                        view.splatPose = meta.value("pose").toObject().toVariantMap();
                        break;
                    }
                for (auto it = outputs.begin(); it != outputs.end(); ++it)
                    if (const QString text = chipText(it.value()); !text.isEmpty())
                        view.values.insert(it.key(), text);
                // The whole text of each text output, for the text window's view of a linked input (#715); a huge one is cut.
                view.texts.clear();
                view.textKey.clear();
                for (auto it = outputs.begin(); it != outputs.end(); ++it)
                    if (it.value().isString())
                        view.texts.insert(it.key(), it.value().toString().left(maxResultText));
            }
            const QJsonObject thumbnails = event.value("thumbnails").toObject();
            if (!inner && m_nodeInfo.value(top).compares) {
                // Compare Images: the viewer takes A and B (the inputs' thumbnails) and the two
                // outputs; the slot's size is A's, its file the composite.
                const QJsonObject inputs = event.value("inputThumbnails").toObject();
                view.compare.clear();
                const auto take = [&](const char *key, const QJsonObject &from, const char *name) {
                    const QJsonObject t = from.value(QLatin1String(name)).toObject();
                    if (!t.value("url").toString().isEmpty())
                        view.compare.insert(QLatin1String(key), QVariantMap{{"url", t.value("url").toString()},
                            {"source", t.value("source").toString()},
                            {"fileUrl", QUrl::fromLocalFile(t.value("source").toString()).toString()}, {"width", t.value("width").toInt()},
                            {"height", t.value("height").toInt()}});
                };
                take("a", inputs, "a");
                take("b", inputs, "b");
                take("difference", thumbnails, "difference");
                take("composite", thumbnails, "composite");
                view.media.clear();
                const QVariantMap a = view.compare.value("a").toMap();
                if (!a.isEmpty()) {
                    view.thumbnail = a.value("url").toString();
                    view.thumbnailWidth = a.value("width").toInt();
                    view.thumbnailHeight = a.value("height").toInt();
                    view.imagePath = view.compare.value("composite").toMap().value("source").toString();
                    view.thumbnailFile.clear();
                    view.text.clear();
                }
            } else if (!thumbnails.isEmpty() && (!inner || m_nodeInfo.value(top).resultFrom == path)) {
                const QJsonObject thumbnail = thumbnails.contains("image")  ? thumbnails.value("image").toObject()
                                              : thumbnails.contains("file") ? thumbnails.value("file").toObject()
                                                                            : thumbnails.begin().value().toObject();
                view.thumbnail = thumbnail.value("url").toString();
                view.thumbnailWidth = thumbnail.value("width").toInt();
                view.thumbnailHeight = thumbnail.value("height").toInt();
                view.imagePath = thumbnail.value("source").toString();
                view.thumbnailFile = m_nodeInfo.value(top).savesFile ? thumbnail.value("file").toString() : QString();
                view.text = thumbnail.value("label").toString();
                view.textAspect = view.thumbnailWidth > 0 && view.thumbnail.isEmpty()
                                      ? qreal(view.thumbnailHeight) / view.thumbnailWidth : 0.5;
                view.media.clear();
                if (!thumbnail.value("mediaPath").toString().isEmpty()) {
                    view.media = playerOf(thumbnail);
                    view.media.insert("file", view.thumbnailFile);
                }
            } else if (!inner) {
                // What a Preview shows when it is a text or a number: its excerpt in the slot.
                const QJsonObject shown = event.value("shown").toObject();
                for (auto it = shown.begin(); it != shown.end(); ++it) {
                    if (it.value().isObject() || it.value().isArray())
                        continue;
                    QString excerpt = it.value().isString() ? it.value().toString() : chipText(it.value());
                    // The slot wraps and elides what does not fit its box; this only bounds a huge text.
                    if (excerpt.size() > 8000)
                        excerpt = excerpt.left(7999) + QChar(0x2026);
                    // The whole text is what the text window opens: a Preview has no output to find it in.
                    if (it.value().isString()) {
                        view.texts.insert(it.key(), it.value().toString().left(maxResultText));
                        view.textKey = it.key();
                    }
                    view.text = excerpt;
                    view.textAspect = 0.5;
                    view.media.clear();
                    view.thumbnail.clear();
                    view.imagePath.clear();
                    break;
                }
            }
        } else if (kind == QLatin1String("node.skipped")) {
            // Cancelled before it started: it would still run.
            setState(event.value("reason") == QLatin1String("cancelled") ? QStringLiteral("stale") : QStringLiteral("skipped"));
            view.progress = -1;
        } else if (kind == QLatin1String("node.error")) {
            const Error error = Error::fromJson(event.value("error").toObject());
            setState(QStringLiteral("error"));
            view.progress = -1;
            // An inner node's error names its path id (5.6).
            setError(view, error, path, inner);
        }
        show(tab, top);
    }
    if (tab == m_shownTab) {
        updateRunning();
        noteWaiting();
    }
    if (kind == QLatin1String("node.waiting"))
        noteTabStates(); // a background tab's run paused for a pick
}

CanvasRuns::ItemView CanvasRuns::itemOf(const QJsonObject &thumbnail, const QJsonValue &value) {
    ItemView item;
    item.state = QStringLiteral("done");
    const QString media = thumbnail.value("mediaPath").toString();
    if (!thumbnail.value("url").toString().isEmpty()) {
        item.thumbnail = thumbnail.value("url").toString();
        item.width = thumbnail.value("width").toInt();
        item.height = thumbnail.value("height").toInt();
        item.imagePath = thumbnail.value("source").toString();
        item.file = thumbnail.value("file").toString();
    } else if (!media.isEmpty()) {
        item.text = thumbnail.value("label").toString();
        item.width = thumbnail.value("width").toInt();
        item.height = thumbnail.value("height").toInt();
        item.file = thumbnail.value("file").toString();
        item.media = playerOf(thumbnail);
    } else if (value.isString()) {
        item.text = value.toString().size() > 8000 ? value.toString().left(7999) + QChar(0x2026) : value.toString();
    } else if (value.isDouble() || value.isBool()) {
        item.text = chipText(value);
    }
    return item;
}

bool CanvasRuns::takeItems(NodeView &view, const QString &top, const QString &kind, const QJsonObject &event) const {
    // A new result starts at its first item.
    const auto fresh = [&] {
        if (const QString row = rowFor(top); !row.isEmpty())
            m_canvas->resetItem(row);
    };
    const auto clear = [&] {
        const bool had = !view.items.isEmpty();
        fresh();
        view.items.clear();
        view.itemsStale = false;
        view.runningItem = -1;
        return had;
    };
    // The placeholders of a run's first item event or progress: every item still to come, none finished.
    const auto placeholders = [&](int count) {
        if (!view.itemsStale && view.items.size() == count)
            return false;
        view.items = QList<ItemView>(count);
        view.itemsStale = false;
        view.runningItem = -1;
        fresh();
        return true;
    };
    if (kind == QLatin1String("node.item") || kind == QLatin1String("node.progress")) {
        const int count = event.value("items").toInt();
        const int index = event.value("item").toInt(-1);
        if (count < 2 || index < 0 || index >= count)
            return count < 2 && kind == QLatin1String("node.item") ? clear() : false;
        bool changed = placeholders(count);
        if (kind == QLatin1String("node.progress")) {
            if (view.runningItem != index) {
                view.runningItem = index;
                if (view.items.at(index).state == QLatin1String("pending"))
                    view.items[index].state = QStringLiteral("running");
                changed = true;
            }
            return changed;
        }
        // The item ended: its own outputs, a value each, and the thumbnails made for them.
        const QJsonObject thumbnails = event.value("thumbnails").toObject();
        const QJsonObject outputs = event.value("outputs").toObject(), shown = event.value("shown").toObject();
        const QString key = thumbnails.contains("image") ? QStringLiteral("image") : thumbnails.contains("file") ? QStringLiteral("file")
                            : thumbnails.isEmpty() ? QString() : thumbnails.begin().key();
        QJsonValue value = outputs.value(key);
        for (auto it = outputs.begin(); value.isUndefined() && it != outputs.end(); ++it)
            if (!it.value().isObject() && !it.value().isArray())
                value = it.value();
        for (auto it = shown.begin(); value.isUndefined() && it != shown.end(); ++it)
            if (!it.value().isObject() && !it.value().isArray())
                value = it.value();
        ItemView item = itemOf(thumbnails.value(key).toObject(), value);
        item.state = event.value("cached").toBool() ? QStringLiteral("cached") : QStringLiteral("done");
        view.items[index] = item;
        if (view.runningItem == index)
            view.runningItem = -1;
        return true;
    }
    // The node ended: its lists are the whole result, whatever the item events said.
    const ListOf list = listOf(event, view.itemsStale ? 0 : int(view.items.size()));
    if (list.key.isEmpty())
        return clear();
    const QList<ItemView> was = view.itemsStale ? QList<ItemView>() : view.items;
    if (was.size() != list.values.size())
        fresh();
    QList<ItemView> items;
    for (int i = 0; i < list.values.size(); ++i) {
        ItemView item = itemOf(list.thumbnails.at(i).toObject(), list.values.at(i));
        const bool cached = kind == QLatin1String("node.cached") || (was.size() == list.values.size() && was.at(i).state == QLatin1String("cached"));
        item.state = cached ? QStringLiteral("cached") : QStringLiteral("done");
        // A waiting node (9.10): the hash of each picture, what a pick is written as.
        const QJsonArray held = event.value("held").toArray();
        if (kind == QLatin1String("node.waiting") && held.size() == list.values.size())
            item.hash = held.at(i).toString();
        items.append(item);
    }
    view.items = items;
    view.itemsStale = false;
    view.runningItem = -1;
    return true;
}

void CanvasRuns::refreshNodeTypes() {
    m_service->reloadNodeTypes();
    refreshInputs();
    scheduleCheck(false);
}

void CanvasRuns::scheduleCheck(bool edit) {
    m_checkFromEdit |= edit;
    m_checkTimer.start();
}

void CanvasRuns::checkNow() {
    m_checkTimer.stop();
    const QString tab = currentTab();
    if (tab.isEmpty())
        return;
    const int ticket = ++m_ticket;
    // The check this replaces is never answered: an edit it was asked for counts here.
    const bool edit = m_checkFromEdit || (m_asked.tab == tab && m_asked.edit);
    m_asked = {tab, m_tabs[tab].epoch, m_tabs[tab].edits, edit};
    m_checkFromEdit = false;
    RunRequest request;
    request.document = m_canvas->document();
    request.workflow = m_workflows->pathOf(m_workflows->current());
    request.entered = m_canvas->scopePath();
    // After a Continue the nodes show as that run left them: the same answers, so what it made shows done, not stale.
    if (m_continued.value(tab))
        request.pauses = QStringLiteral("stored");
    m_service->check(request, ticket);
}

void CanvasRuns::onChecked(int ticket, const QJsonObject &nodes, const QJsonArray &problems, const QJsonArray &checkErrors,
                           const QJsonObject &gpu, const QJsonObject &runTime, const QJsonObject &cost) {
    if (ticket != m_ticket || m_asked.tab.isEmpty())
        return;
    const Ticket asked = std::exchange(m_asked, {});
    TabRuns &runs = m_tabs[asked.tab];
    // A run that started or ended since the check was asked knows better.
    if (runs.busy > 0 || runs.epoch != asked.epoch)
        return;
    if (runs.gpu != gpu) {
        runs.gpu = gpu;
        if (asked.tab == m_shownTab)
            emit gpuMemoryChanged();
    }
    if (runs.time != runTime) {
        runs.time = runTime;
        if (asked.tab == m_shownTab)
            emit runTimeChanged();
    }
    if (runs.cost != cost) {
        runs.cost = cost;
        if (asked.tab == m_shownTab)
            emit runCostChanged();
    }
    runs.footer = footerSums(nodes, runTime, gpu); // once per check, so each node's footer is a lookup
    runs.checkKeys.clear();
    QHash<QString, NodeView> next;
    QSet<QString> waited; // the nodes the last run ended at: they keep waiting while the check says they would run (9.10)
    for (auto it = nodes.begin(); it != nodes.end(); ++it) {
      for (const QString &top : levelsOf(it.key())) {
        if (!next.contains(top)) {
            NodeView view = runs.nodes.value(top);
            if (view.state == QLatin1String("waiting"))
                waited.insert(top);
            // An error stays until the workflow is edited, a group's inner one too.
            const bool failed = aggregate(view) == QLatin1String("error") && !view.fromCheck;
            view.inner.clear();
            view.warnings.clear();
            view.notice.clear();
            view.runsOn.clear();
            view.predictedSize.clear();
            if (asked.edit || !failed) {
                view.clearError();
                view.state.clear();
            } else {
                view.state = QStringLiteral("error");
            }
            next.insert(top, view);
        }
        NodeView &view = next[top];
        const QString state = it.value().toObject().value("state").toString();
        if (top == it.key()) {
            view.runsOn = it.value().toObject().value("runsOn").toString();
            view.predictedSize = predictedText(it.value().toObject().value("sizes").toObject());
            if (const QString key = it.value().toObject().value("key").toString(); !key.isEmpty() && runs.edits == asked.edits)
                runs.checkKeys.insert(it.key(), key);
        }
        if (top != it.key()) {
            const bool failed = runs.nodes.value(top).inner.value(it.key()) == QLatin1String("error");
            view.inner.insert(it.key(), failed && !asked.edit ? QStringLiteral("error") : state);
        } else if (waited.contains(top) && state == QLatin1String("stale")) {
            view.state = QStringLiteral("waiting");
            // The run ended at this node and it still has no answer to run with: the check does not know it waits (9.10).
        } else if (view.state != QLatin1String("error")) {
            view.state = state;
        }
      }
    }
    for (const QJsonValue &value : problems) {
        const Error error = Error::fromJson(value.toObject());
        if (error.severity != Error::Severity::Warning || error.node.isEmpty())
            continue;
        for (const QString &top : levelsOf(error.node)) {
            if (!next.contains(top))
                continue;
            next[top].warnings << error.message;
            if (next[top].notice.isEmpty() && cannotRunNow(error))
                next[top].notice = shownMessage(error);
        }
    }
    // Nodes the check has no state for (not part of any output) keep their last values only.
    for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it) {
        if (next.contains(it.key()))
            continue;
        NodeView view = it.value();
        const bool failed = aggregate(view) == QLatin1String("error") && !view.fromCheck;
        view.inner.clear();
        view.warnings.clear();
        view.notice.clear();
        view.runsOn.clear();
        view.predictedSize.clear();
        if (asked.edit || !failed) {
            view.state.clear();
            view.clearError();
        } else {
            view.state = QStringLiteral("error");
        }
        next.insert(it.key(), view);
    }
    // What a node's kernel found wrong in its own values (check(), #600) shows as the node's error, as a run's does, and goes
    // with the next check that does not find it. A node a run failed on keeps the run's words.
    runs.checkErrors.clear();
    if (!nodes.isEmpty()) {
        for (const QJsonValue &value : checkErrors) {
            const Error error = Error::fromJson(value.toObject());
            if (error.node.isEmpty())
                continue;
            runs.checkErrors << QVariantMap{{"node", error.node}, {"shown", topOf(error.node)}, {"message", error.message},
                                            {"code", error.code}, {"hint", error.hint}, {"input", error.input}};
            for (const QString &top : levelsOf(error.node)) {
                NodeView &view = next[top];
                if (view.state == QLatin1String("error") && !view.fromCheck)
                    continue;
                if (view.fromCheck && top == error.node)
                    continue; // the first of its errors is the one shown
                view.state = QStringLiteral("error");
                setError(view, error, error.node, top != error.node);
                view.fromCheck = true;
            }
        }
    }
    if (asked.edit)
        runs.errors.clear();
    runs.nodes = next;
    noteRunsOn();
    if (asked.tab == m_shownTab) {
        for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it)
            show(asked.tab, it.key());
        emit errorsChanged();
    }
    noteWaiting();
    noteTabStates(); // a node deleted or a pause removed takes the waiting mark away
    emit checkApplied();
}

QStringList CanvasRuns::runningNodes() const {
    QStringList list;
    const TabRuns runs = m_tabs.value(m_shownTab);
    for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it)
        if (const QString row = rowFor(it.key()); !row.isEmpty() && aggregate(it.value()) == QLatin1String("running"))
            list << row;
    return list;
}

// Only when the set changes: the dots' Repeater is remade from it.
void CanvasRuns::updateRunning() {
    const QStringList running = runningNodes();
    if (running == m_running)
        return;
    m_running = running;
    emit runningNodesChanged();
}

QVariantList CanvasRuns::runningWires() const {
    const QStringList running = runningNodes();
    QVariantList wires;
    if (running.isEmpty())
        return wires;
    const LinkList *links = m_canvas->links();
    for (const int row : m_canvas->linkRows(running)) {
        const QModelIndex index = links->index(row);
        if (running.contains(links->data(index, LinkList::ToNode).toString()))
            // The row, not the path: the dot reads the wire's live path, so it follows a node that moves or grows
            // under a run (a thumbnail does) and never travels along where the wire used to be.
            wires << QVariantMap{{"row", row}, {"path", links->data(index, LinkList::Path)}, {"color", links->data(index, LinkList::Color)}};
    }
    return wires;
}

void CanvasRuns::showError(const QString &node) { m_canvas->reveal(node); }

// Running first; then a failure not yet seen (a Continue that fails before its node leaves the node waiting, and the error must show);
// then a pause that waits for a pick; then done.
QString CanvasRuns::stateOfTab(const QString &tab) const {
    const auto found = m_tabs.constFind(tab);
    if (found != m_tabs.cend() && found->busy > 0)
        return QStringLiteral("running");
    if (m_endedMark.value(tab) == QLatin1String("failed"))
        return QStringLiteral("failed");
    if (found != m_tabs.cend()) {
        // A waiting node counts while its node is in the tab's document, at any level (the shown tab's is the canvas's; a document
        // replaced or a node deleted takes it away).
        const bool shown = tab == m_shownTab;
        const Document whole = shown ? m_canvas->document() : Document();
        bool waits = false;
        for (auto it = found->nodes.cbegin(); it != found->nodes.cend() && !waits; ++it)
            waits = it->state == QLatin1String("waiting") && (!shown || whole.graph.nodes.contains(topOf(it.key())));
        if (waits)
            return QStringLiteral("waiting");
    }
    return m_endedMark.value(tab);
}

// The map is made from the open tabs, so a closed tab has no state however its run ends; it tells only when it changed.
void CanvasRuns::noteTabStates() {
    QVariantMap now;
    for (const QVariant &each : m_workflows->tabs()) {
        const QString id = each.toMap().value("id").toString();
        if (const QString state = stateOfTab(id); !state.isEmpty())
            now.insert(id, state);
    }
    if (now == m_tabStates)
        return;
    m_tabStates = now;
    emit tabStatesChanged();
}

QString CanvasRuns::tabTip(const QString &tab) const {
    const QString state = m_tabStates.value(tab).toString();
    if (state.isEmpty())
        return {};
    const TabRuns runs = m_tabs.value(tab);
    QString words;
    if (state == QLatin1String("running")) {
        words = runs.clock.running() ? tr("Running") : tr("Waiting in the queue");
        if (runs.clock.running()) {
            const QVariantMap left = runTimeView(runs.timeAtStart, double(runs.clock.seconds()));
            if (!left.isEmpty())
                words += QStringLiteral(", ") + left.value("text").toString();
        }
    } else if (state == QLatin1String("waiting")) {
        words = tr("Waiting for your pick");
    } else if (state == QLatin1String("failed")) {
        // The error's text is not ours: one line, and not longer than a tooltip should be (the tab shows it as plain text).
        QString first = runs.errors.isEmpty() ? QString() : runs.errors.first().toMap().value("message").toString().simplified();
        if (first.size() > 160)
            first = first.left(159) + QStringLiteral("…");
        words = first.isEmpty() ? tr("Failed") : tr("Failed: %1").arg(first);
    } else {
        words = tr("Done");
    }
    QStringList services;
    for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it)
        if (!it->runsOn.isEmpty() && !services.contains(it->runsOn))
            services << it->runsOn;
    services.sort();
    return services.isEmpty() ? words : tr("%1 (on %2)").arg(words, services.join(QStringLiteral(", ")));
}

void CanvasRuns::revealFailure() {
    const QVariantList errors = m_tabs.value(m_shownTab).errors;
    if (!errors.isEmpty())
        m_canvas->reveal(errors.first().toMap().value("shown").toString());
}

// What each node of the shown workflow is, for its slot: a node made to show a result
// (Preview, Save Image) and the image file a file input names (Load Image).
void CanvasRuns::readNodes() {
    m_nodeInfo.clear();
    if (!m_registry)
        return;
    // The level shown: its cards are the ones with a slot.
    const Document document = m_canvas->scopeDocument();
    const Document whole = m_canvas->document(); // the groups, for the face of an instance
    for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it) {
        NodeInfo info;
        info.savesFile = it->type == QLatin1String("fugue/save-image") || it->type == QLatin1String("fugue/save-video")
                         || it->type == QLatin1String("fugue/save-audio");
        info.compares = it->type == QLatin1String("fugue/compare-images");
        info.crops = it->type == QLatin1String("fugue/crop") || it->type == QLatin1String("fugue/rotate"); // Rotate shows its input too (#953)
        info.picksFrame = it->type == QLatin1String("fugue/video-frame");
        info.waits = it->type == QLatin1String("fugue/pause") ? QStringLiteral("pause")
                     : it->type == QLatin1String("fugue/choose-images") ? QStringLiteral("choose")
                     : info.picksFrame ? QStringLiteral("frame") : QString();
        if (const InputValue video = it->inputs.value(QStringLiteral("video")); info.picksFrame && video.kind() == InputValue::Kind::Link)
            info.videoFrom = keyFor(video.from().node);
        if (info.crops) {
            const InputValue image = it->inputs.value(QStringLiteral("image"));
            if (image.kind() == InputValue::Kind::Link)
                info.cropFrom = keyFor(image.from().node);
        }
        info.showsResult = it->type == QLatin1String("fugue/preview") || info.savesFile || info.compares || (!info.waits.isEmpty() && !info.picksFrame);
        info.picture = m_canvas->showsPicture(it.key());
        info.hideOverride = m_canvas->pictureOverride(it.key()) == PictureOverride::Hide;
        if (info.compares) {
            // What made A and B names them: the linked node's title, else the plain letter.
            const auto labelOf = [&](const char *name, const QString &fallback) {
                const InputValue value = it->inputs.value(QLatin1String(name));
                if (value.kind() != InputValue::Kind::Link)
                    return fallback;
                const QString title = m_canvas->nodeTitle(value.from().node);
                return title.isEmpty() ? fallback : title;
            };
            info.labelA = labelOf("a", QStringLiteral("A"));
            info.labelB = labelOf("b", QStringLiteral("B"));
        }
        // A Load Image that crops or resizes, or may (linked).
        const auto resizing = [](const Node &node) {
            const InputValue resize = node.inputs.value(QStringLiteral("resize"));
            return node.type == QLatin1String("fugue/load-image")
                   && (resize.kind() == InputValue::Kind::Link
                       || (resize.kind() == InputValue::Kind::Literal && resize.literal().toBool()));
        };
        const auto cropOf = [](const InputValue &crop) {
            return crop.kind() == InputValue::Kind::Link ? QStringLiteral("linked") : crop.literal().toString().trimmed();
        };
        info.loadsImage = it->type == QLatin1String("fugue/load-image");
        if (info.loadsImage)
            info.crop = cropOf(it->inputs.value(QStringLiteral("crop")));
        info.reshapes = resizing(*it) || !info.crop.isEmpty();
        // A group instance is typed by its face (its exposed ports), so a group that exposes a Load Image's
        // file shows that picture as a Load Image does, and its first image output shows its result.
        std::optional<NodeType> face;
        const NodeType *type = m_registry->nodeTypeFor(it->type, it->version.major);
        if (const GroupDefinition *group = type ? nullptr : whole.group(it->type)) {
            face = groupFace(whole, *m_registry, it->type);
            type = &*face;
            for (const GroupOutput &output : group->outputs) {
                const OutputSpec *spec = face->output(output.name);
                if (spec && spec->type.type.id == QLatin1String("image") && !spec->type.list) {
                    info.resultFrom = keyFor(it.key()) + QLatin1Char('/') + output.from.node;
                    // The picture of an inner Load Image that crops or resizes, or whose switch the face exposes.
                    const Node inner = group->nodes.value(output.from.node);
                    const bool exposed = inner.type == QLatin1String("fugue/load-image")
                                         && std::any_of(group->inputs.cbegin(), group->inputs.cend(), [&](const GroupInput &input) {
                                                return std::any_of(input.targets.cbegin(), input.targets.cend(), [&](const PortRef &to) {
                                                    return to.node == output.from.node && to.port == QLatin1String("resize");
                                                });
                                            });
                    if (inner.type == QLatin1String("fugue/load-image")) {
                        // The crop a run uses: the instance's value on the exposed input, else the inner node's.
                        info.crop = cropOf(inner.inputs.value(QStringLiteral("crop")));
                        for (const GroupInput &input : group->inputs)
                            for (const PortRef &to : input.targets)
                                if (to.node == output.from.node && to.port == QLatin1String("crop") && it->inputs.contains(input.name))
                                    info.crop = cropOf(it->inputs.value(input.name));
                    }
                    info.reshapes = exposed || resizing(inner) || !info.crop.isEmpty();
                    break;
                }
            }
        }
        if (type) {
            for (const OutputSpec &output : type->outputs) {
                info.splats = info.splats || (output.type.type.id == QLatin1String("fugue/splat") && !output.type.list);
                info.views = info.views || info.splats || (output.type.type.id == QLatin1String("fugue/points") && !output.type.list);
            }
            if (info.views) {
                // The photo the cloud was made from: the picture at its first image input.
                for (const InputSpec &input : type->inputs) {
                    if (input.type.type.id != QLatin1String("image"))
                        continue;
                    const InputValue image = it->inputs.value(input.name);
                    if (image.kind() == InputValue::Kind::Link) {
                        info.overlayFrom = keyFor(image.from().node);
                        info.overlayPort = image.from().port;
                    }
                    break;
                }
            }
            for (const InputSpec &input : type->inputs) {
                const InputValue value = it->inputs.value(input.name);
                // A mask painted over an image input: the slot shows that input's picture (Paint Mask).
                if (input.widget() == QLatin1String("mask") && !input.over.isEmpty() && info.paintsOver.isEmpty()) {
                    info.paintsOver = input.over;
                    const InputValue over = it->inputs.value(input.over);
                    if (over.kind() == InputValue::Kind::Link)
                        info.cropFrom = keyFor(over.from().node);
                }
                if (it->type == QLatin1String("fugue/load-video") && input.widget() == QLatin1String("file")
                    && value.kind() == InputValue::Kind::Literal && value.literal().isString() && !value.literal().toString().isEmpty()) {
                    const QString text = value.literal().toString();
                    const Result<QString> located = inputFilePath(text, m_workflows->pathOf(m_workflows->current()), input.name);
                    info.videoFile = located ? located.value() : text;
                    break;
                }
                if (input.widget() == QLatin1String("file") && value.kind() == InputValue::Kind::Literal
                    && value.literal().isString() && isImagePath(value.literal().toString())) {
                    // As the run will read it: a relative path is the workflow folder's.
                    const QString text = value.literal().toString();
                    const Result<QString> located = inputFilePath(text, m_workflows->pathOf(m_workflows->current()), input.name);
                    info.imageFile = located ? located.value() : text;
                    break;
                }
            }
        }
        if (info.showsResult || info.followsInput() || info.views || !info.imageFile.isEmpty() || !info.videoFile.isEmpty() || info.picksFrame
            || !info.resultFrom.isEmpty() || !info.picture || info.reshapes)
            m_nodeInfo.insert(keyFor(it.key()), info);
    }
    TabRuns &runs = m_tabs[m_shownTab];
    for (auto it = m_nodeInfo.cbegin(); it != m_nodeInfo.cend(); ++it)
        if ((it->showsResult || it->followsInput() || it->views || it->picksFrame) && !runs.nodes.contains(it.key()))
            runs.nodes.insert(it.key(), NodeView{});
}

QSet<QString> CanvasRuns::noPictures() const {
    QSet<QString> hidden, followed;
    for (auto it = m_nodeInfo.cbegin(); it != m_nodeInfo.cend(); ++it) {
        if (!it->picture) {
            hidden.insert(it.key());
            if (!it->resultFrom.isEmpty())
                hidden.insert(it->resultFrom); // a group's picture is its inside's
        }
        else if (it->followsInput() && !it->cropFrom.isEmpty())
            followed.insert(it->cropFrom); // the picture a shown Crop or Paint Mask draws over
        else if (it->views && !it->overlayFrom.isEmpty())
            followed.insert(it->overlayFrom); // the photo a shown 3D view lays over its viewport
        // The video a Video Frame steps through, also when its own picture is hidden: waiting, it shows its face anyway (9.10).
        if (it->picksFrame && !it->videoFrom.isEmpty())
            followed.insert(it->videoFrom);
    }
    return hidden - followed;
}

// After an edit (a paste, a drop, a pick, an undo): a Load Image whose file changed shows the
// new one; its last result goes, being of the old file.
void CanvasRuns::refreshInputs() {
    const QHash<QString, NodeInfo> before = m_nodeInfo;
    readNodes();
    TabRuns &runs = m_tabs[m_shownTab];
    QSet<QString> nodes;
    for (auto it = before.cbegin(); it != before.cend(); ++it)
        nodes.insert(it.key());
    for (auto it = m_nodeInfo.cbegin(); it != m_nodeInfo.cend(); ++it)
        nodes.insert(it.key());
    for (const QString &node : std::as_const(nodes)) {
        const QString was = inputFileOf(before.value(node)), now = inputFileOf(m_nodeInfo.value(node));
        // Another crop makes the last result another picture, as another file does: the slot shows the file again.
        const bool recropped = before.contains(node) && before.value(node).crop != m_nodeInfo.value(node).crop;
        if (was == now && !recropped) {
            // A new Preview or Save Image: its placeholder. A Crop wired to another node: that picture.
            // A picture shown or hidden (the mode, the node's override): its slot comes or goes (#263).
            const bool pictureChanged = before.value(node).picture != m_nodeInfo.value(node).picture;
            if (!before.contains(node) || before.value(node).reshapes != m_nodeInfo.value(node).reshapes
                || before.value(node).cropFrom != m_nodeInfo.value(node).cropFrom || before.value(node).videoFrom != m_nodeInfo.value(node).videoFrom
                || before.value(node).overlayFrom != m_nodeInfo.value(node).overlayFrom
                || before.value(node).overlayPort != m_nodeInfo.value(node).overlayPort || pictureChanged)
                show(m_shownTab, node);
            if (pictureChanged)
                requestInputPreview(node);
            continue;
        }
        if (runs.nodes.contains(node)) {
            NodeView &view = runs.nodes[node];
            view.thumbnail.clear();
            view.imagePath.clear();
            view.text.clear();
            view.textKey.clear();
            view.media.clear();
            if (was != now) {
                view.inputMedia.clear();
                view.inputThumbnail.clear();
                view.inputMissing = false;
            }
        }
        requestInputPreview(node);
        show(m_shownTab, node);
    }
}

void CanvasRuns::requestInputPreview(const QString &node) {
    const QString file = inputFileOf(m_nodeInfo.value(node));
    // A hidden picture is not made (#263).
    if (file.isEmpty() || !m_nodeInfo.value(node).picture || !m_rowsMade.contains(rowFor(node)))
        return;
    m_service->previewFile(m_shownTab + '\n' + node, file, !m_nodeInfo.value(node).videoFile.isEmpty());
}

void CanvasRuns::onFilePreviewed(const QString &token, const QString &path, const QJsonObject &thumbnail) {
    const QString tab = token.section('\n', 0, 0), node = token.section('\n', 1);
    if (tab != m_shownTab || inputFileOf(m_nodeInfo.value(node)) != path)
        return; // the file changed since
    NodeView &view = m_tabs[tab].nodes[node];
    view.inputMedia = thumbnail.value("type") == QLatin1String("video") ? playerOf(thumbnail) : QVariantMap();
    view.inputMissing = thumbnail.value("missing").toBool();
    view.inputThumbnail = thumbnail.value("url").toString();
    view.inputWidth = thumbnail.value("width").toInt();
    view.inputHeight = thumbnail.value("height").toInt();
    show(tab, node);
    emit inputPreviewed(rowFor(node));
}

const CanvasRuns::ItemView &CanvasRuns::selectedItem(const NodeView &view, const QString &row) const {
    return view.items.at(std::clamp(m_canvas->itemChoice(row), 0, int(view.items.size()) - 1));
}

QString CanvasRuns::imageFile(const QString &row) const {
    const QString node = keyFor(row);
    const NodeView view = m_tabs.value(m_shownTab).nodes.value(node);
    QString path;
    if (m_nodeInfo.value(node).followsInput())
        path = cropSource(m_shownTab, node).path;
    else if (view.items.size() >= 2 && !selectedItem(view, row).imagePath.isEmpty())
        path = selectedItem(view, row).imagePath;
    else if (!view.thumbnail.isEmpty() && !view.imagePath.isEmpty())
        path = view.imagePath;
    else if (view.text.isEmpty())
        path = expandHome(m_nodeInfo.value(node).imageFile);
    return QDir::isAbsolutePath(path) && QFileInfo(path).isFile() ? path : QString();
}

QVariantMap CanvasRuns::filePicture(const QString &row) const {
    const NodeInfo info = m_nodeInfo.value(keyFor(row));
    QUrl url;
    QSize size;
    if (info.paintsOver.isEmpty() && !info.imageFile.isEmpty()) {
        const QString file = expandHome(info.imageFile);
        if (const std::optional<QSize> header = MediaHandle::imageHeaderSize(file); header && QDir::isAbsolutePath(file)) {
            url = QUrl::fromLocalFile(file);
            size = *header;
        }
    }
    // A cropping or resizing node's slot is never painted on: its pixels are not the file's.
    if (url.isEmpty() && !info.reshapes) {
        url = imageUrl(row);
        size = m_canvas->previewSize(row).toSize();
    }
    if (url.isEmpty() || size.isEmpty()) {
        // Said apart: a cropping or resizing node whose file comes from a link has a picture, but none to paint on.
        if (info.reshapes && !m_canvas->linkedFrom(row, QStringLiteral("file")).isEmpty())
            return {{"reshapedLink", true}};
        return {};
    }
    return {{"url", url}, {"width", size.width()}, {"height", size.height()}};
}

QVariantMap CanvasRuns::slotCrop(const QString &row) const {
    const QString node = keyFor(row);
    const NodeInfo info = m_nodeInfo.value(node);
    const auto rect = nodes::picturesize::parseCrop(info.crop);
    if (!rect || info.imageFile.isEmpty() || m_tabs.value(m_shownTab).nodes.value(node).thumbnail.isEmpty()
        || m_shown.value(node).contains(QStringLiteral("thumbnailCrop")))
        return {};
    const std::optional<QSize> file = MediaHandle::imageHeaderSize(expandHome(info.imageFile));
    if (!file)
        return {};
    const QRect cut = nodes::picturesize::cropped(*file, *rect);
    return {{"x", cut.x()}, {"y", cut.y()}, {"width", cut.width()}, {"height", cut.height()},
            {"fileWidth", file->width()}, {"fileHeight", file->height()}};
}

QVariantMap CanvasRuns::inputPicture(const QString &row, const QString &input) const {
    const QString from = m_canvas->linkedFrom(row, input);
    if (from.isEmpty())
        return {};
    const Picture picture = pictureOf(m_shownTab, keyFor(from));
    const QString path = QDir::isAbsolutePath(picture.path) && QFileInfo(picture.path).isFile() ? picture.path : QString();
    if (path.isEmpty() || picture.width <= 0 || picture.height <= 0)
        return {};
    return {{"file", path}, {"width", picture.width}, {"height", picture.height}};
}

QString CanvasRuns::inputFile(const QString &literal) const {
    if (literal.trimmed().isEmpty())
        return {};
    const Result<QString> located = inputFilePath(literal, m_workflows->pathOf(m_workflows->current()), QStringLiteral("mask"));
    return located && QFileInfo(located.value()).isFile() ? located.value() : QString();
}

QUrl CanvasRuns::imageUrl(const QString &row) const {
    const QString path = imageFile(row);
    return path.isEmpty() ? QUrl() : QUrl::fromLocalFile(path);
}

QString CanvasRuns::compareFile(const QString &row, const QString &which) const {
    const QString path = m_tabs.value(m_shownTab).nodes.value(keyFor(row)).compare.value(which).toMap().value("source").toString();
    return QDir::isAbsolutePath(path) && QFileInfo(path).isFile() ? path : QString();
}

QString CanvasRuns::lastPicture() const {
    const auto nodes = m_tabs.value(m_shownTab).nodes;
    // The newest picture a Save Image or a Preview shows, by its file's time.
    QString newest;
    QDateTime when;
    for (auto it = nodes.cbegin(); it != nodes.cend(); ++it) {
        const QFileInfo file(it->imagePath);
        if (!m_nodeInfo.value(it.key()).showsResult || it->thumbnail.isEmpty() || !file.isFile())
            continue;
        if (newest.isEmpty() || file.lastModified() > when) {
            newest = it->imagePath;
            when = file.lastModified();
        }
    }
    return newest;
}

QVariantMap CanvasRuns::gpuMemory() const {
    const QString tab = m_shownTab;
    return gpuMemoryView(m_tabs.value(tab).gpu, [this, tab](const QString &path) { return nodeTitle(tab, path); });
}

QVariantMap CanvasRuns::runTime() const {
    const TabRuns &runs = m_tabs.value(m_shownTab);
    // A question the run waits on (the add-on's, a download's): the time is the person's, not the run's.
    if (runs.clock.running() && asking())
        return {{"text", tr("waiting for your answer")}, {"tip", tr("The run waits for your answer to its question; the time left counts again after it.")}};
    // A node waits for its host's ONNX CUDA add-on (#997): minutes of a download no estimate knows, so no time left.
    if (const Going *going = goingOfTab(m_shownTab); runs.clock.running() && going && going->addonWait)
        return {{"text", tr("waiting for the add-on")}, {"tip", tr("A step waits until the ONNX CUDA add-on is installed on its host; the time left counts again after it.")}};
    return runs.clock.running() ? runTimeView(runs.timeAtStart, double(runs.clock.seconds())) : runTimeView(runs.time);
}

QVariantMap CanvasRuns::runTimeView(const QJsonObject &time, double elapsed) {
    if (!time.contains("nodes")) // no estimate (perhaps the nodes' own times only, for their footers)
        return {};
    const int nodes = time.value("nodes").toInt();
    const double seconds = time.value("seconds").toDouble();
    const bool atLeast = time.value("at_least").toBool();
    if (nodes == 0)
        return elapsed >= 0 ? QVariantMap{} : QVariantMap{{"text", tr("Cached")}, {"tip", tr("Every node is cached: a run takes no time worth saying.")}};
    const QString basis = tr("From the last runs of the same nodes: %1 of %2 nodes have run before.").arg(time.value("known").toInt()).arg(nodes);
    if (elapsed >= 0) {
        // While it goes: what is left of the estimate. One that only counts some of the nodes is not a time left.
        if (atLeast)
            return {};
        const double left = seconds - elapsed;
        return {{"text", left >= 1 ? tr("%1 left").arg(roughDuration(left)) : tr("almost done")}, {"tip", basis}};
    }
    if (seconds < 1)
        return {{"text", atLeast ? tr("at least %1").arg(roughDuration(1)) : roughDuration(seconds)}, {"tip", basis}};
    const QString how = roughDuration(seconds);
    return {{"text", atLeast ? tr("at least %1").arg(how) : tr("about %1").arg(how)}, {"tip", basis}};
}

QVariantMap CanvasRuns::runCost() const {
    return runCostView(m_tabs.value(m_shownTab).cost, m_batch); // a click of Run starts `batch` runs: the toolbar says what the click costs
}

namespace {

// "December" of "2026-12": the month a ledger's figures are for.
QString monthWords(const QString &month) {
    const QDate date = QDate::fromString(month + QStringLiteral("-01"), Qt::ISODate);
    return date.isValid() ? QLocale().monthName(date.month(), QLocale::LongFormat) : month;
}

// The words of one estimate (the whole run's, or one service's): the figure and what qualifies it. Empty for nothing to pay.
QString costWords(const QJsonObject &cost) {
    const QString kind = cost.value("kind").toString();
    const QString amount = cost.value("amount").toString();
    if (kind == QLatin1String("exact"))
        return amount;
    if (kind == QLatin1String("about"))
        return CanvasRuns::tr("about %1").arg(amount);
    if (kind == QLatin1String("at_least"))
        return CanvasRuns::tr("at least %1").arg(amount);
    if (kind == QLatin1String("unknown"))
        return CanvasRuns::tr("price unknown");
    return {};
}

// Why the figure is what it is: how many paid nodes could be priced, and each reason it is "about" or "at least".
QString costTip(const QJsonObject &cost) {
    const int nodes = cost.value("nodes").toInt();
    QStringList lines;
    lines << (cost.value("kind").toString() == QLatin1String("unknown")
                  ? CanvasRuns::tr("No price is known for the paid nodes of this run, so it cannot be worked out. A node whose result is cached costs nothing.")
                  : CanvasRuns::tr("From the prices of the services the nodes run on: %1 of %n paid nodes could be priced. A node whose result is cached costs nothing.", nullptr, nodes)
                        .arg(cost.value("known").toInt()));
    if (cost.value("approximate").toBool())
        lines << CanvasRuns::tr("A price used is not confirmed on the vendor's page, so the figure is about.");
    if (!cost.value("uncounted").toArray().isEmpty() || !cost.value("partial").toArray().isEmpty())
        lines << CanvasRuns::tr("How many items a node makes, or which of them run, is known only when the run starts: the least is counted.");
    if (!cost.value("inputs_unpriced").toArray().isEmpty())
        lines << CanvasRuns::tr("A picture that goes in, or the prompt's tokens, may be billed besides.");
    return lines.join(QLatin1Char('\n'));
}

} // namespace

namespace {

NanoUsd timesRuns(NanoUsd nano, int runs) { return nano > std::numeric_limits<NanoUsd>::max() / runs ? std::numeric_limits<NanoUsd>::max() : nano * runs; }

// An estimate (the run's, or one service's) for `runs` runs alike: the figure the click of Run costs, made once from the sum.
QJsonObject ofRuns(QJsonObject cost, int runs) {
    const QString kind = cost.value("kind").toString();
    if (runs > 1 && (kind == QLatin1String("exact") || kind == QLatin1String("about") || kind == QLatin1String("at_least")))
        cost.insert("amount", roughAmount(timesRuns(NanoUsd(std::llround(cost.value("usd").toDouble() * double(kNanoPerUsd))), runs), kind != QLatin1String("at_least")));
    return cost;
}

} // namespace

QVariantMap CanvasRuns::runCostView(const QJsonObject &once, int runs) {
    if (once.value("nodes").toInt() == 0)
        return {};
    runs = std::max(1, runs);
    const QJsonObject cost = ofRuns(once, runs);
    QVariantList services;
    for (const QJsonValue &value : once.value("services").toArray()) {
        const QJsonObject service = value.toObject();
        services.append(QVariantMap{{"name", service.value("name").toString()}, {"text", costWords(ofRuns(service, runs))}});
    }
    QString figureWords = costWords(cost);
    QString tip = costTip(cost);
    if (runs > 1 && !cost.value("amount").toString().isEmpty()) { // the run's own figure is "price unknown" otherwise, which has no count
        const QString each = costWords(once);
        figureWords = tr("%1 for %n runs", nullptr, runs).arg(figureWords);
        tip += QLatin1Char('\n') + tr("The figure is for the %n runs of one click of Run; one run costs %1.", nullptr, runs).arg(each);
    }
    QVariantMap view{{"text", figureWords}, {"tip", tip}, {"services", services}};
    // The month's budget of the services the run uses (#403 part 4): the one it takes furthest says how much of it the click uses, and a click that
    // would pass a budget, near it (80%) or whose price cannot be kept to one has the readout warn: "warn" (the glyph, in the ordinary ink) near
    // it, "error" past it or unkept, as the memory readout beside it says tight and offloads.
    const QJsonArray budgets = once.value("budget").toArray();
    const QString problem = once.value("budget_problem").toString();
    if (!problem.isEmpty()) { // the ledger that keeps the month does not read: no figure of it is true, so the toolbar says that, and why
        const QString words = tr("budget can't be read");
        view.insert("text", figureWords.isEmpty() ? words : tr("%1 · %2").arg(figureWords, words));
        view.insert("tip", tip + QLatin1Char('\n') + problem);
        view.insert("tone", QStringLiteral("error"));
        view.insert("budgetState", QStringLiteral("unreadable"));
    } else if (!budgets.isEmpty()) {
        BudgetFigure worst;
        int rank = -1;
        QStringList lines;
        for (const QJsonValue &value : budgets) {
            BudgetFigure figure = BudgetFigure::fromJson(value.toObject());
            figure.estimate = timesRuns(figure.estimate, runs);
            figure.runs = runs;
            const BudgetFigure::State state = figure.state();
            const int level = state == BudgetFigure::State::Over ? 3 : state == BudgetFigure::State::Unpriced ? 2 : state == BudgetFigure::State::Near ? 1 : 0;
            if (level > rank || (level == rank && figure.percentAfter() > worst.percentAfter())) {
                worst = figure;
                rank = level;
            }
            const QString budget = roughAmount(figure.budget, false);
            lines << (state == BudgetFigure::State::Unpriced
                          ? tr("%1: a node cannot be priced, so the run cannot be kept to the %2 budget for %3.").arg(figure.instance, budget, monthWords(figure.spend.month))
                          : tr("%1: %2 of the %3 budget for %4 is spent or held; with these %n runs %5%.", nullptr, runs)
                                .arg(figure.instance, roughAmount(figure.spend.taken(), true), budget, monthWords(figure.spend.month)).arg(figure.percentAfter()));
        }
        const BudgetFigure::State state = worst.state();
        const QString words = state == BudgetFigure::State::Over ? tr("over budget")
                              : state == BudgetFigure::State::Unpriced ? tr("budget can't be kept")
                                                                       : tr("%1% of budget").arg(worst.percentAfter());
        view.insert("text", figureWords.isEmpty() ? words : tr("%1 · %2").arg(figureWords, words));
        view.insert("tip", tip + QLatin1Char('\n') + lines.join(QLatin1Char('\n')));
        view.insert("tone", state == BudgetFigure::State::Over || state == BudgetFigure::State::Unpriced ? QStringLiteral("error")
                            : state == BudgetFigure::State::Near                                          ? QStringLiteral("warn")
                                                                                                          : QString());
        view.insert("budgetState", worst.stateName());
    }
    return view;
}

QVariantMap CanvasRuns::gpuMemoryView(const QJsonObject &gpu, const std::function<QString(const QString &)> &title) {
    const QJsonArray places = gpu.value("places").toArray();
    if (places.isEmpty())
        return {};
    const auto gb = gbText;
    const auto rank = [](const QString &fit) { return fit == "offloads" ? 3 : fit == "tight" ? 2 : fit == "unknown" ? 1 : 0; };
    QJsonObject shown = places.first().toObject();
    QStringList tips;
    for (const QJsonValue &value : places) {
        const QJsonObject place = value.toObject();
        if (rank(place.value("fit").toString()) > rank(shown.value("fit").toString()))
            shown = place;
        const QString label = place.value("kind") == "local" ? tr("This computer") : place.value("label").toString();
        const QString where = place.value("gpu").toString().isEmpty() ? label : QStringLiteral("%1 (%2)").arg(label, place.value("gpu").toString());
        const QString peakNode = place.value("peak_node").toString();
        const QString stage = title ? title(peakNode) : QString();
        const QString named = stage.isEmpty() ? peakNode : stage;
        QString tip = place.contains("total_mb")
                          ? tr("%1: about %2 GB of %3 GB at its peak, in %4.").arg(where, gb(place.value("peak_mb").toDouble()), gb(place.value("total_mb").toDouble()), named)
                          : tr("%1: about %2 GB at its peak, in %3.").arg(where, gb(place.value("peak_mb").toDouble()), named);
        const QString free = gb(place.value("free_mb").toDouble());
        const QString fit = place.value("fit").toString();
        if (fit == "fits")
            tip += QLatin1Char(' ') + tr("%1 GB is free: it fits.").arg(free);
        else if (fit == "tight")
            tip += QLatin1Char(' ') + tr("%1 GB is free: the helper moves models it is not using to system memory, which is slower.").arg(free);
        else if (fit == "offloads") {
            const QString needNode = place.value("need_node").toString();
            const QString needTitle = title ? title(needNode) : QString();
            tip += QLatin1Char(' ') + tr("%1 GB is free, and %2 needs %3 GB by itself: it runs from system memory, much slower, or fails.")
                                          .arg(free, needTitle.isEmpty() ? needNode : needTitle, gb(place.value("need_mb").toDouble()));
        }
        else
            tip += QLatin1Char(' ') + tr("How much of its memory is free is not known.");
        if (place.contains("last_run_mb"))
            tip += QLatin1Char(' ') + tr("The last run of the same work held %1 GB.").arg(gb(place.value("last_run_mb").toDouble()));
        const QJsonArray stages = place.value("stages").toArray();
        if (std::any_of(stages.begin(), stages.end(), [](const QJsonValue &s) { return s.toObject().value("size_assumed").toBool(); }))
            tip += QLatin1Char(' ') + tr("A size not known before the run is taken as 1024 × 1024.");
        tips << tip;
    }
    const QString amount = shown.contains("total_mb")
                               ? tr("%1 / %2 GB").arg(gb(shown.value("peak_mb").toDouble()), gb(shown.value("total_mb").toDouble()))
                               : tr("%1 GB").arg(gb(shown.value("peak_mb").toDouble()));
    const QString fit = shown.value("fit").toString();
    return {{"text", shown.value("kind") == "local" ? amount
                         : QStringLiteral("%1 · %2").arg(shown.value("label").toString(), amount)},
            {"tone", fit == "offloads" ? QStringLiteral("error") : fit == "tight" ? QStringLiteral("warn") : QString()},
            {"tip", tips.join(QLatin1Char('\n'))},
            // A press shows the stage the warning is about: the one that does not fit by itself, else the peak.
            {"node", shown.value(fit == "offloads" ? "need_node" : "peak_node").toString()}};
}

QString CanvasRuns::tookText(double seconds) {
    if (seconds < 0.05)
        return {};
    return seconds < 10 ? tr("%1 s").arg(QString::number(seconds, 'f', 1)) : seconds < 60 ? tr("%1 s").arg(qRound(seconds))
                                                                                         : tr("%1 min").arg(QString::number(seconds / 60, 'f', 1));
}

QHash<QString, CanvasRuns::FooterSums> CanvasRuns::footerSums(const QJsonObject &nodes, const QJsonObject &time, const QJsonObject &gpu) {
    QHash<QString, FooterSums> sums;
    const QJsonObject each = time.value("node_seconds").toObject();
    for (auto it = each.begin(); it != each.end(); ++it) {
        const bool stale = nodes.value(it.key()).toObject().value("state").toString() == QLatin1String("stale");
        for (const QString &level : levelsOf(it.key())) {
            FooterSums &sum = sums[level];
            sum.seconds += it.value().toDouble();
            sum.timed = true;
            if (stale) {
                sum.staleSeconds += it.value().toDouble();
                sum.staleTimed = true;
            }
        }
    }
    for (const char *list : {"unknown", "uncounted"})
        for (const QJsonValue &path : time.value(QLatin1String(list)).toArray())
            for (const QString &level : levelsOf(path.toString()))
                sums[level].missing = true;
    for (const QJsonValue &value : gpu.value("places").toArray()) {
        const QJsonObject place = value.toObject();
        const QString label = place.value("kind") == "local" ? tr("This computer") : place.value("label").toString();
        const QString where = place.value("gpu").toString().isEmpty() ? label : QStringLiteral("%1 (%2)").arg(label, place.value("gpu").toString());
        for (const QJsonValue &stageValue : place.value("stages").toArray()) {
            const QJsonObject stage = stageValue.toObject();
            const QJsonObject files = stage.value("files").toObject();
            for (const QString &level : levelsOf(stage.value("node").toString())) {
                FooterSums &sum = sums[level];
                sum.heldMb = std::max(sum.heldMb, qint64(stage.value("held_mb").toDouble()));
                if (stage.contains("measured_mb"))
                    sum.measuredMb = std::max(sum.measuredMb.value_or(0), qint64(stage.value("measured_mb").toDouble()));
                // Each model file once, however many of the stages inside read it.
                for (auto file = files.begin(); file != files.end(); ++file)
                    sum.files.insert(file.key(), qint64(file.value().toDouble()));
                sum.place = where;
            }
        }
    }
    return sums;
}

QVariantMap CanvasRuns::footerView(const FooterFacts &facts) {
    QStringList parts, tips;
    const QString &state = facts.state;
    // The state in a word: the header's mark says it as a glyph, the footer in words (and the tip in a sentence).
    if (state == QLatin1String("cached")) {
        parts << tr("Cached");
        tips << tr("Cached: its last result is used again, so it does not run.");
    } else if (state == QLatin1String("stale")) {
        parts << tr("Will run");
        tips << tr("Will run: something it reads changed since its last result, or it has none yet.");
    } else if (state == QLatin1String("running") && facts.addonWait) {
        parts << tr("Waiting for the add-on");
        tips << tr("Waiting: its job goes when the ONNX CUDA add-on is installed on its host.");
    } else if (state == QLatin1String("running")) {
        parts << tr("Running");
        tips << tr("Running.");
    } else if (state == QLatin1String("frozen")) {
        parts << tr("Frozen");
        tips << tr("Frozen: it keeps its result and does not run.");
    } else if (state == QLatin1String("skipped")) {
        parts << tr("Skipped");
        tips << tr("Skipped: a node before it is muted or failed.");
    } else if (state == QLatin1String("error")) {
        parts << tr("Failed");
        tips << tr("Failed: what went wrong is under the node.");
    } else if (state == QLatin1String("waiting")) {
        parts << tr("Paused");
        tips << tr("Paused: the run waits for you here.");
    }
    // Its time: what the last run took, or, when it would run, what it is expected to take.
    const bool willRun = state == QLatin1String("stale") || state == QLatin1String("running");
    if (willRun && facts.expected && !facts.addonWait) {
        const double expected = *facts.expected;
        const QString rough = roughDuration(std::max(expected, facts.expectedAtLeast ? 1.0 : 0.0));
        parts << (facts.expectedAtLeast ? tr("at least %1").arg(rough) : expected < 1 ? rough : tr("about %1").arg(rough));
        tips << (facts.expectedAtLeast ? tr("Expected: at least %1, from the last runs of the same work; some of it never ran.").arg(rough)
                                       : tr("Expected: %1, from the last runs of the same work.").arg(expected < 1 ? rough : tr("about %1").arg(rough)));
    } else if (state == QLatin1String("cached") || state == QLatin1String("frozen") || state == QLatin1String("waiting")) {
        if (const QString took = tookText(facts.seconds); !took.isEmpty()) {
            parts << took;
            tips << tr("Last run: %1.").arg(took);
        } else if (facts.seconds < 0 && facts.expected && *facts.expected >= 1) {
            // Not run in this session: what the runs of the same work took, as roughly as the run toolbar says it.
            const QString rough = tr("about %1").arg(roughDuration(*facts.expected));
            parts << rough;
            tips << tr("Its runs took %1.").arg(rough);
        }
    }
    if (!facts.size.isEmpty()) {
        parts << facts.size;
        tips << tr("Size: %1.").arg(facts.size);
    }
    // GPU memory, for the work it would do (#602): what its place holds while it runs, then its own model files.
    if (willRun && facts.heldMb > 0) {
        parts << tr("%1 GB VRAM").arg(gbText(double(facts.heldMb)));
        if (facts.modelMb > 0)
            parts << tr("%1 GB model").arg(gbText(double(facts.modelMb)));
        QString tip = facts.modelMb > 0 ? tr("GPU memory on %1: about %2 GB while it runs; its model files are %3 GB.")
                                              .arg(facts.place, gbText(double(facts.heldMb)), gbText(double(facts.modelMb)))
                                        : tr("GPU memory on %1: about %2 GB while it runs.").arg(facts.place, gbText(double(facts.heldMb)));
        if (facts.measuredMb)
            tip += QLatin1Char(' ') + tr("The last run of the same work held %1 GB.").arg(gbText(double(*facts.measuredMb)));
        tips << tip;
    }
    // Where a Save node put its result: the folder (its chip names the file).
    if (!facts.saved.isEmpty() && !willRun) {
        parts << tildePath(QFileInfo(facts.saved).absolutePath());
        tips << tr("Saved to %1").arg(tildePath(facts.saved));
    }
    if (parts.isEmpty())
        return {};
    return {{"parts", parts}, {"tip", tips.join(QLatin1Char('\n'))}};
}

QVariantList CanvasRuns::errors() const {
    const TabRuns runs = m_tabs.value(m_shownTab);
    QVariantList list = runs.errors;
    // A run that failed on a node has said what is wrong there: the run's error wins over a check's, whatever the codes (#607),
    // as on the node itself.
    for (const QVariant &found : runs.checkErrors) {
        const QVariantMap check = found.toMap();
        const bool listed = std::any_of(list.cbegin(), list.cend(), [&](const QVariant &e) {
            return e.toMap().value("node") == check.value("node");
        });
        if (!listed)
            list << found;
    }
    return list;
}

QString CanvasRuns::lastStatus() const { return m_tabs.value(m_shownTab).lastStatus; }

QString CanvasRuns::runsOn() const {
    QStringList services;
    const TabRuns runs = m_tabs.value(m_shownTab);
    for (auto it = runs.nodes.cbegin(); it != runs.nodes.cend(); ++it)
        if (!it->runsOn.isEmpty() && !services.contains(it->runsOn))
            services << it->runsOn;
    services.sort();
    return services.join(QStringLiteral(", "));
}

void CanvasRuns::noteRunsOn() {
    const QString now = runsOn();
    if (now == m_runsOn)
        return;
    m_runsOn = now;
    emit runsOnChanged();
}

QVariantMap CanvasRuns::remoteQuestion() const {
    const auto *ask = m_questions.first(QuestionLedger::Kind::Remote);
    if (!ask)
        return {};
    return {{"run", ask->run}, {"services", ask->payload.toArray().toVariantList()}};
}

QVariantMap CanvasRuns::downloadQuestion() const {
    const auto *ask = m_questions.first(QuestionLedger::Kind::Download);
    if (!ask)
        return {};
    QVariantMap question = ask->payload.toObject().toVariantMap();
    question.insert("run", ask->run);
    question.insert("downloading", ask->inProgress);
    if (ask->inProgress) {
        question.insert("progress_text", ask->speedText); // the bytes, speed and time left, as the RunPod log says them
        for (const QString key : {"index", "count", "stage", "model", "host", "received", "total"})
            question.insert(QLatin1String("progress_") + key, ask->progress.value(key).toVariant());
    }
    return question;
}

void CanvasRuns::chooseDownloadVariant(int item, int variant) {
    const auto *ask = m_questions.first(QuestionLedger::Kind::Download);
    if (!ask || ask->inProgress)
        return;
    m_service->chooseHostDownloadVariant(ask->run, item, variant);
}

void CanvasRuns::answerDownload(bool allow, bool remember) {
    const auto *ask = m_questions.first(QuestionLedger::Kind::Download);
    if (!ask)
        return;
    if (allow && (ask->inProgress || !ask->payload.toObject().value("downloadable").toBool()))
        return;
    const QString run = ask->run;
    const int revision = ask->revision;
    if (!allow)
        m_questions.takeFirst(QuestionLedger::Kind::Download); // the run's own run.done comes from the run thread
    m_service->answerHostDownloads(run, allow, revision, allow && remember); // only a yes is ever kept
}

namespace {

// The sentence of one service of the budget question. The runs of a batch are one figure: what they cost together.
QString budgetServiceWords(const BudgetFigure &figure) {
    const QString budget = roughAmount(figure.budget, false);
    const QString month = monthWords(figure.spend.month);
    if (!figure.asksOver)
        return CanvasRuns::tr("%1: some nodes of these %n runs cannot be priced, so they cannot be kept to the %2 budget for %3.", nullptr, figure.runs)
            .arg(figure.instance, budget, month);
    const QString estimate = roughAmount(figure.estimate, !figure.atLeast);
    const QString costs = figure.atLeast ? CanvasRuns::tr("at least %1").arg(estimate) : estimate;
    const QString taken = roughAmount(figure.spend.taken(), true);
    if (figure.runs > 1)
        return CanvasRuns::tr("%1: the %n runs of this batch cost %2 together, and %3 of the %4 budget for %5 is already spent or held.", nullptr, figure.runs)
            .arg(figure.instance, costs, taken, budget, month);
    return CanvasRuns::tr("%1: this run costs %2, and %3 of the %4 budget for %5 is already spent or held.").arg(figure.instance, costs, taken, budget, month);
}

} // namespace

QVariantMap CanvasRuns::budgetQuestion() const {
    const auto *first = m_questions.first(QuestionLedger::Kind::Budget);
    if (!first)
        return {};
    const auto &ask = *first;
    QVariantList services;
    bool over = false;
    int runs = 1; // a yes starts every run of the click, so the question is about as many as its widest figure counts
    for (const QJsonValue &value : ask.payload.toArray()) {
        const BudgetFigure figure = BudgetFigure::fromJson(value.toObject());
        over = over || figure.asksOver;
        runs = std::max(runs, figure.runs);
        services.append(QVariantMap{{"instance", figure.instance}, {"state", figure.stateName()}, {"text", budgetServiceWords(figure)}});
    }
    return {{"run", ask.run},
            {"title", over ? tr("These %n runs would go past a monthly budget", nullptr, runs) : tr("These %n runs have a job nobody can price", nullptr, runs)},
            {"services", services},
            {"advice", tr("Fugue starts no paid job past a budget unless you say so. Run anyway lets these %n runs go; the budget stays as it is.", nullptr, runs)}};
}

QVariantMap CanvasRuns::addonQuestion() const {
    const auto *first = m_questions.first(QuestionLedger::Kind::Addon);
    if (!first)
        return {};
    return {{"run", first->run}, {"text", first->payload.toObject().value("text").toString()}};
}

void CanvasRuns::answerAddon(bool allow) {
    const auto ask = m_questions.takeFirst(QuestionLedger::Kind::Addon);
    if (ask.run.isEmpty())
        return;
    m_service->answerAddon(ask.run, allow);
}

void CanvasRuns::answerBudget(bool allow) {
    const auto ask = m_questions.takeFirst(QuestionLedger::Kind::Budget);
    if (ask.run.isEmpty())
        return;
    m_service->answerBudget(ask.run, allow, ask.revision);
}

void CanvasRuns::answerRemote(bool allow) {
    const auto ask = m_questions.takeFirst(QuestionLedger::Kind::Remote);
    if (ask.run.isEmpty())
        return;
    m_service->answerRemote(ask.run, allow, ask.revision);
}

} // namespace fugue
