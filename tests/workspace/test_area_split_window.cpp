// The window's areas (#217 slice 1, spec 12.16) in the real window, offscreen, with QTest's mouse and key events
// only (no window outside the test process, no real pointer): a split makes the body's host and moves the Graph
// into it beside a Canvas area, each area with a header; a border drag, a double click and the arrow keys resize;
// the type menu moves the Graph and the commands move it back; a Canvas area follows the selected Canvas Region and
// keeps its canvas; closing back to one area gives the default window again, item for item; the layout comes back
// at start, and a damaged file gives the default window and is kept as .bad. The canvas store is the test's own
// (FUGUE_HOME and the XDG folders point at a temporary folder).

#include <QClipboard>
#include <QDir>
#include <QMimeData>
#include <QPointer>
#include <QQuickStyle>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>


#include "../test_paths.h"
#include "../canvas/canvas_app.h"
#include "canvas/canvas_commands.h"
#include "engine/canvas_store.h"
#include "engine/queue.h"
#include "engine/run_folder.h"
#include "run/run_queue.h"
#include "engine/templates.h"
#include "window_items.h"
#include "../test_shard.h"

using namespace canvas_test;
using namespace fugue;
using namespace fugue::mask;

namespace {

QQuickItem *visibleItem(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = visibleItem(child, name))
            return found;
    }
    return nullptr;
}

QQuickItem *find(QQuickWindow *window, const QString &name) {
    QQuickItem *root = window->contentItem();
    while (root->parentItem())
        root = root->parentItem();
    return visibleItem(root, name);
}

int countNamed(QQuickItem *from, const QString &name) {
    int count = 0;
    for (QQuickItem *child : from->childItems())
        count += (child->objectName() == name ? 1 : 0) + countNamed(child, name);
    return count;
}

QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }
bool isInside(QQuickItem *item, QQuickItem *ancestor) {
    for (; item; item = item->parentItem())
        if (item == ancestor)
            return true;
    return false;
}
QRectF sceneRect(QQuickItem *item) { return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height())); }

const char *blank = R"({"fugue": 1, "graph": {"nodes": {}}})";

QByteArray withRegion(const QString &canvas) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {"region": {"type": "fugue/canvas-region", "version": "1.0.0",
                                 "inputs": {"canvas": "%1", "x": 100, "y": 60, "width": 160, "height": 96, "padding": 20}}}},
  "layout": {"nodes": {"region": {"pos": [20, 20]}}, "view": {"center": [200, 200], "zoom": 1}}
})").arg(canvas).toUtf8();
}

} // namespace

