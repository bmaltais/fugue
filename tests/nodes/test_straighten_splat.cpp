// Straighten Splat (spec 14.7): a splat that leans back is turned upright by the measured tilt of its principal axis, or by a
// typed angle, and the photo's own view stays the same picture because the pose's pitch gives up the angle. The splat is a
// stick of anisotropic Gaussians (turned ones, so the quaternions count) about a centre that is not the pivot, made upright in
// the view's frame and put back into the file's by the pose's yaw.

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include <cmath>

#include "engine/registry.h"
#include "engine/splat_file.h"
#include "engine/splat_pose.h"
#include "engine/splat_render.h"
#include "engine/splat_straighten.h"
#include "nodes/builtin.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"

using namespace fugue;

namespace {

constexpr double kYaw = 30, kPitch = 5, kDistance = 3;
constexpr int kSide = 96;

const QJsonObject kPose{{"yaw", kYaw}, {"pitch", kPitch}, {"distance", kDistance}, {"width", kSide}, {"height", kSide},
                        {"fx", 90.0},  {"fy", 90.0},     {"cx", 47.5},             {"cy", 47.5},      {"iou", 0.9}};

// A stick of 120 Gaussians a unit long, standing up in the view's frame (y down) and leaning back by `tilt` degrees (its top
// away from the camera), about (0.05, 0.1, 0.1); written in the file's frame, with the comment a helper's file has.
QString writeStick(const QString &path, double tilt) {
    const double a = tilt * M_PI / 180, t = splats::uprightTurn(kYaw), c = std::cos(t), s = std::sin(t);
    splats::Cloud cloud;
    for (int i = 0; i < 120; ++i) {
        const double along = i / 119.0 - 0.5, wobble = 0.03 * std::sin(i * 2.7);
        const double x = 0.05 + wobble, y = 0.1 - along * std::cos(a), z = 0.1 + along * std::sin(a); // up is -y; away is +z
        cloud.xyz.insert(cloud.xyz.end(), {float(c * x - s * z), float(y), float(s * x + c * z)}); // the turn undone: the file's frame
        cloud.scale.insert(cloud.scale.end(), {0.02f, 0.08f, 0.03f});
        cloud.rotation.insert(cloud.rotation.end(), {0.8f, 0.3f, float(0.2 + 0.001 * i), -0.4f});
        cloud.colour.insert(cloud.colour.end(), {0.2f + i / 150.0f, 0.5f, 1 - i / 150.0f});
        cloud.opacity.push_back(0.9f);
    }
    std::string error;
    if (!splats::write(path.toStdString(), cloud, &error, {"fugue splat {\"camera\":{\"yaw\":30}}", "made for the test"}))
        qFatal("%s", error.c_str());
    return path;
}

} // namespace

class TestStraightenSplat : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    int m_runs = 0;

    Value splat(const QString &name, double tilt) {
        return Value(QJsonObject{{"data", QStringLiteral("fugue/splat")},
                                 {"path", writeStick(m_dir.filePath(name), tilt)},
                                 {"meta", QJsonObject{{"photo", QStringLiteral("p")}, {"pose", kPose}}}});
    }
    Result<Values> straighten(const Value &input, const Value &lean = {}) {
        const NodeType *type = m_registry.nodeType(QStringLiteral("fugue/straighten-splat"));
        NodeContext c;
        c.node = QStringLiteral("node");
        c.type = type;
        c.inputs = {{QStringLiteral("splat"), input}};
        if (!lean.isEmpty())
            c.inputs.insert(QStringLiteral("lean"), lean);
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        return m_kernels.node("fugue/straighten-splat")->run(c);
    }
    static splats::Cloud read(const QJsonObject &value) {
        std::string error;
        const splats::Cloud cloud = splats::read(value.value("path").toString().toStdString(), &error);
        if (!error.empty())
            qFatal("%s", error.c_str());
        return cloud;
    }
    static double yawOf(const QJsonObject &value) { return value.value("meta").toObject().value("pose").toObject().value("yaw").toDouble(); }
    // The photo's own view of `value`'s splat through its own pose.
    static splats::Frame photoView(const QJsonObject &value) {
        const splats::PhotoPose pose = nodes::photoPoseFrom(value.value("meta").toObject().value("pose").toObject());
        const splats::Frame frame = splats::render(splats::upright(read(value), pose.yaw, pose.distance), pose.source(kSide, kSide), view3d::Camera{}, kSide, kSide);
        if (!frame.error.empty())
            qFatal("%s", frame.error.c_str());
        return frame;
    }
    static double meanDifference(const splats::Frame &a, const splats::Frame &b) {
        double sum = 0;
        for (size_t i = 0; i < a.rgb.size(); ++i)
            sum += std::abs(a.rgb[i] - b.rgb[i]);
        return sum / double(a.rgb.size());
    }

