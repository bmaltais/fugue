// The 3D View node's render (spec 14.6): the processor's twin of the viewport's GPU draw, the blank areas it leaves,
// their mask and the smooth fill; and the point cloud file as the helper writes it (image.reconstruct, spec 8.1).
// Plain numbers, no window and no model.
//
// Seams: engine/view_render.h, engine/points_file.h.

#include <QTemporaryDir>
#include <QtTest>

#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>

#include "engine/points_file.h"
#include "engine/view_render.h"

using namespace fugue;
using namespace fugue::view3d;

namespace {

// A flat wall `depth` away, one point a photo pixel (or one every `step` pixels), each its own colour.
points::Cloud wall(int width, int height, double depth, int step = 1) {
    points::Cloud cloud;
    cloud.source = Source{width, height, 0.9 * width, 0.9 * width, (width - 1) / 2.0, (height - 1) / 2.0, depth};
    for (int v = 0; v < height; v += step)
        for (int u = 0; u < width; u += step) {
            const double centreU = u + (step - 1) / 2.0, centreV = v + (step - 1) / 2.0;
            const Vec3 p = unproject(cloud.source, centreU, centreV, depth);
            cloud.xyz.insert(cloud.xyz.end(), {float(p[0]), float(p[1]), float(p[2])});
            cloud.rgb.insert(cloud.rgb.end(), {std::uint8_t(u * 255 / width), std::uint8_t(v * 255 / height), 77});
        }
    return cloud;
}

int blanks(const Frame &frame) { return int(std::count(frame.blank.begin(), frame.blank.end(), 1)); }

void appendFloat(std::string &out, float value) {
    char bytes[4];
    std::memcpy(bytes, &value, 4);
    out.append(bytes, 4);
}

} // namespace

class TestViewRender : public QObject {
    Q_OBJECT

private slots:
    // ---- the render -----------------------------------------------------------------------

    void theNeutralCameraDrawsThePhotoBack() {
        const points::Cloud cloud = wall(40, 20, 3.0);
        const Frame frame = render(cloud, Camera{}, 40, 20);
        QCOMPARE(blanks(frame), 0);
        // Each pixel has its own point's colour: the squares (1.15 pixels) never spill a neighbour over its centre.
        for (int v = 0; v < 20; ++v)
            for (int u = 0; u < 40; ++u) {
                const std::size_t p = std::size_t(v) * 40 + u;
                QCOMPARE(qRound(frame.rgb[p * 3] * 255), u * 255 / 40);
                QCOMPARE(qRound(frame.rgb[p * 3 + 1] * 255), v * 255 / 20);
            }
    }

    void anotherShapeIsBlankBesideThePhoto() {
        points::Cloud cloud = wall(320, 160, 3.0);
        cloud.source = framed(cloud.source, {"custom", 320, 320});
        const Frame frame = render(cloud, Camera{}, 320, 320);
        for (int y = 0; y < 320; ++y)
            for (int x = 0; x < 320; x += 7)
                QCOMPARE(int(frame.blank[std::size_t(y) * 320 + x]), int(y < 80 || y >= 240));
        // The photo's pixel (12, 34) is drawn at (12, 34 + 80).
        QCOMPARE(qRound(frame.rgb[(std::size_t(114) * 320 + 12) * 3 + 1] * 255), 34 * 255 / 160);
    }

    void aCloudOnACoarserGridStillCoversThePhotoAndAnySize() {
        // The helper's cloud has a point every few photo pixels: the file's count says how many, and each square is that
        // much bigger, so the frame is still whole at the photo's size and at another.
        QTemporaryDir dir;
        const std::string path = dir.filePath("grid.ply").toStdString();
        std::string error;
        QVERIFY(points::write(path, wall(64, 32, 2.0, 4), &error));
        const points::Cloud cloud = points::read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(cloud.source.spacing, 4.0);
        QCOMPARE(blanks(render(cloud, Camera{}, 64, 32)), 0);
        QCOMPARE(blanks(render(cloud, Camera{}, 128, 64)), 0);
    }

    void aTurnUncoversWhatWasBehindAndTheNearerPointWins() {
        // A small near card in front of the wall: turned, the wall behind its old place shows blank, and where the card
        // covers the wall the card is drawn.
        points::Cloud cloud = wall(80, 40, 4.0);
        for (int v = 15; v < 25; ++v)
            for (int u = 35; u < 45; ++u) {
                const Vec3 p = unproject(cloud.source, u, v, 2.0);
                cloud.xyz.insert(cloud.xyz.end(), {float(p[0]), float(p[1]), float(p[2])});
                cloud.rgb.insert(cloud.rgb.end(), {255, 255, 255});
            }
        Camera turned;
        turned.azimuth = 10;
        const Frame frame = render(cloud, turned, 80, 40);
        QVERIFY(blanks(frame) > 0);
        int white = 0;
        for (std::size_t p = 0; p < frame.blank.size(); ++p)
            white += frame.rgb[p * 3 + 2] > 0.99f; // only the card is blue 255
        QVERIFY2(white >= 80, qPrintable(QString::number(white))); // the card is whole: the nearer point wins
    }

