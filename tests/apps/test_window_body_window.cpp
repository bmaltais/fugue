// What the window's body is now (apps/window_view.h) and what that decides, in the real window (offscreen, QTest events only): the
// No app yet is a view over a tab, not a dialog, so the keys, the run, the paste, a panel's row, a dropped file, the app
// builder and the bar must all read the body that is shown, never the one under it; the Apps window is a dialog over any body and
// leaves it as it was. One window for the whole file: each case starts on a tab of its own, in one area, with the Apps window shut (`start`). The rules with no window are test_window_view and test_side_panels.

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

    // B1: Escape closes the Apps window and is never the run's; on No app yet it is the way back; on the graph it cancels, as always.
    void escapeOnTheAppsWindowClosesItAndNeverCancelsTheRun() {
        start(plainJson());
        int cancelled = 0;
        app().commands.setHandler("run.cancel", [&cancelled] { ++cancelled; });
        app().commands.setContextActive("run", true);
        press("sideTab-apps");
        QTRY_VERIFY(find("appShelfView"));
        QTRY_VERIFY(find("appsSearch")->hasActiveFocus());
        app().key(Qt::Key_Escape);
        QTRY_VERIFY(!find("appShelfView"));
        QVERIFY(app().canvas->isVisible()); // the blank graph, as it was
        QCOMPARE(cancelled, 0);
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

    // B2: the graph's keys, the run and the paste do nothing to the graph No app yet covers.
    void theGraphsKeysActOnNothingUnderNoAppYet() {
        start(plainJson());
        QCOMPARE(app().model.widgets()->setText("encode", "prompt", "new words"), QString()); // a step Ctrl+Z would take back
        app().model.select({"encode"});
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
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

    // B3: a file dropped on the App page that its form cannot take is the window's: a picture brings the graph, a workflow opens as itself.
    void aDroppedPictureBringsTheGraphAndADroppedWorkflowOpensAsItself() {
        QTemporaryDir files;
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(files.path() + "/a.png"));
        QFile flow(files.path() + "/app.fugue");
        QVERIFY(flow.open(QIODevice::WriteOnly));
        flow.write(appJson);
        flow.close();
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        const int before = nodes();
        drop({files.path() + "/a.png"}, centerOf(find("appPage")));
        QTRY_COMPARE(nodes(), before + 1);
        QTRY_VERIFY(app().canvas->isVisible());
        press("sideTab-app");
        QTRY_VERIFY(find("appPage"));
        const QString shown = app().workflows.tabs().at(app().workflows.current()).toMap().value("id").toString();
        drop({files.path() + "/app.fugue"}, centerOf(find("appPage")));
        QTRY_VERIFY(find("appPage")); // the file's own view, in a tab of its own
        QVERIFY(app().workflows.tabs().at(app().workflows.current()).toMap().value("id").toString() != shown);
    }

    // B4: the builder and its pick leave No app yet first.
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
