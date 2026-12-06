// The 3D View node's face in the real window (spec 14.6): its wheel, and its viewport drawing a point cloud on the GPU, the camera
// numbers beside it, at rest and with the pointer over it (Reset, Photo). Pictures to look at, not a check of pixels
// (test_viewport_gpu.cpp checks the drawing against the camera maths).
//
// Needs a GPU, so it is skipped unless FUGUE_GPU_SHOT names a folder for its pictures; run it in a hidden session,
// never on the desktop:
//
//   FUGUE_GPU_SHOT_CLOUD=<a .ply from a run> FUGUE_GPU_SHOT_PHOTO=<its photo> bin/gpu-shot test_viewport_face_gpu
//
// Without FUGUE_GPU_SHOT_CLOUD the cloud is a made-up wall.
//
// And the face with a Gaussian splat (spec 14.7), dark and light: before (the node's picture alone), the splat at rest
// and hovered, one too heavy to draw whole and one that cannot be read. FUGUE_GPU_SHOT_SPLAT=<a folder with splat.ply
// and TripoSplat's camera.json> shows a real one.

#include <QDir>
#include <QJsonArray>
#include <QPainter>

#include "canvas_app.h"
#include "../readme_shot.h"
#include "canvas/widget_edit.h"
#include "engine/points_file.h"
#include "splat_scene.h"

using namespace fugue;
using canvas_test::App;
using canvas_test::load;

namespace {

// A wall of colour bands 5 deep, one point a pixel of a 480 x 270 photo, with a nearer box in the middle.
QString madeUpCloud(const QString &folder) {
    points::Cloud cloud;
    cloud.source = view3d::Source{480, 270, 450, 450, 239.5, 134.5, 5.0};
    for (int v = 0; v < 270; ++v)
        for (int u = 0; u < 480; ++u) {
            const bool box = std::abs(u - 240) < 60 && std::abs(v - 135) < 50;
            const view3d::Vec3 p = view3d::unproject(cloud.source, u, v, box ? 3.0 : 5.0);
            cloud.xyz.insert(cloud.xyz.end(), {float(p[0]), float(p[1]), float(p[2])});
            const QColor colour = box ? QColor(220, 90, 40) : QColor::fromHsv((u / 40) * 30 % 360, 120, 200);
            cloud.rgb.insert(cloud.rgb.end(), {std::uint8_t(colour.red()), std::uint8_t(colour.green()), std::uint8_t(colour.blue())});
        }
    const QString path = QDir(folder).filePath("wall.ply");
    points::write(path.toStdString(), cloud, nullptr);
    return path;
}

// The splat the face shows: the trial's through its predicted camera, or a made-up one; `elevation` its photo's.
QVariantMap splatMap(const QString &folder, double *elevation) {
    const QString real = qEnvironmentVariable("FUGUE_GPU_SHOT_SPLAT");
    if (real.isEmpty()) {
        const QString path = QDir(folder).filePath("splat.ply");
        splats::write(path.toStdString(), splat_scene::make(1500), nullptr);
        *elevation = 10;
        return {{"file", path}, {"yaw", 150.0}, {"distance", 4.0}, {"width", 480}, {"height", 360}, {"fx", 520.0}};
    }
    QFile file(real + "/camera.json");
    if (!file.open(QIODevice::ReadOnly))
        qFatal("no camera.json in FUGUE_GPU_SHOT_SPLAT");
    const QJsonObject photo = QJsonDocument::fromJson(file.readAll()).object();
    const double fx = 512 / std::tan(photo.value("fov_deg").toDouble() * 3.14159265358979323846 / 360);
    const QJsonArray shift = photo.value("shift_px_at_1024").toArray();
    *elevation = photo.value("pitch_deg").toDouble();
    return {{"file", real + "/splat.ply"},   {"yaw", photo.value("yaw_deg").toDouble()},
            {"distance", photo.value("distance").toDouble()},
            {"width", 1024},                 {"height", 1024},
            {"fx", fx},                      {"cx", 511.5 + shift.at(0).toDouble()},
            {"cy", 511.5 + shift.at(1).toDouble()}};
}

} // namespace

