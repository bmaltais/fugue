#include "canvas/panorama_qml.h"

#include <QVector3D>

#include "engine/panorama_view.h"

namespace fugue {

double PanoramaGeometry::minFocal() const { return panorama::kMinFocal; }

double PanoramaGeometry::maxFocal() const { return panorama::kMaxFocal; }

double PanoramaGeometry::sensorHalfSide() const { return panorama::kSensorLongSide / 2; }

QStringList PanoramaGeometry::aspects() const { return panorama::aspectChoices(); }

int PanoramaGeometry::maxViews() const { return panorama::kMaxViews; }

QVariantMap PanoramaGeometry::axes(double yaw, double pitch, double roll) const {
    const panorama::Mat3 m = panorama::rotation({yaw, pitch, roll, panorama::kDefaultFocal});
    const auto column = [&m](int j) { return QVector3D(float(m[0][j]), float(m[1][j]), float(m[2][j])); };
    return {{"right", column(0)}, {"up", column(1)}, {"front", column(2)}};
}

double PanoramaGeometry::fieldOfView(double focal) const { return panorama::fieldOfView(focal); }

QSizeF PanoramaGeometry::ratio(const QString &aspect) const {
    const auto parsed = panorama::parseAspect(aspect);
    return parsed ? QSizeF((*parsed)[0], (*parsed)[1]) : QSizeF(0, 0);
}

} // namespace fugue
