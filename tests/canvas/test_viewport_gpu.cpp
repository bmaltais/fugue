// The 3D view's points drawn on a real GPU (spec 14.6, canvas/point_cloud_item.cpp): at the photo's own camera the
// cloud draws the photo back, pixel for pixel, and a camera moved to its right sees a near object move left against
// the far wall, so the GPU's picture follows engine/view_camera.h's conventions (axes, principal point, y down).
//
// Needs a GPU, so it is skipped unless FUGUE_GPU_SHOT names a folder for its pictures; run it in a hidden session,
// never on the desktop: bin/gpu-shot test_viewport_gpu (a headless sway, as bin/look-shot).
//
//
// And its Gaussian splats (spec 14.7, canvas/splat_pass.cpp): the GPU's picture is the processor render's
// (engine/splat_render.h) for the same camera. FUGUE_GPU_SHOT_SPLAT=<a folder with splat.ply and TripoSplat's
// camera.json> adds a real splat: both pictures, the sort's time and the frames a second while it orbits.
//
// Seam: PointCloudView in a QQuickView, read back with grabWindow.

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickView>
#include <QSurfaceFormat>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas/point_cloud_item.h"
#include "canvas/view_orbit.h"
#include "engine/points_file.h"
#include "splat_scene.h"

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

// The processor render of the item's frame at its size, as an image.
QImage rendered(const SplatSpec &spec, const view3d::Camera &camera, int width, int height) {
    std::string error;
    const splats::Cloud cloud = splats::upright(splats::read(spec.file.toStdString(), &error), spec.yaw, spec.source.pivot);
    const splats::Frame frame = splats::render(cloud, spec.source, camera, width, height);
    if (!frame.error.empty())
        qFatal("%s", frame.error.c_str());
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const float *p = &frame.rgb[(std::size_t(y) * width + x) * 3];
            image.setPixel(x, y, qRgb(qRound(p[0] * 255), qRound(p[1] * 255), qRound(p[2] * 255)));
        }
    return image;
}

struct Difference {
    double mean = 0; // levels of 255 a channel
    double far = 0;  // the share of pixels more than 8 levels off in a channel
};
Difference difference(const QImage &a, const QImage &b) {
    Difference d;
    for (int y = 0; y < a.height(); ++y)
        for (int x = 0; x < a.width(); ++x) {
            const QColor p = a.pixelColor(x, y), q = b.pixelColor(x, y);
            const int r = std::abs(p.red() - q.red()), g = std::abs(p.green() - q.green()), bl = std::abs(p.blue() - q.blue());
            d.mean += r + g + bl;
            d.far += std::max({r, g, bl}) > 8;
        }
    d.mean /= 3.0 * a.width() * a.height();
    d.far /= double(a.width()) * a.height();
    return d;
}

// One splat in a window of `size`, compared with the processor render from each camera.
void compare(const SplatSpec &spec, const QVariantMap &map, QSize size, const QList<std::pair<QString, view3d::Camera>> &cameras,
             const QString &shots, const QString &prefix, bool orbit) {
    QQuickView view;
    view.resize(size);
    auto *item = new PointCloudView(view.contentItem());
    item->setSize(QSizeF(size));
    item->setSmooth(false);
    item->setSplat(map);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    QTRY_COMPARE_WITH_TIMEOUT(item->status(), QStringLiteral("ready"), 20000);
    if (view.rendererInterface()->graphicsApi() == QSGRendererInterface::Software)
        QSKIP("the software scene graph draws no splats");
    for (const auto &[name, camera] : cameras) {
        const auto before = item->splatOrder();
        item->setCamera(cameraMap(camera));
        if (camera != view3d::Camera{})
            QTRY_VERIFY(item->splatOrder() != before);
        QTest::qWait(150);
        const qreal dpr = view.devicePixelRatio();
        QImage gpu = view.grabWindow().copy(0, 0, qRound(size.width() * dpr), qRound(size.height() * dpr)).convertToFormat(QImage::Format_RGB32);
        if (gpu.size() != size)
            gpu = gpu.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const QImage cpu = rendered(spec, camera, size.width(), size.height());
        gpu.save(shots + "/" + prefix + name + "-gpu.png");
        cpu.save(shots + "/" + prefix + name + "-cpu.png");
        const Difference d = difference(gpu, cpu);
        qInfo("%s%s: mean difference %.3f levels, %.3f%% of pixels over 8, sort %.1f ms, %.0f Gaussians a pixel%s", qPrintable(prefix),
              qPrintable(name), d.mean, 100 * d.far, item->sortMilliseconds(), item->splatOrder()->work,
              item->partial() ? ", partial" : "");
        QVERIFY2(d.mean < 1.0, qPrintable(QStringLiteral("mean %1").arg(d.mean)));
        QVERIFY2(d.far < 0.01, qPrintable(QStringLiteral("share %1").arg(d.far)));
    }
    if (!orbit)
        return;
    // Orbit as fast as frames come (no vsync): each frame a new camera, the sorts on their own threads; the longest
    // the window's thread was held between two of its turns.
    int frames = 0, sorts = 0;
    double sortTotal = 0;
    auto order = item->splatOrder();
    QObject::connect(&view, &QQuickWindow::frameSwapped, item, [&] {
        view3d::Camera camera;
        camera.azimuth = (++frames * 2) % 360 - 180;
        item->setCamera(cameraMap(camera));
        if (item->splatOrder() != order) {
            order = item->splatOrder();
            ++sorts;
            sortTotal += item->sortMilliseconds();
        }
        item->update();
    }, Qt::QueuedConnection);
    QElapsedTimer clock, turn;
    qint64 longest = 0;
    clock.start();
    turn.start();
    item->update();
    while (clock.elapsed() < 3000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        longest = std::max(longest, turn.restart());
        QThread::usleep(200);
    }
    qInfo("%sorbit: %.0f frames/s, %.0f sorts/s of %.1f ms, the window's thread held at most %lld ms; %d Gaussians at %dx%d",
          qPrintable(prefix), frames / 3.0, sorts / 3.0, sorts ? sortTotal / sorts : 0.0, static_cast<long long>(longest),
          item->pointCount(), size.width(), size.height());
}

} // namespace