private slots:
    void initTestCase() {
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void aLeanOfTwentyDegreesIsMeasuredAndUndone() {
        const Value leaning = splat("leaning.ply", 20);
        QVERIFY2(std::abs(splats::tiltDegrees(read(leaning.json().toObject()), kYaw) - 20) < 0.5,
                 qPrintable(QString::number(splats::tiltDegrees(read(leaning.json().toObject()), kYaw))));
        const Result<Values> made = straighten(leaning);
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        const QJsonObject out = made->value("splat").json().toObject();
        const double after = splats::tiltDegrees(read(out), yawOf(out));
        qInfo() << "tilt after:" << after;
        QVERIFY(std::abs(after) < 1);
        const QJsonObject meta = out.value("meta").toObject();
        QVERIFY(std::abs(meta.value("straighten").toObject().value("lean").toDouble() - 20) < 0.5);
        QCOMPARE(meta.value("photo").toString(), QStringLiteral("p"));
        const QJsonObject pose = meta.value("pose").toObject();
        QCOMPARE(pose.value("pitch").toDouble(), kPitch - meta.value("straighten").toObject().value("lean").toDouble());
        for (const char *untouched : {"yaw", "distance", "fx", "cx", "cy"})
            QCOMPARE(pose.value(untouched), kPose.value(untouched));
        QVERIFY(out.value("path").toString() != leaning.json().toObject().value("path").toString());
        QCOMPARE(splats::headerComments(out.value("path").toString().toStdString()), splats::headerComments(leaning.json().toObject().value("path").toString().toStdString()));
    }

    void thePhotosOwnViewIsTheSamePicture() {
        const Value leaning = splat("view.ply", 20);
        const Result<Values> made = straighten(leaning);
        QVERIFY(made.ok());
        const QJsonObject out = made->value("splat").json().toObject();
        const splats::Frame before = photoView(leaning.json().toObject()), after = photoView(out);
        const double same = meanDifference(before, after);
        qInfo() << "photo view, mean difference:" << same;
        QVERIFY(same < 1e-3);
        // The pitch giving up the angle is what holds it: the old pose over the turned splat is another picture.
        QJsonObject oldPose = out;
        QJsonObject meta = out.value("meta").toObject();
        meta.insert("pose", kPose);
        oldPose.insert("meta", meta);
        const double other = meanDifference(before, photoView(oldPose));
        qInfo() << "with the old pitch:" << other;
        QVERIFY(other > 1e-3); // more than the tolerance above
    }

    void aSplatUnderTheThresholdIsPassedOnUntouched() {
        const Value natural = splat("natural.ply", 5);
        const Result<Values> made = straighten(natural);
        QVERIFY(made.ok());
        QCOMPARE(made->value("splat").json(), natural.json());
        QVERIFY(made->value("splat").json().toObject().value("path").toString() == natural.json().toObject().value("path").toString());
        QVERIFY(!QFile::exists(m_dir.filePath(QString("work%1/splat.ply").arg(m_runs)))); // nothing written

        const Value leaning = splat("off.ply", 20);
        const Result<Values> off = straighten(leaning, Value(0.0));
        QVERIFY(off.ok());
        QCOMPARE(off->value("splat").json(), leaning.json());
    }

    void aTypedLeanTurnsByThatAngleWhateverTheTilt() {
        const Value natural = splat("typed.ply", 5);
        const Result<Values> made = straighten(natural, Value(10.0));
        QVERIFY(made.ok());
        const QJsonObject out = made->value("splat").json().toObject();
        QVERIFY(std::abs(splats::tiltDegrees(read(out), yawOf(out)) - (5 - 10)) < 0.5);
        const QJsonObject meta = out.value("meta").toObject();
        QCOMPARE(meta.value("straighten").toObject().value("lean").toDouble(), 10.0);
        QCOMPARE(meta.value("pose").toObject().value("pitch").toDouble(), kPitch - 10);
    }

    void aSplatWithNoPoseOrFileIsASentence() {
        QJsonObject noPose = splat("nopose.ply", 20).json().toObject();
        noPose.remove("meta");
        Result<Values> made = straighten(Value(noPose));
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("splat"));
        QJsonObject missing = splat("missing.ply", 20).json().toObject();
        missing.insert("path", m_dir.filePath("nothing.ply"));
        made = straighten(Value(missing));
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("media_unreadable"));
    }
};

QTEST_GUILESS_MAIN(TestStraightenSplat)
#include "test_straighten_splat.moc"
