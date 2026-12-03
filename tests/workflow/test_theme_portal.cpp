// With no Omarchy theme and no color scheme from Qt (a bare Wayland compositor), Theme asks the XDG desktop portal
// (src/portal_color_scheme.h): org.freedesktop.appearance color-scheme, read with ReadOne (Read on an older portal) and
// followed by SettingChanged. A fake portal runs on a private session bus (dbus-daemon), so the real one is never asked;
// the test skips when dbus-daemon is not installed.

#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "portal_color_scheme.h"
#include "theme.h"

using namespace fugue;

namespace {
const QString kService = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kInterface = QStringLiteral("org.freedesktop.portal.Settings");
int connections = 0;

// org.freedesktop.portal.Settings as far as the color scheme goes. `oldPortal` has no ReadOne, and its Read wraps
// the value in a second variant, as portals before version 2 do.
class FakeSettings : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.Settings")
public:
    uint value = 0;
    bool oldPortal = false;

public slots:
    QDBusVariant ReadOne(const QString &, const QString &) {
        if (oldPortal) {
            sendErrorReply(QDBusError::UnknownMethod, QStringLiteral("no ReadOne"));
            return {};
        }
        return QDBusVariant(value);
    }
    QDBusVariant Read(const QString &, const QString &) {
        return QDBusVariant(oldPortal ? QVariant::fromValue(QDBusVariant(value)) : QVariant(value));
    }
};

// A fake portal on its own connection to the private bus, so the code under test talks to it over the wire. The
// connection is kept by name: a Qt connection closes (and gives its name back) only when no copy of it is alive.
struct FakePortal {
    explicit FakePortal(const QString &address, uint initial, bool old = false, bool listed = true)
        : name(QStringLiteral("fake-%1").arg(++connections)) {
        QDBusConnection::connectToBus(address, name);
        settings.value = initial;
        settings.oldPortal = old;
        QDBusConnection(name).registerObject(kPath, &settings, QDBusConnection::ExportAllSlots);
        if (listed)
            list();
    }
    ~FakePortal() { QDBusConnection::disconnectFromBus(name); }
    void list() { QVERIFY(QDBusConnection(name).registerService(kService)); }
    void change(uint value) {
        settings.value = value;
        auto signal = QDBusMessage::createSignal(kPath, kInterface, QStringLiteral("SettingChanged"));
        signal << QStringLiteral("org.freedesktop.appearance") << QStringLiteral("color-scheme")
               << QVariant::fromValue(QDBusVariant(value));
        QDBusConnection(name).send(signal);
    }
    QString name;
    FakeSettings settings;
};
} // namespace

class TestThemePortal : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    QProcess m_daemon;
    QString m_address;

    QDBusConnection client() { return QDBusConnection::connectToBus(m_address, QStringLiteral("client-%1").arg(++connections)); }
    bool write(const QString &path, const QByteArray &text) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    }

