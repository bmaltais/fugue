// Pause and Choose Images from the command line (#784, spec 9.10, 13.1): there is no person to press Continue, so a node with no stored
// answer fails with `needs_person`, and `--continue-pauses` passes everything on. Seam: the real `fugue` subprocess with an empty HOME.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QList<QJsonObject> events() const {
        QList<QJsonObject> list;
        for (const QByteArray &line : out.trimmed().split('\n'))
            if (const QJsonObject event = QJsonDocument::fromJson(line).object(); event.contains("event"))
                list.append(event);
        return list;
    }
    QStringList trace() const {
        QStringList lines;
        for (const QJsonObject &event : events()) {
            const QString name = event.value("event").toString();
            if (name.startsWith("node.") && name != "node.queued" && name != "node.running" && name != "node.progress")
                lines << name + QLatin1Char(' ') + event.value("node").toString() + QLatin1Char(' ') + event.value("reason").toString() +
                             event.value("error").toObject().value("code").toString();
            else if (name == "run.done")
                lines << name + QLatin1Char(' ') + event.value("status").toString();
        }
        return lines;
    }
};

} // namespace

class TestCliPause : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path(const QString &name) const { return m_dir.filePath(name); }

    Outcome fugue(const QStringList &args) const {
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
        Outcome outcome;
        if (!process.waitForFinished(120000)) {
            process.kill();
            process.waitForFinished();
            return outcome;
        }
        outcome.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QVERIFY(QDir().mkpath(path("home/work")));
        QFile flow(path("home/work/flow.fugue"));
        QVERIFY(flow.open(QIODevice::WriteOnly));
        flow.write(R"({"fugue": 1, "graph": {"nodes": {
          "src": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "hello"}},
          "pause": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "src.text"}}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "pause.value"}}}}}})");
    }
    void cleanup() { QDir(path("home")).removeRecursively(); }

    void aPauseWithNoOneToAskFailsWithNeedsPerson() {
        const Outcome run = fugue({"run", "flow.fugue", "--wait", "--json"});
        QCOMPARE(run.exitCode, 1);
        const QStringList trace = run.trace();
        QVERIFY2(trace.contains("node.error pause needs_person"), qPrintable(trace.join('\n')));
        QVERIFY(trace.contains("node.skipped out upstream_failed"));
        QVERIFY(trace.contains("run.done failed"));
    }

    void continuePausesPassesTheValueOn() {
        const Outcome run = fugue({"run", "flow.fugue", "--wait", "--json", "--continue-pauses"});
        QCOMPARE(run.exitCode, 0);
        const QStringList trace = run.trace();
        QVERIFY2(trace.contains("run.done ok"), qPrintable(trace.join('\n')));
        QVERIFY(trace.contains("node.done pause "));
        QVERIFY(trace.contains("node.done out "));
    }

    void theWorkflowFileIsNotChangedByEither() {
        QFile before(path("home/work/flow.fugue"));
        QVERIFY(before.open(QIODevice::ReadOnly));
        const QByteArray was = before.readAll();
        before.close();
        fugue({"run", "flow.fugue", "--wait", "--json", "--continue-pauses"});
        QVERIFY(before.open(QIODevice::ReadOnly));
        QCOMPARE(before.readAll(), was);
    }
};

QTEST_GUILESS_MAIN(TestCliPause)
#include "test_cli_pause.moc"
