// 360 View's face in the real window, drawn on a GPU (#1132, spec 14.2): the look through the selected view's camera, after a drag, after a
// zoom, and after Add view with two chips; and the saved pictures of those two views against the face's own pixels.
//
// Needs a GPU (the software scene graph draws no shader), so it is skipped unless FUGUE_GPU_SHOT names a folder for its pictures; run it in
// a hidden session, never on the desktop:
//
//   bin/gpu-shot test_panorama_face_gpu
//
// The panorama is made here: a sky over a ground with a grid every 15 degrees, the longitudes written along the horizon and coloured discs.
// Each view's saved picture is the node's own kernel (nodes::panoramaView); the face must show the same picture, within what a GPU's filter
// and the kernel's bicubic differ by.

#include <QDir>
#include <QLinearGradient>
#include <QPainter>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"
#include "../readme_shot.h"
#include "engine/panorama_view.h"
#include "nodes/panorama_projection.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

using namespace canvas_test;
using fugue::CanvasRuns;
using fugue::RunService;
using fugue::RunSetup;
using fugue::nodes::Pixels;

namespace {

QImage madeUpPanorama(int width) {
    const int height = width / 2;
    QImage image(width, height, QImage::Format_RGB32);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    QLinearGradient sky(0, 0, 0, height);
    sky.setColorAt(0.0, QColor("#16336b"));
    sky.setColorAt(0.42, QColor("#8dc0ea"));
    sky.setColorAt(0.5, QColor("#ece6cf"));
    sky.setColorAt(0.52, QColor("#6f8750"));
    sky.setColorAt(1.0, QColor("#26361d"));
    p.fillRect(image.rect(), sky);
    const auto x = [&](double lon) { return (lon + 180) / 360 * width; };
    const auto y = [&](double lat) { return (90 - lat) / 180 * height; };
    for (int lon = -180; lon < 180; lon += 15) {
        p.setPen(QPen(QColor(255, 255, 255, lon % 90 == 0 ? 190 : 100), lon % 90 == 0 ? width / 700.0 : width / 1400.0));
        p.drawLine(QPointF(x(lon), 0), QPointF(x(lon), height));
    }
    for (int lat = -75; lat <= 75; lat += 15) {
        p.setPen(QPen(QColor(255, 255, 255, lat == 0 ? 190 : 100), lat == 0 ? width / 700.0 : width / 1400.0));
        p.drawLine(QPointF(0, y(lat)), QPointF(width, y(lat)));
    }
    // Buildings on the horizon, and the longitudes written under it.
    for (int lon = -165; lon < 180; lon += 30) {
        const double tall = 0.03 + 0.012 * (((lon / 30) % 4 + 4) % 4);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor::fromHsv((lon + 180) * 359 / 360, 150, 190));
        p.drawRect(QRectF(x(lon) - width / 90.0, y(0) - height * tall, width / 45.0, height * tall));
        p.setPen(Qt::white);
        QFont font = p.font();
        font.setPixelSize(width / 60);
        font.setBold(true);
        p.setFont(font);
        p.drawText(QRectF(x(lon) - width / 40.0, y(0) + height * 0.01, width / 20.0, height * 0.08), Qt::AlignCenter, QString::number(lon));
    }
    const struct { double lon, lat; QColor colour; } discs[] = {{0, 0, "#e53935"}, {90, 0, "#43a047"}, {-90, 0, "#1e88e5"}, {180, 0, "#fdd835"},
                                                                 {0, 40, "#00acc1"}, {45, 20, "#d81b60"}, {-45, 30, "#fb8c00"}, {0, -40, "#8e24aa"}};
    for (const auto &disc : discs) {
        const double r = width / 360.0 * 4;
        p.setPen(QPen(Qt::white, width / 1000.0));
        p.setBrush(disc.colour);
        p.drawEllipse(QPointF(x(disc.lon), y(disc.lat)), r * 1.8, r * 1.8 * 0.75);
    }
    return image;
}

Pixels pixelsOf(const QImage &image) {
    const QImage rgb = image.convertToFormat(QImage::Format_RGB888);
    Pixels p(rgb.width(), rgb.height(), 3);
    for (int row = 0; row < rgb.height(); ++row)
        for (int col = 0; col < rgb.width(); ++col)
            for (int c = 0; c < 3; ++c)
                p.at(col, row, c) = rgb.constScanLine(row)[col * 3 + c] / 255.0f;
    return p;
}

