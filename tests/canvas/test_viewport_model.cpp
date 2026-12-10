// The 3D view's viewport (spec 14.6), below the window: what the mouse, the wheel and the keys do to the camera
// (ViewOrbit), which node gets a viewport and how its camera numbers are read and written as one undo step
// (CanvasModel::viewCamera, setViewCamera), and the cloud file read into the vertices the GPU draws. The maths is
// tested apart (tests/engine/test_view_camera.cpp); the GPU drawing needs a real window and is not tested here.
//
// Seams: canvas/view_orbit.h, canvas/viewport_edit.cpp, canvas/point_cloud_item.h (load).

#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtMath>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
#include "canvas/point_cloud_item.h"
#include "canvas/view_orbit.h"
#include "canvas/widget_edit.h"
#include "engine/document.h"
#include "engine/photo_origin.h"
#include "engine/points_file.h"
#include "engine/registry.h"
#include "nodes/camera_view.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

// A node with a point cloud output and the camera numbers, as the 3D View node declares them (the pack's narrower
// azimuth and elevation ranges, so the limits show).
const char *const kManifest = R"({
  "manifest": 1, "id": "io.example.view/view-3d", "version": "1.0.0", "name": "3D View",
  "runtime": {"kind": "command", "entry": "./view.sh"},
  "inputs": [
    {"name": "image", "type": "image"},
    {"name": "azimuth", "type": "number", "default": 20, "min": -90, "max": 90, "step": 1},
    {"name": "elevation", "type": "number", "default": 0, "min": -45, "max": 60, "step": 1},
    {"name": "roll", "type": "number", "default": 0, "min": -180, "max": 180},
    {"name": "distance", "type": "number", "default": 1, "min": 0.1, "max": 5},
    {"name": "target_x", "type": "number", "default": 0, "min": -2, "max": 2},
    {"name": "target_y", "type": "number", "default": 0, "min": -2, "max": 2},
    {"name": "target_z", "type": "number", "default": 0, "min": -2, "max": 2},
    {"name": "lens", "type": "number", "default": 1, "min": 0.25, "max": 4}
  ],
  "outputs": [{"name": "view", "type": "image"}, {"name": "points", "type": "fugue/points"}]
})";

const QVariantMap kSource{{"width", 200}, {"height", 100}, {"fx", 180.0}, {"fy", 170.0}, {"cx", 100.0}, {"cy", 50.0}, {"pivot", 4.0}};

Document graph(const QString &azimuth = QStringLiteral("10")) {
    const QByteArray json = QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
        "num": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 5}},
        "view": {"type": "io.example.view/view-3d", "version": "1.0.0", "inputs": {"azimuth": %1, "lens": 1.5}},
        "save": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "view.view"}}}
    }}, "layout": {"nodes": {"num": {"pos": [0, 0]}, "view": {"pos": [300, 0]}, "save": {"pos": [600, 0]}}}})")
                                .arg(azimuth)
                                .toUtf8();
    const Result<Document> loaded = Document::load(json);
    if (!loaded)
        qFatal("test graph: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// The built-in node with a moved camera.
Document photoGraph() {
    const Result<Document> loaded = Document::load(R"({"fugue": 1, "graph": {"nodes": {
        "num": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 1}},
        "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"azimuth": 13.6, "elevation": 40.5, "target_x": 0.2, "lens": 1.5}}
    }}, "layout": {"nodes": {"num": {"pos": [0, 0]}, "view": {"pos": [300, 0]}}}})");
    if (!loaded)
        qFatal("test graph: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// Object to 3D behind a resize and a cut-out group, as the bundled template wires it, and a second picture.
Document objectGraph() {
    const Result<Document> loaded = Document::load(R"({"fugue": 1,
        "groups": {"local/cut": {"name": "Cut", "version": "1.0.0", "inputs": [{"name": "image", "targets": ["alpha.image"]}],
            "outputs": [{"name": "image", "from": "alpha.image"}], "nodes": {
            "alpha": {"type": "fugue/mask-to-alpha", "version": "1.0.0"}}}},
        "graph": {"nodes": {
        "load": {"type": "fugue/load-image", "version": "1.3.0", "inputs": {"file": "inputs/cat.png"}},
        "other": {"type": "fugue/load-image", "version": "1.3.0", "inputs": {"file": "inputs/dog.png"}},
        "scale": {"type": "fugue/resize-megapixels", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}, "megapixels": 1}},
        "cut": {"type": "local/cut", "version": "1.0.0", "inputs": {"image": {"from": "scale.image"}}},
        "num": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 7}},
        "view": {"type": "fugue/object-3d", "version": "1.0.0", "inputs": {"image": {"from": "cut.image"},
            "azimuth": 30, "elevation": 10, "distance": 1.4, "target_x": 0.2, "lens": {"from": "num.value"}, "seed": 5, "source": "old"}}
    }}, "layout": {"nodes": {"load": {"pos": [0, 0]}, "other": {"pos": [0, 400]}, "scale": {"pos": [300, 0]}, "cut": {"pos": [600, 0]},
        "num": {"pos": [600, 400]}, "view": {"pos": [900, 0]}}}})");
    if (!loaded)
        qFatal("test graph: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

struct Model {
    Registry registry;
    std::unique_ptr<CanvasModel> model;
    Model() {
        nodes::addBuiltinNodeTypes(registry);
        const Errors errors = registry.addManifest(QJsonDocument::fromJson(kManifest).object());
        if (!errors.isEmpty())
            qFatal("view manifest: %s", qPrintable(errors.first().message));
        model = std::make_unique<CanvasModel>(&registry);
    }
};

// A splat's photo taken looking down by 40 degrees, on Object to 3D's face: its ranges.
void pitched(ViewOrbit &orbit) {
    QVariantMap source = kSource;
    source.insert("pitch", 40.0);
    orbit.setSource(source);
    orbit.setFrameWidth(200);
    orbit.setLimits({{"elevation", QVariantList{-180, 180}}, {"target_x", QVariantList{-2, 2}}});
}

// One whole drag of (dx, dy) pixels.
void drag(ViewOrbit &orbit, qreal dx, qreal dy, int modifiers = Qt::NoModifier) {
    orbit.press(Qt::LeftButton, modifiers, 0, 0);
    orbit.move(dx, dy, modifiers);
    orbit.release();
}

// An orbit ready to drag: the photo's camera known, the frame 400 px wide.
void ready(ViewOrbit &orbit) {
    orbit.setSource(kSource);
    orbit.setFrameWidth(400);
}

} // namespace

class TestViewportModel : public QObject {
    Q_OBJECT

private slots:
    // ---- the pointer ---------------------------------------------------------------------

    void aDragOrbitsAndCommitsOnce() {
        ViewOrbit orbit;
        ready(orbit);
        QSignalSpy committed(&orbit, &ViewOrbit::committed);
        QVERIFY(orbit.press(Qt::LeftButton, Qt::NoModifier, 100, 100));
        QVERIFY(orbit.dragging());
        orbit.move(125, 100, Qt::NoModifier);
        orbit.move(150, 125, Qt::NoModifier);
        // Live while dragging, nothing written yet.
        QCOMPARE(committed.count(), 0);
        QCOMPARE(orbit.cameraValue().azimuth, -20.0); // 50 px right at 0.4 degree a pixel: the camera goes left
        QCOMPARE(orbit.cameraValue().elevation, 10.0);
        QVERIFY(!orbit.stepped()); // a drag is drawn as it is, not eased
        QVERIFY(orbit.release());
        QCOMPARE(committed.count(), 1);
        QCOMPARE(committed.first().first().toMap().value("azimuth").toDouble(), -20.0);
        // A click that moved nothing writes nothing.
        QVERIFY(orbit.press(Qt::LeftButton, Qt::NoModifier, 10, 10));
        QVERIFY(!orbit.release());
        QCOMPARE(committed.count(), 1);
    }

