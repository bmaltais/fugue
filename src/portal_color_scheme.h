#pragma once

#include <QDBusConnection>
#include <QObject>
#include <Qt>

class QDBusVariant;

namespace fugue {

// The desktop's light or dark as the XDG desktop portal tells it (org.freedesktop.appearance, color-scheme: 0 no
// preference, 1 dark, 2 light). Qt reports Unknown on a bare Wayland compositor (Hyprland or sway with no platform
// theme) even when the portal knows, so Theme asks the portal itself when Qt has no answer.
//
// All calls are asynchronous: the first answer lands after the window shows. The scheme is Unknown until then, and
// stays Unknown with no portal, an error, or "no preference". SettingChanged is followed live, and a portal that
// appears on the bus later is read when it does.
class PortalColorScheme : public QObject {
    Q_OBJECT

public:
    explicit PortalColorScheme(const QDBusConnection &bus, QObject *parent = nullptr);

    Qt::ColorScheme scheme() const { return m_scheme; }
    // The portal's value as a scheme: 1 dark, 2 light, anything else Unknown.
    static Qt::ColorScheme fromPortal(uint value);

signals:
    void schemeChanged(Qt::ColorScheme scheme);

private slots:
    void onSettingChanged(const QString &nameSpace, const QString &key, const QDBusVariant &value);

private:
    void read(const QString &method);
    void set(Qt::ColorScheme scheme);

    QDBusConnection m_bus;
    Qt::ColorScheme m_scheme = Qt::ColorScheme::Unknown;
    int m_changes = 0; // changes announced so far: a reply that left before one is stale
};

} // namespace fugue
