#pragma once

// Which view the window shows, for the left bar (docs/ui-ergonomics.md, 2026-12-01 "The left bar"): the Apps library, this
// workflow as an app, or this workflow as a graph. Exactly one is lit, from the facts below and nothing else, so the bar, the
// key (Ctrl+Alt+A) and the tests all read one answer. No window and no QML in it.
//
//  - Library: the apps shelf is the body (AppShelf::shown). It covers any tab and keeps it: the other two go back to the tab.
//  - App: the tab's App view is up, or "No app yet" (a plain graph whose This app was pressed).
//  - Graph: otherwise, unless no area shows the Graph (a split window), when none is lit.

#include <QString>

namespace fugue {

enum class View { None, Library, App, Graph };

struct ViewFacts {
    bool library = false;     // the apps shelf is the body
    bool appShown = false;    // the tab's App view is shown (AppView::shown)
    bool noApp = false;       // "No app yet" is shown (AppView::noApp)
    bool isApp = false;       // the tab's workflow has an app (AppView::isApp)
    bool split = false;       // the window has several areas
    bool graphHidden = false; // no area shows the Graph
    bool landing = false;     // the tab is empty: nothing to make an app of, and the Graph is Start blank
};

// The one view lit; None only while no area shows the Graph and neither of the others is up.
View litView(const ViewFacts &facts);
// What Ctrl+Alt+A does: what the other of This app and This graph would. From the library it goes back to the tab; an empty tab
// (no app to show) flips between the library and its blank graph, as Start blank did.
View toggleTarget(const ViewFacts &facts);
// The App page (the form) is the window's body, so the tools of the bar are Results instead of the panels. A split window keeps its panels.
bool pageShown(const ViewFacts &facts);

// A name the strip and the tests use: "library", "app", "graph" or "".
QString viewName(View view);
View viewOfName(const QString &name);

} // namespace fugue
