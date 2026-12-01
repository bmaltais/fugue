// The 3D view's points drawn on a real GPU (spec 14.6, canvas/point_cloud_item.cpp): at the photo's own camera the
// cloud draws the photo back, pixel for pixel, and a camera moved to its right sees a near object move left against
// the far wall, so the GPU's picture follows engine/view_camera.h's conventions (axes, principal point, y down).
//
// Needs a GPU, so it is skipped unless FUGUE_GPU_SHOT names a folder for its pictures; run it in a hidden session,
// never on the desktop: bin/gpu-shot test_viewport_gpu (a headless sway, as bin/look-shot).
//
// Seam: PointCloudView in a QQuickView, read back with grabWindow.

#include <QDir>
#include <QQuickView>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas/point_cloud_item.h"
#include "canvas/view_orbit.h"
#include "engine/points_file.h"

using namespace fugue;

namespace {

constexpr int kWidth = 320;
constexpr int kHeight = 200;

// A photo of a red ball (depth 3) before a checkered wall (depth 6), and its cloud: one point a pixel.
QImage makeScene(points::Cloud &cloud) {
    QImage photo(kWidth, kHeight, QImage::Format_RGB32);
    cloud.source = {kWidth, kHeight, 300.0, 300.0, 150.0, 104.0, 6.0};
    for (int v = 0; v < kHeight; ++v)
        for (int u = 0; u < kWidth; ++u) {
            const double du = u - 160, dv = v - 100;
            const bool ball = du * du + dv * dv < 40 * 40;
            const double z = ball ? 3.0 : 6.0;
            QColor colour = ball ? QColor(220, 30, 30) : ((u / 20 + v / 20) % 2 ? QColor(40, 120, 200) : QColor(230, 220, 120));
            photo.setPixelColor(u, v, colour);
            const view3d::Vec3 p = view3d::unproject(cloud.source, u, v, z);
            cloud.xyz.insert(cloud.xyz.end(), {float(p[0]), float(p[1]), float(p[2])});
            cloud.rgb.insert(cloud.rgb.end(), {std::uint8_t(colour.red()), std::uint8_t(colour.green()), std::uint8_t(colour.blue())});
        }
    return photo;
}

// The mean x of the red pixels.
double redCentre(const QImage &image) {
    double sum = 0;
    int count = 0;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x) {
            const QColor c = image.pixelColor(x, y);
            if (c.red() > 180 && c.green() < 80 && c.blue() < 80) {
                sum += x;
                ++count;
            }
        }
    return count ? sum / count : -1;
}

} // namespace

class TestViewportGpu : public QObject {
    Q_OBJECT

private slots:
    void theGpuDrawsWhatTheCameraSays() {
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        if (shots.isEmpty())
            QSKIP("needs a GPU: set FUGUE_GPU_SHOT to a folder (bin/gpu-shot)");
        QDir().mkpath(shots);
        QTemporaryDir dir;
        points::Cloud cloud;
        const QImage photo = makeScene(cloud);
        const QString path = dir.filePath("scene.ply");
        QVERIFY(points::write(path.toStdString(), cloud, nullptr));
        photo.save(shots + "/photo.png");

        QQuickView view;
        view.resize(kWidth, kHeight);
        auto *item = new PointCloudView(view.contentItem());
        item->setSize(QSizeF(kWidth, kHeight));
        item->setSmooth(false);
        item->setPointScale(1.15);
        item->setSource(path);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QTRY_COMPARE(item->status(), QStringLiteral("ready"));
        if (view.rendererInterface()->graphicsApi() == QSGRendererInterface::Software)
            QSKIP("the software scene graph draws no points");

        const auto grab = [&](const view3d::Camera &camera, const QString &name) {
            item->setCamera(cameraMap(camera));
            QTest::qWait(100);
            // The compositor may make the window larger than asked (sway tiles it): the item's corner of it.
            const qreal dpr = view.devicePixelRatio();
            QImage image = view.grabWindow().copy(0, 0, qRound(kWidth * dpr), qRound(kHeight * dpr)).convertToFormat(QImage::Format_RGB32);
            if (image.size() != QSize(kWidth, kHeight))
                image = image.scaled(kWidth, kHeight, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            image.save(shots + "/" + name + ".png");
            return image;
        };

        // The photo's camera: the photo back. A few edge pixels may differ (a point's square lands half a pixel off).
        view3d::Camera neutral;
        const QImage atPhoto = grab(neutral, "neutral");
        int off = 0;
        for (int y = 0; y < kHeight; ++y)
            for (int x = 0; x < kWidth; ++x) {
                const QColor a = atPhoto.pixelColor(x, y), b = photo.pixelColor(x, y);
                if (std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) + std::abs(a.blue() - b.blue()) > 60)
                    ++off;
            }
        qInfo("neutral: %d of %d pixels differ", off, kWidth * kHeight);
        QVERIFY2(off < kWidth * kHeight / 50, qPrintable(QStringLiteral("%1 pixels differ").arg(off)));
        QVERIFY(std::abs(redCentre(atPhoto) - 160) < 2);

        // The camera to its right (+ azimuth, Camera Move's sign): the near ball moves left against the wall.
        view3d::Camera right;
        right.azimuth = 15;
        const QImage moved = grab(right, "azimuth-15");
        qInfo("ball centre: %.1f at rest, %.1f at azimuth 15", redCentre(atPhoto), redCentre(moved));
        QVERIFY(redCentre(moved) > 0);
        QVERIFY(redCentre(moved) < redCentre(atPhoto) - 5);

        // Another shape, twice as wide: the photo in the middle, black beside it.
        item->setCamera(cameraMap(neutral));
        item->setShape({{"aspect", "custom"}, {"width", 2 * kWidth}, {"height", kHeight}});
        const QImage wide = grab(neutral, "twice-as-wide");
        QVERIFY(std::abs(redCentre(wide) - 160) < 2);
        for (int y = 0; y < kHeight; y += 10)
            for (const int x : {20, 60, 260, 300})
                QCOMPARE(wide.pixelColor(x, y).rgb(), QColor(Qt::black).rgb());
        QVERIFY(wide.pixelColor(90, 100).blue() > 60 && wide.pixelColor(230, 100).blue() > 60);
        item->setShape({});

        // Up, rolled, closer, through a longer lens: pictures to look at.
        view3d::Camera mixed;
        mixed.elevation = 20;
        mixed.roll = 10;
        mixed.distance = 0.8;
        mixed.lens = 1.3;
        grab(mixed, "elevation-roll-zoom");
    }
};

QTEST_MAIN(TestViewportGpu)
#include "test_viewport_gpu.moc"
