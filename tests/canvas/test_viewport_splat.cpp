// The splat viewport (spec 14.7) below the GPU, which the offscreen tests do not have: what the shader is given means
// the Gaussians the processor render draws (engine/splat_render.h's project()), they are blended in its order, a
// hostile or heavy file is bounded, and the item reads, sorts and says where it stands. The GPU's picture is compared
// with the processor's in test_viewport_gpu.cpp.
//
// Seams: canvas/splat_data.h, canvas/point_cloud_item.h.

#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include "canvas/point_cloud_item.h"
#include "canvas/view_orbit.h"
#include "engine/points_file.h"
#include "splat_scene.h"

using namespace fugue;

namespace {

QVariantMap specMap(const QString &file) {
    return {{"file", file}, {"yaw", 150.0}, {"distance", 4.0}, {"width", 320}, {"height", 240}, {"fx", 300.0}, {"cx", 170.0}};
}

view3d::Camera moved() {
    view3d::Camera camera;
    camera.azimuth = 35;
    camera.elevation = 20;
    camera.roll = 8;
    camera.distance = 0.9;
    camera.targetX = 0.1;
    camera.lens = 1.2;
    return camera;
}

QString written(const QTemporaryDir &dir, const splats::Cloud &cloud, const char *name = "splat.ply") {
    const QString path = dir.filePath(name);
    std::string error;
    if (!splats::write(path.toStdString(), cloud, &error))
        qFatal("%s", error.c_str());
    return path;
}

} // namespace

