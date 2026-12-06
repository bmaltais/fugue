// The mask widget on the nodes (#174, spec 14.4): Load Image 1.1 and Paint Mask with the mask editor,
// the mask's undo step, the face with the mask over the picture, and the hollow mask port.
//
// Seam: the real window (Main.qml, offscreen) with CanvasRuns and RunService as main() makes them. A
// picture this test writes feeds a Load Image and a Paint Mask; the editor is opened by a double click
// on Paint Mask's picture and driven by the window's mouse; the mask it saves is read back from its
// file and from the model. With FUGUE_SHOT_DIR set the last test saves the window as pictures.

#include <QImage>
#include <QBuffer>
#include <functional>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>

#include "canvas/mask_layer.h"
#include "canvas/widget_edit.h"
#include "canvas_app.h"
#include "engine/compiler.h"
#include "engine/mask_paint.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

using namespace canvas_test;
using fugue::CanvasRuns;
using fugue::MaskLayer;
using fugue::RunService;
using fugue::RunSetup;

namespace {

QString write(const QString &path, int width, int height) {
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            image.setPixel(x, y, qRgb(40 + x * 180 / width, 90 + y * 100 / height, 150 - x * 90 / width));
    image.save(path, "PNG");
    return path;
}

// load -> paint (Paint Mask) -> invert -> shown; the mask wire between hollow ports is paint -> invert.
QByteArray graphOf(const QString &file, const QString &loadMask = {}) {
    const QString mask = loadMask.isEmpty() ? QString() : QStringLiteral(R"(, "mask": "%1")").arg(loadMask);
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "%1"%2}},
    "paint": {"type": "fugue/paint-mask", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}},
    "invert": {"type": "fugue/invert-mask", "version": "1.0.1", "inputs": {"mask": {"from": "paint.mask"}}},
    "shown": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "invert.mask"}}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "paint": {"pos": [340, 0]}, "invert": {"pos": [680, 0]}, "shown": {"pos": [1000, 0]}},
             "view": {"center": [420, 150], "zoom": 1}}
})").arg(file, mask).toUtf8();
}

struct MaskApp {
    App app;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;

    explicit MaskApp(const QByteArray &graph, const Look &look = {}) : app(load(graph), {}, look) {
        RunSetup setup;
        setup.addNodeTypes = fugue::nodes::addBuiltinNodeTypes;
        setup.addKernels = fugue::nodes::addBuiltinKernels;
        setup.registerProviders = [](fugue::Registry &registry) { return registry.setProviders({}); };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        app.runs = runs.get();
    }
    ~MaskApp() {
        qDeleteAll(app.engine.rootObjects());
        runs.reset();
        service.reset();
    }
    QVariant role(const QString &node, int role) const {
        const NodeList *nodes = app.model.nodes();
        for (int row = 0; row < nodes->rowCount(); ++row)
            if (nodes->data(nodes->index(row), NodeList::NodeId).toString() == node)
                return nodes->data(nodes->index(row), role);
        return {};
    }
    void run() {
        QSignalSpy finished(runs.get(), &CanvasRuns::finished);
        app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
    }
    QQuickItem *byName(const QString &name) const { return item(app.window->contentItem(), name); }
    QObject *dialog(const char *name) const { return app.window->findChild<QObject *>(name); }
    // The picture slot of a node, in window coordinates.
    QPoint pictureOf(const QString &node) const {
        const QRectF slot = role(node, NodeList::ThumbnailRect).toRectF();
        const QPointF pos = app.model.position(node);
        return app.screen(pos.x() + slot.center().x(), pos.y() + slot.center().y());
    }
    int steps() const { return app.model.undoStack()->count(); }
    // How light the window is at (fx, fy) of the node's picture, whose slot has the picture's own shape.
    int lightAt(const QString &node, double fx, double fy) const {
        const QRectF slot = role(node, NodeList::ThumbnailRect).toRectF();
        const QPointF at = app.model.position(node) + slot.topLeft() + QPointF(slot.width() * fx, slot.height() * fy);
        return qGray(test_support::grab(app.window).pixel(app.screen(at.x(), at.y())));
    }
    // The first PortDot of the node named `name` among the window's items (a node's dots are named
    // "inputDot-<input>" and "outputDot-<output>"); the node's own subtree is searched.
    QQuickItem *dotOf(const QString &node, const QString &name) const {
        QQuickItem *face = byName("node-" + node);
        return face ? item(face, name) : nullptr;
    }
    void shot(const QString &name) const {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (!dir.isEmpty())
            test_support::grab(app.window).save(QString::fromUtf8(dir) + "/" + name + ".png");
    }
};

} // namespace

class TestCanvasMaskNode : public QObject {
    Q_OBJECT

private slots:
    // ---- the model: the mask input and its undo step ----------------------------------------------

    void theMaskInputAndItsStateAreKnown() {
        QTemporaryDir files;
        App app(load(graphOf(write(files.filePath("a.png"), 60, 40))));
        const QVariantMap load = app.model.maskState("load");
        QCOMPARE(load.value("input").toString(), QStringLiteral("mask"));
        QVERIFY(load.value("over").toString().isEmpty()); // over its own file
        QVERIFY(load.value("editable").toBool());
        QCOMPARE(app.model.maskState("paint").value("over").toString(), QStringLiteral("image"));
        QVERIFY(app.model.maskState("shown").isEmpty()); // no mask input
        QVERIFY(app.model.maskInput("invert").isEmpty());
    }

