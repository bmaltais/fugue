#include "canvas/canvas_actions.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRandomGenerator>

#include <algorithm>
#include <cmath>

#include "canvas/canvas_model.h"
#include "canvas/mask_layer.h"
#include "canvas/region_pick.h"
#include "engine/atomic_file.h"
#include "engine/canvas_handle.h"
#include "engine/canvas_router.h"
#include "engine/canvas_store.h"
#include "engine/edge_fill.h"
#include "engine/lazy_reach.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "canvas/widget_edit.h"
#include "engine/run_folder.h"
#include "run/run_service.h"
#include "canvas/action_models.h"
#include "workflow/model_downloads.h"
#include "workflow/stand_in_reads.h"
#include "workflow/workflows.h"

namespace fugue {

namespace {

using canvas::cannotRunNow;

// The router's action as the bundled action that does it.
QString bundledFor(canvas::RouteAction action) {
    switch (action) {
    case canvas::RouteAction::Fill:
        return QStringLiteral("generative-fill");
    case canvas::RouteAction::Remove:
        return QStringLiteral("remove");
    case canvas::RouteAction::Refine:
        return QStringLiteral("refine");
    case canvas::RouteAction::Expand:
        return QStringLiteral("expand");
    case canvas::RouteAction::None:
        break;
    }
    return {};
}

std::optional<canvas::RouteRect> rectOf(const QVariantMap &map) {
    if (map.value("width").toInt() <= 0 || map.value("height").toInt() <= 0)
        return std::nullopt;
    return canvas::RouteRect{map.value("x").toInt(), map.value("y").toInt(), map.value("width").toInt(), map.value("height").toInt()};
}

} // namespace

CanvasActions::CanvasActions(RunService *service, const Registry *registry, Workflows *workflows, QObject *parent)
    : QObject(parent), m_service(service), m_registry(registry), m_workflows(workflows), m_roots{bundledRoot()},
      m_historyPath(stateDir() + QStringLiteral("/canvas-prompts.json")),
      m_settingsPath(stateDir() + QStringLiteral("/canvas-actions.json")) {
    m_form = new CanvasModel(registry, this);
    m_barPlace = new TaskBarPlace(stateDir() + QStringLiteral("/canvas-task-bar.json"), this);
    if (workflows)
        m_form->widgets()->setDownloads(workflows->downloads());
    connect(m_form, &CanvasModel::edited, this, &CanvasActions::syncForm);
    connect(m_service, &RunService::event, this, &CanvasActions::onEvent);
    if (m_workflows) {
        m_reads = new StandInReads(m_workflows, this);
        connect(m_reads, &StandInReads::changed, this, &CanvasActions::readingChanged);
        connect(m_workflows, &Workflows::templatesChanged, this, [this] { refresh(); });
        connect(m_workflows->downloads(), &ModelDownloads::changed, this, &CanvasActions::downloadsChanged);
        // The models may be here now.
        connect(m_workflows->downloads(), &ModelDownloads::finished, this, [this] { refresh(); });
    }
    m_liveClock.start();
    m_liveTimer.setSingleShot(true);
    connect(&m_liveTimer, &QTimer::timeout, this, &CanvasActions::liveStep);
    refresh();
}

void CanvasActions::setRoots(const QStringList &roots) {
    m_roots = roots;
    refresh();
}

void CanvasActions::setHistoryPath(const QString &path) {
    m_historyPath = path;
    emit historyChanged();
}

void CanvasActions::setSettingsPath(const QString &path) { m_settingsPath = path; }

int CanvasActions::runNumber() const {
    return busy() ? m_before + std::min(int(m_order.size()), int(m_order.size() - m_runs.size()) + 1) : 0;
}

bool CanvasActions::downloading() const {
    return m_workflows && m_workflows->downloads()->busy() && m_workflows->downloads()->what().startsWith(QLatin1String("action:"));
}

QString CanvasActions::downloadText() const {
    if (!downloading())
        return {};
    const ModelDownloads *downloads = m_workflows->downloads();
    return downloads->progressText().isEmpty() ? downloads->label() : tr("%1 · %2").arg(downloads->label(), downloads->progressText());
}

QString CanvasActions::downloadProgress() const {
    if (!downloading())
        return {};
    const ModelDownloads *downloads = m_workflows->downloads();
    QStringList parts{downloads->countText(), downloads->progressText()};
    parts.removeAll(QString());
    return parts.join(QStringLiteral(" · "));
}

void CanvasActions::refresh() {
    // Where an action may come from, in order, the first of an id winning: the templates of the library (the person's own
    // first, a template of the library being how a person's own and a project's actions arrive, design 8), then the files
    // of the roots (the ones compiled into Fugue; they stay the fallback of a library that lacks them).
    QList<canvas::ActionSource> sources;
    if (m_workflows)
        for (const Template &t : m_workflows->templateList())
            sources.append({t.id, t.workflow, true, t.carriedPacks, t.own});
    for (const QString &root : std::as_const(m_roots))
        for (const QString &name : QDir(root).entryList({QStringLiteral("*.fugue")}, QDir::Files, QDir::Name))
            sources.append({QFileInfo(name).completeBaseName(), QDir(root).filePath(name), false, {}});
    m_entries = canvas::collectActions(sources, *m_registry);
    rebuildList();
}

QVariantMap CanvasActions::editWorkflow(const QString &id) {
    const QList<Entry> held = m_entries; // opening a template may lead to a refresh
    const Entry *e = entry(id.isEmpty() || id == QLatin1String("auto") ? QStringLiteral("generative-fill") : id);
    if (!e || !m_workflows)
        return refuse(tr("There is no such action."));
    // A template opens as templates do (its sample files taken in, its packs offered); a file compiled into Fugue opens
    // as a copy. Either is a tab with no file: Save asks where, and the original is never written.
    const QString name = e->action ? e->action->name : e->id;
    const bool opened = e->library ? m_workflows->openTemplateAsIs(e->id) : m_workflows->openCopyOf(e->file, name);
    if (!opened)
        return refuse(m_workflows->notice());
    return {{"ok", true}, {"action", e->id}, {"name", name}};
}

QVariantList CanvasActions::actions() {
    if (!m_looked) {
        m_looked = true;
        readRows();
    }
    return m_list;
}

void CanvasActions::rebuildList() {
    if (m_looked)
        readRows();
    emit actionsChanged();
}

void CanvasActions::readRows() {
    m_list.clear();
    const QJsonObject remembered = readSettings();
    const QList<Entry> entries = m_entries; // held: what is asked below may lead to a refresh
    for (const Entry &e : entries) {
        QVariantMap row{{"id", e.id},
                        {"name", e.action ? e.action->name : e.id},
                        {"description", e.action ? e.action->description : QString()},
                        {"glyph", e.action && !e.action->glyph.isEmpty() ? e.action->glyph : QStringLiteral("sparkles")},
                        {"selection", e.action ? e.action->selection : QStringLiteral("required")},
                        {"needsPrompt", e.action ? e.action->needsPrompt() : false},
                        {"hasLayer", e.action ? e.action->input(QStringLiteral("layer")) != nullptr : false},
                        {"hasSeed", e.action ? e.action->input(QStringLiteral("seed")) != nullptr : false},
                        {"hasPrompt", e.action ? e.action->input(QStringLiteral("prompt")) != nullptr : false},
                        {"makesSelection", e.graph.makesSelection()},
                        {"needsPoints", e.graph.takesClick()},
                        {"broken", !e.broken.isEmpty()},
                        {"reason", e.broken},
                        {"warning", e.warned.join(QLatin1Char('\n'))},
                        {"packMissing", !e.needPacks.isEmpty()},
                        {"packName", e.needPacks.isEmpty() ? QString() : e.needPacks.first().toMap().value("name").toString()},
                        {"packText", e.needPacks.isEmpty() ? QString() : tr("Needs the %1 pack").arg(e.needPacks.first().toMap().value("name").toString())},
                        {"packInstallable", !e.needPacks.isEmpty() && !e.needPacks.first().toMap().value("source").toString().isEmpty()},
                        {"missing", 0},
                        {"total", 0},
                        {"download", QString()},
                        {"size", QString()},
                        {"onDisk", QString()}};
        if (m_workflows) {
            // The models the action would run with: a model picked in the Advanced popover counts.
            const QVariantMap missing = m_workflows->missingModels(modelsThatRun(withRemembered(e, remembered.value(e.id).toObject().value("values").toObject())));
            row.insert("missing", missing.value("count"));
            row.insert("total", missing.value("total"));
            row.insert("download", missing.value("download"));
            row.insert("size", missing.value("size"));
            row.insert("onDisk", missing.value("onDisk"));
        }
        m_list << row;
    }
}

const CanvasActions::Entry *CanvasActions::entry(const QString &id) const {
    for (const Entry &e : m_entries)
        if (e.id == id)
            return &e;
    return nullptr;
}

QString CanvasActions::plainWords(const Error &error, const QString &actionName) { return canvas::plainWords(error, actionName); }

void CanvasActions::setError(const QString &line, const QString &code, const QString &action) {
    m_error = line;
    m_errorCode = code;
    m_errorAction = action;
}

void CanvasActions::clearError() {
    if (m_error.isEmpty() && m_notice.isEmpty())
        return;
    setError({}, {});
    m_notice.clear();
    emit stateChanged();
}

QVariantMap CanvasActions::refuse(const QString &why) {
    if (m_errorCode.isEmpty())
        m_errorCode = QStringLiteral("refused");
    m_error = why;
    emit stateChanged();
    return {{"ok", false}, {"reason", why}};
}

QVariantMap CanvasActions::route(const QString &canvasId, const QString &revision, const QVariantMap &rect, bool hasPrompt) const {
    const Result<canvas::Shown> shown = canvas::shownOf(canvasId, revision);
    if (!shown)
        return {{"action", QString()}, {"reason", shown.error().message}};
    canvas::RouteInput in;
    in.canvasWidth = shown->width;
    in.canvasHeight = shown->height;
    in.selection = rectOf(rect);
    in.hasPrompt = hasPrompt;
    const canvas::Route routed = canvas::routeAction(in);
    const QString id = bundledFor(routed.action);
    const Entry *picked = entry(id);
    return {{"action", picked && !picked->graph.makesSelection() ? id : QString()},
            {"routed", QString::fromLatin1(canvas::routeActionName(routed.action))},
            {"reason", routed.reasons.empty() ? QString() : QString::fromStdString(routed.reasons.front())}};
}

QVariantMap CanvasActions::generate(const QVariantMap &request) {
    const bool live = request.value("live").toBool();
    if (!live && !m_liveRun.isEmpty())
        detachLive(); // a Generate keeps the preview: its run is not wanted any more
    const QVariantMap result = generateNow(request, live);
    if (live && !result.value("ok").toBool()) {
        m_link.ended(LiveLink::End::Failed, liveNow()); // a preview that cannot start switches live off; the error line says why
        emit liveStateChanged();
    }
    return result;
}

QVariantMap CanvasActions::generateNow(const QVariantMap &request, bool live) {
    if (live && (busy() || !m_liveRun.isEmpty()))
        return {{"ok", false}, {"reason", tr("Another run is going.")}};
    if (busy())
        return refuse(tr("Generate is already running: wait for it, or Cancel it."));
    setError({}, {});
    m_notice.clear();
    m_roundPlan = {};
    m_before = m_ahead = 0;
    const QString canvasId = request.value("canvas").toString();
    if (canvasId.isEmpty())
        return refuse(tr("Open a canvas first."));
    const Result<canvas::Shown> shown = canvas::shownOf(canvasId, request.value("revision").toString());
    if (!shown)
        return refuse(shown.error().message);
    const QString prompt = request.value("prompt").toString().trimmed();
    const QString selection = request.value("selection").toString();
    std::optional<canvas::RouteRect> rect = rectOf(request.value("rect").toMap());

    canvas::RouteInput in;
    in.canvasWidth = shown->width;
    in.canvasHeight = shown->height;
    in.selection = rect;
    in.hasPrompt = !prompt.isEmpty();
    canvas::Route routed = canvas::routeAction(in);
    QString id = request.value("action").toString();
    if (id.isEmpty() || id == QLatin1String("auto")) {
        // Auto: the router's pick. Only Generative fill exists in this slice, so the others say what to do instead.
        switch (routed.action) {
        case canvas::RouteAction::None:
            return refuse(QString::fromStdString(routed.reasons.front()));
        case canvas::RouteAction::Remove:
            return refuse(tr("Type what to put in the selection, then Generate."));
        case canvas::RouteAction::Expand:
            return refuse(tr("The selection reaches past the canvas. Keep it inside the picture."));
        case canvas::RouteAction::Refine:
            if (!rect)
                return refuse(tr("Select an area first."));
            break;
        case canvas::RouteAction::Fill:
            break;
        }
        // Auto makes a picture: never an action that makes a selection, not even one a library gave a bundled id.
        id = bundledFor(routed.action);
        if (const Entry *e = entry(id); !e || e->graph.makesSelection())
            id = QStringLiteral("generative-fill");
        if (const Entry *e = entry(id); e && e->graph.makesSelection())
            return refuse(tr("Auto found no action for this. Choose one from the menu."));
    }
    const QList<Entry> held = m_entries; // `chosen` points into it: a refresh that what follows leads to leaves it as it is
    const Entry *chosen = entry(id);
    if (!chosen)
        return refuse(tr("There is no action %1.").arg(id));
    if (live && chosen->action)
        if (const std::optional<Error> why = canvas::makesSelectionSo(chosen->graph, chosen->action->name, canvas::PictureOnly::Live))
            return refuse(why->message);
    if (live && chosen->action && (chosen->action->selection == QLatin1String("bounds") || chosen->graph.writes.isEmpty()))
        return refuse(tr("%1 cannot preview: it works on the whole canvas.").arg(chosen->action->name));
    m_actionName = chosen->action ? chosen->action->name : id;
    if (!chosen->broken.isEmpty()) {
        m_errorCode = QStringLiteral("action_invalid");
        return refuse(chosen->broken);
    }
    // A pack it needs is not installed: the bar offers to install it (installPack asks the person); nothing runs.
    if (const std::optional<Error> why = canvas::notRunnable(*chosen)) {
        m_errorCode = why->code;
        m_errorAction = id;
        return refuse(why->message);
    }
    const canvas::Action &action = *chosen->action;
    // The Advanced values the person set (a model they picked is the one that must be here), a word only of a choice input.
    QJsonObject remembered = settingsOf(id).value("values").toObject();
    for (auto it = remembered.begin(); it != remembered.end();) {
        const canvas::ActionInput *input = action.input(it.key());
        const bool fits = input && inPopover(*input) &&
                          (!input->choiceValues || (it->isString() && input->choices->contains(it->toString())));
        it = fits ? it + 1 : remembered.erase(it);
    }
    canvas::ActRequest act;
    act.canvas = canvasId;
    act.revision = shown->revision;
    act.prompt = prompt;
    act.rect = rect;
    act.selection = selection;
    act.layer = request.value("layer").toString();
    act.currentLayer = request.value("currentLayer").toString();
    act.expand = request.value("expand").toMap();
    for (const QVariant &point : request.value("include").toList())
        act.include.append(QPoint(point.toMap().value("x").toInt(), point.toMap().value("y").toInt()));
    if (const QVariantMap box = request.value("box").toMap(); !box.isEmpty())
        act.box = canvas::BoxCorners{QPoint(box.value("x1").toInt(), box.value("y1").toInt()), QPoint(box.value("x2").toInt(), box.value("y2").toInt())};
    act.values = remembered;
    const QVariant fixedSeed = request.value("seed");
    if (fixedSeed.isValid() && !fixedSeed.isNull())
        act.seed = fixedSeed.toLongLong();
    else if (m_link.enabled())
        act.seed = m_liveSeed; // live: the preview and the Generate that keeps it are the same picture
    act.count = live ? 1 : request.contains("count") ? request.value("count").toInt() : variations(id);
    const QJsonArray models = modelsThatRun(withRemembered(*chosen, remembered));
    RunModels found;
    act.models = [&]() -> Result<Uses> {
        if (m_workflows)
            found = m_workflows->modelsForRun(models);
        if (!found.missing.isEmpty())
            return makeError(QStringLiteral("model_missing"), tr("%1 needs models that are not on this computer. Download them first.").arg(m_actionName));
        return Uses(); // launch() puts the files in, once they are read
    };
    const Result<canvas::ActPlan> plan = canvas::planAct(*chosen, act);
    if (!plan) {
        const QString code = plan.error().code;
        if (code == QLatin1String("mask_empty") || code == QLatin1String("canvas_head_moved") || code == QLatin1String("model_missing"))
            m_errorCode = code;
        if (code == QLatin1String("model_missing"))
            m_errorAction = id;
        return refuse(plan.error().message);
    }
    if (live)
        return startLive(*chosen, *plan, canvasId, models, found);
    m_outcome = canvas::ActOutcome(chosen->graph, *plan, m_actionName);
    QList<RunRequest> requests;
    for (const Document &bound : plan->runs) {
        RunRequest run;
        run.document = bound;
        run.workflow = chosen->file;
        requests << run;
    }
    const QStringList started = launch(requests, models, found);
    // The rounds after this one (an Expand that grows a side by more than about half): planned from this request, one after the other.
    m_roundPlan = *plan;
    m_roundEntry = *chosen; // every round runs the workflow the first did, even if the library is read again meanwhile
    m_roundRequest = act;
    m_roundRequest.models = nullptr; // it held this call's locals; the next round is not asked again
    m_roundModels = models;
    m_before = 0;
    m_ahead = plan->later.isEmpty() ? 0 : int(plan->later.size()) - 1 + (action.input(QStringLiteral("seed")) ? std::clamp(act.count, 1, canvas::maxActVariations) : 1);
    trackRuns(*chosen, *plan, started);
    m_order = started;
    m_canvas = canvasId;
    m_action = id;
    m_selecting = chosen->graph.makesSelection();
    m_progress = -1;
    m_lastRun = started.last();
    if (!prompt.isEmpty() && action.input(QStringLiteral("prompt")))
        remember(id, prompt);
    emit stateChanged();
    emit progressChanged();
    return {{"ok", true}, {"run", started.first()}, {"runs", started}, {"action", id}};
}

// The runs of a round: the ones that wait or go, and where a step picture of each belongs (the Region's context box and the selection in it).
void CanvasActions::trackRuns(const Entry &chosen, const canvas::ActPlan &plan, const QStringList &started) {
    for (qsizetype i = 0; i < started.size(); ++i) {
        const QString &runId = started.at(i);
        const Document &bound = plan.runs.at(i);
        m_runs << runId;
        if (plan.rect) {
            // Where a step picture of this run goes: the Region's context box (the selection grown by padding, raised for the
            // feather, kept in the canvas), and the selection inside it.
            const Node &regionNode = bound.graph.nodes[chosen.graph.region];
            const auto literal = [&](const char *name) { return regionNode.inputs.value(QLatin1String(name)).literal().toInt(); };
            const canvas::RouteRect &sel = *plan.rect;
            const auto box = region::contextOf(sel.x, sel.y, sel.width, sel.height, literal("padding"), plan.width, plan.height, literal("feather"));
            const int left = std::max(box.x, sel.x), top = std::max(box.y, sel.y);
            const int right = std::min(box.x + box.width, sel.x + sel.width), bottom = std::min(box.y + box.height, sel.y + sel.height);
            const auto map = [](int x, int y, int w, int h) { return QVariantMap{{"x", x}, {"y", y}, {"width", w}, {"height", h}}; };
            if (right > left && bottom > top)
                m_liveRects.insert(runId, LiveRect{map(box.x, box.y, box.width, box.height), map(left, top, right - left, bottom - top)});
        }
    }
}

// The round that follows the one that just ended ok: planned on the head its Write left, queued at once, so the bar never sees an idle moment
// between two rounds. When it cannot be planned the whole growth goes back (planNextRound) and the bar says why.
void CanvasActions::nextRound() {
    const Entry *chosen = &m_roundEntry;
    const Result<canvas::ActPlan> next = canvas::planNextRound(*chosen, m_roundRequest, m_roundPlan, m_outcome.landed());
    if (!next) {
        // planNextRound took the growth back when it could; the head is the one before the first round when it did.
        const Result<canvas::CanvasInfo> now = canvas::CanvasStore::forSession().info(m_roundPlan.canvas);
        const bool back = now && now->head == m_roundPlan.base;
        setError(next.error().message + (back ? QLatin1Char(' ') + canvas::growthTakenBack(m_actionName, false) : QString()), next.error().code);
        m_roundPlan = {};
        return;
    }
    m_before += int(m_order.size());
    m_ahead = std::max(0, m_ahead - int(next->runs.size()));
    m_roundPlan = *next;
    m_outcome = canvas::ActOutcome(chosen->graph, *next, m_actionName);
    QList<RunRequest> requests;
    for (const Document &bound : next->runs) {
        RunRequest run;
        run.document = bound;
        run.workflow = chosen->file;
        requests << run;
    }
    const RunModels found = m_workflows ? m_workflows->modelsForRun(m_roundModels) : RunModels();
    const QStringList started = launch(requests, m_roundModels, found);
    trackRuns(*chosen, *next, started);
    m_order = started;
    m_lastRun = started.last();
    m_progress = -1;
}

Result<canvas::BatchAction> CanvasActions::batchAction(const QString &id) const {
    const Entry *chosen = entry(id);
    if (!chosen)
        return makeError(QStringLiteral("file_not_found"), tr("There is no action %1.").arg(id));
    if (!chosen->broken.isEmpty() || !chosen->action)
        return makeError(QStringLiteral("action_invalid"), chosen->broken);
    if (!chosen->needPacks.isEmpty())
        return makeError(QStringLiteral("pack_missing"), tr("%1 needs the %2 pack, which is not installed here.")
                                                             .arg(chosen->action->name, chosen->needPacks.first().toMap().value("name").toString()));
    if (const std::optional<Error> why = canvas::makesSelectionSo(chosen->graph, chosen->action->name, canvas::PictureOnly::Batch))
        return *why;
    if (chosen->action->input(QStringLiteral("layer")))
        return makeError(QStringLiteral("action_invalid"), tr("%1 works on a layer of a canvas, so it cannot run over a folder.").arg(chosen->action->name));
    if (chosen->action->selection == QLatin1String("bounds"))
        return makeError(QStringLiteral("action_invalid"), tr("%1 works on a crop frame beyond the canvas, so it cannot run over a folder.").arg(chosen->action->name));
    const RunModels found = m_workflows ? m_workflows->modelsForRun(modelsThatRun(withRemembered(*chosen, {}))) : RunModels();
    if (!found.missing.isEmpty())
        return makeError(QStringLiteral("model_missing"), tr("%1 needs models that are not on this computer. Download them first.").arg(chosen->action->name));
    if (!found.unread.isEmpty()) {
        const QString key = QStringLiteral("batch:") + id;
        if (!m_reads->holds(key))
            m_reads->read(key, found.unread, [](const QString &) {});
        return makeError(QStringLiteral("model_reading"), tr("Reading %1 first (once). Run again in a moment.").arg(QFileInfo(found.unread.first().match.path).fileName()));
    }
    return canvas::BatchAction{chosen->id, chosen->file, chosen->document, *chosen->action, chosen->graph, found.uses};
}

QString CanvasActions::reading() const { return m_reads ? m_reads->text() : QString(); }

QStringList CanvasActions::launch(QList<RunRequest> runs, const QJsonArray &models, const RunModels &found) {
    QStringList ids;
    if (found.unread.isEmpty()) {
        for (RunRequest &run : runs) {
            run.document = withUses(run.document, found.uses);
            ids << m_service->start(run);
        }
        return ids;
    }
    for (RunRequest &run : runs) {
        if (run.id.isEmpty())
            run.id = newRunId();
        ids << run.id;
    }
    const QString key = ids.first();
    m_held.insert(key, runs);
    m_reads->read(key, found.unread, [this, key, models](const QString &failed) {
        const QList<RunRequest> held = m_held.take(key);
        refresh(); // what a read file is may change what the action uses, and one that cannot be read is a download
        if (failed.isEmpty()) {
            launch(held, models, m_workflows->modelsForRun(models));
            return;
        }
        const Error why = makeError(QStringLiteral("media_unreadable"), tr("Could not read %1, so it is not used.").arg(QFileInfo(failed).fileName()));
        for (const RunRequest &run : held)
            onEvent(run.id, {{"event", "run.done"}, {"status", "failed"}, {"errors", QJsonArray{why.toJson()}}});
    });
    return ids;
}

void CanvasActions::stop(const QString &run) {
    for (auto it = m_held.begin(); it != m_held.end(); ++it) {
        if (it->removeIf([&](const RunRequest &one) { return one.id == run; }) == 0)
            continue;
        if (it->isEmpty()) {
            m_reads->forget(it.key());
            m_held.erase(it);
        }
        QMetaObject::invokeMethod(this, [this, run] { onEvent(run, {{"event", "run.done"}, {"status", "cancelled"}}); }, Qt::QueuedConnection);
        return;
    }
    m_service->cancel(run);
}

void CanvasActions::cancel() {
    if (!m_runs.isEmpty())
        emit cancelling();
    // The waiting ones first, so none of them starts when the active one ends.
    for (auto it = m_runs.crbegin(); it != m_runs.crend(); ++it)
        if (*it != m_active)
            stop(*it);
    if (!m_active.isEmpty())
        m_service->cancel(m_active);
}

void CanvasActions::onEvent(const QString &run, const QJsonObject &event) {
    if (run == m_liveRun) {
        onLiveEvent(event);
        return;
    }
    if (!m_runs.contains(run)) {
        const QString kind = event.value("event").toString();
        if (kind == QLatin1String("run.queued") && run != m_detached)
            m_others.insert(run);
        else if (kind == QLatin1String("run.done") && m_others.remove(run))
            emit stateChanged();
        return;
    }
    const QString landed = m_outcome.note(run, event);
    if (m_link.enabled() && !landed.isEmpty()) {
        // The layer this Generate lands is the preview kept, not a change to preview again.
        m_ownRevisions.insert(landed);
        if (m_noteRevision == landed)
            m_link.adopt(m_noteKey);
    }
    const QString kind = event.value("event").toString();
    if (kind == QLatin1String("run.started")) {
        m_active = run;
        m_progress = -1;
        emit stateChanged();
        emit progressChanged();
    } else if (kind == QLatin1String("node.running")) {
        m_progress = -1;
        emit progressChanged();
    } else if (kind == QLatin1String("node.progress")) {
        m_progress = std::clamp(event.value("value").toDouble(), 0.0, 1.0);
        emit progressChanged();
    } else if (kind == QLatin1String("node.preview")) {
        // The newest picture of any node of this run wins (in practice the Sampler's step frames, the only node that previews
        // while it runs). Nothing shows when the Sampler preview setting is Off: no event comes, the shimmer stays.
        const QString url = event.value("thumbnails").toObject().value("preview").toObject().value("url").toString();
        const auto rects = m_liveRects.constFind(run);
        if (!url.isEmpty() && rects != m_liveRects.cend() && run == m_active) {
            m_liveFrame = url;
            m_liveBox = rects->box;
            m_liveClip = rects->clip;
            m_liveFade = false;
            emit liveChanged();
        }
    } else if (kind == QLatin1String("run.done")) {
        endRun(run, event.value("status").toString());
    }
}

void CanvasActions::clearLive(bool fade) {
    if (m_liveFrame.isEmpty())
        return;
    m_liveFrame.clear();
    m_liveBox.clear();
    m_liveClip.clear();
    m_liveFade = fade;
    emit liveChanged();
}

void CanvasActions::endRun(const QString &run, const QString &status) {
    m_runs.removeAll(run);
    m_liveRects.remove(run);
    clearLive(status == QLatin1String("ok")); // the layer is already on the canvas: the frame fades; else it goes at once
    if (m_active == run) {
        m_active.clear();
        m_progress = -1;
    }
    const canvas::ActOutcome::RunEnd end = m_outcome.endRun(run, status);
    const QString source = m_canvas;
    for (const QString &id : end.made)
        emit canvasMade(source, id);
    if (!end.selection.isEmpty())
        emit selectionMade(run, source, end.selection);
    if (!end.notice.isEmpty())
        m_notice = end.notice;
    if (end.error) // a missing model offers the download; nothing else does
        setError(end.error->message, end.error->code, cannotRunNow(end.error->code) ? m_action : QString());
    if (status != QLatin1String("ok") && status != QLatin1String("cancelled"))
        cancel(); // the rest of a Count N would fail the same way: one Generate ends as one
    if (m_runs.isEmpty()) { // the last run of this Generate (or of a round of it) ended
        const QString back = m_outcome.finish();
        if (!back.isEmpty())
            m_notice = back;
        // A round that landed is followed by the next; one that did not had the whole growth taken back by finish().
        if (status == QLatin1String("ok") && !end.error && !m_roundPlan.later.isEmpty())
            nextRound();
        else
            m_roundPlan = {};
    }
    emit stateChanged();
    emit progressChanged();
    emit finished(run, status);
}

// --- the Advanced popover and Count (slice 4) ---

QJsonObject CanvasActions::readSettings() const {
    QFile file(m_settingsPath);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).object().value("actions").toObject();
}

