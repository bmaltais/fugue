// The camera of a 3D view (spec 14.6) and the file of a point cloud (spec 2.6): what the node's numbers mean,
// the one implementation the viewport on the node's face and the node's render share, and the PLY the cloud
// travels in. Plain numbers, no window.
//
// Seams: engine/view_camera.h, engine/points_file.h.

#include <QTemporaryDir>
#include <QtTest>

#include <cmath>
#include <fstream>

#include "engine/points_file.h"
#include "engine/view_camera.h"

using namespace fugue::view3d;

namespace {

// A 200 x 100 photo with its principal point off centre, so a mix-up of the axes shows.
const Source photo{200, 100, 180.0, 170.0, 103.0, 48.0, 4.0};
const Limits wide;

bool near(double a, double b, double tolerance = 1e-9) { return std::abs(a - b) <= tolerance; }

Projected seen(const Camera &camera, const Vec3 &point) {
    const auto p = project(pose(camera, photo), intrinsics(camera, photo), point);
    return p ? *p : Projected{-1e9, -1e9, -1};
}

} // namespace

class TestViewCamera : public QObject {
    Q_OBJECT

private slots:
    // ---- what the numbers mean ------------------------------------------------------------

    void theNeutralCameraIsThePhotos() {
        // Every number at rest: the camera at the origin, looking down +z, and every pixel lands where it came from.
        const Pose at = pose(Camera{}, photo);
        for (int i = 0; i < 3; ++i) {
            QVERIFY(near(at.centre[size_t(i)], 0));
            for (int j = 0; j < 3; ++j)
                QVERIFY(near(at.rotation[size_t(i)][size_t(j)], i == j ? 1 : 0));
        }
        for (const auto &[u, v, z] : {std::array<double, 3>{0, 0, 2}, {199, 99, 7}, {37.5, 61.25, 4}}) {
            const Projected p = seen(Camera{}, unproject(photo, u, v, z));
            QVERIFY(near(p.u, u, 1e-9) && near(p.v, v, 1e-9) && near(p.z, z, 1e-9));
        }
    }

    void azimuthMovesTheCameraToItsOwnRight() {
        // Camera Move's sign: + is the camera going right around the target, still looking at it.
        Camera camera;
        camera.azimuth = 30;
        const Pose at = pose(camera, photo);
        QVERIFY(at.centre[0] > 0);
        QVERIFY(near(at.centre[0], 4 * std::sin(M_PI / 6)));
        QVERIFY(near(at.centre[2], 4 - 4 * std::cos(M_PI / 6)));
        // The target (the pivot) is still in the middle of the principal point.
        const Projected p = seen(camera, {0, 0, 4});
        QVERIFY(near(p.u, photo.cx, 1e-9) && near(p.v, photo.cy, 1e-9) && near(p.z, 4, 1e-9));
        // A point right of the pivot comes nearer: it is on the camera's side.
        QVERIFY(seen(camera, {1, 0, 4}).z < 4);
    }

    void elevationRaisesTheCameraAndRollTurnsItClockwise() {
        Camera up;
        up.elevation = 20;
        QVERIFY(pose(up, photo).centre[1] < 0); // y is down: above
        QVERIFY(near(seen(up, {0, 0, 4}).v, photo.cy, 1e-9));
        // Looking down, a point above the pivot (smaller y) sits higher in the view than one below.
        QVERIFY(seen(up, {0, -1, 4}).v < seen(up, {0, 1, 4}).v);
        Camera rolled;
        rolled.roll = 90;
        // The camera turned a quarter clockwise: what was to its right (+x) is now at the top of its picture.
        const Projected right = seen(rolled, {1, 0, 4});
        QVERIFY(near(right.u, photo.cx, 1e-9));
        QVERIFY(right.v < photo.cy);
    }

