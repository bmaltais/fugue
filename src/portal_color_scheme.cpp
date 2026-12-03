#include "portal_color_scheme.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>

namespace fugue {

namespace {
const QString kService = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kInterface = QStringLiteral("org.freedesktop.portal.Settings");
const QString kNamespace = QStringLiteral("org.freedesktop.appearance");
const QString kKey = QStringLiteral("color-scheme");

// Read answers a variant holding a variant on older portals; ReadOne and the signal give the value itself.
Qt::ColorScheme schemeOf(QVariant value) {
    for (;;) {
        if (value.canConvert<QDBusVariant>())
            value = value.value<QDBusVariant>().variant();
        else if (value.canConvert<QDBusArgument>())
            value = value.value<QDBusArgument>().asVariant();
        else
            break;
    }
    bool ok = false;
    const uint number = value.toUInt(&ok);
    return ok ? PortalColorScheme::fromPortal(number) : Qt::ColorScheme::Unknown;
}
} // namespace

PortalColorScheme::PortalColorScheme(const QDBusConnection &bus, QObject *parent) : QObject(parent), m_bus(bus) {
    if (!m_bus.isConnected())
        return;
    m_bus.connect(kService, kPath, kInterface, QStringLiteral("SettingChanged"), this,
                  SLOT(onSettingChanged(QString, QString, QDBusVariant)));
    // A portal that starts after Fugue (or restarts) answers nothing until asked again.
    auto *watcher = new QDBusServiceWatcher(kService, m_bus, QDBusServiceWatcher::WatchForRegistration, this);
    connect(watcher, &QDBusServiceWatcher::serviceRegistered, this, [this] { read(QStringLiteral("ReadOne")); });
    read(QStringLiteral("ReadOne"));
}

Qt::ColorScheme PortalColorScheme::fromPortal(uint value) {
    return value == 1 ? Qt::ColorScheme::Dark : value == 2 ? Qt::ColorScheme::Light : Qt::ColorScheme::Unknown;
}

// ReadOne (portal Settings v2), then Read when the portal is older and has no ReadOne. The call waits on the bus,
// not on the event loop.
void PortalColorScheme::read(const QString &method) {
    auto message = QDBusMessage::createMethodCall(kService, kPath, kInterface, method);
    message << kNamespace << kKey;
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(message), this);
    const int seen = m_changes;
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, method, seen](QDBusPendingCallWatcher *done) {
        done->deleteLater();
        const QDBusPendingReply<QDBusVariant> reply = *done;
        if (reply.isError()) {
            if (method == QLatin1String("ReadOne"))
                read(QStringLiteral("Read"));
            return;
        }
        if (seen == m_changes) // a change announced meanwhile is newer than this answer
            set(schemeOf(reply.value().variant()));
    });
}

void PortalColorScheme::onSettingChanged(const QString &nameSpace, const QString &key, const QDBusVariant &value) {
    if (nameSpace != kNamespace || key != kKey)
        return;
    ++m_changes;
    set(schemeOf(value.variant()));
}

void PortalColorScheme::set(Qt::ColorScheme scheme) {
    if (scheme == m_scheme)
        return;
    m_scheme = scheme;
    emit schemeChanged(scheme);
}

} // namespace fugue
