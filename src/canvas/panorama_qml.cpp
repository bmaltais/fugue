#include "canvas/panorama_qml.h"

#include <QVector3D>

#include "engine/panorama_view.h"

namespace fugue {

QVariantMap panoramaViewMap(const panorama::View &view) {
    return {{"yaw", view.camera.yaw}, {"pitch", view.camera.pitch}, {"roll", view.camera.roll}, {"focal", view.camera.focal}, {"aspect", view.aspect}};
}

panorama::View panoramaViewOf(const QVariantMap &m) {
    panorama::View view;
    view.camera = {m.value("yaw").toDouble(), m.value("pitch").toDouble(), m.value("roll").toDouble(), m.value("focal", panorama::kDefaultFocal).toDouble()};
    if (m.contains("aspect"))
        view.aspect = m.value("aspect").toString();
    return view;
}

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

int PanoramaGeometry::matchedSide(double focal, int width) const { return panorama::matchedSide(focal, width); }

QSizeF PanoramaGeometry::ratio(const QString &aspect) const {
    const auto parsed = panorama::parseAspect(aspect);
    return parsed ? QSizeF((*parsed)[0], (*parsed)[1]) : QSizeF(0, 0);
}

QVariantList PanoramaGeometry::footprint(const QVariantMap &view) const {
    QVariantList lines;
    for (const QList<QPointF> &line : panorama::footprint(panoramaViewOf(view))) {
        QVariantList points;
        for (const QPointF &point : line)
            points.append(point);
        lines.append(QVariant::fromValue(points));
    }
    return lines;
}

QPointF PanoramaGeometry::spot(const QVariantMap &view, double fx, double fy) const { return panorama::spot(panoramaViewOf(view), fx, fy); }

int PanoramaGeometry::viewAt(const QVariantList &views, int selected, double u, double v) const {
    QList<panorama::View> list;
    for (const QVariant &view : views)
        list.append(panoramaViewOf(view.toMap()));
    return panorama::viewAt(list, selected, u, v);
}

QPointF PanoramaGeometry::centreAt(double u, double v) const { return panorama::centreAt(u, v); }

} // namespace fugue