private slots:
    // The bus has no service directories: the system's own would start the real xdg-desktop-portal on it as soon as
    // the test asked for a portal that is not there.
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        const QString config = m_dir.filePath("bus.conf");
        QVERIFY(write(config, "<busconfig><type>session</type><listen>unix:dir=" + m_dir.path().toUtf8() + "</listen>"
                              "<auth>EXTERNAL</auth><policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/>"
                              "<allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>"));
        m_daemon.start("dbus-daemon", {"--config-file=" + config, "--nofork", "--print-address"});
        if (!m_daemon.waitForStarted() || !m_daemon.waitForReadyRead(5000))
            QSKIP("dbus-daemon is not available");
        m_address = QString::fromUtf8(m_daemon.readLine()).trimmed();
        QVERIFY(!m_address.isEmpty());
    }
    void cleanupTestCase() {
        m_daemon.terminate();
        m_daemon.waitForFinished(5000);
    }

    void portalValuesAreSchemes() {
        QCOMPARE(PortalColorScheme::fromPortal(0), Qt::ColorScheme::Unknown);
        QCOMPARE(PortalColorScheme::fromPortal(1), Qt::ColorScheme::Dark);
        QCOMPARE(PortalColorScheme::fromPortal(2), Qt::ColorScheme::Light);
        QCOMPARE(PortalColorScheme::fromPortal(7), Qt::ColorScheme::Unknown);
    }

    void aDarkPortalIsReadAfterStartAndFollowedLive() {
        FakePortal portal(m_address, 1);
        PortalColorScheme scheme(client());
        QCOMPARE(scheme.scheme(), Qt::ColorScheme::Unknown); // the answer is on its way, not waited for
        QSignalSpy changed(&scheme, &PortalColorScheme::schemeChanged);
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Dark);
        portal.change(2);
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Light);
        portal.change(1);
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Dark);
        portal.change(0);
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Unknown);
        QCOMPARE(changed.count(), 4);
    }

    void anOlderPortalIsReadWithRead() {
        FakePortal portal(m_address, 1, true);
        PortalColorScheme scheme(client());
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Dark);
        portal.change(2);
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Light);
    }

    void noPreferenceAndNoPortalAreNoAnswer() {
        {
            FakePortal portal(m_address, 0);
            PortalColorScheme scheme(client());
            QTest::qWait(300); // an answer that never comes cannot be waited for; the call is long done by now
            QCOMPARE(scheme.scheme(), Qt::ColorScheme::Unknown);
        }
        PortalColorScheme none(client());
        QTest::qWait(300);
        QCOMPARE(none.scheme(), Qt::ColorScheme::Unknown);
    }

    void aPortalThatStartsLaterIsReadWhenItAppears() {
        PortalColorScheme scheme(client());
        FakePortal portal(m_address, 1, false, false);
        QTest::qWait(100);
        QCOMPARE(scheme.scheme(), Qt::ColorScheme::Unknown);
        portal.list();
        QTRY_COMPARE(scheme.scheme(), Qt::ColorScheme::Dark);
    }

    void theFallbackPaletteFollowsThePortalWhenQtSaysNothing() {
        QTemporaryDir dir;
        FakePortal portal(m_address, 1);
        Theme theme(dir.path());
        QSignalSpy changed(&theme, &Theme::changed);
        theme.followPortal(client());
        QVERIFY(theme.light()); // light until the portal answers
        QTRY_VERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#0e0e10"));
        QCOMPARE(changed.count(), 1); // the palette switches once
        portal.change(2);
        QTRY_VERIFY(theme.light());
        QCOMPARE(theme.background(), QColor("#eff1f5"));
        portal.change(1);
        QTRY_VERIFY(!theme.light());
        portal.change(0);
        QTRY_VERIFY(theme.light());
    }

    void qtsOwnLightOrDarkWinsOverThePortal() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        theme.setPortalScheme(Qt::ColorScheme::Dark);
        QVERIFY(!theme.light()); // Qt says nothing
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QVERIFY(theme.light());
        theme.setPortalScheme(Qt::ColorScheme::Light);
        theme.setSystemScheme(Qt::ColorScheme::Dark);
        QVERIFY(!theme.light());
        theme.setSystemScheme(Qt::ColorScheme::Unknown); // Qt lets go: the portal (light) answers
        QVERIFY(theme.light());
        theme.setPortalScheme(Qt::ColorScheme::Unknown);
        QVERIFY(theme.light());
    }

    void anOmarchyThemeWinsOverQtAndThePortal() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"dark\"\nbackground = \"#101010\"\nforeground = \"#f0f0f0\"\n"));
        Theme theme(dir.path());
        QSignalSpy changed(&theme, &Theme::changed);
        theme.setPortalScheme(Qt::ColorScheme::Light);
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QVERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#101010"));
        QCOMPARE(changed.count(), 0);
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\nbackground = \"#fafafa\"\n"));
        theme.setSystemScheme(Qt::ColorScheme::Unknown);
        theme.setPortalScheme(Qt::ColorScheme::Dark);
        QTRY_VERIFY(theme.light());
        QCOMPARE(theme.background(), QColor("#fafafa"));
    }
};

QTEST_GUILESS_MAIN(TestThemePortal)
#include "test_theme_portal.moc"
