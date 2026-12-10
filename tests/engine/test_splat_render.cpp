// Gaussian splats (spec 14.7): the PLY TripoSplat saves, the processor render the GPU viewport has to match, and the
// turn of TripoSplat's frame into the 3D View's camera. Small made-up splats, no window and no model. The expected
// numbers come from view3d::project (differentiated numerically) and from TripoSplat's own camera formula, not from
// the renderer.
//
// Seams: engine/splat_file.h, engine/splat_render.h.

#include <QTemporaryDir>
#include <QtTest>

#include <cmath>
#include <cstring>
#include <fstream>
#include <random>

#include "engine/splat_render.h"

using namespace fugue;
using namespace fugue::splats;
using view3d::Camera;
using view3d::Source;
using view3d::Vec3;

namespace {

constexpr double kPi = 3.14159265358979323846;

void add(Cloud &cloud, const Vec3 &at, const Vec3 &scale, std::array<double, 4> q, double opacity, const Vec3 &colour) {
    const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int c = 0; c < 3; ++c) {
        cloud.xyz.push_back(float(at[std::size_t(c)]));
        cloud.scale.push_back(float(scale[std::size_t(c)]));
        cloud.colour.push_back(float(colour[std::size_t(c)]));
    }
    for (double v : q)
        cloud.rotation.push_back(float(v / n));
    cloud.opacity.push_back(float(opacity));
}

// v turned by the unit quaternion w, x, y, z.
Vec3 turned(const float *q, const Vec3 &v) {
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const Vec3 t{2 * (y * v[2] - z * v[1]), 2 * (z * v[0] - x * v[2]), 2 * (x * v[1] - y * v[0])};
    return {v[0] + w * t[0] + y * t[2] - z * t[1], v[1] + w * t[1] + z * t[0] - x * t[2], v[2] + w * t[2] + x * t[1] - y * t[0]};
}

// A 64 x 64 pinhole whose pivot is 4 ahead: a unit at the pivot is 25 pixels.
const Source kSource{64, 64, 100, 100, 32, 32, 4};

std::string bytesOf(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void put(const std::string &path, const std::string &bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(bytes.data(), std::streamsize(bytes.size()));
}

std::string floats(std::initializer_list<float> values) {
    std::string out;
    for (float v : values) {
        char b[4];
        std::memcpy(b, &v, 4);
        out.append(b, 4);
    }
    return out;
}

std::string header(const QStringList &properties, int count = 1) {
    std::string out = "ply\nformat binary_little_endian 1.0\nelement vertex " + std::to_string(count) + "\n";
    for (const QString &p : properties)
        out += "property float " + p.toStdString() + "\n";
    return out + "end_header\n";
}

const QStringList kNeeded{"x", "y", "z", "f_dc_0", "f_dc_1", "f_dc_2", "opacity",
                          "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"};

} // namespace

class TestSplatRender : public QObject {
    Q_OBJECT

private slots:
    // ---- the file ------------------------------------------------------------------------

    void theFileComesBackAsItWasWritten() {
        QTemporaryDir dir;
        const std::string path = dir.filePath("a.ply").toStdString();
        Cloud cloud;
        add(cloud, {0.1, -0.2, 0.3}, {0.01, 0.02, 0.5}, {1, 2, 3, 4}, 0.7, {0.2, 0.5, 1.1});
        add(cloud, {1, 2, 3}, {1, 1, 1}, {1, 0, 0, 0}, 1.0, {0, 0, 0});
        std::string error;
        QVERIFY2(write(path, cloud, &error), error.c_str());
        // TripoSplat's header, line for line.
        QStringList written{"x", "y", "z", "nx", "ny", "nz"};
        written += kNeeded.mid(3);
        const std::string bytes = bytesOf(path), head = header(written, 2);
        QCOMPARE(bytes.substr(0, head.size()), head);
        QCOMPARE(bytes.size(), head.size() + 2 * 17 * 4);
        const Cloud back = read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(back.count(), std::size_t(2));
        const auto close = [](const std::vector<float> &a, const std::vector<float> &b) {
            for (std::size_t i = 0; i < a.size(); ++i)
                if (std::abs(a[i] - b[i]) > 1e-5f)
                    return false;
            return a.size() == b.size();
        };
        QVERIFY(close(back.xyz, cloud.xyz));
        QVERIFY(close(back.scale, cloud.scale));
        QVERIFY(close(back.rotation, cloud.rotation));
        QVERIFY(close(back.colour, cloud.colour));
        QVERIFY(close(back.opacity, cloud.opacity));
    }

