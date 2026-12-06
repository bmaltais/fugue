#pragma once

// engine/straighten.h for QML (#953): the level angle of a line drawn on a picture and the rectangle Straighten keeps. No state, so any
// QML may call it (StraightenFrame.qml, a later tool or dialog).

#include <QObject>
#include <QSize>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue {

class StraightenGeometry : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit StraightenGeometry(QObject *parent = nullptr) : QObject(parent) {}

    // The angle in degrees clockwise (-45 to 45) that makes the line from (ax, ay) to (bx, by) level or upright (straighten::levelAngle).
    Q_INVOKABLE double levelAngle(double ax, double ay, double bx, double by) const;
    // The share of the picture's size the kept rectangle has at this angle (straighten::keepScale), 0 for an empty picture.
    Q_INVOKABLE double keepScale(const QSize &image, double angle) const;
};

} // namespace fugue