void CanvasActions::writeSettings(const QJsonObject &actions) {
    if (actions.isEmpty()) {
        QFile::remove(m_settingsPath);
        return;
    }
    const QByteArray bytes = QJsonDocument(QJsonObject{{"format", 1}, {"actions", actions}}).toJson(QJsonDocument::Indented);
    if (hasErrors(makeFolder(QFileInfo(m_settingsPath).absolutePath())))
        return;
    (void)replaceFile(m_settingsPath, bytes, QStringLiteral("the task bar's settings"));
}

QJsonObject CanvasActions::settingsOf(const QString &id) const { return readSettings().value(resolved(id)).toObject(); }

void CanvasActions::storeSettings(const QString &id, const QJsonObject &entry) {
    QJsonObject actions = readSettings();
    if (entry.value("values").toObject().isEmpty() && !entry.contains("count"))
        actions.remove(resolved(id));
    else
        actions.insert(resolved(id), entry);
    writeSettings(actions);
}

QString CanvasActions::resolved(const QString &id) const {
    return id.isEmpty() || id == QLatin1String("auto") ? QStringLiteral("generative-fill") : id;
}

bool CanvasActions::inPopover(const canvas::ActionInput &input) { return canvas::inPopover(input); }

Document CanvasActions::withRemembered(const Entry &entry, const QJsonObject &values) const { return canvas::withValues(entry, values); }