class TestViewportGpu : public QObject {
    Q_OBJECT

private slots:
    void theGpuDrawsASplatAsTheProcessorDoes() {
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        if (shots.isEmpty())
            QSKIP("needs a GPU: set FUGUE_GPU_SHOT to a folder (bin/gpu-shot)");
        QDir().mkpath(shots);
        QTemporaryDir dir;
        const QString path = dir.filePath("splat.ply");
        std::string error;
        QVERIFY(splats::write(path.toStdString(), splat_scene::make(1500), &error));
        const QVariantMap map{{"file", path}, {"yaw", 150.0}, {"distance", 4.0}, {"width", 480}, {"height", 360},
                              {"fx", 520.0}, {"cx", 260.0}, {"cy", 170.0}};
        view3d::Camera mixed;
        mixed.azimuth = 40;
        mixed.elevation = 25;
        mixed.roll = 12;
        mixed.distance = 0.7;
        mixed.targetX = 0.1;
        mixed.lens = 1.3;
        view3d::Camera inside; // among the Gaussians: large ones, off the frame, behind the camera
        inside.azimuth = -70;
        inside.distance = 0.2;
        compare(splatSpec(map), map, QSize(480, 360), {{"neutral", {}}, {"mixed", mixed}, {"inside", inside}}, shots, "splat-", false);
        // A pitched photo: the pitch is in the GPU's camera as in the processor's, past the pole too.
        QVariantMap tilted = map;
        tilted.insert("pitch", 40.0);
        view3d::Camera past = mixed;
        past.elevation = 80;
        compare(splatSpec(tilted), tilted, QSize(480, 360), {{"neutral", {}}, {"mixed", mixed}, {"past", past}}, shots, "pitched-", false);

        const QString real = qEnvironmentVariable("FUGUE_GPU_SHOT_SPLAT");
        if (real.isEmpty())
            return;
        QFile file(real + "/camera.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject photo = QJsonDocument::fromJson(file.readAll()).object();
        const double fx = 512 / std::tan(photo.value("fov_deg").toDouble() * 3.14159265358979323846 / 360);
        const QVariantMap trial{{"file", real + "/splat.ply"},
                                {"yaw", photo.value("yaw_deg").toDouble()},
                                {"distance", photo.value("distance").toDouble()},
                                {"width", 1024},
                                {"height", 1024},
                                {"fx", fx},
                                {"cx", 511.5 + photo.value("shift_px_at_1024").toArray().at(0).toDouble()},
                                {"cy", 511.5 + photo.value("shift_px_at_1024").toArray().at(1).toDouble()}};
        view3d::Camera first;
        first.elevation = photo.value("pitch_deg").toDouble();
        view3d::Camera turned = first;
        turned.azimuth = 35;
        view3d::Camera close = turned;
        close.distance = 0.6;
        compare(splatSpec(trial), trial, QSize(800, 800), {{"photo", first}, {"turned", turned}, {"close", close}}, shots, "real-", true);
    }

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

int main(int argc, char **argv) {
    QSurfaceFormat format = QSurfaceFormat::defaultFormat();
    format.setSwapInterval(0); // frames as fast as the GPU makes them, for the timing
    QSurfaceFormat::setDefaultFormat(format);
    QGuiApplication app(argc, argv);
    TestViewportGpu test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_viewport_gpu.moc"
