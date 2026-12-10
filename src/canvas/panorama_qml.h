#pragma once

// engine/panorama_view.h for QML (spec 14.2): the camera's axes for the live look, the field of view and the shape of a frame, and the
// views' places on the panorama map (#1135: outlines, hit tests), so the face and its shader use the kernel's own maths. No state, so any
// QML may call it (PanoramaView.qml). A view is the map {yaw, pitch, roll, focal, aspect} the model's panoramaViews gives.

#include <QObject>
#include <QSizeF>
#include <QStringList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include "engine/panorama_view.h"

namespace fugue {

// A view as the map {yaw, pitch, roll, focal, aspect} QML and the model hold, and back (a missing key is the view's default).
QVariantMap panoramaViewMap(const panorama::View &view);
panorama::View panoramaViewOf(const QVariantMap &map);

class PanoramaGeometry : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(double minFocal READ minFocal CONSTANT)
    Q_PROPERTY(double maxFocal READ maxFocal CONSTANT)
    Q_PROPERTY(double sensorHalfSide READ sensorHalfSide CONSTANT)
    Q_PROPERTY(QStringList aspects READ aspects CONSTANT)
    Q_PROPERTY(int maxViews READ maxViews CONSTANT)

public:
    explicit PanoramaGeometry(QObject *parent = nullptr) : QObject(parent) {}

    double minFocal() const;
    double maxFocal() const;
    // Half the sensor's long side in millimetres: a frame's long side spans 2 atan(sensorHalfSide / focal).
    double sensorHalfSide() const;
    QStringList aspects() const;
    // The most views one node holds (panorama::kMaxViews).
    int maxViews() const;

    // The camera's right, up and front axes in the world's (the columns of panorama::rotation), as {right, up, front} of vector3d.
    Q_INVOKABLE QVariantMap axes(double yaw, double pitch, double roll) const;
    // The field of view in degrees along the frame's long side.
    Q_INVOKABLE double fieldOfView(double focal) const;
    // The long side a view of this focal length is cut at in Match the panorama mode, for a panorama `width` pixels wide (panorama::matchedSide).
    Q_INVOKABLE int matchedSide(double focal, int width) const;
    // "3:2" as across and down; (0, 0) for a text that is no aspect.
    Q_INVOKABLE QSizeF ratio(const QString &aspect) const;

    // The map (#1135). The edge of a view's frame on the picture, as lines of points (u, v) in 0..1 (panorama::footprint).
    Q_INVOKABLE QVariantList footprint(const QVariantMap &view) const;
    // Where the view's frame point (fx, fy) (-1..1; 0, 0 is the middle) is on the picture, as (u, v).
    Q_INVOKABLE QPointF spot(const QVariantMap &view, double fx, double fy) const;
    // The index of the view under (u, v) of `views` (a list of views), -1 for none (panorama::viewAt).
    Q_INVOKABLE int viewAt(const QVariantList &views, int selected, double u, double v) const;
    // The yaw and pitch that centre a view on (u, v), as (yaw, pitch).
    Q_INVOKABLE QPointF centreAt(double u, double v) const;
};

} // namespace fugue
