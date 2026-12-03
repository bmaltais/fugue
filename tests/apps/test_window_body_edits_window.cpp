// What reaches the document while a body covers the graph (apps/window_view.h), in the real window (offscreen): a file dropped on
// No app yet, undo and redo (the keys, the Edit menu and the Canvas view's own), the graph the app would run, the builder's
// pick, a split and its way back, and a node sent to a graph no area shows. The window and its cases' tabs: window_body_window.h.

#include <QBuffer>
#include <QClipboard>
#include <QSignalSpy>
#include <QUndoStack>
#include <QtTest>

#include "../test_shard.h"
#include "engine/canvas_store.h"
#include "engine/embed.h"
#include "engine/queue.h"
#include "window_body_window.h"

using namespace canvas_test;
using namespace fugue;
using namespace window_body;

namespace {

// Two pictures: one with nothing in it, one with the workflow `appJson` (a Fugue output). And a workflow's file.
struct Pictures {
    QTemporaryDir dir;
    QString plain = dir.filePath("plain.png");
    QString output = dir.filePath("output.png");
    QString flow = dir.filePath("plain.fugue");
    Pictures() {
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        image.save(plain);
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        QFile file(output);
        if (file.open(QIODevice::WriteOnly))
            file.write(pngWithWorkflow(png, appJson).value());
        QFile workflow(flow);
        if (workflow.open(QIODevice::WriteOnly))
            workflow.write(plainJson());
    }
};

QByteArray pictureApp() {
    return R"({"fugue": 1,
  "app": {"format": 1, "title": "Pictures", "defaultView": "app",
          "inputs": [{"role": "image", "targets": ["load.file"], "label": "Picture"}, {"role": "image", "name": "second", "targets": ["other.file"], "label": "Second"}],
          "outputs": [{"node": "save"}]},
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {}},
    "other": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}}}})";
}

const char *const calcJson = R"({"fugue": 1, "graph": {"nodes": {
    "calc": {"type": "fugue/expression", "version": "1.0.0", "inputs": {"formula": "1 + 1"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "calc.number"}}}}}})";

// The same graph with an app block over it.
const char *const calcAppJson = R"({"fugue": 1,
  "app": {"format": 1, "title": "Calc", "defaultView": "app", "inputs": [{"role": "prompt", "targets": ["calc.formula"], "label": "Formula"}],
          "outputs": [{"node": "show"}]},
  "graph": {"nodes": {
    "calc": {"type": "fugue/expression", "version": "1.0.0", "inputs": {"formula": "1 + 1"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "calc.number"}}}}}})";

} // namespace

class TestWindowBodyEditsWindow : public Test {
    Q_OBJECT

    Pictures m_pictures;

    QString tabId() { return app().workflows.tabs().at(app().workflows.current()).toMap().value("id").toString(); }
    QJsonObject node(const QString &id) { return app().model.document().toJson().value("graph")["nodes"][id].toObject(); }
    QString promptOf(const Document &document) { return document.graph.nodes.value("encode").inputs.value("prompt").literal().toString(); }
    void edit(const QString &words) { QCOMPARE(app().model.widgets()->setText("encode", "prompt", words), QString()); }
    void noTextField() { row("graph")->forceActiveFocus(Qt::TabFocusReason); }
    // Over a tab of a plain graph with a Load Image under the middle of its view.
    void startOverALoadImage(QString *load) {
        start(plainJson());
        QTRY_VERIFY(app().canvas->isVisible());
        QTRY_VERIFY(app().canvas->property("autoFramed").toBool()); // fitted, so it moves no more
        const QPointF middle(app().canvas->width() / 2, app().canvas->height() / 2);
        const QPointF world = (middle - app().pan()) / app().zoom();
        *load = app().model.addNode("fugue/load-image", world.x() - 20, world.y() - 20);
        QVERIFY(!load->isEmpty());
        QCOMPARE(app().model.nodeAt(world.x(), world.y()), *load);
    }
    // No app yet over the tab: the graph is under it, out of sight.
    void coverWithNoApp() {
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
    }

private slots:
    void initTestCase() { openWindow(); }
    void cleanupTestCase() { shutWindow(); }

