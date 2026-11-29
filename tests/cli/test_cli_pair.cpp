// `fugue pair` (spec 13.1, 13.6, #735) as the real binary. The engine's planning and running are in
// tests/engine/test_pairing.cpp; here: the options, and that with no terminal nothing is changed. The `ssh` on PATH is a script that
// runs the command in a scratch HOME: no test starts the real ssh.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject firstError() const { return json().value("errors").toArray().at(0).toObject(); }
};

} // namespace

class TestCliPair : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

    void script(const QString &name, const QString &body) {
        QFile file(m_dir.filePath("bin/" + name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(("#!/bin/sh\n" + body + "\n").toUtf8());
        file.close();
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    Outcome fugue(const QStringList &args) const {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.insert("XDG_CONFIG_HOME", m_dir.filePath("config"));
        env.insert("XDG_DATA_HOME", m_dir.filePath("data"));
        env.insert("XDG_STATE_HOME", m_dir.filePath("state"));
        env.insert("XDG_CACHE_HOME", m_dir.filePath("cache"));
        env.insert("HOME", m_dir.filePath("local"));
        env.insert("FAKE_HOST_HOME", m_dir.filePath("host"));
        env.insert("PATH", m_dir.filePath("bin") + ":" + env.value("PATH"));
        process.setProcessEnvironment(env);
        process.start(fugueBinary(), QStringList(args) << "--json");
        process.closeWriteChannel();
        Outcome outcome;
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
            return outcome;
        }
        outcome.exitCode = process.exitCode();
        outcome.out = process.readAllStandardOutput();
        return outcome;
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        QDir().mkpath(m_dir.filePath("bin"));
        QDir().mkpath(m_dir.filePath("host/models"));
        QDir().mkpath(m_dir.filePath("local"));
        // The last argument is the command ssh would hand to the host's shell.
        script("ssh", "HOME=\"$FAKE_HOST_HOME\" exec /bin/sh -s"); // the script comes on stdin, as to `ssh host /bin/sh -s`
        script("nvidia-smi", "echo 'Fake GPU'");
        script("tailscale", "echo 100.64.0.9");
        script("systemctl", "exit 0");
        script("loginctl", "echo Linger=no");
        script("nvcc", "echo nvcc");
        script("cmake", "echo cmake");
    }

    void badArgumentsAreUsageErrors() {
        for (const QStringList &args : {QStringList{"pair", "-oProxyCommand=x"}, QStringList{"pair", "a b"}, QStringList{"pair", "gx10", "--forget-key"},
                                        QStringList{"pair", "gx10", "--build", "--from-release"}, QStringList{"pair", "gx10", "--from-release", "--dirty"}, QStringList{"pair", "gx10", "--port", "99999"},
                                        QStringList{"pair", "gx10", "--remove", "--models", "/x"}}) {
            const Outcome outcome = fugue(args);
            QCOMPARE(outcome.exitCode, 1);
            QCOMPARE(outcome.firstError().value("code").toString(), QStringLiteral("usage"));
        }
    }

    void sshOptionsAreCheckedBeforeAnythingIsTouched() {
        for (const QStringList &args : {QStringList{"pair", "gx10", "--ssh", "--listen", "100.64.0.1"}, QStringList{"pair", "gx10", "--ssh", "--port", "9000"},
                                        QStringList{"pair", "gx10", "--ssh", "--key-file", "/k"}, QStringList{"pair", "gx10", "--jump", "bastion"},
                                        QStringList{"pair", "gx10", "--uninstall"}, QStringList{"pair", "gx10", "--ssh", "--jump", "-oProxyCommand=x"},
                                        QStringList{"pair", "gx10", "--ssh", "--remove", "--jump", "bastion"}, QStringList{"pair", "gx10", "--ssh", "--upgrade"}}) {
            const Outcome outcome = fugue(args);
            QCOMPARE(outcome.exitCode, 1);
            QCOMPARE(outcome.firstError().value("code").toString(), QStringLiteral("usage"));
        }
        QVERIFY(!QFileInfo::exists(m_dir.filePath("host/.local")));
    }

    void sshNeverOverwritesAProviderOfAnotherTypeAndTouchesNoHost() {
        QDir().mkpath(m_dir.filePath("config/fugue"));
        QFile file(m_dir.filePath("config/fugue/providers.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{\"providers\":[{\"name\":\"gx10\",\"type\":\"http\",\"address\":\"http://x:1\"}]}");
        file.close();
        const Outcome outcome = fugue({"pair", "gx10", "--ssh", "--from-release"});
        QCOMPARE(outcome.exitCode, 1);
        QCOMPARE(outcome.firstError().value("code").toString(), QStringLiteral("invalid_document"));
        QVERIFY(outcome.firstError().value("message").toString().contains(QStringLiteral("gx10")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("host/.local")));
        // --upgrade names an entry that does not exist.
        QFile::remove(m_dir.filePath("config/fugue/providers.json"));
        const Outcome upgrade = fugue({"pair", "gx10", "--ssh", "--upgrade"});
        QCOMPARE(upgrade.firstError().value("code").toString(), QStringLiteral("usage"));
        QVERIFY(upgrade.firstError().value("message").toString().contains(QStringLiteral("to upgrade")));
    }

    void withNoTerminalItAsksNothingAndChangesNothing() {
        const Outcome outcome = fugue({"pair", "gx10", "--build", "--dirty", "--models", m_dir.filePath("host/models")});
        QCOMPARE(outcome.exitCode, 1);
        const QJsonObject error = outcome.firstError();
        QCOMPARE(error.value("code").toString(), QStringLiteral("needs_confirmation"));
        QVERIFY(error.value("hint").toString().contains(QStringLiteral("bin/build-helper")));
        QVERIFY(error.value("hint").toString().contains(QStringLiteral("ExecStart=")));
        QVERIFY(error.value("hint").toString().contains(QStringLiteral("no flag answers")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("host/.local")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("host/.config")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("config/fugue/providers.json")));
    }

    void aReleaseNeedsTheChecksumsOfTheBuild() {
        const Outcome outcome = fugue({"pair", "gx10", "--from-release", "--models", m_dir.filePath("host/models")});
        QCOMPARE(outcome.exitCode, 1);
        QCOMPARE(outcome.firstError().value("code").toString(), QStringLiteral("usage"));
        QVERIFY(outcome.firstError().value("message").toString().contains(QStringLiteral("checksum")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("host/.local")));
    }

    void anUnreachableHostIsProviderUnreachable() {
        script("ssh", "echo 'ssh: connect to host gx10 port 22: Connection refused' >&2; exit 255");
        const Outcome outcome = fugue({"pair", "gx10", "--build", "--dirty"});
        QCOMPARE(outcome.exitCode, 1);
        QCOMPARE(outcome.firstError().value("code").toString(), QStringLiteral("provider_unreachable"));
        QVERIFY(outcome.firstError().value("hint").toString().contains(QStringLiteral("Connection refused")));
    }
};

QTEST_GUILESS_MAIN(TestCliPair)
#include "test_cli_pair.moc"
