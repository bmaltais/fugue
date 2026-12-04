#pragma once

// A hex layout color on the canvas (#52, spec 4.5): what the color picker's canvas caller needs.
// The picker itself knows none of this; node and Frame coloring is its first caller
// (src/canvas/LayoutColorPicker.qml).

#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

class CanvasModel;

namespace fugue {

class LayoutColors : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")

public:
    explicit LayoutColors(CanvasModel &canvas, QObject *parent = nullptr) : QObject(parent), m_canvas(canvas) {}

    // `target` is what applyLayoutColor (menu_commands.h) takes. Gives it the color `hex` (any form
    // normalizeHex takes) as one undo step. False, with nothing changed, when it is not one.
    Q_INVOKABLE bool apply(const QString &hex, const QVariantMap &target = QVariantMap());
    // The hex color of `target`, or of the first selected node, now; empty when it has a theme
    // role or none, so the picker knows where to start.
    Q_INVOKABLE QString current(const QVariantMap &target = QVariantMap()) const;

private:
    CanvasModel &m_canvas;
};

} // namespace fugue