    void distanceTargetAndLens() {
        Camera camera;
        camera.distance = 0.5; // halfway to the pivot
        QVERIFY(near(pose(camera, photo).centre[2], 2));
        camera = Camera{};
        camera.targetX = 0.25;  // the target a quarter pivot right: camera and target move together
        camera.targetY = 0.5;   // and half a pivot up
        camera.targetZ = -0.25; // and a quarter nearer
        const Pose at = pose(camera, photo);
        QVERIFY(near(at.centre[0], 1) && near(at.centre[1], -2) && near(at.centre[2], -1));
        camera = Camera{};
        camera.lens = 2;
        // Twice the focal length: a point lands twice as far from the principal point.
        const Vec3 point = unproject(photo, 150, 80, 4);
        const Projected p = seen(camera, point);
        QVERIFY(near(p.u - photo.cx, 2 * (150 - photo.cx), 1e-9) && near(p.v - photo.cy, 2 * (80 - photo.cy), 1e-9));
    }

    void theClipMatrixDrawsWhatProjectSays() {
        Camera camera;
        camera.azimuth = -25;
        camera.elevation = 12;
        camera.roll = 7;
        camera.distance = 1.3;
        camera.targetX = 0.1;
        camera.lens = 1.4;
        const auto m = clipMatrix(camera, photo, 0.01, 100);
        for (const Vec3 &point : {Vec3{0.3, -0.2, 3.5}, Vec3{-1, 0.5, 6}, Vec3{0, 0, 4}}) {
            double clip[4] = {};
            for (int r = 0; r < 4; ++r)
                clip[r] = m[size_t(r * 4)] * point[0] + m[size_t(r * 4 + 1)] * point[1] + m[size_t(r * 4 + 2)] * point[2] + m[size_t(r * 4 + 3)];
            const Projected p = seen(camera, point);
            QVERIFY(near(clip[3], p.z, 1e-9));
            QVERIFY(near(clip[0] / clip[3], 2 * (p.u + 0.5) / photo.width - 1, 1e-9));
            QVERIFY(near(clip[1] / clip[3], 1 - 2 * (p.v + 0.5) / photo.height, 1e-9));
            QVERIFY(clip[2] / clip[3] > -1 && clip[2] / clip[3] < 1);
        }
        // The picture's corners are the frame's corners at rest.
        const auto rest = clipMatrix(Camera{}, photo, 0.01, 100);
        const Vec3 corner = unproject(photo, -0.5, -0.5, 4);
        const double x = rest[0] * corner[0] + rest[1] * corner[1] + rest[2] * corner[2] + rest[3];
        const double y = rest[4] * corner[0] + rest[5] * corner[1] + rest[6] * corner[2] + rest[7];
        const double w = rest[12] * corner[0] + rest[13] * corner[1] + rest[14] * corner[2] + rest[15];
        QVERIFY(near(x / w, -1, 1e-9) && near(y / w, 1, 1e-9));
    }

    void aPointCoversItsPixel() {
        // At rest a point is one photo pixel of the frame; twice as near or twice the lens, twice as big.
        QVERIFY(near(pointSize(Camera{}, photo, 4, 4, 200), 1));
        QVERIFY(near(pointSize(Camera{}, photo, 4, 4, 400), 2));
        QVERIFY(near(pointSize(Camera{}, photo, 4, 2, 200), 2));
        Camera lens;
        lens.lens = 2;
        QVERIFY(near(pointSize(lens, photo, 4, 4, 200), 2));
    }

    // ---- navigation ------------------------------------------------------------------------

    // ---- the frame's shape (owner, 2026-12-01) ----------------------------------------------

