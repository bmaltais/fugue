// What the window's body is now (apps/window_view.h) and what that decides, in the real window (offscreen, QTest events only): the
// library and No app yet are views over a tab, not dialogs, so the keys, the run, the paste, a panel's row, a dropped file, the app
// builder and the bar must all read the body that is shown, never the one under it. One window for the whole file: each case starts on
// a tab of its own, in one area, with the library shut (`start`). The rules with no window are test_window_view and test_side_panels.

#include <QAccessible>
#include <QClipboard>
#include <QMimeData>
#include <QSignalSpy>
#include <QtTest>

#include "../test_shard.h"
#include "window_body_window.h"

using namespace canvas_test;
using namespace fugue;
using namespace window_body;

class TestWindowBodyWindow : public Test {
    Q_OBJECT

private slots:
    void initTestCase() { openWindow(); }
    void cleanupTestCase() { shutWindow(); }

    // B1: Escape is the library's, not the run's it covers, wherever the keyboard is.
    void escapeInTheLibraryGoesBackAndNeverCancelsTheRunUnderIt() {
        startInLibrary(plainJson());
        int cancelled = 0;
        app().commands.setHandler("run.cancel", [&cancelled] { ++cancelled; });
        app().commands.setContextActive("run", true);
        app().key(Qt::Key_Escape); // the focus is the search field
        QTRY_VERIFY(!find("appsHome"));
        QCOMPARE(cancelled, 0);
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
        row("apps")->forceActiveFocus(Qt::TabFocusReason); // the focus is on the bar
        app().key(Qt::Key_Escape);
        QTRY_VERIFY(!find("appsHome"));
        QCOMPARE(cancelled, 0);
        // On No app yet it is the way back too; on the graph it cancels, as always.
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
        app().key(Qt::Key_Escape);
        QTRY_VERIFY(app().canvas->isVisible());
        QCOMPARE(cancelled, 0);
        app().canvas->forceActiveFocus();
        app().key(Qt::Key_Escape);
        QTRY_COMPARE(cancelled, 1);
        app().commands.setContextActive("run", false);
    }