QVariantList CanvasActions::advanced(const QString &id) {
    const QList<Entry> held = m_entries; // the form's own signals may lead to a refresh
    const Entry *e = entry(resolved(id));
    QVariantList rows;
    if (!e || !e->action || !e->broken.isEmpty()) {
        m_formAction.clear();
        return rows;
    }
    const QJsonObject values = settingsOf(id).value("values").toObject();
    m_formAction = e->id;
    m_loadingForm = true;
    m_form->setDocument(withRemembered(*e, values));
    m_loadingForm = false;
    for (const canvas::ActionInput &input : e->action->inputs) {
        if (isSwitch(input)) {
            // A stage on or off (spec 4.9): drawn as the choice's words On and Off; no node port of its own, so no widget of `form`. Its `note` was
            // worked out once with the check (checkAction), not compiled again here.
            const bool on = switchIsOn(input, e->document, values.value(input.key()));
            rows << QVariantMap{{"key", input.key()}, {"node", QString()}, {"input", QString()}, {"note", e->graph.switchOff.value(input.key())},
                                {"kind", "switch"}, {"label", input.label.isEmpty() ? input.key() : input.label}, {"value", on},
                                {"changed", values.contains(input.key())}, {"section", input.section}};
            continue;
        }
        if (!inPopover(input) || input.targets.isEmpty())
            continue;
        const PortRef &target = input.targets.first();
        QVariantMap row{{"key", input.key()}, {"node", target.node}, {"input", target.port}, {"note", QString()}, {"section", input.section}};
        if (input.choiceValues) {
            const QString word = values.value(input.key()).isString() && input.choices->contains(values.value(input.key()).toString())
                                     ? values.value(input.key()).toString() : input.defaultValue.toString();
            row.insert("kind", "choice");
            row.insert("label", input.label.isEmpty() ? input.key() : input.label);
            row.insert("choices", *input.choices);
            row.insert("value", word);
            row.insert("changed", word != input.defaultValue.toString());
        } else {
            const QVariantMap port = m_form->inputPort(target.node, target.port);
            if (m_form->widgets()->spec(target.node, target.port).isEmpty())
                continue; // nothing to edit it with
            row.insert("kind", "widget");
            row.insert("label", !input.label.isEmpty() ? input.label : port.value("label").toString());
            row.insert("changed", values.contains(input.key()));
        }
        rows << row;
    }
    return rows;
}