    void aFrameHasAboutThePhotosPixels() {
        const auto size = [](int w, int h, const char *aspect, int cw = 0, int ch = 0) {
            const std::optional<FrameSize> s = frameSize(w, h, {aspect, cw, ch});
            return s ? QSize(s->width, s->height) : QSize();
        };
        // The photo's own: its size, scaled to a megapixel when it is bigger, as ever.
        QCOMPARE(size(832, 480, "photo"), QSize(832, 480));
        QCOMPARE(size(4000, 3000, "photo"), QSize(1155, 866));
        QCOMPARE(size(5, 5, "photo"), QSize(8, 8));
        // A ratio: about as many pixels, both sides multiples of 16, the same both ways round.
        QCOMPARE(size(4000, 3000, "16:9"), QSize(1328, 752));
        QCOMPARE(size(4000, 3000, "9:16"), QSize(752, 1328));
        QCOMPARE(size(4000, 3000, "1:1"), QSize(1008, 1008));
        QCOMPARE(size(832, 480, "1:1"), QSize(624, 624));
        for (const char *aspect : {"1:1", "4:3", "3:4", "3:2", "2:3", "16:9", "9:16"}) {
            const QSize s = size(1200, 800, aspect);
            QVERIFY2(s.width() % 16 == 0 && s.height() % 16 == 0 && std::abs(s.width() * s.height() / 960000.0 - 1) < 0.05, aspect);
        }
        // Custom: as asked, inside the limits. Anything else is no shape.
        QCOMPARE(size(832, 480, "custom", 1000, 333), QSize(1000, 333));
        QCOMPARE(size(832, 480, "custom", 1, 99999), QSize(64, 4096));
        for (const char *wrong : {"", "wide", "16:", "16:0", "-1:2", "16:9x", "nan:1"})
            QVERIFY2(size(832, 480, wrong).isEmpty(), wrong);
    }

    void anotherShapeShowsTheWholePhotoInItsMiddle() {
        const Source photo = {200, 100, 180, 170, 104, 47, 4};
        for (const char *aspect : {"16:9", "9:16", "1:1"}) {
            const Source frame = framed(photo, {aspect});
            const std::optional<FrameSize> size = frameSize(200, 100, {aspect});
            QVERIFY(size && frame.width == size->width && frame.height == size->height);
            const double s = std::max(200.0 / frame.width, 100.0 / frame.height);
            // The photo's edges (pixel -0.5 to 199.5, -0.5 to 99.5) fall evenly inside the frame, touching it one way.
            const auto at = [&](double u, double v) { return *project(pose({}, frame), intrinsics({}, frame), unproject(photo, u, v, 7)); };
            const Projected first = at(-0.5, -0.5), last = at(199.5, 99.5);
            QVERIFY(qAbs((first.u + 0.5) - (frame.width - 0.5 - last.u)) < 1e-9);
            QVERIFY(qAbs((first.v + 0.5) - (frame.height - 0.5 - last.v)) < 1e-9);
            QVERIFY(qAbs(last.u - first.u - 200 / s) < 1e-9 && qAbs(last.v - first.v - 100 / s) < 1e-9);
            QVERIFY(qAbs(first.u + 0.5) < 1e-9 || qAbs(first.v + 0.5) < 1e-9);
        }
        // The shape never moves the camera: the same pose, and a moved one sees the same scene under the same middle.
        Camera moved;
        moved.azimuth = 20;
        moved.targetX = 0.3;
        const Source wide = framed(photo, {"16:9"});
        QCOMPARE(pose(moved, wide).centre, pose(moved, photo).centre);
        // The photo's own shape is the photo's camera as it is.
        const Source same = framed(photo, {});
        QVERIFY(same.width == 200 && same.height == 100 && same.fx == 180 && same.cx == 104 && same.spacing == photo.spacing);
    }

