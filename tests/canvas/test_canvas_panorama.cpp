// 360 View on the canvas (#1132, spec 14.2): the node's views as the model reads and writes them, and its face in the real window.
//
// Seam: the model (CanvasModel::panoramaViews and the writes) for the numbers and the undo steps, and the real window (Main.qml,
// offscreen) with CanvasRuns as main() makes them, for the face: its chips, its pointer and its wheel. The software renderer draws no
// shader, so the face says it needs a GPU there; the look itself is tested on a GPU (test_panorama_face_gpu.cpp, bin/gpu-shot). The
// maths is tested apart (tests/nodes/test_panorama_view.cpp).

#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"
#include "engine/panorama_view.h"
#include "run_app.h"

using namespace canvas_test;

namespace {

// load -> look (-> shown, a Preview that makes the node run), with `inputs` (JSON members) added to the 360 View's.
QByteArray graphOf(const QString &file, const QString &inputs = {}) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
    "look": {"type": "fugue/panorama-view", "version": "1.0.0", "inputs": {"picture": {"from": "load.image"}%2}},
    "shown": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "look.views"}}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "look": {"pos": [300, 0], "size": [420, 0]}, "shown": {"pos": [800, 0]}}, "view": {"center": [500, 200], "zoom": 1}}
})").arg(file, inputs.isEmpty() ? QString() : QStringLiteral(", ") + inputs).toUtf8();
}

QString panoramaFile(const QString &path) {
    QImage image(512, 256, QImage::Format_RGB32);
    image.fill(QColor(70, 110, 160));
    image.save(path, "PNG");
    return path;
}

QJsonArray viewsOf(const CanvasModel &model) {
    return QJsonArray::fromVariantList(model.panoramaViews("look").value("views").toList());
}

} // namespace

class TestCanvasPanorama : public QObject {
    Q_OBJECT

private slots:
    void theNodeStartsWithOneViewAndEveryWriteIsOneUndoStep() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        QVERIFY(app.model.isPanorama("look"));
        QVERIFY(!app.model.isPanorama("load"));
        QVERIFY(app.model.panoramaViews("load").isEmpty());
        QVariantMap now = app.model.panoramaViews("look");
        QCOMPARE(now.value("views").toList().size(), 1);
        QCOMPARE(now.value("selected").toInt(), 0);
        QVERIFY(now.value("editable").toBool());
        QCOMPARE(now.value("views").toList().first().toMap().value("focal").toDouble(), 24.0);