void CanvasActions::syncForm() {
    if (m_loadingForm || m_formAction.isEmpty())
        return;
    const Entry *e = entry(m_formAction);
    if (!e || !e->action)
        return;
    const Document now = m_form->document();
    QJsonObject values = readSettings().value(e->id).toObject().value("values").toObject();
    for (const canvas::ActionInput &input : e->action->inputs) {
        if (isSwitch(input) || input.choiceValues || !inPopover(input) || input.targets.isEmpty())
            continue; // a switch is remembered by setSwitch, whatever its targets hold
        const PortRef &target = input.targets.first();
        const auto node = now.graph.nodes.constFind(target.node);
        if (node == now.graph.nodes.constEnd())
            continue;
        const InputValue value = node->inputs.value(target.port);
        const InputValue original = input.defaultValue.isUndefined() ? e->document.graph.nodes.value(target.node).inputs.value(target.port)
                                                                     : InputValue::fromJson(input.defaultValue);
        if (value.isEmpty() || value.kind() == InputValue::Kind::Link || value.toJson() == original.toJson())
            values.remove(input.key()); // what the action has anyway: nothing to remember
        else
            values.insert(input.key(), value.toJson());
    }
    QJsonObject settings = settingsOf(e->id);
    settings.insert("values", values);
    if (values.isEmpty())
        settings.remove("values");
    storeSettings(e->id, settings);
    rebuildList(); // the models it would run with may be others now
    emit stateChanged();
}

