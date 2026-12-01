// The 3D View node's face in the real window (spec 14.6): its viewport drawing a point cloud on the GPU, the camera
// numbers beside it, at rest and with the pointer over it (Reset, Photo). Pictures to look at, not a check of pixels
// (test_viewport_gpu.cpp checks the drawing against the camera maths).
//
// Needs a GPU, so it is skipped unless FUGUE_GPU_SHOT names a folder for its pictures; run it in a hidden session,
// never on the desktop:
//
//   FUGUE_GPU_SHOT_CLOUD=<a .ply from a run> FUGUE_GPU_SHOT_PHOTO=<its photo> bin/gpu-shot test_viewport_face_gpu
//
// Without FUGUE_GPU_SHOT_CLOUD the cloud is a made-up wall.

#include <QDir>
#include <QPainter>

#include "canvas_app.h"
#include "../readme_shot.h"
#include "canvas/widget_edit.h"
#include "engine/points_file.h"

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

} // namespace

class TestViewportFaceGpu : public QObject {
    Q_OBJECT

private slots:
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
