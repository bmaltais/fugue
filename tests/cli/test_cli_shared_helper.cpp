// The helper a command-line call leaves for the next one (spec 8.10, engine/shared_helper.h), through the real command line: two
// `fugue run` calls are two processes (each with a worker of its own), and the second finds the helper the first started, warm. It ends
// itself after its idle timeout; a call with FUGUE_HELPER_PER_PROCESS set keeps today's way and leaves nothing.
//
// Seam: the `fugue` command line as subprocesses (fugue_with_fakes: the real CLI, queue, worker and HelperProvider, with a fake node whose
// job goes to "This machine") against the fake helper in its socket mode (tests/helper_support/fake_fugue_helper.cpp).

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include <csignal>
#include <memory>

#include "../test_paths.h"
#include "engine/shared_helper.h"

using namespace fugue;

class TestCliSharedHelper : public QObject {
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_dir; // one per test: the result cache and the helper's log are the test's

    QString path(const QString &name) const { return m_dir->filePath(name); }
    QString log() const { return path("helper.log"); }

    void write(const QString &file, const QByteArray &bytes) const {
        QDir().mkpath(QFileInfo(file).path());
        QFile handle(file);
        QVERIFY2(handle.open(QIODevice::WriteOnly), qPrintable(file));
        handle.write(bytes);
    }

    QStringList lines() const {
        QFile file(log());
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts) : QStringList();
    }
    QList<qint64> helperPids() const {
        QList<qint64> pids;
        for (const QString &line : lines().filter(QRegularExpression("^start ")))
            pids << line.mid(6).toLongLong();
        return pids;
    }

    QProcessEnvironment environment(bool perProcess) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.remove("DISPLAY");
        env.remove("WAYLAND_DISPLAY");
        env.insert("XDG_CACHE_HOME", path("cache"));
        env.insert("XDG_STATE_HOME", path("state"));
        env.insert("XDG_CONFIG_HOME", path("config"));
        env.insert("XDG_RUNTIME_DIR", path("runtime")); // the session's: the shared helper's socket is in it
        env.remove("FUGUE_BASE_XDG_RUNTIME_DIR");
        env.insert("HOME", path("home"));
        env.insert("FUGUE_NODE_MANIFESTS", path("manifests"));
        env.insert("FUGUE_HELPER", fugueFakeHelper());
        env.insert("FAKE_HELPER_LOG", log());
        if (perProcess)
            env.insert("FUGUE_HELPER_PER_PROCESS", "1");
        else
            env.remove("FUGUE_HELPER_PER_PROCESS"); // the test environment sets it
        return env;
    }

    // `fugue run` of the one-node workflow with `text`, to its end; the exit code.
    int fugue(const QString &text, bool perProcess) const {
        QProcess process;
        process.setProcessEnvironment(environment(perProcess));
        process.start(fugueFakeBinary(), {"run", path("stage.fugue"), "--wait", "--set", "s.text=" + text});
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
            qWarning("fugue timed out");
            return -1;
        }
        if (process.exitCode() != 0)
            qWarning("fugue run: %s %s", process.readAllStandardOutput().constData(), process.readAllStandardError().constData());
        return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
    }

private slots:
    void init() {
        m_dir = std::make_unique<QTemporaryDir>();
        QVERIFY(m_dir->isValid());
        QVERIFY(QDir().mkpath(path("runtime")));
        write(path("manifests/stage/node.json"),
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "fugue/stage"}, {"version", "1.0.0"}, {"name", "Stage"},
                                        {"runtime", QJsonObject{{"kind", "builtin"}}},
                                        {"inputs", QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}, {"optional", true}}}},
                                        {"outputs", QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}}},
                                        {"sink", true}})
                  .toJson());
        write(path("stage.fugue"), R"({"fugue": 1, "graph": {"nodes": {"s": {"type": "fugue/stage", "version": "1.0.0", "inputs": {}}}}})");
        // "This machine", with a short idle timeout: the helper it leaves ends itself soon.
        write(path("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "This machine"}, {"type", "fugue-helper"}, {"idle_timeout_s", 2}}}}})
                  .toJson());
    }

    // No helper of a test outlives it.
    void cleanup() {
        for (const qint64 pid : helperPids())
            if (processRuns(pid))
                ::kill(pid_t(pid), SIGKILL);
        m_dir.reset();
    }

    void theSecondCallFindsTheHelperTheFirstLeft() {
        QCOMPARE(fugue("a", false), 0);
        const QList<qint64> first = helperPids();
        QCOMPARE(first.size(), 1);
        QVERIFY(processRuns(first.at(0))); // the call that started it has ended
        QCOMPARE(fugue("b", false), 0); // another text, so the result cache does not answer
        QCOMPARE(helperPids(), first); // not started again
        QVERIFY(processRuns(first.at(0)));
        QCOMPARE(lines().filter(QRegularExpression("^job latent.sample")).size(), 2); // both calls' jobs ran in it
        // It ends itself two seconds after its last client, and its socket goes with it.
        QTRY_VERIFY_WITH_TIMEOUT(!processRuns(first.at(0)), 10000);
        QVERIFY(QDir(path("runtime/fugue-helper")).entryList({"*.sock"}, QDir::Files | QDir::System).isEmpty());
    }

    // The old way stays one switch away: the helper is the call's child and ends with it.
    void aCallWithTheHelperPerProcessLeavesNothing() {
        QCOMPARE(fugue("a", true), 0);
        QCOMPARE(helperPids().size(), 1);
        QVERIFY(!processRuns(helperPids().at(0)));
        QCOMPARE(fugue("b", true), 0);
        QCOMPARE(helperPids().size(), 2); // started again
        QVERIFY(!QDir(path("runtime/fugue-helper")).exists());
    }
};

QTEST_GUILESS_MAIN(TestCliSharedHelper)
#include "test_cli_shared_helper.moc"