QString CanvasActions::choiceOf(const QString &id, const QString &key) const {
    const Entry *e = entry(resolved(id));
    const canvas::ActionInput *input = e && e->action ? e->action->input(key) : nullptr;
    if (!input || !input->choiceValues)
        return {};
    const QJsonValue word = settingsOf(id).value("values").toObject().value(key);
    return word.isString() && input->choices->contains(word.toString()) ? word.toString() : input->defaultValue.toString();
}

bool CanvasActions::setChoice(const QString &id, const QString &key, const QString &word) {
    const Entry *e = entry(resolved(id));
    const canvas::ActionInput *input = e && e->action ? e->action->input(key) : nullptr;
    if (!input || !input->choiceValues || !input->choices->contains(word))
        return false;
    QJsonObject settings = settingsOf(id);
    QJsonObject values = settings.value("values").toObject();
    if (input->defaultValue.toString() == word)
        values.remove(key);
    else
        values.insert(key, word);
    if (values.isEmpty())
        settings.remove("values");
    else
        settings.insert("values", values);
    storeSettings(id, settings);
    emit stateChanged();
    return true;
}

bool CanvasActions::switchOf(const QString &id, const QString &key) const {
    const Entry *e = entry(resolved(id));
    const canvas::ActionInput *input = e && e->action ? e->action->input(key) : nullptr;
    return input && isSwitch(*input) && switchIsOn(*input, e->document, settingsOf(id).value("values").toObject().value(key));
}