    void modifiersChooseTheGestureAndShiftLaterIsPrecision() {
        ViewOrbit orbit;
        ready(orbit);
        // Middle with Shift pans (Blender), right pans (the old viewer), Ctrl zooms, Ctrl+Shift dollies.
        orbit.press(Qt::MiddleButton, Qt::ShiftModifier, 0, 0);
        orbit.move(40, 0, Qt::ShiftModifier); // Shift held from the start: still the pan's full speed
        QVERIFY(orbit.cameraValue().targetX < 0 && orbit.cameraValue().azimuth == 0);
        orbit.release();
        const double panned = orbit.cameraValue().targetX;
        orbit.press(Qt::RightButton, Qt::NoModifier, 0, 0);
        orbit.move(40, 0, Qt::NoModifier);
        QVERIFY(qFuzzyCompare(orbit.cameraValue().targetX, 2 * panned));
        orbit.release();
        orbit.press(Qt::LeftButton, Qt::ControlModifier, 0, 0);
        orbit.move(0, -100, Qt::ControlModifier); // up: closer
        QVERIFY(orbit.cameraValue().distance < 1);
        orbit.release();
        orbit.press(Qt::LeftButton, Qt::ControlModifier | Qt::ShiftModifier, 0, 0);
        orbit.move(0, -100, Qt::ControlModifier | Qt::ShiftModifier); // up: forward
        QVERIFY(orbit.cameraValue().targetZ > 0);
        orbit.release();
        // Alt+left is middle (Blender's Emulate 3 Button Mouse): an orbit.
        ViewOrbit alt;
        ready(alt);
        alt.press(Qt::LeftButton, Qt::AltModifier, 0, 0);
        alt.move(10, 0, Qt::AltModifier);
        QCOMPARE(alt.cameraValue().azimuth, -4.0);
        // Shift pressed during the orbit: a tenth of the speed from where it was pressed, without a jump.
        alt.move(20, 0, Qt::ShiftModifier);
        QVERIFY(qFuzzyCompare(alt.cameraValue().azimuth, -4.4));
        alt.move(30, 0, Qt::ShiftModifier);
        QVERIFY(qFuzzyCompare(alt.cameraValue().azimuth, -4.8));
        alt.release();
    }

    void escapePutsTheDragBackAndTheLimitsHold() {
        ViewOrbit orbit;
        ready(orbit);
        orbit.setLimits({{"elevation", QVariantList{-45, 60}}});
        QSignalSpy committed(&orbit, &ViewOrbit::committed);
        orbit.press(Qt::LeftButton, Qt::NoModifier, 0, 0);
        orbit.move(0, 1000, Qt::NoModifier);
        QCOMPARE(orbit.cameraValue().elevation, 60.0);
        orbit.cancel();
        QVERIFY(!orbit.dragging());
        QCOMPARE(orbit.cameraValue(), view3d::Camera{});
        QVERIFY(!orbit.release());
        QCOMPARE(committed.count(), 0);
        // The node's numbers read anew while a drag runs (an unrelated edit) are the ones it started from: the drag goes on.
        orbit.press(Qt::LeftButton, Qt::NoModifier, 0, 0);
        orbit.move(10, 0, Qt::NoModifier);
        orbit.setCamera({{"azimuth", 0}});
        QVERIFY(orbit.dragging());
        QCOMPARE(orbit.cameraValue().azimuth, -4.0);
        // Other numbers (a reset for a new photo, an undo) end it, and it is not committed.
        orbit.setCamera({{"azimuth", 77}});
        QVERIFY(!orbit.dragging());
        orbit.move(50, 0, Qt::NoModifier);
        QCOMPARE(orbit.cameraValue().azimuth, 77.0);
        QVERIFY(!orbit.release());
        QCOMPARE(committed.count(), 0);
    }

    // ---- a splat's pitched photo (spec 14.7) -------------------------------------------------

    void aPitchedSplatsDragStopsAtEachPoleAndComesStraightBack() {
        ViewOrbit orbit;
        pitched(orbit);
        drag(orbit, 0, 1000); // down raises: straight down at 90 - 40
        QCOMPARE(orbit.cameraValue().elevation, 50.0);
        drag(orbit, 0, -1);
        QCOMPARE(orbit.cameraValue().elevation, 49.6);
        drag(orbit, 0, -1000); // straight up at -90 - 40
        QCOMPARE(orbit.cameraValue().elevation, -130.0);
        drag(orbit, 0, 1);
        QCOMPARE(orbit.cameraValue().elevation, -129.6);
        // A typed number past the pole draws the pole: keys, a touchpad and a drag start there.
        const auto past = [&] { orbit.setCamera({{"elevation", 120.0}}); };
        past();
        QVERIFY(orbit.key(Qt::Key_F, Qt::NoModifier));
        QCOMPARE(orbit.cameraValue().elevation, 49.0);
        orbit.flush();
        past();
        QVERIFY(orbit.wheel(0, 0, -1, Qt::NoModifier, true));
        QCOMPARE(orbit.cameraValue().elevation, 49.6);
        orbit.flush();
        past();
        drag(orbit, 0, -1);
        QCOMPARE(orbit.cameraValue().elevation, 49.6);
    }

    // Both poles of any photo's pitch are inside Object to 3D's range.
    void objectTo3dsElevationReachesBothPolesOfAPitchedPhoto() {
        Model m;
        m.model->setDocument(objectGraph());
        QCOMPARE(m.model->viewCamera("view").value("limits").toMap().value("elevation").toList(), (QVariantList{-180.0, 180.0}));
    }

    // A typed Yaw or Pitch (the viewport's fields, the same numbers as a drag): one step, held where a drag is held.
    void aTypedAngleIsOneStepHeldWhereADragIsHeld() {
        ViewOrbit orbit;
        ready(orbit);
        orbit.setLimits({{"elevation", QVariantList{-45, 60}}});
        QSignalSpy committed(&orbit, &ViewOrbit::committed);
        QCOMPARE(orbit.setAngle("yaw", 190), -170.0); // wraps
        QCOMPARE(committed.count(), 1);
        QCOMPARE(orbit.setAngle("yaw", -170), -170.0); // nothing changed: no step
        QCOMPARE(committed.count(), 1);
        QCOMPARE(orbit.setAngle("pitch", 80), 60.0); // held at the node's limit
        QCOMPARE(orbit.setAngle("pitch", -100), -45.0);
        QCOMPARE(orbit.setAngle("pitch", std::nan("")), -45.0);
        QCOMPARE(orbit.setAngle("lens", 2), 0.0); // not an angle
        QCOMPARE(committed.count(), 3);
        QCOMPARE(orbit.cameraValue().azimuth, -170.0); // the other numbers stay
        QCOMPARE(orbit.cameraValue().lens, 1.0);
        // A drag goes on from what was typed, and typing is refused during it.
        orbit.press(Qt::LeftButton, Qt::NoModifier, 0, 0);
        orbit.move(-50, 0, Qt::NoModifier);
        QCOMPARE(orbit.setAngle("yaw", 0), orbit.angle("yaw"));
        orbit.release();
        QCOMPARE(orbit.angle("yaw"), -150.0);
    }

