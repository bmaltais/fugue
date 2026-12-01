#include "apps/window_view.h"

#include "apps/app_shelf.h"
#include "apps/app_view.h"

namespace fugue {

Body bodyOf(const ViewFacts &facts) {
    if (facts.split)
        return Body::Split;
    if (facts.library)
        return Body::Library;
    if (facts.appShown)
        return Body::App;
    return facts.noApp ? Body::NoApp : Body::Graph;
}

View litView(const ViewFacts &facts) {
    if (facts.library)
        return View::Library;
    if (facts.appShown || facts.noApp)
        return View::App;
    return facts.graphHidden ? View::None : View::Graph;
}

View toggleTarget(const ViewFacts &facts) {
    switch (litView(facts)) {
    case View::App:
        return View::Graph;
    case View::Library:
        return facts.appShown || facts.noApp ? View::App : View::Graph; // back to the tab, as it was
    case View::Graph:
    case View::None:
        break;
    }
    return facts.landing ? View::Library : View::App; // an empty tab has no app: the key flips it with the library, as it did
}

bool pageShown(const ViewFacts &facts) {
    const Body body = bodyOf(facts);
    return body == Body::App || body == Body::NoApp;
}

bool graphOnScreen(const ViewFacts &facts) {
    const Body body = bodyOf(facts);
    return body == Body::Graph || (body == Body::Split && !facts.graphHidden);
}

bool stepsOnScreen(const ViewFacts &facts) { return graphOnScreen(facts) || (bodyOf(facts) == Body::Split && facts.canvasArea); }

bool cancelIsTheApps(const ViewFacts &facts, bool graphRuns, const QString &appStatus) {
    const Body body = bodyOf(facts);
    if (body == Body::Library || body == Body::NoApp)
        return !graphRuns && appStatus == QLatin1String("running");
    return appOnScreen(facts);
}

bool appOnScreen(const ViewFacts &facts) {
    const Body body = bodyOf(facts);
    return body == Body::App || (body == Body::Split && facts.appShown);
}

QString viewName(View view) {
    switch (view) {
    case View::Library:
        return QStringLiteral("library");
    case View::App:
        return QStringLiteral("app");
    case View::Graph:
        return QStringLiteral("graph");
    case View::None:
        break;
    }
    return {};
}

View viewOfName(const QString &name) {
    for (const View view : {View::Library, View::App, View::Graph})
        if (viewName(view) == name)
            return view;
    return View::None;
}

void WindowView::follow(AppView *view) {
    m_view = view;
    if (view) {
        connect(view, &AppView::appChanged, this, &WindowView::update);
        connect(view, &AppView::shownChanged, this, &WindowView::update);
        // Whatever asks for one of the tab's views (the builder's Apply, Show node, the bar) wants it on screen: the library shuts.
        connect(view, &AppView::viewAsked, this, [this] {
            if (m_shelf)
                m_shelf->closeLibrary();
        });
    }
    update();
}

void WindowView::follow(AppShelf *shelf) {
    m_shelf = shelf;
    if (shelf)
        connect(shelf, &AppShelf::homeChanged, this, &WindowView::update);
    update();
}

void WindowView::setAreas(bool split, bool appActive, bool graphHidden, bool canvasArea) {
    m_split = split;
    m_graphHidden = split && graphHidden;
    m_canvasArea = split && canvasArea;
    if (split && m_shelf)
        m_shelf->closeLibrary();
    if (m_view)
        m_view->setAreas(split, appActive);
    update();
}

void WindowView::bringGraph() {
    if (graphOnScreen())
        return;
    if (m_split) {
        emit graphAreaWanted();
        return;
    }
    if (m_shelf && m_shelf->atHome())
        m_shelf->dismiss();
    if (m_shelf)
        m_shelf->closeLibrary();
    if (m_view)
        m_view->openInGraph();
}

void WindowView::update() {
    ViewFacts now;
    now.split = m_split;
    now.graphHidden = m_graphHidden;
    now.canvasArea = m_canvasArea;
    if (m_shelf) {
        now.library = m_shelf->libraryShown() && !m_split; // a split window's Apps is the dialog
        now.landing = m_shelf->landing();
    }
    if (m_view) {
        now.appShown = m_view->shown();
        now.noApp = m_view->noApp();
        now.isApp = m_view->isApp();
    }
    if (now == m_facts)
        return;
    m_facts = now;
    emit changed();
}

} // namespace fugue