bool CanvasActions::setSwitch(const QString &id, const QString &key, bool on) {
    const Entry *e = entry(resolved(id));
    const canvas::ActionInput *input = e && e->action ? e->action->input(key) : nullptr;
    if (!input || !isSwitch(*input))
        return false;
    QJsonObject settings = settingsOf(id);
    QJsonObject values = settings.value("values").toObject();
    if (switchIsOn(*input, e->document, QJsonValue::Undefined) == on) // what the action has anyway: nothing to remember
        values.remove(key);
    else
        values.insert(key, on);
    if (values.isEmpty())
        settings.remove("values");
    else
        settings.insert("values", values);
    storeSettings(id, settings);
    emit stateChanged();
    return true;
}

bool CanvasActions::hasAdvancedChanges(const QString &id) const { return !settingsOf(id).value("values").toObject().isEmpty(); }

void CanvasActions::resetAdvanced(const QString &id) {
    QJsonObject settings = settingsOf(id);
    settings.remove("values");
    storeSettings(id, settings);
    if (m_formAction == resolved(id))
        advanced(id);
    emit stateChanged();
}

int CanvasActions::variations(const QString &id) const {
    const Entry *e = entry(resolved(id));
    if (!e || !e->action || !e->action->input(QStringLiteral("seed")) || e->graph.makesSelection())
        return 1;
    return std::clamp(settingsOf(id).value("count").toInt(1), 1, maxVariations);
}

void CanvasActions::setVariations(const QString &id, int count) {
    QJsonObject settings = settingsOf(id);
    count = std::clamp(count, 1, maxVariations);
    if (count == 1)
        settings.remove("count");
    else
        settings.insert("count", count);
    storeSettings(id, settings);
    emit stateChanged();
}

QJsonObject CanvasActions::readHistory() const {
    QFile file(m_historyPath);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).object().value("actions").toObject();
}

QStringList CanvasActions::history(const QString &action) const {
    QStringList out;
    for (const QJsonValue &value : readHistory().value(action).toArray())
        out << value.toString();
    return out;
}