    // B2: the graph's keys, the run and the paste do nothing to what a body covers.
    void theGraphsKeysActOnNothingUnderTheLibraryAndNoAppYet_data() {
        QTest::addColumn<bool>("library");
        QTest::newRow("library") << true;
        QTest::newRow("no app yet") << false;
    }
    void theGraphsKeysActOnNothingUnderTheLibraryAndNoAppYet() {
        QFETCH(bool, library);
        start(plainJson());
        QCOMPARE(app().model.widgets()->setText("encode", "prompt", "new words"), QString()); // a step Ctrl+Z would take back
        app().model.select({"encode"});
        press(library ? "sideTab-apps" : "sideTab-app");
        QTRY_VERIFY(find(library ? "appsHome" : "noAppView"));
        row("graph")->forceActiveFocus(Qt::TabFocusReason); // the keyboard is on no text field
        const QByteArray before = app().model.document().save();
        QGuiApplication::clipboard()->setText(QString::fromUtf8(plainJson()));
        for (const auto &[key, modifiers] : {std::pair{Qt::Key_Delete, Qt::KeyboardModifiers()}, {Qt::Key_Backspace, {}}, {Qt::Key_D, Qt::ControlModifier},
                                             {Qt::Key_V, Qt::ControlModifier}, {Qt::Key_P, {}}, {Qt::Key_M, Qt::ControlModifier},
                                             {Qt::Key_A, Qt::ControlModifier}, {Qt::Key_A, Qt::ShiftModifier}, {Qt::Key_Z, Qt::ControlModifier}}) {
            app().key(key, modifiers);
            QCOMPARE(app().model.document().save(), before);
        }
        QCOMPARE(app().model.selectedIds(), QStringList{"encode"}); // Ctrl+A selected nothing more
        QVERIFY(!app().model.search()->active());
        for (const char *id : {"edit.delete", "edit.select-all", "node.search", "run.start", "run.start-first", "run.to-here", "edit.paste"})
            QVERIFY2(!app().commands.isEnabled(id), id);
        // Run, by its key and its command: no run of the covered workflow.
        app().key(Qt::Key_Return, Qt::ControlModifier);
        app().key(Qt::Key_Return, Qt::ShiftModifier);
        QVERIFY(!app().commands.trigger("run.start"));
        QVERIFY(!rig().runs.busy());
        QVERIFY(rig().started.isEmpty());
        // Back on the graph they work.
        press("sideTab-graph");
        QTRY_VERIFY(app().canvas->isVisible());
        QVERIFY(app().commands.isEnabled("edit.delete"));
        QVERIFY(app().commands.isEnabled("run.start"));
        app().canvas->forceActiveFocus();
        app().key(Qt::Key_Delete);
        QTRY_COMPARE(nodes(), 1);
    }
    void runFromTheSearchFieldDoesNotRunTheAppUnderTheLibrary() {
        startInLibrary(appJson);
        QTRY_VERIFY(find("appsSearch") && find("appsSearch")->hasActiveFocus());
        app().key(Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(rig().started.isEmpty());
        QVERIFY(!rig().runs.busy());
        // ... nor pastes a picture into its form.
        auto *picture = new QMimeData;
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        picture->setImageData(image);
        QGuiApplication::clipboard()->setMimeData(picture);
        QVERIFY(!app().commands.isEnabled("edit.paste"));
        press("sideTab-app");
        QTRY_VERIFY(find("appPage"));
        app().key(Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(rig().started.size(), 1);
    }
    void noAppYetHasTheKeyboardAndTabReachesItsButton() {
        startOnNoApp();
        QTRY_VERIFY(find("noAppMake")->hasActiveFocus());
        QVERIFY(!find("noAppMake")->property("ring").toBool()); // a press brought it, so no ring
        row("graph")->forceActiveFocus(Qt::TabFocusReason);
        for (int i = 0; i < 12 && !find("noAppMake")->hasActiveFocus(); ++i)
            app().key(Qt::Key_Tab);
        QVERIFY(find("noAppMake")->hasActiveFocus());
        QVERIFY(!app().model.search()->active());
    }

    // B3: a panel beside the library, a file dropped on it, the lit Apps.
    void aNodeFromThePanelClosesTheLibraryAndIsAddedInTheGraph_data() {
        QTest::addColumn<QByteArray>("json");
        QTest::newRow("plain graph") << plainJson();
        QTest::newRow("app") << QByteArray(appJson);
    }
    void aNodeFromThePanelClosesTheLibraryAndIsAddedInTheGraph() {
        QFETCH(QByteArray, json);
        startInLibrary(json);
        press("sideTab-nodes");
        QTRY_VERIFY(find("nodeLibrary"));
        const int before = nodes();
        QVERIFY(QMetaObject::invokeMethod(find("nodeLibrary"), "nodeActivated", Q_ARG(QString, "fugue/save-image")));
        QTRY_COMPARE(nodes(), before + 1);
        QTRY_VERIFY(app().canvas->isVisible());
        QTRY_VERIFY(!find("appsHome"));
        QVERIFY(lit("graph"));
        // Dropped on the library, a node goes the same way; nothing is added out of sight.
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
        const QPoint at = centerOf(find("appsHome"));
        QVERIFY(QMetaObject::invokeMethod(find("nodeLibrary"), "nodeDropped", Q_ARG(QString, "fugue/save-image"), Q_ARG(double, at.x()), Q_ARG(double, at.y())));
        QTRY_COMPARE(nodes(), before + 2);
        QTRY_VERIFY(app().canvas->isVisible());
    }
    void aDroppedPictureBringsTheGraphAndADroppedWorkflowOpensAsItself() {
        QTemporaryDir files;
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(files.path() + "/a.png"));
        QFile flow(files.path() + "/app.fugue");
        QVERIFY(flow.open(QIODevice::WriteOnly));
        flow.write(appJson);
        flow.close();
        startInLibrary(appJson);
        const int before = nodes();
        drop({files.path() + "/a.png"}, centerOf(find("appsHome")));
        QTRY_COMPARE(nodes(), before + 1);
        QTRY_VERIFY(app().canvas->isVisible());
        QTRY_VERIFY(!find("appsHome"));
        press("sideTab-app");
        QTRY_VERIFY(find("appPage"));
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
        const QString covered = app().workflows.tabs().at(app().workflows.current()).toMap().value("id").toString();
        drop({files.path() + "/app.fugue"}, centerOf(find("appsHome")));
        QTRY_VERIFY(find("appPage")); // the file's own view, in a tab of its own
        QTRY_VERIFY(!find("appsHome"));
        QVERIFY(app().workflows.tabs().at(app().workflows.current()).toMap().value("id").toString() != covered);
    }
    void theLitAppsOnAnEmptyTabDoesNothing() {
        start(plainJson());
        app().workflows.newWorkflow();
        QTRY_VERIFY(find("appsHome"));
        press("sideTab-apps"); // lit already
        press("sideTab-graph"); // Start blank
        QTRY_VERIFY(app().canvas->isVisible());
        QTRY_VERIFY(!find("appsHome"));
        QVERIFY(!app().model.addNode("fugue/save-image", 60, 80).isEmpty());
        QTRY_VERIFY(!find("appsHome"));
    }

    // B4: the builder and its pick, Apply, and Show node leave the library and No app yet first.
    void makeAnAppOnNoAppYetPicksOnTheGraph() {
        startOnNoApp();
        press("noAppMake");
        QObject *dialog = app().window->findChild<QObject *>("appBuilderDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        QTRY_VERIFY(!find("noAppView"));
        app().model.appBuilder()->exposeInput("encode", "prompt");
        QQuickItem *pick = nullptr;
        QTRY_VERIFY((pick = app().window->contentItem()->window()->findChild<QQuickItem *>("builderPick")));
        QVERIFY(QMetaObject::invokeMethod(pick, "tapped"));
        QTRY_VERIFY(app().model.appBuilder()->picking());
        QTRY_VERIFY(app().canvas->isVisible());
        QTRY_VERIFY(find("appPickLayer"));
        app().model.appBuilder()->finishPicking();
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(app().model.appBuilder()->addOutput("save"));
        app().model.appBuilder()->setTitle("Made");
        QVERIFY(app().model.appBuilder()->apply(true));
        QTRY_VERIFY(find("appPage"));
        QVERIFY(lit("app"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
    }
    void theBuilderFromTheLibraryLeavesItAndApplyAndOpenShowsTheApp() {
        startInLibrary(plainJson());
        app().key(Qt::Key_M, Qt::ControlModifier | Qt::AltModifier);
        QObject *dialog = app().window->findChild<QObject *>("appBuilderDialog");
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(!find("appsHome"));
        QTRY_VERIFY(app().canvas->isVisible());
        app().model.appBuilder()->exposeInput("encode", "prompt");
        QVERIFY(app().model.appBuilder()->addOutput("save"));
        app().model.appBuilder()->setTitle("Made");
        rig().shelf.openLibrary(); // however it came back: what was applied is shown
        QVERIFY(app().model.appBuilder()->apply(true));
        QTRY_VERIFY(find("appPage"));
        QTRY_VERIFY(!find("appsHome"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
    }
    void showNodeLeavesTheLibrary() {
        startInLibrary(appJson);
        emit rig().view.needs()->showNodeRequested("encode");
        QTRY_VERIFY(app().canvas->isVisible());
        QTRY_VERIFY(!find("appsHome"));
        QCOMPARE(app().model.selectedIds(), QStringList{"encode"});
    }

    // B5 and B6: a split window.
    void theBarFollowsASplitAndItsResultsAreThere() {
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        QVERIFY(row("results"));
        QVERIFY(!row("nodes"));
        QSignalSpy commandsChanged(&app().commands, &CommandRegistry::changed);
        QVERIFY(app().workspace.splitArea(app().workspace.active(), "row") > 0);
        QTRY_VERIFY(find("areaHost"));
        QVERIFY(!commandsChanged.isEmpty());
        QTRY_VERIFY(row("nodes")); // the panels are back
        app().key(Qt::Key_N);
        QTRY_VERIFY(find("nodeLibrary"));
        app().sidePanels.setTab({});
        // The active area shows the App: Results is beside the panels and opens the app's own.
        QVERIFY(app().workspace.showView(app().workspace.active(), "app"));
        QTRY_VERIFY(find("appPage"));
        QTRY_VERIFY(lit("app"));
        QTRY_VERIFY(row("results"));
        QVERIFY(row("nodes"));
        QVERIFY(app().commands.isEnabled("app.results"));
        QTRY_COMPARE(app().window->findChildren<QQuickItem *>("appPage").size(), 1); // the one-area page is gone
        press("sideTab-results");
        QTRY_VERIFY(results("opened"));
        QMetaObject::invokeMethod(results("opened"), "close");
        QTRY_VERIFY(!results("visible"));
        // With no bar (focus mode) the key has it.
        app().commands.run("view.focus-mode");
        QTRY_VERIFY(!find("sideTabStrip"));
        app().key(Qt::Key_R, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(results("opened"));
        QMetaObject::invokeMethod(results("opened"), "close");
        QTRY_VERIFY(!results("visible"));
        app().commands.run("view.focus-mode");
        // One area again: the App page, its tools, its Results.
        app().commands.run("view.reset-layout");
        QTRY_VERIFY(!find("areaHost"));
        QTRY_VERIFY(row("graph"));
        press("sideTab-app");
        QTRY_VERIFY(find("appPage"));
        QTRY_VERIFY(!row("nodes"));
    }
    void theLibraryClosesWhenTheWindowIsSplit() {
        startInLibrary(plainJson());
        split();
        QTRY_VERIFY(!find("appsHome"));
        QVERIFY(lit("graph"));
        app().commands.run("view.reset-layout");
        QTRY_VERIFY(!find("areaHost"));
        QTRY_VERIFY(!find("appsHome")); // and stays closed
        QVERIFY(app().canvas->isVisible());
    }
    void thePanelsKeysNeverOpenNothing() {
        startOnNoApp();
        row("graph")->forceActiveFocus(Qt::TabFocusReason);
        for (const Qt::Key key : {Qt::Key_N, Qt::Key_M, Qt::Key_W})
            app().key(key);
        QCOMPARE(app().sidePanels.tab(), QString());
        QVERIFY(!app().commands.isEnabled("panel.nodes"));
        press("sideTab-graph");
        QTRY_VERIFY(app().commands.isEnabled("panel.nodes"));
        app().canvas->forceActiveFocus();
        app().key(Qt::Key_N);
        QTRY_VERIFY(find("nodeLibrary"));
    }

    // In a split, This app and Ctrl+Alt+A on a plain graph show the App's area, which says there is none yet; no builder opens.
    void inASplitThisAppOnAPlainGraphSwitchesAndNeverOpensTheBuilder() {
        start(plainJson());
        split();
        QObject *dialog = app().window->findChild<QObject *>("appBuilderDialog");
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
        QVERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(lit("app"));
        app().key(Qt::Key_A, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(lit("graph"));
        app().key(Qt::Key_A, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(lit("app"));
        QVERIFY(!dialog->property("visible").toBool());
        QVERIFY(!app().model.appBuilder()->isOpen());
        app().commands.run("view.reset-layout");
    }

    // Undo takes the block out and redo brings it back: the bar and the first press follow at once.
    void undoAndRedoOfTheAppBlockAreFollowed() {
        start(plainJson());
        AppBuilder *builder = app().model.appBuilder();
        QVERIFY(builder->begin("Made"));
        builder->exposeInput("encode", "prompt");
        QVERIFY(builder->addOutput("save"));
        QVERIFY(builder->apply(false)); // stays on the graph
        QVERIFY(rig().view.isApp());
        QVERIFY(lit("graph"));
        app().model.undo();
        QVERIFY(!rig().view.isApp());
        QVERIFY(row("app")->property("dim").toBool());
        app().model.redo();
        QVERIFY(rig().view.isApp());
        press("sideTab-app"); // the first press
        QTRY_VERIFY(find("appPage"));
        row("graph")->forceActiveFocus(Qt::TabFocusReason); // the keyboard is on no text field
        app().key(Qt::Key_Z, Qt::ControlModifier); // on the App page: no app now, so the graph
        QTRY_VERIFY(app().canvas->isVisible());
        QVERIFY(lit("graph"));
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
        QVERIFY(!row("app")->property("dim").toBool()); // lit wins
        app().key(Qt::Key_Y, Qt::ControlModifier); // the app is there: This app is what is shown
        QTRY_VERIFY(find("appPage"));
        QVERIFY(lit("app"));
    }

    // The tab a person asks for is shown, also when it is the one the library covers.
    void askingForTheOpenTabClosesTheLibraryAndClosingAnotherDoesNot() {
        QTemporaryDir files;
        QFile flow(files.path() + "/mine.fugue");
        QVERIFY(flow.open(QIODevice::WriteOnly));
        flow.write(plainJson());
        flow.close();
        start(plainJson());
        QVERIFY(app().workflows.openPath(flow.fileName()));
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
        QVERIFY(app().workflows.openPath(flow.fileName())); // its file again
        QTRY_VERIFY(!find("appsHome"));
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
        app().workflows.setProperty("current", app().workflows.current()); // its tab, or its row in Workflows
        QTRY_VERIFY(!find("appsHome"));
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
        app().workflows.closeTab(0); // another tab, before this one
        QVERIFY(find("appsHome"));
    }

    void anEmptyTabsThisAppSaysWhyAndIsOff() {
        start(plainJson());
        app().workflows.newWorkflow();
        QTRY_VERIFY(rig().shelf.landing());
        QTRY_VERIFY(!row("app")->isEnabled());
        QCOMPARE(row("app")->property("tip").toString(), QString("This app: nothing to make one of yet. Build or open a workflow first (Ctrl+Alt+A)"));
        QVERIFY(QAccessible::queryAccessibleInterface(row("app"))->state().disabled);
        QVERIFY(!QAccessible::queryAccessibleInterface(row("graph"))->state().disabled);
        QVERIFY(!app().commands.isEnabled("view.show-app"));
        press("sideTab-app");
        QVERIFY(!rig().view.noApp());
    }
};

FUGUE_TEST_MAIN(TestWindowBodyWindow, QGuiApplication)
#include "test_window_body_window.moc"