    void settingTheMaskIsOneUndoStepAndUndoGivesNone() {
        QTemporaryDir files;
        App app(load(graphOf(write(files.filePath("a.png"), 60, 40))));
        const QString mask = files.filePath("a-mask.png");
        QImage gray(60, 40, QImage::Format_Grayscale8);
        gray.fill(255);
        QVERIFY(gray.save(mask, "PNG"));
        QCOMPARE(app.model.undoStack()->count(), 0);
        QVERIFY(app.model.setMaskPath("paint", mask).isEmpty());
        QCOMPARE(app.model.undoStack()->count(), 1);
        QCOMPARE(app.model.maskState("paint").value("path").toString(), mask);
        // The same path again is no step; an empty path is none, another step.
        QVERIFY(app.model.setMaskPath("paint", mask).isEmpty());
        QCOMPARE(app.model.undoStack()->count(), 1);
        QVERIFY(app.model.setMaskPath("paint", QString()).isEmpty());
        QVERIFY(app.model.maskState("paint").value("path").toString().isEmpty());
        QCOMPARE(app.model.undoStack()->count(), 2);
        app.model.undoStack()->undo();
        QCOMPARE(app.model.maskState("paint").value("path").toString(), mask);
        app.model.undoStack()->undo();
        QVERIFY(app.model.maskState("paint").value("path").toString().isEmpty());
        QVERIFY(!app.model.setMaskPath("shown", mask).isEmpty()); // a node with no mask says so
    }

    // ---- the window ---------------------------------------------------------------------------------