    void aRegionIsWrittenAfterTheFixedPropertiesAndReadBack() {
        QTemporaryDir dir;
        const std::string path = dir.filePath("r.ply").toStdString();
        Cloud cloud;
        add(cloud, {0, 0, 1}, {0.1, 0.1, 0.1}, {1, 0, 0, 0}, 0.5, {0.1, 0.2, 0.3});
        add(cloud, {1, 0, 1}, {0.1, 0.1, 0.1}, {1, 0, 0, 0}, 0.5, {0.1, 0.2, 0.3});
        std::string error;
        QVERIFY2(write(path, cloud, &error), error.c_str()); // no region: the file is as it was
        QVERIFY(bytesOf(path).find("region") == std::string::npos);
        QVERIFY(read(path, &error).region.empty());
        cloud.region = {0.25f, 1.0f};
        QVERIFY2(write(path, cloud, &error), error.c_str());
        QVERIFY(bytesOf(path).find("property float region\nend_header\n") != std::string::npos);
        const Cloud back = read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(back.region, cloud.region);
        QCOMPARE(back.xyz, cloud.xyz); // the rest is as before
        cloud.region = {0.5f}; // one for two splats is not a whole cloud
        QVERIFY(!write(path, cloud, &error));
    }

    // A `region` that is not a weight is some other file's label: skipped like any scalar, the splat is read as before.
    void aRegionThatIsNotWeightsIsSkipped_data() {
        QTest::addColumn<QString>("lines"); // the property lines after the needed ones
        QTest::addColumn<QByteArray>("bytes"); // their values
        const auto row = [](const char *name, const char *lines, const std::string &bytes) {
            QTest::newRow(name) << QString(lines) << QByteArray::fromStdString(bytes);
        };
        row("uchar", "property uchar region\n", std::string(1, '\x07'));
        row("twice", "property float region\nproperty float region\n", floats({0.5f, 0.25f}));
        row("above one", "property float region\n", floats({2.0f}));
        row("below zero", "property float region\n", floats({-0.5f}));
        row("not a number", "property float region\n", floats({std::nanf("")}));
    }

    void aRegionThatIsNotWeightsIsSkipped() {
        QFETCH(QString, lines);
        QFETCH(QByteArray, bytes);
        QTemporaryDir dir;
        const std::string path = dir.filePath("a.ply").toStdString();
        std::string head = header(kNeeded);
        head.insert(head.find("end_header"), lines.toStdString());
        put(path, head + floats({1, 2, 3, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0}) + bytes.toStdString());
        std::string error;
        const Cloud cloud = read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(cloud.count(), std::size_t(1));
        QCOMPARE(cloud.xyz, (std::vector<float>{1, 2, 3}));
        QVERIFY(cloud.region.empty());
    }

    void aRegionOfWeightsInAnyPlaceIsRead() {
        QTemporaryDir dir;
        const std::string path = dir.filePath("a.ply").toStdString();
        std::string head = header(kNeeded, 2);
        head.insert(head.find("end_header"), "property float region\n");
        const std::string one = floats({1, 2, 3, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0});
        put(path, head + one + floats({0.5f}) + one + floats({1.0f + 1e-7f})); // a rounding past 1 is still a weight
        std::string error;
        const Cloud cloud = read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(cloud.region, (std::vector<float>{0.5f, 1.0f}));
    }

    void anotherOrderAndMorePropertiesAreRead() {
        QTemporaryDir dir;
        const std::string path = dir.filePath("a.ply").toStdString();
        const QStringList properties{"extra", "rot_0", "rot_1", "rot_2", "rot_3", "z", "y", "x", "opacity",
                                     "scale_0", "scale_1", "scale_2", "f_dc_0", "f_dc_1", "f_dc_2"};
        std::string head = header(properties);
        head.insert(head.find("element"), "comment made elsewhere\n");
        put(path, head + floats({9, 2, 0, 0, 0, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0}));
        std::string error;
        const Cloud cloud = read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(cloud.xyz, (std::vector<float>{1, 2, 3}));
        QCOMPARE(cloud.rotation, (std::vector<float>{1, 0, 0, 0})); // made unit length
        QCOMPARE(cloud.opacity[0], 0.5f);
        QCOMPARE(cloud.scale[0], 1.0f);
        QCOMPARE(cloud.colour[0], 0.5f);
    }

