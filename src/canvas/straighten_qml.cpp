#include "canvas/straighten_qml.h"

#include "engine/straighten.h"

namespace fugue {

double StraightenGeometry::levelAngle(double ax, double ay, double bx, double by) const {
    return straighten::levelAngle(ax, ay, bx, by);
}

double StraightenGeometry::keepScale(const QSize &image, double angle) const {
    return straighten::keepScale(image, angle);
}

} // namespace fugue
