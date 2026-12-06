// The photo's camera for a splat (spec 14.7): the framing and the pose fitted to the photo's matte, from a prediction
// that is off, and the camera line read from the file. A made-up object, no model. With FUGUE_TRIPOSPLAT_REF set to a
// folder of cases (each a splat.ply with its camera line and a photo.png with alpha), their overlap is printed.
//
// Seam: engine/splat_pose.h.

#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <cmath>

#include "engine/splat_pose.h"
#include "engine/splat_render.h"
#include "engine/vips.h"

#include <vips/vips8>

using namespace fugue;
using namespace fugue::splats;

namespace {

// Three bars along the file's axes (-y up), each its own colour: no turn of it looks like another.
Cloud bars() {
    Cloud cloud;
    const auto add = [&](float x, float y, float z, float r, float g, float b) {
        cloud.xyz.insert(cloud.xyz.end(), {x, y, z});
        cloud.scale.insert(cloud.scale.end(), {0.02f, 0.02f, 0.02f});
        cloud.rotation.insert(cloud.rotation.end(), {1, 0, 0, 0});
        cloud.colour.insert(cloud.colour.end(), {r, g, b});
        cloud.opacity.push_back(0.95f);
    };
    for (int i = 0; i <= 60; ++i)
        for (int j = -2; j <= 2; ++j) {
            const float t = i / 100.0f, w = j / 50.0f;
            add(t, w, 0, 1, 0, 0);
            add(w, -t * 0.8f, 0, 0, 1, 0);
            add(0, w, t * 0.6f, 0, 0, 1);
        }
    return cloud;
}

} // namespace

class TestSplatPose : public QObject {
    Q_OBJECT

private slots:
    void fitsTheFramingAndThePoseOfAKnownCamera() {
        const Cloud saved = bars();
        constexpr int w = 400, h = 300;
        view3d::Source truth{w, h, 700, 700, 230, 140, 3.0};
        truth.pitch = 20;
        const Frame frame = render(upright(saved, 35, 3.0), truth, view3d::Camera{}, w, h);
        QVERIFY2(frame.error.empty(), frame.error.c_str());
        const Matte matte{w, h, frame.rgb, frame.alpha};

        // Off by a few degrees, and a framing that says nothing of the picture.
        const PhotoPose fitted = fitPhotoPose(saved, {42, 14, 3.0, 40, {0, 0, 300, 300}}, matte);
        QVERIFY2(fitted.iou > 0.9, qPrintable(QString::number(fitted.iou)));
        QVERIFY2(std::abs(fitted.yaw - 35) < 3, qPrintable(QString::number(fitted.yaw)));
        QVERIFY2(std::abs(fitted.pitch - 20) < 3, qPrintable(QString::number(fitted.pitch)));
        // The pose's Source draws over the photo where the object is.
        const Frame again = render(upright(saved, fitted.yaw, fitted.distance), fitted.source(w, h), view3d::Camera{}, w, h);
        int both = 0, either = 0;
        for (std::size_t i = 0; i < again.alpha.size(); ++i) {
            both += again.alpha[i] > 0.5f && matte.alpha[i] > 0.5f;
            either += again.alpha[i] > 0.5f || matte.alpha[i] > 0.5f;
        }
        QVERIFY2(either && double(both) / either > 0.85, qPrintable(QString::number(double(both) / either)));
    }

    void anEmptyMatteKeepsThePrediction() {
        const Matte matte{8, 8, std::vector<float>(192, 0.0f), std::vector<float>(64, 0.0f)};
        const PhotoPose fitted = fitPhotoPose(bars(), {10, 5, 2, 30, {0, 0, 8, 8}}, matte);
        QCOMPARE(fitted.iou, 0.0);
        QCOMPARE(fitted.yaw, 10.0);
        QCOMPARE(fitted.pitch, 5.0);
    }

    void aPitchedSourceCountsTheElevationFromThePhotos() {
        view3d::Source source{100, 100, 100, 100, 50, 50, 2};
        view3d::Source pitched = source;
        pitched.pitch = 25;
        view3d::Camera camera;
        camera.elevation = 25;
        const view3d::Pose a = view3d::pose(camera, source), b = view3d::pose(view3d::Camera{}, pitched);
        for (int i = 0; i < 3; ++i)
            QCOMPARE(a.centre[std::size_t(i)], b.centre[std::size_t(i)]);
    }