    void aFileThatIsNotOneIsRefused_data() {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<QString>("says");
        const auto row = [](const char *name, const std::string &bytes, const char *says) {
            QTest::newRow(name) << QByteArray::fromStdString(bytes) << QString(says);
        };
        const std::string data(14 * 4, '\0');
        row("not a ply", "hello\n", "not a Gaussian splat");
        row("ascii", "ply\nformat ascii 1.0\nend_header\n", "little-endian");
        row("cut short", header(kNeeded) + data.substr(4), "cut short");
        row("extra bytes", header(kNeeded) + data + "x", "extra bytes");
        row("no opacity", header(kNeeded.filter(QRegularExpression("^(?!opacity)"))) + data.substr(4), "no opacity");
        row("higher harmonics", header(kNeeded + QStringList{"f_rest_0"}) + data + floats({0}), "view-dependent");
        row("twice", header(kNeeded + QStringList{"x"}) + data + floats({0}), "twice");
        std::string faces = header(kNeeded);
        faces.insert(faces.find("end_header"), "element face 0\n");
        row("another element", faces + data, "one element");
        row("too many", header(kNeeded, 20000000), "16 million");
        QStringList wide = kNeeded;
        for (int i = 0; i < 60; ++i)
            wide += "more" + QString::number(i);
        row("wide vertices", header(wide), "too many properties");
    }

    void aFileThatIsNotOneIsRefused() {
        QFETCH(QByteArray, bytes);
        QFETCH(QString, says);
        QTemporaryDir dir;
        const std::string path = dir.filePath("a.ply").toStdString();
        put(path, bytes.toStdString());
        std::string error;
        QCOMPARE(read(path, &error).count(), std::size_t(0));
        QVERIFY2(QString::fromStdString(error).contains(says), error.c_str());
    }

    void onlyARegularFileIsRead() {
        QTemporaryDir dir;
        std::string error;
        for (const std::string &path : {dir.path().toStdString(), std::string("/dev/zero")}) {
            QCOMPARE(read(path, &error).count(), std::size_t(0));
            QVERIFY2(QString::fromStdString(error).contains("Cannot open"), error.c_str());
        }
    }

    // ---- the projection ------------------------------------------------------------------

