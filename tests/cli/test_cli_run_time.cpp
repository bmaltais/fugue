// The run time estimate through the command line (#603, spec 8.11): `fugue validate` says nothing of the time of a workflow that never
// ran, then, after a run, the time the same nodes took (a changed text runs them again), and "nothing to run" for a cached rerun.
// Seam: the real `fugue` subprocess with an empty HOME (so the history, run_times.json, is the test's own).

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

class TestCliRunTime : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path(const QString &name) const { return m_dir.filePath(name); }

    QByteArray fugue(const QStringList &args) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "XDG_PICTURES_DIR", "TMPDIR",
                                     "FUGUE_HOME", "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_RUNTIME_DIR", "QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QString::fromLatin1(variable));
        env.insert("HOME", path("home"));
        env.insert("FUGUE_HELPER", "");
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(path("home/work"));
        process.start(fugueBinary(), args);
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
        }
        return process.readAllStandardOutput();
    }

    void write(const QString &text) const {
        QFile flow(path("home/work/flow.fugue"));
        QVERIFY(flow.open(QIODevice::WriteOnly | QIODevice::Truncate));
        flow.write(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
          "src": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "%1"}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "src.text"}}}}}})").arg(text).toUtf8());
    }

    QJsonObject data() const { return QJsonDocument::fromJson(fugue({"validate", "flow.fugue", "--json"})).object().value("data").toObject(); }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QVERIFY(QDir().mkpath(path("home/work")));
        write("hello");
    }

    void aSecondRunIsEstimatedAndACachedOneIsNot() {
        QVERIFY(!data().contains("run_time")); // never ran: nothing to say
        QVERIFY(!fugue({"validate", "flow.fugue"}).contains("Run time"));
        fugue({"run", "flow.fugue", "--wait", "--json"});
        write("again"); // the same nodes would run again
        const QJsonObject again = data().value("run_time").toObject();
        QCOMPARE(again.value("nodes").toInt(), 2);
        QCOMPARE(again.value("known").toInt(), 2);
        QVERIFY(!again.value("at_least").toBool());
        QVERIFY2(fugue({"validate", "flow.fugue"}).contains("Run time: under 1 s"), "a text and a preview take well under a second");
        fugue({"run", "flow.fugue", "--wait", "--json"});
        const QJsonObject cached = data().value("run_time").toObject();
        QCOMPARE(cached.value("nodes").toInt(), 0); // served from the cache: nothing would run
        QCOMPARE(cached.value("seconds").toDouble(), 0.0);
        QVERIFY(fugue({"validate", "flow.fugue"}).contains("Run time: nothing to run"));
    }
};

QTEST_GUILESS_MAIN(TestCliRunTime)
#include "test_cli_run_time.moc"