class TestViewportSplat : public QObject {
    Q_OBJECT

private slots:
    void theShadersNumbersAreTheRendersGaussians() {
        QTemporaryDir dir;
        const SplatSpec spec = splatSpec(specMap(written(dir, splat_scene::make(300))));
        QCOMPARE(spec.source.fy, 300.0);
        QCOMPARE(spec.source.cy, 119.5);
        const auto data = loadSplat(spec);
        QVERIFY2(data->error.isEmpty(), qPrintable(data->error));
        QCOMPARE(data->count(), std::size_t(300));
        QCOMPARE(data->texels.size(), std::size_t(kSplatRow) * 4 * kSplatTexels); // a whole row of the texture
        std::string error;
        const splats::Cloud cloud = splats::upright(splats::read(spec.file.toStdString(), &error), spec.yaw, spec.source.pivot);
        const view3d::Camera camera = moved();
        const view3d::Pose pose = view3d::pose(camera, spec.source);
        const view3d::Intrinsics view = splats::frameIntrinsics(camera, spec.source, 640, 480);
        int seen = 0;
        for (std::size_t i = 0; i < cloud.count(); ++i) {
            const auto expected = splats::project(cloud, i, pose, view, 0.08, 800);
            if (!expected)
                continue;
            ++seen;
            // The shader's steps on the texels.
            const float *t = &data->texels[i * 4 * kSplatTexels];
            double p[3] = {}, mu[3], mv[3];
            for (int k = 0; k < 3; ++k)
                for (int r = 0; r < 3; ++r)
                    p[k] += pose.rotation[std::size_t(r)][std::size_t(k)] * (t[r] - pose.centre[std::size_t(r)]);
            const double halfX = std::max(view.cx + 0.5, view.width - view.cx - 0.5) / view.fx;
            const double halfY = std::max(view.cy + 0.5, view.height - view.cy - 0.5) / view.fy;
            const double tx = std::clamp(p[0] / p[2], -splats::kJacobianLimit * halfX, splats::kJacobianLimit * halfX);
            const double ty = std::clamp(p[1] / p[2], -splats::kJacobianLimit * halfY, splats::kJacobianLimit * halfY);
            for (int axis = 0; axis < 3; ++axis) {
                double c[3] = {};
                for (int k = 0; k < 3; ++k)
                    for (int r = 0; r < 3; ++r)
                        c[k] += pose.rotation[std::size_t(r)][std::size_t(k)] * t[4 + axis * 4 + r];
                mu[axis] = view.fx / p[2] * (c[0] - tx * c[2]);
                mv[axis] = view.fy / p[2] * (c[1] - ty * c[2]);
                QVERIFY(std::abs(t[4 + axis * 4 + 3] - std::clamp(cloud.colour[i * 3 + std::size_t(axis)], 0.0f, 1.0f)) < 1e-6);
            }
            const double xx = mu[0] * mu[0] + mu[1] * mu[1] + mu[2] * mu[2] + splats::kFilterVariance;
            const double yy = mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2] + splats::kFilterVariance;
            const double xy = mu[0] * mv[0] + mu[1] * mv[1] + mu[2] * mv[2];
            QVERIFY(std::abs(xx - expected->xx) < 1e-3 * expected->xx);
            QVERIFY(std::abs(yy - expected->yy) < 1e-3 * expected->yy);
            QVERIFY(std::abs(xy - expected->xy) < 1e-3 * (expected->xx + expected->yy));
        }
        QVERIFY(seen > 250);
    }

    // #1110: a splat that carries a selection (Select Splat Region's region output) is drawn with the selected Gaussians tinted, as its preview is.
    void aSelectionIsTintedInTheViewportsTexels() {
        QTemporaryDir dir;
        splats::Cloud cloud = splat_scene::make(10);
        const QString plain = written(dir, cloud, "plain.ply");
        cloud.region.assign(cloud.count(), 0.0f);
        cloud.region[0] = 1.0f;
        const QString selected = written(dir, cloud, "selected.ply");
        const auto before = loadSplat(splatSpec(specMap(plain))), after = loadSplat(splatSpec(specMap(selected)));
        QCOMPARE(before->count(), std::size_t(10));
        QCOMPARE(after->count(), before->count());
        const auto colour = [](const SplatData &data, std::size_t i) { // the red, green and blue the shader fetches
            const float *t = &data.texels[i * 4 * kSplatTexels];
            return std::array<float, 3>{t[1 * 4 + 3], t[2 * 4 + 3], t[3 * 4 + 3]};
        };
        QVERIFY(colour(*after, 0) != colour(*before, 0));
        QVERIFY(colour(*after, 0)[1] < colour(*before, 0)[1] || colour(*after, 0)[0] > colour(*before, 0)[0]); // towards the pink highlight
        for (std::size_t i = 1; i < before->count(); ++i)
            QCOMPARE(colour(*after, i), colour(*before, i));
    }

    void theyAreBlendedFurthestFirstInTheRendersOrder() {
        QTemporaryDir dir;
        splats::Cloud cloud = splat_scene::make(5000);
        for (std::size_t i = 100; i < 200; ++i) // equal depths
            std::copy_n(&cloud.xyz[0], 3, &cloud.xyz[i * 3]);
        const SplatSpec spec = splatSpec(specMap(written(dir, cloud)));
        const auto data = loadSplat(spec);
        const view3d::Camera camera = moved();
        const auto order = sortSplats(*data, camera, spec.source, 320, 240);
        QCOMPARE(order->indices.size(), data->count());
        QVERIFY(!order->partial);
        const view3d::Pose pose = view3d::pose(camera, spec.source);
        // The render sorts (float depth, place in the cloud) and composites from the front.
        std::vector<std::pair<float, int>> expected;
        for (std::size_t i = 0; i < data->count(); ++i) {
            const float *t = &data->texels[i * 4 * kSplatTexels];
            double z = 0;
            for (int r = 0; r < 3; ++r)
                z += pose.rotation[std::size_t(r)][2] * (t[r] - pose.centre[std::size_t(r)]);
            expected.emplace_back(float(z), int(i));
        }
        std::sort(expected.begin(), expected.end());
        for (std::size_t k = 0; k < expected.size(); ++k)
            QCOMPARE(int(order->indices[expected.size() - 1 - k]), expected[k].second);
    }

    void aHostileOrHeavyFileIsBounded() {
        QTemporaryDir dir;
        splats::Cloud cloud = splat_scene::make(100);
        cloud.xyz[0] = std::numeric_limits<float>::quiet_NaN();
        cloud.scale[3] = 1e30f; // no thing in the scene
        const QString path = written(dir, cloud);
        QCOMPARE(loadSplat(splatSpec(specMap(path)))->count(), std::size_t(98));
        // Over the viewport's count: refused from the header.
        const auto refused = loadSplat(splatSpec(specMap(path)), 99);
        QVERIFY(refused->error.contains("Gaussians"));
        QCOMPARE(refused->count(), std::size_t(0));
        QVERIFY(!loadSplat(splatSpec({{"file", path}}))->error.isEmpty()); // no camera
        QVERIFY(!loadSplat(splatSpec(specMap(dir.filePath("none.ply"))))->error.isEmpty());

        // Large Gaussians over each other: the furthest are left out once the picture has had its share.
        splats::Cloud heavy = splat_scene::make(2000);
        std::fill(heavy.scale.begin(), heavy.scale.end(), 2.0f);
        const SplatSpec spec = splatSpec(specMap(written(dir, heavy, "heavy.ply")));
        const auto data = loadSplat(spec);
        const auto all = sortSplats(*data, {}, spec.source, 320, 240, 1 << 30);
        const auto some = sortSplats(*data, {}, spec.source, 320, 240, 100);
        QVERIFY(!all->partial);
        QVERIFY(some->partial);
        QVERIFY(some->work <= 100);
        QVERIFY(!some->indices.empty() && some->indices.size() < all->indices.size());
        QCOMPARE(some->indices.back(), all->indices.back()); // the nearest stays
    }

    void theItemReadsSortsAndSaysWhereItStands() {
        QTemporaryDir dir;
        const QString path = written(dir, splat_scene::make(500));
        PointCloudView item;
        item.setSmooth(false);
        QSignalSpy status(&item, &PointCloudView::statusChanged);
        item.setSplat(specMap(path));
        QCOMPARE(item.status(), QStringLiteral("loading"));
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
        QCOMPARE(item.pointCount(), 500);
        QCOMPARE(item.sourceCamera().value("width").toInt(), 320);
        QCOMPARE(item.sourceCamera().value("pivot").toDouble(), 4.0);
        QCOMPARE(item.sourceCamera().value("pitch").toDouble(), 0.0);
        QVERIFY(item.splatOrder());
        // A moved camera: a new order, made behind the window's back.
        const auto before = item.splatOrder();
        view3d::Camera behind;
        behind.azimuth = 180;
        item.setCamera(cameraMap(behind));
        QTRY_VERIFY(item.splatOrder() != before);
        QCOMPARE(item.splatOrder()->indices, sortSplats(*item.splatData(), behind, item.shownSource(), 320, 240)->indices);
        item.setShape({{"aspect", "custom"}, {"width", 640}, {"height", 240}});
        QCOMPARE(item.sourceCamera().value("width").toInt(), 640);

        // The photo's pitch reaches the navigation (ViewOrbit takes this map), in another frame too.
        QVariantMap pitched = specMap(path);
        pitched.insert("pitch", 40.0);
        item.setSplat(pitched);
        QTRY_COMPARE(item.sourceCamera().value("pitch").toDouble(), 40.0);
        ViewOrbit orbit;
        orbit.setSource(item.sourceCamera());
        QCOMPARE(orbit.sourceValue().pitch, 40.0);

        item.setSplat(specMap(dir.filePath("none.ply")));
        QTRY_COMPARE(item.status(), QStringLiteral("error"));
        QCOMPARE(item.pointCount(), 0);
        item.setSplat({});
        QCOMPARE(item.status(), QStringLiteral("none"));
        // A point cloud's path takes the splat's place, and the other way round.
        item.setSplat(specMap(path));
        item.setSource(path);
        QVERIFY(item.splat().isEmpty());
        QTRY_COMPARE(item.status(), QStringLiteral("error")); // a splat is not a point cloud
        item.setSplat(specMap(path));
        QVERIFY(item.source().isEmpty());
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
    }

    void theLastOneStaysWhileTheNextIsRead() {
        QTemporaryDir dir;
        const auto cloud = [&](const char *name, int count) {
            points::Cloud out;
            out.source = {64, 48, 50, 50, 31.5, 23.5, 4};
            out.xyz.assign(std::size_t(count) * 3, 4.0f);
            out.rgb.assign(std::size_t(count) * 3, 200);
            const QString path = dir.filePath(name);
            points::write(path.toStdString(), out, nullptr);
            return path;
        };
        PointCloudView item;
        item.setSmooth(false);
        item.setSource(cloud("a.ply", 10));
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
        item.setSource(cloud("b.ply", 20));
        QCOMPARE(item.status(), QStringLiteral("loading"));
        QCOMPARE(item.pointCount(), 10); // still drawn, in the same frame
        QCOMPARE(item.sourceCamera().value("width").toInt(), 64);
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
        QCOMPARE(item.pointCount(), 20);

        item.setSplat(specMap(written(dir, splat_scene::make(100), "a-splat.ply")));
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
        item.setSplat(specMap(written(dir, splat_scene::make(200), "b-splat.ply")));
        QCOMPARE(item.pointCount(), 100);
        QVERIFY(item.splatOrder());
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
        QCOMPARE(item.pointCount(), 200);
    }

    void aGpuThatCannotDrawStaysSaid() {
        QTemporaryDir dir;
        const QString path = written(dir, splat_scene::make(100));
        PointCloudView item;
        item.setSmooth(false);
        item.setSplat(specMap(path));
        QTRY_COMPARE(item.status(), QStringLiteral("ready"));
        item.drawFailed(item.splatData().get());
        QCOMPARE(item.status(), QStringLiteral("error"));
        const auto before = item.splatOrder();
        view3d::Camera behind;
        behind.azimuth = 180;
        item.setCamera(cameraMap(behind));
        QTRY_VERIFY(item.splatOrder() != before);
        QCOMPARE(item.status(), QStringLiteral("error"));
        item.setSplat(specMap(written(dir, splat_scene::make(50), "next.ply")));
        QTRY_COMPARE(item.status(), QStringLiteral("ready")); // another splat is tried again
    }
};

QTEST_MAIN(TestViewportSplat)
#include "test_viewport_splat.moc"