QImage imageOf(const Pixels &p) {
    QImage image(p.width, p.height, QImage::Format_RGB888);
    for (int row = 0; row < p.height; ++row)
        for (int col = 0; col < p.width; ++col)
            for (int c = 0; c < 3; ++c)
                image.scanLine(row)[col * 3 + c] = uchar(std::lround(std::clamp(p.at(col, row, c), 0.0f, 1.0f) * 255));
    return image;
}

QByteArray graphOf(const QString &file) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
    "look": {"type": "fugue/panorama-view", "version": "1.0.0", "inputs": {"picture": {"from": "load.image"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "look.views"}}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "look": {"pos": [300, 0], "size": [560, 0]}, "save": {"pos": [900, 0]}}, "view": {"center": [500, 250], "zoom": 1}}
})").arg(file).toUtf8();
}

struct RunApp {
    App app;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;

    explicit RunApp(const QByteArray &graph) : app(load(graph), {}, Look{"catppuccin", 8}) {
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
    ~RunApp() {
        qDeleteAll(app.engine.rootObjects());
        runs.reset();
        service.reset();
    }
    QQuickItem *byName(const QString &name) const { return item(app.window->contentItem(), name); }
    QPoint centre(QQuickItem *in) const { return in->mapToScene(QPointF(in->width() / 2, in->height() / 2)).toPoint(); }
};

// The mean difference per channel, 0..255, between two pictures of one size, leaving out `border` pixels all round.
double meanDifference(const QImage &a, const QImage &b, int border) {
    double sum = 0;
    qint64 n = 0;
    for (int y = border; y < a.height() - border; ++y)
        for (int x = border; x < a.width() - border; ++x) {
            const QRgb p = a.pixel(x, y), q = b.pixel(x, y);
            sum += qAbs(qRed(p) - qRed(q)) + qAbs(qGreen(p) - qGreen(q)) + qAbs(qBlue(p) - qBlue(q));
            n += 3;
        }
    return n ? sum / n : 255;
}

} // namespace

