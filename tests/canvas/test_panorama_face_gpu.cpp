// 360 View's face in the real window, drawn on a GPU (#1132, #1135, spec 14.2): the look through the selected view's camera, after a drag, after a
// zoom, and after a click on the map adds a view; the saved pictures of those views against the face's own pixels; and the map with its
// numbered outlines at the node's default size, with one view and with four (one across the 0/360 edge, one over a pole).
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
#include "run_app.h"

using namespace canvas_test;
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
    for (int lon = -165; lon < 180; lon += 15) { // none on the 0/360 edge itself: a thin line there tells the face from the kernel by its filter, not its edge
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
    const struct { double lon, lat; QColor colour; } discs[] = {{0, 0, "#e53935"}, {90, 0, "#43a047"}, {-90, 0, "#1e88e5"}, {135, 0, "#fdd835"},
                                                                 {0, 40, "#00acc1"}, {45, 20, "#d81b60"}, {-45, 30, "#fb8c00"}, {0, -40, "#8e24aa"}};
    for (const auto &disc : discs) {
        const double r = width / 360.0 * 4;
        p.setPen(QPen(Qt::white, width / 1000.0));
        p.setBrush(disc.colour);
        p.drawEllipse(QPointF(x(disc.lon), y(disc.lat)), r * 1.8, r * 1.8 * 0.75);
    }
    // A soft glow just short of the edge, drawn on both sides of it: smooth, so the bicubic kernel and the face's bilinear filter agree on it, and
    // steep at the edge, so a texture that stops at its edge (as a coarse mip level does) instead of wrapping round it differs from the kernel.
    for (const double centre : {178.5, 178.5 - 360}) {
        QRadialGradient glow(QPointF(x(centre), y(5)), width / 360.0 * 4.5);
        glow.setColorAt(0, QColor(255, 255, 255, 230));
        glow.setColorAt(1, QColor(255, 255, 255, 0));
        p.setPen(Qt::NoPen);
        p.setBrush(glow);
        p.drawEllipse(QPointF(x(centre), y(5)), width / 360.0 * 4.5, width / 360.0 * 4.5);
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

// `size` is the card's width; 0 leaves the node at its default size.
QByteArray graphOf(const QString &file, int size = 440) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
    "look": {"type": "fugue/panorama-view", "version": "1.0.0", "inputs": {"picture": {"from": "load.image"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "look.views"}}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "look": {"pos": [300, 0]%2}, "save": {"pos": [900, 0]}}, "view": {"center": [500, 330], "zoom": 1}}
})").arg(file, size > 0 ? QStringLiteral(", \"size\": [%1, 0]").arg(size) : QString()).toUtf8();
}