        // Looking around changes the selected view's numbers: yaw wraps, pitch and focal are held to their ranges.
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 190.123}, {"pitch", 120}, {"focal", 500}}));
        QCOMPARE(app.model.undoStack()->count(), 1);
        QJsonObject view = viewsOf(app.model).first().toObject();
        QCOMPARE(view.value("yaw").toDouble(), -169.88);
        QCOMPARE(view.value("pitch").toDouble(), 90.0);
        QCOMPARE(view.value("focal").toDouble(), 200.0);
        QVERIFY(!app.model.setPanoramaCamera("look", {{"yaw", 190.123}, {"pitch", 120}, {"focal", 500}})); // the same again is no edit
        QCOMPARE(app.model.undoStack()->count(), 1);
        app.model.undo();
        QCOMPARE(viewsOf(app.model).first().toObject().value("yaw").toDouble(), 0.0);
        QCOMPARE(viewsOf(app.model).first().toObject().value("focal").toDouble(), 24.0);
    }

    void addingAViewKeepsTheCameraAndSelectsTheNewOne() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 40}, {"pitch", 10}, {"focal", 35}}));
        QVERIFY(app.model.setPanoramaAspect("look", "16:9"));
        QCOMPARE(app.model.undoStack()->count(), 2);
        QVERIFY(app.model.addPanoramaView("look"));
        QCOMPARE(app.model.undoStack()->count(), 3); // views and selected together: one step
        QVariantMap now = app.model.panoramaViews("look");
        QCOMPARE(now.value("selected").toInt(), 1);
        QCOMPARE(now.value("views").toList().size(), 2);
        QCOMPARE(now.value("views").toList().at(1).toMap().value("yaw").toDouble(), 40.0);
        QCOMPARE(now.value("views").toList().at(1).toMap().value("aspect").toString(), QString("16:9"));
        // The new view moves alone.
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", -75}}));
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("yaw").toDouble(), 40.0);
        QCOMPARE(viewsOf(app.model).at(1).toObject().value("yaw").toDouble(), -75.0);
        // Undo takes the move, then the whole add: the one view and its selection come back together.
        app.model.undo();
        app.model.undo();
        now = app.model.panoramaViews("look");
        QCOMPARE(now.value("views").toList().size(), 1);
        QCOMPARE(now.value("selected").toInt(), 0);
        app.model.redo();
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 1);
    }

    void selectingEditingAndRemovingViews() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        for (int i = 0; i < 3; ++i) {
            QVERIFY(app.model.addPanoramaView("look"));
            QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 10.0 * (i + 1)}}));
        }
        QCOMPARE(viewsOf(app.model).size(), 4);
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 3);
        QVERIFY(app.model.selectPanoramaView("look", 1));
        QVERIFY(!app.model.selectPanoramaView("look", 1)); // already
        QVERIFY(!app.model.selectPanoramaView("look", 9));
        QVERIFY(app.model.setPanoramaAspect("look", "9:16")); // edits the second view only
        QVERIFY(!app.model.setPanoramaAspect("look", "7:3")); // not one of the choices
        QCOMPARE(viewsOf(app.model).at(1).toObject().value("aspect").toString(), QString("9:16"));
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("aspect").toString(), QString("3:2"));
        const int steps = app.model.undoStack()->count();
        // Removing a view before the selected one keeps the selected view shown; removing the selected one shows the next.
        QVERIFY(app.model.removePanoramaView("look", 0));
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("aspect").toString(), QString("9:16"));
        QVERIFY(app.model.removePanoramaView("look", 0));
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("yaw").toDouble(), 20.0);
        QVERIFY(app.model.removePanoramaView("look", 1));
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QVERIFY(!app.model.removePanoramaView("look", 0)); // the last one stays
        QCOMPARE(viewsOf(app.model).size(), 1);
    }

    void thereAreAtMostThirtyTwoViews() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        for (int i = 1; i < fugue::panorama::kMaxViews; ++i)
            QVERIFY(app.model.addPanoramaView("look"));
        QVERIFY(!app.model.addPanoramaView("look"));
        QCOMPARE(viewsOf(app.model).size(), fugue::panorama::kMaxViews);
    }

    void linkedOrBrokenViewsCannotBeEdited() {
        QTemporaryDir files;
        {
            App app(load(graphOf(panoramaFile(files.filePath("a.png")), R"("views": {"from": "load.image"})")));
            QVERIFY(!app.model.panoramaViews("look").value("editable").toBool());
            QVERIFY(!app.model.setPanoramaCamera("look", {{"yaw", 3}}));
            QVERIFY(!app.model.addPanoramaView("look"));
            QCOMPARE(app.model.undoStack()->count(), 0);
        }
        App broken(load(graphOf(panoramaFile(files.filePath("a.png")), R"("views": "[]")")));
        const QVariantMap now = broken.model.panoramaViews("look");
        QVERIFY(!now.value("editable").toBool());
        QVERIFY(now.value("problem").toString().contains("no view"));
        QVERIFY(!broken.model.addPanoramaView("look"));
    }

    // The face in the window: the chips, the pointer and the wheel write through the model, one undo step each.
    void theFaceAddsSelectsDragsAndZoomsInOneStepEach() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = r.byName("panoramaView")) && face->width() > 100);
        // No GPU in the software scene graph: the face says so, and does the rest.
        if (r.app.window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software) {
            QQuickItem *status = r.byName("panoramaStatus");
            QVERIFY(status && status->isVisible());
            QCOMPARE(status->property("text").toString(), QString("The 360 view needs a GPU."));
            QVERIFY(!r.byName("panoramaLook")->isVisible());
        }
        QQuickItem *add = r.byName("panoramaAdd");
        QVERIFY(add);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(add, add->width() / 2, add->height() / 2));
        QTRY_COMPARE(viewsOf(r.app.model).size(), 2);
        QCOMPARE(r.steps(), 1);
        QCOMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 1);

        // A drag: the picture follows the pointer, so dragging right looks left; one step at the release, none for a click.
        QQuickItem *pointer = r.byName("panoramaPointer");
        QVERIFY(pointer);
        const QPoint from = r.scene(pointer, pointer->width() / 2, pointer->height() / 2);
        r.app.drag(Qt::LeftButton, from, from + QPoint(60, 0));
        QTRY_COMPARE(r.steps(), 2);
        const double yaw = viewsOf(r.app.model).at(1).toObject().value("yaw").toDouble();
        QVERIFY2(yaw < -3 && yaw > -90, qPrintable(QString::number(yaw)));
        QCOMPARE(viewsOf(r.app.model).at(0).toObject().value("yaw").toDouble(), 0.0);
        r.app.drag(Qt::LeftButton, from, from + QPoint(1, 1));
        QCOMPARE(r.steps(), 2);
        r.app.drag(Qt::LeftButton, from, from + QPoint(0, 40)); // down: looks up
        QTRY_COMPARE(r.steps(), 3);
        QVERIFY(viewsOf(r.app.model).at(1).toObject().value("pitch").toDouble() > 3);

        // The wheel: a run of notches is one step after a pause, and zooming in is a longer focal length.
        const QPointF at = pointer->mapToScene(QPointF(pointer->width() / 2, pointer->height() / 2));
        for (int i = 0; i < 3; ++i) {
            QWheelEvent wheel(at, r.app.window->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton, {}, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(r.app.window, &wheel);
            QTest::qWait(30);
        }
        QTRY_COMPARE_WITH_TIMEOUT(r.steps(), 4, 3000);
        QVERIFY(qAbs(viewsOf(r.app.model).at(1).toObject().value("focal").toDouble() - 24 * std::pow(1.1, 3)) < 0.2);
        QCOMPARE(r.app.model.panoramaViews("look").value("views").toList().size(), 2);

        // Chip 1 selects the first view (a step), and removing the second leaves one.
        QQuickItem *first = r.byName("panoramaChip0");
        QVERIFY(first);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(first, first->width() / 2, first->height() / 2));
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(r.steps(), 5);
        QQuickItem *remove = r.byName("panoramaRemove");
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(remove, remove->width() / 2, remove->height() / 2));
        QTRY_COMPARE(viewsOf(r.app.model).size(), 1);
        QCOMPARE(r.steps(), 6);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A wheel run or a key run waits half a second to be announced; whatever else happens in that time announces it first, so no zoom is
    // lost: Add view, a chip, the shape, and a write from elsewhere (an undo, an agent, another window).
    void aRunNotAnnouncedYetIsKeptByWhatComesNext() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *pointer = nullptr;
        QTRY_VERIFY((pointer = r.byName("panoramaPointer")) && pointer->width() > 100);
        const auto zoom = [&](int notches) {
            const QPointF at = pointer->mapToScene(QPointF(pointer->width() / 2, pointer->height() / 2));
            for (int i = 0; i < notches; ++i) {
                QWheelEvent wheel(at, r.app.window->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton, {}, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(r.app.window, &wheel);
                QTest::qWait(20);
            }
        };
        const auto click = [&](const QString &name) {
            QQuickItem *target = r.byName(name);
            QVERIFY2(target, qPrintable(name));
            QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(target));
        };
        const auto focalOf = [&](int view) { return viewsOf(r.app.model).at(view).toObject().value("focal").toDouble(); };

        // Add view straight after a zoom: the zoom is the first view's, and the copy has it too.
        zoom(3);
        click("panoramaAdd");
        QTRY_COMPARE(viewsOf(r.app.model).size(), 2);
        QVERIFY2(qAbs(focalOf(0) - 24 * std::pow(1.1, 3)) < 0.2, qPrintable(QString::number(focalOf(0))));
        QVERIFY2(qAbs(focalOf(1) - focalOf(0)) < 0.01, qPrintable(QString::number(focalOf(1))));
        QCOMPARE(r.steps(), 2);

        // A chip straight after a zoom of the second view: the zoom is written before the first view is shown.
        zoom(2);
        click("panoramaChip0");
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QVERIFY2(qAbs(focalOf(1) - 24 * std::pow(1.1, 5)) < 0.3, qPrintable(QString::number(focalOf(1))));
        QCOMPARE(r.steps(), 4);

        // The shape from the menu's own signal path is the same flush; a write from elsewhere keeps the pending zoom, on top of itself.
        zoom(2);
        QVERIFY(r.app.model.setPanoramaAspect("look", "16:9"));
        QTRY_VERIFY2(qAbs(focalOf(0) - 24 * std::pow(1.1, 5)) < 0.3, qPrintable(QString::number(focalOf(0))));
        QCOMPARE(viewsOf(r.app.model).at(0).toObject().value("aspect").toString(), QString("16:9"));
        QCOMPARE(r.steps(), 6);

        // Remove straight after a zoom: the zoom is written, then the view goes.
        click("panoramaChip1");
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 1);
        const int steps = r.steps();
        zoom(2);
        click("panoramaRemove");
        QTRY_COMPARE(viewsOf(r.app.model).size(), 1);
        QCOMPARE(r.steps(), steps + 2);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Open, Copy and Save Image act on the view the node made (the selected one) once it ran, not on the panorama its slot shows.
    void theImageActionsTakeTheSelectedViewOnceItRan() {
        QTemporaryDir files;
        const QString panorama = panoramaFile(files.filePath("a.png"));
        RunApp r(graphOf(panorama));
        QVERIFY(r.app.open());
        QCOMPARE(r.runs->imageFile("look"), panorama); // before a run: the picture it looks into
        QVERIFY(r.app.model.addPanoramaView("look"));
        QVERIFY(r.app.model.setPanoramaAspect("look", "1:1"));
        QVERIFY(r.app.model.selectPanoramaView("look", 0));
        r.run();
        const QString first = r.runs->imageFile("look");
        QVERIFY(first != panorama && QFileInfo(first).isFile());
        QCOMPARE(QImage(first).size(), QSize(1024, 683)); // view 1 is 3:2
        QVERIFY(r.app.model.selectPanoramaView("look", 1));
        const QString second = r.runs->imageFile("look");
        QVERIFY(second != first && second != panorama);
        QCOMPARE(QImage(second).size(), QSize(1024, 1024)); // view 2 is 1:1
        // The face keeps looking into the panorama (a view shown as the panorama is a flat picture, warped), run or not.
        QCOMPARE(r.runs->panoramaSource("look"), panorama);
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = r.byName("panoramaView")) && face->width() > 10);
        // The file is looked up again whenever the card's picture changes (a run does): then too it is the panorama, not the view.
        QUrl again;
        QVERIFY(QMetaObject::invokeMethod(face, "fileFor", Q_RETURN_ARG(QUrl, again), Q_ARG(QUrl, face->property("thumbnail").toUrl())));
        QCOMPARE(again.toLocalFile(), panorama);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The focal length field takes a number; letters are not one and change nothing (they were read as 0, which holds to 10 mm).
    void theFocalFieldIgnoresWhatIsNotANumber() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = r.byName("panoramaFocal")) && field->width() > 10);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(field));
        QTRY_VERIFY(field->hasActiveFocus());
        for (const char letter : QByteArray("abc"))
            QTest::keyClick(r.app.window, letter);
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QCOMPARE(r.steps(), 0);
        QCOMPARE(viewsOf(r.app.model).first().toObject().value("focal").toDouble(), 24.0);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(field));
        QTRY_VERIFY(field->hasActiveFocus());
        for (const char digit : QByteArray("50"))
            QTest::keyClick(r.app.window, digit);
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(viewsOf(r.app.model).first().toObject().value("focal").toDouble(), 50.0);
        QCOMPARE(r.steps(), 1);
    }
};

QTEST_MAIN(TestCanvasPanorama)
#include "test_canvas_panorama.moc"