    void aTypedPitchStopsAtThePolesOfAPitchedPhoto() {
        ViewOrbit orbit;
        pitched(orbit);
        QCOMPARE(orbit.setAngle("pitch", 170), 50.0);   // straight down
        QCOMPARE(orbit.setAngle("pitch", -170), -130.0); // straight up
        QCOMPARE(orbit.setAngle("roll", 200), -160.0);
    }

    void aPitchedSplatTurnsOnItsOwnVerticalAndHomeIsThePhoto() {
        ViewOrbit orbit;
        pitched(orbit);
        const view3d::Source source = orbit.sourceValue();
        const view3d::Pose photo = view3d::pose(view3d::Camera{}, source);
        // Camera{} is the photo's: at the origin, looking 40 degrees down (y is down).
        QVERIFY(std::abs(photo.rotation[1][2] - std::sin(qDegreesToRadians(40.0))) < 1e-9);
        QVERIFY(std::abs(photo.rotation[0][2]) < 1e-9);
        drag(orbit, -50, 0);
        view3d::Camera expected;
        expected.azimuth = 20;
        QCOMPARE(orbit.cameraValue(), expected);
        // A turntable: the camera keeps its height and its tilt.
        const view3d::Pose turned = view3d::pose(orbit.cameraValue(), source);
        QVERIFY(std::abs(turned.centre[1] - photo.centre[1]) < 1e-9);
        QVERIFY(std::abs(turned.rotation[1][2] - photo.rotation[1][2]) < 1e-9);
        QVERIFY(orbit.key(Qt::Key_Home, Qt::NoModifier));
        QCOMPARE(orbit.cameraValue(), view3d::Camera{});
        // The numpad's views are the world's: level, straight down, straight up.
        const auto view = [&](int key, int modifiers) {
            orbit.key(key, modifiers | Qt::KeypadModifier);
            return orbit.cameraValue().elevation;
        };
        QCOMPARE(view(Qt::Key_1, Qt::NoModifier), -40.0);
        QCOMPARE(view(Qt::Key_7, Qt::NoModifier), 50.0);
        QCOMPARE(view(Qt::Key_7, Qt::ControlModifier), -130.0);
    }

    void aPitchedSplatsPanDollyAndStrafeFollowTheViewsOwnAxes() {
        ViewOrbit orbit;
        pitched(orbit);
        const view3d::Source source = orbit.sourceValue();
        const view3d::Pose photo = view3d::pose(view3d::Camera{}, source);
        // The new target seen from the starting camera: (right, down, forward) of it.
        const auto seen = [&] {
            const view3d::Vec3 target = view3d::target(orbit.cameraValue(), source);
            view3d::Vec3 out{};
            for (size_t k = 0; k < 3; ++k)
                for (size_t i = 0; i < 3; ++i)
                    out[k] += photo.rotation[i][k] * (target[i] - photo.centre[i]);
            return out;
        };
        drag(orbit, 0, 30, Qt::ShiftModifier); // a vertical pan keeps the depth
        view3d::Vec3 at = seen();
        QVERIFY(std::abs(at[0]) < 1e-9 && std::abs(at[2] - source.pivot) < 1e-9);
        QVERIFY(std::abs(at[1] + 30 * source.pivot / source.fy) < 1e-9); // the scene follows the pointer
        orbit.setCamera({});
        QVERIFY(orbit.key(Qt::Key_8, Qt::KeypadModifier | Qt::ControlModifier)); // strafe up
        at = seen();
        QVERIFY(std::abs(at[0]) < 1e-9 && at[1] < 0 && std::abs(at[2] - source.pivot) < 1e-9);
        orbit.flush();
        orbit.setCamera({});
        QVERIFY(orbit.key(Qt::Key_W, Qt::NoModifier)); // dolly: along the view
        at = seen();
        QVERIFY(std::abs(at[0]) < 1e-9 && std::abs(at[1]) < 1e-9 && at[2] > source.pivot);
    }

    // ---- the wheel and the keys ------------------------------------------------------------

    void theWheelZoomsAndATouchpadOrbits() {
        ViewOrbit orbit;
        ready(orbit);
        QSignalSpy committed(&orbit, &ViewOrbit::committed);
        QVERIFY(orbit.wheel(120, 0, 0, Qt::NoModifier, false)); // forward: closer
        QVERIFY(qFuzzyCompare(orbit.cameraValue().distance, 1 / 1.1));
        QVERIFY(orbit.stepped());
        QVERIFY(orbit.wheel(120, 0, 0, Qt::NoModifier, false));
        // A run of steps is one undo step, written after a pause or when the focus leaves.
        QCOMPARE(committed.count(), 0);
        orbit.flush();
        QCOMPARE(committed.count(), 1);
        // Two fingers orbit (Blender's trackpad), with Shift pan.
        orbit.wheel(0, 10, 0, Qt::NoModifier, true);
        QCOMPARE(orbit.cameraValue().azimuth, -4.0);
        orbit.wheel(0, 10, 0, Qt::ShiftModifier, true);
        QVERIFY(orbit.cameraValue().targetX != 0);
    }

    void anEditElsewhereKeepsStepsNotYetCommitted() {
        // Any edit of the document makes the face read the node's numbers anew and hand them back: the same numbers as the
        // last commit must not drop the keys or wheel turns of the last moment. Other numbers (an undo, a typed one) still win.
        ViewOrbit orbit;
        ready(orbit);
        orbit.setCamera({{"azimuth", 10.0}});
        QSignalSpy committed(&orbit, &ViewOrbit::committed);
        QVERIFY(orbit.key(Qt::Key_6, Qt::KeypadModifier));
        QCOMPARE(orbit.cameraValue().azimuth, 25.0);
        orbit.setCamera({{"azimuth", 10.0}}); // an unrelated edit: the node still holds 10
        QCOMPARE(orbit.cameraValue().azimuth, 25.0);
        orbit.flush();
        QCOMPARE(committed.count(), 1);
        QCOMPARE(committed.first().first().toMap().value("azimuth").toDouble(), 25.0);
        QVERIFY(orbit.key(Qt::Key_6, Qt::KeypadModifier));
        orbit.setCamera({{"azimuth", -30.0}}); // an undo: its numbers win and nothing is committed
        QCOMPARE(orbit.cameraValue().azimuth, -30.0);
        orbit.flush();
        QCOMPARE(committed.count(), 1);
    }