class TestViewportFaceGpu : public QObject {
    Q_OBJECT

private slots:
    // The wheel, which needs no GPU: a selected view takes it, and never from under another card, over that card's field either
    // (there the cover over the nodes is not active).
    void aWheelNeverMovesAViewUnderAnotherCard() {
        App app(load(R"({"fugue": 1, "graph": {"nodes": {
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {}},
            "over": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "a.png"}}}},
          "layout": {"nodes": {"view": {"pos": [40, 10], "size": [400, 0]}, "over": {"pos": [600, 10]}},
                     "view": {"center": [300, 300], "zoom": 1}}})"));
        QVERIFY(app.open());
        app.window->resize(1000, 800);
        QTest::qWait(50);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        QImage plain(480, 270, QImage::Format_RGB32);
        plain.fill(Qt::gray);
        const QString photo = app.dir.filePath("photo.png");
        plain.save(photo);
        app.model.setRunState("view", {{"state", "cached"}, {"thumbnail", QUrl::fromLocalFile(photo).toString()},
                                       {"viewport", QVariantMap{{"points", madeUpCloud(app.dir.path())}}}});
        app.model.select({"view"});
        QQuickItem *viewport = nullptr;
        QTRY_VERIFY((viewport = canvas_test::item(app.window->contentItem(), "viewport")));
        QTRY_COMPARE_WITH_TIMEOUT(canvas_test::item(viewport, "pointCloud")->property("status").toString(), QString("ready"), 10000);
        const QPointF mid = viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2));
        const auto wheel = [&](Qt::KeyboardModifiers modifiers) {
            QWheelEvent event(mid, app.window->mapToGlobal(mid), QPoint(), QPoint(0, 120), Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(app.window, &event);
            QTest::qWait(50);
        };
        const qreal still = app.zoom();
        wheel({});
        QCOMPARE(app.zoom(), still); // the view's

        const auto field = [&]() -> QQuickItem * {
            QList<QQuickItem *> todo{app.window->contentItem()};
            while (!todo.isEmpty()) {
                QQuickItem *at = todo.takeFirst();
                if (at->objectName() == "inputWidget" && at->property("nodeId").toString() == "over" && at->property("name").toString() == "file")
                    return at;
                todo << at->childItems();
            }
            return nullptr;
        };
        QVERIFY(field());
        const auto centre = [&] { return field()->mapToScene(QPointF(field()->width() / 2, field()->height() / 2)); };
        const QPointF by = (mid - centre()) / app.zoom();
        app.model.beginMove("over");
        app.model.moveBy(by.x(), by.y());
        app.model.endMove();
        QTRY_VERIFY((centre() - mid).manhattanLength() <= 2);
        QTest::qWait(50);
        // The view's node is still the selected one, and under the other card.
        QCOMPARE(app.model.selectedIds(), QStringList{"view"});
        const QPointF world = (mid - QPointF(app.screen(0, 0))) / app.zoom();
        QCOMPARE(app.model.nodeAt(world.x(), world.y()), QStringLiteral("over"));
        const qreal graph = app.zoom();
        wheel({});
        QVERIFY2(app.zoom() > graph, "the canvas takes a wheel over the covering card");
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Yaw and Pitch on the viewport: they read the camera as it moves, and a typed number is one undo step the node shows.
    void theYawAndPitchFieldsReadADragAndTypeAStep_data() {
        QTest::addColumn<QString>("theme");
        QTest::newRow("dark") << QString();
        QTest::newRow("light") << QStringLiteral("catppuccin-latte");
    }
    void theYawAndPitchFieldsReadADragAndTypeAStep() {
        QFETCH(QString, theme);
        // With FUGUE_GPU_SHOT set the face is also saved (the fields draw without a GPU; the points do not).
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        App app(load(R"({"fugue": 1, "graph": {"nodes": {
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"azimuth": 10}}}},
          "layout": {"nodes": {"view": {"pos": [40, 10], "size": [400, 0]}},
                     "view": {"center": [300, 300], "zoom": 1}}})"),
                {}, canvas_test::Look{theme});
        QVERIFY(app.open());
        app.window->resize(1000, 800);
        QTest::qWait(50);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        QImage plain(480, 270, QImage::Format_RGB32);
        plain.fill(Qt::gray);
        const QString photo = app.dir.filePath("photo.png");
        plain.save(photo);
        app.model.setRunState("view", {{"state", "cached"}, {"thumbnail", QUrl::fromLocalFile(photo).toString()},
                                       {"viewport", QVariantMap{{"points", madeUpCloud(app.dir.path())}}}});
        app.model.select({"view"});
        QQuickItem *viewport = nullptr;
        QTRY_VERIFY((viewport = canvas_test::item(app.window->contentItem(), "viewport")));
        QTRY_COMPARE_WITH_TIMEOUT(canvas_test::item(viewport, "pointCloud")->property("status").toString(), QString("ready"), 10000);
        const QPointF mid = viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2));
        const auto shot = [&](const char *what) {
            if (shots.isEmpty())
                return;
            QDir().mkpath(shots);
            QVERIFY(readme_shot::graphOnly(app.window, app.canvas).save(shots + "/yaw-pitch-" + QTest::currentDataTag() + "-" + what + ".png"));
        };
        QTest::mouseMove(app.window, QPoint(2, 2));
        QTest::qWait(100);
        shot("rest");
        QTest::mouseMove(app.window, mid.toPoint());
        QQuickItem *yaw = nullptr;
        QQuickItem *pitch = nullptr;
        QTRY_VERIFY((yaw = canvas_test::item(viewport, "viewportYaw")) && yaw->isVisible());
        pitch = canvas_test::item(viewport, "viewportPitch");
        QVERIFY(pitch);
        QCOMPARE(yaw->property("text").toString(), QString("10°"));
        QCOMPARE(pitch->property("text").toString(), QString("0°"));
        const auto center = [&](QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); };
        const auto type = [&](const char *text) {
            for (const char *c = text; *c; ++c)
                QTest::keyClick(app.window, *c);
        };
        const int before = app.model.undoStack()->count();
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(pitch));
        QTRY_VERIFY(pitch->hasActiveFocus());
        type("25,5");
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_COMPARE(pitch->property("text").toString(), QString("25.5°"));
        QCOMPARE(app.model.undoStack()->count(), before + 1);
        QCOMPARE(app.model.undoStack()->undoText(), QStringLiteral("Move view"));
        QCOMPARE(app.model.viewCamera("view").value("camera").toMap().value("elevation").toDouble(), 25.5);
        QCOMPARE(app.model.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 10.0);
        QTest::qWait(100);
        shot("typed");
        // Past the node's limit it is held there, and shown as held.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(pitch));
        QTRY_VERIFY(pitch->hasActiveFocus());
        type("120");
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_COMPARE(pitch->property("text").toString(), QString("89°"));
        // Escape puts the typed text back and writes nothing.
        const int steps = app.model.undoStack()->count();
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(yaw));
        QTRY_VERIFY(yaw->hasActiveFocus());
        type("-40");
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_COMPARE(yaw->property("text").toString(), QString("10°"));
        QCOMPARE(app.model.undoStack()->count(), steps);
        // A number typed and not entered is applied when a press in the view takes the focus (before the drag owns the camera).
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(yaw));
        QTRY_VERIFY(yaw->hasActiveFocus());
        type("30");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, (mid + QPointF(0, 40)).toPoint());
        QTRY_COMPARE(yaw->property("text").toString(), QString("30°"));
        QCOMPARE(app.model.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 30.0);
        // Arrow keys in a field do not move the camera; Up steps the number by a degree.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(yaw));
        QTRY_VERIFY(yaw->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Right);
        QTest::keyClick(app.window, Qt::Key_Left);
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_COMPARE(yaw->property("text").toString(), QString("31°"));
        QCOMPARE(app.model.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 31.0);
        QCOMPARE(app.model.viewCamera("view").value("camera").toMap().value("target_x").toDouble(), 0.0);
        // Only a degree sign left: nothing is applied.
        QTest::keyClick(app.window, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(app.window, Qt::Key_Backspace);
        QTest::keyClick(app.window, 0xB0 /* degree sign */);
        QTest::keyClick(app.window, Qt::Key_Return);
        QCOMPARE(app.model.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 31.0);
        // Undo while the field is not edited: it follows, and a focus pass does not bring the old number back.
        app.model.undoStack()->undo();
        QTRY_COMPARE(yaw->property("text").toString(), QString("30°"));
        const int settled = app.model.undoStack()->count();
        // Clicking in and away without typing writes nothing either (the shown number is rounded).
        QTest::mouseClick(app.window, Qt::LeftButton, {}, center(yaw));
        QTRY_VERIFY(yaw->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Return);
        QCOMPARE(app.model.undoStack()->count(), settled);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A viewport built from the first state that carries it (no preview-size change after) shows the node's angles in the fields.
    void theYawAndPitchFieldsShowTheNodesAnglesAtOnce() {
        App app(load(R"({"fugue": 1, "graph": {"nodes": {
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"azimuth": 10, "elevation": 4}}}},
          "layout": {"nodes": {"view": {"pos": [40, 10], "size": [400, 0]}},
                     "view": {"center": [300, 300], "zoom": 1}}})"));
        QVERIFY(app.open());
        app.window->resize(1000, 800);
        QTest::qWait(50);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        QImage plain(480, 270, QImage::Format_RGB32);
        plain.fill(Qt::gray);
        const QString photo = app.dir.filePath("photo.png");
        plain.save(photo);
        const QString thumbnail = QUrl::fromLocalFile(photo).toString();
        app.model.setRunState("view", {{"state", "cached"}, {"thumbnail", thumbnail}});
        QTest::qWait(100);
        app.model.setRunState("view", {{"state", "cached"}, {"thumbnail", thumbnail},
                                       {"viewport", QVariantMap{{"points", madeUpCloud(app.dir.path())}}}});
        app.model.select({"view"});
        QQuickItem *viewport = nullptr;
        QTRY_VERIFY((viewport = canvas_test::item(app.window->contentItem(), "viewport")));
        QTRY_COMPARE_WITH_TIMEOUT(canvas_test::item(viewport, "pointCloud")->property("status").toString(), QString("ready"), 10000);
        QTest::mouseMove(app.window, viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2)).toPoint());
        QQuickItem *yaw = nullptr;
        QTRY_VERIFY((yaw = canvas_test::item(viewport, "viewportYaw")) && yaw->isVisible());
        QQuickItem *pitch = canvas_test::item(viewport, "viewportPitch");
        QVERIFY(pitch);
        QCOMPARE(yaw->property("text").toString(), QString("10°"));
        QCOMPARE(pitch->property("text").toString(), QString("4°"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theFaceShowsASplat_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("type");
        QTest::newRow("dark") << QString() << QStringLiteral("fugue/view-3d");
        QTest::newRow("light") << QStringLiteral("catppuccin-latte") << QStringLiteral("fugue/view-3d");
        // Object to 3D: the splat's pitch is its Source's, so the camera numbers start at 0.
        QTest::newRow("object-dark") << QString() << QStringLiteral("fugue/object-3d");
        QTest::newRow("object-light") << QStringLiteral("catppuccin-latte") << QStringLiteral("fugue/object-3d");
    }
    void theFaceShowsASplat() {
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        if (shots.isEmpty())
            QSKIP("needs a GPU: set FUGUE_GPU_SHOT to a folder (bin/gpu-shot)");
        QFETCH(QString, theme);
        QFETCH(QString, type);
        const bool object = type == QLatin1String("fugue/object-3d");
        QDir().mkpath(shots);
        App app(load(QString(R"({"fugue": 1, "graph": {"nodes": {
            "view": {"type": "%1", "version": "1.0.0", "inputs": {}}}},
          "layout": {"nodes": {"view": {"pos": [40, 10], "size": [400, 0]}}, "view": {"center": [240, 380], "zoom": 1}}})")
                         .arg(type)
                         .toUtf8()),
                {}, canvas_test::Look{theme});
        QVERIFY(app.open());
        app.window->resize(1000, 800);
        QTest::qWait(50);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        if (app.window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software)
            QSKIP("the software scene graph draws no splats");
        double elevation = 0;
        const QVariantMap splat = splatMap(app.dir.path(), &elevation);
        const QString photo = app.dir.filePath("photo.png");
        QImage plain(480, 480, QImage::Format_RGB32);
        plain.fill(QColor(90, 110, 140));
        plain.save(photo);
        const QString name = shots + "/splat-face-" + QTest::currentDataTag();
        const auto show = [&](const QVariantMap &viewport) {
            app.model.setRunState("view", {{"state", "cached"}, {"seconds", 0.3}, {"thumbnail", QUrl::fromLocalFile(photo).toString()},
                                           {"viewport", viewport}});
        };
        const auto shot = [&](const QString &what) {
            QTest::qWait(600);
            return readme_shot::graphOnly(app.window, app.canvas).save(name + what + ".png");
        };
        show({});
        QVERIFY(shot("-before"));
        QVariantMap posed = splat;
        if (object) {
            posed.insert("pitch", elevation);
            elevation = 0;
        }
        app.model.setViewCamera("view", {{"elevation", elevation}, {"azimuth", 25}});
        show({{"splat", posed}, {"overlay", QUrl::fromLocalFile(photo).toString()}});
        app.model.select({"view"});
        QQuickItem *viewport = nullptr;
        QTRY_VERIFY((viewport = canvas_test::item(app.window->contentItem(), "viewport")));
        QQuickItem *drawn = canvas_test::item(viewport, "pointCloud");
        QTRY_COMPARE_WITH_TIMEOUT(drawn->property("status").toString(), QString("ready"), 20000);
        QVERIFY(shot(""));
        QTest::mouseMove(app.window, viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2)).toPoint());
        QVERIFY(shot("-hover"));
        // The fields read what the rows say.
        QQuickItem *yawField = canvas_test::item(viewport, "viewportYaw");
        QQuickItem *pitchField = canvas_test::item(viewport, "viewportPitch");
        QVERIFY(yawField && pitchField);
        QCOMPARE(yawField->property("text").toString(), QString("25°"));
        QCOMPARE(pitchField->property("text").toString(), QString("%1°").arg(std::round(elevation * 10) / 10));
        QTest::mouseMove(app.window, QPoint(5, 5));

        // Large Gaussians over each other: the note.
        splats::Cloud heavy = splat_scene::make(6000);
        std::fill(heavy.scale.begin(), heavy.scale.end(), 2.0f);
        const QString heavyFile = app.dir.filePath("heavy.ply");
        QVERIFY(splats::write(heavyFile.toStdString(), heavy, nullptr));
        show({{"splat", QVariantMap{{"file", heavyFile}, {"distance", 4.0}, {"width", 480}, {"height", 480}, {"fx", 500.0}}}});
        QTRY_VERIFY_WITH_TIMEOUT((viewport = canvas_test::item(app.window->contentItem(), "viewport"))
                                     && canvas_test::item(viewport, "pointCloud")->property("partial").toBool(), 20000);
        QVERIFY(shot("-heavy"));
        QVariantMap gone = splat;
        gone.insert("file", app.dir.filePath("none.ply"));
        show({{"splat", gone}});
        QTRY_VERIFY((viewport = canvas_test::item(app.window->contentItem(), "viewport"))
                    && canvas_test::item(viewport, "pointCloud")->property("status").toString() == "error");
        QVERIFY(shot("-error"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        qInfo("%s", qPrintable(name));
    }

    void theFaceShowsTheCloud() {
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        if (shots.isEmpty())
            QSKIP("needs a GPU: set FUGUE_GPU_SHOT to a folder (bin/gpu-shot)");
        QDir().mkpath(shots);
        App app(load(R"({"fugue": 1, "graph": {"nodes": {
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"azimuth": 12, "elevation": 4}}}},
          "layout": {"nodes": {"view": {"pos": [40, 10], "size": [400, 0]}}, "view": {"center": [240, 380], "zoom": 1}}})"));
        QVERIFY(app.open());
        app.window->resize(1000, 800);
        QTest::qWait(50);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        if (app.window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software)
            QSKIP("the software scene graph draws no points");
        const QString cloud = qEnvironmentVariableIsSet("FUGUE_GPU_SHOT_CLOUD") ? qEnvironmentVariable("FUGUE_GPU_SHOT_CLOUD")
                                                                               : madeUpCloud(app.dir.path());
        QString photo = qEnvironmentVariable("FUGUE_GPU_SHOT_PHOTO");
        if (photo.isEmpty()) { // the node's picture before the cloud is read (its view, in a run)
            photo = app.dir.filePath("photo.png");
            QImage plain(480, 270, QImage::Format_RGB32);
            plain.fill(QColor(90, 110, 140));
            plain.save(photo);
        }
        app.model.setRunState("view", {{"state", "cached"},
                                       {"seconds", 0.3},
                                       {"thumbnail", QUrl::fromLocalFile(photo).toString()},
                                       {"viewport", QVariantMap{{"points", cloud},
                                                                {"overlay", QUrl::fromLocalFile(photo).toString()}}}});
        app.model.select({"view"});
        QQuickItem *viewport = canvas_test::item(app.window->contentItem(), "viewport");
        QVERIFY(viewport);
        QTRY_COMPARE_WITH_TIMEOUT(canvas_test::item(viewport, "pointCloud") ? canvas_test::item(viewport, "pointCloud")->property("status").toString()
                                                                            : QString("ready"),
                                  QString("ready"), 10000);
        QTest::qWait(600);
        QVERIFY(readme_shot::graphOnly(app.window, app.canvas).save(shots + "/face.png"));
        // The pointer over it: the Reset and Photo chips.
        const QPointF middle = viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2));
        QTest::mouseMove(app.window, middle.toPoint());
        QTest::qWait(400);
        QVERIFY(readme_shot::graphOnly(app.window, app.canvas).save(shots + "/face-hover.png"));
        // Another shape than the photo's, with the photo laid over the view where it is in the frame: at once, with no run.
        app.model.setViewCamera("view", {{"azimuth", 0}, {"elevation", 0}});
        for (const char *aspect : {"16:9", "9:16", "1:1"}) {
            QCOMPARE(app.model.widgets()->setValue("view", "aspect", aspect), QString());
            QTest::qWait(400);
            QVERIFY(readme_shot::graphOnly(app.window, app.canvas).save(shots + "/face-" + QString(aspect).replace(':', 'x') + ".png"));
        }
        app.model.setViewCamera("view", {{"azimuth", 12}});
        viewport->setProperty("overlayShown", true);
        QTest::qWait(400);
        QVERIFY(readme_shot::graphOnly(app.window, app.canvas).save(shots + "/face-overlay.png"));
        qInfo("%s", qPrintable(shots));
    }
};

QTEST_MAIN(TestViewportFaceGpu)
#include "test_viewport_face_gpu.moc"
