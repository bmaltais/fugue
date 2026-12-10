#pragma once

// What the mouse, the wheel and the keys do to a 3D view (spec 14.6, the viewport on a node's face): Blender's
// navigation, with the owner's old GaussianViewer keys where Blender has none. The model side of
// ViewportView.qml: it knows nothing of items or nodes. The camera comes in through `camera` (the node's
// numbers as a map: azimuth, elevation, roll, distance, target_x, target_y, target_z, lens) and goes out
// through `cameraChanged` while it moves and `committed(camera)` once per gesture (one undo step): at the end of a
// drag, and half a second after the last key or wheel step of a run of them. The maths is engine/view_camera.h.
//
// Pointer: left or middle drag orbits, with Shift pans, with Ctrl zooms, with Ctrl+Shift dollies (Alt is ignored:
// Blender's Emulate 3 Button Mouse, Alt+left is middle). Right drag pans (the old viewer). Shift pressed during a
// drag that Shift did not start is precision, a tenth of the speed (Blender's transforms, the old viewer).
// Escape or a right press during a drag puts the camera back where the drag started (Blender).

#include "engine/view_camera.h"

#include <QObject>
#include <QPointF>
#include <QTimer>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue {

class ViewOrbit : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // The node's numbers. The same ones again while a gesture runs change nothing; other ones (an undo, a reset) end it, uncommitted.
    Q_PROPERTY(QVariantMap camera READ camera WRITE setCamera NOTIFY cameraChanged)
    // The photo's camera (points_file's header): {width, height, fx, fy, cx, cy, pivot}, and a splat's pitch.
    Q_PROPERTY(QVariantMap source READ source WRITE setSource NOTIFY sourceChanged)
    // The inputs' ranges: {azimuth: [min, max], elevation: [...], ...}; a name left out keeps the default.
    Q_PROPERTY(QVariantMap limits READ limits WRITE setLimits NOTIFY limitsChanged)
    // The width the view's frame takes on screen, in the item's pixels (a pan follows the pointer by it).
    Q_PROPERTY(qreal frameWidth READ frameWidth WRITE setFrameWidth NOTIFY frameWidthChanged)
    Q_PROPERTY(bool dragging READ dragging NOTIFY draggingChanged)
    // True while the last change was a step (a key, a wheel notch, a view): the item eases toward it.
    Q_PROPERTY(bool stepped READ stepped NOTIFY cameraChanged)
    // The camera's yaw and pitch in degrees (what the Yaw and Pitch fields read; a binding on them follows every change).
    Q_PROPERTY(qreal yaw READ yaw NOTIFY cameraChanged)
    Q_PROPERTY(qreal pitch READ pitch NOTIFY cameraChanged)