    void anOrbitTurnsTheSceneWithThePointer() {
        // Right: the scene turns right, so the camera goes left; down: the camera rises (Blender's turntable).
        const Camera c = orbited(Camera{}, 50, 25, 0.4, wide);
        QVERIFY(near(c.azimuth, -20) && near(c.elevation, 10));
        // From where the drag started: past a limit and back returns where the pointer is.
        Limits narrow;
        narrow.minElevation = -45;
        narrow.maxElevation = 60;
        QVERIFY(near(orbited(Camera{}, 0, 1000, 0.4, narrow).elevation, 60));
        QVERIFY(near(orbited(Camera{}, 0, 50, 0.4, narrow).elevation, 20));
        // The whole circle wraps; a narrower range holds at its end, never jumping to the far side.
        Camera back;
        back.azimuth = 170;
        QVERIFY(near(orbited(back, -50, 0, 0.4, wide).azimuth, -170));
        Limits half;
        half.minAzimuth = -90;
        half.maxAzimuth = 90;
        QVERIFY(near(orbited(Camera{}, -1000, 0, 0.4, half).azimuth, 90));
    }

    void aPanKeepsTheSceneUnderThePointer() {
        // In a frame 400 px wide (twice the photo), a point at the target's depth follows the pointer exactly.
        Camera from;
        from.azimuth = 30;
        from.elevation = -10;
        from.roll = 15;
        from.distance = 1.5;
        const Vec3 point = target(from, photo); // the target itself
        const Projected before = seen(from, point);
        const Camera to = panned(from, photo, 40, -12, 400, wide);
        const Projected after = seen(to, point);
        // Frame pixels are twice the photo's.
        QVERIFY(near((after.u - before.u) * 2, 40, 1e-6));
        QVERIFY(near((after.v - before.v) * 2, -12, 1e-6));
        // The angles and the distance stay.
        QVERIFY(near(to.azimuth, from.azimuth) && near(to.roll, from.roll) && near(to.distance, from.distance));
    }

    void zoomDollyAndStrafe() {
        QVERIFY(near(zoomed(Camera{}, 0.5, wide).distance, 0.5));
        QVERIFY(near(zoomed(Camera{}, 1e-6, wide).distance, wide.minDistance));
        // Dolly: the camera and the target go forward together; at rest that is +z.
        const Camera d = dollied(Camera{}, photo, 0.25, wide);
        QVERIFY(near(d.targetZ, 0.25) && near(d.distance, 1) && near(pose(d, photo).centre[2], 1));
        // Strafe right and up, in the view's axes: at rest the photo's.
        const Camera s = strafed(Camera{}, photo, 0.5, 0.25, wide);
        QVERIFY(near(s.targetX, 0.5) && near(s.targetY, 0.25) && near(s.targetZ, 0));
        const Camera t = turned(Camera{}, 5, -3, 15, wide);
        QVERIFY(near(t.azimuth, 5) && near(t.elevation, -3) && near(t.roll, 15));
    }

    void theNumpadViewsKeepTheTarget() {
        Camera from;
        from.targetX = 0.2;
        from.distance = 2;
        from.roll = 30;
        const Source cloud{100, 100, 100, 100, 50, 50, 2};
        const Camera right = facing(from, cloud, Side::Right, wide);
        QVERIFY(near(right.azimuth, 90) && near(right.roll, 0) && near(right.targetX, 0.2) && near(right.distance, 2));
        QVERIFY(near(facing(from, cloud, Side::Top, wide).elevation, 90));
        Limits pack;
        pack.maxElevation = 60;
        QVERIFY(near(facing(from, cloud, Side::Top, pack).elevation, 60));
    }

    void aSmoothMoveTakesTheShortWayAndStops() {
        Camera from, to;
        from.azimuth = 170;
        to.azimuth = -170;
        const Camera half = smoothed(from, to, 0.5);
        QVERIFY(near(half.azimuth, 180)); // through 180, not through 0
        bool done = false;
        Camera at = from;
        for (int i = 0; i < 200 && !done; ++i)
            at = smoothed(at, to, 0.15, &done);
        QVERIFY(done);
        QCOMPARE(at, to);
    }

    // ---- the file --------------------------------------------------------------------------

