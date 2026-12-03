// The window's layout of areas (#217 slice 1, workspace/workspace.h), alone, with no window: split, close and the
// view an area shows, the Graph that may have no area, the borders, the area commands, and the file
// (written a moment after a change, never for the default layout, removed when the layout is the default again,
// read at start, a damaged one kept as .bad with one line for the notice).

#include <QFile>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "commands/command_registry.h"
#include "workspace/workspace.h"

using namespace fugue;

namespace {

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

QString root(const Workspace &w) { return QJsonDocument(w.areaTree().toJson()).toJson(QJsonDocument::Compact); }

// The layout with every share to nine places (a close and a split give a share back to within rounding) and no area ids.
QString shape(const Workspace &w) {
    static const QRegularExpression number(R"(\d+\.\d+)");
    // Area ids too: a new area takes the next free id.
    const QString text = root(w).replace(QRegularExpression(R"("area":\d+)"), QStringLiteral("area"));
    QString out;
    qsizetype last = 0;
    for (auto it = number.globalMatch(text); it.hasNext();) {
        const QRegularExpressionMatch match = it.next();
        out += text.mid(last, match.capturedStart() - last) + QString::number(match.captured().toDouble(), 'f', 9);
        last = match.capturedEnd();
    }
    return out + text.mid(last);
}

} // namespace

class TestWorkspace : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    QString file() const { return dir.filePath("workspaces.json"); }

