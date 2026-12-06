#include "engine/straighten.h"

#include <algorithm>
#include <cmath>

namespace fugue::straighten {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kToRadians = kPi / 180.0;
}

double wrapped(double angle) {
    double a = std::fmod(angle, 360.0);
    if (a > 180.0)
        a -= 360.0;
    else if (a <= -180.0)
        a += 360.0;
    return a;
}

double levelAngle(double x1, double y1, double x2, double y2) {
    const double dx = x2 - x1;
    const double dy = y2 - y1;
    if (dx == 0.0 && dy == 0.0)
        return 0.0;
    // The line's own angle clockwise from the right (y is down), folded to a line, not a direction: (-90, 90].
    double line = std::atan2(dy, dx) / kToRadians;
    if (line > 90.0)
        line -= 180.0;
    else if (line <= -90.0)
        line += 180.0;
    // Turning the picture by -line makes it level; a line nearer the vertical is turned upright instead.
    double turn = -line;
    if (turn > 45.0)
        turn -= 90.0;
    else if (turn < -45.0)
        turn += 90.0;
    return turn == 0.0 ? 0.0 : turn; // no negative zero
}

double keepScale(QSize in, double angle) {
    if (in.width() < 1 || in.height() < 1)
        return 0.0;
    const double radians = wrapped(angle) * kToRadians;
    const double c = std::abs(std::cos(radians));
    const double s = std::abs(std::sin(radians));
    const double w = in.width();
    const double h = in.height();
    // The kept rectangle's corners, turned back into the picture, must stay inside it: half-width a = k w / 2, half-height
    // b = k h / 2 need a c + b s <= w / 2 and a s + b c <= h / 2.
    const double byWidth = w / (w * c + h * s);
    const double byHeight = h / (w * s + h * c);
    return std::min({1.0, byWidth, byHeight});
}

QSize keptSize(QSize in, double angle) {
    const double k = keepScale(in, angle);
    if (k <= 0.0)
        return QSize(1, 1);
    // Rounded down by a hair first so a size that is exact stays so (1000 x 1000 at 0 degrees); never past the picture.
    const auto side = [k](int n) { return std::clamp(int(std::lround(n * k - 1e-9)), 1, n); };
    return QSize(side(in.width()), side(in.height()));
}

QSize expandedSize(QSize in, double angle) {
    if (in.width() < 1 || in.height() < 1)
        return QSize(1, 1);
    const double radians = wrapped(angle) * kToRadians;
    const double c = std::abs(std::cos(radians));
    const double s = std::abs(std::sin(radians));
    const auto side = [](double v) { return std::max(1, int(std::ceil(v - 1e-6))); };
    return QSize(side(in.width() * c + in.height() * s), side(in.width() * s + in.height() * c));
}

Turn turnOf(double angle) {
    const double radians = wrapped(angle) * kToRadians;
    return {std::cos(radians), std::sin(radians)};
}

QPointF sourcePoint(QSize in, QSize out, double angle, int x, int y) {
    return sourcePoint(in, out, turnOf(angle), x, y);
}

QPointF sourcePoint(QSize in, QSize out, Turn turn, int x, int y) {
    const double dx = x + 0.5 - out.width() / 2.0;
    const double dy = y + 0.5 - out.height() / 2.0;
    // The picture turned clockwise by `angle` moves an offset p to R(angle) p (y is down), so the source of d is R(-angle) d.
    return QPointF(in.width() / 2.0 + turn.cos * dx + turn.sin * dy, in.height() / 2.0 - turn.sin * dx + turn.cos * dy);
}

} // namespace fugue::straighten