    void blendersNumpadAndTheOldViewersKeys() {
        ViewOrbit orbit;
        ready(orbit);
        const int keypad = Qt::KeypadModifier;
        QVERIFY(orbit.key(Qt::Key_6, keypad));
        QCOMPARE(orbit.cameraValue().azimuth, 15.0);
        QVERIFY(orbit.key(Qt::Key_8, keypad));
        QCOMPARE(orbit.cameraValue().elevation, 15.0);
        QVERIFY(orbit.key(Qt::Key_4, keypad | Qt::ShiftModifier)); // Shift+4: roll
        QCOMPARE(orbit.cameraValue().roll, -15.0);
        QVERIFY(orbit.key(Qt::Key_3, keypad)); // right view, level
        QCOMPARE(orbit.cameraValue().azimuth, 90.0);
        QCOMPARE(orbit.cameraValue().roll, 0.0);
        QVERIFY(orbit.key(Qt::Key_E, Qt::NoModifier));
        QCOMPARE(orbit.cameraValue().azimuth, 91.0);
        QVERIFY(orbit.key(Qt::Key_C, Qt::ShiftModifier)); // a tenth with Shift
        QVERIFY(qFuzzyCompare(orbit.cameraValue().roll, 0.1));
        QVERIFY(orbit.key(Qt::Key_W, Qt::NoModifier));
        QVERIFY(orbit.cameraValue().targetX < 0); // forward: the camera on the right looks along -x
        QVERIFY(orbit.key(Qt::Key_Home, Qt::ShiftModifier)); // level
        QCOMPARE(orbit.cameraValue().roll, 0.0);
        QVERIFY(orbit.key(Qt::Key_Home, Qt::NoModifier)); // the photo's own view
        QCOMPARE(orbit.cameraValue(), view3d::Camera{});
        // The window's keys stay the window's: Ctrl+S, Alt+letters, Ctrl+Z.
        QVERIFY(orbit.handles(Qt::Key_Q, Qt::NoModifier));
        QVERIFY(!orbit.handles(Qt::Key_S, Qt::ControlModifier));
        QVERIFY(!orbit.handles(Qt::Key_Z, Qt::ControlModifier));
        QVERIFY(!orbit.handles(Qt::Key_T, Qt::AltModifier));
        QVERIFY(!orbit.handles(Qt::Key_N, Qt::NoModifier));
    }

    // ---- the node ---------------------------------------------------------------------------

    void aNodeWithACloudOutputHasAViewport() {
        Model m;
        m.model->setDocument(graph());
        QVERIFY(m.model->isViewport("view"));
        QVERIFY(!m.model->isViewport("num"));
        QVERIFY(m.model->viewCamera("num").isEmpty());
        const QVariantMap values = m.model->viewCamera("view");
        QVERIFY(values.value("editable").toBool());
        const QVariantMap camera = values.value("camera").toMap();
        QCOMPARE(camera.value("azimuth").toDouble(), 10.0); // held
        QCOMPARE(camera.value("lens").toDouble(), 1.5);
        QCOMPARE(camera.value("distance").toDouble(), 1.0); // the default
        QCOMPARE(values.value("limits").toMap().value("elevation").toList(), (QVariantList{-45.0, 60.0}));
    }

    void aSettledCameraIsOneUndoStep() {
        Model m;
        m.model->setDocument(graph());
        const int before = m.model->undoStack()->count();
        QVERIFY(m.model->setViewCamera("view", {{"azimuth", -32.5}, {"elevation", 12}, {"lens", 1.5}, {"target_x", 0.1234567891}}));
        QCOMPARE(m.model->undoStack()->count(), before + 1);
        QCOMPARE(m.model->undoStack()->undoText(), QStringLiteral("Move view"));
        const QVariantMap camera = m.model->viewCamera("view").value("camera").toMap();
        QCOMPARE(camera.value("azimuth").toDouble(), -32.5);
        QCOMPARE(camera.value("elevation").toDouble(), 12.0);
        QCOMPARE(camera.value("target_x").toDouble(), 0.123457); // a millionth of a pivot depth
        // Nothing changed: no step.
        QVERIFY(!m.model->setViewCamera("view", camera));
        QCOMPARE(m.model->undoStack()->count(), before + 1);
        m.model->undoStack()->undo();
        QCOMPARE(m.model->viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 10.0);
    }

    void aLinkedNumberLocksTheView() {
        Model m;
        m.model->setDocument(graph(QStringLiteral(R"({"from": "num.value"})")));
        QVERIFY(!m.model->viewCamera("view").value("editable").toBool());
        QVERIFY(!m.model->setViewCamera("view", {{"elevation", 5}}));
    }

