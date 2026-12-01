// Which view the left bar lights and what Ctrl+Alt+A does (apps/window_view.h): a truth table over the window's facts, no window.
// The rule a person meets: exactly one of Apps, This app and This graph is lit, and the key does what the other of the two would.

#include <QtTest>

#include "apps/window_view.h"

using namespace fugue;

class TestWindowView : public QObject {
    Q_OBJECT

    static ViewFacts facts(bool library, bool appShown, bool noApp = false, bool landing = false, bool graphHidden = false) {
        ViewFacts out;
        out.library = library;
        out.appShown = appShown;
        out.noApp = noApp;
        out.landing = landing;
        out.graphHidden = graphHidden;
        return out;
    }

private slots:
    void aGraphLightsThisGraphAndAnAppThisApp() {
        QCOMPARE(litView(facts(false, false)), View::Graph);
        QCOMPARE(litView(facts(false, true)), View::App);
    }
    void noAppYetLightsThisApp() { QCOMPARE(litView(facts(false, false, true)), View::App); }
    void theLibraryWinsOverTheTabItCovers() {
        QCOMPARE(litView(facts(true, true)), View::Library);
        QCOMPARE(litView(facts(true, false)), View::Library);
        QCOMPARE(litView(facts(true, false, true)), View::Library);
    }
    void withNoAreaShowingTheGraphNoneIsLitUnlessTheAppIs() {
        QCOMPARE(litView(facts(false, false, false, false, true)), View::None);
        QCOMPARE(litView(facts(false, true, false, false, true)), View::App);
    }

    void theKeyDoesWhatTheOtherOfTheTwoWould() {
        QCOMPARE(toggleTarget(facts(false, true)), View::Graph);
        QCOMPARE(toggleTarget(facts(false, false, true)), View::Graph); // from No app yet back to the graph
        QCOMPARE(toggleTarget(facts(false, false)), View::App);         // a plain graph: No app yet, never the builder
    }
    void fromTheLibraryTheKeyGoesBackToTheTab() {
        QCOMPARE(toggleTarget(facts(true, true)), View::App);
        QCOMPARE(toggleTarget(facts(true, false)), View::Graph);
        QCOMPARE(toggleTarget(facts(true, false, true)), View::App);
    }
    void anEmptyTabFlipsBetweenTheLibraryAndItsBlankGraph() {
        QCOMPARE(toggleTarget(facts(true, false, false, true)), View::Graph); // Start blank
        QCOMPARE(toggleTarget(facts(false, false, false, true)), View::Library);
    }
    void withNoAreaShowingTheGraphTheKeyBringsItBack() { QCOMPARE(toggleTarget(facts(false, false, false, false, true)), View::App); }

    void theAppPageReplacesTheToolsButASplitWindowKeepsItsPanels() {
        QVERIFY(pageShown(facts(false, true)));
        QVERIFY(pageShown(facts(false, false, true)));
        QVERIFY(!pageShown(facts(true, true))); // the library covers the page
        QVERIFY(!pageShown(facts(false, false)));
        ViewFacts split = facts(false, true);
        split.split = true;
        QVERIFY(!pageShown(split));
    }
    // Undo and redo of any step: the Graph is on screen, or a Canvas area with the document's region.
    void aStepIsSeenOnTheGraphAndInASplitThatShowsItOrACanvas() {
        QVERIFY(stepsOnScreen(facts(false, false)));
        QVERIFY(!stepsOnScreen(facts(false, true)));
        QVERIFY(!stepsOnScreen(facts(false, false, true)));
        QVERIFY(!stepsOnScreen(facts(true, false)));
        ViewFacts split = facts(false, true);
        split.split = true;
        QVERIFY(stepsOnScreen(split)); // the Graph beside the App
        split.graphHidden = true;
        QVERIFY(!stepsOnScreen(split));
        split.canvasArea = true;
        QVERIFY(stepsOnScreen(split));
    }
    // Run > Cancel: the run that goes, whichever surface started it; with none going, the tab's own view's waiting run.
    void cancelIsTheRunsThatGoes() {
        const ViewFacts app = facts(false, true), graph = facts(false, false), library = facts(true, true);
        for (const ViewFacts &at : {app, graph, library}) {
            QVERIFY(!cancelIsTheApps(at, true, "waiting")); // the graph's goes
            QVERIFY(cancelIsTheApps(at, false, "running"));
            QVERIFY(!cancelIsTheApps(at, false, "done"));
        }
        QVERIFY(cancelIsTheApps(app, false, "waiting"));
        QVERIFY(!cancelIsTheApps(graph, false, "waiting"));
    }
    void namesRoundTrip() {
        for (const View view : {View::Library, View::App, View::Graph})
            QCOMPARE(viewOfName(viewName(view)), view);
        QCOMPARE(viewName(View::None), QString());
        QCOMPARE(viewOfName("x"), View::None);
    }
};

QTEST_GUILESS_MAIN(TestWindowView)
#include "test_window_view.moc"
