#include "canvas/view_orbit.h"

#include <cmath>
#include <optional>

using namespace fugue;
using namespace fugue::view3d;

namespace {

struct Field {
    const char *name;
    double Camera::*member;
};
const Field kFields[] = {{"azimuth", &Camera::azimuth},   {"elevation", &Camera::elevation}, {"roll", &Camera::roll},
                         {"distance", &Camera::distance}, {"target_x", &Camera::targetX},    {"target_y", &Camera::targetY},
                         {"target_z", &Camera::targetZ},  {"lens", &Camera::lens}};

std::optional<double> number(const QVariant &value) {
    bool ok = false;
    const double d = value.toDouble(&ok);
    return ok && std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
}

// The keys of the viewport (spec 14.6): what a key does to `from`, or nothing when it is not the viewport's.
std::optional<Camera> keyed(const Camera &from, const Source &source, const Limits &limits, int key, int modifiers) {
    const bool shift = modifiers & Qt::ShiftModifier, ctrl = modifiers & Qt::ControlModifier;
    const bool alt = modifiers & Qt::AltModifier, keypad = modifiers & Qt::KeypadModifier;
    if (alt || (modifiers & Qt::MetaModifier))
        return std::nullopt; // Alt and Super keys stay the window's
    const double step = ViewOrbit::kStepDegrees;
    if (keypad) {
        // Blender's numpad: 4 and 6 orbit sideways, 8 and 2 up and down, a step each; with Shift 4 and 6 roll;
        // with Ctrl they pan; 1, 3 and 7 front, right and top, with Ctrl back, left and bottom; + and - zoom;
        // 0 the photo's own view (Blender's camera view); . the target back on the middle of the picture.
        const double pan = 0.1;
        if (shift && key != Qt::Key_4 && key != Qt::Key_6)
            return std::nullopt;
        switch (key) {
        case Qt::Key_4: return shift ? turned(from, 0, 0, -step, limits) : ctrl ? strafed(from, source, -pan, 0, limits) : turned(from, -step, 0, 0, limits);
        case Qt::Key_6: return shift ? turned(from, 0, 0, step, limits) : ctrl ? strafed(from, source, pan, 0, limits) : turned(from, step, 0, 0, limits);
        case Qt::Key_8: return ctrl ? strafed(from, source, 0, pan, limits) : turned(from, 0, step, 0, limits);
        case Qt::Key_2: return ctrl ? strafed(from, source, 0, -pan, limits) : turned(from, 0, -step, 0, limits);
        case Qt::Key_1: return facing(from, source, ctrl ? Side::Back : Side::Front, limits);
        case Qt::Key_3: return facing(from, source, ctrl ? Side::Left : Side::Right, limits);
        case Qt::Key_7: return facing(from, source, ctrl ? Side::Bottom : Side::Top, limits);
        case Qt::Key_Plus:
            if (ctrl)
                return std::nullopt;
            return zoomed(from, 1 / 1.2, limits);
        case Qt::Key_Minus:
            if (ctrl)
                return std::nullopt;
            return zoomed(from, 1.2, limits);
        case Qt::Key_0:
            if (ctrl)
                return std::nullopt;
            return clamped(Camera{}, limits);
        case Qt::Key_Period:
        case Qt::Key_Comma: { // a keypad's decimal key is a comma in some layouts
            if (ctrl)
                return std::nullopt;
            Camera out = from;
            out.targetX = out.targetY = out.targetZ = 0;
            return clamped(out, limits);
        }
        default: break;
        }
    }
    if (key == Qt::Key_Home && !ctrl) {
        Camera out = from;
        out.roll = 0; // Shift+Home: level (Blender's Reset Roll has no key)
        return shift ? clamped(out, limits) : clamped(Camera{}, limits);
    }
    if (ctrl)
        return std::nullopt; // Ctrl+letter stays the window's (save, undo, copy)
    // The old viewer's keys, a small step a press, a tenth with Shift.
    const double scale = shift ? ViewOrbit::kPrecision : 1;
    const double turn = ViewOrbit::kKeyDegrees * scale, move = ViewOrbit::kKeyMove * scale;
    switch (key) {
    case Qt::Key_W: case Qt::Key_Up: return dollied(from, source, move, limits);
    case Qt::Key_S: case Qt::Key_Down: return dollied(from, source, -move, limits);
    case Qt::Key_A: case Qt::Key_Left: return strafed(from, source, -move, 0, limits);
    case Qt::Key_D: case Qt::Key_Right: return strafed(from, source, move, 0, limits);
    case Qt::Key_Q: return turned(from, -turn, 0, 0, limits);
    case Qt::Key_E: return turned(from, turn, 0, 0, limits);
    case Qt::Key_R: return turned(from, 0, turn, 0, limits);
    case Qt::Key_F: return turned(from, 0, -turn, 0, limits);
    case Qt::Key_Z: return turned(from, 0, 0, -turn, limits);
    case Qt::Key_C: return turned(from, 0, 0, turn, limits);
    default: return std::nullopt;
    }
}

} // namespace