private slots:
    void init() {
        QFile::remove(file());
        QFile::remove(file() + ".bad");
    }

    void theDefaultLayoutIsOneGraphAreaAndKeepsNoFile() {
        Workspace w(file());
        w.restore();
        QCOMPARE(w.count(), 1);
        QCOMPARE(w.graphArea(), 1);
        QCOMPARE(w.active(), 1);
        QCOMPARE(w.viewOf(1), QString("graph"));
        w.flush();
        QVERIFY(!QFile::exists(file()));
    }

    void aSplitShowsACanvasAndIsWrittenAMomentLater() {
        Workspace w(file());
        QSignalSpy changed(&w, &Workspace::changed);
        QCOMPARE(w.splitArea(1, "row"), 2);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(w.viewOf(2), QString("canvas")); // the Graph is one per window
        QCOMPARE(w.active(), 2);                  // the new area
        QVERIFY(!QFile::exists(file()));
        QTRY_VERIFY(QFile::exists(file()));
        QCOMPARE(AreaTree::load(readFile(file())).toJson(), w.areaTree().toJson());
        // A Canvas split gives a Canvas: it may be shown twice.
        QCOMPARE(w.splitArea(2, "column"), 3);
        QCOMPARE(w.viewOf(3), QString("canvas"));
        QCOMPARE(w.splitArea(3, "diagonal"), 0);
        QCOMPARE(w.splitArea(9, "row"), 0);
    }

    void aSplitThatWouldNotFitTheBodyIsRefused() {
        Workspace w;
        w.setBodySize(QSizeF(380, 400)); // Graph 160 + Canvas 240 = 400 wide
        QVERIFY(!w.canSplit(1, "row"));
        QVERIFY(w.canSplit(1, "column")); // 120 + 180 = 300 tall
        w.setBodySize(QSizeF(400, 400));
        QVERIFY(w.canSplit(1, "row"));
        w.setBodySize({});
        QVERIFY(w.canSplit(1, "row")); // no window: every split fits
    }

    // view.toggle-app in a split (#450): the active area shows the other of the App and the Graph, the two areas trading.
    void toggleAppTradesTheActiveAreasViewBetweenTheAppAndTheGraph() {
        Workspace w;
        QVERIFY(!w.toggleApp()); // one area: nothing to trade (the tab's mode is the window's)
        w.splitArea(1, "row");
        QCOMPARE(w.active(), 2);
        QCOMPARE(w.areaOf("app"), 0);
        // A Canvas area shows the App; again, the Graph comes (area 1 then shows the App).
        QVERIFY(w.toggleApp());
        QCOMPARE(w.viewOf(2), QString("app"));
        QVERIFY(w.toggleApp());
        QCOMPARE(w.viewOf(2), QString("graph"));
        QCOMPARE(w.viewOf(1), QString("app"));
        QCOMPARE(w.areaOf("app"), 1);
        // From the Graph's area the App comes from the area that shows it.
        QVERIFY(w.toggleApp());
        QCOMPARE(w.viewOf(2), QString("app"));
        QCOMPARE(w.viewOf(1), QString("graph"));
        // Asking for the App when an area shows it changes nothing; asking for the graph in the Graph's area neither.
        QVERIFY(!w.requestApp(true));
        w.setActive(1);
        QVERIFY(!w.requestApp(false));
        w.setActive(2);
        QVERIFY(w.requestApp(false));
        QCOMPARE(w.graphArea(), 2);
        // The Graph's area with no App anywhere gives it to the next area; the Canvas is what that area showed.
        QCOMPARE(w.areaOf("app"), 1);
        QVERIFY(w.showView(1, "canvas"));
        QVERIFY(w.requestApp(true));
        QCOMPARE(w.viewOf(1), QString("app"));
    }

    void theGraphMovesWhereItIsChosenAndItsAreaMaySwitchToACanvas() {
        Workspace w;
        w.splitArea(1, "row");
        w.setAreaState(2, {{"canvasId", "c1"}});
        QVERIFY(w.canShow(1, "canvas")); // the Graph's area is an area like the others
        QVERIFY(w.canShow(2, "graph"));
        QVERIFY(!w.showView(2, "canvas")); // already
        QVERIFY(!w.showView(2, "storyboard"));
        const QVariantList choices = w.viewChoices(2);
        QCOMPARE(choices.size(), 4); // graph, canvas, app, queue
        QCOMPARE(choices.at(0).toMap().value("id").toString(), QString("graph"));
        QVERIFY(choices.at(0).toMap().value("moves").toBool());
        QVERIFY(choices.at(1).toMap().value("current").toBool());
        QVERIFY(w.viewChoices(1).at(1).toMap().value("enabled").toBool());
        // Choosing Graph in area 2 trades: area 1 shows what area 2 did, its canvas too.
        QVERIFY(w.showView(2, "graph"));
        QCOMPARE(w.graphArea(), 2);
        QCOMPARE(w.viewOf(1), QString("canvas"));
        QCOMPARE(w.areaState(1).value("canvasId").toString(), QString("c1"));
        // The Graph's own area switches to a Canvas: the Graph has no area, and the layout is no longer the default.
        QVERIFY(w.showView(2, "canvas"));
        QCOMPARE(w.graphArea(), 0);
        QCOMPARE(w.areaOf("graph"), 0);
        QCOMPARE(w.viewOf(2), QString("canvas"));
        QCOMPARE(w.active(), 2);
    }

    // The Queue (#648) is one per window: panel.queue splits the active area along its bottom (30% of its height, never under the
    // Queue's minimum) and a second press closes that area; a choice of Queue in another area trades the two.
    void theQueueIsOnePerWindowAndPanelQueueSplitsAndClosesIt() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        Workspace w;
        w.registerCommands(commands);
        QCOMPARE(commands.keys("panel.queue"), QStringList({"Alt+Q"}));
        QSignalSpy message(&w, &Workspace::message);
        QSignalSpy opened(&w, &Workspace::queueOpened);
        w.setBodySize(QSizeF(1000, 800));
        QVERIFY(w.toggleQueue());
        QCOMPARE(w.count(), 2);
        QCOMPARE(w.queueArea(), 2);
        QCOMPARE(w.active(), 2); // the keyboard goes to the Queue
        QCOMPARE(opened.count(), 1);
        QCOMPARE(opened.first().at(0).toInt(), 2);
        QVERIFY(opened.first().at(1).toBool());
        const AreaTree::Node &branch = w.areaTree().root();
        QCOMPARE(int(branch.axis), int(AreaAxis::Column));
        QCOMPARE(branch.children[0].area.view, QString("graph")); // the Queue is below
        QCOMPARE(branch.children[1].area.view, QString("queue"));
        QVERIFY(qAbs(branch.children[1].size - Workspace::kQueueShare) < 1e-9);
        QVERIFY(commands.entry("panel.queue").value("checked").toBool());
        // The same command closes it, and the layout is the default again (no file).
        QVERIFY(commands.trigger("panel.queue"));
        QCOMPARE(w.count(), 1);
        QCOMPARE(w.queueArea(), 0);
        QCOMPARE(root(w), root(Workspace()));
        QVERIFY(!commands.entry("panel.queue").value("checked").toBool());
        // A short area gives the Queue its minimum height (120 of 300 px), not 30% (a Queue never shown there before).
        w.reset();
        w.setBodySize(QSizeF(1000, 300));
        QVERIFY(w.toggleQueue());
        QVERIFY(qAbs(w.areaTree().root().children[1].size - 0.4) < 1e-9);
        // One per window: a Canvas area choosing Queue trades with it.
        QVERIFY(w.closeArea(2));
        w.setBodySize({});
        w.splitArea(1, "row");
        QVERIFY(w.toggleQueue()); // from the Canvas area (2): below it
        QCOMPARE(w.viewOf(w.queueArea()), QString("queue"));
        const int queue = w.queueArea();
        QVERIFY(w.viewChoices(1).at(3).toMap().value("moves").toBool());
        QVERIFY(w.showView(1, "queue"));
        QCOMPARE(w.queueArea(), 1);
        QCOMPARE(w.viewOf(queue), QString("graph"));
        QVERIFY(message.isEmpty());
        // The Queue alone in the window (its only area): the command shows the Graph there instead.
        QVERIFY(w.closeArea(w.areaOf("canvas")));
        QVERIFY(w.closeArea(w.graphArea()));
        QCOMPARE(w.count(), 1);
        QCOMPARE(w.viewOf(w.areaTree().areaIds().first()), QString("queue"));
        QVERIFY(w.toggleQueue());
        QCOMPARE(w.graphArea(), w.areaTree().areaIds().first());
    }

    // The App's keys (Ctrl+Enter, Escape) follow the active area (AppView::shown): splitting the App's area leaves it active and
    // asks for no focus for the Queue.
    void splittingTheAppsAreaKeepsTheAppActive() {
        Workspace w;
        w.splitArea(1, "row");
        QVERIFY(w.showView(2, "app"));
        QCOMPARE(w.active(), 2);
        QSignalSpy opened(&w, &Workspace::queueOpened);
        QVERIFY(w.toggleQueue());
        QCOMPARE(w.viewOf(w.queueArea()), QString("queue"));
        QCOMPARE(w.active(), 2);
        QCOMPARE(w.viewOf(w.active()), QString("app"));
        QCOMPARE(opened.count(), 1);
        QVERIFY(!opened.first().at(1).toBool());
        QVERIFY(w.toggleQueue()); // closes
        QCOMPARE(w.active(), 2);
    }

    // Hiding the Queue remembers its place (axis, side, share, neighbour) and showing it puts it back there.
    void panelQueueComesBackWhereItWasSideBySide() {
        Workspace w;
        w.splitArea(1, "row");
        QVERIFY(w.showView(2, "queue"));
        w.resizeBorder({}, 0, -100, 1000); // Graph 0.4, Queue 0.6
        const QString before = shape(w);
        QVERIFY(w.toggleQueue());
        QCOMPARE(w.queueArea(), 0);
        QCOMPARE(w.count(), 1);
        QVERIFY(w.toggleQueue());
        QCOMPARE(shape(w), before);
        // On the start side too, inside a branch of three, beside an area that is not the first.
        QVERIFY(w.closeArea(2));
        w.splitArea(1, "row");
        w.splitArea(2, "row");
        QVERIFY(w.showView(2, "queue"));
        w.resizeBorder({}, 0, -200, 1000);
        const QString three = shape(w);
        QVERIFY(w.toggleQueue());
        QCOMPARE(w.count(), 2);
        QVERIFY(w.toggleQueue());
        QCOMPARE(shape(w), three);
    }

    void panelQueueComesBackAsABottomSplitToo() {
        Workspace w;
        w.setBodySize(QSizeF(1000, 800));
        w.splitArea(1, "column");
        QVERIFY(w.showView(2, "queue"));
        w.resizeBorder({}, 0, -160, 800);
        const QString before = shape(w);
        QVERIFY(w.toggleQueue());
        QVERIFY(w.toggleQueue());
        QCOMPARE(shape(w), before);
    }

    void panelQueueNeverShownOpensAtTheDefaultAndAGoneNeighbourFallsBack() {
        Workspace w;
        w.splitArea(1, "row"); // area 2 is a Canvas, the Graph is active
        w.setActive(1);
        QVERIFY(w.toggleQueue());
        QCOMPARE(int(w.areaTree().root().children[0].axis), int(AreaAxis::Column)); // the default: below the active area
        // Queue to the right of area 2 (inside the first area's place), then its neighbour goes.
        QVERIFY(w.closeArea(w.queueArea()));
        w.splitArea(2, "row");
        QVERIFY(w.showView(3, "queue"));
        QVERIFY(w.toggleQueue()); // remembers area 2
        QVERIFY(w.closeArea(2));
        w.setActive(1);
        QVERIFY(w.toggleQueue());
        QCOMPARE(w.viewOf(w.queueArea()), QString("queue"));
        const AreaTree::Node &branch = w.areaTree().root();
        QCOMPARE(int(branch.axis), int(AreaAxis::Column));
        QVERIFY(qAbs(branch.children[1].size - Workspace::kQueueShare) < 1e-9);
    }

    void panelQueueRemembersItsPlaceInTheLayoutFile() {
        QString shown;
        {
            Workspace w(file());
            w.splitArea(1, "row"); // so hiding the Queue leaves a layout that is kept
            w.splitArea(2, "column"); // row [1, column [2, 3]]
            QVERIFY(w.showView(3, "queue"));
            QVERIFY(w.resizeBorder({1}, 0, -100, 1000));
            shown = shape(w);
            QVERIFY(w.toggleQueue());
        }
        Workspace again(file());
        again.restore();
        QCOMPARE(again.queueArea(), 0);
        const QString hidden = shape(again);
        QVERIFY(again.toggleQueue());
        QCOMPARE(shape(again), shown);
        QVERIFY(again.toggleQueue());
        QCOMPARE(shape(again), hidden);
        QVERIFY(!readFile(file()).isEmpty());
    }

    // Hiding the Queue back to the default window (one Graph) used to delete the layout file and its place; a Queue hidden
    // through its area's view menu or close button remembered nothing.
    void theQueuePlaceSurvivesADefaultWindowAndEveryWayOfHidingTheQueue() {
        QString before;
        {
            Workspace w(file());
            w.setBodySize(QSizeF(1000, 800));
            QVERIFY(w.toggleQueue());
            w.resizeBorder({}, 0, -160, 800);
            before = shape(w);
            QVERIFY(w.toggleQueue()); // the window is the default again
            w.flush();
            QVERIFY(w.toggleQueue());
            QCOMPARE(shape(w), before);
            QVERIFY(w.showView(w.queueArea(), "canvas")); // the view menu hides it
            QCOMPARE(w.queueArea(), 0);
            QVERIFY(w.closeArea(2) || w.count() == 1);
        }
        Workspace again(file());
        again.setBodySize(QSizeF(1000, 800));
        again.restore();
        QVERIFY(again.toggleQueue());
        QCOMPARE(shape(again), before);
    }

    void panelQueueSaysSoWhenTheAreaIsTooSmallToSplit() {
        Workspace w;
        QSignalSpy message(&w, &Workspace::message);
        w.setBodySize(QSizeF(1000, 230)); // Graph 120 + Queue 120 = 240 tall
        QVERIFY(!w.toggleQueue());
        QCOMPARE(w.count(), 1);
        QCOMPARE(message.count(), 1);
        QVERIFY(!message.first().first().toString().isEmpty());
        w.setBodySize(QSizeF(1000, 240));
        QVERIFY(w.toggleQueue());
        QCOMPARE(message.count(), 1);
    }

    void closingTheGraphsAreaJustClosesItAndShowViewBringsTheGraphBack() {
        Workspace w;
        w.splitArea(1, "row");
        QVERIFY(w.closeArea(1)); // the Graph's area: nothing takes the Graph
        QCOMPARE(w.count(), 1);
        QCOMPARE(w.viewOf(2), QString("canvas"));
        QCOMPARE(w.graphArea(), 0);
        QCOMPARE(w.active(), 2);
        QVERIFY(!w.closeArea(2)); // the only area
        // With no Graph the commands fall back to the active area, and toggle-app gives the App to it.
        QVERIFY(w.toggleApp());
        QCOMPARE(w.viewOf(2), QString("app"));
        QVERIFY(w.requestApp(false));
        QCOMPARE(w.viewOf(2), QString("graph"));
        QCOMPARE(w.graphArea(), 2);
        // The Graph comes back in any area, the active one when asked by the command.
        QVERIFY(w.showView(2, "canvas"));
        w.splitArea(2, "column");
        QCOMPARE(w.graphArea(), 0);
        QVERIFY(w.showView(3, "graph"));
        QCOMPARE(w.graphArea(), 3);
        QCOMPARE(w.viewOf(2), QString("canvas"));
    }

    void backToOneGraphAreaRemovesTheFile() {
        Workspace w(file());
        w.splitArea(1, "row");
        w.flush();
        QVERIFY(QFile::exists(file()));
        QVERIFY(w.closeArea(2));
        QVERIFY(!QFile::exists(file()));
        w.splitArea(1, "column");
        w.reset();
        QCOMPARE(w.count(), 1);
        QVERIFY(!QFile::exists(file()));
        w.flush();
        QVERIFY(!QFile::exists(file()));
    }

    void anEqualizedBorderSharesEvenlyAndASecondTimeChangesNothing() {
        Workspace w;
        w.splitArea(1, "row");
        QVERIFY(w.resizeBorder({}, 0, 100, 1000));
        QVERIFY(w.equalizeBorder({}, 0));
        QVERIFY(qAbs(w.areaTree().root().children[0].size - 0.5) < 1e-9);
        QVERIFY(!w.equalizeBorder({}, 0));
    }

    void theAreaStateIsKeptOnlyWhenItChanges() {
        Workspace w;
        w.splitArea(1, "row");
        QSignalSpy changed(&w, &Workspace::changed);
        QVERIFY(w.setAreaState(2, {{"canvasId", "c1"}}));
        QVERIFY(!w.setAreaState(2, {{"canvasId", "c1"}}));
        QVERIFY(!w.setAreaState(9, {{"canvasId", "c1"}}));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(w.areaState(2).value("canvasId").toString(), QString("c1"));
    }

    void aKeptLayoutComesBackWithItsStates() {
        {
            Workspace w(file());
            w.splitArea(1, "row");
            w.setAreaState(2, {{"canvasId", "c1"}});
            w.resizeBorder({}, 0, -100, 1000);
        } // written at the end
        Workspace again(file());
        QSignalSpy messages(&again, &Workspace::message);
        again.restore();
        QCOMPARE(again.count(), 2);
        QCOMPARE(again.viewOf(2), QString("canvas"));
        QCOMPARE(again.areaState(2).value("canvasId").toString(), QString("c1"));
        QVERIFY(qAbs(again.areaTree().root().children[0].size - 0.4) < 1e-9);
        QCOMPARE(again.active(), 1); // the Graph's: the active area is not kept
        QCOMPARE(messages.count(), 0);
    }

    void aDamagedFileGivesTheDefaultAndIsKeptAsBad_data() {
        QTest::addColumn<QByteArray>("bytes");
        QTest::newRow("not json") << QByteArray("{\"format\": 1, \"root\":");
        QTest::newRow("another format") << QByteArray(R"({"format": 2, "root": {"type": "leaf", "area": 1, "view": "graph"}})");
        QTest::newRow("a bad tree") << QByteArray(R"({"format": 1, "root": {"type": "leaf", "area": -1, "view": "graph"}})");
        QTest::newRow("too large") << QByteArray(Workspace::kMaxFileSize + 1, ' ');
    }
    void aDamagedFileGivesTheDefaultAndIsKeptAsBad() {
        QFETCH(QByteArray, bytes);
        writeFile(file(), bytes);
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("^workspace: .*workspaces.json"));
        Workspace w(file());
        QSignalSpy messages(&w, &Workspace::message);
        w.restore();
        QCOMPARE(w.count(), 1);
        QCOMPARE(w.viewOf(1), QString("graph"));
        QCOMPARE(messages.count(), 1);
        QVERIFY(messages.first().first().toString().contains("workspaces.json.bad"));
        QVERIFY(!QFile::exists(file()));
        QCOMPARE(readFile(file() + ".bad"), bytes);
    }

    void aLayoutWithoutTheGraphStaysWithoutIt() {
        writeFile(file(), R"({"format": 1, "root": {"type": "branch", "axis": "row", "children": [
            {"size": 0.5, "node": {"type": "leaf", "area": 4, "view": "canvas", "state": {"canvas": {"canvasId": "c1"}}}},
            {"size": 0.5, "node": {"type": "leaf", "area": 7, "view": "storyboard"}}]}})");
        Workspace w(file());
        w.restore();
        QCOMPARE(w.viewOf(4), QString("canvas"));
        QCOMPARE(w.graphArea(), 0); // the Graph is hidden, not forced into an area
        QCOMPARE(w.viewOf(7), QString("storyboard")); // a newer build's view is kept
        QCOMPARE(w.areaTree().area(4)->state.value("canvas").toObject().value("canvasId").toString(), QString("c1"));
        QCOMPARE(w.active(), 4);
        // A second Graph shows a Canvas.
        writeFile(file(), R"({"format": 1, "root": {"type": "branch", "axis": "column", "children": [
            {"size": 0.5, "node": {"type": "leaf", "area": 1, "view": "graph"}},
            {"size": 0.5, "node": {"type": "leaf", "area": 2, "view": "graph"}}]}})");
        Workspace twice(file());
        twice.restore();
        QCOMPARE(twice.viewOf(1), QString("graph"));
        QCOMPARE(twice.viewOf(2), QString("canvas"));
    }

    void theCommandsActOnTheActiveArea() {
        CommandRegistry commands;
        Workspace w;
        w.registerCommands(commands);
        QCOMPARE(commands.keys("area.split-row"), QStringList({"Ctrl+\\"}));
        QCOMPARE(commands.keys("area.split-column"), QStringList({"Ctrl+Alt+\\"}));
        QCOMPARE(commands.keys("area.close"), QStringList({"Ctrl+Alt+W"}));
        QCOMPARE(commands.keys("area.view-graph"), QStringList({"Ctrl+Alt+G"}));
        QCOMPARE(commands.keys("area.view-canvas"), QStringList({"Ctrl+Alt+C"}));
        QVERIFY(commands.keys("view.reset-layout").isEmpty());
        // One area: only the splits can run.
        QVERIFY(commands.isEnabled("area.split-row"));
        QVERIFY(!commands.isEnabled("area.close"));
        QVERIFY(commands.isEnabled("area.view-canvas")); // the Graph's area may show a Canvas
        QVERIFY(!commands.isEnabled("view.reset-layout"));
        QVERIFY(commands.entry("area.view-graph").value("checked").toBool());
        QVERIFY(commands.triggerKey("Ctrl+\\"));
        QCOMPARE(w.count(), 2);
        QCOMPARE(w.active(), 2);
        QVERIFY(commands.entry("area.view-canvas").value("checked").toBool());
        QVERIFY(commands.trigger("area.view-graph")); // moves the Graph into the active area
        QCOMPARE(w.graphArea(), 2);
        QVERIFY(commands.trigger("area.split-column"));
        QCOMPARE(w.count(), 3);
        QCOMPARE(w.viewOf(3), QString("canvas"));
        w.setActive(9); // not an area: stays
        QCOMPARE(w.active(), 3);
        QVERIFY(commands.trigger("area.close"));
        QCOMPARE(w.count(), 2);
        QVERIFY(commands.trigger("view.reset-layout"));
        QCOMPARE(root(w), root(Workspace()));
    }

    // The window's Edit > Undo and Redo do what their key does over the active area: over a Canvas area the Canvas view's own
    // step, else the Graph's (the review of the menus, 2026-12-02, finding 1). A key keeps going to the Graph's handler: Ctrl+Z over a
    // Canvas view is the view's own `canvas-view.undo`, chosen by the pointer, not by the active area.
    void theWindowsUndoAndRedoRowsFollowTheActiveArea() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        int graphUndone = 0, graphRedone = 0;
        bool graphCanUndo = false;
        QVERIFY(commands.setHandler("edit.undo", [&] { ++graphUndone; }));
        QVERIFY(commands.setHandler("edit.redo", [&] { ++graphRedone; }));
        QVERIFY(commands.setEnabledWhen("edit.undo", [&] { return graphCanUndo; }));
        Workspace w;
        w.registerCommands(commands);
        QSignalSpy asked(&w, &Workspace::canvasEditRequested);
        // The Graph is the active area: the row is the Graph's, off with nothing to undo, as before.
        QVERIFY(!commands.trigger("edit.undo"));
        graphCanUndo = true;
        QVERIFY(commands.trigger("edit.undo"));
        QVERIFY(commands.trigger("edit.redo"));
        QCOMPARE(graphUndone, 1);
        QCOMPARE(graphRedone, 1);
        QCOMPARE(asked.count(), 0);
        // A Canvas area is the active one: the rows ask its view, even with nothing to undo in the Graph. Each is on as the view says: this
        // one has a step to take back and none to bring back.
        graphCanUndo = false;
        QVERIFY(w.splitArea(1, "row") == 2);
        QCOMPARE(w.viewOf(w.active()), QString("canvas"));
        QStringList viewTakes{"canvas-view.undo"};
        w.setCanvasEditProbe(2, [&viewTakes](const QString &command) { return viewTakes.contains(command); });
        QVERIFY(commands.entry("edit.undo").value("enabled").toBool());
        QVERIFY(!commands.entry("edit.redo").value("enabled").toBool());
        QVERIFY(!commands.trigger("edit.redo"));
        QCOMPARE(asked.count(), 0);
        QCOMPARE(graphRedone, 1); // nor was the Graph's Redo
        viewTakes << "canvas-view.redo";
        QVERIFY(commands.trigger("edit.undo"));
        QVERIFY(commands.trigger("edit.redo"));
        QCOMPARE(asked.count(), 2);
        QCOMPARE(asked.at(0).at(0).toInt(), 2);
        QCOMPARE(asked.at(0).at(1).toString(), QString("canvas-view.undo"));
        QCOMPARE(asked.at(1).at(1).toString(), QString("canvas-view.redo"));
        QCOMPARE(graphUndone, 1); // the Graph's step was not taken
        QCOMPARE(graphRedone, 1);
        // The keys are the Graph's handler as ever: the view under the pointer owns Ctrl+Z through its own context.
        QVERIFY(commands.run("edit.undo"));
        QCOMPARE(graphUndone, 2);
        // The view has nothing to take back: the row is dimmed, though the Graph could undo, and a click does nothing.
        viewTakes.clear();
        graphCanUndo = true;
        QVERIFY(!commands.entry("edit.undo").value("enabled").toBool());
        QVERIFY(!commands.trigger("edit.undo"));
        QCOMPARE(asked.count(), 2);
        graphCanUndo = false;
        // The Graph's area is active again: the rows are the Graph's.
        w.setActive(1);
        QVERIFY(!commands.entry("edit.undo").value("enabled").toBool());
        graphCanUndo = true;
        QVERIFY(commands.trigger("edit.undo"));
        QCOMPARE(graphUndone, 3);
        QCOMPARE(asked.count(), 2);
    }

    // Cut, Copy and Paste of the window's Edit menu follow the active area as Undo and Redo do: over a Canvas area the Canvas view's own
    // command (what its Edit menu runs), never the hidden Graph's; the keys stay the Graph's handler.
    void theWindowsCutCopyAndPasteRowsFollowTheActiveArea() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        QStringList graph;
        commands.setContextActive("canvas", true);
        for (const char *id : {"edit.cut", "edit.copy", "edit.paste"}) {
            QVERIFY(commands.setHandler(id, [&graph, id] { graph << id; }));
            QVERIFY(commands.setEnabledWhen(id, [] { return true; }));
        }
        Workspace w;
        w.registerCommands(commands);
        QSignalSpy asked(&w, &Workspace::canvasEditRequested);
        // The Graph is the active area: the rows are the Graph's.
        for (const char *id : {"edit.cut", "edit.copy", "edit.paste"})
            QVERIFY(commands.trigger(id));
        QCOMPARE(graph, (QStringList{"edit.cut", "edit.copy", "edit.paste"}));
        QCOMPARE(asked.count(), 0);
        // A Canvas area is the active one: each row asks its view for the command its own Edit menu runs, and is on only when the view says so
        // (Paste: with a picture on the clipboard; the view says no, and nothing is pasted into the hidden Graph either).
        QVERIFY(w.splitArea(1, "row") == 2);
        QCOMPARE(w.viewOf(w.active()), QString("canvas"));
        QStringList viewTakes;
        w.setCanvasEditProbe(2, [&viewTakes](const QString &command) { return viewTakes.contains(command); });
        for (const char *id : {"edit.cut", "edit.copy", "edit.paste"}) {
            QVERIFY(!commands.entry(id).value("enabled").toBool());
            QVERIFY(!commands.trigger(id));
        }
        QCOMPARE(graph.size(), 3);
        QCOMPARE(asked.count(), 0);
        viewTakes = {"canvas-view.cut", "canvas-view.copy", "canvas-view.paste-layer"};
        for (const char *id : {"edit.cut", "edit.copy", "edit.paste"}) {
            QVERIFY(commands.entry(id).value("enabled").toBool());
            QVERIFY(commands.trigger(id));
        }
        QCOMPARE(graph.size(), 3);
        QCOMPARE(asked.count(), 3);
        QCOMPARE(asked.at(0).at(1).toString(), QString("canvas-view.cut"));
        QCOMPARE(asked.at(1).at(1).toString(), QString("canvas-view.copy"));
        QCOMPARE(asked.at(2).at(1).toString(), QString("canvas-view.paste-layer"));
        QCOMPARE(asked.at(2).at(0).toInt(), 2);
        // A key is the handler, as ever; the Graph's own command is reachable by triggerOwn, whatever the route.
        QVERIFY(commands.run("edit.copy"));
        QVERIFY(commands.triggerOwn("edit.paste"));
        QCOMPARE(graph.size(), 5);
        QCOMPARE(asked.count(), 3);
    }
};

QTEST_GUILESS_MAIN(TestWorkspace)
#include "test_workspace.moc"