    void theElevationAGestureReachesStopsAtThePoles() {
        view3d::Source source{100, 100, 100, 100, 50, 50, 2};
        view3d::Limits node;
        node.minElevation = -89;
        node.maxElevation = 89;
        QCOMPARE(view3d::reachable(node, source).maxElevation, 89.0); // a cloud: the node's own
        view3d::Limits wide;
        wide.minElevation = -180;
        wide.maxElevation = 180; // Object to 3D's: a photo taken level stops at the poles too
        QCOMPARE(view3d::reachable(wide, source).minElevation, -90.0);
        QCOMPARE(view3d::reachable(wide, source).maxElevation, 90.0);
        source.pitch = 25;
        QCOMPARE(view3d::reachable(node, source).maxElevation, 65.0);
        QCOMPARE(view3d::reachable(node, source).minElevation, -89.0);
        source.pitch = -25;
        QCOMPARE(view3d::reachable(node, source).maxElevation, 89.0);
        QCOMPARE(view3d::reachable(node, source).minElevation, -65.0);
    }

    void aCancelEndsTheSearchBeforeItsNextRender() {
        Matte matte;
        matte.width = matte.height = 64;
        matte.alpha.assign(64 * 64, 0.0f);
        matte.rgb.assign(64 * 64 * 3, 0.0f);
        for (int y = 20; y < 44; ++y)
            for (int x = 20; x < 44; ++x)
                matte.alpha[std::size_t(y) * 64 + x] = 1.0f;
        int asked = 0;
        const PhotoPose fitted = fitPhotoPose(bars(), {10, 5, 2, 30, {0, 0, 64, 64}}, matte, [&] { return ++asked > 0; });
        QCOMPARE(asked, 1);
        QCOMPARE(fitted.iou, 0.0);
        QCOMPARE(fitted.yaw, 10.0);
    }

    void readsTheHeadersCommentsAndWritesNoMoreThanTheReaderTakes() {
        QTemporaryDir dir;
        const std::string path = dir.filePath("a.ply").toStdString();
        std::string error;
        QVERIFY(write(path, bars(), &error, {"fugue splat {}"}));
        QCOMPARE(headerComments(path), std::vector<std::string>{"fugue splat {}"});
        QVERIFY(!write(path, bars(), &error, std::vector<std::string>(300, "x")));
        QVERIFY(write(path, bars(), &error, std::vector<std::string>(235, "x")));
        read(path, &error);
        QVERIFY2(error.empty(), error.c_str());
    }

    // The trial's cases, when there are any: how well the fitted render covers each matte.
    void theTrialCases() {
        const QString root = qEnvironmentVariable("FUGUE_TRIPOSPLAT_REF");
        if (root.isEmpty())
            QSKIP("FUGUE_TRIPOSPLAT_REF is not set");
        QVERIFY(initVips());
        for (const QString &name : QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString at = root + '/' + name;
            const std::string ply = (at + "/splat.ply").toStdString();
            std::string error;
            const Cloud saved = read(ply, &error);
            QVERIFY2(error.empty(), error.c_str());
            PredictedCamera predicted;
            for (const std::string &line : headerComments(ply)) {
                const QJsonObject all = QJsonDocument::fromJson(QByteArray::fromStdString(line).mid(12)).object();
                const QJsonObject camera = all.value("camera").toObject();
                const QJsonArray crop = all.value("crop").toArray();
                predicted = {camera.value("yaw").toDouble(), camera.value("pitch").toDouble(), camera.value("distance").toDouble(),
                             camera.value("fov").toDouble(),
                             {crop.at(0).toDouble(), crop.at(1).toDouble(), crop.at(2).toDouble(), crop.at(3).toDouble()}};
            }
            vips::VImage photo = vips::VImage::new_from_file(QFile::encodeName(at + "/photo.png").constData()).cast(VIPS_FORMAT_FLOAT);
            QCOMPARE(photo.bands(), 4);
            std::size_t size = 0;
            float *pixels = static_cast<float *>(photo.write_to_memory(&size));
            Matte matte{photo.width(), photo.height(), {}, {}};
            for (std::size_t i = 0; i < std::size_t(matte.width) * matte.height; ++i) {
                for (int c = 0; c < 3; ++c)
                    matte.rgb.push_back(pixels[i * 4 + c] / 255);
                matte.alpha.push_back(pixels[i * 4 + 3] / 255);
            }
            g_free(pixels);
            QElapsedTimer timer;
            timer.start();
            const PhotoPose fitted = fitPhotoPose(saved, predicted, matte);
            qInfo("%s: iou %.3f, yaw %.1f (predicted %.1f), pitch %.1f (%.1f), %.1f s", qPrintable(name), fitted.iou, fitted.yaw,
                  predicted.yaw, fitted.pitch, predicted.pitch, timer.elapsed() / 1000.0);
            QVERIFY(fitted.iou > 0.85);
        }
    }
};

QTEST_GUILESS_MAIN(TestSplatPose)
#include "test_splat_pose.moc"
