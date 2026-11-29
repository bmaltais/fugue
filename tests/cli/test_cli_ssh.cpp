// A command of the real `fugue` that talks to an `ssh` provider (spec 8.7), and that it exits cleanly: the command line never runs an event
// loop to its end, so the ssh session's thread and the registry must be ended before the process leaves (a crash or a leftover ssh was the risk).
// The ssh is the fake of tests/engine (FUGUE_SSH): it links the tunnel to a server of this test and runs the real remote script.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "../engine/fake_http.h"
#include "../test_paths.h"

class TestCliSsh : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

    void write(const QString &relative, const QByteArray &bytes) {
        const QString path = m_dir.filePath(relative);
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(bytes);
    }

    // A zombie has ended: only a reaping parent is missing (a container's PID 1, `sleep infinity` without --init, never reaps). Its state, after the name, is Z.
    bool alive(const QString &pid) const {
        QFile file(QStringLiteral("/proc/%1/stat").arg(pid));
        if (pid.isEmpty() || !file.open(QIODevice::ReadOnly))
            return false;
        const QByteArray stat = file.readAll();
        return !stat.isEmpty() && !stat.mid(stat.lastIndexOf(')') + 2).startsWith('Z');
    }

private slots:
    void aCommandThatUsesAnSshHostExitsCleanlyAndLeavesNothingRunning() {
        QVERIFY(m_dir.isValid());
        QDir().mkpath(m_dir.filePath("run"));
        QFile::setPermissions(m_dir.filePath("run"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QDir().mkpath(m_dir.filePath("models"));
        fugue::test::FakeHttpServer server;
        QVERIFY(server.listenLocal(m_dir.filePath("srv.sock")));
        write("spark/target", m_dir.filePath("srv.sock").toUtf8());
        server.on("POST", "/fugue/v1/describe", [](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, R"({"protocol":1,"engine":"sdcpp","shares_filesystem":false,"capabilities":["latent.sample"],"operations":["models"],"host":"spark"})"};
        });
        server.on("POST", "/fugue/v1/models", [](const fugue::test::HttpRequest &) { return fugue::test::HttpResponse{200, R"({"models":[],"roots":[]})"}; });
        const QJsonObject provider{{"name", "spark"}, {"type", "ssh"}, {"address", "ssh://spark"},
                                   {"helper", QFINDTESTDATA("../engine/fake_ssh_helper.sh")}, {"models", m_dir.filePath("models")}};
        write("config/fugue/providers.json", QJsonDocument(QJsonObject{{"providers", QJsonArray{provider}}}).toJson());

        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.insert("XDG_CONFIG_HOME", m_dir.filePath("config"));
        env.insert("XDG_DATA_HOME", m_dir.filePath("data"));
        env.insert("XDG_STATE_HOME", m_dir.filePath("state"));
        env.insert("XDG_CACHE_HOME", m_dir.filePath("cache"));
        env.insert("XDG_RUNTIME_DIR", m_dir.filePath("run"));
        env.insert("HOME", m_dir.filePath("local"));
        env.insert("FUGUE_SSH", QFINDTESTDATA("../engine/fake_ssh.sh"));
        env.insert("FAKE_SSH_DIR", m_dir.path());
        process.setProcessEnvironment(env);
        process.setProcessChannelMode(QProcess::SeparateChannels);
        process.start(fugueBinary(), {"model", "list", "--refresh", "--host", "spark", "--json"});
        process.closeWriteChannel();
        // This test's own server answers from this event loop, so wait without blocking it.
        QVERIFY(QTest::qWaitFor([&] { return process.state() == QProcess::NotRunning; }, 30000));
        QCOMPARE(process.exitStatus(), QProcess::NormalExit); // not a crash at exit
        const QByteArray err = process.readAllStandardError();
        QVERIFY2(!err.contains("QProcess: Destroyed") && !err.contains("QObject::") && !err.contains("Segmentation"), err.constData());
        QVERIFY2(!server.requests().isEmpty(), "the command never reached the host through the tunnel");

        // Nothing is left: the helper on the host ended with the session, and its folders are gone.
        QString pid;
        for (const QString &name : QDir(m_dir.path()).entryList({"helper.*.log"}, QDir::Files)) {
            QFile file(m_dir.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            for (const QByteArray &line : file.readAll().split('\n'))
                if (line.startsWith("pid: "))
                    pid = QString::fromLatin1(line.mid(5)).trimmed();
        }
        QVERIFY2(!pid.isEmpty(), "the helper was never started");
        QTRY_VERIFY_WITH_TIMEOUT(!alive(pid), 5000);
        QVERIFY(QDir(m_dir.filePath("run/fugue")).entryList({"ssh-*"}, QDir::Dirs).isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(QDir(m_dir.filePath("spark/tmp")).entryList({"fugue-ssh.*"}, QDir::Dirs).isEmpty(), 5000);
    }
};

QTEST_MAIN(TestCliSsh)
#include "test_cli_ssh.moc"
