#include "apps/window_view.h"

namespace fugue {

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

bool pageShown(const ViewFacts &facts) { return litView(facts) == View::App && !facts.split; }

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

} // namespace fugue