// The mean difference per channel, 0..255, between two pictures of one size, leaving out `border` pixels all round and, when `columns`
// is given, looking only at those columns (the band of the 0/360 seam).
double meanDifference(const QImage &a, const QImage &b, int border, std::pair<int, int> columns = {0, 1 << 20}) {
    double sum = 0;
    qint64 n = 0;
    for (int y = border; y < a.height() - border; ++y)
        for (int x = std::max(border, columns.first); x < std::min(a.width() - border, columns.second); ++x) {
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
    // The map at the node's default size: the outlines are the frames' edges as the kernel projects them (curved, cut at the 0/360 edge,
    // round a pole), numbered, the picked one marked, and the live view under it. The outlines' pixels are checked against the kernel's
    // own projection of the frame (a point of each outline is where the kernel puts that edge), by eye on the pictures and by test here.
    void theMapAtTheDefaultNodeSize() {
        const QString shots = qEnvironmentVariable("FUGUE_GPU_SHOT");
        if (shots.isEmpty())
            QSKIP("needs a GPU: set FUGUE_GPU_SHOT to a folder (bin/gpu-shot)");
        QDir().mkpath(shots);
        QTemporaryDir files;
        const QImage pano = madeUpPanorama(4096);
        const QString file = files.filePath("panorama.png");
        QVERIFY(pano.save(file, "PNG"));
        RunApp r(graphOf(file, 0), Look{"catppuccin", 8});
        QVERIFY(r.app.open());
        r.app.window->resize(1100, 760);
        QTest::qWait(50);
        QMetaObject::invokeMethod(r.app.canvas, "applyView");
        if (r.app.window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software)
            QSKIP("the software scene graph draws no shader");
        r.app.model.select({"look"});
        QQuickItem *card = r.byName("node-look");
        QVERIFY(card);
        QQuickItem *shade = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((shade = r.byName("panoramaLook")) && shade->isVisible(), 20000);
        QQuickItem *map = r.byName("panoramaMap");
        QVERIFY(map);
        const auto shot = [&](const QString &name) {
            QTest::mouseMove(r.app.window, QPoint(2, r.app.window->height() - 2));
            QTest::qWait(300);
            const QImage whole = test_support::grab(r.app.window);
            QVERIFY(!whole.isNull());
            const QRect area = QRectF(card->mapToScene(QPointF(0, 0)), QSizeF(card->width(), card->height())).adjusted(-24, -24, 24, 24).toRect()
                                   .intersected(whole.rect());
            QVERIFY(whole.copy(area).save(shots + "/" + name + ".png"));
        };
        qInfo("default node: card %.0f x %.0f, map %.0f x %.0f", card->width(), card->height(), map->width(), map->height());
        shot("map-1-one-view");

        // Four views: one across the 0/360 edge, one holding the north pole, two overlapping near the middle.
        QVERIFY(r.app.model.addPanoramaView("look", 150, 5));
        QVERIFY(r.app.model.setPanoramaCamera("look", {{"yaw", 180}, {"pitch", 5}, {"focal", 20}}));
        QVERIFY(r.app.model.addPanoramaView("look", 20, 80));
        QVERIFY(r.app.model.addPanoramaView("look", 30, -5));
        QCOMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 3); // the last one added is the picked one
        shot("map-2-four-views");
        QCOMPARE(r.app.model.panoramaViews("look").value("views").toList().size(), 4);

        // The outline's pixels sit on the kernel's projection of the frame: sample the picked view's outline in the picture and find, for a few
        // points of the polyline, the stroke's bright pixels on the map at that point.
        const QImage whole = test_support::grab(r.app.window);
        const QPointF origin = map->mapToScene(QPointF(0, 0));
        const QVariantMap picked = r.app.model.panoramaViews("look").value("views").toList().at(3).toMap();
        const fugue::panorama::View view{{picked.value("yaw").toDouble(), picked.value("pitch").toDouble(), picked.value("roll").toDouble(),
                                          picked.value("focal").toDouble()}, picked.value("aspect").toString()};
        const auto lines = fugue::panorama::footprint(view);
        QVERIFY(!lines.isEmpty());
        int checked = 0, found = 0;
        for (const QPointF &p : lines.first()) {
            const QPoint at = (origin + QPointF(p.x() * map->width(), p.y() * map->height())).toPoint();
            if (!whole.rect().contains(at))
                continue;
            ++checked;
            // The picked outline is drawn in the mark colour (green) over a dark edge: some pixel within 2 px of the point is greener than the panorama's own.
            bool seen = false;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) {
                    const QColor c = whole.pixelColor(at + QPoint(dx, dy));
                    seen = seen || (c.green() > c.red() + 40 && c.green() > c.blue() + 25);
                }
            found += seen;
        }
        qInfo("outline of view 4: %d of %d points have the mark colour within 2 px", found, checked);
        QVERIFY(checked > 50);
        QVERIFY2(found > checked * 8 / 10, qPrintable(QString("%1 of %2").arg(found).arg(checked)));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
        qInfo("%s", qPrintable(shots));
    }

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

        RunApp r(graphOf(file), Look{"catppuccin", 8});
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
        // `seam`: the view is turned to the picture's 0/360 edge, which then runs down the middle of the frame: its band is compared on its own
        // (a mean over the whole frame would hide a narrow band a coarse mip level makes where the texture's edge is clamped, not wrapped).
        const auto compare = [&](int view, const QString &name, bool seam = false) {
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
            if (seam) {
                const int middle = seen.width() / 2, band = std::max(6, seen.width() / 25);
                // Column by column: a seam is a line a pixel or two wide, which the band's mean would dilute.
                double worst = 0;
                for (int x = middle - band; x < middle + band; ++x)
                    worst = std::max(worst, meanDifference(seen, made, 3, {x, x + 1}));
                qInfo("%s: in the band of the seam (%d columns) the worst column differs by %.2f of 255", qPrintable(name), 2 * band, worst);
                QVERIFY2(worst < 4, qPrintable(QString("%1: the seam band %2").arg(name).arg(worst)));
            }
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

        // A click on an empty spot of the map adds view 2 there, with view 1's lens; then it is turned and made a portrait.
        QQuickItem *map = r.byName("panoramaMap");
        QVERIFY(map);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(map, 0.2 * map->width(), 0.8 * map->height()));
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("views").toList().size(), 2);
        QVERIFY(r.app.model.setPanoramaAspect("look", "9:16"));
        r.app.drag(Qt::LeftButton, middle, middle + QPoint(-260, -30));
        QTRY_VERIFY(qAbs(r.app.model.panoramaViews("look").value("views").toList().at(1).toMap().value("yaw").toDouble()
                         - r.app.model.panoramaViews("look").value("views").toList().at(0).toMap().value("yaw").toDouble()) > 20);
        QTest::qWait(300);
        shot("4-two-views");
        QVERIFY(r.byName("panoramaOutline1"));
        compare(1, "view2");
        // View 1 again, by a click on its number on the map.
        QQuickItem *number = r.byName("panoramaNumber0");
        QVERIFY(number);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(number));
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QTest::qWait(300);
        shot("5-view-one-again");
        compare(0, "view1");
        // After the node ran, the face still looks into the panorama, not into the view the run made (that was drawn as if it were 360).
        r.run();
        QTest::qWait(300);
        shot("5b-after-a-run");
        compare(0, "view1-after-a-run");
        // Across the 0/360 edge and at the pole, where a shader's longitude jumps: no seam, the same picture as the kernel's.
        QVERIFY(r.app.model.setPanoramaCamera("look", {{"yaw", 180}, {"pitch", 0}, {"focal", 18}}));
        QTest::qWait(300);
        shot("6-over-the-edge");
        compare(0, "view1-over-the-edge", true);
        // Wide, so the texture is read two mip levels down: a texel is then about 4 of the picture's, and the edge is where it shows.
        QVERIFY(r.app.model.setPanoramaCamera("look", {{"yaw", 180}, {"pitch", 5}, {"focal", 10}}));
        QTest::qWait(300);
        shot("6b-over-the-edge-wide");
        compare(0, "view1-over-the-edge-wide", true);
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