    // --- drops ---

    // A Fugue output opens as itself, never as the picture of a Load Image that happens to lie under the pointer, out of sight.
    void aDroppedOutputOpensAsItselfWhateverLiesUnderThePointer() {
        QString load;
        startOverALoadImage(&load);
        const QString covered = tabId();
        const int at = app().workflows.current();
        const QPoint middle = centerOf(app().canvas);
        coverWithNoApp();
        drop({m_pictures.output}, middle);
        QTRY_VERIFY(find("appPage")); // the output's own view, in a tab of its own
        QVERIFY(tabId() != covered);
        app().workflows.setProperty("current", at);
        QCOMPARE(node(load).value("inputs").toObject(), QJsonObject());
    }
    // A picture brings the graph and becomes a node of its own: nobody aimed at the Load Image in the middle of the view.
    void aDroppedPictureIsANodeOfItsOwnWhenTheGraphWasBrought() {
        QString load;
        startOverALoadImage(&load);
        const int before = nodes(), at = app().workflows.current();
        const QPoint middle = centerOf(app().canvas);
        coverWithNoApp();
        drop({m_pictures.plain, m_pictures.output}, middle); // and the output beside it opens as itself
        QTRY_VERIFY(find("appPage"));
        app().workflows.setProperty("current", at);
        QTRY_VERIFY(app().canvas->isVisible());
        QCOMPARE(nodes(), before + 1);
        QCOMPARE(node(load).value("inputs").toObject(), QJsonObject());
    }
    // On the graph a drop is aimed: the Load Image under the pointer takes the picture, a Fugue output's too.
    void aDropOnTheGraphIsTheLoadImagesUnderThePointer() {
        QString load;
        startOverALoadImage(&load);
        const int before = nodes();
        const QString tab = tabId();
        drop({m_pictures.output}, centerOf(app().canvas));
        QTRY_VERIFY(!node(load).value("inputs").toObject().isEmpty());
        QCOMPARE(nodes(), before);
        QCOMPARE(tabId(), tab);
    }
    // The App page's drops are the page's: the field's own, and beside it the form's first picture. The graph is left alone.
    void aDropOnTheAppPageIsTheFormsPicture_data() {
        QTest::addColumn<bool>("output");
        QTest::newRow("picture") << false;
        QTest::newRow("output with a workflow") << true;
    }
    void aDropOnTheAppPageIsTheFormsPicture() {
        QFETCH(bool, output);
        start(pictureApp());
        QTRY_VERIFY(find("appImageInput-second"));
        const QJsonObject before = app().model.document().toJson().value("graph").toObject();
        const QString tab = tabId(), file = output ? m_pictures.output : m_pictures.plain;
        app().window->grabWindow(); // the page is laid out
        QQuickItem *field = find("appImageInput-second");
        drop({file}, centerOf(field));
        QTRY_VERIFY(!rig().view.valueOf("second").toString().isEmpty());
        QTest::qWait(150); // the page's drop and the window's, were they given this one too, act a moment later
        QVERIFY(rig().view.valueOf("image").toString().isEmpty());
        // Beside the fields: the first picture input.
        QQuickItem *page = find("appPage");
        drop({file}, page->mapToScene(QPointF(page->width() / 3, page->height() / 2)).toPoint());
        QTRY_VERIFY(!rig().view.valueOf("image").toString().isEmpty());
        QTest::qWait(150); // the window's own drop, were it given this one too, brings the graph a moment later
        QVERIFY(find("appPage"));
        QCOMPARE(tabId(), tab);
        QCOMPARE(app().model.document().toJson().value("graph").toObject(), before);
    }

