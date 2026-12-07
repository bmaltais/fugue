#pragma once

// engine/frame_pick.h for QML: the Video Frame face's frame and position, by the rule the node's kernel uses. No state.

#include <QObject>
#include <QtQmlIntegration/qqmlintegration.h>

#include "engine/frame_pick.h"

namespace fugue {

class FramePick : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit FramePick(QObject *parent = nullptr) : QObject(parent) {}

    Q_INVOKABLE static qint64 count(qint64 frames, double duration, double fps) { return framepick::count(frames, duration, fps); }
    Q_INVOKABLE static qint64 at(double position, qint64 count) { return framepick::at(position, count); }
    Q_INVOKABLE static double position(qint64 frame, qint64 count) { return framepick::position(frame, count); }
    Q_INVOKABLE static double time(double frame, double fps) { return framepick::time(frame, fps); }
    Q_INVOKABLE static qint64 frameAt(double seconds, double fps, qint64 count) { return framepick::frameAt(seconds, fps, count); }
};

} // namespace fugue
