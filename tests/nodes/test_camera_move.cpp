// Camera Move (camera move, #832): the snap to a camera LoRA's poses and its phrasing.
//
// Seam: snapCamera on the family table (nodes/camera_move.h), and the registered kernel once as the scheduler calls it.

#include <QSet>
#include <QtTest>

#include <limits>

#include "engine/node_kernel.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "nodes/camera_move.h"
#include "nodes/kernels.h"

using namespace fugue;
using namespace fugue::nodes;

class TestCameraMove : public QObject {
    Q_OBJECT

private:
    Registry m_registry;
    Kernels m_kernels;

    static const CameraFamily &qwen() { return *cameraFamily("qwen-image-edit-2511"); }
    static QString azimuthTerm(double a) { return snapCamera(qwen(), a, 0, "medium")->azimuth.term; }
    static QString elevationTerm(double e) { return snapCamera(qwen(), 0, e, "medium")->elevation.term; }

private slots:
    void initTestCase() {
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
        QVERIFY(cameraFamily("qwen-image-edit-2511"));
    }

    // The 96 prompts are the LoRA card's grammar, each made of one term per axis, all different; the manifest's choices
    // are the table's.
    void everyPoseIsOneOfTheCardsPhrases() {
        const QStringList azimuths{"front view", "front-right quarter view", "right side view", "back-right quarter view", "back view",
                                   "back-left quarter view", "left side view", "front-left quarter view"};
        const QStringList elevations{"low-angle shot", "eye-level shot", "elevated shot", "high-angle shot"};
        const QStringList distances{"close-up", "medium shot", "wide shot"};
        QSet<QString> card;
        for (const QString &a : azimuths)
            for (const QString &e : elevations)
                for (const QString &d : distances)
                    card.insert("<sks> " + a + " " + e + " " + d);
        QSet<QString> made;
        for (const CameraStop &a : qwen().azimuths)
            for (const CameraStop &e : qwen().elevations)
                for (const CameraDistance &d : qwen().distances) {
                    const Result<CameraPose> pose = snapCamera(qwen(), a.degrees, e.degrees, d.id);
                    QVERIFY(pose.ok());
                    QVERIFY2(card.contains(pose->prompt), qPrintable(pose->prompt));
                    QCOMPARE(pose->azimuth.degrees, a.degrees);
                    QCOMPARE(pose->elevation.degrees, e.degrees);
                    QVERIFY(!pose->elevationHeld);
                    made.insert(pose->prompt);
                }
        QCOMPARE(made, card);

        const NodeType *type = m_registry.nodeType("fugue/camera-move");
        QVERIFY(type);
        QStringList families;
        for (const CameraFamily &family : cameraFamilies())
            families << family.id;
        QCOMPARE(*type->input("family")->choices, families);
        QStringList ids;
        for (const CameraDistance &d : qwen().distances)
            ids << d.id;
        QCOMPARE(*type->input("distance")->choices, ids);
    }

    // Positive is the camera moving to its own right: 90 is the card's "right side view" (ComfyUI's CameraAngle, 90 = right),
    // and a mirrored request gives the mirrored pose.
    void positiveAzimuthIsTheCameraMovingRightAndMirrorsHold() {
        QCOMPARE(azimuthTerm(45), QString("front-right quarter view"));
        QCOMPARE(azimuthTerm(90), QString("right side view"));
        QCOMPARE(azimuthTerm(-45), QString("front-left quarter view"));
        QCOMPARE(azimuthTerm(-90), QString("left side view"));
        QCOMPARE(azimuthTerm(-135), QString("back-left quarter view"));
        for (double a = 0; a <= 180; a += 2.5) {
            QString mirrored = azimuthTerm(a);
            mirrored.replace("right", "@").replace("left", "right").replace("@", "left");
            QVERIFY2(azimuthTerm(-a) == mirrored, qPrintable(QString::number(a)));
        }
    }

    // Each stop owns 45 degrees; exactly half-way goes away from the front.
    void azimuthBoundaries() {
        QCOMPARE(azimuthTerm(22.4), QString("front view"));
        QCOMPARE(azimuthTerm(22.5), QString("front-right quarter view"));
        QCOMPARE(azimuthTerm(-22.5), QString("front-left quarter view"));
        QCOMPARE(azimuthTerm(67.4), QString("front-right quarter view"));
        QCOMPARE(azimuthTerm(67.5), QString("right side view"));
        QCOMPARE(azimuthTerm(157.4), QString("back-right quarter view"));
        QCOMPARE(azimuthTerm(157.5), QString("back view"));
        QCOMPARE(azimuthTerm(-157.5), QString("back view"));
    }