QVariantMap fugue::cameraMap(const Camera &camera) {
    QVariantMap map;
    for (const Field &field : kFields)
        map.insert(QLatin1String(field.name), camera.*field.member);
    return map;
}

Camera fugue::cameraFrom(const QVariantMap &map, const Camera &base) {
    Camera camera = base;
    for (const Field &field : kFields)
        if (const auto value = number(map.value(QLatin1String(field.name))))
            camera.*field.member = *value;
    return camera;
}

ViewOrbit::ViewOrbit(QObject *parent) : QObject(parent) {
    m_commit.setSingleShot(true);
    m_commit.setInterval(kCommitDelayMs);
    connect(&m_commit, &QTimer::timeout, this, &ViewOrbit::flush);
}

QVariantMap ViewOrbit::camera() const { return cameraMap(m_camera); }

void ViewOrbit::setCamera(const QVariantMap &camera) {
    const Camera value = clamped(cameraFrom(camera), m_limits);
    // The numbers the drag started from again: an unrelated edit. Others (a reset for a new photo, an undo) end the drag, uncommitted.
    if (dragging()) {
        if (value == m_committed)
            return;
        m_mode = Mode::None;
        emit draggingChanged();
    }
    // The same numbers again while steps wait to be committed: an unrelated edit of the document made the face read them
    // anew. The steps stay and are committed as they would have been.
    if (m_commit.isActive() && value == m_committed)
        return;
    // A value from outside (an undo, a typed number) wins over a run of steps not yet committed.
    m_commit.stop();
    m_committed = value;
    show(value, true);
}

view3d::Limits ViewOrbit::reach() const { return view3d::reachable(m_limits, m_source); }

void ViewOrbit::setSource(const QVariantMap &source) {
    if (source == m_sourceMap)
        return;
    m_sourceMap = source;
    Source s;
    s.width = source.value("width").toInt();
    s.height = source.value("height").toInt();
    s.fx = source.value("fx").toDouble();
    s.fy = source.value("fy").toDouble();
    s.cx = source.value("cx").toDouble();
    s.cy = source.value("cy").toDouble();
    s.pivot = source.value("pivot", 1.0).toDouble();
    s.pitch = source.value("pitch").toDouble();
    m_source = s;
    emit sourceChanged();
}

void ViewOrbit::setLimits(const QVariantMap &limits) {
    if (limits == m_limitsMap)
        return;
    m_limitsMap = limits;
    Limits l;
    const auto take = [&](const char *name, double &low, double &high) {
        const QVariantList range = limits.value(QLatin1String(name)).toList();
        if (range.size() != 2)
            return;
        const auto a = number(range[0]), b = number(range[1]);
        if (a && b && *a <= *b) {
            low = *a;
            high = *b;
        }
    };
    take("azimuth", l.minAzimuth, l.maxAzimuth);
    take("elevation", l.minElevation, l.maxElevation);
    take("roll", l.minRoll, l.maxRoll);
    take("distance", l.minDistance, l.maxDistance);
    take("target_x", l.minTarget, l.maxTarget);
    take("lens", l.minLens, l.maxLens);
    l.minDistance = std::max(l.minDistance, 1e-3); // the camera never reaches its target
    l.minLens = std::max(l.minLens, 1e-3);
    m_limits = l;
    emit limitsChanged();
    show(clamped(m_camera, m_limits), false);
}

void ViewOrbit::setFrameWidth(qreal width) {
    if (qFuzzyCompare(width, m_frameWidth))
        return;
    m_frameWidth = width;
    emit frameWidthChanged();
}

void ViewOrbit::show(const Camera &camera, bool step) {
    if (camera == m_camera && step == m_stepped)
        return;
    m_camera = camera;
    m_stepped = step;
    emit cameraChanged();
}

Camera ViewOrbit::held() const { return clamped(m_camera, reach()); }

void ViewOrbit::step(const Camera &camera) {
    if (camera == m_camera)
        return;
    show(camera, true);
    m_commit.start();
}

bool ViewOrbit::press(int button, int modifiers, qreal x, qreal y) {
    if (dragging()) {
        // A right press during a drag cancels it (Blender); another button is ignored.
        if (button == Qt::RightButton)
            cancel();
        return true;
    }
    const bool shift = modifiers & Qt::ShiftModifier, ctrl = modifiers & Qt::ControlModifier;
    Mode mode = Mode::None;
    if (button == Qt::LeftButton || button == Qt::MiddleButton)
        mode = ctrl && shift ? Mode::Dolly : ctrl ? Mode::Zoom : shift ? Mode::Pan : Mode::Orbit;
    else if (button == Qt::RightButton)
        mode = Mode::Pan;
    if (mode == Mode::None)
        return false;
    flush(); // a run of steps before is its own undo step
    m_mode = mode;
    m_shiftChose = shift;
    m_precise = false;
    m_anchor = m_last = QPointF(x, y);
    m_dragStart = m_camera;
    m_anchorCamera = held(); // a number past the pole drags from the pole
    emit draggingChanged();
    return true;
}

