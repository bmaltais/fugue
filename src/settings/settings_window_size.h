#pragma once

// The size the Settings window had when it was last resized (#748), kept in a small file of the state folder, as the side panels
// keep their width (panels/side_panels.h): {"width", "height"}. Only the size: Wayland gives a program no way to place its window,
// so the position is the window manager's. Not settings.json: that file is what a person edits and shares, and a window's size is
// neither. SettingsWindow.qml makes one, opens at `width` x `height` (its own default when they are 0) and calls remember() after a
// resize.

#include <QObject>
#include <QString>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue {

class SettingsWindowSize : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // What the file held, kept between kMin and kMax; 0 when it holds nothing usable.
    Q_PROPERTY(int width READ width CONSTANT)
    Q_PROPERTY(int height READ height CONSTANT)

public:
    static constexpr int kMin = 200;
    static constexpr int kMax = 16000;

    // stateDir()/settings-window.json
    explicit SettingsWindowSize(QObject *parent = nullptr);
    explicit SettingsWindowSize(QString path, QObject *parent = nullptr);

    int width() const { return m_width; }
    int height() const { return m_height; }

    // Writes the size, unless it is the one already kept.
    Q_INVOKABLE void remember(int width, int height);

private:
    QString m_path;
    int m_width = 0;
    int m_height = 0;
};

} // namespace fugue