    // Round the circle: -180 and 180 are both the back, 270 is -90; a linked value beyond the slider wraps.
    void azimuthWrapsAround() {
        QCOMPARE(wrapAzimuth(-180), 180.0);
        QCOMPARE(wrapAzimuth(270), -90.0);
        QCOMPARE(wrapAzimuth(-270), 90.0);
        QCOMPARE(wrapAzimuth(720), 0.0);
        QCOMPARE(azimuthTerm(180), QString("back view"));
        QCOMPARE(azimuthTerm(-180), QString("back view"));
        QCOMPARE(azimuthTerm(179), QString("back view"));
        QCOMPARE(azimuthTerm(-179), QString("back view"));
        QCOMPARE(azimuthTerm(270), QString("left side view"));
        QCOMPARE(azimuthTerm(-270), QString("right side view"));
        QCOMPARE(azimuthTerm(315), QString("front-left quarter view"));
        QCOMPARE(azimuthTerm(540), QString("back view"));
    }

    // ComfyUI's thresholds (-15, 15, 45), a tie going away from eye level; beyond the poses the end stop, said in the note.
    void elevationBoundariesAndHolding() {
        QCOMPARE(elevationTerm(-15), QString("low-angle shot"));
        QCOMPARE(elevationTerm(-14.9), QString("eye-level shot"));
        QCOMPARE(elevationTerm(14.9), QString("eye-level shot"));
        QCOMPARE(elevationTerm(15), QString("elevated shot"));
        QCOMPARE(elevationTerm(44.9), QString("elevated shot"));
        QCOMPARE(elevationTerm(45), QString("high-angle shot"));

        QVERIFY(!snapCamera(qwen(), 0, 75, "medium")->elevationHeld);
        const Result<CameraPose> top = snapCamera(qwen(), 0, 90, "wide");
        QCOMPARE(top->elevation.term, QString("high-angle shot"));
        QVERIFY(top->elevationHeld);
        QCOMPARE(top->note, QString("front, high angle, wide (elevation 90° held at 60°, the highest pose)"));
        const Result<CameraPose> under = snapCamera(qwen(), 0, -60, "medium");
        QCOMPARE(under->elevation.term, QString("low-angle shot"));
        QVERIFY(under->note.endsWith("held at -30°, the lowest pose)"));

        for (double bad : {-90.5, 91.0, std::numeric_limits<double>::quiet_NaN()}) {
            const Result<CameraPose> r = snapCamera(qwen(), 0, bad, "medium");
            QVERIFY(!r.ok());
            QCOMPARE(r.error().code, QString("value_out_of_range"));
            QCOMPARE(r.error().input, QString("elevation"));
        }
        QCOMPARE(snapCamera(qwen(), std::numeric_limits<double>::infinity(), 0, "medium").error().input, QString("azimuth"));
    }

    // The kernel: the outputs, and a linked distance or family that is none of the choices.
    void theKernelGivesThePromptLoraStrengthAndNote() {
        NodeContext c;
        c.type = m_registry.nodeType("fugue/camera-move");
        c.inputs = {{"azimuth", Value(30.0)}, {"elevation", Value(-5.0)}, {"distance", Value("medium")}, {"family", Value("qwen-image-edit-2511")}};
        const Result<Values> r = m_kernels.node("fugue/camera-move")->run(c);
        QVERIFY(r.ok());
        QCOMPARE(r->value("prompt").text(), QString("<sks> front-right quarter view eye-level shot medium shot"));
        QCOMPARE(r->value("lora").text(), QString("qwen-image-edit-2511-multiple-angles-lora.safetensors"));
        QCOMPARE(r->value("strength").number(), 0.9);
        QCOMPARE(r->value("note").text(), QString("front-right quarter, eye level, medium"));

        c.inputs.insert("distance", Value("far"));
        QCOMPARE(m_kernels.node("fugue/camera-move")->run(c).error().code, QString("value_not_in_choices"));
        c.inputs.insert("distance", Value("wide"));
        c.inputs.insert("family", Value("klein"));
        const Result<Values> unknown = m_kernels.node("fugue/camera-move")->run(c);
        QCOMPARE(unknown.error().code, QString("value_not_in_choices"));
        QCOMPARE(unknown.error().input, QString("family"));
    }
};

QTEST_GUILESS_MAIN(TestCameraMove)
#include "test_camera_move.moc"
