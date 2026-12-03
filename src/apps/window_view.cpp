#include "apps/window_view.h"

#include "apps/app_shelf.h"
#include "apps/app_view.h"

namespace fugue {

Body bodyOf(const ViewFacts &facts) {
    if (facts.split)
        return Body::Split;
    if (facts.appShown)
        return Body::App;
    return facts.noApp ? Body::NoApp : Body::Graph;
}

View litView(const ViewFacts &facts) {
    if (facts.appShown || facts.noApp)
        return View::App;
    return facts.graphHidden ? View::None : View::Graph;
}

View toggleTarget(const ViewFacts &facts) {
    switch (litView(facts)) {
    case View::App:
        return View::Graph;
    case View::Graph:
    case View::None:
        break;
    }
    return facts.landing ? View::None : View::App; // an empty tab has no app to show
}

bool pageShown(const ViewFacts &facts) {
    const Body body = bodyOf(facts);
    return body == Body::App || body == Body::NoApp;
}

bool graphOnScreen(const ViewFacts &facts) {
    const Body body = bodyOf(facts);
    return body == Body::Graph || (body == Body::Split && !facts.graphHidden);
}

bool stepsOnScreen(const ViewFacts &facts) { return graphOnScreen(facts) || (bodyOf(facts) == Body::Split && facts.regionShown); }

bool cancelIsTheApps(const ViewFacts &facts, bool graphRuns, const QString &appStatus) {
    const Body body = bodyOf(facts);
    if (body == Body::NoApp)
        return !graphRuns && appStatus == QLatin1String("running");
    return appOnScreen(facts);
}

bool appOnScreen(const ViewFacts &facts) {
    const Body body = bodyOf(facts);
    return body == Body::App || (body == Body::Split && facts.appShown);
}

QString viewName(View view) {
    switch (view) {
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
    for (const View view : {View::App, View::Graph})
        if (viewName(view) == name)
            return view;
    return View::None;
}

void WindowView::follow(AppView *view) {
    m_view = view;
    if (view) {
        connect(view, &AppView::appChanged, this, &WindowView::update);
        connect(view, &AppView::shownChanged, this, &WindowView::update);
    }
    update();
}

void WindowView::follow(AppShelf *shelf) {
    m_shelf = shelf;
    if (shelf)
        connect(shelf, &AppShelf::landingChanged, this, &WindowView::update);
    update();
}

void WindowView::setAreas(bool split, bool appActive, bool graphHidden, bool regionShown) {
    m_split = split;
    m_graphHidden = split && graphHidden;
    m_regionShown = split && regionShown;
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
    if (m_view)
        m_view->openInGraph();
}

void WindowView::update() {
    ViewFacts now;
    now.split = m_split;
    now.graphHidden = m_graphHidden;
    now.regionShown = m_regionShown;
    if (m_shelf)
        now.landing = m_shelf->landing();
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
