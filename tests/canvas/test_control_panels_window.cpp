// Control panels in the real window (Main.qml, offscreen; spec 4.5.2): a control in a panel sets the node's own value, the panel
// takes its presses and wheel, is dragged by its header, and is made and filled from the menus, with the pointer and by the keys.
//
// FUGUE_SHOT_DIR=<folder> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>] [FUGUE_SHOT_RTL=1] takes the pictures (skipped otherwise).

#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QQuickStyle>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"
#include "menu/layout_colors.h"
#include "menu/menu_commands.h"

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

// Two Previews and a number, and a panel that already shows the results of the Previews. The runs' part is played by
// setRunState, the call CanvasRuns makes.
const char *results = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {}},
    "said": {"type": "fugue/preview", "version": "1.0.0", "inputs": {}},
    "size": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 768}}
  }},
  "layout": {"nodes": {"show": {"pos": [0, 0], "title": "Picture"}, "said": {"pos": [0, 420], "title": "Answer"},
                       "size": {"pos": [260, 420], "title": "Size"}},
             "panels": [{"id": "p1", "title": "Results", "pos": [420, 0], "sections": [{"items": [
                           {"node": "show", "type": "fugue/preview"}, {"node": "said", "type": "fugue/preview"}]}]}],
             "view": {"center": [380, 300], "zoom": 1}}
})";

