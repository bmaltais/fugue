#pragma once

// What the window's body is now (docs/ui-ergonomics.md, 2026-12-01 "The left bar"): the one fact the rest of the window reads. The Apps
// library and "No app yet" are not dialogs: they take the place of the graph and cover nothing a key could still reach, so what acts on
// the graph or the app (the `canvas` context, run and paste, a panel's row, a dropped file, the app builder and its pick, Escape, the
// panels' own keys, the left bar) asks here whether it is on screen, and never AppView::shown, which is the tab's own mode.
//
//  - Library: the apps shelf (AppShelf::libraryShown). It covers any tab and keeps it: This app and This graph go back to the tab.
//  - App: the tab's App view. NoApp: "No app yet", a plain graph whose This app was pressed.
//  - Graph: otherwise. Split: the window's areas are the body (never the library), and each shows a view.
//
// The rules are plain functions over ViewFacts (no window, no QML). WindowView keeps the facts of one window: from the shelf and the App
// view as they change, and from the window, which alone knows its areas (setAreas). It says `changed` only when a fact did.

#include <QObject>
#include <QPointer>
#include <QString>
#include <QtQmlIntegration/qqmlintegration.h>

#include <tuple>

namespace fugue {

class AppShelf;
class AppView;

// The left bar's views: exactly one is lit.
enum class View { None, Library, App, Graph };

struct ViewFacts {
    bool library = false;     // the apps shelf covers the tab
    bool appShown = false;    // the tab's App view is shown (AppView::shown); in a split, the active area shows the App
    bool noApp = false;       // "No app yet" is shown (AppView::noApp)
    bool isApp = false;       // the tab's workflow has an app (AppView::isApp)
    bool split = false;       // the window has several areas
    bool graphHidden = false; // ... and none of them shows the Graph
    bool canvasArea = false;  // ... and one of them shows a Canvas, whose region is the document's
    bool landing = false;     // the tab is empty: nothing to make an app of, and the Graph is Start blank

    auto all() const { return std::tie(library, appShown, noApp, isApp, split, graphHidden, canvasArea, landing); }
    bool operator==(const ViewFacts &other) const { return all() == other.all(); }
    bool operator!=(const ViewFacts &other) const { return !(*this == other); }
};

enum class Body { Graph, App, NoApp, Library, Split };
Body bodyOf(const ViewFacts &facts);

// The one view lit; None only while no area shows the Graph and neither of the others is up.
View litView(const ViewFacts &facts);
// What Ctrl+Alt+A does: what the other of This app and This graph would. From the library it goes back to the tab; an empty tab
// (no app to show) flips between the library and its blank graph, as Start blank did.
View toggleTarget(const ViewFacts &facts);
// The App page or No app yet is the body: no panels beside it, and the bar's tool is Results. A split window keeps its panels.
bool pageShown(const ViewFacts &facts);
// The Graph can be seen, so what edits it may.
bool graphOnScreen(const ViewFacts &facts);
// A step of the document can be seen as it is taken back: the Graph is on screen, or a Canvas area with the region.
bool stepsOnScreen(const ViewFacts &facts);
// Run > Cancel ends the App view's run, not the graph's: the run of the surface that shows (the App while it is the active view); the
// library and No app yet show neither, so there it is the run that goes.
bool cancelIsTheApps(const ViewFacts &facts, bool graphRuns, const QString &appStatus);
// The App's form can be seen and is the active view, so Run, Paste and Results are its.
bool appOnScreen(const ViewFacts &facts);

// A name the strip and the tests use: "library", "app", "graph" or "".
QString viewName(View view);
View viewOfName(const QString &name);

class WindowView : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    Q_PROPERTY(Shows body READ body NOTIFY changed)
    Q_PROPERTY(bool graphOnScreen READ graphOnScreen NOTIFY changed)
    Q_PROPERTY(bool page READ page NOTIFY changed)
    // The tab's own view is a page (the App, or No app yet): Tab and the bare keys are the page's, as in a text field.
    Q_PROPERTY(bool pageKeys READ pageKeys NOTIFY changed)

public:
    enum Shows { Graph = int(Body::Graph), App = int(Body::App), NoApp = int(Body::NoApp), Library = int(Body::Library), Split = int(Body::Split) };
    Q_ENUM(Shows)

    explicit WindowView(QObject *parent = nullptr) : QObject(parent) {}

    // The tab's view, and the library (not in an app's own window, which has none): each may be given after the other, or never.
    void follow(AppView *view);
    void follow(AppShelf *shelf);
    // The window's areas: several (or one that is not the Graph's), the active one shows the App, none shows the Graph, one
    // shows a Canvas. A split closes the library. It is told to the App view too (AppView::setAreas).
    Q_INVOKABLE void setAreas(bool split, bool appActive, bool graphHidden, bool canvasArea);

    const ViewFacts &facts() const { return m_facts; }
    Shows body() const { return Shows(bodyOf(m_facts)); }
    bool graphOnScreen() const { return fugue::graphOnScreen(m_facts); }
    bool appOnScreen() const { return fugue::appOnScreen(m_facts); }
    bool page() const { return pageShown(m_facts); }
    bool pageKeys() const { return page() || appOnScreen(); }

    // Something that acts on the graph was asked for from a body that does not show it (a node of a panel, a dropped picture, the builder's
    // pick): the library shuts (the shelf of an empty tab too, as Start blank does) and the tab's graph is shown. In a split with no Graph it asks for an area (`graphAreaWanted`).
    Q_INVOKABLE void bringGraph();

signals:
    void changed();
    void graphAreaWanted();

private:
    void update();

    QPointer<AppView> m_view;
    QPointer<AppShelf> m_shelf;
    ViewFacts m_facts;
    bool m_split = false;
    bool m_graphHidden = false;
    bool m_canvasArea = false;
};

} // namespace fugue
