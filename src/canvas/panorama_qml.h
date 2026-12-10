#pragma once

// engine/panorama_view.h for QML (spec 14.2): the camera's axes for the live look, the field of view and the shape of a frame,
// so the face and its shader use the kernel's own maths. No state, so any QML may call it (PanoramaView.qml).

#include <QObject>
#include <QSizeF>
#include <QStringList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue {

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
    // "3:2" as across and down; (0, 0) for a text that is no aspect.
    Q_INVOKABLE QSizeF ratio(const QString &aspect) const;
};

} // namespace fugue