    void theFileKeepsThePointsAndTheCamera() {
        QTemporaryDir dir;
        fugue::points::Cloud cloud;
        cloud.source = photo;
        cloud.xyz = {0.5f, -0.25f, 4.0f, -1e-3f, 2.0f, 9.5f};
        cloud.rgb = {255, 0, 7, 1, 2, 3};
        const std::string path = dir.filePath("cloud.ply").toStdString();
        std::string error;
        QVERIFY(fugue::points::write(path, cloud, &error));
        QVERIFY(error.empty());
        const fugue::points::Cloud back = fugue::points::read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
        QCOMPARE(back.count(), std::size_t(2));
        QVERIFY(back.xyz == cloud.xyz && back.rgb == cloud.rgb);
        QCOMPARE(back.source.width, 200);
        QVERIFY(back.source.fx == photo.fx && back.source.cy == photo.cy && back.source.pivot == photo.pivot);
        // The header alone: what a chip or a check needs.
        const fugue::points::Header header = fugue::points::readHeader(path, &error);
        QVERIFY(error.empty());
        QCOMPARE(header.count, std::uint64_t(2));
    }

    void aWrongFileIsRefusedWithAReason() {
        QTemporaryDir dir;
        std::string error;
        const auto writeText = [&](const QString &name, const std::string &text) {
            const std::string path = dir.filePath(name).toStdString();
            std::ofstream(path, std::ios::binary) << text;
            return path;
        };
        fugue::points::read(dir.filePath("none.ply").toStdString(), &error);
        QVERIFY(error.find("Cannot open") != std::string::npos);
        fugue::points::read(writeText("ascii.ply", "ply\nformat ascii 1.0\n"), &error);
        QVERIFY(!error.empty());
        // A plain PLY without the camera is not a Fugue point cloud: the view could not be placed.
        const std::string plain = "ply\nformat binary_little_endian 1.0\nelement vertex 0\nproperty float x\nproperty float y\n"
                                  "property float z\nproperty uchar red\nproperty uchar green\nproperty uchar blue\nend_header\n";
        fugue::points::read(writeText("plain.ply", plain), &error);
        QVERIFY(!error.empty());
        // A file cut short.
        fugue::points::Cloud cloud;
        cloud.source = photo;
        cloud.xyz = {1, 2, 3};
        cloud.rgb = {4, 5, 6};
        const std::string path = dir.filePath("short.ply").toStdString();
        QVERIFY(fugue::points::write(path, cloud, &error));
        std::ofstream(path, std::ios::binary | std::ios::app) << "x";
        fugue::points::read(path, &error);
        QVERIFY(error.find("cut short") != std::string::npos);
        // A camera with no focal length cannot be written.
        cloud.source.fx = 0;
        QVERIFY(!fugue::points::write(path, cloud, &error));
        // A picture size below a pixel (the int of -1e300 would be undefined) is refused before it is taken.
        const std::string head = "ply\nformat binary_little_endian 1.0\ncomment fugue points 1\n";
        const std::string rest = "comment fugue pivot 2\nelement vertex 0\nproperty float x\nproperty float y\nproperty float z\n"
                                 "property uchar red\nproperty uchar green\nproperty uchar blue\nend_header\n";
        for (const char *size : {"-1e300 4", "8 0"}) {
            error.clear();
            fugue::points::readHeader(writeText("size.ply", head + "comment fugue source " + size + " 7.2 7.2 3.5 1.5\n" + rest), &error);
            QVERIFY2(error.find("whole pixels") != std::string::npos, size);
        }
        // A header line with no end (a big file of no newline) is refused after the 64 KB a header may take, not read whole.
        error.clear();
        fugue::points::readHeader(writeText("long.ply", head + "comment " + std::string(200000, 'x')), &error);
        QVERIFY(error.find("not a Fugue point cloud") != std::string::npos);
    }
};

QTEST_GUILESS_MAIN(TestViewCamera)
#include "test_view_camera.moc"