    void theEditorsSavedSignalSetsTheMaskAsOneStepAndTheFaceShowsIt() {
        QTemporaryDir files;
        MaskApp r(graphOf(write(files.filePath("a.png"), 160, 100)));
        QVERIFY(r.app.open());
        r.run();
        QTRY_VERIFY(r.role("paint", NodeList::Thumbnail).toString().startsWith("file://"));
        QVERIFY(r.byName("maskOverlay") == nullptr); // nothing painted: a plain thumbnail
        // A double click on Paint Mask's picture opens the editor, not the large view.
        QTest::mouseDClick(r.app.window, Qt::LeftButton, {}, r.pictureOf("paint"));
        QObject *editor = nullptr;
        QTRY_VERIFY((editor = r.dialog("maskEditor")) && editor->property("visible").toBool());
        QVERIFY(!r.dialog("imageDialog") || !r.dialog("imageDialog")->property("visible").toBool());
        editor->setProperty("folder", files.filePath("inputs"));
        auto *layer = editor->property("layer").value<MaskLayer *>();
        QTRY_VERIFY(layer->zoom() > 0 && layer->imageSize() == QSize(160, 100));
        editor->setProperty("brushSize", 40);
        editor->setProperty("brushHardness", 1);
        const auto pixel = [&](double x, double y) {
            return layer->mapToScene(QPointF(layer->originX() + x * layer->zoom(), layer->originY() + y * layer->zoom())).toPoint();
        };
        r.app.drag(Qt::LeftButton, pixel(40, 50), pixel(120, 50));
        QVERIFY(!layer->isEmpty());
        const int before = r.steps();
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, item(r.app.window->contentItem(), "maskOk")->mapToScene(QPointF(10, 10)).toPoint());
        QTRY_VERIFY(!editor->property("visible").toBool());
        QCOMPARE(r.steps(), before + 1); // the whole session is one step
        const QString path = r.app.model.maskState("paint").value("path").toString();
        QVERIFY2(path.startsWith(files.filePath("inputs") + "/a-mask-") || path.contains("-mask-"), qPrintable(path));
        const QImage saved(path);
        QCOMPARE(saved.size(), QSize(160, 100));
        QCOMPARE(saved.format(), QImage::Format_Grayscale8);
        QCOMPARE(qGray(saved.pixel(80, 50)), 255);
        QCOMPARE(qGray(saved.pixel(5, 5)), 0);
        // The face: the picture with the mask over it.
        QTRY_VERIFY(r.byName("maskOverlay") && r.byName("maskOverlay")->isVisible());
        r.shot("paint-mask-painted");
        // A run gives the painted mask on the wire; the node does not run again for nothing else.
        r.run();
        // Undo takes the mask back in that one step.
        r.app.model.undoStack()->undo();
        QVERIFY(r.app.model.maskState("paint").value("path").toString().isEmpty());
        QTRY_VERIFY(r.byName("maskOverlay") == nullptr);
    }

    void loadImagesDoubleClickKeepsTheLargeView() {
        QTemporaryDir files;
        MaskApp r(graphOf(write(files.filePath("a.png"), 160, 100)));
        QVERIFY(r.app.open());
        r.run();
        QTRY_VERIFY(r.role("load", NodeList::Thumbnail).toString().startsWith("file://"));
        QTest::mouseDClick(r.app.window, Qt::LeftButton, {}, r.pictureOf("load"));
        QObject *large = nullptr;
        QTRY_VERIFY((large = r.dialog("imageDialog")) && large->property("visible").toBool());
        QVERIFY(!r.dialog("maskEditor") || !r.dialog("maskEditor")->property("visible").toBool());
    }

    void thePaintMaskRowOpensTheEditorOnLoadImageToo() {
        QTemporaryDir files;
        MaskApp r(graphOf(write(files.filePath("a.png"), 160, 100)));
        QVERIFY(r.app.open());
        r.run();
        QTRY_VERIFY(r.role("load", NodeList::Thumbnail).toString().startsWith("file://"));
        QQuickItem *row = nullptr;
        QQuickItem *face = r.byName("node-load");
        QVERIFY(face);
        QTRY_VERIFY(item(face, "inputWidget"));
        std::function<void(QQuickItem *)> find = [&](QQuickItem *from) {
            for (auto *child : from->childItems()) {
                if (child->objectName() == QLatin1String("inputWidget") && child->property("kind").toString() == QLatin1String("mask"))
                    row = child;
                find(child);
            }
        };
        find(face);
        QVERIFY(row);
        QCOMPARE(row->property("valueText").toString(), QStringLiteral("None"));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint());
        QObject *editor = nullptr;
        QTRY_VERIFY((editor = r.dialog("maskEditor")) && editor->property("visible").toBool());
        QCOMPARE(editor->property("imageSize").toSizeF(), QSizeF(160, 100));
    }

    // Load Image with `resize` on (1.2): the mask is still painted on the file at its own size, before and after a run, and a
    // Paint Mask fed by it has no stand-in picture of the file's size before a run.
    void aResizingLoadImageIsStillPaintedOnItsFile() {
        QTemporaryDir files;
        QByteArray graph = graphOf(write(files.filePath("a.png"), 160, 100));
        graph.replace(R"("inputs": {"file": )", R"("inputs": {"resize": true, "megapixels": 0.01, "file": )");
        MaskApp r(graph);
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.role("load", NodeList::ThumbnailInfo).toString(), QStringLiteral("160 \u00d7 100"));
        QCOMPARE(r.runs->filePicture("load").value("width").toInt(), 160);
        QVERIFY(r.runs->inputPicture("paint", "image").isEmpty());
        r.run();
        QTRY_COMPARE(r.role("load", NodeList::ThumbnailInfo).toString(), QStringLiteral("128 \u00d7 80"));
        const QVariantMap picture = r.runs->filePicture("load");
        QCOMPARE(picture.value("url").toUrl().toLocalFile(), files.filePath("a.png"));
        QCOMPARE(QSize(picture.value("width").toInt(), picture.value("height").toInt()), QSize(160, 100));
        QCOMPARE(r.runs->inputPicture("paint", "image").value("width").toInt(), 128);
        QCOMPARE(r.runs->filePicture("paint").value("width").toInt(), 128);
    }

    // A painted mask belongs to its picture: another one takes it away in the step that changes the file, the same content
    // under another name keeps it, and the file written over resets it after a run.
    void anotherPictureTakesThePaintedMaskAway() {
        QTemporaryDir files;
        const QString a = write(files.filePath("a.png"), 60, 40), b = write(files.filePath("b.png"), 80, 40);
        QVERIFY(QFile::copy(a, files.filePath("same.png")));
        const QString painted = write(files.filePath("a-mask.png"), 60, 40);
        MaskApp r(graphOf(a));
        QVERIFY(r.app.open());
        const auto mask = [&] { return r.app.model.maskState("load").value("path").toString(); };
        const auto file = [&] { return r.app.model.widgets()->value("load", "file").toString(); };
        QVERIFY(r.app.model.setMaskPath("load", painted).isEmpty());
        QVERIFY(r.app.model.widgets()->setText("load", "file", files.filePath("same.png")).isEmpty());
        QCOMPARE(mask(), painted);
        const int before = r.steps();
        QVERIFY(r.app.model.widgets()->setText("load", "file", b).isEmpty());
        QCOMPARE(mask(), QString());
        QCOMPARE(r.steps(), before + 1);
        r.app.model.undoStack()->undo();
        QCOMPARE(file(), files.filePath("same.png"));
        QCOMPARE(mask(), painted);
        r.run();
        QCOMPARE(mask(), painted);
        write(files.filePath("same.png"), 90, 50);
        r.run();
        QTRY_COMPARE(mask(), QString());
        r.app.model.undoStack()->undo();
        QCOMPARE(mask(), painted);
    }

    // A group that exposes a Load Image's file and mask has no `mask_source`: painting on the instance and changing its file
    // write none, so the workflow still compiles; another picture takes the mask away as on the node itself. Its resizing inner Load Image offers no stand-in, and a linked file says why there is no paint.
    void aGroupsLoadImageTakesAMaskAndStillCompiles() {
        QTemporaryDir files;
        const QString file = write(files.filePath("a.png"), 60, 40), painted = write(files.filePath("a-mask.png"), 60, 40);
        const QByteArray graph = QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "pic": {"type": "local/pic", "version": "1.0.0", "inputs": {"file": "%1"}},
            "paint": {"type": "fugue/paint-mask", "version": "1.0.0", "inputs": {"image": {"from": "pic.image"}}},
            "name": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "%1"}},
            "load": {"type": "fugue/load-image", "version": "1.2.0", "inputs": {"file": {"from": "name.text"}, "resize": true}}}},
          "groups": {"local/pic": {"version": "1.0.0", "name": "Pic",
            "inputs": [{"name": "file", "targets": ["in.file"]}, {"name": "mask", "targets": ["in.mask"]}],
            "outputs": [{"name": "image", "from": "in.image"}],
            "nodes": {"in": {"type": "fugue/load-image", "version": "1.2.0", "inputs": {"resize": true}}}}}})").arg(file).toUtf8();
        MaskApp r(graph);
        QVERIFY(r.app.open());
        QVERIFY(r.app.model.setMaskPath("pic", painted).isEmpty());
        QCOMPARE(r.app.model.maskState("pic").value("path").toString(), painted);
        const auto compiles = [&] {
            const fugue::Compilation compiled = fugue::compile(r.app.model.document(), r.app.registry);
            if (!compiled.ok())
                qWarning("%s", qPrintable(compiled.errors().first().message));
            return compiled.ok() && !r.app.model.document().graph.nodes.value("pic").inputs.contains("mask_source");
        };
        QVERIFY(compiles());
        const auto mask = [&] { return r.app.model.maskState("pic").value("path").toString(); };
        QVERIFY(QFile::copy(file, files.filePath("same.png")));
        QVERIFY(r.app.model.widgets()->setText("pic", "file", files.filePath("same.png")).isEmpty());
        QCOMPARE(mask(), painted);
        const int before = r.steps();
        QVERIFY(r.app.model.widgets()->setText("pic", "file", write(files.filePath("b.png"), 80, 40)).isEmpty());
        QCOMPARE(mask(), QString());
        QCOMPARE(r.steps(), before + 1);
        QVERIFY(compiles());
        r.app.model.undoStack()->undo();
        QCOMPARE(mask(), painted);
        QTRY_COMPARE(r.runs->filePicture("pic").value("width").toInt(), 60);
        QVERIFY(r.runs->inputPicture("paint", "image").isEmpty());
        QVERIFY(r.runs->filePicture("load").value("reshapedLink").toBool());
    }

    // An instance with no file of its own is on the definition's picture: the first file picked takes the mask away unless it
    // holds the same content, as app forms do (#924).
    void aGroupInstanceWithNoFileFollowsTheDefinitionsPicture() {
        QTemporaryDir files;
        const QString inner = write(files.filePath("a.png"), 60, 40), painted = write(files.filePath("a-mask.png"), 60, 40);
        const QByteArray graph = QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "pic": {"type": "local/pic", "version": "1.0.0", "inputs": {"mask": "%2"}}}},
          "groups": {"local/pic": {"version": "1.0.0", "name": "Pic",
            "inputs": [{"name": "file", "targets": ["in.file"]}, {"name": "mask", "targets": ["in.mask"]}],
            "outputs": [{"name": "image", "from": "in.image"}],
            "nodes": {"in": {"type": "fugue/load-image", "version": "1.2.0", "inputs": {"file": "%1"}}}}}})").arg(inner, painted).toUtf8();
        MaskApp r(graph);
        QVERIFY(r.app.open());
        const auto mask = [&] { return r.app.model.maskState("pic").value("path").toString(); };
        QCOMPARE(mask(), painted);
        QVERIFY(QFile::copy(inner, files.filePath("same.png")));
        QVERIFY(r.app.model.widgets()->setText("pic", "file", files.filePath("same.png")).isEmpty());
        QCOMPARE(mask(), painted);
        QVERIFY(r.app.model.widgets()->setText("pic", "file", QString()).isEmpty());
        QVERIFY(r.app.model.widgets()->setText("pic", "file", write(files.filePath("b.png"), 80, 40)).isEmpty());
        QCOMPARE(mask(), QString());
    }

    // Load Image's crop (1.3): its row opens the Crop window on the whole file, OK is one undo step, a downstream mask node has
    // no stand-in of the whole file, the whole picture is stored as none, and another picture takes crop and mask in one step.
    void loadImageIsCroppedInTheCropWindowAndAnotherPictureTakesItAway() {
        QTemporaryDir files;
        const QString a = write(files.filePath("a.png"), 160, 100), b = write(files.filePath("b.png"), 80, 40);
        QVERIFY(QFile::copy(a, files.filePath("same.png")));
        const QString painted = write(files.filePath("a-mask.png"), 160, 100);
        // The other nodes out of the way: Load Image is wide with its long file name.
        MaskApp r(graphOf(a).replace(R"("paint": {"pos": [340, 0]})", R"("paint": {"pos": [340, -700]})"));
        QVERIFY(r.app.open());
        QVERIFY(r.app.model.setMaskPath("load", painted).isEmpty());
        QTRY_COMPARE(r.role("load", NodeList::ThumbnailInfo).toString(), QStringLiteral("160 \u00d7 100"));
        const auto crop = [&] { return r.app.model.cropRect("load"); };
        const auto text = [&] { return r.app.model.document().graph.nodes.value("load").inputs.value("crop").literal().toString(); };
        QCOMPARE(crop().value("set").toBool(), false);

        const auto openCrop = [&] {
            QQuickItem *button = nullptr;
            QTRY_VERIFY((button = r.byName("cropImageButton")));
            QTest::mouseClick(r.app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        };
        openCrop();
        QObject *dialog = nullptr;
        QTRY_VERIFY((dialog = r.dialog("cropDialog")) && dialog->property("visible").toBool());
        QCOMPARE(dialog->property("draft").toMap().value("width").toInt(), 160);
        dialog->setProperty("draft", QVariantMap{{"x", 40}, {"y", 20}, {"width", 80}, {"height", 60}});
        const int before = r.steps();
        QVERIFY(QMetaObject::invokeMethod(dialog, "apply"));
        QCOMPARE(text(), QStringLiteral("40,20,80,60"));
        QCOMPARE(r.steps(), before + 1);
        QTRY_VERIFY(r.runs->inputPicture("paint", "image").isEmpty());
        QCOMPARE(r.runs->filePicture("load").value("width").toInt(), 160);
        r.run();
        QCOMPARE(r.role("load", NodeList::ThumbnailInfo).toString(), QStringLiteral("160 \u00d7 100"));
        QCOMPARE(QImage(r.runs->imageFile("load")).size(), QSize(80, 60)); // the result is the part kept
        QCOMPARE(r.runs->inputPicture("paint", "image").value("width").toInt(), 80);
        r.shot("load-image-cropped");

        // The whole picture again is no crop.
        QVERIFY(r.app.model.setCropRect("load", {{"x", 0}, {"y", 0}, {"width", 160}, {"height", 100}}));
        QCOMPARE(text(), QString());
        QTRY_VERIFY(r.role("load", NodeList::ThumbnailCrop).toRectF().isEmpty());
        r.app.model.undoStack()->undo();
        QCOMPARE(text(), QStringLiteral("40,20,80,60"));

        const auto mask = [&] { return r.app.model.maskState("load").value("path").toString(); };
        QVERIFY(r.app.model.widgets()->setText("load", "file", files.filePath("same.png")).isEmpty());
        QCOMPARE(text(), QStringLiteral("40,20,80,60"));
        QCOMPARE(mask(), painted);
        const int step = r.steps();
        QVERIFY(r.app.model.widgets()->setText("load", "file", b).isEmpty());
        QCOMPARE(text(), QString());
        QCOMPARE(mask(), QString());
        QCOMPARE(r.steps(), step + 1);
        r.app.model.undoStack()->undo();
        QCOMPARE(text(), QStringLiteral("40,20,80,60"));
        QCOMPARE(mask(), painted);

        // Written over under its own name: both go after the next run, as one step.
        r.run();
        write(files.filePath("same.png"), 90, 50);
        r.run();
        QTRY_COMPARE(text(), QString());
        QCOMPARE(mask(), QString());
        r.app.model.undoStack()->undo();
        QCOMPARE(text(), QStringLiteral("40,20,80,60"));
        QCOMPARE(mask(), painted);
    }

    // The card of a cropping Load Image is its whole file with the part cut away dimmed: as soon as the crop is set, after a run,
    // with a painted mask, zoomed out, and in a file opened with its crop. What it hands on stays cropped.
    void aCroppedLoadImageShowsItsWholeFileWithTheRestDimmed_data() {
        QTest::addColumn<bool>("masked");
        QTest::newRow("plain") << false;
        QTest::newRow("painted mask") << true;
    }
    void aCroppedLoadImageShowsItsWholeFileWithTheRestDimmed() {
        QFETCH(bool, masked);
        QTemporaryDir files;
        const QString file = write(files.filePath("a.png"), 160, 100);
        QImage none(160, 100, QImage::Format_Grayscale8); // painted nowhere: the face is the masked one, the picture's light its own
        none.fill(0);
        QVERIFY(none.save(files.filePath("a-mask.png")));
        const QString painted = masked ? files.filePath("a-mask.png") : QString();
        MaskApp r(graphOf(file, painted).replace(R"("paint": {"pos": [340, 0]})", R"("paint": {"pos": [340, -700]})"));
        QVERIFY(r.app.open());
        const auto outside = [&] { return r.lightAt("load", 0.1, 0.1); };
        const auto inside = [&] { return r.lightAt("load", 0.5, 0.5); };
        QTRY_VERIFY(qAbs(outside() - 93) < 12);
        const int kept = inside(), whole = outside();

        QVERIFY(r.app.model.setCropRect("load", {{"x", 40}, {"y", 20}, {"width", 80}, {"height", 60}}));
        QTRY_VERIFY(outside() < whole * 2 / 3); // before any run
        QVERIFY(qAbs(inside() - kept) < 8);
        QCOMPARE(r.role("load", NodeList::ThumbnailCrop).toRectF(), QRectF(40, 20, 80, 60));
        const QString shown = r.role("load", NodeList::Thumbnail).toString();
        r.run();
        QTRY_COMPARE(QImage(r.runs->imageFile("load")).size(), QSize(80, 60));
        QCOMPARE(r.role("load", NodeList::Thumbnail).toString(), shown);
        QTRY_VERIFY(outside() < whole * 2 / 3);
        QVERIFY(qAbs(inside() - kept) < 8);

        // The large view is the card's: the whole file, dimmed the same.
        QTest::mouseDClick(r.app.window, Qt::LeftButton, {}, r.pictureOf("load"));
        QObject *dialog = nullptr;
        QTRY_VERIFY((dialog = r.dialog("imageDialog")) && dialog->property("visible").toBool());
        QQuickItem *viewer = dialog->property("viewer").value<QQuickItem *>();
        QVERIFY(viewer);
        QCOMPARE(viewer->property("sourceA").toUrl(), QUrl::fromLocalFile(file));
        const auto large = [&](double x, double y) { // a pixel of the file, as the large view draws it
            const double scale = viewer->property("imageScale").toDouble();
            const QPointF at(viewer->property("imageX").toDouble() + x * scale, viewer->property("imageY").toDouble() + y * scale);
            return qGray(test_support::grab(r.app.window).pixel(viewer->mapToScene(at).toPoint()));
        };
        QTRY_VERIFY(qAbs(large(80, 50) - kept) < 8);
        QTRY_VERIFY(large(16, 10) < whole * 2 / 3);
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        QTRY_VERIFY(!dialog->property("visible").toBool());

        // Cleared: the file as it is.
        QVERIFY(r.app.model.setCropRect("load", {{"x", 0}, {"y", 0}, {"width", 160}, {"height", 100}}));
        QTRY_VERIFY(qAbs(outside() - whole) < 8);
        QVERIFY(r.role("load", NodeList::ThumbnailCrop).toRectF().isEmpty());
    }

    // A file opened with its crop, before any run, at full zoom and zoomed out (the plain thumbnail tiers); with Resize on too.
    void anOpenedCropIsDimmedBeforeARunAtEveryZoom_data() {
        QTest::addColumn<double>("zoom");
        QTest::newRow("full") << 1.0;
        QTest::newRow("zoomed out") << 0.35;
    }
    void anOpenedCropIsDimmedBeforeARunAtEveryZoom() {
        QFETCH(double, zoom);
        QTemporaryDir files;
        QByteArray graph = graphOf(write(files.filePath("a.png"), 160, 100));
        graph.replace(R"("inputs": {"file": )", R"("inputs": {"crop": "40,20,80,60", "resize": true, "file": )");
        graph.replace(R"("zoom": 1})", QByteArray("\"zoom\": ") + QByteArray::number(zoom) + "}");
        MaskApp r(graph);
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.role("load", NodeList::ThumbnailCrop).toRectF(), QRectF(40, 20, 80, 60));
        QTRY_VERIFY(r.lightAt("load", 0.5, 0.5) > 100);
        QTRY_VERIFY(r.lightAt("load", 0.1, 0.1) < 62);
    }

    // A photo with EXIF orientation 6 (stored on its side) stands upright in the Crop window and the mask editor, so the frame
    // drawn there is the part the node keeps.
    void aRotatedPhotoIsCroppedAsItIsSeen() {
        QTemporaryDir files;
        const QString file = files.filePath("turned.jpg");
        QImage stored(160, 100, QImage::Format_RGB32); // seen 100 x 160: the stored left half is the top
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 160; ++x)
                stored.setPixel(x, y, x < 80 ? qRgb(220, 0, 0) : qRgb(0, 0, 220));
        // QImageWriter would turn the pixels itself: the EXIF segment (one tag, Orientation 6) is put in by hand.
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        QVERIFY(buffer.open(QIODevice::WriteOnly) && stored.save(&buffer, "JPEG", 95));
        jpeg.insert(2, QByteArray::fromHex("ffe1002245786966" "0000" "4d4d002a00000008" "0001" "011200030000000100060000" "00000000"));
        QFile out(file);
        QVERIFY(out.open(QIODevice::WriteOnly) && out.write(jpeg) == jpeg.size());
        out.close();
        // The paint window's picture layer reads it upright too.
        const auto painted = fugue::mask::MaskPaint::fromPicture(jpeg);
        QVERIFY(painted && painted.value().width() == 100 && painted.value().height() == 160);
        MaskApp r(graphOf(file).replace(R"("paint": {"pos": [340, 0]})", R"("paint": {"pos": [340, -700]})"));
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.role("load", NodeList::ThumbnailInfo).toString(), QStringLiteral("100 \u00d7 160"));
        // Every picture item that draws the file itself is upright.
        const auto drawnUpright = [&] {
            std::function<int(QQuickItem *)> count = [&](QQuickItem *from) {
                int upright = 0;
                for (QQuickItem *child : from->childItems()) {
                    if (child->isVisible() && child->property("source").toUrl() == QUrl::fromLocalFile(file)
                        && child->property("autoTransform").isValid() && child->implicitWidth() > 0)
                        upright += child->implicitWidth() < child->implicitHeight() ? 1 : -100;
                    upright += count(child);
                }
                return upright;
            };
            return count(r.app.window->contentItem());
        };
        for (const char *editor : {"openCrop", "openMask"}) {
            QQuickItem *canvas = r.byName("canvas");
            QObject *host = canvas;
            if (!host || host->metaObject()->indexOfMethod("openCrop(QVariant)") < 0) {
                std::function<QQuickItem *(QQuickItem *)> find = [&](QQuickItem *from) -> QQuickItem * {
                    if (from->metaObject()->indexOfMethod("openCrop(QVariant)") >= 0)
                        return from;
                    for (QQuickItem *child : from->childItems())
                        if (QQuickItem *found = find(child))
                            return found;
                    return nullptr;
                };
                host = find(r.app.window->contentItem());
            }
            QVERIFY(host);
            QVERIFY(QMetaObject::invokeMethod(host, editor, Q_ARG(QVariant, QStringLiteral("load"))));
            const char *name = qstrcmp(editor, "openCrop") == 0 ? "cropDialog" : "maskEditor";
            QObject *dialog = nullptr;
            QTRY_VERIFY((dialog = r.dialog(name)) && dialog->property("visible").toBool());
            QTRY_VERIFY(drawnUpright() > 0);
            if (qstrcmp(name, "cropDialog") == 0) {
                QCOMPARE(dialog->property("draft").toMap().value("height").toInt(), 160);
                dialog->setProperty("draft", QVariantMap{{"x", 0}, {"y", 80}, {"width", 100}, {"height", 80}}); // the lower half
                QVERIFY(QMetaObject::invokeMethod(dialog, "apply"));
            } else {
                QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
            }
            QTRY_VERIFY(!dialog->property("visible").toBool());
        }
        r.run();
        QTRY_COMPARE(QImage(r.runs->imageFile("load")).size(), QSize(100, 80));
        // The card keeps the upright photo, its upper half (cut away) dimmed: red above, blue below.
        QCOMPARE(r.role("load", NodeList::ThumbnailCrop).toRectF(), QRectF(0, 80, 100, 80));
        QTRY_VERIFY(r.lightAt("load", 0.5, 0.25) < 55); // red (gray 72) under the dim
        QVERIFY(r.lightAt("load", 0.75, 0.75) > 20 && r.lightAt("load", 0.75, 0.75) < 40); // blue (gray 24) as it is
        const QImage kept(r.runs->imageFile("load"));
        QCOMPARE(kept.size(), QSize(100, 80));
        QVERIFY(qBlue(kept.pixel(50, 40)) > 150 && qRed(kept.pixel(50, 40)) < 80);
    }

    // A crop left on a file that now comes from a link: the button takes it off, one undo step.
    void aLinkedFilesCropIsTakenOffByTheButton() {
        QTemporaryDir files;
        const QString file = write(files.filePath("a.png"), 160, 100);
        const QByteArray graph = QStringLiteral(
            "{\"fugue\": 1, \"graph\": {\"nodes\": {"
            "\"name\": {\"type\": \"fugue/text\", \"version\": \"1.0.0\", \"inputs\": {\"text\": \"%1\"}},"
            "\"load\": {\"type\": \"fugue/load-image\", \"version\": \"1.3.0\","
            " \"inputs\": {\"file\": {\"from\": \"name.text\"}, \"crop\": \"0,0,10,10\"}}}},"
            "\"layout\": {\"nodes\": {\"name\": {\"pos\": [-300, 0]}, \"load\": {\"pos\": [0, 0]}},"
            " \"view\": {\"center\": [120, 150], \"zoom\": 1}}}").arg(file).toUtf8();
        MaskApp r(graph);
        QVERIFY(r.app.open());
        QVERIFY(r.app.model.cropRect("load").value("linkedFile").toBool());
        const int before = r.steps();
        QQuickItem *button = nullptr;
        QTRY_VERIFY((button = r.byName("cropImageButton")));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        QTRY_COMPARE(r.app.model.cropRect("load").value("set").toBool(), false);
        QCOMPARE(r.steps(), before + 1);
    }

    // ---- the hollow port ----------------------------------------------------------------------------

    void aMaskPortIsAHollowSquareAndAPicturePortIsNot() {
        QTemporaryDir files;
        MaskApp r(graphOf(write(files.filePath("a.png"), 60, 40)));
        QVERIFY(r.app.open());
        QTRY_VERIFY(r.dotOf("paint", "outputDot-mask"));
        for (const auto &[node, dot] : {std::pair{"paint", "outputDot-mask"}, std::pair{"load", "outputDot-mask"},
                                         std::pair{"invert", "inputDot-mask"}, std::pair{"invert", "outputDot-mask"}}) {
            QQuickItem *mark = r.dotOf(node, dot);
            QVERIFY2(mark, dot);
            QVERIFY2(mark->property("mask").toBool(), dot);
            QVERIFY2(!mark->property("solid").toBool(), dot); // hollow even with a wire on it
            QCOMPARE(mark->property("shape").toString(), QStringLiteral("square"));
        }
        // A picture port, wired, is filled.
        QQuickItem *image = r.dotOf("load", "outputDot-image");
        QVERIFY(image);
        QVERIFY(!image->property("mask").toBool());
        QVERIFY(image->property("solid").toBool());
    }

    // mask-editor.png of masking.md: the editor open on the Inpaint template's own picture and mask.
    void saveLoadImageWithTheResizeSwitchOffAndOn() {
        if (qgetenv("FUGUE_SHOT_DIR").isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the node's picture");
        QTemporaryDir files;
        const QString file = write(files.filePath("a.png"), 1600, 1000);
        for (const char *theme : {"", "catppuccin-latte"})
            for (const bool on : {false, true}) {
                QByteArray graph = graphOf(file);
                if (on)
                    graph.replace(R"("inputs": {"file": )", R"("inputs": {"resize": true, "file": )");
                MaskApp r(graph, Look{QString::fromLatin1(theme), 8});
                QVERIFY(r.app.open());
                r.run();
                QTRY_VERIFY(r.role("load", NodeList::Thumbnail).toString().startsWith("file://"));
                QTest::qWait(500);
                r.shot(QStringLiteral("load-image-%1-%2").arg(on ? "on" : "off", *theme ? "light" : "dark"));
            }
    }

    void saveACroppedLoadImageAndItsCropWindow() {
        if (qgetenv("FUGUE_SHOT_DIR").isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the pictures");
        const QDir inputs(QFINDTESTDATA("../../templates/inpaint-region/inputs"));
        const QString mask = inputs.absoluteFilePath(inputs.entryList({"reading-nook-mask-*.png"}).value(0));
        for (const char *theme : {"", "catppuccin-latte"}) {
            const QString name = *theme ? QStringLiteral("light") : QStringLiteral("dark");
            QByteArray graph = graphOf(inputs.absoluteFilePath("reading-nook.jpg"), mask);
            graph.replace(R"("paint": {"pos": [340, 0]})", R"("paint": {"pos": [560, 0]})");
            MaskApp r(graph, Look{QString::fromLatin1(theme), 8});
            QVERIFY(r.app.open());
            r.app.window->resize(1600, 1000);
            QTRY_VERIFY(r.role("load", NodeList::Thumbnail).toString().startsWith("file://"));
            QTest::qWait(500);
            r.shot("crop-node-none-" + name);
            const QSize file = QImage(inputs.absoluteFilePath("reading-nook.jpg")).size();
            QVERIFY(r.app.model.setCropRect("load", {{"x", file.width() / 5}, {"y", file.height() / 4},
                                                     {"width", file.width() / 2}, {"height", file.height() / 2}}));
            QTest::qWait(500);
            r.shot("crop-node-set-before-run-" + name);
            r.run();
            QTRY_VERIFY(!r.role("load", NodeList::ThumbnailCrop).toRectF().isEmpty());
            QTest::qWait(1000);
            r.shot("crop-node-after-run-" + name);
            QQuickItem *button = r.byName("cropImageButton");
            QVERIFY(button);
            QTest::mouseClick(r.app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
            QObject *dialog = nullptr;
            QTRY_VERIFY((dialog = r.dialog("cropDialog")) && dialog->property("visible").toBool());
            QTest::qWait(1500);
            r.shot("crop-window-" + name);
        }
    }

    void saveACroppedPhotoWithoutAMask() {
        if (qgetenv("FUGUE_SHOT_DIR").isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the pictures");
        const QString photo = QFINDTESTDATA("../../templates/inpaint-region/inputs/reading-nook.jpg");
        for (const char *theme : {"", "catppuccin-latte"}) {
            const QString name = *theme ? QStringLiteral("light") : QStringLiteral("dark");
            MaskApp r(graphOf(photo).replace(R"("paint": {"pos": [340, 0]})", R"("paint": {"pos": [560, 0]})"),
                      Look{QString::fromLatin1(theme), 8});
            QVERIFY(r.app.open());
            r.app.window->resize(1600, 1000);
            QTRY_VERIFY(r.role("load", NodeList::Thumbnail).toString().startsWith("file://"));
            QVERIFY(r.app.model.setCropRect("load", {{"x", 300}, {"y", 200}, {"width", 500}, {"height", 600}}));
            QTest::qWait(600);
            r.shot("plain-before-run-" + name);
            r.run();
            QTest::qWait(1000);
            r.shot("plain-after-run-" + name);
            QTest::mouseDClick(r.app.window, Qt::LeftButton, {}, r.pictureOf("load"));
            QObject *dialog = nullptr;
            QTRY_VERIFY((dialog = r.dialog("imageDialog")) && dialog->property("visible").toBool());
            QTest::qWait(1500);
            r.shot("large-view-" + name);
        }
    }

    void saveTheEditorOnTheTemplatesPicture() {
        if (qgetenv("FUGUE_SHOT_DIR").isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the editor's picture");
        const QDir inputs(QFINDTESTDATA("../../templates/inpaint-region/inputs"));
        const QString mask = inputs.absoluteFilePath(inputs.entryList({"reading-nook-mask-*.png"}).value(0));
        QVERIFY(QFileInfo::exists(mask));
        MaskApp r(graphOf(inputs.absoluteFilePath("reading-nook.jpg"), mask), Look{{}, 8});
        QVERIFY(r.app.open());
        r.app.window->resize(1600, 1000);
        r.run();
        QTRY_VERIFY(r.role("load", NodeList::Thumbnail).toString().startsWith("file://"));
        QQuickItem *face = r.byName("node-load");
        QVERIFY(face);
        QQuickItem *row = nullptr;
        std::function<void(QQuickItem *)> find = [&](QQuickItem *from) {
            for (auto *child : from->childItems()) {
                if (child->objectName() == QLatin1String("inputWidget") && child->property("kind").toString() == QLatin1String("mask"))
                    row = child;
                find(child);
            }
        };
        QTRY_VERIFY((find(face), row != nullptr));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint());
        QObject *editor = nullptr;
        QTRY_VERIFY((editor = r.dialog("maskEditor")) && editor->property("visible").toBool());
        QTest::qWait(1500); // the picture and the mask are read, and the layer draws
        r.shot("mask-editor");
    }
};

QTEST_MAIN(TestCanvasMaskNode)
#include "test_canvas_mask_node.moc"
