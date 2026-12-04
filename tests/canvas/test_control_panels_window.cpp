// Control panels in the real window (Main.qml, offscreen; spec 4.5.2): a control in a panel sets the node's own value, the panel
// takes its presses and wheel, is dragged by its header, and is made and filled from the menus, with the pointer and by the keys.
//
// FUGUE_SHOT_DIR=<folder> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>] [FUGUE_SHOT_RTL=1] takes the pictures (skipped otherwise).

#include <QJsonArray>
#include <QJsonObject>
#include <QQuickStyle>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"

using namespace canvas_test;
using namespace fugue;

namespace {

// Math has spins and a choice, Flip a toggle, Prompt a multiline text; Total's `a` is linked. The panel lies right of the nodes,
// but its first column's foot is over Under, so a press there has a node beneath it.
const char *board = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "math": {"type": "fugue/number-math", "version": "1.0.0", "inputs": {"a": 4}},
    "flip": {"type": "fugue/not", "version": "1.0.0", "inputs": {"value": false}},
    "total": {"type": "fugue/number-math", "version": "1.0.0", "inputs": {"a": {"from": "math.value"}}},
    "under": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "under the panel"}},
    "spare": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "soon gone"}}
  }},
  "layout": {"nodes": {"math": {"pos": [0, 0], "title": "Math"}, "flip": {"pos": [0, 220], "title": "Flip"},
                       "total": {"pos": [0, 360], "title": "Total"}, "under": {"pos": [360, 60], "title": "Under"},
                       "spare": {"pos": [0, 560], "title": "Spare"}},
             "panels": [{"id": "p1", "title": "Controls", "pos": [340, 0], "sections": [{"items": [
                           {"node": "math", "type": "fugue/number-math", "input": "a"},
                           {"node": "flip", "type": "fugue/not", "input": "value"}]}]}],
             "view": {"center": [380, 240], "zoom": 1}}
})";

QQuickItem *panelItem(App &app, const QString &id = "p1") { return item(app.window->contentItem(), "controlPanel-" + id); }
QQuickItem *entry(App &app, const QString &node, const QString &input) {
    return item(panelItem(app), "controlPanelItem-" + node + "-" + input);
}
QPoint middle(QQuickItem *of) { return of->mapToScene(QPointF(of->width() / 2, of->height() / 2)).toPoint(); }
QVariant value(App &app, const QString &node, const QString &input) {
    return app.model.inputPort(node, input).value("literal");
}
void click(App &app, QPoint at, Qt::MouseButton button = Qt::LeftButton) { QTest::mouseClick(app.window, button, {}, at); }
QVariantMap panel(App &app, int at = 0) { return app.model.panels().value(at).toMap(); }
QQuickItem *menuRow(App &app, const QString &name) { return item(app.window->contentItem(), name); }
// The texts of the rows of the open context menu, top level only.
QStringList menuTexts(App &app) {
    QObject *menu = app.window->findChild<QObject *>("contextMenuPopup");
    QStringList texts;
    for (int i = 0; menu && i < menu->property("count").toInt(); ++i) {
        QQuickItem *row = nullptr;
        QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, i));
        if (row && row->property("text").isValid())
            texts << row->property("text").toString();
    }
    return texts;
}

} // namespace

class TestControlPanelsWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void aControlInThePanelSetsTheNodesValue() {
        App app(load(board));
        QVERIFY(app.open());
        QQuickItem *flip = entry(app, "flip", "value");
        QVERIFY(flip);
        click(app, middle(item(flip, "controlPanelWidget")));
        QCOMPARE(value(app, "flip", "value").toBool(), true);

