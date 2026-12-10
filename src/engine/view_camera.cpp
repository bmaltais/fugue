#include "engine/view_camera.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace fugue::view3d {

namespace {

constexpr double kPi = 3.14159265358979323846;

double radians(double degrees) { return degrees * kPi / 180.0; }

Mat3 multiply(const Mat3 &a, const Mat3 &b) {
    Mat3 out{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c];
    return out;
}

Vec3 column(const Mat3 &m, int c) { return {m[0][c], m[1][c], m[2][c]}; }

// Into (-180, 180].
double wrapped(double degrees) {
    double d = std::fmod(degrees, 360.0);
    if (d <= -180)
        d += 360;
    else if (d > 180)
        d -= 360;
    return d;
}

// An angle held in its limits; it wraps only when the limits are the whole circle, so a narrower range is never
// left by the far side.
double angleIn(double degrees, double low, double high) {
    if (high - low >= 360)
        return std::clamp(wrapped(degrees), low, high);
    return std::clamp(degrees, low, high);
}

// The camera with its target moved by `world` (in the photo's axes, cloud units).
Camera moveTarget(Camera camera, const Source &source, const Vec3 &world) {
    camera.targetX += world[0] / source.pivot;
    camera.targetY -= world[1] / source.pivot;
    camera.targetZ += world[2] / source.pivot;
    return camera;
}

} // namespace

Vec3 target(const Camera &camera, const Source &source) {
    return {camera.targetX * source.pivot, -camera.targetY * source.pivot, (1 + camera.targetZ) * source.pivot};
}

Pose pose(const Camera &camera, const Source &source) {
    const double a = radians(-camera.azimuth), r = radians(camera.roll);
    // The elevation from the photo's, held at straight up or down once the photo's pitch is in it (reachable()).
    const double e = radians(std::clamp(camera.elevation + source.pitch, -90.0, 90.0));
    const Mat3 ry{{{std::cos(a), 0, std::sin(a)}, {0, 1, 0}, {-std::sin(a), 0, std::cos(a)}}};
    const Mat3 rx{{{1, 0, 0}, {0, std::cos(e), std::sin(e)}, {0, -std::sin(e), std::cos(e)}}};
    const Mat3 rz{{{std::cos(r), -std::sin(r), 0}, {std::sin(r), std::cos(r), 0}, {0, 0, 1}}};
    Pose out;
    out.rotation = multiply(multiply(ry, rx), rz);
    const Vec3 t = target(camera, source);
    const double back = camera.distance * source.pivot;
    for (int i = 0; i < 3; ++i)
        out.centre[size_t(i)] = t[size_t(i)] - out.rotation[i][2] * back;
    return out;
}

Intrinsics intrinsics(const Camera &camera, const Source &source) {
    return {source.width, source.height, source.fx * camera.lens, source.fy * camera.lens, source.cx, source.cy};
}

std::optional<FrameSize> frameSize(int photoWidth, int photoHeight, const FrameShape &shape) {
    if (photoWidth <= 0 || photoHeight <= 0)
        return std::nullopt;
    if (shape.aspect == "custom")
        return FrameSize{std::clamp(shape.width, kMinViewSide, kMaxViewSide), std::clamp(shape.height, kMinViewSide, kMaxViewSide)};
    const double scale = std::min(1.0, std::sqrt(kMaxViewPixels / (double(photoWidth) * photoHeight)));
    const FrameSize photo{std::max(8, int(std::lround(photoWidth * scale))), std::max(8, int(std::lround(photoHeight * scale)))};
    if (shape.aspect == "photo")
        return photo;
    double across = 0, down = 0;
    int read = 0;
    if (std::sscanf(shape.aspect.c_str(), "%lf:%lf%n", &across, &down, &read) != 2 || read != int(shape.aspect.size()) || !(across > 0)
        || !(down > 0) || !std::isfinite(across / down))
        return std::nullopt;
    const auto side = [](double length) { return std::max(1, int(std::lround(length / kViewMultiple))) * kViewMultiple; };
    const double ratio = std::max(across, down) / std::min(across, down);
    const int longer = std::min(side(std::sqrt(double(photo.width) * photo.height * ratio)), kMaxViewSide);
    const int shorter = side(longer / ratio);
    return across >= down ? FrameSize{longer, shorter} : FrameSize{shorter, longer};
}