    void pointsNotPlacedOrBehindTheCameraAreLeftOut() {
        points::Cloud cloud = wall(20, 10, 3.0);
        cloud.confidence.assign(cloud.count(), 1.0f);
        cloud.confidence[0] = 0; // the top-left pixel's point was not placed
        QCOMPARE(render(cloud, Camera{}, 20, 10).blank[0], std::uint8_t(1));
        Camera behind;
        behind.azimuth = 180; // looking back at the photo's camera from beyond the wall: the wall is still in front
        behind.distance = 0.5;
        QVERIFY(blanks(render(cloud, behind, 20, 10)) < 200);
        Camera past; // turned round with the target before the photo's camera: the wall is behind the view
        past.azimuth = 180;
        past.targetZ = -1.5;
        past.distance = 0.4;
        QCOMPARE(blanks(render(cloud, past, 20, 10)), 200);
    }

    // ---- the mask and the smooth fill -----------------------------------------------------

    void theMaskGrowsBySquares() {
        std::vector<std::uint8_t> mask(9 * 7, 0);
        mask[3 * 9 + 4] = 1;
        const std::vector<std::uint8_t> out = grown(mask, 9, 7, 2);
        for (int y = 0; y < 7; ++y)
            for (int x = 0; x < 9; ++x)
                QCOMPARE(out[std::size_t(y) * 9 + x], std::uint8_t(std::abs(x - 4) <= 2 && std::abs(y - 3) <= 2));
        QVERIFY(grown(mask, 9, 7, 0) == mask);
    }

    void theDistanceIsExact() {
        std::vector<std::uint8_t> blank(7 * 5, 1);
        blank[0] = 0;                 // (0, 0)
        blank[4 * 7 + 6] = 0;         // (6, 4)
        const std::vector<float> d = distanceToFilled(blank, 7, 5);
        QCOMPARE(d[0], 0.0f);
        QCOMPARE(d[2 * 7 + 3], float(std::sqrt(13.0))); // (3, 2): 3, 2 from the first; 3, 2 from the second
        QCOMPARE(d[4 * 7 + 0], 4.0f);
        QCOMPARE(distanceToFilled(std::vector<std::uint8_t>(6, 1), 3, 2), std::vector<float>(6, 1e4f));
    }