    // An app with no picture input: nothing dropped on its page is the form's, so the window takes it as on the graph. A plain picture
    // is a node of this graph, which is shown; an output and a workflow open in a tab of their own.
    void aFileDroppedOnAnAppWithNoPictureFieldIsTheWindows_data() {
        QTest::addColumn<QString>("file");
        QTest::addColumn<bool>("opens");
        QTest::newRow("picture") << m_pictures.plain << false;
        QTest::newRow("output with a workflow") << m_pictures.output << true;
        QTest::newRow("workflow") << m_pictures.flow << true;
    }
    void aFileDroppedOnAnAppWithNoPictureFieldIsTheWindows() {
        QFETCH(QString, file);
        QFETCH(bool, opens);
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        const QString tab = tabId();
        const int before = nodes();
        app().window->grabWindow(); // the page is laid out
        QQuickItem *page = find("appPage");
        drop({file}, page->mapToScene(QPointF(page->width() / 3, page->height() / 2)).toPoint());
        if (opens) {
            QTRY_VERIFY(tabId() != tab);
        } else {
            QTRY_VERIFY(app().canvas->isVisible());
            QTRY_COMPARE(nodes(), before + 1);
            QCOMPARE(tabId(), tab);
        }
    }
    // A picture field's own well has the page's rule, for its own field: pictures are the field's (the first of several, an output as a
    // picture), anything else is the window's, a picture beside it too.
    void aDropOnAPictureFieldsWell_data() {
        QTest::addColumn<QStringList>("files");
        QTest::addColumn<bool>("taken");
        QTest::newRow("picture") << QStringList{m_pictures.plain} << true;
        QTest::newRow("output with a workflow") << QStringList{m_pictures.output} << true;
        QTest::newRow("two pictures") << QStringList{m_pictures.plain, m_pictures.output} << true;
        QTest::newRow("workflow") << QStringList{m_pictures.flow} << false;
        QTest::newRow("picture and workflow") << QStringList{m_pictures.plain, m_pictures.flow} << false;
    }
    void aDropOnAPictureFieldsWell() {
        QFETCH(QStringList, files);
        QFETCH(bool, taken);
        start(pictureApp());
        QTRY_VERIFY(find("appInput-second"));
        const QString tab = tabId();
        const int at = app().workflows.current(), before = nodes();
        app().window->grabWindow(); // the page is laid out
        drop(files, centerOf(find("appInput-second")));
        if (!taken) {
            QTRY_VERIFY(tabId() != tab);
            app().workflows.setProperty("current", at);
            QCOMPARE(nodes(), before + int(files.size()) - 1);
            QVERIFY(rig().view.valueOf("second").toString().isEmpty());
            return;
        }
        QTRY_VERIFY(!rig().view.valueOf("second").toString().isEmpty());
        QVERIFY(QFileInfo(rig().view.valueOf("second").toString()).fileName().startsWith(QFileInfo(files.first()).completeBaseName()));
        QTest::qWait(150); // the page's drop and the window's, were they given this one too, act a moment later
        QVERIFY(rig().view.valueOf("image").toString().isEmpty());
        QCOMPARE(tabId(), tab);
        QCOMPARE(nodes(), before);
    }