Source framed(const Source &photo, const FrameShape &shape) {
    const std::optional<FrameSize> size = shape.aspect == "photo" ? std::nullopt : frameSize(photo.width, photo.height, shape);
    if (!size || !photo.valid())
        return photo;
    // Photo pixels a frame pixel: the photo fits in the frame whole, its middle on the frame's.
    const double s = std::max(double(photo.width) / size->width, double(photo.height) / size->height);
    Source out = photo;
    out.width = size->width;
    out.height = size->height;
    out.fx = photo.fx / s;
    out.fy = photo.fy / s;
    out.cx = (photo.cx + 0.5 - photo.width / 2.0) / s + size->width / 2.0 - 0.5;
    out.cy = (photo.cy + 0.5 - photo.height / 2.0) / s + size->height / 2.0 - 0.5;
    out.spacing = photo.spacing / s;
    return out;
}

Source windowed(const Source &frame, const Window &window) {
    if (window.whole() || !(window.width > 0 && window.height > 0))
        return frame;
    // Pixel centres are on whole numbers, so the frame's left edge is at -0.5 and the window's at x * width - 0.5.
    Source out = frame;
    out.fx = frame.fx / window.width;
    out.fy = frame.fy / window.height;
    out.cx = (frame.cx + 0.5 - window.x * frame.width) / window.width - 0.5;
    out.cy = (frame.cy + 0.5 - window.y * frame.height) / window.height - 0.5;
    return out;
}

std::optional<Projected> project(const Pose &pose, const Intrinsics &view, const Vec3 &point) {
    const Vec3 d{point[0] - pose.centre[0], point[1] - pose.centre[1], point[2] - pose.centre[2]};
    Vec3 c{};
    for (int i = 0; i < 3; ++i) // R^T d
        c[size_t(i)] = pose.rotation[0][i] * d[0] + pose.rotation[1][i] * d[1] + pose.rotation[2][i] * d[2];
    if (c[2] <= 0)
        return std::nullopt;
    return Projected{view.fx * c[0] / c[2] + view.cx, view.fy * c[1] / c[2] + view.cy, c[2]};
}

Vec3 unproject(const Source &source, double u, double v, double z) {
    return {(u - source.cx) / source.fx * z, (v - source.cy) / source.fy * z, z};
}

std::array<double, 16> clipMatrix(const Camera &camera, const Source &source, double near, double far) {
    const Intrinsics k = intrinsics(camera, source);
    const double w = k.width, h = k.height;
    const double p[4][4] = {{2 * k.fx / w, 0, 2 * (k.cx + 0.5) / w - 1, 0},
                            {0, -2 * k.fy / h, 1 - 2 * (k.cy + 0.5) / h, 0},
                            {0, 0, (far + near) / (far - near), -2 * far * near / (far - near)},
                            {0, 0, 1, 0}};
    // The view matrix: [R^T | -R^T C].
    const Pose at = pose(camera, source);
    double v[4][4] = {};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c)
            v[r][c] = at.rotation[c][r];
        v[r][3] = -(at.rotation[0][r] * at.centre[0] + at.rotation[1][r] * at.centre[1] + at.rotation[2][r] * at.centre[2]);
    }
    v[3][3] = 1;
    std::array<double, 16> m{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            m[size_t(r * 4 + c)] = p[r][0] * v[0][c] + p[r][1] * v[1][c] + p[r][2] * v[2][c] + p[r][3] * v[3][c];
    return m;
}

double pointSize(const Camera &camera, const Source &source, double sourceZ, double viewZ, double frameWidth) {
    if (viewZ <= 0 || source.width <= 0)
        return 0;
    return sourceZ * camera.lens * source.spacing * (frameWidth / source.width) / viewZ;
}

Limits reachable(Limits limits, const Source &source) {
    limits.maxElevation = std::max(limits.minElevation, std::min(limits.maxElevation, 90 - source.pitch));
    limits.minElevation = std::min(limits.maxElevation, std::max(limits.minElevation, -90 - source.pitch));
    return limits;
}