class TestPanoramaFaceGpu : public QObject {
    Q_OBJECT

private slots:
    void theFaceLooksAroundAndItsViewsAreTheSavedPictures() {
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        if (shots.isEmpty())
            QSKIP("needs a GPU: set FUGUE_GPU_SHOT to a folder (bin/gpu-shot)");
        QDir().mkpath(shots);
        QTemporaryDir files;
        const QImage pano = madeUpPanorama(4096);
        const QString file = files.filePath("panorama.png");
        QVERIFY(pano.save(file, "PNG"));
        QVERIFY(pano.save(shots + "/panorama.png", "PNG"));
        const Pixels source = pixelsOf(pano);

        RunApp r(graphOf(file));
        QVERIFY(r.app.open());
        r.app.window->resize(1100, 760);
        QTest::qWait(50);
        QMetaObject::invokeMethod(r.app.canvas, "applyView");
        if (r.app.window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software)
            QSKIP("the software scene graph draws no shader");
        r.app.model.select({"look"});
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = r.byName("panoramaView")) && face->width() > 100);
        QQuickItem *shade = r.byName("panoramaLook");
        QTRY_VERIFY_WITH_TIMEOUT(shade && shade->isVisible(), 20000);
        QQuickItem *pointer = r.byName("panoramaPointer");
        QQuickItem *frame = r.byName("panoramaFrame");
        QVERIFY(pointer && frame);
        QQuickItem *card = r.byName("node-look");
        QVERIFY(card);

        const auto shot = [&](const QString &name) {
            QTest::mouseMove(r.app.window, QPoint(2, r.app.window->height() - 2));
            QTest::qWait(250);
            const QImage whole = test_support::grab(r.app.window);
            QVERIFY(!whole.isNull());
            const QRect area = QRectF(card->mapToScene(QPointF(0, 0)), QSizeF(card->width(), card->height())).adjusted(-24, -24, 24, 24).toRect()
                                   .intersected(whole.rect());
            QVERIFY(whole.copy(area).save(shots + "/" + name + ".png"));
        };
        // The face's own pixels of the frame, and the node's kernel at that size: the same picture.
        const auto compare = [&](int view, const QString &name) {
            const QVariantMap now = r.app.model.panoramaViews("look");
            const QVariantMap v = now.value("views").toList().at(view).toMap();
            const fugue::panorama::Camera camera{v.value("yaw").toDouble(), v.value("pitch").toDouble(), v.value("roll").toDouble(), v.value("focal").toDouble()};
            const QRect inFrame = QRectF(frame->mapToScene(QPointF(0, 0)), QSizeF(frame->width(), frame->height())).toRect();
            const QImage whole = test_support::grab(r.app.window);
            QVERIFY(!whole.isNull());
            const QImage seen = whole.copy(inFrame).convertToFormat(QImage::Format_RGB888);
            const QImage made = imageOf(fugue::nodes::panoramaView(source, camera, inFrame.width(), inFrame.height()));
            QVERIFY(seen.save(shots + "/" + name + "-face.png"));
            QVERIFY(made.save(shots + "/" + name + "-saved-at-face-size.png"));
            const auto size = fugue::panorama::frameSize(v.value("aspect").toString(), 1024);
            QVERIFY(size.has_value());
            QVERIFY(imageOf(fugue::nodes::panoramaView(source, camera, (*size)[0], (*size)[1])).save(shots + "/" + name + "-saved.png"));
            const double difference = meanDifference(seen, made, 3);
            qInfo("%s: the face and the saved picture differ by %.2f of 255", qPrintable(name), difference);
            QVERIFY2(difference < 5, qPrintable(QString("%1: %2").arg(name).arg(difference)));
        };

        QTest::qWait(300);
        shot("1-at-rest");
        compare(0, "view1-at-rest");

        // A drag to the left (the picture follows the pointer), then up.
        const QPoint middle = r.centre(pointer);
        r.app.drag(Qt::LeftButton, middle, middle + QPoint(-120, 40));
        QTRY_VERIFY(qAbs(r.app.model.panoramaViews("look").value("views").toList().at(0).toMap().value("yaw").toDouble()) > 10);
        shot("2-after-drag");
        compare(0, "view1-after-drag");

        // The wheel: zoom in with five notches.
        for (int i = 0; i < 5; ++i) {
            const QPointF at = pointer->mapToScene(QPointF(pointer->width() / 2, pointer->height() / 2));
            QWheelEvent wheel(at, r.app.window->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton, {}, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(r.app.window, &wheel);
            QTest::qWait(30);
        }
        QTRY_VERIFY_WITH_TIMEOUT(r.app.model.panoramaViews("look").value("views").toList().at(0).toMap().value("focal").toDouble() > 30, 3000);
        shot("3-after-zoom");
        compare(0, "view1-after-zoom");

        // Add view: the camera is kept as view 2, then it is turned and made a portrait; two chips.
        QQuickItem *add = r.byName("panoramaAdd");
        QVERIFY(add);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(add));
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("views").toList().size(), 2);
        QVERIFY(r.app.model.setPanoramaAspect("look", "9:16"));
        r.app.drag(Qt::LeftButton, middle, middle + QPoint(-260, -30));
        QTRY_VERIFY(qAbs(r.app.model.panoramaViews("look").value("views").toList().at(1).toMap().value("yaw").toDouble()
                         - r.app.model.panoramaViews("look").value("views").toList().at(0).toMap().value("yaw").toDouble()) > 20);
        QTest::qWait(300);
        shot("4-two-views");
        compare(1, "view2");
        // View 1 again, with its chip.
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(r.byName("panoramaChip0")));
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QTest::qWait(300);
        shot("5-view-one-again");
        compare(0, "view1");
        // Across the 0/360 edge and at the pole, where a shader's longitude jumps: no seam, the same picture as the kernel's.
        QVERIFY(r.app.model.setPanoramaCamera("look", {{"yaw", 180}, {"pitch", 0}, {"focal", 18}}));
        QTest::qWait(300);
        shot("6-over-the-edge");
        compare(0, "view1-over-the-edge");
        QVERIFY(r.app.model.setPanoramaCamera("look", {{"yaw", 20}, {"pitch", 86}, {"focal", 20}}));
        QTest::qWait(300);
        shot("7-at-the-pole");
        compare(0, "view1-at-the-pole");
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
        qInfo("%s", qPrintable(shots));
    }
};

QTEST_MAIN(TestPanoramaFaceGpu)
#include "test_panorama_face_gpu.moc"
