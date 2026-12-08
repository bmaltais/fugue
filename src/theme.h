#pragma once

#include <QColor>
#include <QFileSystemWatcher>
#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include "look.h"
#include "portal_color_scheme.h"

// Follows the Omarchy theme live: its whole palette, whether it is light or
// dark, Hyprland's window rounding as radius, and the desktop text size. With no Omarchy theme the palette is Theme's
// own, light unless the system's color scheme says dark, and follows that scheme live.
//
// QML reads it as App.theme (qml_app.h). For all QML (the canvas
// included), use only these names and never a literal color or size:
//   background, panel, border, text, muted, accent, accentForeground, error
//                         semantic colors (panel is a surface raised from
//                         background, border a hairline on either, muted
//                         secondary text; all readable on light and dark)
//   portColor(type)       color of a port type ("text", "number", "boolean",
//                         "image", "video", "audio"; anything else, a declared
//                         type, gets "declared"); portColors is the whole map.
//                         Color is never the only signal (spec 12.6)
//   radius                Hyprland's window rounding in px; the canvas surfaces draw
//                         with look.corner and look.popupCorner instead, which follow
//                         the Corners slider (8 px at its default, #63, #467)
//   textSize              desktop base text size in px (12 by default);
//                         derive other sizes from it, e.g. textSize * 1.2
//   light                 true on a light theme
//   colors                the raw palette (red, green, selection, ...)
//   look                  the canvas look (look.h): node, wire, popup and overlay
//                         colors, sizes and shadows, for the canvas, node search
//                         and the `?` overlay
class Theme : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    Q_PROPERTY(QColor accent READ accent NOTIFY changed)
    Q_PROPERTY(QColor accentForeground READ accentForeground NOTIFY changed)
    Q_PROPERTY(QColor background READ background NOTIFY changed)
    Q_PROPERTY(QColor foreground READ foreground NOTIFY changed)
    Q_PROPERTY(QVariantMap colors READ colors NOTIFY changed)
    Q_PROPERTY(bool light READ light NOTIFY changed)
    Q_PROPERTY(int radius READ radius NOTIFY changed)
    Q_PROPERTY(int textSize READ textSize NOTIFY changed)
    Q_PROPERTY(QColor text READ foreground NOTIFY changed)
    Q_PROPERTY(QColor panel READ panel NOTIFY changed)
    Q_PROPERTY(QColor border READ border NOTIFY changed)
    Q_PROPERTY(QColor muted READ muted NOTIFY changed)
    Q_PROPERTY(QColor error READ error NOTIFY changed)
    Q_PROPERTY(QVariantMap portColors READ portColors NOTIFY changed)
    Q_PROPERTY(CanvasLook *look READ look CONSTANT)
    // The system's own colour scheme is dark (Qt's answer, else the portal's), whatever the Omarchy theme: the PhotoCraft panel follows
    // it when PhotoCraft's appearance is "system" (photocraft/photocraft_theme.h).
    Q_PROPERTY(bool systemDark READ systemDark NOTIFY systemSchemeChanged)

public:
    // Tests pass a temp directory, a fake hyprctl, and their own event socket.
    explicit Theme(const QString &currentDirectory = {}, QObject *parent = nullptr, const QString &hyprctl = {},
                   const QString &hyprlandEvents = {});
    ~Theme() override;

    QColor accent() const { return color("accent"); }
    QColor accentForeground() const;
    QColor background() const { return color("background"); }
    QColor foreground() const { return color("foreground"); }
    QVariantMap colors() const;
    bool light() const { return m_light; }
    int radius() const { return m_radius; }
    int textSize() const { return m_textSize; }
    QColor text() const { return foreground(); }
    QColor panel() const;
    QColor border() const;
    QColor muted() const;
    QColor error() const { return color("red"); }
    QVariantMap portColors() const;
    // A port type's color: the theme's, made distinct from the others and readable on a node
    // (docs/canvas-look.md 6.2).
    Q_INVOKABLE QColor portColor(const QString &type) const;
    CanvasLook *look() const { return m_look; }
    bool systemDark() const { return (m_scheme != Qt::ColorScheme::Unknown ? m_scheme : m_portalScheme) == Qt::ColorScheme::Dark; }
    // settings.json's look_corners slider and look_corners_omarchy (look::corners). Only the look
    // changes (and says so); Theme's own properties stay.
    void setCorners(double slider, bool followOmarchy);
    // settings.json's frost, 0 to 1: the look's `frost` (the kit's frosted controls read it).
    void setFrost(double frost);
    // settings.json's node_style: "compact" or "flat" (docs/canvas-look.md 20.14).
    void setNodeStyle(const QString &style);
    // settings.json's five look sliders (look_params.h) and the power user's look.json, which the look reads.
    void setLookSliders(const fugue::look::Sliders &sliders);
    void setLookFile(const QString &path);
    // The base parameters of a look preset (look_params.h loadPreset): under look.json and the sliders.
    void setLookPreset(const QVariantMap &params);
    // A straight sRGB blend, `toB` of the way from a to b.
    static QColor mix(const QColor &a, const QColor &b, double toB);

    struct Palette {
        QHash<QString, QColor> colors;
        bool light = false;
    };
    static Palette readThemeColors(const QString &path);
    // The system's color scheme, as QStyleHints reports it (Theme listens to it itself). Only the fallback palette follows
    // it; a platform that cannot be told a scheme (offscreen) lets tests set it here.
    void setSystemScheme(Qt::ColorScheme scheme);
    // The portal's answer, which counts only while the system's scheme is Unknown (a bare Wayland compositor: Qt has no
    // platform theme to ask). Theme asks the portal itself, over D-Bus, without waiting (followPortal); a test that
    // wants no bus sets the answer here.
    void setPortalScheme(Qt::ColorScheme scheme);
    void followPortal(const QDBusConnection &bus);
    // The palette used with no Omarchy theme: light when the system says light or says nothing, else dark.
    static Palette fallbackPalette(bool light);
    // `[font] base-size` of a shell.toml in px, or 0 when absent or not sane.
    static int readTextSize(const QString &path);

signals:
    void changed();
    void systemSchemeChanged();

private:
    QColor color(const QString &key) const;
    void reload();
    void refreshRounding();
    void refreshLook();
    void pushSliders(); // the look gets the sliders with the Corners position and the Omarchy scale applied

    QString m_directory;
    QString m_shellFile;
    int m_textSize = 12;
    QHash<QString, QColor> m_colors;
    bool m_light = false;
    Qt::ColorScheme m_scheme = Qt::ColorScheme::Unknown;       // QStyleHints', which wins when it says light or dark
    Qt::ColorScheme m_portalScheme = Qt::ColorScheme::Unknown; // the portal's, used only while m_scheme is Unknown
    fugue::PortalColorScheme *m_portal = nullptr;
    bool m_fallbackLight = false; // the fallback palette in use is the light one (no Omarchy theme, the system not dark)
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
    QString m_hyprctl;
    int m_radius = 0;
    double m_cornerSlider = 0.5;
    bool m_cornerFollow = false;
    fugue::look::Sliders m_sliders;
    bool m_roundingAgain = false;
    QProcess m_roundingProcess;
    QTimer m_roundingTimeout;
    QLocalSocket m_events;
    QTimer m_reconnect;
    QFileSystemWatcher m_eventsFolder;
    CanvasLook *m_look;
};
