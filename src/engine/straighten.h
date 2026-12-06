#pragma once

// Straighten (#953): the maths of turning a picture by any angle and keeping the largest rectangle that has no empty corner.
// Pure numbers, no pixels and no window, so the Rotate node, the canvas overlay and the tests share one rule.
//
// An angle is in degrees, positive clockwise (as Rotate's quarter turns), and any value is accepted: only its sine and
// cosine are used. The picture is turned about its centre.

#include <QPointF>
#include <QSize>

namespace fugue::straighten {

// The angle, in degrees clockwise and in [-45, 45], that makes a line drawn from (x1, y1) to (x2, y2) (pixels, y down) level:
// along the nearest axis, the way Photoshop's Straighten and Lightroom's Angle tool read a line (a line near the vertical is
// made upright). 0 for a line of no length. The direction the line was drawn in does not matter.
double levelAngle(double x1, double y1, double x2, double y2);

// `angle` folded to (-180, 180].
double wrapped(double angle);

// The factor, in (0, 1], by which a rectangle of the picture's own shape, centred, shrinks to sit inside the picture turned by
// `angle` (1 at no turn; the largest such rectangle: Lightroom's Constrain Crop keeps the shape, and so does Photoshop's crop
// after Straighten). 0 for an empty picture.
double keepScale(QSize in, double angle);

// The size of that rectangle, each side rounded and at least 1 (never past the picture's own).
QSize keptSize(QSize in, double angle);

// The size of the smallest box that holds the whole turned picture, each side rounded up past a rounding error, at least 1.
QSize expandedSize(QSize in, double angle);

// The sine and cosine of an angle, worked out once for a loop over pixels.
struct Turn {
    double cos = 1;
    double sin = 0;
};
Turn turnOf(double angle);

// Where in the picture the centre of output pixel (x, y) comes from, for an output of `out` pixels whose centre is the turned
// picture's centre. Bilinear sampling reads around it. Outside [0, width] x [0, height] there is no picture.
QPointF sourcePoint(QSize in, QSize out, double angle, int x, int y);
QPointF sourcePoint(QSize in, QSize out, Turn turn, int x, int y);

} // namespace fugue::straighten
