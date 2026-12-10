// 360 View (spec 14.2): perspective views out of an equirectangular picture. The panorama here is made in the test: a 2048 x 1024 grey
// sphere with small coloured discs in known directions, and each test looks for a disc's centre in the view and compares it with
// where the maths of the node's help puts it (worked out here from the rotations undone one by one, not through the node's code).
// The kernel's list, its size before a run, its refusal of a picture that is not 2:1 and a CLI run with two views come last.

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <cmath>

#include <vips/vips8>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/panorama_view.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"
#include "nodes/panorama_projection.h"
#include "nodes/pixel_io.h"
#include "../test_paths.h"

using namespace fugue;
using nodes::Pixels;
using panorama::Camera;

namespace {

using panorama::kPi;
constexpr double kRadius = 2.0; // degrees: the discs' angular radius
using Colour = std::array<float, 3>;

struct Mark {
    const char *name;
    double lon, lat; // degrees
    Colour colour;
};
const Mark kMarks[] = {
    {"front", 0, 0, {1, 0, 0}},       {"right", 90, 0, {0, 1, 0}},     {"left", -90, 0, {0, 0, 1}},
    {"back", 180, 0, {1, 1, 0}},      {"up30", 0, 30, {0, 1, 1}},      {"east20", 20, 0, {1, 0, 1}},
    {"above10", 0, 10, {1, 0.5f, 0}}, {"edgeWest", 170, 0, {0.5f, 1, 0}}, {"edgeEast", -170, 0, {1, 0.5f, 0.5f}},
    {"zenith", 0, 90, {1, 1, 1}},     {"nadir", 0, -90, {0.6f, 0.2f, 0.9f}},
};

std::array<double, 3> worldOf(double lonDegrees, double latDegrees) {
    const double lon = lonDegrees * kPi / 180, lat = latDegrees * kPi / 180;
    return {std::cos(lat) * std::sin(lon), std::sin(lat), std::cos(lat) * std::cos(lon)};
}

Pixels sphere(int width = 2048) {
    const int height = width / 2;
    Pixels p(width, height, 3);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const std::array<double, 3> d = worldOf((double(x) + 0.5) / width * 360 - 180, 90 - (double(y) + 0.5) / height * 180);
            Colour colour{0.25f, 0.25f, 0.25f + 0.1f * float(d[1])}; // a faint tilt to the sky so the background is not flat
            for (const Mark &mark : kMarks) {
                const std::array<double, 3> m = worldOf(mark.lon, mark.lat);
                if (std::acos(std::clamp(d[0] * m[0] + d[1] * m[1] + d[2] * m[2], -1.0, 1.0)) * 180 / kPi < kRadius)
                    colour = mark.colour;
            }
            for (int c = 0; c < 3; ++c)
                p.at(x, y, c) = colour[c];
        }
    return p;
}

const Mark &mark(const char *name) {
    for (const Mark &m : kMarks)
        if (QLatin1String(m.name) == QLatin1String(name))
            return m;
    qFatal("no mark %s", name);
}

// Where the maths puts a direction in a width x height view of `camera`: the camera's turns undone one at a time (yaw, then pitch, then
// roll), then the perspective divide by the focal length over the 18 mm half of the long side. Pixel i spans [i, i + 1). None behind.
std::optional<QPointF> expected(const Camera &camera, int width, int height, const Mark &m) {
    const std::array<double, 3> d = worldOf(m.lon, m.lat);
    const double yaw = camera.yaw * kPi / 180, pitch = camera.pitch * kPi / 180, roll = camera.roll * kPi / 180;
    double x = d[0] * std::cos(yaw) - d[2] * std::sin(yaw), y = d[1], z = d[0] * std::sin(yaw) + d[2] * std::cos(yaw);
    const double y2 = y * std::cos(pitch) - z * std::sin(pitch), z2 = y * std::sin(pitch) + z * std::cos(pitch);
    y = y2;
    z = z2;
    const double x3 = x * std::cos(roll) - y * std::sin(roll), y3 = x * std::sin(roll) + y * std::cos(roll);
    if (z <= 1e-6)
        return std::nullopt;
    const double half = std::max(width, height) / 2.0, perTangent = half * camera.focal / 18.0;
    return QPointF(width / 2.0 + x3 / z * perTangent, height / 2.0 - y3 / z * perTangent);
}

// The middle of the pixels near `colour` (every channel within a quarter), in the same coordinates; none when there are fewer than `least`.
std::optional<QPointF> centreOf(const Pixels &p, const Colour &colour, int least = 20) {
    double sx = 0, sy = 0;
    int count = 0;
    for (int y = 0; y < p.height; ++y)
        for (int x = 0; x < p.width; ++x) {
            bool near = true;
            for (int c = 0; c < 3; ++c)
                near = near && std::fabs(p.at(x, y, c) - colour[c]) < 0.25f;
            if (near) {
                sx += x + 0.5;
                sy += y + 0.5;
                ++count;
            }
        }
    if (count < least)
        return std::nullopt;
    return QPointF(sx / count, sy / count);
}

Value pictureOf(const Pixels &p) {
    const vips::VImage image =
        vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), p.width, p.height, p.channels, VIPS_FORMAT_FLOAT);
    return Value(MediaHandle::fromImage(image).value());
}

} // namespace

class TestPanoramaView : public QObject {
    Q_OBJECT

    Pixels m_sphere;
    Kernels m_kernels;
    QTemporaryDir m_dir;

    // The view of the sphere, and `name`'s mark found in it, compared with where the maths puts it.
    void landsWhereTheMathsSays(const char *name, const Camera &camera, int width = 1024, int height = 683, double tolerance = 2.0) {
        const Pixels view = nodes::panoramaView(m_sphere, camera, width, height);
        const std::optional<QPointF> want = expected(camera, width, height, mark(name));
        QVERIFY2(want.has_value(), name);
        QVERIFY2(want->x() > 20 && want->x() < width - 20 && want->y() > 20 && want->y() < height - 20, "the test's own mark is in view");
        const std::optional<QPointF> got = centreOf(view, mark(name).colour);
        QVERIFY2(got.has_value(), qPrintable(QString("%1 is not in the view").arg(name)));
        QVERIFY2(std::fabs(got->x() - want->x()) < tolerance && std::fabs(got->y() - want->y()) < tolerance,
                 qPrintable(QString("%1 at (%2, %3), wanted (%4, %5)").arg(name).arg(got->x()).arg(got->y()).arg(want->x()).arg(want->y())));
    }