        // Typed into: the node has it, and the panel's widget shows it.
        QQuickItem *a = item(entry(app, "math", "a"), "controlPanelWidget");
        QVERIFY(a);
        click(app, middle(a));
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = item(a, "widgetInput")) != nullptr);
        field->setProperty("text", QString());
        QTest::keyClick(app.window, Qt::Key_9);
        QTest::keyClick(app.window, Qt::Key_Return);
        QCOMPARE(value(app, "math", "a").toDouble(), 9.0);
        QTRY_COMPARE(item(a, "widgetValue")->property("text").toString(), QString("9"));

        // A value set elsewhere (an undo) reaches the panel.
        app.model.undo();
        QTRY_COMPARE(item(a, "widgetValue")->property("text").toString(), QString("4"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void pressesAndTheWheelStayOnThePanel() {
        App app(load(board));
        QVERIFY(app.open());
        QQuickItem *box = panelItem(app);
        QVERIFY(box);
        // The foot of the panel, over the node Under: nothing of the panel's is there but its ground.
        const QPoint foot = box->mapToScene(QPointF(box->width() / 2, box->height() - 6)).toPoint();
        QVERIFY2(!app.model.nodeAt((foot.x() - app.screen(0, 0).x()) / app.zoom(), (foot.y() - app.screen(0, 0).y()) / app.zoom()).isEmpty(),
                 "the fixture has a node under the panel's foot");
        // The nodes under it raised (selected last, so in front of the others): the panel stays over them.
        app.model.select({"math"});
        app.model.select({"under"});
        app.model.select({"flip"});
        app.model.select({"under"});
        app.model.selectNone();
        const QPointF pan = app.pan();
        const qreal zoom = app.zoom();
        click(app, foot);
        QVERIFY(app.model.selectedIds().isEmpty());
        QVERIFY(!app.window->activeFocusItem()->inherits("QQuickTextEdit")); // the text under it was not opened
        app.drag(Qt::LeftButton, foot, foot + QPoint(0, 120));
        app.drag(Qt::MiddleButton, foot, foot + QPoint(60, 60));
        QCOMPARE(app.pan(), pan);
        QVERIFY(app.model.selectedIds().isEmpty());
        QWheelEvent wheel(foot, app.window->mapToGlobal(foot), {}, QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(app.window, &wheel);
        QCOMPARE(app.zoom(), zoom);
        QCOMPARE(app.pan(), pan);
        QVERIFY(app.canvas->property("hoveredNode").toString().isEmpty());

        // A wire let go on the panel goes nowhere, though an input lies under it.
        const int links = app.model.links()->rowCount();
        const QRectF math = app.model.nodeRect("math");
        const QPointF out(math.right(), math.top() + app.model.headerHeight() + app.model.rowHeight() / 2);
        const QPoint from = app.screen(out.x(), out.y());
        QCOMPARE(app.model.portAt(out.x(), out.y(), 8).value("node").toString(), QString("math"));
        app.drag(Qt::LeftButton, from, foot);
        QCOMPARE(app.model.links()->rowCount(), links);
        QVERIFY(!app.model.linkDrag().contains("node"));
        QVERIFY(!item(app.window->contentItem(), "searchField") || !item(app.window->contentItem(), "searchField")->isVisible());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theHeaderDragsThePanelInOneStep() {
        App app(load(board));
        QVERIFY(app.open());
        QQuickItem *box = panelItem(app);
        QQuickItem *widget = item(entry(app, "flip", "value"), "controlPanelWidget");
        const int steps = app.model.undoStack()->count();
        const QPoint title = box->mapToScene(QPointF(60, 12)).toPoint();
        app.drag(Qt::LeftButton, title, title + QPoint(80, 40));
        QCOMPARE(panel(app).value("x").toInt(), 420);
        QCOMPARE(panel(app).value("y").toInt(), 40);
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QCOMPARE(box->x(), 420.0);
        // The same widget goes along: a move remakes nothing.
        QCOMPARE(item(entry(app, "flip", "value"), "controlPanelWidget"), widget);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void rightClickOnAnInputAddsItToAPanel() {
        App app(load(board));
        QVERIFY(app.open());
        const QRectF row = app.model.inputRowRect("total", "b");
        click(app, app.screen(row.center().x(), row.center().y()), Qt::RightButton);
        QTRY_VERIFY(menuTexts(app).contains("Add to panel"));
        QCOMPARE(menuTexts(app).first(), QString("Add to panel"));
        // Open the submenu and take "Controls".
        QQuickItem *sub = nullptr;
        QTRY_VERIFY((sub = menuRow(app, "subMenu-Add to panel")) != nullptr);
        click(app, middle(sub));
        QQuickItem *target = nullptr;
        QTRY_VERIFY((target = menuRow(app, "menuItem-control-panel.add-input")) != nullptr && target->property("text").toString() == "Controls");
        click(app, middle(target));
        QTRY_COMPARE(panel(app).value("sections").toList().first().toMap().value("items").toList().size(), 3);
        QTRY_VERIFY(entry(app, "total", "b"));
        // A linked input is shown, read only.
        QVERIFY(app.model.addPanelItem("p1", 0, "total", "a"));
        QQuickItem *linked = nullptr;
        QTRY_VERIFY((linked = entry(app, "total", "a")) != nullptr && item(linked, "widgetValue") != nullptr);
        QVERIFY(item(linked, "widgetValue")->property("text").toString().startsWith("Math"));
        QVERIFY(!item(linked, "controlPanelStop")->isEnabled());
    }

    void theKeysWalkThePanelSetValuesAndRemove() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        app.model.select({"under"}, "replace");
        app.key(Qt::Key_F6);
        QQuickItem *stop = item(entry(app, "math", "a"), "controlPanelStop");
        QTRY_COMPARE(app.window->activeFocusItem(), stop);
        app.key(Qt::Key_Up);
        QCOMPARE(value(app, "math", "a").toDouble(), 5.0);
        // Enter types into it, and Enter again gives the keys back to the control, not the canvas.
        app.key(Qt::Key_Return);
        QTRY_VERIFY(item(entry(app, "math", "a"), "widgetInput"));
        app.key(Qt::Key_7);
        app.key(Qt::Key_Return);
        QCOMPARE(value(app, "math", "a").toDouble(), 7.0);
        QTRY_COMPARE(app.window->activeFocusItem(), stop);
        // On past the item's buttons to the switch, and Space flips it.
        QQuickItem *flip = item(entry(app, "flip", "value"), "controlPanelStop");
        app.key(Qt::Key_Tab);
        QCOMPARE(app.window->activeFocusItem(), flip);
        app.key(Qt::Key_Space);
        QCOMPARE(value(app, "flip", "value").toBool(), true);
        app.key(Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(app.window->activeFocusItem(), stop);
        // Delete takes the item off the panel, never the selected node.
        app.key(Qt::Key_Delete);
        QTRY_VERIFY(!entry(app, "math", "a"));
        QCOMPARE(app.model.selectedIds(), QStringList{"under"});
        QVERIFY(app.model.nodeRect("under").isValid());
        // The Menu key opens the panel's menu; Escape closes it, and the next Escape goes back to the canvas.
        QTRY_VERIFY(app.window->activeFocusItem() && app.window->activeFocusItem()->objectName() != "canvas");
        app.key(Qt::Key_Menu);
        QTRY_VERIFY(menuTexts(app).contains("Rename panel…"));
        QVERIFY(menuTexts(app).contains("Delete panel"));
        QVERIFY(!menuTexts(app).contains("Delete section")); // the last section stays
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(menuTexts(app).isEmpty() || !app.window->findChild<QObject *>("contextMenuPopup")->property("visible").toBool());
        app.key(Qt::Key_Escape);
        QTRY_COMPARE(app.window->activeFocusItem(), app.canvas);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theCanvasMenuAddsAPanelAndItsHeaderRenamesIt() {
        App app(load(board));
        QVERIFY(app.open());
        const QPoint empty = app.screen(700, 100);
        click(app, empty, Qt::RightButton);
        QQuickItem *add = nullptr;
        QTRY_VERIFY((add = menuRow(app, "menuItem-control-panel.add")) != nullptr);
        click(app, middle(add));
        QTRY_COMPARE(app.model.panels().size(), 2);
        QCOMPARE(panel(app, 1).value("x").toInt(), 700);
        QQuickItem *made = nullptr;
        QTRY_VERIFY((made = panelItem(app, panel(app, 1).value("id").toString())) != nullptr);
        QVERIFY(item(made, "controlPanelEmpty")->isVisible());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, made->mapToScene(QPointF(60, 12)).toPoint());
        QTRY_VERIFY(item(made, "titleEditor"));
        for (const char c : QByteArray("Knobs"))
            QTest::keyClick(app.window, c);
        app.key(Qt::Key_Return);
        QCOMPARE(panel(app, 1).value("title").toString(), QString("Knobs"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR: a panel with every kind of item, at rest, with the keys on a control, its menus, and zoomed out.
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        App app(load(board), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12, "compact"});
        QVERIFY(app.open());
        app.window->resize(1280, 820);
        app.model.renamePanelSection("p1", 0, "Numbers");
        const int second = app.model.addPanelSection("p1", "Words and results");
        QVERIFY(app.model.addPanelItem("p1", 0, "math", "operation"));
        QVERIFY(app.model.addPanelItem("p1", 0, "total", "a"));
        QVERIFY(app.model.addPanelItem("p1", second, "under", "text"));
        QVERIFY(app.model.addPanelItem("p1", second, "math", ""));
        QVERIFY(app.model.addPanelItem("p1", second, "spare", "text"));
        app.model.select({"spare"}, "replace");
        app.model.deleteSelection(); // a broken item: its node is gone
        const QString plain = app.model.addPanel(340, 420);
        app.canvas->setProperty("frontPanel", plain);
        app.model.requestFit();
        app.canvas->setProperty("selectionToolbarShown", false);
        app.model.selectNone();
        QTest::qWait(400);
        QMetaObject::invokeMethod(app.canvas, "panBy", Q_ARG(QVariant, -120), Q_ARG(QVariant, 0));
        QTest::mouseMove(app.window, middle(entry(app, "math", "operation")));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-" + tag + ".png"));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F6);
        QTest::qWait(200);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-keys-" + tag + ".png"));
        app.key(Qt::Key_Menu);
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-menu-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        // A multiline value typed into, over the rows under it.
        click(app, middle(item(entry(app, "under", "text"), "controlPanelWidget")));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-typing-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        const QRectF row = app.model.inputRowRect("math", "b");
        click(app, app.screen(row.x() + 20, row.center().y()), Qt::RightButton);
        QQuickItem *sub = nullptr;
        if (QTest::qWaitFor([&] { return (sub = menuRow(app, "subMenu-Add to panel")) != nullptr; }, 2000))
            click(app, middle(sub));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-add-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        QMetaObject::invokeMethod(app.canvas, "zoomAt", Q_ARG(QVariant, 500), Q_ARG(QVariant, 300), Q_ARG(QVariant, 0.35));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-far-" + tag + ".png"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

QTEST_MAIN(TestControlPanelsWindow)
#include "test_control_panels_window.moc"