public:
    explicit ViewOrbit(QObject *parent = nullptr);

    static constexpr double kOrbitDegreesPerPixel = 0.4; // Blender's default orbit sensitivity
    static constexpr double kStepDegrees = 15;           // Blender's numpad step (Rotation Angle)
    static constexpr double kKeyDegrees = 1;             // Q/E, R/F, Z/C: one degree a press (a tenth with Shift)
    static constexpr double kKeyMove = 0.02;             // W/S, A/D: 2% of the distance a press
    static constexpr double kWheelFactor = 1.1;          // a notch: the distance over 1.1 (the canvas's zoom step)
    static constexpr double kPrecision = 0.1;
    static constexpr int kCommitDelayMs = 500;

    QVariantMap camera() const;
    void setCamera(const QVariantMap &camera);
    QVariantMap source() const { return m_sourceMap; }
    void setSource(const QVariantMap &source);
    QVariantMap limits() const { return m_limitsMap; }
    void setLimits(const QVariantMap &limits);
    qreal frameWidth() const { return m_frameWidth; }
    void setFrameWidth(qreal width);
    bool dragging() const { return m_mode != Mode::None; }
    bool stepped() const { return m_stepped; }
    qreal yaw() const { return m_camera.azimuth; }
    qreal pitch() const { return m_camera.elevation; }

    // A press of `button` (Qt::MouseButton) with `modifiers` (Qt::KeyboardModifiers) at (x, y); false when it
    // starts nothing (the caller lets it through).
    Q_INVOKABLE bool press(int button, int modifiers, qreal x, qreal y);
    Q_INVOKABLE void move(qreal x, qreal y, int modifiers);
    // The end of the drag: committed() when the camera moved. False when it was a click (nothing moved).
    Q_INVOKABLE bool release();
    Q_INVOKABLE void cancel();
    // A wheel: `angleY` in eighths of a degree (120 a notch), `pixelX/Y` a touchpad's, `touchpad` when the
    // scroll has a phase (12.3's rule). A mouse wheel zooms (Shift: a tenth of a step); a touchpad orbits, with
    // Shift pans, with Ctrl zooms (Blender's trackpad).
    Q_INVOKABLE bool wheel(qreal angleY, qreal pixelX, qreal pixelY, int modifiers, bool touchpad);
    // A pinch: the distance over `scale`.
    Q_INVOKABLE void pinch(qreal scale);
    // Whether the key is the viewport's (for ShortcutOverride, so the window's shortcuts stay quiet), and doing it.
    Q_INVOKABLE bool handles(int key, int modifiers) const;
    Q_INVOKABLE bool key(int key, int modifiers);
    // Home: the photo's own view. Level: roll back to 0.
    Q_INVOKABLE void reset();
    Q_INVOKABLE void level();
    // A number typed for one angle ("yaw": azimuth, "pitch": elevation, "roll"), in degrees: shown and committed at once as one
    // step, the other numbers as they are. Yaw and roll wrap, the pitch is held between the poles the view can reach (the
    // node's limits; a splat's, from its photo's pitch). Returns the number the camera has now, which is not what was asked
    // when it was held or wrapped; the old one when it is not a number or a drag is going on (0 for another name).
    Q_INVOKABLE qreal setAngle(const QString &which, qreal degrees);
    // The angle as a person reads it, the same names: yaw, pitch, roll.
    Q_INVOKABLE qreal angle(const QString &which) const;
    // Commits a run of steps now (focus leaving the view).
    Q_INVOKABLE void flush();

    // For tests and the item: the numbers as the maths takes them.
    view3d::Camera cameraValue() const { return m_camera; }
    view3d::Source sourceValue() const { return m_source; }
    view3d::Limits limitsValue() const { return m_limits; }

signals:
    void cameraChanged();
    void sourceChanged();
    void limitsChanged();
    void frameWidthChanged();
    void draggingChanged();
    void committed(const QVariantMap &camera);

private:
    enum class Mode { None, Orbit, Pan, Zoom, Dolly };
    // The limits a gesture moves in: the node's, narrowed to what the source can show (view3d::reachable). A number from
    // outside is held in the node's limits only: the source it is drawn with may change after it.
    view3d::Limits reach() const;
    // The camera held in reach(): what a gesture starts from, so its first step back from a pole is seen.
    view3d::Camera held() const;
    void show(const view3d::Camera &camera, bool step);
    // A step (key, wheel): shown at once, committed after a pause.
    void step(const view3d::Camera &camera);
    void dragTo(qreal x, qreal y);

    view3d::Camera m_camera;
    view3d::Source m_source;
    view3d::Limits m_limits;
    QVariantMap m_sourceMap, m_limitsMap;
    qreal m_frameWidth = 0;
    bool m_stepped = false;
    // The drag: how it started, and where it is measured from (moved when precision turns on or off, so the
    // change of speed does not jump).
    Mode m_mode = Mode::None;
    bool m_shiftChose = false;
    bool m_precise = false;
    QPointF m_anchor;
    view3d::Camera m_anchorCamera;
    view3d::Camera m_dragStart;
    QPointF m_last;
    // The camera last committed, so a run of steps commits once and only when it moved.
    view3d::Camera m_committed;
    QTimer m_commit;
};

// The node's input names, in the order of view3d::Camera.
QVariantMap cameraMap(const view3d::Camera &camera);
view3d::Camera cameraFrom(const QVariantMap &map, const view3d::Camera &base = {});
// The ranges as the canvas model hands them to a face ({azimuth: [min, max], ...}) as Limits: view3d::limitsFrom, the rule the kernels use too.
view3d::Limits limitsFromMap(const QVariantMap &limits);

} // namespace fugue
