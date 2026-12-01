#include "apps/app_window.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>

#include <QJsonValue>
#include <QPointer>

#include "apps/app_launcher.h"
#include "apps/app_shelf.h"
#include "canvas/canvas_model.h"
#include "apps/app_view_destination.h"
#include "apps/window_view.h"
#include "commands/command_registry.h"
#include "engine/providers.h"
#include "engine/paired_placement.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"
#include "panels/side_panels.h"
#include "workflow/readiness_sheet.h"
#include "workflow/workflows.h"

namespace fugue {

void bindAppView(WindowView &window, AppView &view, Workflows &workflows, CanvasModel &canvas, RunService &service, CommandRegistry &commands,
                 CanvasRuns &runs, PairedRequirementOf requirementOf, PairedProbe probeSource) {
    window.follow(&view);
    const auto shown = std::make_shared<QString>(); // the tab given to the view last, so a title change does not give it again
    const auto block = std::make_shared<QJsonValue>(QJsonValue::Undefined); // ... and its workflow's app block then
    const auto give = [&view, &workflows, &canvas, shown, block](bool force) {
        const QVariantList tabs = workflows.tabs();
        const int index = workflows.current();
        if (index < 0 || index >= tabs.size())
            return;
        const QVariantMap tab = tabs.at(index).toMap();
        const QString id = tab.value("id").toString();
        // A template's folder is set a moment after its tab is made, and a tab saved for the first time or elsewhere has another file: those
        // are changes too (the app's takes are found by them, and its runs name the file).
        const QString token = id + QLatin1Char('|') + tab.value("template").toString() + QLatin1Char('|') + tab.value("path").toString();
        if (!force && token == *shown)
            return;
        *shown = token;
        const Document document = canvas.document();
        *block = document.extra.value(QStringLiteral("app"));
        view.show(id, document, tab.value("path").toString(), tab.value("template").toString());
    };
    QObject::connect(&workflows, &Workflows::tabsChanged, &view, [give] { give(false); });
    QObject::connect(&view, &AppView::documentWanted, &view, [give] { give(true); });
    // The Run on control writes the canvas's document, and the view runs its own copy: it takes the choice as it changes (#405).
    const auto runOnNow = [&view, &canvas] { view.setWorkflowRunOn(canvas.runOn()); };
    // Every edit of the graph leaves the view's copy old, by whatever route (the graph, an undo, the Canvas view, a pick of the window).
    QObject::connect(&canvas, &CanvasModel::edited, &view, [&view, &canvas, runOnNow, give, block] {
        runOnNow();
        view.markStale();
        if (canvas.appBuilder()->isOpen()) // it says its own change when it is done (`applied`)
            return;
        if (canvas.appBlock() != *block) // undo and redo take the app's block out and bring it back: the bar follows at once
            give(true);
        else if (view.shown())
            view.refresh();
    });
    QObject::connect(&canvas, &CanvasModel::documentReset, &view, [&view, runOnNow] {
        runOnNow();
        view.markStale();
    });
    QObject::connect(&workflows, &Workflows::tabClosed, &view, [&view, shown](const QString &id) {
        if (shown->startsWith(id + QLatin1Char('|')))
            shown->clear();
        view.forget(id);
    });
    QObject::connect(&view, &AppView::notice, &workflows, &Workflows::notify);
    QObject::connect(&service, &RunService::event, &view, &AppView::onEvent);
    view.setHistory(service.runsRoot(), [&service](const QString &run) { service.replay(run); });
    view.setDownloads(workflows.downloads()); // a model field's Download shares the window's one download line

    // The Needs panel (#469): the shown app's missing models and packs, from the Get ready sheet's own plan, looked at only while the
    // shown workflow is an app that lacks something; its actions go through the paths the window already has.
    NeedsModel *needs = view.needs();
    // Where the app runs when its models are not here (#395, #491, #581): the paired verdict of engine/paired_placement.h, the CLI's
    // too. It is made again, asynchronously, whenever the plan or the document changes (a recent answer of the hosts is reused), and
    // the line and the panel read the last one made. "Runs on <hosts>" when every node that needs a model has a host that answered; a
    // silent host is said ("<host> is not answering") and the model rows stay; a node no host can take is named with why (`blocked`).
    // Whether the host has the model files cannot be asked (describe lists no model of a helper that takes its files in the job), so
    // the rows of the models stay, marked as the host's if it has them (#493).
    struct Placement {
        QByteArray key; // the plan and document the verdict is for; empty before any
        PairedVerdict verdict;
    };
    const auto placement = std::make_shared<Placement>();
    const auto probe = keptPairedProbe(probeSource ? std::move(probeSource) : livePairedProbe(), std::chrono::seconds(30));
    const auto decide = [&canvas, registry = view.registry(), needs = QPointer<NeedsModel>(needs), placement, probe,
                         requirementOf = std::move(requirementOf)](const ReadinessPlan &plan) {
        const Document document = canvas.document();
        PairedPlacementRequest request;
        if (const Result<QList<ProviderInstance>> instances = loadProviderInstances(providersPath()); instances)
            request.instances = instances.value();
        // Asked again only when what the verdict depends on changed (not the disk space the plan reads live); the last verdict stays
        // shown until the new one arrives.
        const QByteArray key = pairedPlacementKey(document, plan, request.instances);
        if (key == placement->key)
            return;
        placement->key = key;
        request.requirementOf = requirementOf;
        request.registry = registry;
        decidePairedPlacement(document, plan, request, probe, [placement, needs, key](const PairedVerdict &verdict) {
            if (placement->key != key)
                return; // the plan or the document changed while the hosts were asked
            const bool same = verdict.hostOf == placement->verdict.hostOf && verdict.silent == placement->verdict.silent
                              && verdict.applies == placement->verdict.applies && verdict.blocked.size() == placement->verdict.blocked.size()
                              && std::equal(verdict.blocked.cbegin(), verdict.blocked.cend(), placement->verdict.blocked.cbegin(),
                                            [](const Error &a, const Error &b) { return a.node == b.node && a.message == b.message; });
            placement->verdict = verdict;
            if (!same && needs)
                needs->refreshSoon(); // the answer may be "not there" or "not answering", which changes nothing the view signals
        });
    };
    needs->setPlanSource([&view, &workflows, placement, decide] {
        if (!view.isApp() || !workflows.missingSomething()) {
            placement->key.clear();
            placement->verdict = {};
            view.setPairedHosts({}, {});
            return ReadinessPlan();
        }
        const ReadinessPlan plan = workflows.readiness()->currentPlan();
        decide(plan);
        const PairedVerdict &verdict = placement->verdict;
        view.setPairedHosts(verdict.runsOn() ? verdict.hosts().join(QStringLiteral(", ")) : QString(), verdict.silent.join(QStringLiteral(", ")));
        return planUnder(plan, verdict);
    });
    QObject::connect(&view, &AppView::runsOnChanged, needs, &NeedsModel::refreshSoon);
    QObject::connect(workflows.readiness(), &ReadinessSheet::hostListsRefreshed, needs, &NeedsModel::refreshSoon);
    // A node routed to a service off this machine (#404) is said on the same "Runs on" line.
    QObject::connect(&runs, &CanvasRuns::runsOnChanged, &view, [&view, &runs] { view.setOffMachine(runs.runsOn()); });
    needs->setLocator([&canvas](const QVariantMap &item) { return NeedsModel::nodeFor(canvas.document(), item); });
    // Use what you have (#605): a missing model whose same weights are on disk offers that file beside its download. In the App view the
    // choice is the app's own (kept with its form's values, never written to its workflow); in the graph it edits the document.
    needs->setUseSource([&workflows](const QString &hash) { return workflows.onDiskOffer(hash); });
    QObject::connect(needs, &NeedsModel::useRequested, &workflows, [&workflows](const QStringList &hashes) { workflows.useOnDisk(hashes); });
    QObject::connect(&workflows, &Workflows::readingChanged, needs, [&workflows, needs] { needs->setReading(workflows.reading()); });
    // The App view is the second destination of a choice (workflow/model_choice.h); it lives as long as the view does, and Workflows
    // forgets it as the view goes (at quit the view is destroyed first: nothing may reach it through the choice after that).
    const auto destination = std::make_shared<AppViewDestination>(view);
    QObject::connect(&view, &QObject::destroyed, &workflows, [&workflows, destination] { workflows.setAppDestination(nullptr); });
    workflows.setAppDestination(destination.get());
    QObject::connect(&view, &AppView::usesChanged, &workflows, &Workflows::usesChanged);
    QObject::connect(&workflows, &Workflows::usesApplied, needs, &NeedsModel::refreshSoon);
    QObject::connect(&workflows, &Workflows::noticeChanged, needs, &NeedsModel::refreshSoon);
    QObject::connect(needs, &NeedsModel::getReadyRequested, &workflows, [&workflows](bool startNow) {
        ReadinessSheet *sheet = workflows.readiness();
        sheet->show();
        if (startNow)
            sheet->start(); // only models: the click is the yes
    });
    QObject::connect(needs, &NeedsModel::downloadRequested, &workflows,
                     [&workflows](const QJsonObject &model) { workflows.downloadModels(QJsonArray{model}); });
    QObject::connect(needs, &NeedsModel::showNodeRequested, &view, [&view, &canvas](const QString &node) {
        view.openInGraph();
        canvas.select({node});
        const QRectF at = canvas.nodeRect(node);
        if (!at.isEmpty())
            canvas.moveView(at.center().x(), at.center().y(), canvas.view().value(QStringLiteral("zoom"), 1.0).toDouble());
    });

    // Make app and Edit app (#393): the block the builder wrote is in the form now. Apply and open shows the App view; plain Apply
    // leaves the window where it was (a first block would otherwise open the tab in its defaultView, taking the graph away).
    QObject::connect(canvas.appBuilder(), &AppBuilder::applied, &view, [&view](bool openAppView) {
        const bool wasShown = view.shown();
        emit view.documentWanted();
        if (openAppView)
            view.showApp();
        else if (!wasShown)
            view.openInGraph();
    });

    // The key (Ctrl+Alt+A): the App view's other view for an app; bindLeftBar replaces it with the left bar's rule, which knows the
    // library and No app yet. A window without the bar keeps this one.
    commands.setHandler(QStringLiteral("view.toggle-app"), [&view, &commands] {
        if (view.isApp())
            view.toggle();
        else
            commands.trigger(QStringLiteral("app.make"));
    });
    commands.setEnabledWhen(QStringLiteral("view.toggle-app"), [] { return true; });
    commands.setCheckedWhen(QStringLiteral("view.toggle-app"), [&view] { return view.shown(); });

    // Run and Paste go to what is on screen (apps/window_view.h): the App's form, else the graph, and nothing while the library or No app
    // yet covers them. The graph's own commands are the `canvas` context's (exposeToQml keeps it), the rest are gated here.
    const auto run = [&window, &view, &runs](bool first) {
        if (window.appOnScreen())
            view.run();
        else
            runs.start(first);
    };
    commands.setHandler(QStringLiteral("run.start"), [run] { run(false); });
    commands.setHandler(QStringLiteral("run.start-first"), [run] { run(true); });
    const auto uncovered = [&window] { return window.body() != WindowView::Library && window.body() != WindowView::NoApp; };
    for (const char *id : {"run.start", "run.start-first"})
        commands.gate(QString::fromLatin1(id), uncovered);
    for (const char *id : {"run.to-here", "run.from-here"}) // the Graph's selection
        commands.gate(QString::fromLatin1(id), [&window] { return window.graphOnScreen(); });
    // Nothing undoes a step nobody sees: where neither the Graph nor a Canvas area shows, undo and redo are on only when the step they would
    // take is the app's own (Make app, Edit app, Remove app), which the App page and No app yet show. The library shows nothing of the tab.
    const auto gateStep = [&window, &canvas, &commands](const char *id, bool (CanvasModel::*changesApp)() const) {
        commands.gate(QString::fromLatin1(id), [&window, &canvas, changesApp] {
            return stepsOnScreen(window.facts()) || (window.body() != WindowView::Library && (canvas.*changesApp)());
        });
    };
    gateStep("edit.undo", &CanvasModel::undoChangesApp);
    gateStep("edit.redo", &CanvasModel::redoChangesApp);
    // Ctrl+V and Edit > Paste: a picture on the clipboard goes into the app's picture input while the App is on screen; any
    // other paste (and the graph's) is the canvas's. A focused text field keeps Ctrl+V for text (the registry's own rule).
    commands.setHandler(QStringLiteral("edit.paste"), [&window, &view, graph = commands.handlerOf(QStringLiteral("edit.paste"))] {
        if (window.appOnScreen())
            view.pasteToApp();
        else if (graph && window.graphOnScreen())
            graph();
    });
    // With no Graph on screen its context is off; the App still takes the picture.
    commands.setAlsoWhen(QStringLiteral("edit.paste"), [&window] { return window.appOnScreen(); });
    // The window's Shortcut list (activeKeys) is made again on `changed` only: a body that flips the paste on changes nothing else.
    QObject::connect(&window, &WindowView::changed, &commands, &CommandRegistry::changed);
    commands.setHandler(QStringLiteral("run.cancel"), [&window, &view, &runs] {
        if (cancelIsTheApps(window.facts(), runs.running(), view.status()))
            view.cancel();
        else
            runs.cancel();
    });
    give(true);
}

void bindLeftBar(WindowView &window, SidePanels *bar, AppShelf &shelf, AppView &view, Workflows &workflows, AppLauncher *launcher, CommandRegistry &commands,
                 bool ownWindow) {
    // Going to a view. Each switches and nothing else: no builder, no dialog opens by itself (Make an app is a button on No app yet).
    const auto go = [&window, &shelf, &view, &commands](View target) {
        const bool split = window.facts().split;
        switch (target) {
        case View::Library:
            if (split)
                emit commands.windowRequested(QStringLiteral("app.show-all")); // the dialog: the areas are the body
            else
                shelf.openLibrary();
            break;
        case View::App:
            if (split) {
                if (litView(window.facts()) != View::App)
                    view.toggle(); // the areas trade their views; the App's says when there is no app
            } else if (view.isApp()) {
                view.showApp();
            } else {
                view.showNoApp(); // an empty tab never gets here: view.show-app is off there
            }
            break;
        case View::Graph:
            if (shelf.atHome())
                shelf.dismiss(); // Start blank
            if (!split)
                view.openInGraph();
            else if (litView(window.facts()) == View::App)
                view.toggle(); // the areas trade their views
            else if (window.facts().graphHidden)
                commands.trigger(QStringLiteral("area.view-graph")); // the Graph comes into the active area
            break;
        case View::None:
            break;
        }
    };
    commands.setHandler(QStringLiteral("view.show-app"), [go] { go(View::App); });
    commands.setHandler(QStringLiteral("view.show-graph"), [go] { go(View::Graph); });
    commands.gate(QStringLiteral("view.show-app"), [&window] { return !window.facts().landing; });
    // Ctrl+Alt+A does exactly what the other of the two would.
    commands.setHandler(QStringLiteral("view.toggle-app"), [&window, go] { go(toggleTarget(window.facts())); });
    commands.setCheckedWhen(QStringLiteral("view.toggle-app"), [&window] { return window.appOnScreen(); });
    // Escape on the library and on No app yet. The shelf a window starts with has nothing to go back to (Start blank is its button): there
    // the key does nothing, and never reaches a run that another tab has going.
    commands.setHandler(QStringLiteral("view.back"), [&window, &shelf, go] {
        if (!shelf.atHome())
            go(toggleTarget(window.facts()));
    });
    const auto cover = [&window, &commands] {
        commands.setContextActive(QStringLiteral("cover"), window.body() == WindowView::Library || window.body() == WindowView::NoApp);
    };
    QObject::connect(&window, &WindowView::changed, &commands, cover);
    // App inputs (the App view's panel) and Results are the App's, while it is on screen.
    commands.setEnabledWhen(QStringLiteral("view.toggle-app-inputs"), [&window] { return window.appOnScreen(); });
    commands.setHandler(QStringLiteral("app.results"), [&commands] { emit commands.windowRequested(QStringLiteral("app.results")); });
    commands.gate(QStringLiteral("app.results"), [&window] { return window.appOnScreen(); });
    if (launcher) {
        commands.setHandler(QStringLiteral("app.open-own-window"), [launcher, &workflows] { launcher->openOwnWindow(workflows.changedSinceOpened()); });
        commands.setEnabledWhen(QStringLiteral("app.open-own-window"), [launcher, &view] { return view.isApp() && launcher->available(); });
        QObject::connect(launcher, &AppLauncher::changed, &commands, &CommandRegistry::changed);
    }
    if (ownWindow) // its page opens the Apps dialog itself, and there is no bar
        return;
    window.follow(&shelf);
    cover();
    commands.setHandler(QStringLiteral("app.show-all"), [go] { go(View::Library); });
    // The builder works on the tab's workflow: it opens over the tab's own view, the graph for a plain one, never over a body that hides it.
    for (const char *id : {"app.make", "app.edit"})
        commands.setHandler(QString::fromLatin1(id), [&window, &shelf, &view, open = commands.handlerOf(QString::fromLatin1(id))] {
            shelf.closeLibrary();
            if (window.body() == WindowView::NoApp)
                view.openInGraph();
            if (open)
                open();
        });
    // A tab asked for is shown: another one (the tab bar, File > New, a template opened), or the covered one again (its tab, its row in
    // Workflows, its file). Another tab closing behind the library changes nothing here.
    QObject::connect(&workflows, &Workflows::tabAsked, &shelf, &AppShelf::closeLibrary);
    const auto idOf = [&workflows] {
        const QVariantList tabs = workflows.tabs();
        const int at = workflows.current();
        return at >= 0 && at < tabs.size() ? tabs.at(at).toMap().value(QStringLiteral("id")).toString() : QString();
    };
    QObject::connect(&workflows, &Workflows::currentChanged, &shelf, [&shelf, idOf, last = idOf()]() mutable {
        if (const QString now = idOf(); now != std::exchange(last, now))
            shelf.closeLibrary();
    });
    if (!bar)
        return;
    for (const char *id : {"panel.nodes", "panel.models", "panel.workflows"}) // no panel beside the App page or No app yet
        commands.gate(QString::fromLatin1(id), [&window] { return !window.page(); });
    const auto tell = [&window, bar] { bar->setFacts(window.facts()); };
    QObject::connect(&window, &WindowView::changed, bar, tell);
    tell();
}

void bindOwnAppWindow(AppShelf &shelf, AppView &view, AppLauncher &launcher,
                      std::function<std::optional<AppRef>(const QString &id)> resolve, std::function<void(const AppRef &)> retitled) {
    view.setOwnWindow();
    QObject::connect(&shelf, &AppShelf::chosen, &view,
                     [&view, &launcher, resolve = std::move(resolve), retitled = std::move(retitled)](const QString &id) {
                         view.showApp(); // the chosen tab is shown now: a block that opens as the graph is the App view here
                         if (const std::optional<AppRef> app = resolve(id)) {
                             launcher.setApp(*app);
                             if (retitled)
                                 retitled(*app);
                         }
                     });
}

} // namespace fugue