Limits limitsFrom(const std::function<std::optional<std::pair<double, double>>(const std::string &name)> &range) {
    Limits l;
    const auto take = [&](const char *name, double &low, double &high) {
        const std::optional<std::pair<double, double>> r = range(name);
        if (r && std::isfinite(r->first) && std::isfinite(r->second) && r->first <= r->second) {
            low = r->first;
            high = r->second;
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
    return l;
}

Camera clamped(const Camera &camera, const Limits &limits) {
    Camera out = camera;
    out.azimuth = angleIn(camera.azimuth, limits.minAzimuth, limits.maxAzimuth);
    out.elevation = std::clamp(camera.elevation, limits.minElevation, limits.maxElevation);
    out.roll = angleIn(camera.roll, limits.minRoll, limits.maxRoll);
    out.distance = std::clamp(camera.distance, limits.minDistance, limits.maxDistance);
    out.targetX = std::clamp(camera.targetX, limits.minTarget, limits.maxTarget);
    out.targetY = std::clamp(camera.targetY, limits.minTarget, limits.maxTarget);
    out.targetZ = std::clamp(camera.targetZ, limits.minTarget, limits.maxTarget);
    out.lens = std::clamp(camera.lens, limits.minLens, limits.maxLens);
    return out;
}

Camera orbited(const Camera &from, double dx, double dy, double degreesPerPixel, const Limits &limits) {
    Camera out = from;
    out.azimuth = from.azimuth - dx * degreesPerPixel;
    out.elevation = from.elevation + dy * degreesPerPixel;
    return clamped(out, limits);
}

Camera panned(const Camera &from, const Source &source, double dx, double dy, double frameWidth, const Limits &limits) {
    if (!source.valid() || frameWidth <= 0)
        return from;
    // Cloud units per screen pixel at the target's depth.
    const double scale = frameWidth / source.width;
    const double depth = from.distance * source.pivot;
    const double perX = depth / (source.fx * from.lens * scale), perY = depth / (source.fy * from.lens * scale);
    const Pose at = pose(from, source);
    const Vec3 right = column(at.rotation, 0), down = column(at.rotation, 1);
    Vec3 move{};
    for (size_t i = 0; i < 3; ++i)
        move[i] = -dx * perX * right[i] - dy * perY * down[i];
    return clamped(moveTarget(from, source, move), limits);
}

Camera zoomed(const Camera &from, double factor, const Limits &limits) {
    Camera out = from;
    if (factor > 0)
        out.distance = from.distance * factor;
    return clamped(out, limits);
}

Camera dollied(const Camera &from, const Source &source, double amount, const Limits &limits) {
    const Vec3 forward = column(pose(from, source).rotation, 2);
    const double length = amount * from.distance * source.pivot;
    return clamped(moveTarget(from, source, {forward[0] * length, forward[1] * length, forward[2] * length}), limits);
}

Camera strafed(const Camera &from, const Source &source, double right, double up, const Limits &limits) {
    const Pose at = pose(from, source);
    const Vec3 r = column(at.rotation, 0), down = column(at.rotation, 1);
    const double scale = from.distance * source.pivot;
    Vec3 move{};
    for (size_t i = 0; i < 3; ++i)
        move[i] = (right * r[i] - up * down[i]) * scale;
    return clamped(moveTarget(from, source, move), limits);
}

Camera turned(const Camera &from, double azimuth, double elevation, double roll, const Limits &limits) {
    Camera out = from;
    out.azimuth += azimuth;
    out.elevation += elevation;
    out.roll += roll;
    return clamped(out, limits);
}

Camera facing(const Camera &from, const Source &source, Side side, const Limits &limits) {
    Camera out = from;
    out.roll = 0;
    out.elevation = -source.pitch; // level
    switch (side) {
    case Side::Front: out.azimuth = 0; break;
    case Side::Back: out.azimuth = 180; break;
    case Side::Right: out.azimuth = 90; break;
    case Side::Left: out.azimuth = -90; break;
    case Side::Top: out.azimuth = 0; out.elevation = 90 - source.pitch; break;
    case Side::Bottom: out.azimuth = 0; out.elevation = -90 - source.pitch; break;
    }
    return clamped(out, limits);
}

Camera smoothed(const Camera &from, const Camera &to, double t, bool *done) {
    const auto mix = [t](double a, double b) { return a + (b - a) * t; };
    Camera out;
    out.azimuth = from.azimuth + wrapped(to.azimuth - from.azimuth) * t;
    out.roll = from.roll + wrapped(to.roll - from.roll) * t;
    out.elevation = mix(from.elevation, to.elevation);
    out.distance = mix(from.distance, to.distance);
    out.targetX = mix(from.targetX, to.targetX);
    out.targetY = mix(from.targetY, to.targetY);
    out.targetZ = mix(from.targetZ, to.targetZ);
    out.lens = mix(from.lens, to.lens);
    const bool close = std::abs(wrapped(to.azimuth - out.azimuth)) < 0.01 && std::abs(wrapped(to.roll - out.roll)) < 0.01
                       && std::abs(to.elevation - out.elevation) < 0.01 && std::abs(to.distance - out.distance) < 1e-4
                       && std::abs(to.targetX - out.targetX) < 1e-4 && std::abs(to.targetY - out.targetY) < 1e-4
                       && std::abs(to.targetZ - out.targetZ) < 1e-4 && std::abs(to.lens - out.lens) < 1e-4;
    if (done)
        *done = close;
    return close ? to : out;
}

} // namespace fugue::view3d
