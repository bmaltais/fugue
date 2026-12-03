// Which view the left bar lights and what Ctrl+Alt+A does (apps/window_view.h): a truth table over the window's facts, no window.
// The rule a person meets: exactly one of This app and This graph is lit (None in a split that shows neither), and the key does what the other of the two would.

#include <QtTest>

#include "apps/window_view.h"

using namespace fugue;

class TestWindowView : public QObject {
    Q_OBJECT

    static ViewFacts facts(bool appShown, bool noApp = false, bool landing = false, bool graphHidden = false) {
        ViewFacts out;
        out.appShown = appShown;
        out.noApp = noApp;
        out.landing = landing;
        out.graphHidden = graphHidden;
        return out;
    }

private slots:
    void aGraphLightsThisGraphAndAnAppThisApp() {
        QCOMPARE(litView(facts(false)), View::Graph);
        QCOMPARE(litView(facts(true)), View::App);
    }
    void noAppYetLightsThisApp() { QCOMPARE(litView(facts(false, true)), View::App); }
    void withNoAreaShowingTheGraphNoneIsLitUnlessTheAppIs() {
        QCOMPARE(litView(facts(false, false, false, true)), View::None);
        QCOMPARE(litView(facts(true, false, false, true)), View::App);
    }

    void theKeyDoesWhatTheOtherOfTheTwoWould() {
        QCOMPARE(toggleTarget(facts(true)), View::Graph);
        QCOMPARE(toggleTarget(facts(false, true)), View::Graph); // from No app yet back to the graph
        QCOMPARE(toggleTarget(facts(false)), View::App);         // a plain graph: No app yet, never the builder
    }
    void anEmptyTabHasNoAppSoTheKeyDoesNothing() { QCOMPARE(toggleTarget(facts(false, false, true)), View::None); }
    void withNoAreaShowingTheGraphTheKeyBringsItBack() { QCOMPARE(toggleTarget(facts(false, false, false, true)), View::App); }

    void theAppPageReplacesTheToolsButASplitWindowKeepsItsPanels() {
        QVERIFY(pageShown(facts(true)));
        QVERIFY(pageShown(facts(false, true)));
        QVERIFY(!pageShown(facts(false)));
        ViewFacts split = facts(true);
        split.split = true;
        QVERIFY(!pageShown(split));
    }
    // Undo and redo of any step: the Graph is on screen, or a Canvas area that follows a Region node.
    void aStepIsSeenOnTheGraphAndInASplitThatShowsItOrAFollowedRegion() {
        QVERIFY(stepsOnScreen(facts(false)));
        QVERIFY(!stepsOnScreen(facts(true)));
        QVERIFY(!stepsOnScreen(facts(false, true)));
        ViewFacts split = facts(true);
        split.split = true;
        QVERIFY(stepsOnScreen(split)); // the Graph beside the App
        split.graphHidden = true;
        QVERIFY(!stepsOnScreen(split));
        split.regionShown = true;
        QVERIFY(stepsOnScreen(split));
    }
    // Run > Cancel: a surface that shows has its own run; No app yet shows neither, so there it is the run that goes.
    void cancelIsTheShownSurfacesRunElseTheOneThatGoes() {
        const QStringList statuses{"", "waiting", "running", "done"};
        ViewFacts appArea = facts(true), graphArea = facts(false), canvasAreas = facts(false, false, false, true);
        appArea.split = graphArea.split = canvasAreas.split = true;
        for (const bool graphRuns : {false, true})
            for (const QString &status : statuses) {
                QVERIFY(cancelIsTheApps(facts(true), graphRuns, status));
                QVERIFY(cancelIsTheApps(appArea, graphRuns, status));
                for (const ViewFacts &graph : {facts(false), graphArea, canvasAreas})
                    QVERIFY(!cancelIsTheApps(graph, graphRuns, status));
            }
        const ViewFacts noApp = facts(false, true);
        for (const QString &status : statuses) {
            QVERIFY(!cancelIsTheApps(noApp, true, status)); // the graph's goes
            QCOMPARE(cancelIsTheApps(noApp, false, status), status == "running");
        }
    }
    void namesRoundTrip() {
        for (const View view : {View::App, View::Graph})
            QCOMPARE(viewOfName(viewName(view)), view);
        QCOMPARE(viewName(View::None), QString());
        QCOMPARE(viewOfName("x"), View::None);
    }
};

QTEST_GUILESS_MAIN(TestWindowView)
#include "test_window_view.moc"