class TestAreaSplitWindow : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_canvas;

    QQuickItem *host(App &app) { return find(app.window, "areaHost"); }
    // Waits for the window to settle after a layout change (the host is laid out by the column).
    void settle() { QTest::qWait(60); }

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        QVERIFY(m_dir.isValid());
        for (const char *variable : {"FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_CACHE_HOME", "FUGUE_BASE_XDG_RUNTIME_DIR"})
            qunsetenv(variable);
        qputenv("FUGUE_HOME", m_dir.filePath("home").toLocal8Bit());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath("config").toLocal8Bit());
        qputenv("XDG_DATA_HOME", m_dir.filePath("data").toLocal8Bit());
        qputenv("XDG_STATE_HOME", m_dir.filePath("state").toLocal8Bit());
        qputenv("XDG_CACHE_HOME", m_dir.filePath("cache").toLocal8Bit());
        QDir().mkpath(m_dir.filePath("run"));
        qputenv("XDG_RUNTIME_DIR", m_dir.filePath("run").toLocal8Bit());
        canvas::CanvasStore store = canvas::CanvasStore::forSession();
        PaintDocument base(256, 256);
        base.addLayer(LayerKind::Paint, "Base");
        base.brush.color = Rgba{30, 60, 200, 255};
        base.fillRect(0, 0, 256, 256);
        const auto made = store.create("Sketch", base, "new");
        QVERIFY(made);
        m_canvas = made->id;
    }

    void aSplitMakesTheHostAndClosingGivesTheDefaultWindowBack() {
        App app(load(blank));
        QVERIFY(app.open());
        QTest::qWait(200);
        const QString before = window_items::describe(app.window->contentItem());
        QVERIFY(!host(app));
        app.key(Qt::Key_Backslash, Qt::ControlModifier); // area.split-row
        QTRY_VERIFY(host(app));
        QCOMPARE(app.workspace.count(), 2);
        QCOMPARE(app.canvas->parentItem(), host(app));
        QTRY_VERIFY(find(app.window, "canvasArea"));
        QVERIFY(find(app.window, "areaHeader-1") && find(app.window, "areaHeader-2"));
        QCOMPARE(countNamed(host(app), "areaHandle"), 1);
        settle();
        // The Graph at the start, under its header; the Canvas at the end; together the body.
        QQuickItem *canvasArea = find(app.window, "canvasArea");
        const QRectF body = sceneRect(host(app));
        const QRectF graph = sceneRect(app.canvas);
        const QRectF other = sceneRect(canvasArea);
        const qreal headerHeight = find(app.window, "areaHeader-1")->height();
        QVERIFY(headerHeight >= 24);
        QCOMPARE(graph.left(), body.left());
        QCOMPARE(graph.top(), body.top() + headerHeight);
        QCOMPARE(graph.right(), other.left());
        QCOMPARE(other.right(), body.right());
        QVERIFY(qAbs(graph.width() - body.width() / 2) <= 1);
        // The side strip runs along the body, as it ran along the canvas.
        QQuickItem *strip = find(app.window, "sideTabStrip");
        QVERIFY(strip);
        QCOMPARE(sceneRect(strip).top(), body.top());
        QCOMPARE(strip->height(), body.height());
        QCOMPARE(app.workspace.bodySize(), body.size());
        // The new area is the active one; its header's close button closes it.
        QCOMPARE(app.workspace.active(), 2);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "areaClose-2")));
        QTRY_VERIFY(!host(app));
        QCOMPARE(app.workspace.count(), 1);
        QVERIFY(QByteArray(app.canvas->parentItem()->metaObject()->className()).contains("ColumnLayout"));
        QTest::qWait(200); // the host and the views it held are destroyed later
        QCOMPARE(window_items::describe(app.window->contentItem()), before);
        QCOMPARE(window_items::describe(app.window->contentItem()), window_items::expected());
        QVERIFY(!QFile::exists(app.dir.filePath("workspaces.json")));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theBorderDragsAndDoubleClicksAndTakesTheArrowKeys() {
        App app(load(blank));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-row"));
        QTRY_VERIFY(host(app) && find(app.window, "areaHandle"));
        settle();
        QQuickItem *handle = find(app.window, "areaHandle");
        const qreal width = app.canvas->width();
        const QPoint from = centerOf(handle);
        app.drag(Qt::LeftButton, from, from + QPoint(100, 0));
        QTRY_VERIFY(qAbs(app.canvas->width() - (width + 100)) <= 1);
        QVERIFY(qAbs(centerOf(handle).x() - (from.x() + 100)) <= 1); // the border is under the pointer
        // Past the Canvas's minimum, it stops there.
        app.drag(Qt::LeftButton, centerOf(handle), QPoint(app.window->width() - 2, from.y()));
        QTRY_VERIFY(qAbs(find(app.window, "canvasArea")->width() - 240) <= 1);
        // A double click shares the row equally.
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, centerOf(handle));
        QTRY_VERIFY(qAbs(app.canvas->width() - host(app)->width() / 2) <= 1);
        // The arrow keys move it once it has the focus (a press gives it).
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(handle));
        QTRY_VERIFY(handle->hasActiveFocus());
        const qreal now = app.canvas->width();
        app.key(Qt::Key_Right);
        QTRY_VERIFY(qAbs(app.canvas->width() - (now + 8)) <= 1);
        app.key(Qt::Key_Left, Qt::ShiftModifier);
        QTRY_VERIFY(qAbs(app.canvas->width() - (now - 32)) <= 1);
        // Splitting the Graph's area leaves the Canvas area's view as it was: the same item.
        const QPointer<QQuickItem> kept = find(app.window, "canvasArea");
        app.workspace.setActive(1);
        QVERIFY(app.commands.trigger("area.split-column"));
        QTRY_COMPARE(countNamed(host(app), "canvasArea"), 2);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(kept);
        QCOMPARE(kept->property("areaId").toInt(), 2);
        QCOMPARE(countNamed(host(app), "areaHandle"), 2);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theTypeMenuMovesTheGraphAndTheCommandsMoveItBack() {
        App app(load(blank));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-column"));
        QTRY_VERIFY(find(app.window, "areaType-2"));
        settle();
        QCOMPARE(app.workspace.viewOf(2), QString("canvas"));
        // The Graph area's menu fits its rows: a view's name and the note beside it both show.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "areaType-1")));
        QObject *graphMenu = nullptr;
        QTRY_VERIFY((graphMenu = app.window->findChild<QObject *>("areaViewMenu")) && graphMenu->property("opened").toBool());
        QVERIFY2(graphMenu->property("width").toReal() >= graphMenu->property("implicitWidth").toReal(),
                 qPrintable(QString("%1 < %2").arg(graphMenu->property("width").toReal()).arg(graphMenu->property("implicitWidth").toReal())));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.window->findChild<QObject *>("areaViewMenu"));
        // Area 2's menu: Graph moves here.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "areaType-2")));
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = app.window->findChild<QObject *>("areaViewMenu")) && menu->property("opened").toBool());
        app.key(Qt::Key_Up);
        app.key(Qt::Key_Return);
        QTRY_COMPARE(app.workspace.graphArea(), 2);
        QCOMPARE(app.workspace.viewOf(1), QString("canvas"));
        settle();
        QTRY_VERIFY(find(app.window, "canvasArea"));
        QVERIFY(sceneRect(find(app.window, "canvasArea")).bottom() <= sceneRect(app.canvas).top()); // the Canvas on top now
        // Area 1 (the Canvas) made active by a press in it, then Ctrl+Alt+G brings the Graph back there.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "canvasArea")));
        QTRY_COMPARE(app.workspace.active(), 1);
        app.key(Qt::Key_G, Qt::ControlModifier | Qt::AltModifier);
        QTRY_COMPARE(app.workspace.graphArea(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Any area can switch its view, the Graph's too (#647): with a Canvas in its place the Graph is hidden but alive, nothing
    // that acts on it runs, and an area showing it again brings it back. A one-area window can show a Canvas as well.
    void theGraphHidesWhenItsAreaShowsACanvasAndComesBack() {
        App app(load(blank));
        QVERIFY(app.open());
        QTRY_COMPARE(window_items::describe(app.window->contentItem()), window_items::expected());
        QVERIFY(app.canvas->isVisible());
        QVERIFY(app.commands.isEnabled("node.search"));
        QVERIFY(app.commands.trigger("area.view-canvas")); // the window's one area
        QTRY_VERIFY(host(app));
        QTRY_VERIFY(find(app.window, "canvasArea"));
        QCOMPARE(app.workspace.graphArea(), 0);
        QTRY_VERIFY(find(app.window, "areaHeader-1"));
        QTRY_VERIFY(!app.canvas->isVisible());
        QVERIFY(!app.commands.isEnabled("node.search"));
        QVERIFY(!app.commands.trigger("node.search"));
        QVERIFY(app.commands.contextActive("app"));
        QVERIFY(app.commands.isEnabled("view.reset-layout")); // the layout is not the default
        // Another area; the Graph comes back in it by the key, and is placed there.
        settle();
        QVERIFY(app.commands.trigger("area.split-row"));
        QTRY_COMPARE(app.workspace.count(), 2);
        app.workspace.setActive(2);
        QVERIFY(!app.canvas->isVisible());
        app.key(Qt::Key_G, Qt::ControlModifier | Qt::AltModifier);
        QTRY_COMPARE(app.workspace.graphArea(), 2);
        QTRY_VERIFY(app.canvas->isVisible());
        QVERIFY(app.commands.isEnabled("node.search"));
        QTRY_VERIFY(app.canvas->width() > 50 && sceneRect(app.canvas).intersects(sceneRect(host(app))));
        // Closing the Graph's area closes it; the Graph is hidden.
        app.workspace.setActive(2);
        QVERIFY(app.commands.trigger("area.close"));
        QTRY_COMPARE(app.workspace.count(), 1);
        QCOMPARE(app.workspace.graphArea(), 0);
        QTRY_VERIFY(!app.canvas->isVisible());
        QVERIFY(!app.commands.isEnabled("node.search"));
        // Back in the one area: the default window again, item for item.
        QVERIFY(app.commands.trigger("area.view-graph"));
        QTRY_VERIFY(!host(app));
        QTRY_VERIFY(app.canvas->isVisible());
        QVERIFY(app.commands.isEnabled("node.search"));
        QVERIFY(!app.commands.isEnabled("view.reset-layout"));
        QTRY_COMPARE(window_items::describe(app.window->contentItem()), window_items::expected());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Alt+Q (#648): a Queue area splits off the bottom of the active area and lists the queue's rows; Alt+Q again closes it and
    // the default window is back item for item. With the Graph hidden (an area switched to a Canvas) it works the same.
    void altQMakesAQueueAreaAtTheBottomAndAgainClosesIt() {
        const QString runs = m_dir.filePath("queue-runs");
        const fugue::Queue queue(m_dir.filePath("queue-dir"));
        QDir().mkpath(m_dir.filePath("queue-dir"));
        const auto enqueue = [&](const QString &id) {
            const fugue::Result<fugue::RunFolder> folder = fugue::RunFolder::create(runs, id);
            QVERIFY(folder.ok());
            QVERIFY(folder->queued("/w/cli.fugue"));
            QVERIFY(queue.enqueue(id, "/w/cli.fugue", false));
        };
        enqueue("cli-waiting");
        fugue::RunQueue runQueue({runs, m_dir.filePath("queue-dir"), m_dir.filePath("queue.lock")});
        App app(load(blank));
        app.runQueue = &runQueue;
        QVERIFY(app.open());
        QTRY_COMPARE(window_items::describe(app.window->contentItem()), window_items::expected());
        app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(host(app) && find(app.window, "queueArea"));
        QCOMPARE(app.workspace.viewOf(2), QString("queue"));
        QTRY_VERIFY(find(app.window, "queueEntry-cli-waiting"));
        QVERIFY(runQueue.watching());
        // From the Graph's area the keyboard goes to the Queue (its first control), which is the active area.
        QCOMPARE(app.workspace.active(), 2);
        QTRY_VERIFY(isInside(app.window->activeFocusItem(), find(app.window, "queueArea")));
        // The Queue moving to another area (the two trade) keeps the queue read: the new view is made before the old one goes.
        QVERIFY(app.workspace.showView(1, "queue"));
        QTRY_COMPARE(app.workspace.queueArea(), 1);
        QTRY_VERIFY(find(app.window, "queueEntry-cli-waiting"));
        settle();
        QVERIFY(runQueue.watching());
        QVERIFY(app.workspace.showView(2, "queue")); // and back
        QTRY_COMPARE(app.workspace.queueArea(), 2);
        settle();
        QVERIFY(runQueue.watching());
        settle();
        // Below the Graph, about 30% of the body, and its header says Queue.
        const QRectF body = sceneRect(host(app));
        const QRectF queueRect = sceneRect(find(app.window, "queueArea"));
        QVERIFY(queueRect.top() >= sceneRect(app.canvas).bottom());
        QCOMPARE(queueRect.bottom(), body.bottom());
        QVERIFY2(qAbs((queueRect.height() + find(app.window, "areaHeader-2")->height()) / body.height() - 0.3) < 0.05,
                 qPrintable(QString::number(queueRect.height() / body.height())));
        QVERIFY(app.commands.entry("panel.queue").value("checked").toBool());
        app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(!host(app));
        QCOMPARE(app.workspace.count(), 1);
        QVERIFY(!runQueue.watching());
        QTest::qWait(200); // the host and the views it held are destroyed later
        QCOMPARE(window_items::describe(app.window->contentItem()), window_items::expected());
        QVERIFY(!QFile::exists(app.dir.filePath("workspaces.json")));
        // The Graph hidden: the one area shows a Canvas; Alt+Q splits the Queue below it, and closes it again.
        QVERIFY(app.commands.trigger("area.view-canvas"));
        QTRY_VERIFY(find(app.window, "canvasArea") && !app.canvas->isVisible());
        app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(find(app.window, "queueArea") && find(app.window, "queueEntry-cli-waiting"));
        QCOMPARE(app.workspace.graphArea(), 0);
        app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(!find(app.window, "queueArea"));
        QCOMPARE(app.workspace.viewOf(1), QString("canvas"));
        QCOMPARE(app.workspace.count(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The default window's Graph header menu (#647): Canvas shows a Canvas in the one area; App is the window's own App | Graph
    // switch (view.toggle-app), not an App area.
    void theDefaultGraphHeaderMenuPicksACanvasOrRunsTheAppSwitch() {
        App app(load(blank));
        QVERIFY(app.open());
        int toggled = 0;
        QVERIFY(app.commands.setHandler("view.toggle-app", [&toggled] { ++toggled; }));
        QTRY_VERIFY(find(app.window, "areaType-1"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "areaType-1")));
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = app.window->findChild<QObject *>("areaViewMenu")) && menu->property("opened").toBool());
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return); // App
        QTRY_COMPARE(toggled, 1);
        QCOMPARE(app.workspace.viewOf(1), QString("graph"));
        QTRY_VERIFY(!app.window->findChild<QObject *>("areaViewMenu"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "areaType-1")));
        QTRY_VERIFY((menu = app.window->findChild<QObject *>("areaViewMenu")) && menu->property("opened").toBool());
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return); // Canvas
        QTRY_COMPARE(app.workspace.viewOf(1), QString("canvas"));
        QTRY_VERIFY(host(app) && find(app.window, "canvasArea"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // While the Graph is hidden: H still leaves focus mode (it is the window's), a library row brings the Graph into the active
    // area before it adds its node, and a node dropped from the library where the Graph is not adds nothing.
    void withTheGraphHiddenFocusModeAndTheNodeLibraryStillWork() {
        App app(load(blank));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.view-canvas"));
        QTRY_VERIFY(find(app.window, "canvasArea") && !app.canvas->isVisible());
        // H is the window's only while no Canvas view is hot: one that has the focus or the pointer over it keeps H for its Hand tool.
        // The pointer sits wherever the offscreen screen left it (over the view, or not, by when the window was laid out), so it is
        // moved off the views and the owner of H is waited for, not assumed.
        const auto pressH = [&] {
            app.window->contentItem()->forceActiveFocus();
            QTest::mouseMove(app.window, QPoint(1, 1));
            QTRY_COMPARE(app.commands.ownerOf("H"), QString("view.focus-mode"));
            app.key(Qt::Key_H);
        };
        pressH();
        QTRY_VERIFY(app.chrome.focusMode());
        pressH();
        QTRY_VERIFY(!app.chrome.focusMode());
        app.sidePanels.setTab("nodes");
        QQuickItem *library = nullptr;
        QTRY_VERIFY((library = find(app.window, "nodeLibrary")) != nullptr);
        const int before = app.model.document().graph.nodes.size();
        QVERIFY(QMetaObject::invokeMethod(library, "nodeDropped", Q_ARG(QString, "fugue/text"), Q_ARG(double, 300), Q_ARG(double, 300)));
        QTest::qWait(50);
        QCOMPARE(app.model.document().graph.nodes.size(), before);
        QCOMPARE(app.workspace.graphArea(), 0);
        QVERIFY(QMetaObject::invokeMethod(library, "nodeActivated", Q_ARG(QString, "fugue/text")));
        QTRY_COMPARE(app.workspace.graphArea(), 1);
        QTRY_COMPARE(app.model.document().graph.nodes.size(), before + 1);
        QTRY_VERIFY(app.canvas->isVisible());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #262: the Canvas view's menus are its area header's (as the Graph's are), not a bar inside the view; they act on the
    // view as its own bar did (its keys are live while one is open, its rows carry its state).
    void theCanvasViewsMenusAreItsAreaHeadersAndActOnTheView() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-column"));
        QTRY_VERIFY(find(app.window, "canvasHeaderMenuBar"));
        QObject *view = find(app.window, "canvasArea")->property("view").value<QObject *>();
        QVERIFY(!view->property("ownMenus").toBool());
        QQuickItem *edit = nullptr;
        QTRY_VERIFY((edit = find(app.window, "canvasHeaderMenuTitle-Edit")) != nullptr);
        QTRY_VERIFY(sceneRect(edit).bottom() <= sceneRect(find(app.window, "areaHeader-2")).bottom()); // in the header
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(edit));
        QTRY_VERIFY(find(app.window, "menuItem-canvas-view.undo"));
        QVERIFY(view->property("menuOpen").toBool());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(edit)); // a second press closes it
        QTRY_VERIFY(!find(app.window, "menuItem-canvas-view.undo"));
        QVERIFY(!view->property("menuOpen").toBool());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The window's Edit > Undo and Redo follow the active area (the review of the menus, 2026-12-02): over a Canvas area the row asks
    // that area's view (the Canvas view's own undo, as its own Edit menu does), over the Graph's it undoes the Graph, as before.
    void theWindowsEditUndoAsksTheActiveCanvasAreasView() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        QSignalSpy asked(&app.workspace, &Workspace::canvasEditRequested);
        app.model.select({"region"});
        QVERIFY(app.commands.trigger("edit.delete"));
        QCOMPARE(app.model.nodes()->rowCount(), 0);
        // The Graph's area is the active one: Undo is the Graph's, no area is asked.
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(find(app.window, "menuItem-edit.undo"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "menuItem-edit.undo")));
        QTRY_COMPARE(app.model.nodes()->rowCount(), 1);
        QCOMPARE(asked.count(), 0);
        // A Canvas area is active (the split gives it the keyboard): the row asks its view.
        QVERIFY(app.commands.trigger("area.split-column"));
        QTRY_VERIFY(find(app.window, "canvasHeaderMenuBar"));
        const int canvasArea = app.workspace.canvasArea();
        QCOMPARE(app.workspace.active(), canvasArea);
        // The canvas has a step to take back (a layer hidden), so the row is on; it is the view's own, so the Graph's (empty) one does not matter.
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *backend = area->property("view").value<QObject *>()->property("backend").value<QObject *>();
        QTRY_COMPARE(backend->property("canvasId").toString(), m_canvas);
        QVERIFY(QMetaObject::invokeMethod(backend, "setVisible", Q_ARG(QVariantList, QVariantList{0}), Q_ARG(bool, false)));
        QTRY_VERIFY(!backend->property("layers").toList().at(0).toMap().value("visible").toBool());
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(find(app.window, "menuItem-edit.undo"));
        QVERIFY(find(app.window, "menuItem-edit.undo")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "menuItem-edit.undo")));
        QTRY_COMPARE(asked.count(), 1);
        QTRY_VERIFY(backend->property("layers").toList().at(0).toMap().value("visible").toBool()); // and the shared canvas is as it was
        QCOMPARE(asked.first().at(0).toInt(), canvasArea);
        QCOMPARE(asked.first().at(1).toString(), QString("canvas-view.undo"));
        // The key keeps its own owner: with the pointer nowhere over a Canvas view it is the Graph's handler.
        QVERIFY(app.commands.run("edit.undo"));
        QCOMPARE(asked.count(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A Canvas area that follows no Region node has nothing in the document: the window's Edit > Undo takes back its own last change (a
    // layer hidden), and the Graph's step under it stays (the review of the menus, 2026-12-02: it took a node nobody saw).
    void theWindowsEditUndoTakesBackAFreeCanvasAreasOwnChange() {
        App app(load(blank));
        QVERIFY(app.open());
        QVERIFY(!app.model.addNode("fugue/text", 0, 0).isEmpty());
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        QVERIFY(app.commands.trigger("area.split-column"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *backend = area->property("view").value<QObject *>()->property("backend").value<QObject *>();
        QTRY_COMPARE(backend->property("canvasId").toString(), m_canvas);
        QCOMPARE(backend->property("followNode").toString(), QString());
        // The split gives the new area the keys too: they come back to it when a menu closes, so it stays the active one.
        QCOMPARE(app.workspace.active(), app.workspace.canvasArea());
        QTRY_VERIFY(area->hasActiveFocus());
        const auto shown = [backend] { return backend->property("layers").toList().at(0).toMap().value("visible").toBool(); };
        QTRY_VERIFY(shown());
        QVERIFY(QMetaObject::invokeMethod(backend, "setVisible", Q_ARG(QVariantList, QVariantList{0}), Q_ARG(bool, false)));
        QTRY_VERIFY(!shown());
        const auto choose = [&app](const char *row) {
            QTest::keyClick(app.window, 'E', Qt::AltModifier);
            QTRY_VERIFY(find(app.window, row) && find(app.window, row)->isEnabled());
            QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, row)));
        };
        choose("menuItem-edit.undo");
        QTRY_VERIFY(shown());
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        choose("menuItem-edit.redo"); // hides it again; the Graph is untouched
        QTRY_VERIFY(!shown());
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        choose("menuItem-edit.undo"); // the shared canvas as the other tests found it
        QTRY_VERIFY(shown());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The window's Edit > Cut, Copy and Paste follow the active area as Undo and Redo do (2026-12-02): over a free Canvas area they are the
    // Canvas view's (the layer's pixels, the clipboard's picture as a layer), never the hidden Graph's, whose selected node they would take.
    void theWindowsEditCutCopyAndPasteActOnTheActiveCanvasAreaNotTheHiddenGraph() {
        App app(load(blank));
        QVERIFY(app.open());
        const QString text = app.model.addNode("fugue/text", 0, 0);
        QVERIFY(!text.isEmpty());
        app.model.select({text});
        QVERIFY(app.commands.trigger("area.split-column"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *view = area->property("view").value<QObject *>();
        QObject *backend = view->property("backend").value<QObject *>();
        QTRY_COMPARE(backend->property("canvasId").toString(), m_canvas);
        QCOMPARE(app.workspace.active(), app.workspace.canvasArea());
        QTRY_COMPARE(backend->property("layers").toList().size(), 1);
        const auto layers = [backend] { return backend->property("layers").toList().size(); };
        const auto head = [backend] { return backend->property("head").toString(); };
        const auto choose = [&app](const char *row) {
            QTest::keyClick(app.window, 'E', Qt::AltModifier);
            QTRY_VERIFY(find(app.window, row) && find(app.window, row)->isEnabled());
            QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, row)));
        };
        QClipboard *clipboard = QGuiApplication::clipboard();
        // Copy: the layer's picture, not the Graph's selected node.
        clipboard->setText("mine");
        choose("menuItem-edit.copy");
        QTRY_VERIFY(clipboard->mimeData()->hasImage());
        // Paste: the clipboard's picture is a new layer here; the Graph takes no node of it.
        QImage picture(40, 40, QImage::Format_ARGB32);
        picture.fill(Qt::red);
        clipboard->setImage(picture);
        const QString before = head();
        choose("menuItem-edit.paste");
        QTRY_COMPARE(layers(), 2);
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        // Cut: the selected pixels leave the layer, a new revision; the Graph's node stays.
        QVERIFY(QMetaObject::invokeMethod(view, "runTool", Q_ARG(QVariant, "canvas-view.select-all")));
        clipboard->setText("mine");
        const QString pasted = head();
        QVERIFY(pasted != before);
        choose("menuItem-edit.cut");
        QTRY_VERIFY(head() != pasted);
        QVERIFY(clipboard->mimeData()->hasImage());
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        // The shared canvas as the other tests found it: both steps are the canvas's own to undo.
        choose("menuItem-edit.undo");
        choose("menuItem-edit.undo");
        QTRY_COMPARE(head(), before);
        QCOMPARE(layers(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A routed row is on only when the active Canvas area's own command is (the review of #893, 2026-12-02): over a free Canvas area with
    // nothing to take back Undo and Redo are dimmed, though the Graph under it has a step, and with only nodes on the clipboard (no picture)
    // Paste is dimmed and a press on it changes neither the Graph nor the canvas (the hidden Graph takes no node).
    void theWindowsEditRowsOverACanvasAreaAreOnOnlyWhenItsOwnCommandIs() {
        // A canvas of its own (the newest, so the new area opens on it): the shared one has the earlier tests' steps.
        canvas::CanvasStore store = canvas::CanvasStore::forSession();
        PaintDocument base(64, 64);
        base.addLayer(LayerKind::Paint, "Base");
        const auto made = store.create("Fresh", base, "new");
        QVERIFY(made);
        const QString fresh = made->id;
        const auto removeIt = qScopeGuard([&store, fresh] { store.remove(fresh); });
        App app(load(blank));
        QVERIFY(app.open());
        const QString text = app.model.addNode("fugue/text", 0, 0); // a step the hidden Graph could take back
        QVERIFY(!text.isEmpty());
        app.model.select({text});
        QVERIFY(app.commands.trigger("area.split-column"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *backend = area->property("view").value<QObject *>()->property("backend").value<QObject *>();
        QTRY_COMPARE(backend->property("canvasId").toString(), fresh);
        QCOMPARE(app.workspace.active(), app.workspace.canvasArea());
        QTRY_COMPARE(backend->property("layers").toList().size(), 1);
        QCOMPARE(backend->property("undoTakes").toString(), QString()); // nothing of this canvas to take back
        QCOMPARE(backend->property("redoTakes").toString(), QString());
        const auto openEdit = [&app](const char *id) {
            QTest::keyClick(app.window, 'E', Qt::AltModifier);
            QTRY_VERIFY(find(app.window, id));
        };
        const auto row = [&app](const char *id) { return find(app.window, id); };
        const auto closeMenu = [&app] {
            QTest::keyClick(app.window, Qt::Key_Escape);
            QTRY_VERIFY(!find(app.window, "menuItem-edit.undo"));
        };
        QVERIFY(app.model.canUndo()); // the Graph has a step; the canvas has none, and the row is the canvas's
        openEdit("menuItem-edit.undo");
        QVERIFY(!row("menuItem-edit.undo")->isEnabled());
        QVERIFY(!find(app.window, "menuItem-edit.redo")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "menuItem-edit.undo")));
        QCOMPARE(app.model.nodes()->rowCount(), 1); // the hidden Graph's step was not taken
        closeMenu();
        // Only nodes on the clipboard: Paste is dimmed, and a press changes neither the Graph nor the canvas.
        QGuiApplication::clipboard()->clear();
        QVERIFY(app.commands.triggerOwn("edit.copy")); // the Graph's own copy of the selected node
        QVERIFY(QGuiApplication::clipboard()->mimeData()->hasFormat(QString::fromLatin1(canvasClipboardType)));
        QVERIFY(!QGuiApplication::clipboard()->mimeData()->hasImage());
        const QString head = backend->property("head").toString();
        openEdit("menuItem-edit.paste");
        QVERIFY(!row("menuItem-edit.paste")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "menuItem-edit.paste")));
        QTest::qWait(150);
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        QCOMPARE(backend->property("head").toString(), head);
        QCOMPARE(backend->property("layers").toList().size(), 1);
        closeMenu();
        // A picture on the clipboard turns it on: the canvas takes it as a layer, the Graph nothing.
        QImage picture(16, 16, QImage::Format_ARGB32);
        picture.fill(Qt::red);
        QGuiApplication::clipboard()->setImage(picture);
        openEdit("menuItem-edit.paste");
        QVERIFY(row("menuItem-edit.paste")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "menuItem-edit.paste")));
        QTRY_COMPARE(backend->property("layers").toList().size(), 2);
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        // Undo is now on (the canvas has a step); take it back so the shared canvas is as the other tests found it.
        openEdit("menuItem-edit.undo");
        QVERIFY(row("menuItem-edit.undo")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, "menuItem-edit.undo")));
        QTRY_COMPARE(backend->property("layers").toList().size(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // One Undo for a Canvas area that follows a Region node (spec 12.11, 2026-12-02): the window's Edit > Undo and Redo and Ctrl+Z over the
    // picture take back whichever came last of the canvas's revision (a layer hidden) and the region's step in the document (its
    // rectangle), and Redo brings them back in the order they came.
    void undoOverACanvasAreaThatFollowsARegionTakesBackWhicheverCameLast() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-column"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *view = area->property("view").value<QObject *>();
        QObject *backend = view->property("backend").value<QObject *>();
        QTRY_COMPARE(backend->property("canvasId").toString(), m_canvas);
        QTRY_COMPARE(backend->property("followNode").toString(), QString("region"));
        QCOMPARE(app.workspace.active(), app.workspace.canvasArea());
        const auto shown = [backend] { return backend->property("layers").toList().at(0).toMap().value("visible").toBool(); };
        const auto width = [&app] { return app.model.widgets()->regionState("region").value("width").toInt(); };
        const auto choose = [&app](const char *row) {
            QTest::keyClick(app.window, 'E', Qt::AltModifier);
            QTRY_VERIFY(find(app.window, row) && find(app.window, row)->isEnabled());
            QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(find(app.window, row)));
        };
        QTRY_VERIFY(shown());
        QVERIFY(QMetaObject::invokeMethod(backend, "setVisible", Q_ARG(QVariantList, QVariantList{0}), Q_ARG(bool, false)));
        QTRY_VERIFY(!shown());
        QTest::qWait(8); // the step is stamped by the clock, as the revision is
        QVERIFY(app.model.widgets()->setRegion("region", 100, 60, 200, 96));
        QCOMPARE(width(), 200);
        // The region's step came last: the first Undo takes it, the second the hidden layer (the Graph's top step was the only one before).
        choose("menuItem-edit.undo");
        QTRY_COMPARE(width(), 160);
        QVERIFY(!shown());
        choose("menuItem-edit.undo");
        QTRY_VERIFY(shown());
        QCOMPARE(width(), 160);
        // Redo is the same line the other way: the layer first, the rectangle after.
        choose("menuItem-edit.redo");
        QTRY_VERIFY(!shown());
        QCOMPARE(width(), 160);
        choose("menuItem-edit.redo");
        QTRY_COMPARE(width(), 200);
        QVERIFY(!shown());
        // Ctrl+Z over the picture is the same Undo.
        QQuickItem *surface = qobject_cast<QQuickItem *>(view);
        QTest::mouseMove(app.window, centerOf(surface));
        QTRY_VERIFY(view->property("keysHot").toBool());
        app.key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(width(), 160);
        QVERIFY(!shown());
        app.key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_VERIFY(shown());
        QCOMPARE(width(), 160);
        QTest::mouseMove(app.window, QPoint(2, 2));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aCanvasAreaFollowsTheSelectedRegionAndKeepsItsCanvas() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-row"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *backend = area->property("view").value<QObject *>()->property("backend").value<QObject *>();
        QTRY_COMPARE(backend->property("canvasId").toString(), m_canvas); // the newest
        QTRY_COMPARE(app.workspace.areaState(2).value("canvasId").toString(), m_canvas);
        // The only Region node of this canvas is followed with nothing selected (#228), and stays followed.
        QTRY_COMPARE(backend->property("followNode").toString(), QString("region"));
        app.model.select({"region"});
        QTRY_COMPARE(backend->property("followNode").toString(), QString("region"));
        QTRY_VERIFY(find(app.window, "canvasViewRegion"));
        // The region was followed before the picture was read: the preview is computed again once it arrives.
        QTRY_VERIFY(find(app.window, "canvasViewContextLabel")->property("text").toString().contains("Context"));
        app.model.select({});
        QTest::qWait(50);
        QCOMPARE(backend->property("followNode").toString(), QString("region"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The owner's report (#228): with no Region node a drag on a Canvas area's picture draws (the press reaches the frame
    // in the area host), and Add a Canvas Region node keeps it.
    void aCanvasAreaDrawsAFreeRectangleWithNoRegionNode() {
        App app(load(blank));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-row"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *view = area->property("view").value<QObject *>();
        auto *viewer = view->property("viewer").value<QQuickItem *>();
        QTRY_VERIFY(viewer && viewer->isVisible() && viewer->width() > 50);
        QTRY_VERIFY(find(app.window, "canvasViewFrame"));
        settle();
        const QPoint from = viewer->mapToScene(QPointF(viewer->width() * 0.3, viewer->height() * 0.4)).toPoint();
        app.drag(Qt::LeftButton, from, from + QPoint(60, 40));
        QTRY_VERIFY(view->property("hasFreeRect").toBool());
        QTRY_VERIFY(find(app.window, "canvasViewAddRegion"));
        // The button's own call: at the foot of a short area the run toolbar floats over it (noted in the audit).
        QVERIFY(QMetaObject::invokeMethod(view, "addRegionNode"));
        QTRY_COMPARE(app.model.undoStack()->count(), 1);
        QTRY_VERIFY(!view->property("followNode").toString().isEmpty());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theLayoutComesBackAtStart() {
        App app(load(blank));
        QFile file(app.dir.filePath("workspaces.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QStringLiteral(R"({"format": 1, "root": {"type": "branch", "axis": "row", "children": [
            {"size": 0.7, "node": {"type": "leaf", "area": 1, "view": "graph", "state": {}}},
            {"size": 0.3, "node": {"type": "leaf", "area": 2, "view": "canvas", "state": {"canvas": {"canvasId": "%1"}}}}]}})")
                       .arg(m_canvas).toUtf8());
        file.close();
        app.workspace.restore();
        QVERIFY(app.open());
        QTRY_VERIFY(host(app) && find(app.window, "canvasArea"));
        settle();
        QObject *backend = find(app.window, "canvasArea")->property("view").value<QObject *>()->property("backend").value<QObject *>();
        QCOMPARE(backend->property("canvasId").toString(), m_canvas);
        QVERIFY(qAbs(app.canvas->width() - 0.7 * host(app)->width()) <= 1);
        // A change is written a moment later.
        const QByteArray was = [&] { QFile f(file.fileName()); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
        QVERIFY(app.commands.trigger("area.split-column"));
        QTRY_VERIFY([&] { QFile f(file.fileName()); return f.open(QIODevice::ReadOnly) && f.readAll() != was; }());
        QCOMPARE(AreaTree::load([&] { QFile f(file.fileName()); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }()).count(), 3);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #486: the workflow is fitted for the canvas as it is when the opener finishes; at start the host has not laid the areas out
    // yet, so the fit is for the whole window and, in the Graph's half, the nodes land off to a side. It is fitted again for the
    // area's size until the person has moved the view.
    void aRestoredSplitFramesTheGraphInItsArea() {
        App app(load(blank));
        QFile file(app.dir.filePath("workspaces.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QStringLiteral(R"({"format": 1, "root": {"type": "branch", "axis": "row", "children": [
            {"size": 0.5, "node": {"type": "leaf", "area": 1, "view": "graph", "state": {}}},
            {"size": 0.5, "node": {"type": "leaf", "area": 2, "view": "canvas", "state": {"canvas": {"canvasId": "%1"}}}}]}})")
                       .arg(m_canvas).toUtf8());
        file.close();
        app.workspace.restore();
        QVERIFY(app.open());
        Template chosen;
        chosen.id = chosen.title = "z-image-turbo";
        chosen.folder = (fugueSourceDir() + QStringLiteral("/templates/z-image-turbo"));
        chosen.workflow = chosen.folder + "/workflow.fugue";
        QVERIFY(app.workflows.openTemplate(chosen));
        QTRY_VERIFY(host(app) && find(app.window, "canvasArea"));
        // The window's size is the compositor's to give: it comes after the opener has fitted the graph.
        app.window->resize(app.window->width() + 400, app.window->height() + 150);
        settle();
        QVERIFY(qAbs(app.canvas->width() - 0.5 * host(app)->width()) <= 1);
        const NodeList *nodes = app.model.nodes();
        QVERIFY(nodes->rowCount() > 1);
        const QRectF area(0, 0, app.canvas->width(), app.canvas->height());
        const qreal z = app.zoom();
        QVERIFY(z < 1);
        QRectF all;
        for (int i = 0; i < nodes->rowCount(); ++i) {
            const QModelIndex row = nodes->index(i);
            const QRectF box(app.world->x() + nodes->data(row, NodeList::X).toReal() * z,
                             app.world->y() + nodes->data(row, NodeList::Y).toReal() * z,
                             nodes->data(row, NodeList::Width).toReal() * z, nodes->data(row, NodeList::Height).toReal() * z);
            QVERIFY2(area.contains(box), qPrintable(nodes->data(row, NodeList::NodeId).toString() + " is inside the Graph area"));
            all = all.united(box);
        }
        // Framed, not just inside: the nodes sit in the middle of the area, as a single-area window frames them.
        QVERIFY2(qAbs(all.center().x() - area.center().x()) < area.width() * 0.1, qPrintable(QString::number(all.center().x()) + " of " + QString::number(area.width())));
        QVERIFY2(qAbs(all.center().y() - area.center().y()) < area.height() * 0.15, qPrintable(QString::number(all.center().y()) + " of " + QString::number(area.height())));
        // A view the person has moved is kept when the window is resized.
        QVERIFY(QMetaObject::invokeMethod(app.canvas, "panBy", Q_ARG(QVariant, 40), Q_ARG(QVariant, 0)));
        const QPointF at(app.world->x(), app.world->y());
        app.window->resize(app.window->width() - 200, app.window->height());
        settle();
        QCOMPARE(QPointF(app.world->x(), app.world->y()), at);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aDamagedLayoutGivesTheDefaultWindowAndIsKept() {
        App app(load(blank));
        QFile file(app.dir.filePath("workspaces.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{\"format\": 1, \"root\": [");
        file.close();
        QObject::connect(&app.workspace, &Workspace::message, &app.workflows, &Workflows::notify);
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("^workspace: .*workspaces.json not a JSON object"));
        app.workspace.restore();
        QVERIFY(app.open());
        QTest::qWait(200);
        QVERIFY(!host(app));
        QVERIFY(QFile::exists(app.dir.filePath("workspaces.json.bad")));
        QVERIFY(!QFile::exists(app.dir.filePath("workspaces.json")));
        QVERIFY(app.workflows.notice().contains("workspaces.json.bad"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void focusModeHidesTheHeadersAndTheViewsTakeTheirPlace() {
        App app(load(blank));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-row"));
        QTRY_VERIFY(find(app.window, "areaHeader-1"));
        settle();
        QVERIFY(app.canvas->y() > 0);
        QVERIFY(app.commands.trigger("view.focus-mode"));
        QTRY_VERIFY(!find(app.window, "areaHeader-1"));
        QTRY_COMPARE(app.canvas->y(), 0.0);
        QVERIFY(find(app.window, "areaHandle")); // the border stays
        QVERIFY(app.commands.trigger("view.focus-mode"));
        QTRY_VERIFY(find(app.window, "areaHeader-1"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theAreaKeysHaveNoOtherOwner() {
        App app(load(blank));
        for (const auto &[key, command] : {std::pair{"Ctrl+\\", "area.split-row"}, std::pair{"Ctrl+Alt+\\", "area.split-column"},
                                           std::pair{"Ctrl+Alt+W", "area.close"}, std::pair{"Ctrl+Alt+G", "area.view-graph"},
                                           std::pair{"Ctrl+Alt+C", "area.view-canvas"}}) {
            int owners = 0;
            for (const QString &id : app.commands.ids())
                owners += app.commands.keys(id).contains(QString::fromLatin1(key)) ? 1 : 0;
            QVERIFY2(owners == 1, key);
            QCOMPARE(app.commands.keys(QString::fromLatin1(command)), QStringList({QString::fromLatin1(key)}));
        }
    }

    // #228 (docs/ui-ergonomics.md D5): a Canvas area with the focus keeps the Graph's keys from the Graph behind it, and
    // the window's bare Q from quitting; Home, + and the rest are its picture's. Ctrl+Q still quits, Escape is the run's
    // unless a rectangle drag is on, and the Graph has its keys back once it is pressed.
    void aFocusedCanvasAreaKeepsTheGraphsKeysAndQ() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        app.commands.setUnsavedWork(true); // quit asks first: the question is the sign that the key reached it
        QSignalSpy quits(&app.commands, &CommandRegistry::quitConfirmationRequested);
        int cancels = 0;
        QVERIFY(app.commands.setHandler("run.cancel", [&cancels] { ++cancels; }));
        app.commands.setContextActive("run", true); // a run is going
        QVERIFY(app.commands.trigger("area.split-row"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *view = area->property("view").value<QObject *>();
        auto *viewer = view->property("viewer").value<QQuickItem *>();
        QTRY_VERIFY(viewer && viewer->isVisible() && viewer->width() > 50);
        app.model.select({"region"});
        QTRY_VERIFY(find(app.window, "canvasViewFrame"));
        settle();
        QVERIFY(app.commands.trigger("view.zoom-out")); // the Graph zoomed (out: framing the Region lands near 1.1, so zooming in could meet it), so a fit of it would show
        const qreal graphZoom = app.zoom();
        // A press on the picture (clear of the border's 24px target): the area is active and its view has the keys.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, viewer->mapToScene(QPointF(40, 40)).toPoint());
        QTRY_COMPARE(app.workspace.active(), 2);
        app.key(Qt::Key_1);
        QTRY_VERIFY(viewer->property("actual").toBool());
        app.key(Qt::Key_Home); // the picture fits, not the Graph
        QTRY_VERIFY(!viewer->property("actual").toBool());
        app.key(Qt::Key_Period);
        app.key(Qt::Key_Plus);
        QTRY_VERIFY(viewer->property("zoom").toReal() > 1);
        app.key(Qt::Key_Delete);
        app.key(Qt::Key_A, Qt::ControlModifier);
        app.commands.setUnsavedWork(true);
        app.key(Qt::Key_Q); // Quick Mask (#230), never Quit; again leaves it and gives the region tool back
        QTRY_VERIFY(view->property("quickMask").toBool());
        app.key(Qt::Key_Q);
        QTRY_VERIFY(!view->property("quickMask").toBool());
        QCOMPARE(view->property("tool").toString(), QString("region"));
        QCOMPARE(app.zoom(), graphZoom);
        QVERIFY(app.model.document().graph.nodes.contains("region"));
        QCOMPARE(quits.count(), 0);
        app.commands.setUnsavedWork(true);
        app.key(Qt::Key_Q, Qt::ControlModifier);
        QTRY_COMPARE(quits.count(), 1);
        app.key(Qt::Key_Escape); // closes the quit question (unsaved work)
        QTRY_VERIFY(!app.window->findChild<QObject *>("quitAsk") || !app.window->findChild<QObject *>("quitAsk")->property("visible").toBool());
        QCOMPARE(cancels, 0);
        // Escape: the run's, but the drag's while one is on.
        app.key(Qt::Key_Escape);
        QTRY_COMPARE(cancels, 1);
        app.key(Qt::Key_0);
        settle();
        // On the picture itself (the tool strip narrows the view, so the fitted picture is letterboxed: its middle row).
        const QPoint from = viewer->mapToScene(QPointF(viewer->width() * 0.3, viewer->height() * 0.5)).toPoint();
        QTest::mouseMove(app.window, from);
        QTest::mousePress(app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 4; ++i)
            QTest::mouseMove(app.window, from + QPoint(10 * i, 6 * i));
        QTRY_VERIFY(find(app.window, "canvasViewFrame")->property("dragging").toBool());
        app.key(Qt::Key_Escape);
        QVERIFY(!find(app.window, "canvasViewFrame")->property("dragging").toBool());
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, from + QPoint(40, 24));
        QCOMPARE(cancels, 1);
        // The Graph pressed: its keys are its own again.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.canvas->mapToScene(QPointF(app.canvas->width() - 20, app.canvas->height() - 20)).toPoint());
        QTRY_COMPARE(app.workspace.active(), 1);
        app.key(Qt::Key_Period);
        QTRY_VERIFY(app.zoom() != graphZoom);
        app.commands.setContextActive("run", false);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #228: in a narrow Canvas area the layers panel gives the picture most of the width (a quarter of the view, never under 32u).
    void theLayersPanelIsNarrowInANarrowArea() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-row"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = find(app.window, "canvasLayersPanel")) != nullptr);
        const qreal u = 4, view = area->width();
        QCOMPARE(panel->width(), qBound(32 * u, view / 4, 56 * u));
        QVERIFY(panel->width() <= 56 * u);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #226, last because it edits the shared canvas: over a Canvas area's layers panel the keys are the panel's (the
    // window's own shortcuts, the `canvas-layers` context), so Delete deletes the layer and not the selected node.
    void theLayersPanelOwnsTheKeysUnderThePointer() {
        App app(load(withRegion(m_canvas)));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("area.split-row"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find(app.window, "canvasArea")) != nullptr);
        QObject *backend = area->property("view").value<QObject *>()->property("backend").value<QObject *>();
        QTRY_VERIFY(!backend->property("layers").toList().isEmpty());
        const int count = backend->property("layers").toList().size(); // the earlier tests' layers; the top one is current
        app.model.select({"region"});
        QTRY_VERIFY(find(app.window, "canvasLayerList"));
        settle();
        QTest::mouseMove(app.window, centerOf(find(app.window, "canvasLayerList")));
        QTRY_VERIFY(app.commands.contextActive("canvas-layers"));
        QCOMPARE(app.commands.ownerOf("Del"), QString("canvas-layers.delete"));
        QTest::keyClick(app.window, Qt::Key_H);
        QTRY_VERIFY(!backend->property("layers").toList().at(0).toMap().value("visible").toBool());
        QTest::keyClick(app.window, Qt::Key_Delete);
        QTRY_COMPARE(backend->property("layers").toList().size(), count - 1);
        QVERIFY(app.model.document().graph.nodes.contains("region")); // the node is not the one deleted
        QTest::keyClick(app.window, Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(backend->property("layers").toList().size(), count);
        // Away from the panel the Graph has its keys back.
        QTest::mouseMove(app.window, centerOf(app.canvas));
        QTRY_VERIFY(!app.commands.contextActive("canvas-layers"));
        QCOMPARE(app.commands.ownerOf("Del"), QString("edit.delete"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

FUGUE_TEST_MAIN(TestAreaSplitWindow, QGuiApplication)
#include "test_area_split_window.moc"