// A made-up photograph, written to `folder`.
QString scene(const QString &folder, const QString &name = "scene.png", int hue = 210) {
    QImage picture(640, 420, QImage::Format_RGB32);
    QPainter painter(&picture);
    QLinearGradient sky(0, 0, 0, 420);
    sky.setColorAt(0, QColor::fromHsv(hue, 150, 200));
    sky.setColorAt(1, QColor::fromHsv((hue + 180) % 360, 90, 245));
    painter.fillRect(picture.rect(), sky);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(255, 236, 170));
    painter.drawEllipse(QPoint(470, 120), 55, 55);
    painter.setBrush(QColor::fromHsv(hue, 110, 90));
    painter.drawPolygon(QPolygon({QPoint(0, 420), QPoint(0, 300), QPoint(180, 170), QPoint(340, 320), QPoint(460, 250), QPoint(640, 360), QPoint(640, 420)}));
    painter.end();
    const QString path = folder + "/" + name;
    picture.save(path);
    return QUrl::fromLocalFile(path).toString();
}
const char *blank = "data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7";
QVariantMap pictureState(const QString &url, const QString &state = "done") {
    return {{"state", state}, {"thumbnail", url}, {"thumbnailAspect", 420.0 / 640}, {"thumbnailSize", QSizeF(640, 420)},
            {"thumbnailInfo", "640 × 420"}, {"thumbnailDim", state == "running"}, {"progress", state == "running" ? 0.4 : -1}};
}
QString longText() {
    QStringList lines;
    for (int i = 1; i <= 40; ++i)
        lines << QStringLiteral("%1. A red fox crosses the frozen river at dawn.").arg(i);
    return lines.join('\n');
}
QVariantMap textState(const QString &text) {
    return {{"state", "done"}, {"thumbnail", blank}, {"thumbnailAspect", 0.5}, {"thumbnailText", text},
            {"texts", QVariantMap{{"value", text}}}, {"textKey", "value"}};
}
// What CanvasRuns says of a Preview that has not run, and of one running for the first time.
QVariantMap emptyState(bool running = false) {
    return {{"state", running ? "running" : "stale"}, {"thumbnail", blank}, {"thumbnailAspect", 0.5},
            {"thumbnailText", running ? "" : "No result yet"}, {"thumbnailDim", true}};
}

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
// The row of that name that reads `text`, among several of one command (a row per section).
QQuickItem *rowReading(QQuickItem *from, const QString &name, const QString &text) {
    if (from->objectName() == name && from->property("text").toString() == text)
        return from;
    for (QQuickItem *child : from->childItems())
        if (QQuickItem *found = rowReading(child, name, text))
            return found;
    return nullptr;
}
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

    // A chord with Ctrl, Alt or Meta, or Shift beside any key but Tab, is the window's: it never works the focused control.
    void aModifiedKeyStaysTheWindows() {
        App app(load(board));
        QStringList ran;
        for (const char *id : {"run.start", "run.start-first", "run.to-here"})
            app.commands.setHandler(id, [&ran, id] { ran << id; });
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F6);
        QQuickItem *a = item(entry(app, "math", "a"), "controlPanelStop");
        QTRY_COMPARE(app.window->activeFocusItem(), a);
        app.key(Qt::Key_Return, Qt::ControlModifier);
        app.key(Qt::Key_Up, Qt::ControlModifier);
        app.key(Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(value(app, "math", "a").toDouble(), 4.0);
        QVERIFY(!item(entry(app, "math", "a"), "widgetInput"));
        QCOMPARE(ran, QStringList{"run.start"});

        ran.clear();
        QQuickItem *flip = item(entry(app, "flip", "value"), "controlPanelStop");
        app.key(Qt::Key_Tab);
        QCOMPARE(app.window->activeFocusItem(), flip);
        app.key(Qt::Key_Return, Qt::ControlModifier);
        app.key(Qt::Key_Return, Qt::ControlModifier | Qt::ShiftModifier);
        app.key(Qt::Key_Return, Qt::ShiftModifier);
        app.key(Qt::Key_Space, Qt::AltModifier);
        QCOMPARE(value(app, "flip", "value").toBool(), false);
        QCOMPARE(ran, (QStringList{"run.start", "run.start-first", "run.to-here"}));
        QCOMPARE(app.window->activeFocusItem(), flip);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The panel's own menu asks which section: the row taken is the section acted on, not the first.
    void aSectionRowOfThePanelsMenuActsOnThatSection() {
        App app(load(board));
        QVERIFY(app.open());
        app.model.renamePanelSection("p1", 0, "Numbers");
        app.model.addPanelSection("p1", "Words");
        app.window->resize(1280, 820); // the menu button of two columns is past the default width
        QTRY_VERIFY(app.canvas->width() > 1000);
        click(app, middle(item(panelItem(app), "controlPanelMenu")));
        QQuickItem *sub = nullptr;
        QTRY_VERIFY((sub = menuRow(app, "subMenu-Delete section")) != nullptr);
        click(app, middle(sub));
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = rowReading(app.window->contentItem(), "menuItem-control-panel.delete-section", "Words")) != nullptr);
        click(app, middle(row));
        QTRY_COMPARE(panel(app).value("sections").toList().size(), 1);
        QCOMPARE(panel(app).value("sections").toList().first().toMap().value("title").toString(), QString("Numbers"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The header menu's Colors paints the panel and Section colors the section taken, never the selected node; the color wheel
    // goes to the same two.
    void thePanelMenuColorsThePanelAndASection() {
        App app(load(board));
        QVERIFY(app.open());
        app.model.addPanelSection("p1", "Words");
        app.model.select({"under"});
        app.window->resize(1280, 820);
        QTRY_VERIFY(app.canvas->width() > 1000);
        const auto pick = [&](const QStringList &subMenus, const QString &text) {
            click(app, middle(item(panelItem(app), "controlPanelMenu")));
            for (const QString &name : subMenus) {
                QQuickItem *sub = nullptr;
                QTRY_VERIFY((sub = menuRow(app, "subMenu-" + name)) != nullptr && sub->isVisible() && sub->width() > 0);
                click(app, middle(sub));
            }
            QQuickItem *row = nullptr;
            QTRY_VERIFY((row = rowReading(app.window->contentItem(), "menuItem-node.color." + text.toLower(), text)) != nullptr
                        && row->isVisible() && row->width() > 0);
            click(app, middle(row));
            QTRY_VERIFY(!app.window->findChild<QObject *>("contextMenuPopup")->property("visible").toBool());
        };
        const auto section = [&](int at) { return panel(app).value("sections").toList().value(at).toMap().value("color").toString(); };
        pick({"Colors"}, "Red");
        QTRY_COMPARE(panel(app).value("color").toString(), QString("red"));
        pick({"Section colors", "Words"}, "Blue");
        QTRY_COMPARE(section(1), QString("blue"));
        QCOMPARE(section(0), QString());
        QCOMPARE(app.model.document().layout.value("nodes").toObject().value("under").toObject().value("color").toString(), QString());

        QVERIFY(app.layoutColors.apply("#336699", {{"panel", "p1"}, {"value", 0}}));
        QCOMPARE(section(0), QString("#336699"));
        QCOMPARE(app.layoutColors.current({{"panel", "p1"}, {"value", 0}}), QString("#336699"));
        QCOMPARE(app.layoutColors.current({{"panel", "p1"}}), QString()); // a role: the wheel starts elsewhere
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR: colored panels and sections beside a Frame of the same colors.
    void colorPictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        App app(load(board), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12, "compact"});
        QVERIFY(app.open());
        app.window->resize(1280, 820);
        app.model.renamePanelSection("p1", 0, "Numbers");
        const int words = app.model.addPanelSection("p1", "Words");
        const int plainSection = app.model.addPanelSection("p1", "Plain");
        QVERIFY(app.model.addPanelItem("p1", 0, "math", "operation"));
        QVERIFY(app.model.addPanelItem("p1", words, "under", "text"));
        QVERIFY(app.model.addPanelItem("p1", plainSection, "total", "a"));
        app.model.setPanelColor("p1", -1, "blue");
        app.model.setPanelColor("p1", 0, "green");
        app.model.setPanelColor("p1", words, "magenta");
        const QString second = app.model.addPanel(340, 340);
        app.model.renamePanel(second, "Plain panel, one red section");
        app.model.setPanelColor(second, 0, "red");
        const QString third = app.model.addPanel(700, 340);
        app.model.renamePanel(third, "Yellow panel");
        app.model.setPanelColor(third, -1, "yellow");
        app.model.select({"flip"}, "replace");
        applyLayoutColor(app.model, "blue");
        app.model.select({"flip"}, "replace");
        app.model.frameSelection();
        applyLayoutColor(app.model, "blue", {{"frame", app.model.frames().first().toMap().value("id")}});
        app.model.selectNone();
        app.canvas->setProperty("selectionToolbarShown", false);
        app.model.requestFit();
        QTest::qWait(500);
        QVERIFY(test_support::grab(app.window).save(out + "/colors-" + tag + ".png"));
        click(app, middle(item(panelItem(app), "controlPanelMenu")));
        for (const QString &name : {QStringLiteral("subMenu-Section colors"), QStringLiteral("subMenu-Words")}) {
            QQuickItem *sub = nullptr;
            QTRY_VERIFY((sub = menuRow(app, name)) != nullptr && sub->isVisible() && sub->width() > 0);
            QTest::qWait(300);
            click(app, middle(sub));
        }
        QTest::qWait(400);
        QVERIFY(test_support::grab(app.window).save(out + "/colors-menu-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        QMetaObject::invokeMethod(app.canvas, "zoomAt", Q_ARG(QVariant, 500), Q_ARG(QVariant, 300), Q_ARG(QVariant, 0.35));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/colors-far-" + tag + ".png"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A panel with two sections is a submenu in "Add to panel", a third level: its rows still know the node.
    void anInputIsAddedToASecondSectionFromTheNodesMenu() {
        App app(load(board));
        QVERIFY(app.open());
        app.model.addPanelSection("p1", "Words");
        const QRectF row = app.model.inputRowRect("math", "b");
        click(app, app.screen(row.x() + 20, row.center().y()), Qt::RightButton);
        for (const QString &name : {QStringLiteral("subMenu-Add to panel"), QStringLiteral("subMenu-Controls")}) {
            QQuickItem *sub = nullptr;
            QTRY_VERIFY((sub = menuRow(app, name)) != nullptr && sub->isVisible() && sub->width() > 0);
            click(app, middle(sub));
        }
        QQuickItem *words = nullptr;
        QTRY_VERIFY((words = rowReading(app.window->contentItem(), "menuItem-control-panel.add-input", "Words")) != nullptr
                    && words->isVisible() && words->width() > 0);
        click(app, middle(words));
        QTRY_COMPARE(panel(app).value("sections").toList().value(1).toMap().value("items").toList().size(), 1);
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

    // A panel's delegate is the panel's own: another going or coming back leaves what is typed into it, and the keys.
    void anotherPanelGoingLeavesARenameAsItIs() {
        App app(load(board));
        QVERIFY(app.open());
        const QString second = app.model.addPanel(340, 420);
        const QString third = app.model.addPanel(700, 420);
        QQuickItem *last = nullptr;
        QTRY_VERIFY((last = panelItem(app, third)) != nullptr);
        app.canvas->setProperty("renamingPanel", third);
        QQuickItem *editor = nullptr;
        QTRY_VERIFY((editor = item(last, "titleEditor")) != nullptr && editor->hasActiveFocus());
        for (const char c : QByteArray("Kno"))
            QTest::keyClick(app.window, c);

        app.model.deletePanel(second);
        QTRY_VERIFY(!panelItem(app, second));
        QCOMPARE(panelItem(app, third), last);
        QCOMPARE(app.window->activeFocusItem(), editor);
        app.model.undo();
        QTRY_VERIFY(panelItem(app, second));
        QCOMPARE(panelItem(app, third), last);
        QCOMPARE(app.window->activeFocusItem(), editor);
        QCOMPARE(editor->property("text").toString(), QString("Kno"));
        app.key(Qt::Key_Return);
        QCOMPARE(panel(app, 2).value("title").toString(), QString("Kno"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aResultItemShowsWhatTheCardShows() {
        App app(load(results));
        QVERIFY(app.open());
        QQuickItem *show = entry(app, "show", "result");
        QVERIFY(show);
        const auto note = [&] {
            QQuickItem *words = item(show, "controlPanelResultNote");
            return words && words->isVisible() ? words->property("text").toString() : QString();
        };
        app.model.setRunState("show", emptyState());
        QTRY_COMPARE(note(), QString("No result yet"));
        app.model.setRunState("show", emptyState(true));
        QTRY_COMPARE(note(), QString("Running…"));
        const qreal slot = show->height(); // the card keeps the slot through a run

        const QString url = scene(app.dir.path());
        app.model.setRunState("show", pictureState(url));
        QQuickItem *thumbnail = nullptr;
        QTRY_VERIFY((thumbnail = item(show, "controlPanelThumbnail")) != nullptr);
        QCOMPARE(thumbnail->property("source").toUrl(), QUrl(url));
        QCOMPARE(thumbnail->height(), qRound(thumbnail->width() * 420.0 / 640)); // its aspect kept
        QCOMPARE(note(), QString());
        QVERIFY(show->height() != slot);
        const qreal shown = show->height();

        app.model.setRunState("show", pictureState(url, "running"));
        QTRY_VERIFY(item(show, "controlPanelProgress")->isVisible());
        QCOMPARE(item(show, "controlPanelThumbnail")->property("source").toUrl(), QUrl(url));
        QCOMPARE(show->height(), shown);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aTextResultScrollsUnderTheWheelAndOpensWhole() {
        App app(load(results));
        QVERIFY(app.open());
        const QString text = longText();
        app.model.setRunState("said", textState(text));
        QQuickItem *said = entry(app, "said", "result");
        QQuickItem *scroller = nullptr;
        QTRY_VERIFY((scroller = item(said, "textScroller")) != nullptr);
        QTRY_VERIFY(scroller->property("contentHeight").toReal() > scroller->height());

        // Nothing is selected: over a panel the wheel reaches nothing else.
        const QPointF pan = app.pan();
        const qreal zoom = app.zoom();
        const QPoint over = middle(scroller);
        QWheelEvent wheel(over, app.window->mapToGlobal(over), {}, QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(app.window, &wheel);
        QTRY_VERIFY(scroller->property("contentY").toReal() > 0);
        QCOMPARE(app.pan(), pan);
        QCOMPARE(app.zoom(), zoom);

        const auto dialog = [&] { return app.window->findChild<QObject *>("textDialog"); };
        const auto isOpen = [&] { return dialog() && dialog()->property("opened").toBool(); };
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, over);
        QTRY_VERIFY(isOpen());
        QCOMPARE(dialog()->property("nodeId").toString(), QString("said"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen());

        // By the keys: F6 lands on the first result, Tab goes on to the next item's, Enter opens it and Escape comes back to it.
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F6);
        QQuickItem *stop = item(said, "controlPanelStop");
        for (int i = 0; i < 8 && app.window->activeFocusItem() != stop; ++i)
            app.key(Qt::Key_Tab);
        QCOMPARE(app.window->activeFocusItem(), stop);
        app.key(Qt::Key_Return);
        QTRY_VERIFY(isOpen());
        app.key(Qt::Key_Escape);
        QTRY_COMPARE(app.window->activeFocusItem(), stop);
        // A run takes nothing from under the keys.
        app.model.setRunState("said", emptyState(true));
        QTRY_VERIFY(item(said, "controlPanelResultNote")->isVisible());
        QCOMPARE(app.window->activeFocusItem(), stop);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aResultIsAddedFromItsPictureAndFromTheNodesMenu() {
        App app(load(results));
        QVERIFY(app.open());
        app.model.removePanelItem("p1", 0, 0);
        QTRY_VERIFY(!entry(app, "show", "result"));
        app.model.setRunState("show", pictureState(scene(app.dir.path())));
        QQuickItem *card = item(app.window->contentItem(), "node-show");
        QQuickItem *slot = nullptr;
        QTRY_VERIFY((slot = item(card, "thumbnail")) != nullptr && slot->height() > 0);
        click(app, middle(slot), Qt::RightButton);
        QTRY_VERIFY(menuTexts(app).value(0) == "Add to panel");
        QQuickItem *sub = nullptr;
        QTRY_VERIFY((sub = menuRow(app, "subMenu-Add to panel")) != nullptr);
        click(app, middle(sub));
        QQuickItem *target = nullptr;
        QTRY_VERIFY((target = menuRow(app, "menuItem-control-panel.add-input")) != nullptr && target->property("text").toString() == "Results");
        click(app, middle(target));
        QTRY_VERIFY(entry(app, "show", "result"));

        // By the keys the node's menu has a Result row, for a node that can show one alone.
        const auto rows = [&](const QString &node) {
            app.canvas->forceActiveFocus();
            app.model.select({node}, "replace");
            app.key(Qt::Key_Menu);
            QStringList texts;
            QQuickItem *add = nullptr;
            if (QTest::qWaitFor([&] { return !menuTexts(app).isEmpty(); }) && menuTexts(app).contains("Add to panel")) {
                add = menuRow(app, "subMenu-Add to panel");
                click(app, middle(add));
                if (!QTest::qWaitFor([&] { return menuRow(app, "subMenu-Result") || menuRow(app, "subMenu-Value"); }))
                    return texts;
                for (const char *name : {"subMenu-Result", "subMenu-Value"})
                    if (menuRow(app, name))
                        texts << QString::fromLatin1(name).mid(8);
            }
            app.key(Qt::Key_Escape);
            app.key(Qt::Key_Escape);
            if (!QTest::qWaitFor([&] { return !app.window->findChild<QObject *>("contextMenuPopup")->property("visible").toBool(); }))
                texts << "menu left open";
            return texts;
        };
        QCOMPARE(rows("said"), QStringList{"Result"}); // a Preview has no value to set
        QCOMPARE(rows("size"), QStringList{"Value"});  // a number shows no result
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR: result items, shown and in every state they can be in.
    void resultPictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        QByteArray graph(R"({"fugue": 1, "graph": {"nodes": {)");
        const QStringList names{"Picture", "Answer", "Batch", "Video", "Waiting", "Running", "Again", "Failed", "Hidden", "Gone"};
        QStringList nodes, places, shown, states;
        for (int i = 0; i < names.size(); ++i) {
            const QString id = names.at(i).toLower();
            nodes << QStringLiteral(R"("%1": {"type": "fugue/preview", "version": "1.0.0", "inputs": {}})").arg(id);
            places << QStringLiteral(R"("%1": {"pos": [%2, %3], "title": "%4"})").arg(id).arg(-900).arg(i * 260).arg(names.at(i));
            (i < 4 ? shown : states) << QStringLiteral(R"({"node": "%1", "type": "fugue/preview"})").arg(id);
        }
        graph += nodes.join(',').toUtf8() + R"(}}, "layout": {"nodes": {)" + places.join(',').toUtf8()
                 + R"(}, "panels": [{"id": "p1", "title": "Results", "pos": [0, 0], "sections": [{"title": "Shown", "items": [)"
                 + shown.join(',').toUtf8() + R"(]}, {"title": "States", "items": [)" + states.join(',').toUtf8()
                 + R"(]}]}], "view": {"center": [300, 330], "zoom": 1}}})";
        App app(load(graph), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12, "compact"});
        QVERIFY(app.open());
        app.window->resize(1280, 900);
        app.canvas->setProperty("selectionToolbarShown", false);
        const QString dir = app.dir.path();
        app.model.setRunState("picture", pictureState(scene(dir)));
        app.model.setRunState("answer", textState(longText()));
        QVariantMap batch = pictureState(scene(dir, "second.png", 20));
        batch.insert("items", QVariantList{QVariantMap{{"state", "done"}, {"thumbnail", scene(dir, "first.png", 120)}},
                                           QVariantMap{{"state", "done"}, {"thumbnail", scene(dir, "second.png", 20)}},
                                           QVariantMap{{"state", "running"}, {"thumbnail", ""}}});
        app.model.setRunState("batch", batch);
        app.model.setItem("batch", 1);
        app.model.setRunState("video", {{"state", "done"}, {"thumbnail", blank}, {"thumbnailAspect", 0.25}, {"thumbnailText", "Video · 0:04"},
                                        {"media", QVariantMap{{"type", "video"}, {"url", "file:///fox.webm"}, {"file", "fox_00001.webm"}}}});
        app.model.setRunState("waiting", emptyState());
        app.model.setRunState("running", emptyState(true));
        app.model.setRunState("again", pictureState(scene(dir, "again.png", 280), "running"));
        app.model.setRunState("failed", {{"state", "error"}, {"thumbnail", blank}, {"thumbnailAspect", 0.25},
                                         {"thumbnailText", "No result yet"}, {"thumbnailDim", true}});
        app.model.select({"hidden"}, "replace");
        app.commands.run("node.picture-hide");
        app.model.setRunState("hidden", {{"state", "done"}});
        app.model.select({"gone"}, "replace");
        app.model.deleteSelection();
        app.model.selectNone();
        app.model.requestFit();
        QTest::qWait(200);
        QMetaObject::invokeMethod(app.canvas, "zoomAt", Q_ARG(QVariant, 640), Q_ARG(QVariant, 400), Q_ARG(QVariant, 1.0 / app.zoom()));
        app.model.setRunState("hidden", {{"state", "done"}});
        QQuickItem *box = panelItem(app);
        const auto centre = [&] {
            const QPointF corner = box->mapToItem(app.canvas, QPointF(0, 0));
            QMetaObject::invokeMethod(app.canvas, "panBy", Q_ARG(QVariant, qRound((app.canvas->width() - box->width() * app.zoom()) / 2 - corner.x())),
                                      Q_ARG(QVariant, qRound(16 - corner.y())));
        };
        app.window->resize(1280, qRound(box->height()) + 120);
        QTest::qWait(300);
        centre();
        QTest::mouseMove(app.window, middle(item(entry(app, "picture", "result"), "controlPanelResultBox")));
        QTest::qWait(600);
        QVERIFY(test_support::grab(app.window).save(out + "/results-" + tag + ".png"));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F6);
        for (int i = 0; i < 3; ++i)
            app.key(Qt::Key_Tab); // the text result's box
        QTest::qWait(300);
        centre();
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/results-keys-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        // The menus: a right-click on a node's picture, and the node's menu by the keys.
        const auto submenu = [&](const QString &name) {
            QQuickItem *row = nullptr;
            if (QTest::qWaitFor([&] { return (row = menuRow(app, name)) != nullptr; }, 2000))
                click(app, middle(row));
            QTest::qWait(300);
        };
        app.model.reveal("batch");
        app.model.selectNone();
        QTest::qWait(300);
        QQuickItem *picture = item(item(app.window->contentItem(), "node-batch"), "thumbnail");
        QVERIFY(picture);
        click(app, middle(picture), Qt::RightButton);
        submenu("subMenu-Add to panel");
        QVERIFY(test_support::grab(app.window).save(out + "/results-menu-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        app.canvas->forceActiveFocus();
        app.model.select({"waiting"}, "replace");
        app.model.reveal("waiting");
        app.key(Qt::Key_Menu);
        submenu("subMenu-Add to panel");
        submenu("subMenu-Result");
        QVERIFY(test_support::grab(app.window).save(out + "/results-menu-keys-" + tag + ".png"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        QMetaObject::invokeMethod(app.canvas, "zoomAt", Q_ARG(QVariant, 640), Q_ARG(QVariant, 400), Q_ARG(QVariant, 1.0 / app.zoom()));
        app.model.reveal("gone");
        app.model.requestFit();
        app.model.selectNone();
        QTest::qWait(300);
        centre();
        QMetaObject::invokeMethod(app.canvas, "zoomAt", Q_ARG(QVariant, 640), Q_ARG(QVariant, 200), Q_ARG(QVariant, 0.4 / app.zoom()));
        QTest::qWait(500);
        QVERIFY(test_support::grab(app.window).save(out + "/results-far-" + tag + ".png"));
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