void ViewOrbit::move(qreal x, qreal y, int modifiers) {
    if (!dragging())
        return;
    const bool precise = (modifiers & Qt::ShiftModifier) && !m_shiftChose;
    if (precise != m_precise) {
        // The speed changes from here: measure from here, so the view does not jump.
        m_precise = precise;
        m_anchor = m_last;
        m_anchorCamera = held();
    }
    m_last = QPointF(x, y);
    dragTo(x, y);
}

void ViewOrbit::dragTo(qreal x, qreal y) {
    const double speed = m_precise ? kPrecision : 1;
    const double dx = (x - m_anchor.x()) * speed, dy = (y - m_anchor.y()) * speed;
    Camera next = m_anchorCamera;
    switch (m_mode) {
    case Mode::Orbit: next = orbited(m_anchorCamera, dx, dy, kOrbitDegreesPerPixel, reach()); break;
    case Mode::Pan: next = panned(m_anchorCamera, m_source, dx, dy, m_frameWidth, reach()); break;
    case Mode::Zoom: next = zoomed(m_anchorCamera, std::exp(dy * 0.005), reach()); break; // down: further
    case Mode::Dolly: next = dollied(m_anchorCamera, m_source, -dy * 0.005, reach()); break; // up: forward
    case Mode::None: return;
    }
    show(next, false);
}

bool ViewOrbit::release() {
    if (!dragging())
        return false;
    m_mode = Mode::None;
    emit draggingChanged();
    if (m_camera == m_dragStart)
        return false;
    m_committed = m_camera;
    emit committed(cameraMap(m_camera));
    return true;
}

void ViewOrbit::cancel() {
    if (!dragging())
        return;
    m_mode = Mode::None;
    emit draggingChanged();
    show(m_dragStart, false);
}

bool ViewOrbit::wheel(qreal angleY, qreal pixelX, qreal pixelY, int modifiers, bool touchpad) {
    if (dragging())
        return true;
    const bool shift = modifiers & Qt::ShiftModifier, ctrl = modifiers & Qt::ControlModifier;
    if (touchpad) {
        // Blender's trackpad: two fingers orbit, with Shift pan, with Ctrl zoom.
        if (ctrl)
            step(zoomed(held(), std::exp(-pixelY * 0.01), reach()));
        else if (shift)
            step(panned(held(), m_source, pixelX, pixelY, m_frameWidth, reach()));
        else
            step(orbited(held(), pixelX, pixelY, kOrbitDegreesPerPixel, reach()));
        return true;
    }
    if (angleY == 0)
        return false;
    const double notches = angleY / 120.0 * (shift ? kPrecision : 1);
    step(zoomed(held(), std::pow(kWheelFactor, -notches), reach())); // forward: closer
    return true;
}

void ViewOrbit::pinch(qreal scale) {
    if (scale > 0 && !dragging())
        step(zoomed(held(), 1 / scale, reach()));
}

bool ViewOrbit::handles(int key, int modifiers) const {
    return keyed(held(), m_source, reach(), key, modifiers).has_value();
}

bool ViewOrbit::key(int key, int modifiers) {
    if (dragging())
        return false;
    const auto next = keyed(held(), m_source, reach(), key, modifiers);
    if (!next)
        return false;
    step(*next);
    return true;
}

void ViewOrbit::reset() {
    if (!dragging())
        step(clamped(Camera{}, reach()));
}

void ViewOrbit::level() {
    Camera out = held();
    out.roll = 0;
    if (!dragging())
        step(clamped(out, reach()));
}

qreal ViewOrbit::angle(const QString &which) const {
    if (which == QLatin1String("yaw"))
        return m_camera.azimuth;
    if (which == QLatin1String("pitch"))
        return m_camera.elevation;
    return which == QLatin1String("roll") ? m_camera.roll : 0;
}

qreal ViewOrbit::setAngle(const QString &which, qreal degrees) {
    if (dragging() || !std::isfinite(degrees))
        return angle(which);
    Camera out = held();
    if (which == QLatin1String("yaw"))
        out.azimuth = degrees;
    else if (which == QLatin1String("pitch"))
        out.elevation = degrees;
    else if (which == QLatin1String("roll"))
        out.roll = degrees;
    else
        return 0;
    step(clamped(out, reach()));
    flush();
    return angle(which);
}

void ViewOrbit::flush() {
    m_commit.stop();
    if (m_camera == m_committed)
        return;
    m_committed = m_camera;
    emit committed(cameraMap(m_camera));
}