    Values inputs(const QList<panorama::View> &views, int size = 256, const Pixels *picture = nullptr) {
        return Values{{"picture", pictureOf(picture ? *picture : m_sphere)},
                      {"size", Value(double(size))},
                      {"views", Value(panorama::viewsToText(views))},
                      {"selected", Value(0.0)}};
    }
    NodeContext context(Values in) {
        NodeContext c;
        c.node = "n";
        c.type = nullptr;
        c.inputs = std::move(in);
        c.workDir = m_dir.filePath("work");
        QDir().mkpath(c.workDir);
        return c;
    }

private slots:
    void initTestCase() {
        m_sphere = sphere();
        nodes::addBuiltinKernels(m_kernels);
    }

    // The look: the signs. Yaw + looks right, pitch + up, roll + turns the camera clockwise so the scene turns anticlockwise.
    void straightAheadIsTheMiddleOfThePicture() {
        const Pixels view = nodes::panoramaView(m_sphere, Camera{}, 1024, 683);
        const std::optional<QPointF> front = centreOf(view, mark("front").colour);
        QVERIFY(front);
        QVERIFY(std::fabs(front->x() - 512) < 1.5 && std::fabs(front->y() - 341.5) < 1.5);
    }
    void yawLooksRightAndPitchLooksUp() {
        const auto at = [&](Camera camera, const char *name) {
            const std::optional<QPointF> got = centreOf(nodes::panoramaView(m_sphere, camera, 512, 341), mark(name).colour);
            return got ? *got : QPointF(-1, -1);
        };
        QVERIFY(std::fabs(at({90, 0, 0, 24}, "right").x() - 256) < 1.5);   // turned right: the east is ahead
        QVERIFY(std::fabs(at({-90, 0, 0, 24}, "left").x() - 256) < 1.5);
        QVERIFY(std::fabs(at({180, 0, 0, 24}, "back").x() - 256) < 1.5);    // across the picture's edge
        QVERIFY(at({0, 30, 0, 24}, "up30").y() > 160 && std::fabs(at({0, 30, 0, 24}, "up30").y() - 170.5) < 1.5);
        QVERIFY(at({0, 10, 0, 24}, "front").y() > 200); // looking up, the horizon sinks
        QVERIFY(at({10, 0, 0, 24}, "front").x() < 256);   // looking right, what was ahead moves left
        // Roll + turns the camera clockwise: what was above the middle goes to the left.
        QVERIFY(at({0, 0, 90, 24}, "above10").x() < 256 - 20);
        QVERIFY(std::fabs(at({0, 0, 90, 24}, "above10").y() - 170.5) < 2);
    }

    // Where: each mark lands where the maths says, for yaw, pitch, roll and focal length together.
    void yawPitchRollPutMarksWhereTheMathsSays_data() {
        QTest::addColumn<double>("yaw");
        QTest::addColumn<double>("pitch");
        QTest::addColumn<double>("roll");
        QTest::addColumn<double>("focal");
        QTest::addColumn<QByteArray>("mark");
        QTest::newRow("yaw 15") << 15.0 << 0.0 << 0.0 << 24.0 << QByteArray("front");
        QTest::newRow("yaw 75 sees the east") << 75.0 << 0.0 << 0.0 << 24.0 << QByteArray("right");
        QTest::newRow("pitch -20") << 0.0 << -20.0 << 0.0 << 24.0 << QByteArray("front");
        QTest::newRow("pitch 20 yaw 10") << 10.0 << 20.0 << 0.0 << 24.0 << QByteArray("up30");
        QTest::newRow("roll 30") << 0.0 << 0.0 << 30.0 << 35.0 << QByteArray("east20");
        QTest::newRow("roll -45") << 5.0 << 0.0 << -45.0 << 35.0 << QByteArray("above10");
        QTest::newRow("all") << 12.0 << 8.0 << 25.0 << 28.0 << QByteArray("east20");
    }
    void yawPitchRollPutMarksWhereTheMathsSays() {
        QFETCH(double, yaw);
        QFETCH(double, pitch);
        QFETCH(double, roll);
        QFETCH(double, focal);
        QFETCH(QByteArray, mark);
        landsWhereTheMathsSays(mark.constData(), {yaw, pitch, roll, focal});
    }
    void focalLengthScalesThePlacingByItsTangent() {
        // Mark 20 degrees right of ahead: a tangent from the middle of 0.364, at 18 mm of half a frame per focal length.
        for (const double focal : {14.0, 24.0, 50.0, 85.0}) {
            const int width = 1024, height = 683;
            const Pixels view = nodes::panoramaView(m_sphere, {0, 0, 0, focal}, width, height);
            const std::optional<QPointF> got = centreOf(view, mark("east20").colour);
            const double want = width / 2.0 + std::tan(20 * kPi / 180) * focal / 18.0 * width / 2.0;
            if (want < width - 15) {
                QVERIFY2(got.has_value(), qPrintable(QString::number(focal)));
                QVERIFY2(std::fabs(got->x() - want) < 2, qPrintable(QString("%1 mm: %2, wanted %3").arg(focal).arg(got->x()).arg(want)));
            }
        }
        QCOMPARE(std::round(panorama::fieldOfView(24)), 74.0); // 2 atan(18 / 24)
        QCOMPARE(std::round(panorama::fieldOfView(50)), 40.0);
    }

    // The shape: the long side is the size, the short side follows the ratio, and the 36 mm is on the long side whichever way it lies.
    void aspectRatiosMakeTheFrameAndKeepTheLongSideOn36mm() {
        QCOMPARE(*panorama::frameSize("16:9", 1024), (std::array<int, 2>{1024, 576}));
        QCOMPARE(*panorama::frameSize("9:16", 1024), (std::array<int, 2>{576, 1024}));
        QCOMPARE(*panorama::frameSize("21:9", 1024), (std::array<int, 2>{1024, 439}));
        QCOMPARE(*panorama::frameSize("1:1", 640), (std::array<int, 2>{640, 640}));
        QVERIFY(!panorama::frameSize("0:3", 1024).has_value() && !panorama::frameSize("wide", 1024).has_value());
        // The same camera in a landscape and a portrait frame sees the same angle along the long side (the tangent at its edge), and less
        // along the short one.
        const auto landscapeEdge = panorama::rayOf(24, 1024, 576, -0.5, 287.5), portraitEdge = panorama::rayOf(24, 576, 1024, 287.5, -0.5);
        QVERIFY(std::fabs(landscapeEdge[0] + portraitEdge[1]) < 1e-9);
        QVERIFY(std::fabs(std::atan(-landscapeEdge[0]) * 360 / kPi - panorama::fieldOfView(24)) < 1e-9);
        QVERIFY(std::fabs(panorama::rayOf(24, 1024, 576, 511.5, -0.5)[1]) < std::fabs(landscapeEdge[0]));
        landsWhereTheMathsSays("east20", {0, 0, 0, 24}, 1024, 576);
        landsWhereTheMathsSays("up30", {0, 10, 0, 24}, 576, 1024); // portrait: the 36 mm is the height
        landsWhereTheMathsSays("east20", {5, 5, 10, 24}, 1024, 439);
    }