    // #1109: Render Splat passes its splat on, so its face is the viewport and a drag writes its own Yaw; a node whose camera comes
    // from a link (Select Splat Region's `camera`) has a view nobody can drag.
    void renderSplatIsAViewportAndALinkedCameraLocksIt() {
        Model m;
        const Result<Document> loaded = Document::load(R"({"fugue": 1, "graph": {"nodes": {
            "render": {"type": "fugue/render-splat", "version": "1.1.0", "inputs": {"azimuth": 10}},
            "select": {"type": "fugue/select-splat-region", "version": "1.1.0", "inputs": {"camera": {"from": "render.camera"}}},
            "free": {"type": "fugue/select-splat-region", "version": "1.1.0", "inputs": {"azimuth": 5}}
        }}, "layout": {"nodes": {"render": {"pos": [0, 0]}, "select": {"pos": [300, 0]}, "free": {"pos": [300, 300]}}}})");
        QVERIFY(loaded.ok());
        m.model->setDocument(loaded.value());
        QVERIFY(m.model->isViewport("render"));
        QVERIFY(m.model->viewCamera("render").value("editable").toBool());
        QVERIFY(m.model->setViewCamera("render", {{"azimuth", -40.0}, {"elevation", 12.0}}));
        QCOMPARE(m.model->viewCamera("render").value("camera").toMap().value("azimuth").toDouble(), -40.0);
        QVERIFY(m.model->isViewport("select"));
        QVERIFY(!m.model->viewCamera("select").value("editable").toBool());
        QVERIFY(!m.model->setViewCamera("select", {{"azimuth", 30.0}}));
        QVERIFY(m.model->viewCamera("free").value("editable").toBool()); // the same node with no camera linked is free
    }

    // #1109 follow-ups: a linked camera is drawn as it comes (the numbers and the window of the node that makes it, as it holds them),
    // not from the node's own numbers that the run ignores; and the window is told to the face to outline.
    void aLinkedCameraShowsTheNumbersItComesFromAndTheWindowIsTold() {
        Model m;
        const Result<Document> loaded = Document::load(R"({"fugue": 1, "graph": {"nodes": {
            "render": {"type": "fugue/render-splat", "version": "1.1.0", "inputs": {"azimuth": 10, "distance": 2, "x": 0.1, "w": 0.5}},
            "select": {"type": "fugue/select-splat-region", "version": "1.1.0", "inputs": {"camera": {"from": "render.camera"}, "azimuth": 99, "w": 1}}
        }}, "layout": {"nodes": {"render": {"pos": [0, 0]}, "select": {"pos": [300, 0]}}}})");
        QVERIFY(loaded.ok());
        m.model->setDocument(loaded.value());
        const QVariantMap own = m.model->viewCamera("render");
        QCOMPARE(own.value("window").toMap().value("x").toDouble(), 0.1);
        QCOMPARE(own.value("window").toMap().value("w").toDouble(), 0.5);
        const QVariantMap lent = m.model->viewCamera("select");
        QCOMPARE(lent.value("camera").toMap().value("azimuth").toDouble(), 10.0);
        QCOMPARE(lent.value("camera").toMap().value("distance").toDouble(), 2.0);
        QCOMPARE(lent.value("window").toMap().value("x").toDouble(), 0.1);
        QCOMPARE(lent.value("window").toMap().value("w").toDouble(), 0.5);
        QVERIFY(!lent.value("editable").toBool());
    }

    // #1109 follow-up: Select Splat Region's `mask` is painted on a view, no photo: a change of where it comes from resets no camera.
    void aMaskIsNoPhotoForTheCameraOfASplatNode() {
        Model m;
        QVERIFY(cameraPhotoInput(*m.registry.nodeType("fugue/select-splat-region")).isEmpty());
        QCOMPARE(cameraPhotoInput(*m.registry.nodeType("fugue/object-3d")), QStringLiteral("image"));
    }

    // ---- Select Splat Region's painted mask (#1110) ----

    static Document selectGraph(const QString &inputs) {
        const Result<Document> loaded = Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "render": {"type": "fugue/render-splat", "version": "1.1.0", "inputs": {"azimuth": 10}},
            "num": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 5}},
            "pick": {"type": "fugue/select-splat-region", "version": "1.2.0", "inputs": {%1}}
        }}, "layout": {"nodes": {"render": {"pos": [0, 0]}, "num": {"pos": [0, 300]}, "pick": {"pos": [300, 0]}}}})").arg(inputs).toUtf8());
        if (!loaded)
            qFatal("test graph: %s", qPrintable(loaded.error().message));
        return loaded.value();
    }
    static QString painted(const Model &m) { return m.model->viewCamera("pick").value("paint").toMap().value("path").toString(); }

    // Painting stores the mask as the node's own input in one undo step and leaves the camera numbers as they are; undo takes it back.
    void paintingStoresTheMaskAsOneStepAndLeavesTheCameraAlone() {
        Model m;
        m.model->setDocument(selectGraph(R"("azimuth": 5, "elevation": 7)"));
        QVERIFY(m.model->viewCamera("pick").value("paint").toMap().value("available").toBool());
        QVERIFY(painted(m).isEmpty());
        const int before = m.model->undoStack()->count();
        QVERIFY(m.model->setRegionMask("pick", "region-mask.png").isEmpty());
        QCOMPARE(m.model->undoStack()->count(), before + 1);
        QCOMPARE(m.model->undoStack()->undoText(), QStringLiteral("Paint mask"));
        QCOMPARE(painted(m), QStringLiteral("region-mask.png"));
        // The mask carries the view it was painted at (the camera and window numbers the node holds), in the same step.
        const QJsonObject seen = QJsonDocument::fromJson(m.model->document().graph.nodes.value("pick").inputs.value("painted_view").literal().toString().toUtf8()).object();
        QCOMPARE(seen.value("azimuth").toDouble(), 5.0);
        QCOMPARE(seen.value("elevation").toDouble(), 7.0);
        QCOMPARE(seen.value("w").toDouble(), 1.0);
        QCOMPARE(seen.value("distance").toDouble(), 1.0); // unset: the neutral number
        QCOMPARE(seen.keys().size(), 12);
        const QVariantMap camera = m.model->viewCamera("pick").value("camera").toMap();
        QCOMPARE(camera.value("azimuth").toDouble(), 5.0);
        QCOMPARE(camera.value("elevation").toDouble(), 7.0);
        QVERIFY(m.model->setRegionMask("pick", "region-mask.png").isEmpty()); // the same file: no step
        QCOMPARE(m.model->undoStack()->count(), before + 1);
        QVERIFY(m.model->setRegionMask("pick", QString()).isEmpty());
        QCOMPARE(m.model->undoStack()->undoText(), QStringLiteral("Clear mask"));
        QVERIFY(painted(m).isEmpty());
        QVERIFY(!m.model->document().graph.nodes.value("pick").inputs.contains("painted_view")); // cleared with it
        m.model->undoStack()->undo();
        QCOMPARE(painted(m), QStringLiteral("region-mask.png"));
        QVERIFY(m.model->document().graph.nodes.value("pick").inputs.contains("painted_view"));
        QVERIFY(!m.model->setRegionMask("render", "x.png").isEmpty()); // a node with no mask to paint says so
    }

    // #1112: a camera number stored outside the manifest's limits (a hand-edited document, the CLI) is held to the same view on the face
    // (ViewOrbit, with the limits the model hands it) and in the kernels (cameraOf), and the mask records the held numbers, which the run
    // reads again, so the check of `painted_view` compares the numbers of the view that is drawn.
    void aNumberOutsideTheLimitsIsTheSameViewOnTheFaceAndInTheRun() {
        Model m;
        m.model->setDocument(selectGraph(R"("azimuth": 5, "elevation": 150, "roll": 200, "distance": 9, "target_x": 3, "target_z": -7)"));
        const QVariantMap view = m.model->viewCamera("pick");
        ViewOrbit face;
        face.setLimits(view.value("limits").toMap());
        face.setCamera(view.value("camera").toMap());
        NodeContext run;
        run.type = m.registry.nodeType("fugue/select-splat-region");
        for (const InputSpec &spec : run.type->inputs)
            if (!spec.defaultValue.isUndefined())
                run.inputs.insert(spec.name, Value(spec.defaultValue));
        const Node held = m.model->document().graph.nodes.value("pick");
        for (auto it = held.inputs.cbegin(); it != held.inputs.cend(); ++it)
            run.inputs.insert(it.key(), Value(it->literal().toDouble()));
        const view3d::Camera drawn = nodes::cameraOf(run);
        QCOMPARE(drawn, face.cameraValue());
        QCOMPARE(drawn.distance, 5.0); // held at the manifest's limit, not at the widest the maths takes (20)
        QCOMPARE(drawn.elevation, 150.0); // and its elevation is the manifest's (180), not the maths' (90)
        QCOMPARE(drawn.targetX, 2.0);
        QCOMPARE(drawn.targetZ, -2.0);
        QCOMPARE(drawn.roll, -160.0);
        // The mask records those numbers, and the run reads the same ones back: no other view.
        QVERIFY(m.model->setRegionMask("pick", "region-mask.png").isEmpty());
        const QJsonObject seen = QJsonDocument::fromJson(m.model->document().graph.nodes.value("pick").inputs.value("painted_view").literal().toString().toUtf8()).object();
        QCOMPARE(seen.value("distance").toDouble(), 5.0);
        QCOMPARE(seen.value("roll").toDouble(), -160.0);
        QVERIFY(nodes::viewDifference(seen, nodes::viewNumbers(run)).isEmpty());
    }

    // The mask was painted on the view the numbers drew: a rotation, a typed number or a window takes it away in the same step, and Ctrl+Z gives both back.
    void movingTheViewOrChangingTheWindowTakesThePaintAwayInTheSameStep() {
        Model m;
        m.model->setDocument(selectGraph(R"("azimuth": 5, "painted": "region-mask.png")"));
        QCOMPARE(painted(m), QStringLiteral("region-mask.png"));
        const int before = m.model->undoStack()->count();
        QVERIFY(m.model->setViewCamera("pick", {{"azimuth", 30.0}}));
        QVERIFY(painted(m).isEmpty());
        QVERIFY(!m.model->document().graph.nodes.value("pick").inputs.contains("painted_view"));
        QCOMPARE(m.model->undoStack()->count(), before + 1);
        m.model->undoStack()->undo();
        QCOMPARE(painted(m), QStringLiteral("region-mask.png"));
        QCOMPARE(m.model->viewCamera("pick").value("camera").toMap().value("azimuth").toDouble(), 5.0);
        m.model->undoStack()->redo();
        QVERIFY(painted(m).isEmpty());
        // Typing the same number, or a number of the node that is no camera's, keeps the paint; a window number and a first value that is the default's too.
        QVERIFY(m.model->setRegionMask("pick", "again.png").isEmpty());
        QVERIFY(m.model->widgets()->setValue("pick", "azimuth", 30.0).isEmpty());
        QVERIFY(m.model->widgets()->setValue("pick", "feather", 9.0).isEmpty());
        QVERIFY(m.model->widgets()->setValue("pick", "x", 0.0).isEmpty()); // unset, so already 0
        QCOMPARE(painted(m), QStringLiteral("again.png"));
        QVERIFY(m.model->widgets()->setValue("pick", "w", 0.5).isEmpty());
        QVERIFY(painted(m).isEmpty());
        QVERIFY(!m.model->viewCamera("pick").value("paint").toMap().value("available").toBool()); // a part of the view: no painting
        QVERIFY(!m.model->viewCamera("pick").value("paint").toMap().value("hint").toString().isEmpty());
    }

    // The model never paints on a view it cannot see whole: a link (the paint, once made, stays: the run says it was painted from another
    // view), or a window of part of the view, refuse a new mask, and `window.whole` is the one rule that says whole.
    void aMaskIsNeverPaintedWhereTheViewIsNotKnown() {
        Model m;
        m.model->setDocument(selectGraph(R"("azimuth": 5)"));
        QVERIFY(m.model->viewCamera("pick").value("window").toMap().value("whole").toBool());
        QVERIFY(m.model->setRegionMask("pick", "a.png").isEmpty());
        QVERIFY(m.model->connectPorts("render", "camera", "pick", "camera")); // linked after painting
        QCOMPARE(painted(m), QStringLiteral("a.png")); // the link is no camera number's change: the run reports it
        QVERIFY(m.model->document().graph.nodes.value("pick").inputs.contains("painted_view"));
        QVERIFY(!m.model->viewCamera("pick").value("paint").toMap().value("available").toBool());
        // The hint offers what works, and says so only while there is a mask to clear; the path is what keeps the face's Clear button.
        QVERIFY(m.model->viewCamera("pick").value("paint").toMap().value("hint").toString().contains("clear the painted mask"));
        QCOMPARE(painted(m), QStringLiteral("a.png"));
        QVERIFY(!m.model->setRegionMask("pick", "b.png").isEmpty());
        QVERIFY(m.model->setRegionMask("pick", QString()).isEmpty()); // clearing is always allowed
        QVERIFY(!m.model->viewCamera("pick").value("paint").toMap().value("hint").toString().contains("clear the painted mask"));
        Model w;
        w.model->setDocument(selectGraph(R"("w": 0.5)"));
        QVERIFY(!w.model->viewCamera("pick").value("window").toMap().value("whole").toBool());
        QVERIFY(!w.model->setRegionMask("pick", "c.png").isEmpty());
    }

    // A linked window number is not known before a run: the window is not whole (the hint is right) and has nothing to outline.
    void aLinkedWindowNumberIsNotWholeAndHasNoOutline() {
        Model m;
        m.model->setDocument(selectGraph(R"("w": {"from": "num.value"})"));
        const QVariantMap window = m.model->viewCamera("pick").value("window").toMap();
        QVERIFY(!window.value("whole").toBool());
        QVERIFY(window.value("linked").toBool());
        Model free;
        free.model->setDocument(selectGraph(R"("w": 0.5)"));
        QVERIFY(!free.model->viewCamera("pick").value("window").toMap().contains("linked")); // a number held is outlined as before
    }

    // A linked mask, camera, camera number or window number turns the tools off (today's wiring keeps working), and a node with no `painted` has no paint.
    void aLinkedMaskCameraOrNumberTurnsThePaintToolsOff() {
        for (const QString linked : {R"("mask": {"from": "render.view"})", R"("camera": {"from": "render.camera"})", R"("elevation": {"from": "num.value"})", R"("x": {"from": "num.value"})", R"("h": {"from": "num.value"})"}) {
            Model m;
            m.model->setDocument(selectGraph(linked));
            const QVariantMap paint = m.model->viewCamera("pick").value("paint").toMap();
            QVERIFY2(!paint.isEmpty() && !paint.value("available").toBool(), qPrintable(linked));
            QVERIFY(!paint.value("hint").toString().isEmpty());
        }
        Model m;
        m.model->setDocument(selectGraph(R"("azimuth": 1)"));
        QVERIFY(m.model->viewCamera("render").value("paint").toMap().isEmpty());
        QCOMPARE(m.model->regionMaskSize(4000, 3000), QSize(1155, 866)); // the frame the node renders, a megapixel at the photo's shape
        QCOMPARE(m.model->regionMaskSize(640, 480), QSize(640, 480));
        QVERIFY(!m.model->regionMaskSize(0, 480).isValid());
    }

    // ---- Object to 3D: another photo is seen from its own view, in the step that brings it (fugue#952) ----

    void anotherPhotoResetsTheCameraOfObjectTo3dInTheSameStep() {
        Model m;
        m.model->setDocument(objectGraph());
        CanvasModel &canvas = *m.model;
        const auto input = [&](const char *name) { return canvas.document().graph.nodes.value("view").inputs.value(name); };
        const auto number = [&](const char *name) { return input(name).literal().toDouble(); };
        const auto moved = [&] { return number("azimuth") == 30 && number("elevation") == 10 && number("distance") == 1.4 && number("target_x") == 0.2; };
        const auto neutral = [&] { return number("azimuth") == 0 && number("elevation") == 0 && number("distance") == 1 && number("target_x") == 0; };
        QVERIFY(moved());
        // Settings and seeds upstream and on the node, and a run that shows another photo: nothing is reset.
        QCOMPARE(canvas.widgets()->setValue("scale", "megapixels", 2), QString());
        QCOMPARE(canvas.widgets()->setValue("view", "seed", 6), QString());
        canvas.setRunState("view", {{"state", "done"}, {"viewPhoto", "another"}, {"viewRun", 1}});
        QCoreApplication::processEvents();
        QVERIFY(moved());
        QCOMPARE(input("source").literal().toString(), QStringLiteral("old"));
        // The same photo by another way (the resize taken off the wire).
        QVERIFY(canvas.connectPorts("load", "image", "cut", "image"));
        QVERIFY(moved());
        // Another file in the Load Image that feeds it, through the group: one step, linked and untouched numbers left.
        const int steps = canvas.undoStack()->count();
        QCOMPARE(canvas.widgets()->setValue("load", "file", "inputs/fox.png"), QString());
        QVERIFY(neutral());
        QCOMPARE(input("lens").from().toString(), QStringLiteral("num.value"));
        QCOMPARE(number("seed"), 6.0);
        QCOMPARE(canvas.undoStack()->count(), steps + 1);
        QCOMPARE(canvas.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 0.0);
        // Undo brings the file and the camera back together; redo takes both again, and resets nothing of its own.
        canvas.undo();
        QVERIFY(moved());
        canvas.redo();
        QVERIFY(neutral());
        canvas.undo();
        // Another source linked into the photo's way.
        QVERIFY(canvas.connectPorts("other", "image", "cut", "image"));
        QVERIFY(neutral());
        canvas.undo();
        QVERIFY(moved());
        // Unlinked: no new photo, the camera stays; opening a document resets nothing.
        QVERIFY(canvas.disconnectInput("view", "image"));
        QVERIFY(moved());
        canvas.setDocument(objectGraph());
        QVERIFY(moved());
        QVERIFY(!canvas.canUndo());
    }

    // The same picture under another path (Save's "Move images") keeps the camera; other content does not. A path a Text node
    // gives counts as one typed.
    void aMovedPictureKeepsTheCameraOfObjectTo3d() {
        QTemporaryDir folder;
        QVERIFY(QDir(folder.path()).mkpath("inputs"));
        const auto write = [&](const QString &name, const char *content) {
            QFile file(folder.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(content) > 0;
        };
        QVERIFY(write("cat.png", "cat") && write("inputs/cat.png", "cat") && write("dog.png", "dog"));
        Model m;
        CanvasModel &canvas = *m.model;
        canvas.setWorkflowFileSource([&] { return folder.filePath("turn.fugue"); });
        Document document = objectGraph();
        document.graph.nodes["load"].inputs.insert("file", InputValue::literal(folder.filePath("cat.png")));
        canvas.setDocument(document);
        const auto azimuth = [&] { return canvas.document().graph.nodes.value("view").inputs.value("azimuth").literal().toDouble(); };
        Document moved = canvas.document();
        moved.graph.nodes["load"].inputs.insert("file", InputValue::literal("inputs/cat.png"));
        canvas.commitWhole(moved, "Move images");
        QCOMPARE(canvas.undoStack()->count(), 1);
        QCOMPARE(azimuth(), 30.0);
        Document linked = canvas.document();
        Node name;
        name.type = "fugue/text";
        name.version = Version{1, 0, 0};
        name.inputs.insert("text", InputValue::literal(folder.filePath("cat.png")));
        linked.graph.nodes.insert("name", name);
        linked.graph.nodes["load"].inputs.insert("file", InputValue::link({"name", "text"}));
        canvas.commitWhole(linked, "Link the name");
        QCOMPARE(azimuth(), 30.0);
        QCOMPARE(canvas.widgets()->setValue("name", "text", folder.filePath("dog.png")), QString());
        QCOMPARE(azimuth(), 0.0);
    }

    // A group that holds itself (a broken file) ends the walk.
    void aGroupInsideItselfDoesNotHangThePhotoWalk() {
        Model m;
        Document document = objectGraph();
        GroupDefinition &cut = document.groups["local/cut"];
        cut.nodes["alpha"].type = "local/cut";
        cut.outputs.first().from = {"alpha", "image"};
        QVERIFY(photoOrigin(document, m.registry, "view", "image").photos.isEmpty());
    }

    // ---- a new photo (owner, 2026-12-01: a new photo is not seen through the old one's camera) ----

    void aNewPhotoResetsTheCamera() {
        Model m;
        m.model->setDocument(photoGraph());
        CanvasModel &canvas = *m.model;
        const auto number = [&](const char *name) { return canvas.viewCamera("view").value("camera").toMap().value(name).toDouble(); };
        const auto source = [&] { return canvas.document().graph.nodes.value("view").inputs.value("source").literal().toString(); };
        const auto neutral = [&] {
            return number("azimuth") == 0 && number("elevation") == 0 && number("roll") == 0 && number("distance") == 1 && number("target_x") == 0
                   && number("target_y") == 0 && number("target_z") == 0 && number("lens") == 1;
        };
        // The photo of the cloud a run just made, as the run layer tells it; the reset comes on the next pass of the event loop.
        int run = 0;
        const auto made = [&](const QString &photo) { canvas.setRunState("view", {{"state", "done"}, {"viewPhoto", photo}, {"viewRun", ++run}}); };
        const auto see = [&](const QString &photo) {
            made(photo);
            QCoreApplication::processEvents();
        };
        // The first photo: the starting camera is kept and is that photo's from now on, with no undo step.
        see("aaa");
        QCOMPARE(number("azimuth"), 13.6);
        QCOMPARE(source(), QStringLiteral("aaa"));
        QVERIFY(!canvas.canUndo());
        // The same photo again (a rerun, a cache hit): kept.
        see("aaa");
        QCOMPARE(number("azimuth"), 13.6);
        // A live preview, a check: no cloud's photo, nothing.
        canvas.setRunState("view", {{"state", "running"}});
        QCoreApplication::processEvents();
        QCOMPARE(number("azimuth"), 13.6);
        // Another photo: every number neutral, one step, never inside the run event.
        made("bbb");
        QCOMPARE(number("azimuth"), 13.6);
        QVERIFY(!canvas.canUndo());
        QCoreApplication::processEvents();
        QVERIFY(neutral());
        QCOMPARE(source(), QStringLiteral("bbb"));
        QCOMPARE(canvas.undoStack()->count(), 1);
        QCOMPARE(canvas.undoText(), QStringLiteral("Reset view"));
        // Undo: the old camera, now this photo's (so the next run renders it too), and no reset until another photo comes.
        canvas.undo();
        QCOMPARE(number("azimuth"), 13.6);
        QCOMPARE(number("target_x"), 0.2);
        QCOMPARE(source(), QStringLiteral("bbb"));
        see("bbb");
        QCOMPARE(number("azimuth"), 13.6);
        see("ccc");
        QVERIFY(neutral());
        // A camera already at the photo's own view has nothing to reset: no step.
        const int steps = canvas.undoStack()->count();
        see("ddd");
        QCOMPARE(canvas.undoStack()->count(), steps);
        // A drag and a typed number write the photo in their own step.
        QVERIFY(canvas.setViewCamera("view", {{"azimuth", 25.0}}));
        QCOMPARE(source(), QStringLiteral("ddd"));
        QCOMPARE(canvas.undoStack()->count(), steps + 1);
        see("eee");
        QVERIFY(neutral());
        QCOMPARE(canvas.widgets()->setValue("view", "elevation", 12), QString());
        QCOMPARE(source(), QStringLiteral("eee"));
        QCOMPARE(canvas.undoStack()->count(), steps + 3);
        see("eee");
        QCOMPARE(number("elevation"), 12.0);
        // Typed while the photo is not known (a file reopened, another one just picked): the camera stays the recorded photo's, so it is
        // kept on that one and another one resets it (never seen through the old camera, owner).
        canvas.setRunState("view", {{"state", "stale"}});
        QCOMPARE(canvas.widgets()->setValue("view", "azimuth", 30), QString());
        QCOMPARE(source(), QStringLiteral("eee"));
        see("eee");
        QCOMPARE(number("azimuth"), 30.0);
        see("fff");
        QVERIFY(neutral());
        QCOMPARE(canvas.widgets()->setValue("view", "azimuth", 30), QString());
        // A linked number: nothing is reset, also after the link is made.
        QVERIFY(canvas.connectPorts("num", "value", "view", "lens"));
        see("ggg");
        QCOMPARE(number("azimuth"), 30.0);
        // A reset still to come is dropped when another document replaces this one first.
        QVERIFY(canvas.disconnectInput("view", "lens"));
        QCOMPARE(source(), QStringLiteral("ggg"));
        made("hhh");
        canvas.setDocument(photoGraph());
        QCoreApplication::processEvents();
        QCOMPARE(number("azimuth"), 13.6);
        QVERIFY(!canvas.canUndo());
    }

    // A step still open (a slider being dragged) ends as a step of its own before the first photo is recorded.
    void recordingTheFirstPhotoEndsAnOpenStep() {
        Model m;
        m.model->setDocument(photoGraph());
        CanvasModel &canvas = *m.model;
        canvas.setRunState("view", {{"viewPhoto", "aaa"}, {"viewRun", 1}});
        canvas.widgets()->begin("view", "azimuth");
        QVERIFY(canvas.widgets()->editing());
        QCOMPARE(canvas.widgets()->previewValue(21), QString());
        QCoreApplication::processEvents();
        QVERIFY(!canvas.widgets()->editing());
        QCOMPARE(canvas.undoStack()->count(), 1);
        QCOMPARE(canvas.document().graph.nodes.value("view").inputs.value("source").literal().toString(), QStringLiteral("aaa"));
        canvas.undo();
        QCOMPARE(canvas.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 13.6);
    }

    // Inside a group nothing is bound to a photo: one definition is every instance's.
    void insideAGroupNothingIsBoundToAPhoto() {
        Model m;
        const Result<Document> loaded = Document::load(R"({"fugue": 1,
            "groups": {"local/g": {"name": "G", "version": "1.0.0", "inputs": [], "outputs": [{"name": "view", "from": "view.view"}], "nodes": {
                "view": {"type": "fugue/view-3d", "version": "1.2.0", "inputs": {"azimuth": 13.6, "source": "old"}},
                "crop": {"type": "fugue/crop", "version": "1.1.0", "inputs": {"image": {"from": "view.view"}, "x": 20, "width": 40}}}}},
            "graph": {"nodes": {"one": {"type": "local/g", "version": "1.0.0"}, "two": {"type": "local/g", "version": "1.0.0"}}}})");
        QVERIFY(loaded.ok());
        CanvasModel &canvas = *m.model;
        canvas.setDocument(*loaded);
        QVERIFY(canvas.groups()->enterGroup("one"));
        const QByteArray before = QJsonDocument(canvas.document().toJson()).toJson();
        canvas.setRunState("view", {{"viewPhoto", "new"}, {"viewRun", 1}});
        canvas.setRunState("crop", {{"thumbnail", "t"}, {"thumbnailId", "p1"}, {"thumbnailSize", QSizeF(64, 48)}});
        canvas.setRunState("crop", {{"thumbnail", "t"}, {"thumbnailId", "p2"}, {"thumbnailSize", QSizeF(64, 48)}});
        QCoreApplication::processEvents();
        QCOMPARE(QJsonDocument(canvas.document().toJson()).toJson(), before);
        QVERIFY(!canvas.canUndo());
        QVERIFY(canvas.setViewCamera("view", {{"azimuth", 5.0}}));
        QVERIFY(canvas.setCropRect("crop", {{"x", 1}}));
        const QMap<QString, Node> nodes = canvas.document().groups.value("local/g").nodes;
        QCOMPARE(nodes.value("view").inputs.value("source").literal().toString(), QStringLiteral("old"));
        QVERIFY(!nodes.value("crop").inputs.contains("source"));
        // With no source either: not recorded.
        canvas.setRunState("view", {{"viewPhoto", "newer"}, {"viewRun", 2}});
        QCoreApplication::processEvents();
        QCOMPARE(canvas.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 5.0);
    }

    // ---- the frame's shape (owner, 2026-12-01) ----

    void theShapeIsTheNodesAndStaysThroughAReset() {
        Model m;
        m.model->setDocument(photoGraph());
        const auto shape = [&] { return m.model->viewCamera("view").value("shape").toMap(); };
        QCOMPARE(shape().value("aspect").toString(), QStringLiteral("photo"));
        QCOMPARE(m.model->widgets()->setValue("view", "aspect", "16:9"), QString());
        QCOMPARE(shape().value("aspect").toString(), QStringLiteral("16:9"));
        QCOMPARE(m.model->viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 13.6); // the camera stays
        m.model->setRunState("view", {{"viewPhoto", "aaa"}, {"viewRun", 1}});
        QCoreApplication::processEvents();
        m.model->setRunState("view", {{"viewPhoto", "bbb"}, {"viewRun", 2}});
        QCoreApplication::processEvents();
        QCOMPARE(m.model->viewCamera("view").value("camera").toMap().value("azimuth").toDouble(), 0.0);
        QCOMPARE(shape().value("aspect").toString(), QStringLiteral("16:9"));
        // A linked side of a custom shape is not known before a run: the photo's shape, then the size the last view had.
        QCOMPARE(m.model->widgets()->setValue("view", "aspect", "custom"), QString());
        QCOMPARE(shape().value("width").toInt(), 1024);
        QVERIFY(m.model->connectPorts("num", "value", "view", "width"));
        QVERIFY(shape().isEmpty());
        m.model->setRunState("view", {{"thumbnailSize", QSizeF(640, 360)}});
        QCOMPARE(shape(), (QVariantMap{{"aspect", "custom"}, {"width", 640}, {"height", 360}}));
    }

    void theViewDrawsTheFrameAskedFor() {
        QTemporaryDir dir;
        points::Cloud cloud;
        cloud.source = {200, 100, 180, 170, 100, 50, 4};
        cloud.xyz = {0.5f, -0.25f, 4.0f};
        cloud.rgb = {255, 128, 1};
        const QString path = dir.filePath("c.ply");
        QVERIFY(points::write(path.toStdString(), cloud, nullptr));
        PointCloudView view;
        view.setSource(path);
        QTRY_COMPARE(view.status(), QStringLiteral("ready"));
        QCOMPARE(view.sourceCamera().value("width").toInt(), 200);
        view.setShape({{"aspect", "custom"}, {"width", 300}, {"height", 600}});
        const QVariantMap frame = view.sourceCamera(); // the whole photo across it, at 1.5 times
        QCOMPARE(frame.value("width").toInt(), 300);
        QCOMPARE(frame.value("height").toInt(), 600);
        QCOMPARE(frame.value("fx").toDouble(), 270.0);
        QCOMPARE(frame.value("photoWidth").toDouble(), 300.0);
        QCOMPARE(frame.value("photoHeight").toDouble(), 150.0);
    }

    // ---- the cloud ---------------------------------------------------------------------------

    void theCloudIsReadIntoVertices() {
        QTemporaryDir dir;
        points::Cloud cloud;
        cloud.source = {200, 100, 180, 170, 100, 50, 4};
        cloud.xyz = {0.5f, -0.25f, 4.0f};
        cloud.rgb = {255, 128, 1};
        const QString path = dir.filePath("c.ply");
        QVERIFY(points::write(path.toStdString(), cloud, nullptr));
        const auto vertices = PointCloudView::load(path);
        QVERIFY(vertices->error.isEmpty());
        QCOMPARE(vertices->count, std::size_t(1));
        QCOMPARE(vertices->data[2], 4.0f);
        unsigned char rgba[4];
        std::memcpy(rgba, &vertices->data[3], 4);
        QVERIFY(rgba[0] == 255 && rgba[1] == 128 && rgba[2] == 1 && rgba[3] == 255);
        QVERIFY(!PointCloudView::load(dir.filePath("none.ply"))->error.isEmpty());
    }
};

QTEST_MAIN(TestViewportModel)
#include "test_viewport_model.moc"