    void theCovarianceIsTheProjectionsDerivative() {
        Cloud cloud;
        add(cloud, {0.4, -0.3, 4.5}, {0.2, 0.05, 0.01}, {0.9, 0.1, -0.3, 0.2}, 0.8, {1, 1, 1});
        Camera camera;
        camera.azimuth = 25;
        camera.elevation = -15;
        camera.roll = 10;
        const view3d::Pose pose = view3d::pose(camera, kSource);
        const view3d::Intrinsics view = view3d::intrinsics(camera, kSource);
        const std::optional<Projected> got = project(cloud, 0, pose, view, 0.1, 100);
        QVERIFY(got);
        // Each of the splat's axes, a deviation long, carried to the screen by view3d::project's own derivative.
        const Vec3 at{cloud.xyz[0], cloud.xyz[1], cloud.xyz[2]};
        double xx = 0, xy = 0, yy = 0;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            Vec3 unit{0, 0, 0};
            unit[axis] = cloud.scale[axis];
            const Vec3 d = turned(cloud.rotation.data(), unit);
            const double h = 1e-5;
            const auto p = view3d::project(pose, view, {at[0] + h * d[0], at[1] + h * d[1], at[2] + h * d[2]});
            const auto m = view3d::project(pose, view, {at[0] - h * d[0], at[1] - h * d[1], at[2] - h * d[2]});
            const double du = (p->u - m->u) / (2 * h), dv = (p->v - m->v) / (2 * h);
            xx += du * du;
            xy += du * dv;
            yy += dv * dv;
        }
        QVERIFY(std::abs(got->xx - kFilterVariance - xx) < 1e-4 * xx);
        QVERIFY(std::abs(got->yy - kFilterVariance - yy) < 1e-4 * yy);
        QVERIFY(std::abs(got->xy - xy) < 1e-4 * std::sqrt(xx * yy));
        const auto centre = view3d::project(pose, view, at);
        QCOMPARE(got->u, centre->u);
        QCOMPARE(got->v, centre->v);
        QCOMPARE(got->depth, centre->z);
        const double det = (got->xx * got->yy - got->xy * got->xy);
        QVERIFY(std::abs(got->opacity - 0.8f * std::sqrt((xx * yy - xy * xy) / det)) < 1e-4);
    }

    // ---- the picture ---------------------------------------------------------------------

    void oneRoundSplatFallsOffAsItsGaussian() {
        Cloud cloud;
        add(cloud, {0, 0, 4}, {0.2, 0.2, 0.2}, {1, 0, 0, 0}, 0.6, {1.0, 0.5, 1.7});
        Options options;
        options.background = {0.2f, 0.4f, 0.6f};
        const Frame frame = render(cloud, kSource, Camera{}, 64, 64, options);
        const double variance = 25 + kFilterVariance; // 0.2 units at 25 pixels a unit
        const double opacity = double(0.6f) * 25 / variance;
        for (int dx : {0, 3, 7, 12}) {
            const double alpha = opacity * std::exp(-0.5 * dx * dx / variance);
            const std::size_t p = std::size_t(32) * 64 + std::size_t(32 + dx);
            QVERIFY(std::abs(frame.alpha[p] - alpha) < 1e-5);
            QVERIFY(std::abs(frame.rgb[p * 3] - (alpha + 0.2 * (1 - alpha))) < 1e-5);
            QVERIFY(std::abs(frame.rgb[p * 3 + 1] - (0.5 * alpha + 0.4 * (1 - alpha))) < 1e-5);
            QVERIFY(std::abs(frame.rgb[p * 3 + 2] - (alpha + 0.6 * (1 - alpha))) < 1e-5); // 1.7 held at 1
        }
        // Where the Gaussian is under 1/255 nothing is drawn.
        QCOMPARE(frame.alpha[0], 0.0f);
        QCOMPARE(frame.rgb[2], 0.6f);
    }

    void theNearerSplatHidesTheFarther_data() {
        QTest::addColumn<bool>("nearFirst");
        QTest::newRow("near first") << true;
        QTest::newRow("near last") << false;
    }

    void theNearerSplatHidesTheFarther() {
        QFETCH(bool, nearFirst);
        Cloud cloud;
        const auto red = [&] { add(cloud, {0, 0, 3.5}, {1, 1, 0.01}, {1, 0, 0, 0}, 1.0, {1, 0, 0}); };
        const auto green = [&] { add(cloud, {0, 0, 4.5}, {1, 1, 0.01}, {1, 0, 0, 0}, 1.0, {0, 1, 0}); };
        nearFirst ? (red(), green()) : (green(), red());
        const Frame frame = render(cloud, kSource, Camera{}, 64, 64);
        const std::size_t p = std::size_t(32) * 64 + 32;
        QVERIFY(std::abs(frame.rgb[p * 3] - kMaxAlpha) < 1e-5);
        QVERIFY(std::abs(frame.rgb[p * 3 + 1] - kMaxAlpha * (1 - kMaxAlpha)) < 1e-5);
        // From behind, the green one is the nearer.
        Camera back;
        back.azimuth = 180;
        const Frame behind = render(cloud, kSource, back, 64, 64);
        QVERIFY(behind.rgb[p * 3 + 1] > 0.98f && behind.rgb[p * 3] < 0.02f);
    }

    void anyNumberOfThreadsAndAnySizeDrawTheSame() {
        std::mt19937 random(1);
        std::uniform_real_distribution<double> u(-1, 1);
        Cloud cloud;
        for (int i = 0; i < 2000; ++i)
            add(cloud, {u(random), u(random), 4 + u(random)}, {0.02 + 0.02 * u(random), 0.03, 0.005},
                {u(random), u(random), u(random), u(random)}, 0.5 + 0.5 * u(random), {u(random), u(random), u(random)});
        Camera camera;
        camera.azimuth = 40;
        Options one, many;
        one.threads = 1;
        many.threads = 7;
        const Frame a = render(cloud, kSource, camera, 96, 96, one), b = render(cloud, kSource, camera, 96, 96, many);
        QCOMPARE(a.rgb, b.rgb);
        QCOMPARE(a.alpha, b.alpha);
        // Twice the size is the same view: the 2 x 2 means are close to the small picture.
        const Frame big = render(cloud, kSource, camera, 192, 192);
        double difference = 0;
        for (int y = 0; y < 96; ++y)
            for (int x = 0; x < 96; ++x) {
                double mean = 0;
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx)
                        mean += big.alpha[std::size_t(2 * y + dy) * 192 + std::size_t(2 * x + dx)] / 4;
                difference += std::abs(mean - a.alpha[std::size_t(y) * 96 + std::size_t(x)]);
            }
        QVERIFY2(difference / (96 * 96) < 0.03, qPrintable(QString::number(difference / (96 * 96))));
    }

    void whatEachSplatGaveToTheFrameAddsUpToTheFramesAlphaForAnyNumberOfThreads() {
        std::mt19937 random(2);
        std::uniform_real_distribution<double> u(-1, 1);
        Cloud cloud;
        for (int i = 0; i < 1500; ++i)
            add(cloud, {u(random), u(random), 4 + u(random)}, {0.03 + 0.02 * u(random), 0.04, 0.005},
                {u(random), u(random), u(random), u(random)}, 0.5 + 0.5 * u(random), {u(random), u(random), u(random)});
        Camera camera;
        camera.azimuth = 25;
        std::vector<float> mask(96 * 96); // the left half
        for (std::size_t i = 0; i < mask.size(); ++i)
            mask[i] = i % 96 < 48 ? 1.0f : 0.0f;
        Options one, many;
        one.threads = 1;
        many.threads = 7;
        const Frame plain = render(cloud, kSource, camera, 96, 96, many);
        one.mask = many.mask = &mask;
        const Frame a = render(cloud, kSource, camera, 96, 96, one), b = render(cloud, kSource, camera, 96, 96, many);
        QCOMPARE(a.rgb, plain.rgb); // asking changes no pixel
        QCOMPARE(a.alpha, plain.alpha);
        QVERIFY(plain.contribution.seen.empty());
        QCOMPARE(a.contribution.seen, b.contribution.seen); // and no number depends on the threads
        QCOMPARE(a.contribution.inside, b.contribution.inside);
        QCOMPARE(a.contribution.full, b.contribution.full);
        QCOMPARE(a.contribution.seen.size(), cloud.count());
        double alpha = 0, left = 0, seen = 0, inside = 0;
        for (std::size_t i = 0; i < mask.size(); ++i) {
            alpha += double(plain.alpha[i]);
            left += double(plain.alpha[i]) * mask[i];
        }
        for (std::size_t i = 0; i < cloud.count(); ++i) {
            seen += double(a.contribution.seen[i]);
            inside += double(a.contribution.inside[i]);
            QVERIFY(a.contribution.inside[i] <= a.contribution.seen[i] * 1.0001f);
            QVERIFY(a.contribution.seen[i] <= a.contribution.full[i] * 1.5f + 1e-3f); // a sum over pixels of a splat a pixel wide is its integral to within the sampling
        }
        QVERIFY2(std::abs(seen - alpha) < 1e-3 * alpha, qPrintable(QString("%1 %2").arg(seen).arg(alpha)));
        QVERIFY2(std::abs(inside - left) < 1e-3 * left, qPrintable(QString("%1 %2").arg(inside).arg(left)));
        std::vector<float> wrong(10);
        many.mask = &wrong;
        QVERIFY(!render(cloud, kSource, camera, 96, 96, many).error.empty());
    }

    void whatASplatWouldShowWithNothingInFrontIsTheIntegralOfItsAlpha() {
        Cloud cloud;
        add(cloud, {0.0, 0.0, 4}, {0.15, 0.1, 0.1}, {1, 0.2, 0.1, 0.3}, 0.6, {1, 1, 1}); // well inside the frame, not opaque
        add(cloud, {0.3, 0.2, 5}, {0.1, 0.1, 0.1}, {1, 0, 0, 0}, 0.8, {1, 1, 1}); // behind it, overlapping
        Camera camera;
        Options options;
        const std::vector<float> mask(96 * 96, 1.0f);
        options.mask = &mask;
        const Frame frame = render(cloud, kSource, camera, 96, 96, options);
        QVERIFY(frame.error.empty());
        const view3d::Pose pose = view3d::pose(camera, kSource);
        const view3d::Intrinsics view = frameIntrinsics(camera, kSource, 96, 96);
        for (std::size_t i = 0; i < 2; ++i) {
            const std::optional<Projected> p = project(cloud, i, pose, view, 0.01, 1000);
            QVERIFY(p);
            const double full = p->opacity * 2 * kPi * std::sqrt(p->xx * p->yy - p->xy * p->xy);
            QVERIFY2(std::abs(frame.contribution.full[i] - full) < 1e-4 * full, qPrintable(QString("%1: %2 %3").arg(i).arg(frame.contribution.full[i]).arg(full)));
        }
        // What the second shows is less than it would with nothing in front, and the first shows nearly all of it (the clamp at 0.99 and the sum's end).
        QVERIFY(frame.contribution.seen[1] < frame.contribution.full[1]);
        QVERIFY(frame.contribution.seen[0] > 0.97 * frame.contribution.full[0]);
    }

    void nothingBehindTheCameraIsDrawn() {
        Cloud cloud;
        add(cloud, {0, 0, -4}, {1, 1, 1}, {1, 0, 0, 0}, 1.0, {1, 1, 1});
        add(cloud, {0, 0, 4}, {1, 1, 1}, {0, 0, 0, 0}, 1.0, {1, 1, 1}); // no rotation: a bad splat
        const Frame frame = render(cloud, kSource, Camera{}, 64, 64);
        QCOMPARE(*std::max_element(frame.alpha.begin(), frame.alpha.end()), 0.0f);
        QCOMPARE(render(Cloud{}, kSource, Camera{}, 8, 8).alpha.size(), std::size_t(64));
    }

    // ---- hostile clouds ------------------------------------------------------------------

    void numbersTooBigForAFloatDoNotCrashOrSpread() {
        const float huge = std::exp(60.0f), large = std::exp(40.0f), most = std::exp(88.0f);
        Cloud cloud;
        add(cloud, {0, 0, 4}, {huge, huge, huge}, {1, 0, 0, 0}, 0.9, {1, 1, 1});
        add(cloud, {0, 0, 4}, {large, large, large}, {1, 0, 0, 0}, 0.9, {1, 1, 1});
        add(cloud, {3e38, 0, 4}, {most, most, 1}, {1, 0, 0, 0}, 0.9, {1, 1, 1});
        add(cloud, {0, 0, 4}, {0.2, 0.2, 0.2}, {1, 0, 0, 0}, 0.9, {std::nan(""), 0.5, 0.5});
        Options options;
        options.background = {std::nanf(""), 0, 0};
        const Frame frame = render(cloud, kSource, Camera{}, 64, 64, options);
        QVERIFY2(frame.error.empty(), frame.error.c_str());
        for (float v : frame.rgb)
            QVERIFY(v >= 0 && v <= 1);
        for (float v : frame.alpha)
            QVERIFY(v >= 0 && v <= 1);
    }

    void bigSplatsKeepTheirDepthOrderAmongSmallOnes() {
        // A splat reaching every band (kept apart) between two small ones: red, then it (green), then blue.
        Cloud cloud;
        add(cloud, {0, 0, 5}, {0.05, 0.05, 0.05}, {1, 0, 0, 0}, 1, {0, 0, 1});
        add(cloud, {0, 0, 4}, {3, 3, 0.01}, {1, 0, 0, 0}, 0.5, {0, 1, 0});
        add(cloud, {0, 0, 3}, {0.05, 0.05, 0.05}, {1, 0, 0, 0}, 0.5, {1, 0, 0});
        const Source tall{64, 256, 100, 100, 32, 32, 4};
        const Frame frame = render(cloud, tall, Camera{}, 64, 256);
        const std::size_t p = std::size_t(32) * 64 + 32;
        QVERIFY(frame.rgb[p * 3] > frame.rgb[p * 3 + 1]);
        QVERIFY(frame.rgb[p * 3 + 1] > frame.rgb[p * 3 + 2]);
        QVERIFY(frame.alpha[std::size_t(100) * 64 + 32] > 0.3f);
    }

    void aRenderThatCannotBeDoneSaysSo() {
        Cloud cloud;
        for (int i = 0; i < 200; ++i)
            add(cloud, {0, 0, 4}, {100, 100, 100}, {1, 0, 0, 0}, 0.0045, {1, 1, 1});
        Options little;
        little.workPerPixel = 1;
        const Frame heavy = render(cloud, kSource, Camera{}, 64, 64, little);
        QVERIFY(QString::fromStdString(heavy.error).contains("too heavy"));
        QVERIFY(heavy.rgb.empty() && heavy.alpha.empty());
        std::atomic<bool> stop{true};
        Options stopped;
        stopped.cancelled = &stop;
        QVERIFY(QString::fromStdString(render(cloud, kSource, Camera{}, 64, 64, stopped).error).contains("cancelled"));
        QVERIFY(QString::fromStdString(render(cloud, kSource, Camera{}, view3d::kMaxViewSide + 1, 8).error).contains("a side"));
        QVERIFY(render(cloud, kSource, Camera{}, 64, 64).error.empty());
    }

    // ---- TripoSplat's frame --------------------------------------------------------------

    void uprightPutsTripoSplatsCamerasWhereTheViewHasThem_data() {
        QTest::addColumn<double>("yaw");
        QTest::addColumn<double>("pitch");
        QTest::addColumn<double>("azimuth"); // added to the view's
        QTest::newRow("the photo") << 90.0 << 14.0 << 0.0;
        QTest::newRow("another yaw") << -37.0 << 30.0 << 0.0;
        QTest::newRow("turned") << 120.0 << -10.0 << 30.0;
    }

    void uprightPutsTripoSplatsCamerasWhereTheViewHasThem() {
        QFETCH(double, yaw);
        QFETCH(double, pitch);
        QFETCH(double, azimuth);
        const double distance = 5;
        // A splat in the model's frame (Z up), saved as TripoSplat saves it: (X, -Z, Y).
        const Vec3 model{0.3, -0.2, 0.4}, axis{0.1, 0.2, -0.05};
        Cloud saved;
        add(saved, {model[0], -model[2], model[1]}, {0.1, 0.02, 0.03}, {0.8, 0.2, 0.4, -0.3}, 1, {1, 1, 1});
        const Cloud view = upright(saved, yaw, distance);
        // TripoSplat's camera, from its own formula: it looks at the origin, level with Z up.
        const double y = (yaw - azimuth) * kPi / 180, e = pitch * kPi / 180;
        const Vec3 at{distance * std::sin(y) * std::cos(e), distance * std::cos(y) * std::cos(e), distance * std::sin(e)};
        const Vec3 forward{-at[0] / distance, -at[1] / distance, -at[2] / distance};
        const Vec3 right{forward[1] / std::cos(e), -forward[0] / std::cos(e), 0};
        const Vec3 down{forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2],
                        forward[0] * right[1] - forward[1] * right[0]};
        const auto dot = [](const Vec3 &a, const Vec3 &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        const Vec3 d{model[0] - at[0], model[1] - at[1], model[2] - at[2]};
        const double z = dot(d, forward);

        Source source = kSource;
        source.pivot = distance;
        Camera camera;
        camera.azimuth = azimuth;
        camera.elevation = pitch;
        const view3d::Pose pose = view3d::pose(camera, source);
        const auto seen = view3d::project(pose, view3d::intrinsics(camera, source), {view.xyz[0], view.xyz[1], view.xyz[2]});
        QVERIFY(seen);
        QVERIFY(std::abs(seen->z - z) < 1e-5);
        QVERIFY(std::abs(seen->u - (source.fx * dot(d, right) / z + source.cx)) < 1e-4);
        QVERIFY(std::abs(seen->v - (source.fy * dot(d, down) / z + source.cy)) < 1e-4);
        // The splat turned with its place: one of its axes points the same way in both.
        const Vec3 own = turned(saved.rotation.data(), axis);       // in the file's frame
        const Vec3 inModel{own[0], own[2], -own[1]};                 // back to the model's
        const Vec3 inView = turned(view.rotation.data(), axis);
        for (std::size_t k = 0; k < 3; ++k) // the camera's axes in the view's world are the columns of its rotation
            QVERIFY(std::abs((pose.rotation[0][k] * inView[0] + pose.rotation[1][k] * inView[1] + pose.rotation[2][k] * inView[2])
                             - dot(inModel, k == 0 ? right : k == 1 ? down : forward))
                    < 1e-5);
    }
};

QTEST_GUILESS_MAIN(TestSplatRender)
#include "test_splat_render.moc"