    // The wrap: across 0/360 the view is seamless, with the marks either side of the edge where they should be.
    void theEdgeOfThePictureIsNoSeam() {
        const Camera across{180, 0, 0, 24};
        landsWhereTheMathsSays("back", across);
        landsWhereTheMathsSays("edgeWest", across);
        landsWhereTheMathsSays("edgeEast", across);
        const Pixels view = nodes::panoramaView(m_sphere, across, 1024, 683);
        // Along the middle row, the same smooth background goes through the seam: no step bigger than the tilt of the sky.
        float worst = 0;
        for (int x = 1; x < view.width; ++x)
            worst = std::max(worst, std::fabs(view.at(x, 600, 2) - view.at(x - 1, 600, 2)));
        QVERIFY2(worst < 0.02f, qPrintable(QString::number(worst)));
        // The one disc on the edge is whole: as large as one in the middle (about 24 px across for 2 degrees at 24 mm).
        const Pixels middle = nodes::panoramaView(m_sphere, {0, 0, 0, 24}, 1024, 683);
        const auto size = [](const Pixels &p, const Colour &colour) {
            int n = 0;
            for (int y = 0; y < p.height; ++y)
                for (int x = 0; x < p.width; ++x)
                    n += std::fabs(p.at(x, y, 0) - colour[0]) < 0.25f && std::fabs(p.at(x, y, 1) - colour[1]) < 0.25f
                         && std::fabs(p.at(x, y, 2) - colour[2]) < 0.25f;
            return n;
        };
        const int onEdge = size(view, mark("back").colour), inMiddle = size(middle, mark("front").colour);
        QVERIFY2(std::abs(onEdge - inMiddle) < inMiddle / 10, qPrintable(QString("%1 and %2 pixels").arg(onEdge).arg(inMiddle)));
    }

    // The poles: looking straight up or down shows the pole's disc, whole, at the middle, and the seam of the picture is not in it.
    void thePolesAreWhole() {
        for (const auto &[pitch, name] : {std::pair<double, const char *>{90, "zenith"}, {-90, "nadir"}}) {
            const Pixels view = nodes::panoramaView(m_sphere, {37, pitch, 0, 24}, 1024, 683);
            const std::optional<QPointF> got = centreOf(view, mark(name).colour);
            QVERIFY2(got.has_value(), name);
            QVERIFY(std::fabs(got->x() - 512) < 1.5 && std::fabs(got->y() - 341.5) < 1.5);
            // A round disc: the same width and height, though every longitude of the picture meets here.
            int left = 0, right = 0, up = 0, down = 0;
            const Colour c = mark(name).colour;
            const auto is = [&](int x, int y) {
                return std::fabs(view.at(x, y, 0) - c[0]) < 0.25f && std::fabs(view.at(x, y, 1) - c[1]) < 0.25f && std::fabs(view.at(x, y, 2) - c[2]) < 0.25f;
            };
            while (is(512 - left - 1, 341)) ++left;
            while (is(512 + right + 1, 341)) ++right;
            while (is(512, 341 - up - 1)) ++up;
            while (is(512, 341 + down + 1)) ++down;
            QVERIFY2(std::abs(left + right - (up + down)) <= 3 && left + right > 20, qPrintable(QString("%1 x %2").arg(left + right).arg(up + down)));
        }
        // Near a pole the marks are where the maths puts them: the zenith 10 degrees off the middle, and the nadir.
        landsWhereTheMathsSays("zenith", {0, 80, 0, 24}, 1024, 683, 2.5);
        landsWhereTheMathsSays("zenith", {123, 80, 20, 24}, 1024, 683, 2.5);
        landsWhereTheMathsSays("nadir", {-60, -75, 0, 24}, 1024, 683, 2.5);
    }

    // The sampling: stripes finer than a view pixel average to their grey where the view is much coarser than the picture, and stay
    // sharp in the picture's own detail when the view is as fine.
    void aWideViewOfFineDetailDoesNotAlias() {
        Pixels stripes(2048, 1024, 3);
        for (int y = 0; y < stripes.height; ++y)
            for (int x = 0; x < stripes.width; ++x)
                for (int c = 0; c < 3; ++c)
                    stripes.at(x, y, c) = (x / 2 + y / 2) % 2 ? 0.75f : 0.25f; // a 4 px checker
        const Pixels coarse = nodes::panoramaView(stripes, {0, 0, 0, 10}, 256, 171); // 120 degrees across 256 px: ~ 2 px a view pixel
        double sum = 0, square = 0;
        int n = 0;
        for (int y = 40; y < 130; ++y)
            for (int x = 60; x < 200; ++x) {
                sum += coarse.at(x, y, 0);
                square += coarse.at(x, y, 0) * coarse.at(x, y, 0);
                ++n;
            }
        const double mean = sum / n, deviation = std::sqrt(square / n - mean * mean);
        QVERIFY2(std::fabs(mean - 0.5) < 0.03 && deviation < 0.06, qPrintable(QString("mean %1, deviation %2").arg(mean).arg(deviation)));
        const Pixels fine = nodes::panoramaView(stripes, {0, -0.2, 0, 200}, 512, 341); // 10 degrees: the checker is plain to see (off the row where two blocks meet)
        float lowest = 1, highest = 0;
        for (int x = 200; x < 300; ++x) {
            lowest = std::min(lowest, fine.at(x, 170, 0));
            highest = std::max(highest, fine.at(x, 170, 0));
        }
        QVERIFY2(highest - lowest > 0.35f, qPrintable(QString("%1 to %2").arg(lowest).arg(highest)));
    }