void CanvasActions::remember(const QString &action, const QString &prompt) {
    QJsonObject actions = readHistory();
    QJsonArray list{prompt};
    for (const QJsonValue &value : actions.value(action).toArray())
        if (value.toString() != prompt && list.size() < historyLimit)
            list.append(value);
    actions.insert(action, list);
    const QByteArray bytes = QJsonDocument(QJsonObject{{"format", 1}, {"actions", actions}}).toJson(QJsonDocument::Indented);
    if (hasErrors(makeFolder(QFileInfo(m_historyPath).absolutePath())))
        return;
    (void)replaceFile(m_historyPath, bytes, QStringLiteral("the prompt history"));
    emit historyChanged();
}

void CanvasActions::clearHistory() {
    QFile::remove(m_historyPath);
    emit historyChanged();
}

QVariantMap CanvasActions::selectionBounds(MaskLayer *selection) const {
    if (!selection || selection->isEmpty())
        return {};
    const mask::MaskPaint &painted = selection->paint();
    int left = painted.width(), top = painted.height(), right = -1, bottom = -1;
    for (int y = 0; y < painted.height(); ++y)
        for (int x = 0; x < painted.width(); ++x)
            if (painted.at(x, y) > 0) {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
    if (right < 0)
        return {};
    return {{"x", left}, {"y", top}, {"width", right - left + 1}, {"height", bottom - top + 1}};
}

QVariantMap CanvasActions::storeSelection(MaskLayer *selection) const {
    const auto no = [](const QString &why) { return QVariantMap{{"ok", false}, {"reason", why}}; };
    if (!selection)
        return no(tr("Nothing is selected."));
    QVariantMap bounds = selectionBounds(selection);
    if (bounds.isEmpty())
        return no(tr("The selection is empty. Draw one, then Generate."));
    const Result<QString> hash = canvas::CanvasStore::forSession().storeSelection(selection->paint());
    if (!hash)
        return no(hash.error().message);
    bounds.insert("ok", true);
    bounds.insert("hash", hash.value());
    return bounds;
}

bool CanvasActions::installPack(const QString &action) {
    const Entry *chosen = entry(action);
    if (!chosen || !m_workflows)
        return false;
    for (const QVariant &need : chosen->needPacks) {
        const QVariantMap pack = need.toMap();
        if (pack.value("source").toString().isEmpty())
            continue;
        m_workflows->requestPackInstall(pack.value("source").toString(), pack.value("ref").toString());
        return true;
    }
    return false;
}

QString CanvasActions::whyNotSelect(const QString &id, bool words) const {
    const Entry *chosen = entry(id);
    if (!chosen)
        return tr("Selecting needs a template this Fugue does not have yet. New templates arrive on their own while Get new templates is on (Settings > General).");
    if (!chosen->broken.isEmpty() || !chosen->action)
        return chosen->broken;
    if (!chosen->graph.makesSelection())
        return tr("The action “%1” of your library makes a picture, not a selection, so it was not run. Give its template another name.").arg(id);
    if (words && !chosen->action->input(QStringLiteral("prompt")))
        return tr("The action “%1” of your library takes no words. Give its template another name.").arg(id);
    return {};
}

QJsonArray CanvasActions::modelsOf(const Entry &entry, const QString &model) const {
    const QJsonArray models = modelsThatRun(withRemembered(entry, {}));
    if (model.isEmpty() || !entry.action)
        return models;
    const std::optional<canvas::ModelInput> input = canvas::modelInputOf(*entry.action, entry.document);
    if (!input)
        return models;
    return canvas::modelsWith(models, *input, model, ModelLibrary::current(m_registry), ModelCatalog::load());
}

QVariantList CanvasActions::modelChoices(const QString &action) const {
    const Entry *chosen = entry(action);
    if (!chosen || !chosen->action || !chosen->broken.isEmpty())
        return {};
    const std::optional<canvas::ModelInput> input = canvas::modelInputOf(*chosen->action, chosen->document);
    if (!input)
        return {};
    FileHashes hashes(FileHashes::defaultPath());
    return canvas::modelChoices(*input, ModelLibrary::current(m_registry), hashes, ModelCatalog::load());
}

QVariantMap CanvasActions::missingWithModel(const QString &action, const QString &model) const {
    const Entry *chosen = entry(action);
    if (!chosen || !m_workflows)
        return {};
    const QVariantMap missing = m_workflows->missingModels(modelsOf(*chosen, model));
    return {{"missing", missing.value("count")}, {"total", missing.value("total")}, {"download", missing.value("download")}, {"size", missing.value("size")},
            {"onDisk", missing.value("onDisk")}};
}

QString CanvasActions::licenseWithModel(const QString &action, const QString &model) const {
    const Entry *chosen = entry(action);
    return chosen ? licenseSentence(modelsOf(*chosen, model)) : QString();
}

QString CanvasActions::downloadLicense(const QString &action) const {
    const Entry *chosen = entry(action);
    return chosen ? licenseSentence(modelsThatRun(withRemembered(*chosen, settingsOf(action).value("values").toObject()))) : QString();
}

QString CanvasActions::licenseSentence(const QJsonArray &models) const {
    if (!m_workflows)
        return {};
    const QString lines = m_workflows->licensesToDownload(models);
    if (lines.isEmpty())
        return {};
    // A sentence, so a reader never puts "License:" before words that already say it ("license not stated").
    return lines == licenseLine(CatalogModel()) ? tr("License not stated.") : tr("License: %1.").arg(lines);
}

void CanvasActions::download(const QString &action) {
    const Entry *chosen = entry(action);
    if (!chosen || !m_workflows)
        return;
    m_workflows->downloadModels(modelsThatRun(withRemembered(*chosen, settingsOf(action).value("values").toObject())), QStringLiteral("action:") + action);
    emit downloadsChanged();
}

void CanvasActions::downloadWithModel(const QString &action, const QString &model) {
    const Entry *chosen = entry(action);
    if (!chosen || !m_workflows)
        return;
    m_workflows->downloadModels(modelsOf(*chosen, model), QStringLiteral("action:") + action);
    emit downloadsChanged();
}

// --- the live link (#315, design 16) ---

void CanvasActions::setLive(bool on) {
    if (on == m_link.enabled())
        return;
    m_link.setEnabled(on, liveNow());
    if (on) {
        m_liveSeed = QRandomGenerator::global()->bounded(1, 2147483647);
        m_ownRevisions.clear();
    } else {
        detachLive();
        m_liveTimer.stop();
        clearLive(false);
    }
    emit liveStateChanged();
    m_liveTimer.start(0);
}

void CanvasActions::liveReroll() {
    if (!m_link.enabled())
        return;
    m_liveSeed = QRandomGenerator::global()->bounded(1, 2147483647);
    m_noteKey.append(QLatin1Char('+')); // the state differs, so the preview runs again
    detachLive();
    m_link.note(m_noteKey, true, liveNow());
    m_liveTimer.start(0);
}

void CanvasActions::liveNote(const QString &key, const QString &revision, bool ready) {
    if (!m_link.enabled())
        return;
    const QString seeded = key + QLatin1Char('|') + revision + QLatin1Char('|') + QString::number(m_liveSeed);
    m_noteKey = seeded;
    m_noteRevision = revision;
    if (m_ownRevisions.contains(revision))
        m_link.adopt(seeded);
    m_link.note(seeded, ready, liveNow());
    m_liveTimer.start(0);
}

void CanvasActions::liveStep() {
    const LiveLink::Step step = m_link.poll(liveNow());
    switch (step.what) {
    case LiveLink::Do::Cancel:
        if (!m_liveRun.isEmpty())
            stop(m_liveRun);
        break;
    case LiveLink::Do::Start:
        emit liveDue();
        if (m_liveRun.isEmpty()) { // nobody started it (no bar shows this canvas): off, so it does not spin
            m_link.ended(LiveLink::End::Failed, liveNow());
            emit liveStateChanged();
        }
        break;
    case LiveLink::Do::Nothing:
        if (step.waitMs > 0)
            m_liveTimer.start(int(step.waitMs));
        break;
    }
}

// The run ends without a word: a Generate has taken over, or live went off.
void CanvasActions::detachLive() {
    if (m_liveRun.isEmpty())
        return;
    const QString run = m_liveRun;
    m_detached = run;
    m_liveRun.clear();
    m_liveRects.remove(run);
    m_liveErrors.clear();
    stop(run);
    m_link.ended(LiveLink::End::Cancelled, liveNow());
    emit liveStateChanged();
}

QVariantMap CanvasActions::startLive(const Entry &chosen, const canvas::ActPlan &plan, const QString &canvasId, const QJsonArray &models, const RunModels &found) {
    // The run stops where Canvas Write would take the picture: the node its `image` comes from.
    const Document &bound = plan.runs.first();
    QString target;
    for (const QString &write : chosen.graph.writes) {
        const InputValue image = bound.graph.nodes.value(write).inputs.value(QStringLiteral("image"));
        if (image.kind() == InputValue::Kind::Link) {
            target = image.from().node;
            break;
        }
    }
    if (target.isEmpty())
        return refuse(tr("%1 cannot preview: it makes no picture to show first.").arg(m_actionName));
    RunRequest run;
    run.document = bound;
    run.workflow = chosen.file;
    run.target = target;
    run.live = true;
    m_liveRun = launch({run}, models, found).first();
    m_liveTarget = target;
    m_liveErrors.clear();
    m_canvas = canvasId;
    if (plan.rect) {
        const Node &regionNode = bound.graph.nodes[chosen.graph.region];
        const auto literal = [&](const char *name) { return regionNode.inputs.value(QLatin1String(name)).literal().toInt(); };
        const canvas::RouteRect &sel = *plan.rect;
        const auto box = region::contextOf(sel.x, sel.y, sel.width, sel.height, literal("padding"), plan.width, plan.height, literal("feather"));
        const int left = std::max(box.x, sel.x), top = std::max(box.y, sel.y);
        const int right = std::min(box.x + box.width, sel.x + sel.width), bottom = std::min(box.y + box.height, sel.y + sel.height);
        const auto map = [](int x, int y, int w, int h) { return QVariantMap{{"x", x}, {"y", y}, {"width", w}, {"height", h}}; };
        if (right > left && bottom > top)
            m_liveRects.insert(m_liveRun, LiveRect{map(box.x, box.y, box.width, box.height), map(left, top, right - left, bottom - top)});
    }
    emit liveStateChanged();
    emit stateChanged();
    return {{"ok", true}, {"run", m_liveRun}, {"action", chosen.id}, {"live", true}};
}

void CanvasActions::onLiveEvent(const QJsonObject &event) {
    const QString kind = event.value("event").toString();
    const QString node = event.value("node").toString();
    const auto show = [&](const QString &url) {
        const auto rects = m_liveRects.constFind(m_liveRun);
        if (url.isEmpty() || rects == m_liveRects.cend())
            return;
        m_liveFrame = url;
        m_liveBox = rects->box;
        m_liveClip = rects->clip;
        m_liveFade = false;
        emit liveChanged();
    };
    if (kind == QLatin1String("node.preview")) {
        show(event.value("thumbnails").toObject().value("preview").toObject().value("url").toString());
    } else if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) {
        if (node == m_liveTarget) { // the finished picture replaces the step frame
            const QJsonObject thumbnails = event.value("thumbnails").toObject();
            const QJsonObject picture = thumbnails.contains("image") ? thumbnails.value("image").toObject()
                                        : thumbnails.isEmpty()       ? QJsonObject()
                                                                     : thumbnails.begin().value().toObject();
            show(picture.value("url").toString());
        }
    } else if (kind == QLatin1String("node.error")) {
        m_liveErrors << Error::fromJson(event.value("error").toObject());
    } else if (kind == QLatin1String("run.done")) {
        Errors errors = m_liveErrors;
        for (const QJsonValue &value : event.value("errors").toArray())
            errors << Error::fromJson(value.toObject());
        endLive(event.value("status").toString(), errors);
    }
}

void CanvasActions::endLive(const QString &status, const Errors &errors) {
    m_liveRects.remove(m_liveRun);
    m_liveRun.clear();
    m_liveErrors.clear();
    if (status == QLatin1String("ok")) {
        m_link.ended(LiveLink::End::Ok, liveNow());
    } else if (status == QLatin1String("cancelled")) {
        m_link.ended(LiveLink::End::Cancelled, liveNow());
    } else {
        const Error failure = canvas::failureOf(errors, m_actionName);
        setError(failure.message, failure.code, cannotRunNow(failure.code) ? m_action : QString());
        m_link.ended(LiveLink::End::Failed, liveNow());
        clearLive(false);
    }
    emit liveStateChanged();
    emit stateChanged();
    m_liveTimer.start(0);
}

} // namespace fugue
