#pragma once

// The App view in the window (#385): what ties AppView to the open workflows, the runs and the commands, so main.cpp has one
// line for it and a test can make the same ties.
//
//  - The shown tab's workflow (Workflows, CanvasModel) is given to the view when the shown tab changes (Workflows::tabsChanged,
//    which comes after the canvas has the tab's document) and when the person comes back from the graph
//    (AppView::documentWanted); a tab that closes is forgotten.
//  - The window's events of every run reach the view (RunService::event); it takes the ones of its own runs.
//  - Run (Ctrl+Enter, also ahead of the queue) and Cancel (Ctrl+Alt+Enter) act on the app while the App view is shown and on
//    the graph otherwise: the graph is not on screen then, and running it as it stands would skip the form.

#include <functional>
#include <optional>

#include "apps/app_ref.h"
#include "apps/app_view.h"
#include "engine/paired_placement.h"

class CanvasModel;

namespace fugue {

class AppLauncher;
class AppShelf;
class CanvasRuns;
class CommandRegistry;
class RunService;
class SidePanels;
class WindowView;
class Workflows;
class ModelSetup;

// Call after CanvasRuns::registerCommands (the handlers of run.* are replaced). Everything must outlive the window.
// `requirementOf` says what a node of a type asks a provider for (nothing for a type that is no provider node): with it the Needs panel names the
// node a paired helper cannot take (#491); without it no node is placed or refused. `probe` asks the paired hosts what they offer (a test
// gives a fake; the default asks them, probePairedHelpers).
void bindAppView(WindowView &window, AppView &view, Workflows &workflows, CanvasModel &canvas, RunService &service, CommandRegistry &commands,
                 CanvasRuns &runs, PairedRequirementOf requirementOf = {}, PairedProbe probe = {});

// The left bar's views (call after bindAppView, and after the chrome commands and the panels': it sets App inputs' rule and gates the
// panels' keys): the commands view.show-app, view.show-graph, view.back (Escape on No app yet),
// the key view.toggle-app (Ctrl+Alt+A: what the other of This app and This graph would do), app.results and app.open-own-window, and the
// bar's facts (`bar`, may be null) kept as the body changes. Apps (app.show-all) is the Apps window, which the window opens over the body. `ownWindow`
// is an app's own window: no bar, and its page opens the Apps window.
void bindLeftBar(WindowView &window, SidePanels *bar, AppShelf &shelf, AppView &view, Workflows &workflows, AppLauncher *launcher, CommandRegistry &commands,
                 bool ownWindow = false);

// The command of the window that opens by itself at a start with nothing open, by the setting `start_with`: "apps" (app.show-all) or
// "templates" (file.templates). Empty for "graph", the default: the empty graph alone.
QString startWindowCommand(const QString &startWith);

// Opens that window, once, over the empty graph. Made after the files and tabs are in, only in a full window (never an app's own) and only
// when there is one to open; it decides then: a tab that is not pristine (a file, a restored tab) means never. `start()` is called once,
// after the first frame. It waits for the other questions a start can ask, which are modal: the recovery copies of the last session
// (Discard: it opens; Recover: the tabs are there, so it never does) and the first-run model folder setup. It opens when they have ended
// and the tab is still pristine, and never again for a tab opened or emptied later.
class StartWindow : public QObject {
public:
    StartWindow(Workflows &workflows, ModelSetup *modelSetup, std::function<void()> open, QObject *parent = nullptr);
    void start();

private:
    void check();
    Workflows &m_workflows;
    ModelSetup *m_modelSetup;
    std::function<void()> m_open;
    bool m_started = false;
    bool m_done = false;
};

// An app's own window (`fugue --app`): the page's Apps choose another app, which opens in a tab of this window (the shelf's
// choose) and is shown as the App view whatever its block's defaultView says; the launcher entry and Open in Fugue become that
// app's, and `retitled(app)` lets the caller change what is not the view's (the window icon). The title is the view's own.
void bindOwnAppWindow(AppShelf &shelf, AppView &view, AppLauncher &launcher,
                      std::function<std::optional<AppRef>(const QString &id)> resolve, std::function<void(const AppRef &)> retitled);

} // namespace fugue