    // The node: a list in the views' order, one picture for one view, the sizes known before a run and the same when it runs.
    void theNodeMakesOnePicturePerViewInOrder() {
        const QList<panorama::View> views{{{0, 0, 0, 24}, "3:2"}, {{90, 0, 0, 24}, "9:16"}, {{0, 0, 0, 50}, "21:9"}};
        const Result<Values> made = m_kernels.node("fugue/panorama-view")->run(context(inputs(views, 320)));
        QVERIFY2(made.ok(), qPrintable(made.errors().value(0).message));
        const QList<Value> items = made.value().value("views").items();
        QCOMPARE(items.size(), 3);
        QCOMPARE(QSize(items[0].media().width(), items[0].media().height()), QSize(320, 213));
        QCOMPARE(QSize(items[1].media().width(), items[1].media().height()), QSize(180, 320));
        QCOMPARE(QSize(items[2].media().width(), items[2].media().height()), QSize(320, 137));
        // The second view looks east: the green disc is in its middle.
        const Result<Pixels> east = nodes::pixelsOf(items[1], "views");
        QVERIFY(east.ok());
        const std::optional<QPointF> green = centreOf(east.value(), mark("right").colour, 5);
        QVERIFY(green && std::fabs(green->x() - 90) < 2 && std::fabs(green->y() - 160) < 2);
        // One view is a list of one.
        const Result<Values> one = m_kernels.node("fugue/panorama-view")->run(context(inputs({views.first()}, 128)));
        QVERIFY(one.ok());
        QVERIFY(one.value().value("views").isList());
        QCOMPARE(one.value().value("views").items().size(), 1);
    }
    void sizesAreKnownBeforeARunAndAreTheOnesItMakes() {
        const QList<panorama::View> views{{{0, 0, 0, 24}, "16:9"}, {{0, 0, 0, 24}, "1:1"}};
        NodeContext c = context(inputs(views, 400));
        c.inputSizes.insert("picture", QSize(2048, 1024));
        const PictureSizes predicted = m_kernels.node("fugue/panorama-view")->outputSizes(c);
        QCOMPARE(predicted.value("views"), QSize(400, 225)); // the first view's stands for the list
        const Result<Values> made = m_kernels.node("fugue/panorama-view")->run(c);
        QVERIFY(made.ok());
        const MediaHandle first = made.value().value("views").items().first().media();
        QCOMPARE(QSize(first.width(), first.height()), predicted.value("views"));
        // A views list that does not parse says nothing about sizes.
        c.inputs.insert("views", Value(QString("nope")));
        QVERIFY(m_kernels.node("fugue/panorama-view")->outputSizes(c).isEmpty());
    }
    // Match the panorama: a view's middle has the panorama's own pixels a radian, so its long side is (36 / focal) * width / (2 pi), to a
    // multiple of 8 and within 64 to 4096. Nothing is invented: later nodes upscale it.
    void matchedSideKeepsThePanoramasOwnDetailAtTheMiddle() {
        QCOMPARE(panorama::matchedSide(24, 2048), 488); // 1.5 * 2048 / 2 pi = 488.9
        QCOMPARE(panorama::matchedSide(24, 4096), 976); // 977.8
        QCOMPARE(panorama::matchedSide(50, 2048), 232); // 0.72 * 2048 / 2 pi = 234.7
        QCOMPARE(panorama::matchedSide(50, 4096), 472); // 469.4
        QCOMPARE(panorama::matchedSide(200, 512), 64); // 4.4 px: held up to the node's smallest side
        QCOMPARE(panorama::matchedSide(10, 8192), 4096); // 4693: held down to its largest
        // The middle's pixels a radian are the panorama's, to the rounding of 8 pixels.
        for (const double focal : {14.0, 24.0, 35.0, 85.0})
            QVERIFY2(std::fabs(panorama::matchedSide(focal, 4096) - 36 / focal * 4096 / (2 * panorama::kPi)) <= 4, qPrintable(QString::number(focal)));
    }
    void matchModeSizesEachViewFromItsOwnLensAndShape() {
        const QList<panorama::View> views{{{0, 0, 0, 24}, "3:2"}, {{0, 0, 0, 50}, "2:3"}, {{0, 0, 0, 24}, "1:1"}};
        NodeContext c = context(inputs(views, 1024));
        c.inputs.insert("size_mode", Value(QString("Match the panorama")));
        c.inputSizes.insert("picture", QSize(2048, 1024));
        // The first view's size stands for the list's: 488 on the long side of a 3:2 frame.
        QCOMPARE(m_kernels.node("fugue/panorama-view")->outputSizes(c).value("views"), QSize(488, 325));
        c.inputSizes.insert("picture", QSize(4096, 2048));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->outputSizes(c).value("views"), QSize(976, 651));
        // A portrait frame's long side is its height; the lens' 36 mm is on that side.
        c.inputs.insert("views", Value(panorama::viewsToText({views.at(1)})));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->outputSizes(c).value("views"), QSize(315, 472));
        // No picture size known yet: no prediction.
        c.inputSizes.remove("picture");
        QVERIFY(m_kernels.node("fugue/panorama-view")->outputSizes(c).isEmpty());
        // A run makes each view at its own size, whatever `size` says (out of range even).
        const Pixels wide(512, 256, 3, 0.4f);
        NodeContext r = context(inputs(views, 20, &wide));
        r.inputs.insert("size_mode", Value(QString("Match the panorama")));
        const Result<Values> made = m_kernels.node("fugue/panorama-view")->run(r);
        QVERIFY2(made.ok(), made.ok() ? "" : qPrintable(made.errors().first().message));
        const QList<Value> items = made.value().value("views").items();
        QCOMPARE(items.size(), 3);
        QCOMPARE(QSize(items.at(0).media().width(), items.at(0).media().height()), QSize(120, 80)); // 122.2 -> 120
        QCOMPARE(QSize(items.at(1).media().width(), items.at(1).media().height()), QSize(43, 64)); // 0.72 * 512 / 2 pi = 58.7: held up to 64
        QCOMPARE(QSize(items.at(2).media().width(), items.at(2).media().height()), QSize(120, 120));
    }
    void matchModeNeverWarnsOfSoftViewsAndFixedStillDoes() {
        NodeContext c = context(inputs({{{0, 0, 0, 24}, "3:2"}}, 1024));
        c.inputSizes.insert("picture", QSize(2048, 1024));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->check(c).size(), 1); // Fixed (the default): 1024 px is soft
        c.inputs.insert("size_mode", Value(QString("Fixed")));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->check(c).size(), 1);
        c.inputs.insert("size_mode", Value(QString("Match the panorama")));
        QVERIFY(m_kernels.node("fugue/panorama-view")->check(c).isEmpty());
        c.inputs.insert("size", Value(20.0)); // `size` is not used in this mode
        QVERIFY(m_kernels.node("fugue/panorama-view")->check(c).isEmpty());
        c.inputs.insert("size_mode", Value(QString("Fixed"))); // and is checked again in the other
        QCOMPARE(m_kernels.node("fugue/panorama-view")->check(c).first().code, QString("value_out_of_range"));
        c.inputs.insert("size_mode", Value(QString("Sideways")));
        const Errors odd = m_kernels.node("fugue/panorama-view")->check(c);
        QCOMPARE(odd.size(), 1);
        QCOMPARE(odd.first().code, QString("value_not_accepted"));
    }
    void fixedModeIsUnchangedByTheNewInput() {
        const QList<panorama::View> views{{{0, 0, 0, 24}, "16:9"}};
        NodeContext c = context(inputs(views, 400));
        c.inputSizes.insert("picture", QSize(4096, 2048));
        const QSize wanted(400, 225);
        QCOMPARE(m_kernels.node("fugue/panorama-view")->outputSizes(c).value("views"), wanted); // no size_mode at all: a document made before it
        c.inputs.insert("size_mode", Value(QString("Fixed")));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->outputSizes(c).value("views"), wanted);
    }
    void aPictureThatIsNotTwoToOneIsRefusedBeforeAndAtRun() {
        NodeContext c = context(inputs(QList<panorama::View>{panorama::View{}}, 128));
        c.inputSizes.insert("picture", QSize(1000, 800));
        const Errors errors = m_kernels.node("fugue/panorama-view")->check(c);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().code, QString("value_not_accepted"));
        QCOMPARE(errors.first().severity, Error::Severity::Error);
        QVERIFY(errors.first().message.contains("2:1"));
        c.inputSizes.insert("picture", QSize(2000, 1000));
        QVERIFY(m_kernels.node("fugue/panorama-view")->check(c).isEmpty());
        const Pixels square(400, 400, 3, 0.5f);
        const Result<Values> ran = m_kernels.node("fugue/panorama-view")->run(context(inputs(QList<panorama::View>{panorama::View{}}, 128, &square)));
        QVERIFY(!ran.ok());
        QCOMPARE(ran.errors().first().code, QString("value_not_accepted"));
    }
    void viewsAskingForMoreThanThePictureHoldsWarnOnceAndStillRun() {
        NodeContext c = context(inputs({{{0, 0, 0, 24}, "3:2"}, {{0, 0, 0, 24}, "3:2"}}, 1024));
        c.inputSizes.insert("picture", QSize(2048, 1024)); // 5.7 px a degree; a 74 degree view of 1024 px asks for 11.9 at its middle
        Errors found = m_kernels.node("fugue/panorama-view")->check(c);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().severity, Error::Severity::Warning);
        QVERIFY2(found.first().message.contains("Views 1 and 2 ask for 11.9 pixels a degree and the picture holds 5.7"), qPrintable(found.first().message));
        // Only the soft ones are named, and one of them is "View 2".
        c.inputs.insert("views", Value(panorama::viewsToText({{{0, 0, 0, 10}, "3:2"}, {{0, 0, 0, 24}, "3:2"}})));
        found = m_kernels.node("fugue/panorama-view")->check(c);
        QCOMPARE(found.size(), 1);
        QVERIFY2(found.first().message.contains("View 2 asks for 11.9"), qPrintable(found.first().message));
        c.inputs.insert("views", Value(panorama::viewsToText({{{0, 0, 0, 24}, "3:2"}, {{0, 0, 0, 24}, "3:2"}})));
        c.inputSizes.insert("picture", QSize(8192, 4096)); // 22.8 px a degree: enough
        QVERIFY(m_kernels.node("fugue/panorama-view")->check(c).isEmpty());
        c.inputSizes.insert("picture", QSize(2048, 1024));
        c.inputs.insert("size", Value(64.0));
        QVERIFY(m_kernels.node("fugue/panorama-view")->check(c).isEmpty()); // small views are fine
        c.inputs.insert("size", Value(1024.0));
        c.inputs.insert("picture", pictureOf(Pixels(512, 256, 3, 0.4f)));
        QVERIFY(m_kernels.node("fugue/panorama-view")->run(c).ok()); // it still runs
    }
    // A check before a run sees `views` and `size` as nothing while their node upstream has not run: it says nothing of them then
    // (scheduler.cpp, linkedInputs), and everything of them once they are known.
    void aLinkedInputNotKnownYetIsNotAWrongOne() {
        NodeContext c = context(inputs(QList<panorama::View>{panorama::View{}}, 128));
        c.inputSizes.insert("picture", QSize(2000, 1000));
        c.inputs.remove("views");
        c.inputs.remove("size");
        QCOMPARE(m_kernels.node("fugue/panorama-view")->check(c).size(), 2); // not linked: missing is wrong
        c.linkedInputs = {"views", "size"};
        QVERIFY2(m_kernels.node("fugue/panorama-view")->check(c).isEmpty(), "linked and not known yet");
        c.inputs.insert("size", Value(20.0)); // known now, and wrong
        QCOMPARE(m_kernels.node("fugue/panorama-view")->check(c).first().code, QString("value_out_of_range"));
        c.inputs.insert("size", Value(256.0));
        c.inputs.insert("views", Value(QString("[]")));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->check(c).first().code, QString("value_not_accepted"));
    }
    // The panorama is read as it is stored: 8-bit, 16-bit and gray pictures give the float picture's view (within what their steps lose),
    // without a float copy of the whole panorama.
    void aPanoramaIsReadInItsOwnStorage() {
        const Camera camera{20, 10, 0, 24};
        const Pixels floats = nodes::panoramaView(m_sphere, camera, 256, 171);
        const vips::VImage sphere = vips::VImage::new_from_memory_copy(m_sphere.data.data(), m_sphere.data.size() * sizeof(float), m_sphere.width,
                                                                       m_sphere.height, 3, VIPS_FORMAT_FLOAT);
        const auto difference = [&](const vips::VImage &stored, const Pixels &want) {
            const Result<nodes::PanoramaSource> source = nodes::PanoramaSource::of(Value(MediaHandle::fromImage(stored).value()), "picture");
            Q_ASSERT(source.ok());
            const Pixels view = nodes::panoramaView(source.value(), camera, 256, 171);
            double worst = 0;
            for (size_t i = 0; i < view.data.size(); ++i)
                worst = std::max(worst, double(std::fabs(view.data[i] - want.data[i])));
            return worst;
        };
        QVERIFY2(difference((sphere * 255.0 + 0.5).cast(VIPS_FORMAT_UCHAR), floats) < 1.5 / 255, "8-bit");
        QVERIFY2(difference((sphere * 65535.0 + 0.5).cast(VIPS_FORMAT_USHORT), floats) < 1.5 / 65535, "16-bit");
        QVERIFY2(difference(sphere, floats) < 1e-6, "float");
        // Gray, and gray with alpha: the one band is red, green and blue; the alpha band is left out.
        const vips::VImage grey = sphere.extract_band(0);
        const Pixels greyWant = [&] {
            Pixels p(m_sphere.width, m_sphere.height, 3);
            for (int y = 0; y < p.height; ++y)
                for (int x = 0; x < p.width; ++x)
                    for (int c = 0; c < 3; ++c)
                        p.at(x, y, c) = m_sphere.at(x, y, 0);
            return nodes::panoramaView(p, camera, 256, 171);
        }();
        QVERIFY2(difference(grey, greyWant) < 1e-6, "gray");
        QVERIFY2(difference(grey.bandjoin(grey * 0.5), greyWant) < 1e-6, "gray and alpha");
    }

    // A cancel is honoured inside a view: between rows, from the workers, so a big view stops at once.
    void aCancelStopsAViewBetweenRows() {
        std::atomic<int> asked{0};
        const Pixels view = nodes::panoramaView(m_sphere, {0, 0, 0, 24}, 2048, 1366, [&] { return asked.fetch_add(1) >= 5; });
        QVERIFY(asked.load() < 100); // it stopped long before the 1366 rows
        QCOMPARE(view.at(1000, 1365, 0), 0.0f); // the last row was never made
        // And a run of the node with a cancelled context says so, without making a view.
        NodeContext c = context(inputs(QList<panorama::View>{panorama::View{}}, 1024));
        c.cancelled = [] { return true; };
        const Result<Values> ran = m_kernels.node("fugue/panorama-view")->run(c);
        QVERIFY(!ran.ok());
        QCOMPARE(ran.errors().first().code, QString("cancelled"));
    }

    // The most samples a side shrinks with the view's size, so a big view does not take tens of seconds; a small one keeps all eight.
    void aBigViewHasASampleBudget() {
        QCOMPARE(nodes::maxSamplesPerSide(1024, 683), nodes::kMaxSamples);
        QCOMPARE(nodes::maxSamplesPerSide(2048, 1366), 4);
        QCOMPARE(nodes::maxSamplesPerSide(4096, 2731), 2);
        QCOMPARE(nodes::maxSamplesPerSide(4096, 4096), 1);
    }

    // The poles with an odd width: a row past the pole is the row beside it on the far side, and no column is exactly opposite, so the
    // middle of the two beside it is. A picture that is a sine of the longitude (one up, one down, opposite) gives one value at the pole.
    void aPanoramaOfOddWidthIsSmoothAtThePole() {
        Pixels odd(21, 11, 3);
        for (int y = 0; y < odd.height; ++y)
            for (int x = 0; x < odd.width; ++x)
                for (int c = 0; c < 3; ++c)
                    odd.at(x, y, c) = 0.5f + 0.5f * float(std::cos(2 * kPi * (x + 0.5) / odd.width));
        for (const double lon : {0.0, 0.3, 1.1, 2.5, -2.0}) { // at the pole itself, whichever longitude the read is told
            const std::array<float, 3> at = nodes::panoramaSample(odd, lon, kPi / 2);
            QVERIFY2(std::fabs(at[0] - 0.5f) < 0.01f, qPrintable(QString("%1 at longitude %2").arg(at[0]).arg(lon)));
        }
    }

    // The manifest's limits are the code's: the face's chips and the `selected` input stop at the same count.
    void theManifestHoldsTheLimitsOfTheCode() {
        QFile file(fugueSourceDir() + "/src/nodes/manifests/panorama-view/node.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject manifest = QJsonDocument::fromJson(file.readAll()).object();
        QJsonObject selected, size;
        for (const QJsonValue &input : manifest.value("inputs").toArray()) {
            if (input.toObject().value("name") == "selected")
                selected = input.toObject();
            if (input.toObject().value("name") == "size")
                size = input.toObject();
        }
        QCOMPARE(selected.value("max").toInt(), panorama::kMaxViews - 1);
        QCOMPARE(size.value("min").toInt(), panorama::kMinSide);
        QCOMPARE(size.value("max").toInt(), panorama::kMaxSide);
        QJsonObject views, mode;
        for (const QJsonValue &input : manifest.value("inputs").toArray()) {
            if (input.toObject().value("name") == "views")
                views = input.toObject();
            if (input.toObject().value("name") == "size_mode")
                mode = input.toObject();
        }
        QCOMPARE(QJsonDocument::fromJson(views.value("default").toString().toUtf8()).array().size(), 1);
        QCOMPARE(mode.value("default").toString(), QString("Fixed"));
        QCOMPARE(mode.value("choices").toArray().at(1).toString(), QString(panorama::kSizeMatch));
    }

    void viewsThatAreWrongSayWhat() {
        const auto problem = [&](const QString &text) {
            QString why;
            panorama::viewsFromText(text, &why);
            return why;
        };
        QVERIFY(problem("{}").contains("JSON list"));
        QVERIFY(problem("[]").contains("add at least one"));
        QVERIFY(problem("[{\"focal\": 5}]").contains("outside 10 to 200"));
        QVERIFY(problem("[{\"pitch\": 95}]").contains("-90 to 90"));
        QVERIFY(problem("[{\"aspect\": \"7:3\"}]").contains("7:3"));
        QVERIFY2(problem("[{\"yaw\": \"90\"}]").contains("View 1: yaw must be a number"), qPrintable(problem("[{\"yaw\": \"90\"}]")));
        QVERIFY(problem("[{}, 5]").contains("View 2 is not an object"));
        QVERIFY(problem("[{\"aspect\": 1.5}]").contains("aspect must be a text"));
        QString none;
        const QList<panorama::View> views = panorama::viewsFromText("[{\"yaw\": 400, \"aspect\": \"16:9\"}, {}]", &none);
        QCOMPARE(views.size(), 2);
        QVERIFY(none.isEmpty());
        QCOMPARE(views[1].camera.focal, 24.0);
        QCOMPARE(views[1].aspect, QString("3:2"));
        NodeContext c = context(inputs(QList<panorama::View>{panorama::View{}}, 128));
        c.inputs.insert("views", Value(QString("[]")));
        QVERIFY(!m_kernels.node("fugue/panorama-view")->run(c).ok());
        c.inputs.insert("views", Value(QString("[{}]")));
        c.inputs.insert("size", Value(20.0));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->run(c).errors().first().code, QString("value_out_of_range"));
    }
    void pickingAChipChangesNoPicture() {
        NodeContext c = context(inputs(QList<panorama::View>{panorama::View{}}, 128));
        QCOMPARE(m_kernels.node("fugue/panorama-view")->unkeyedInputs(c), QStringList{"selected"});
    }

    // ---- The panorama map (#1135): where a view is on the picture ------------------------------------------------------------

    // A frame of `view` made 1680 on its long side (a number every shape divides, so the frame has the ratio exactly: a saved picture rounds
    // its short side to a pixel, a footprint does not) and where the independent maths of this file puts the picture's (u, v) in it, or none behind.
    static std::optional<QPointF> inFrame(const panorama::View &view, double u, double v, int *width = nullptr, int *height = nullptr) {
        const auto size = panorama::frameSize(view.aspect, 1680);
        if (width)
            *width = (*size)[0];
        if (height)
            *height = (*size)[1];
        return expected(view.camera, (*size)[0], (*size)[1], Mark{"", (u - 0.5) * 360, 90 - v * 180, {}});
    }
    static QList<panorama::View> mapViews() {
        return {{{0, 0, 0, 24}, "3:2"},     {{180, 0, 0, 24}, "3:2"}, {{-175, 20, 15, 18}, "16:9"}, {{40, -30, -20, 35}, "9:16"},
                {{0, 90, 0, 24}, "3:2"},    {{70, 85, 0, 24}, "1:1"}, {{0, -90, 30, 14}, "4:3"},     {{10, 5, 0, 10}, "21:9"}};
    }

    // Every point of a footprint is on the edge of the frame the kernel cuts (its corners are the kernel's own corner rays): projected into
    // the view by the maths of this file it lands on the frame's border, and the corners are where the kernel's pixel edges look.
    void aFootprintIsTheEdgeOfTheFrameAsTheKernelProjectsIt() {
        for (const panorama::View &view : mapViews()) {
            const QString name = QString("yaw %1 pitch %2 roll %3 focal %4 %5").arg(view.camera.yaw).arg(view.camera.pitch).arg(view.camera.roll).arg(view.camera.focal).arg(view.aspect);
            const auto lines = panorama::footprint(view);
            QVERIFY2(!lines.isEmpty(), qPrintable(name));
            for (const auto &line : lines)
                for (const QPointF &p : line) {
                    QVERIFY2(p.x() >= 0 && p.x() <= 1 && p.y() >= 0 && p.y() <= 1, qPrintable(name));
                    int w = 0, h = 0;
                    const auto at = inFrame(view, p.x(), p.y(), &w, &h);
                    if (!at || p.y() == 0 || p.y() == 1) // the line closed along a pole's edge of the picture is not the frame's own
                        continue;
                    const double off = std::min({std::fabs(at->x()), std::fabs(at->x() - w), std::fabs(at->y()), std::fabs(at->y() - h)});
                    const bool inside = at->x() >= -1.5 && at->x() <= w + 1.5 && at->y() >= -1.5 && at->y() <= h + 1.5;
                    // A point where the line is cut at the picture's edge is worked out between two samples of the frame's edge: a pixel off at most.
                    const double allowed = p.x() == 0 || p.x() == 1 ? 1.0 : 1e-3;
                    if (inside)
                        QVERIFY2(off < allowed, qPrintable(QString("%1: (%2, %3) is %4 px off the edge").arg(name).arg(p.x()).arg(p.y()).arg(off)));
                }
            // The corners are the kernel's: the ray of the pixel edge (0, 0) of a w x h frame, in the frame's own left, top corner.
            const auto size = panorama::frameSize(view.aspect, 1680);
            const auto ray = panorama::rayOf(view.camera.focal, (*size)[0], (*size)[1], -0.5, -0.5);
            const auto ll = panorama::longitudeLatitude(panorama::direction(panorama::rotation(view.camera), ray[0], ray[1]));
            const QPointF corner = panorama::spot(view, -1, 1);
            QVERIFY2(std::fabs(corner.y() - (0.5 - ll[1] / kPi)) < 1e-9, qPrintable(name));
            const double du = std::fabs(corner.x() - (ll[0] / (2 * kPi) + 0.5));
            QVERIFY2(du < 1e-9 || std::fabs(du - 1) < 1e-9 || corner.y() < 1e-9, qPrintable(name)); // at a pole the longitude is no number
        }
    }

    // A frame inside the picture is one closed line; one over the 0/360 edge is cut there, each cut ends on one edge and goes on at the other
    // at the same height; one holding a pole is one line from edge to edge closed along the picture's top or bottom.
    void aFootprintIsCutAtTheEdgeAndClosedAtAPole() {
        const auto lines = panorama::footprint({{0, 0, 0, 24}, "3:2"});
        QCOMPARE(lines.size(), 1);
        QCOMPARE(lines.first().first(), lines.first().last());
        QCOMPARE(lines.first().size(), 4 * 32 + 1);

        const auto cut = panorama::footprint({{180, 0, 0, 24}, "3:2"});
        QCOMPARE(cut.size(), 2);
        QList<double> left, right;
        for (const auto &line : cut) {
            QVERIFY(line.first().x() == 0 || line.first().x() == 1);
            QVERIFY(line.last().x() == 0 || line.last().x() == 1);
            for (const QPointF &p : {line.first(), line.last()})
                (p.x() == 0 ? left : right).append(p.y());
        }
        std::sort(left.begin(), left.end());
        std::sort(right.begin(), right.end());
        QCOMPARE(left.size(), 2);
        QCOMPARE(right.size(), 2);
        QVERIFY(std::fabs(left[0] - right[0]) < 1e-12 && std::fabs(left[1] - right[1]) < 1e-12);
        QVERIFY(cut.at(0).first() != cut.at(0).last() && cut.at(1).first() != cut.at(1).last()); // open lines
        // A roll and a wide lens on the edge cut it as well.
        QVERIFY(panorama::footprint({{-175, 20, 15, 10}, "16:9"}).size() >= 2);

        for (const double pitch : {90.0, -90.0, 80.0}) {
            const auto round = panorama::footprint({{25, pitch, 0, 24}, "3:2"});
            QCOMPARE(round.size(), 1);
            const auto &line = round.first();
            QCOMPARE(line.first(), line.last());
            const double edgeRow = pitch > 0 ? 0.0 : 1.0;
            QVERIFY(std::any_of(line.begin(), line.end(), [&](const QPointF &p) { return p.y() == edgeRow; }));
            double least = 1, most = 0;
            for (const QPointF &p : line) {
                least = std::min(least, p.x());
                most = std::max(most, p.x());
            }
            QVERIFY2(least == 0 && most == 1, "the line runs from one edge to the other");
        }
    }

    // A click is found by projecting its direction into each view: exactly the frame's inside, over the edge and at the poles too.
    void aDirectionIsInAViewWhereTheKernelsMathsPutsItInTheFrame() {
        for (const panorama::View &view : mapViews()) {
            int checked = 0;
            for (int i = 0; i < 144; ++i)
                for (int j = 0; j < 72; ++j) {
                    const double u = (i + 0.37) / 144, v = (j + 0.61) / 72;
                    int w = 0, h = 0;
                    const auto at = inFrame(view, u, v, &w, &h);
                    const bool want = at && at->x() > 0 && at->x() < w && at->y() > 0 && at->y() < h;
                    if (at && std::min({std::fabs(at->x()), std::fabs(at->x() - w), std::fabs(at->y()), std::fabs(at->y() - h)}) < 0.05)
                        continue; // on the edge itself
                    QVERIFY2(panorama::contains(view, panorama::directionOf(u, v)) == want,
                             qPrintable(QString("yaw %1 pitch %2: (%3, %4)").arg(view.camera.yaw).arg(view.camera.pitch).arg(u).arg(v)));
                    checked += want;
                }
            QVERIFY(checked > 0);
        }
    }

    // The kernel's own picture agrees: a mark the view sees is inside it, and a mark far outside the frame is not.
    void theMarksTheKernelDrawsAreTheOnesTheFrameHolds() {
        for (const panorama::View &view : mapViews()) {
            const auto size = panorama::frameSize(view.aspect, 300);
            const Pixels seen = nodes::panoramaView(m_sphere, view.camera, (*size)[0], (*size)[1]);
            for (const Mark &m : kMarks) {
                const auto at = expected(view.camera, (*size)[0], (*size)[1], m);
                const auto dir = worldOf(m.lon, m.lat);
                const bool inside = panorama::contains(view, dir);
                if (at && at->x() > 12 && at->x() < (*size)[0] - 12 && at->y() > 12 && at->y() < (*size)[1] - 12) {
                    QVERIFY2(inside, m.name);
                    QVERIFY2(centreOf(seen, m.colour, 5).has_value(), m.name);
                } else if (!at || at->x() < -12 || at->x() > (*size)[0] + 12 || at->y() < -12 || at->y() > (*size)[1] + 12) {
                    QVERIFY2(!inside, m.name);
                }
            }
        }
    }

    // Of the views holding a click the smallest wins, the picked one among equals, else the later; none is -1.
    void theViewUnderAClickIsTheSmallestOne() {
        const panorama::View wide{{0, 0, 0, 12}, "3:2"}, tight{{0, 0, 0, 60}, "3:2"}, aside{{120, 0, 0, 24}, "3:2"};
        const QList<panorama::View> views{wide, tight, aside};
        QCOMPARE(panorama::viewAt(views, 0, 0.5, 0.5), 1);
        QCOMPARE(panorama::viewAt(views, 1, 0.5, 0.5), 1);
        QCOMPARE(panorama::viewAt(views, 0, 0.5 + 120 / 360.0, 0.5), 2);
        QCOMPARE(panorama::viewAt(views, 0, 0.5, 0.05), -1);
        QCOMPARE(panorama::viewAt({}, 0, 0.5, 0.5), -1);
        // Equal views: the picked one, else the later.
        const QList<panorama::View> twins{wide, wide, wide};
        QCOMPARE(panorama::viewAt(twins, 0, 0.5, 0.5), 0);
        QCOMPARE(panorama::viewAt(twins, 1, 0.5, 0.5), 1);
        QCOMPARE(panorama::viewAt(twins, -1, 0.5, 0.5), 2);
        // Across the edge from both sides, and a click near a pole in a view that holds the pole.
        const QList<panorama::View> edge{{{180, 0, 0, 24}, "3:2"}};
        QCOMPARE(panorama::viewAt(edge, 0, 0.02, 0.5), 0);
        QCOMPARE(panorama::viewAt(edge, 0, 0.98, 0.5), 0);
        QCOMPARE(panorama::viewAt(edge, 0, 0.5, 0.5), -1);
        const QList<panorama::View> pole{{{0, 90, 0, 24}, "3:2"}};
        for (const double u : {0.02, 0.3, 0.5, 0.77, 0.99})
            QCOMPARE(panorama::viewAt(pole, 0, u, 0.01), 0);
        QCOMPARE(panorama::viewAt(pole, 0, 0.5, 0.3), -1);
        // A click gives the view's yaw and pitch that centre it there.
        QCOMPARE(panorama::centreAt(0.5, 0.5), QPointF(0, 0));
        QCOMPARE(panorama::centreAt(0.75, 0.25), QPointF(90, 45));
        const QPointF middle = panorama::spot({{120, 30, 0, 24}, "3:2"}, 0, 0); // the middle of a view is its yaw and pitch
        QVERIFY(std::fabs(middle.x() - (120 / 360.0 + 0.5)) < 1e-9 && std::fabs(middle.y() - (0.5 - 30 / 180.0)) < 1e-9);
    }

    // The command line: a workflow with two views saves both.
    void theCommandLineSavesBothViews() {
        const QString out = m_dir.filePath("out");
        const vips::VImage image = vips::VImage::new_from_memory_copy(m_sphere.data.data(), m_sphere.data.size() * sizeof(float), m_sphere.width,
                                                                      m_sphere.height, 3, VIPS_FORMAT_FLOAT);
        FileHashes hashes(m_dir.filePath("h.json"));
        const MediaHandle pano = MediaHandle::fromImage((image * 255).cast(VIPS_FORMAT_UCHAR)).value().saved(m_dir.filePath("in"), "pano", hashes).value();
        const QString views = panorama::viewsToText({{{0, 0, 0, 24}, "3:2"}, {{90, 0, 0, 24}, "9:16"}});
        QJsonObject nodes{
            {"load", QJsonObject{{"type", "fugue/load-image"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"file", pano.path()}}}}},
            {"look", QJsonObject{{"type", "fugue/panorama-view"}, {"version", "1.0.0"},
                                 {"inputs", QJsonObject{{"picture", QJsonObject{{"from", "load.image"}}}, {"size", 300}, {"views", views}}}}},
            {"save", QJsonObject{{"type", "fugue/save-image"}, {"version", "1.0.0"},
                                 {"inputs", QJsonObject{{"image", QJsonObject{{"from", "look.views"}}}, {"name", "view"}, {"folder", out}}}}}};
        QFile flow(m_dir.filePath("flow.fugue"));
        QVERIFY(flow.open(QIODevice::WriteOnly));
        flow.write(QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}).toJson());
        flow.close();
        QProcess fugue;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", m_dir.path());
        env.remove("QT_QPA_PLATFORM");
        env.remove("DISPLAY");
        fugue.setProcessEnvironment(env);
        fugue.setWorkingDirectory(m_dir.path());
        fugue.start(fugueBinary(), {"run", flow.fileName(), "--wait", "--json"});
        QVERIFY(fugue.waitForFinished(120000));
        QVERIFY2(fugue.exitCode() == 0, fugue.readAllStandardOutput() + fugue.readAllStandardError());
        const QStringList saved = QDir(out).entryList({"*.png"}, QDir::Files, QDir::Name);
        QCOMPARE(saved.size(), 2);
        QStringList sizes;
        for (const QString &name : saved) {
            const vips::VImage file = vips::VImage::new_from_file(QFile::encodeName(QDir(out).filePath(name)).constData());
            sizes << QString("%1x%2").arg(file.width()).arg(file.height());
        }
        sizes.sort();
        QCOMPARE(sizes, (QStringList{"169x300", "300x200"}));
    }
};

QTEST_MAIN(TestPanoramaView)
#include "test_panorama_view.moc"