    // A workflow file is not the form's: it opens as itself, in a tab of its own.
    void aWorkflowDroppedOnTheAppPageOpensAsItself() {
        start(pictureApp());
        QTRY_VERIFY(find("appImageInput-second"));
        const QString tab = tabId();
        QQuickItem *page = find("appPage");
        app().window->grabWindow(); // the page is laid out
        drop({m_pictures.flow}, page->mapToScene(QPointF(page->width() / 3, page->height() / 2)).toPoint());
        QTRY_VERIFY(tabId() != tab);
        QTRY_VERIFY(app().canvas->isVisible());
    }
    // A picture dropped on a Canvas area of a split is the Canvas view's own (a layer, canvasViewDropArea): the Graph takes no node of it.
    void aPictureDroppedOnACanvasAreaIsTheCanvasViews() {
        mask::PaintDocument picture(256, 256);
        picture.addLayer(mask::LayerKind::Paint, "Base");
        const auto made = canvas::CanvasStore::forSession().create("Dropped on", picture, "new");
        QVERIFY(made);
        start(plainJson());
        split();
        app().workspace.showView(app().workspace.active(), "canvas"); // the new area may be one already
        QVERIFY(app().workspace.canvasArea() > 0);
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = find("canvasViewDropArea")) && area->isEnabled() && area->width() > 50);
        const int before = nodes();
        app().window->grabWindow();
        drop({m_pictures.plain}, centerOf(area));
        QTRY_VERIFY(canvas::CanvasStore::forSession().info(made->id)->head != made->head);
        QCOMPARE(nodes(), before);
        app().commands.run("view.reset-layout");
    }

    // --- undo and redo ---

    // With the Graph hidden its steps are seen only where a Canvas area follows a Region node (the region is the document's): a free
    // Canvas area shows none, so Ctrl+Z away from its picture takes back nothing of the Graph (the review of the menus, 2026-12-02).
    void aHiddenGraphsStepIsUndoneOnlyWhereACanvasAreaFollowsARegion() {
        for (const bool region : {false, true}) {
            QJsonObject json = QJsonDocument::fromJson(plainJson()).object();
            if (region) {
                QJsonObject graph = json.value("graph").toObject(), nodes = graph.value("nodes").toObject();
                nodes.insert("region", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}});
                graph.insert("nodes", nodes);
                json.insert("graph", graph);
            }
            start(QJsonDocument(json).toJson());
            QVERIFY(!app().model.addNode("fugue/load-image", 0, 0).isEmpty());
            const int before = nodes();
            split();
            QVERIFY(app().workspace.showView(app().workspace.graphArea(), "canvas"));
            QTRY_COMPARE(app().workspace.graphArea(), 0);
            QQuickItem *area = nullptr;
            QTRY_VERIFY((area = find("canvasArea")) != nullptr);
            QTRY_COMPARE(area->property("view").value<QObject *>()->property("followNode").toString(), region ? QString("region") : QString());
            noTextField();
            app().key(Qt::Key_Z, Qt::ControlModifier);
            QCOMPARE(nodes(), region ? before - 1 : before);
            app().commands.run("view.reset-layout");
        }
    }

    // A step of the graph is not taken back, nor brought again, on a body that does not show the graph: by key, by menu, by trigger.
    void aGraphStepIsNotUndoneWhereTheGraphIsNotShown_data() {
        QTest::addColumn<QByteArray>("json");
        QTest::newRow("app page") << QByteArray(appJson);
        QTest::newRow("no app yet") << plainJson();
    }
    void aGraphStepIsNotUndoneWhereTheGraphIsNotShown() {
        QFETCH(QByteArray, json);
        start(json);
        press("sideTab-graph");
        QTRY_VERIFY(app().canvas->isVisible());
        edit("one");
        edit("two");
        app().model.undo(); // one step to undo, one to redo
        press("sideTab-app");
        QTRY_VERIFY(find("appPage") || find("noAppView"));
        noTextField();
        const QByteArray before = app().model.document().save();
        app().key(Qt::Key_Z, Qt::ControlModifier);
        app().key(Qt::Key_Y, Qt::ControlModifier);
        app().key(Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
        for (const char *id : {"edit.undo", "edit.redo"}) {
            QVERIFY2(!app().commands.isEnabled(id), id);
            QVERIFY2(!app().commands.trigger(id), id);
        }
        QCOMPARE(app().model.document().save(), before);
        press("sideTab-graph");
        QTRY_VERIFY(app().canvas->isVisible());
        QVERIFY(app().commands.isEnabled("edit.undo"));
        QVERIFY(app().commands.isEnabled("edit.redo"));
        app().key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(promptOf(app().model.document()), QString("old words"));
    }
    // With a step of the graph on top of the one that made the app, the app's step is under it: off until the graph's is undone there.
    void theStepOnTopDecidesWhetherUndoIsOnOnTheAppPage() {
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        AppBuilder *builder = app().model.appBuilder();
        QVERIFY(builder->begin("Restyle"));
        builder->setTitle("Renamed");
        QVERIFY(builder->apply(false));
        QVERIFY(app().commands.isEnabled("edit.undo"));
        edit("new words");
        QVERIFY(!app().commands.isEnabled("edit.undo"));
        app().model.undo();
        QVERIFY(app().commands.trigger("edit.undo"));
        QCOMPARE(rig().view.title(), QString("Restyle"));
        QVERIFY(app().commands.trigger("edit.redo"));
        QCOMPARE(rig().view.title(), QString("Renamed"));
        QVERIFY(!app().commands.isEnabled("edit.redo")); // the next step is the graph's
    }

    // "Use the files you have" may change a choice of the app block and the nodes in one step: not one to undo where the nodes are unseen.
    void aStepOfTheAppBlockAndTheGraphIsNotUndoneOnTheAppPage() {
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        Document both = app().model.document();
        QJsonObject block = both.extra.value("app").toObject();
        block.insert("title", "Renamed");
        both.extra.insert("app", block);
        both.graph.nodes["encode"].inputs.insert("prompt", InputValue::literal("other words"));
        app().model.commitWhole(both, "Use the files you have");
        QCOMPARE(rig().view.title(), QString("Renamed"));
        QVERIFY(!app().commands.isEnabled("edit.undo"));
        app().model.undo();
        QVERIFY(!app().commands.isEnabled("edit.redo"));
        press("sideTab-graph");
        QTRY_VERIFY(app().canvas->isVisible());
        QVERIFY(app().commands.isEnabled("edit.redo"));
    }

    // --- the graph the app runs ---

    // The App view runs the document as it is, however it changed while the form held a copy, and the form keeps what was typed.
    void theAppRunsTheGraphAsItIsAfterAnUndoAndKeepsWhatWasTyped() {
        start(appJson);
        press("sideTab-graph");
        QTRY_VERIFY(app().canvas->isVisible());
        QCOMPARE(app().model.widgets()->setText("save", "name", "changed"), QString());
        press("sideTab-app");
        QTRY_VERIFY(find("appPage"));
        rig().view.setValue("prompt", "typed words");
        QSignalSpy rebuilt(&rig().view, &AppView::appChanged);
        app().model.undo(); // an undo of any route: the Canvas view's, a split's, a command's
        rig().view.run();
        QCOMPARE(rig().started.size(), 1);
        const Document ran = rig().started.last().document;
        QCOMPARE(ran.graph.nodes.value("save").inputs.value("name").literal().toString(), QString("out"));
        QCOMPARE(promptOf(ran), QString("typed words"));
        QCOMPARE(rig().view.valueOf("prompt").toString(), QString("typed words"));
        QCOMPARE(rebuilt.size(), 0); // nothing the form shows changed: it is not made again under the keyboard
    }
    // What the form shows follows too: an input nobody typed in has the workflow's own value.
    void theFormShowsTheWorkflowsOwnValueAsItIsNow() {
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        QCOMPARE(rig().view.valueOf("prompt").toString(), QString("old words"));
        edit("other words");
        QCOMPARE(rig().view.valueOf("prompt").toString(), QString("other words"));
        app().model.undo();
        QCOMPARE(rig().view.valueOf("prompt").toString(), QString("old words"));
    }
    // In a split the Graph is edited beside the form: the next run takes it, one that starts with no press in the App's area (Live) too.
    void aLiveRunFromASplitTakesTheEditsMadeBesideIt() {
        start(appJson);
        split();
        QVERIFY(app().workspace.showView(app().workspace.active(), "app"));
        QTRY_VERIFY(find("appPage"));
        const int appArea = app().workspace.active();
        app().workspace.setActive(app().workspace.graphArea());
        QTRY_VERIFY(!rig().view.shown()); // the Graph's area is the active one, so the form is not refreshed by the edit itself
        QCOMPARE(app().model.widgets()->setText("save", "name", "beside"), QString());
        rig().view.setLiveMode("live");
        rig().view.setValue("prompt", "typed words");
        QTRY_COMPARE(rig().started.size(), 1); // by itself, once the form has been still
        QVERIFY(rig().started.last().live);
        rig().view.setLiveMode("off");
        QCOMPARE(rig().started.last().document.graph.nodes.value("save").inputs.value("name").literal().toString(), QString("beside"));
        // The Edit menu's undo in the App's area, with the Graph in sight.
        app().workspace.setActive(appArea);
        QVERIFY(app().commands.trigger("edit.undo"));
        rig().view.run();
        QCOMPARE(rig().started.last().document.graph.nodes.value("save").inputs.value("name").literal().toString(), QString("out"));
        app().commands.run("view.reset-layout");
    }

    // Saved for the first time, or elsewhere: the app's runs name the file they are of.
    void theAppsRunNamesTheFileOnceItIsSaved() {
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        const QString path = m_pictures.dir.filePath("saved.fugue");
        QVERIFY(app().workflows.saveAs(path));
        rig().view.run();
        QCOMPARE(rig().started.last().workflow, path);
    }

    // --- the Canvas view's undo ---

    // File > Canvas… over No app yet: its region is on screen, so its own undo and redo work, by its menu's command and by its key.
    void theCanvasViewsOwnUndoWorksOverNoAppYet() {
        mask::PaintDocument picture(256, 256);
        picture.addLayer(mask::LayerKind::Paint, "Base");
        const auto made = canvas::CanvasStore::forSession().create("Sketch", picture, "new");
        QVERIFY(made);
        start(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {"region": {"type": "fugue/canvas-region", "version": "1.0.0",
                 "inputs": {"canvas": "%1", "x": 10, "y": 10, "width": 64, "height": 64}}}}})").arg(made->id).toUtf8());
        coverWithNoApp();
        QVERIFY(app().commands.trigger("file.canvas-view"));
        QObject *dialog = nullptr;
        QTRY_VERIFY((dialog = app().window->findChild<QObject *>("canvasViewDialog")) && dialog->property("opened").toBool());
        QObject *view = dialog->property("view").value<QObject *>();
        const auto width = [this] { return app().model.widgets()->regionState("region").value("width").toInt(); };
        QVERIFY(app().model.widgets()->setRegion("region", 10, 10, 128, 64));
        QCOMPARE(width(), 128);
        QVERIFY(QMetaObject::invokeMethod(view, "runTool", Q_ARG(QVariant, "canvas-view.undo")));
        QCOMPARE(width(), 64);
        QVERIFY(QMetaObject::invokeMethod(view, "runTool", Q_ARG(QVariant, "canvas-view.redo")));
        QCOMPARE(width(), 128);
        QQuickItem *surface = qobject_cast<QQuickItem *>(view);
        QTest::mouseMove(app().window, centerOf(surface));
        QTRY_VERIFY(view->property("keysHot").toBool());
        app().key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(width(), 64);
        app().key(Qt::Key_Y, Qt::ControlModifier);
        QTRY_COMPARE(width(), 128);
        QMetaObject::invokeMethod(dialog, "close");
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTest::mouseMove(app().window, QPoint(2, 2));
    }

    // --- the builder's pick ---

    // Click-to-expose was left for another body (This app): Done opens the builder over the view it came from, and Cancel leaves the
    // person there.
    void theBuilderComesBackOverTheViewItCameFrom_data() {
        QTest::addColumn<QByteArray>("json");
        QTest::newRow("plain graph") << plainJson();
        QTest::newRow("app") << QByteArray(appJson);
    }
    void theBuilderComesBackOverTheViewItCameFrom() {
        QFETCH(QByteArray, json);
        const bool plain = json == plainJson();
        start(json);
        QVERIFY(app().commands.trigger(plain ? "app.make" : "app.edit"));
        QObject *dialog = app().window->findChild<QObject *>("appBuilderDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(app().window->findChild<QQuickItem *>("builderPick"), "tapped"));
        QTRY_VERIFY(find("appPickLayer"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView") || find("appPage"));
        press("appPickDone");
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(plain ? app().canvas->isVisible() : find("appPage") != nullptr);
        QVERIFY(!find("noAppView"));
        app().model.appBuilder()->cancel();
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(lit(plain ? "graph" : "app"));
    }

    // --- splits ---

    // No app yet is left by a split: the graph worked on there is what one area shows again.
    void noAppYetDoesNotCoverTheGraphAgainAfterASplit() {
        startOnNoApp();
        split();
        QVERIFY(!app().model.addNode("fugue/save-image", 60, 80).isEmpty());
        app().commands.run("view.reset-layout");
        QTRY_VERIFY(!find("areaHost"));
        QTRY_VERIFY(app().canvas->isVisible());
        QVERIFY(!find("noAppView"));
        QVERIFY(lit("graph"));
    }
    // The App's area active, the Graph beside it: only undo, redo and paste are the window's; Ctrl+A and Ctrl+C are not the Graph's.
    void onlyUndoRedoAndPasteAreLiveInTheAppsAreaOfASplit() {
        start(appJson);
        split();
        QVERIFY(app().workspace.showView(app().workspace.active(), "app"));
        QTRY_VERIFY(find("appPage"));
        QTRY_VERIFY(app().canvas->isVisible());
        app().model.select({"encode"});
        noTextField();
        QGuiApplication::clipboard()->setText("mine");
        app().key(Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("mine"));
        app().key(Qt::Key_X, Qt::ControlModifier);
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("mine"));
        app().key(Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(app().model.selectedIds(), QStringList{"encode"});
        edit("new words"); // seen in the Graph, so taken back with the key
        app().key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(promptOf(app().model.document()), QString("old words"));
        app().commands.run("view.reset-layout");
    }

    // --- runs ---

    // Each case names the App's run of its own: the view finds a run's tab by its id, so a name another case's tab still holds would
    // take the events (a run started or cancelled there leaves its id on the tab), and "running" would never reach this case's tab.
    // Run > Cancel on a surface that is shown is that surface's own run: Escape on the App page leaves the graph's run alone.
    void escapeOnTheAppPageCancelsTheAppsRunAndNotTheGraphs() {
        start(calcJson);
        Lock held(rig().setup.lockPath); // another Fugue has the GPU: the run waits
        QVERIFY(held.tryAcquire());
        rig().runs.start(false);
        QVERIFY(rig().runs.busy());
        QVERIFY(app().workflows.openText(appJson));
        QTRY_VERIFY(find("appPage"));
        noTextField();
        app().key(Qt::Key_Escape); // no run of the app's: nothing to cancel
        QTest::qWait(150);
        QVERIFY(rig().runs.busy());
        rig().runId = "escape-app-run";
        rig().view.run();
        app().key(Qt::Key_Escape);
        QTRY_COMPARE(rig().cancelled, QStringList{"escape-app-run"});
        QVERIFY(rig().runs.busy());
        rig().runs.cancel();
        QTRY_VERIFY(!rig().runs.busy());
    }
    // ... and on the graph of an app whose own run goes, it is the graph's, and Live stays on.
    void cancelOnTheGraphLeavesTheAppsRunAlone() {
        start(appJson);
        rig().runId = "graph-cancel-app-run";
        rig().view.setLiveMode("live");
        rig().view.run();
        rig().view.onEvent("graph-cancel-app-run", {{"event", "run.started"}});
        QCOMPARE(rig().view.status(), QString("running"));
        press("sideTab-graph");
        QTRY_VERIFY(app().canvas->isVisible());
        app().commands.setContextActive("run", true); // a run of the graph waits
        QVERIFY(app().commands.trigger("run.cancel"));
        QCOMPARE(rig().cancelled, QStringList());
        QCOMPARE(rig().view.liveMode(), QString("live"));
        app().commands.setContextActive("run", false);
    }
    // Under No app yet, where neither shows, it is the run that goes, whichever surface started it.
    void cancelUnderNoAppYetIsTheRunsThatGoes() {
        start(calcJson);
        Lock held(rig().setup.lockPath);
        QVERIFY(held.tryAcquire());
        rig().runs.start(false);
        QVERIFY(rig().runs.busy());
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
        QVERIFY(app().commands.trigger("run.cancel"));
        QTRY_VERIFY(!rig().runs.busy());
    }
    // The App's own run is the one Escape cancels under No app yet only when no graph run goes in the window, whichever tab it is of: the
    // shown tab's own graph run waits (its pill says so), but a run of another tab goes, and that is the graph's run to cancel.
    void cancelUnderNoAppYetLeavesTheAppsRunWhileAGraphRunOfAnotherTabGoes() {
        start(calcJson);
        Lock held(rig().setup.lockPath);
        QVERIFY(held.tryAcquire());
        rig().runs.start(false);
        QTRY_COMPARE(rig().runs.count(), 1);
        const QString going = rig().runs.runs().first();
        emit rig().service.event(going, {{"event", "run.started"}}); // another tab's run goes, as far as the window knows
        QVERIFY(rig().runs.anyRunning());
        start(calcAppJson);
        rig().runId = "other-tab-app-run";
        rig().view.run();
        rig().view.onEvent("other-tab-app-run", {{"event", "run.started"}});
        QCOMPARE(rig().view.status(), QString("running"));
        rig().runs.start(false); // this tab's graph run: it waits
        QTRY_COMPARE(rig().runs.count(), 2);
        const QString waiting = rig().runs.runs().last();
        QVERIFY(app().model.appBuilder()->begin()); // the app is taken out while its run goes: No app yet, the run still the App's
        QVERIFY(app().model.appBuilder()->removeApp());
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
        QVERIFY(!rig().runs.running()); // the shown tab's own run waits
        QCOMPARE(rig().view.status(), QString("running"));
        QVERIFY(app().commands.trigger("run.cancel"));
        QTRY_COMPARE(rig().runs.count(), 1); // the graph's run went
        QVERIFY(!rig().runs.runs().contains(waiting));
        QCOMPARE(rig().cancelled, QStringList()); // and not the App's
        rig().service.cancel(going);
        QTRY_VERIFY(!rig().runs.busy());
    }
    // --- a node sent to a graph no area shows ---

    // A split in which no area shows the Graph: it is alive and hidden, and what a panel sends to it asks for an area first.
    void splitWithNoGraph() {
        split();
        for (const int id : {1, 2})
            if (app().workspace.viewOf(id) == "graph")
                QVERIFY(app().workspace.showView(id, "app"));
        QTRY_COMPARE(app().workspace.graphArea(), 0);
        QTRY_VERIFY(row("nodes")); // the panels stay beside a split
    }
    // A node asked for in one tab and another tab shown before the graph was laid out: it is never the other tab's.
    void aNodeSentToAHiddenGraphIsNeverAddedToAnotherTab() {
        start(plainJson());
        const int at = app().workflows.current();
        start(plainJson());
        splitWithNoGraph();
        press("sideTab-nodes");
        QTRY_VERIFY(find("nodeLibrary"));
        const int before = nodes();
        QVERIFY(QMetaObject::invokeMethod(find("nodeLibrary"), "nodeActivated", Q_ARG(QString, "fugue/save-image")));
        app().workflows.setProperty("current", at);
        QTest::qWait(250); // the canvas settles in 60 ms
        QCOMPARE(nodes(), before);
        app().commands.run("view.reset-layout");
    }
    // A graph whose view was made for another size (its tab opened in its App view): the node lands in the middle of the view shown.
    void aNodeSentToAGraphNeverLaidOutLandsInTheMiddleOfItsView() {
        start(plainJson());
        app().window->resize(1200, 760);
        QTRY_COMPARE(app().window->width(), 1200);
        start(appJson);
        QTRY_VERIFY(find("appPage"));
        app().window->resize(1500, 900); // while the canvas is hidden
        QTRY_COMPARE(app().window->width(), 1500);
        splitWithNoGraph();
        press("sideTab-nodes");
        QTRY_VERIFY(find("nodeLibrary"));
        const int before = nodes();
        const QStringList were = app().model.document().graph.nodes.keys();
        QVERIFY(QMetaObject::invokeMethod(find("nodeLibrary"), "nodeActivated", Q_ARG(QString, "fugue/save-image")));
        QTRY_COMPARE(nodes(), before + 1);
        QTest::qWait(200); // a view placed late (FugueCanvas, 60 ms) would move it away
        QString added;
        for (const QString &id : app().model.document().graph.nodes.keys())
            if (!were.contains(id))
                added = id;
        QTRY_VERIFY(app().canvas->isVisible());
        const QPointF middle = (QPointF(app().canvas->width() / 2, app().canvas->height() / 2) - app().pan()) / app().zoom();
        const QPointF at = app().model.nodeRect(added).topLeft();
        QVERIFY2((at - middle).manhattanLength() < 4, qPrintable(QString("%1,%2 is not %3,%4").arg(at.x()).arg(at.y()).arg(middle.x()).arg(middle.y())));
        app().commands.run("view.reset-layout");
        app().window->resize(1200, 760);
        QTRY_COMPARE(app().window->width(), 1200);
    }
};

FUGUE_TEST_MAIN(TestWindowBodyEditsWindow, QGuiApplication)
#include "test_window_body_edits_window.moc"
