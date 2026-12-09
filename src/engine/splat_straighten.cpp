#include "engine/splat_straighten.h"

#include "engine/splat_render.h"

#include <array>
#include <cmath>

namespace fugue::splats {

namespace {

constexpr double kPi = 3.14159265358979323846;

using Quat = std::array<double, 4>; // w, x, y, z

Quat multiply(const Quat &a, const Quat &b) {
    return {a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3], a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2],
            a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1], a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0]};
}

} // namespace

double tiltDegrees(const Cloud &saved, double yawDegrees) {
    if (!saved.whole())
        return 0;
    // upright() turns about y and moves along z: y is the file's, and z' = -x sin t + z cos t (the move does not change a spread).
    const double t = uprightTurn(yawDegrees);
    const double c = std::cos(t), s = std::sin(t);
    double weight = 0, meanY = 0, meanZ = 0;
    const auto uprightYz = [&](std::size_t i, double &y, double &z) {
        y = saved.xyz[i * 3 + 1];
        z = -s * saved.xyz[i * 3] + c * saved.xyz[i * 3 + 2];
        return std::isfinite(y) && std::isfinite(z) && saved.opacity[i] > 0;
    };
    double y = 0, z = 0;
    for (std::size_t i = 0; i < saved.count(); ++i)
        if (uprightYz(i, y, z)) {
            weight += saved.opacity[i];
            meanY += saved.opacity[i] * y;
            meanZ += saved.opacity[i] * z;
        }
    if (!(weight > 0))
        return 0;
    meanY /= weight;
    meanZ /= weight;
    double yy = 0, yz = 0, zz = 0;
    for (std::size_t i = 0; i < saved.count(); ++i)
        if (uprightYz(i, y, z)) {
            const double dy = y - meanY, dz = z - meanZ, w = saved.opacity[i];
            yy += w * dy * dy;
            yz += w * dy * dz;
            zz += w * dz * dz;
        }
    if (!(yy > 0 || zz > 0))
        return 0;
    // The principal axis of the 2 x 2 spread, direction (cos, sin) in (y, z) from the y axis; its end that points up (-y) has
    // `up` of the vertical and `away` of the depth.
    const double axis = 0.5 * std::atan2(2 * yz, yy - zz);
    double up = std::cos(axis), away = -std::sin(axis);
    if (up < 0) { // that end points down: take the other
        up = -up;
        away = -away;
    }
    return std::atan2(away, up) * 180.0 / kPi;
}

Cloud leanBy(const Cloud &saved, double yawDegrees, double degrees) {
    Cloud out = saved;
    if (!saved.whole())
        return out;
    // Rs = U^T Rx(a) U as a quaternion: U is (cos t/2, 0, sin t/2, 0), Rx(a) is (cos a/2, sin a/2, 0, 0), y' = y cos a - z sin a.
    const double t = uprightTurn(yawDegrees), a = degrees * kPi / 180.0;
    const Quat turn{std::cos(t / 2), 0, std::sin(t / 2), 0}, turnBack{turn[0], 0, -turn[2], 0};
    const Quat tilt{std::cos(a / 2), std::sin(a / 2), 0, 0};
    const Quat rs = multiply(multiply(turnBack, tilt), turn);
    // Its matrix, for the centres.
    const double w = rs[0], x = rs[1], y = rs[2], z = rs[3];
    const double m[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                            {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                            {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}};
    for (std::size_t i = 0; i < saved.count(); ++i) {
        const double p[3] = {saved.xyz[i * 3], saved.xyz[i * 3 + 1], saved.xyz[i * 3 + 2]};
        for (int row = 0; row < 3; ++row)
            out.xyz[i * 3 + row] = float(m[row][0] * p[0] + m[row][1] * p[1] + m[row][2] * p[2]);
        const Quat q = multiply(rs, {saved.rotation[i * 4], saved.rotation[i * 4 + 1], saved.rotation[i * 4 + 2], saved.rotation[i * 4 + 3]});
        for (int k = 0; k < 4; ++k)
            out.rotation[i * 4 + k] = float(q[k]);
    }
    return out;
}

} // namespace fugue::splats
