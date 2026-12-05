// A Frame's switch and resize marks in the real window (Main.qml, offscreen; spec 5.1).
//
// FUGUE_SHOT_DIR=<folder> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>] [FUGUE_SHOT_RTL=1] takes the pictures (skipped otherwise).

#include <QQuickStyle>
#include <QtTest>

#include "canvas_app.h"

using namespace fugue;
using canvas_test::App;
using canvas_test::item;
using canvas_test::load;
using canvas_test::Look;

namespace {

// Four Frames: one that cannot be switched off without starving Pad, one on, one off and one with a node in each state; a
// control panel with their switches.
const char *board = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {}},
    "pad": {"type": "fugue/pad", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}},
    "one": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "pad.image"}}},
    "two": {"type": "fugue/invert", "version": "1.0.0", "mode": "bypass", "inputs": {"image": {"from": "one.image"}}},
    "three": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "two.image"}}},
    "four": {"type": "fugue/invert", "version": "1.0.0", "mode": "bypass", "inputs": {"image": {"from": "three.image"}}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "four.image"}}}
  }},
  "layout": {"nodes": {"load": {"pos": [30, 60]}, "pad": {"pos": [350, 60]}, "one": {"pos": [670, 60]}, "two": {"pos": [30, 480]},
                       "three": {"pos": [350, 480]}, "four": {"pos": [640, 480]}, "show": {"pos": [970, 60]}},
             "frames": [{"id": "f1", "title": "Source", "rect": [0, 0, 300, 360], "nodes": ["load"]},
                        {"id": "f2", "title": "Polish", "rect": [640, 0, 300, 360], "color": "blue", "nodes": ["one"]},
                        {"id": "f3", "title": "Upscale", "rect": [0, 420, 300, 260], "color": "green", "nodes": ["two"], "bypassed": ["two"]},
                        {"id": "f4", "title": "Details", "rect": [320, 420, 620, 260], "color": "orange", "nodes": ["three", "four"]}],
             "panels": [{"id": "p1", "title": "Stages", "pos": [970, 420], "sections": [{"items": [
                           {"frame": "f1"}, {"frame": "f2"}, {"frame": "f3"}, {"frame": "f4"}]}]}],
             "view": {"center": [610, 340], "zoom": 1}}
})";

QQuickItem *find(App &app, const QString &name) { return item(app.window->contentItem(), name); }
QPoint center(QQuickItem *of) { return of->mapToScene(QPointF(of->width() / 2, of->height() / 2)).toPoint(); }
QString state(App &app, const QString &frame) { return app.model.frameSwitch(frame).value("state").toString(); }

// A window that holds the whole board, in its middle.
void showAll(App &app) {
    app.window->resize(1500, 1000);
    QTest::qWait(300);
    const QPoint middle = app.at(app.canvas->width() / 2, app.canvas->height() / 2), now = app.screen(620, 340);
    QMetaObject::invokeMethod(app.canvas, "panBy", Q_ARG(QVariant, middle.x() - now.x()), Q_ARG(QVariant, middle.y() - now.y()));
}

} // namespace

class TestFrameSwitchWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // A Frame under the pointer shows the node's resize marks, the aimed ones brighter, and not while the pointer is on a node.
    void aHoveredFrameShowsItsResizeMarks() {
        App app(load(board));
        QVERIFY(app.open());
        const auto mark = [&](const char *corner) {
            return item(app.window->contentItem(), QStringLiteral("frameResizeMark-f2-") + corner);
        };
        const auto lit = [&](const char *corner) {
            return mark(corner) && mark(corner)->property("aimed").toBool();
        };
        const QRectF frame(640, 0, 300, 360);
        const auto at = [&](qreal x, qreal y) { QTest::mouseMove(app.window, app.screen(x, y)); };
        at(frame.center().x(), frame.bottom() - 60);
        QTRY_VERIFY(mark("se") && mark("nw"));
        QVERIFY(!lit("se") && !lit("nw"));
        at(frame.right() - 2, frame.bottom() - 2);
        QTRY_VERIFY(lit("se"));
        QVERIFY(!lit("ne") && !lit("sw"));
        at(frame.center().x(), frame.bottom() - 1);
        QTRY_VERIFY(lit("sw") && lit("se"));
        QVERIFY(!lit("nw"));
        // While it is dragged the marks stay.
        const QPoint from = app.screen(frame.center().x(), frame.bottom() - 1);
        QTest::mousePress(app.window, Qt::LeftButton, {}, from);
        QTest::mouseMove(app.window, from + QPoint(0, 40));
        QTRY_VERIFY(lit("se"));
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, from + QPoint(0, 40));
        const QPointF node = app.model.nodeRect("one").center();
        at(node.x(), node.y());
        QTRY_VERIFY(!mark("se"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The switch on the title and the one in the panel are the same switch; the keys and the menu reach it too.
    void theSwitchWorksOnTheFrameInThePanelAndByKeys() {
        App app(load(board));
        QVERIFY(app.open());
        showAll(app);
        QQuickItem *head = nullptr;
        QTRY_VERIFY((head = find(app, "frameSwitch-f2")) != nullptr);
        QQuickItem *panelled = nullptr;
        QTRY_VERIFY((panelled = item(find(app, "controlPanelItem-frame-f2"), "controlPanelFrameSwitch")) != nullptr);
        QTRY_VERIFY(find(app, "frameSwitchWarning-f1")->isVisible());
        QVERIFY(!find(app, "frameSwitchWarning-f2")->isVisible());
        QTRY_VERIFY(item(find(app, "controlPanelItem-frame-f1"), "controlPanelFrameWarning")->isVisible());
        QTRY_VERIFY(find(app, "frameSwitch-f4")->property("mixed").toBool());
        const QRectF frame = QRectF(640, 0, 300, 360);

        // A press on it switches and does not move the Frame.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(head));
        QTRY_COMPARE(state(app, "f2"), QString("off"));
        QCOMPARE(app.model.frames().value(1).toMap().value("x").toReal(), frame.x());
        QTRY_VERIFY(!head->property("checked").toBool() && !panelled->property("checked").toBool());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(panelled));
        QTRY_COMPARE(state(app, "f2"), QString("on"));
        QTRY_VERIFY(head->property("checked").toBool() && panelled->property("checked").toBool());
        app.model.undo();
        QTRY_VERIFY(!panelled->property("checked").toBool());
        app.model.renameFrame("f2", "Sharpen");
        QTRY_VERIFY(item(find(app, "controlPanelItem-frame-f2"), "controlPanelItemLabel")->property("text").toString().startsWith("Sharpen"));

        // The keys: the Frame of the selected node.
        app.model.select({"one"}, "replace");
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_B, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(state(app, "f2"), QString("on"));
        // The Frame's menu offers it, and Add to panel.
        app.model.selectNone();
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(frame.x() + 60, frame.y() + 14));
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = find(app, "menuItem-frame.switch")) != nullptr);
        QVERIFY(find(app, "subMenu-Add to panel"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(row));
        QTRY_COMPARE(state(app, "f2"), QString("off"));
        // In the panel by the keys: F6 in, Tab to Polish's switch, Space.
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F6);
        for (int i = 0; i < 12 && !(app.window->activeFocusItem()->objectName() == "controlPanelStop"
                                    && app.window->activeFocusItem()->mapToItem(find(app, "controlPanelItem-frame-f2"), QPointF()).y() > -1); ++i)
            app.key(Qt::Key_Tab);
        app.key(Qt::Key_Space);
        QTRY_COMPARE(state(app, "f2"), QString("on"));
        app.key(Qt::Key_Left);
        QTRY_COMPARE(state(app, "f2"), QString("off"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR: every state of the switch, the panel's items, and a Frame's resize marks beside a node's.
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        App app(load(board), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12, "compact"});
        QVERIFY(app.open());
        showAll(app);
        app.canvas->setProperty("selectionToolbarShown", false);
        QTest::qWait(200);
        QTest::mouseMove(app.window, app.screen(-40, -40));
        QTest::qWait(200);
        QVERIFY(test_support::grab(app.window).save(out + "/frames-" + tag + ".png"));
        // The warning's words, and the Frame's menu.
        if (QQuickItem *sign = find(app, "frameSwitchWarning-f1")) {
            QTest::mouseMove(app.window, center(sign));
            QTest::qWait(1200);
            QVERIFY(test_support::grab(app.window).save(out + "/warning-" + tag + ".png"));
            QTest::mouseMove(app.window, app.screen(-40, -40));
            QTest::qWait(300);
        }
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(700, 16));
        QTest::qWait(300);
        if (QQuickItem *sub = find(app, "subMenu-Add to panel"))
            QTest::mouseClick(app.window, Qt::LeftButton, {}, center(sub));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/menu-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F6);
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/panel-keys-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        // A node selected shows its marks; the pointer on a Frame's bottom right corner, its own.
        app.model.select({"three"}, "replace");
        QTest::mouseMove(app.window, app.screen(937, 677));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/resize-corner-" + tag + ".png"));
        QTest::mouseMove(app.window, app.screen(285, 560));
        QTest::mouseMove(app.window, app.screen(300, 560));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/resize-edge-" + tag + ".png"));
        QTest::mouseMove(app.window, app.screen(937, 3));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/resize-topright-" + tag + ".png"));
        QMetaObject::invokeMethod(app.canvas, "zoomAt", Q_ARG(QVariant, 500), Q_ARG(QVariant, 300), Q_ARG(QVariant, 0.4));
        QTest::mouseMove(app.window, app.screen(-80, -80));
        QTest::qWait(300);
        QTest::mouseMove(app.window, app.screen(150, 330));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/frames-far-" + tag + ".png"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

QTEST_MAIN(TestFrameSwitchWindow)
#include "test_frame_switch_window.moc"