    void pushPullKeepsWhatIsThereAndSpreadsItIntoTheBlanks() {
        Frame frame;
        frame.width = 16;
        frame.height = 8;
        frame.rgb.assign(16 * 8 * 3, 0.0f);
        frame.blank.assign(16 * 8, 1);
        for (int y = 0; y < 8; ++y) // the left quarter red, the rest blank
            for (int x = 0; x < 4; ++x) {
                frame.blank[std::size_t(y) * 16 + x] = 0;
                frame.rgb[(std::size_t(y) * 16 + x) * 3] = 1.0f;
            }
        const std::vector<float> filled = pushPull(frame);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 16; ++x) {
                const std::size_t p = std::size_t(y) * 16 + x;
                // Red as far as the pyramid reaches (8 levels of a 16 x 8 frame stop at 2 x 1, whose right half is empty), never darker
                // on the way; black beyond.
                const float red = filled[p * 3];
                QVERIFY2(x >= 10 ? red == 0.0f || std::abs(red - 1.0f) < 1e-4f : std::abs(red - 1.0f) < 1e-4f,
                         qPrintable(QStringLiteral("%1,%2: %3").arg(x).arg(y).arg(red)));
                QVERIFY(std::abs(filled[p * 3 + 1]) < 1e-6f);
            }
        smoothBlanks(frame, 3.0);
        QCOMPARE(frame.rgb[(3 * 16 + 2) * 3], 1.0f);         // kept
        QVERIFY(std::abs(frame.rgb[(3 * 16 + 4) * 3] - std::exp(-1.0f / 9)) < 1e-4f); // a pixel from the edge: exp(-(1/3)^2)
        QVERIFY(std::abs(frame.rgb[(3 * 16 + 5) * 3] - std::exp(-4.0f / 9)) < 1e-4f); // two
        QVERIFY(frame.rgb[(3 * 16 + 15) * 3] < 1e-4f);        // twelve away: faded to black
        Frame empty = frame;
        std::fill(empty.blank.begin(), empty.blank.end(), 1);
        std::fill(empty.rgb.begin(), empty.rgb.end(), 0.0f);
        smoothBlanks(empty, 3.0);
        QVERIFY(std::all_of(empty.rgb.begin(), empty.rgb.end(), [](float c) { return c == 0.0f; }));
    }

    // The fill costs the same whatever the hole: a distance found by looking at every blank pixel's neighbours does not.
    void aSmoothFillCostsTheSameWhateverTheHole() {
        const auto bestOfThree = [](int side) {
            Frame frame;
            frame.width = 1333;
            frame.height = 750;
            frame.rgb.assign(std::size_t(frame.width) * frame.height * 3, 0.5f);
            frame.blank.assign(std::size_t(frame.width) * frame.height, 0);
            for (int y = 100; y < 100 + side; ++y)
                for (int x = 200; x < 200 + side; ++x)
                    frame.blank[std::size_t(y) * frame.width + x] = 1;
            qint64 best = std::numeric_limits<qint64>::max();
            for (int round = 0; round < 3; ++round) {
                Frame copy = frame;
                QElapsedTimer timer;
                timer.start();
                smoothBlanks(copy, 40);
                best = std::min(best, timer.nsecsElapsed());
            }
            return best;
        };
        const qint64 small = bestOfThree(20), big = bestOfThree(500);
        QVERIFY2(big < 8 * small, qPrintable(QStringLiteral("%1 ns, %2 ns for the small hole").arg(big).arg(small)));
    }

    // ---- the helper's file ----------------------------------------------------------------

    void theHelpersFilePassesThrough() {
        // As image.reconstruct writes it: the three lines of the view's file, then its own comment, and a confidence
        // property after the colours (19 bytes a point); a 4 x 2 grid of an 8 x 4 photo.
        std::string text = "ply\nformat binary_little_endian 1.0\ncomment fugue points 1\ncomment fugue source 8 4 7.2 7.2 3.5 1.5\n"
                           "comment fugue pivot 2\ncomment fugue reconstruct {\"model\": \"vggt\", \"grid_width\": 4}\nelement vertex 8\n"
                           "property float x\nproperty float y\nproperty float z\nproperty uchar red\nproperty uchar green\n"
                           "property uchar blue\nproperty float confidence\nend_header\n";
        for (int i = 0; i < 8; ++i) {
            appendFloat(text, 0.1f * i);
            appendFloat(text, -0.1f * i);
            appendFloat(text, 2.0f);
            text += char(i);
            text += char(10 + i);
            text += char(20 + i);
            appendFloat(text, i == 3 ? 0.0f : 1.5f);
        }
        QTemporaryDir dir;
        const std::string path = dir.filePath("reconstruct.ply").toStdString();
        std::ofstream(path, std::ios::binary) << text;
        std::string error;
        const points::Cloud cloud = points::read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(cloud.count(), std::size_t(8));
        QCOMPARE(cloud.source.width, 8);
        QCOMPARE(cloud.source.pivot, 2.0);
        QCOMPARE(cloud.source.spacing, 2.0);
        QCOMPARE(cloud.xyz[3 * 5], 0.5f);
        QCOMPARE(cloud.xyz[3 * 5 + 1], -0.5f);
        QCOMPARE(int(cloud.rgb[3 * 5 + 2]), 25);
        QCOMPARE(cloud.confidence.size(), std::size_t(8));
        QCOMPARE(cloud.confidence[3], 0.0f);
        QCOMPARE(cloud.confidence[4], 1.5f);

        // Another property of another size is skipped by its size; a list, or a file without the pivot, is refused.
        std::string wide = text;
        wide.replace(wide.find("property float confidence"), std::strlen("property float confidence"), "property double confidence");
        std::ofstream(dir.filePath("wide.ply").toStdString(), std::ios::binary) << wide;
        points::read(dir.filePath("wide.ply").toStdString(), &error);
        QVERIFY(error.find("cut short") != std::string::npos); // 8 bytes a confidence now: the data no longer fits
        std::string list = text;
        list.replace(list.find("property float confidence"), std::strlen("property float confidence"), "property list uchar int faces");
        std::ofstream(dir.filePath("list.ply").toStdString(), std::ios::binary) << list;
        points::read(dir.filePath("list.ply").toStdString(), &error);
        QVERIFY(error.find("not a number") != std::string::npos);
        std::string noPivot = text;
        noPivot.erase(noPivot.find("comment fugue pivot 2\n"), std::strlen("comment fugue pivot 2\n"));
        std::ofstream(dir.filePath("nopivot.ply").toStdString(), std::ios::binary) << noPivot;
        points::read(dir.filePath("nopivot.ply").toStdString(), &error);
        QVERIFY(error.find("pivot") != std::string::npos);
    }
};

QTEST_GUILESS_MAIN(TestViewRender)
#include "test_view_render.moc"
