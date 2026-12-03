// `fugue layout check` (spec 13.1): the layout of a workflow against the room its nodes may need, run as the built binary does,
// with no display. Which node reserves what is test_canvas_reserve's.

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

QByteArray workflow(const QString &frame) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "decode": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "decode.image"}}}
  }},
  "layout": {"nodes": {"decode": {"pos": [0, 0]}, "save": {"pos": [400, 0]}},
             "frames": [{"id": "gen", "title": "Generate", "rect": %1, "nodes": ["decode", "save"]}]}
})")
        .arg(frame)
        .toUtf8();
}

} // namespace

class TestCliLayoutCheck : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

    QString path(const QString &name) const { return m_dir.filePath(name); }

    // Exit code, and the JSON it printed (empty when it printed none).
    int run(const QStringList &args, QJsonObject *json = nullptr) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *variable : {"FUGUE_HOME", "FUGUE_PROJECT", "QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QString::fromLatin1(variable));
        QDir().mkpath(path("home"));
        env.insert("HOME", path("home"));
        for (const char *variable : {"XDG_CACHE_HOME", "XDG_STATE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_RUNTIME_DIR"})
            env.insert(QString::fromLatin1(variable), path(QString::fromLatin1(variable)));
        QDir().mkpath(path("XDG_RUNTIME_DIR"));
        QFile::setPermissions(path("XDG_RUNTIME_DIR"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(fugueBinary(), QStringList{"layout", "check"} + args);
        if (!process.waitForFinished(120000)) {
            process.kill();
            process.waitForFinished();
            return -1;
        }
        if (json)
            *json = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
        return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
    }

    void write(const QString &name, const QByteArray &bytes) const {
        QFile file(path(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(bytes);
    }

private slots:
    void aFrameThatDoesNotHoldAPictureIsNamedAndExitIsOne() {
        write("small.fugue", workflow("[-40, -40, 800, 200]"));
        QJsonObject json;
        QCOMPARE(run({"--json", path("small.fugue")}, &json), 1);
        QVERIFY(!json.value("ok").toBool());
        const QJsonArray problems = json.value("files").toArray().at(0).toObject().value("problems").toArray();
        QVERIFY(!problems.isEmpty());
        const QJsonObject first = problems.at(0).toObject();
        QCOMPARE(first.value("code").toString(), QStringLiteral("frame_too_small"));
        QCOMPARE(first.value("frame").toString(), QStringLiteral("gen"));
        QVERIFY(!first.value("node").toString().isEmpty());
        QVERIFY(first.value("need").toArray().at(3).toInt() > 200); // taller than the frame is
    }

    void aFrameThatHoldsThemPassesAndANodeThatCannotBeReadIsExitTwo() {
        write("big.fugue", workflow("[-40, -40, 800, 900]"));
        QJsonObject json;
        QCOMPARE(run({"--json", path("big.fugue")}, &json), 0);
        QVERIFY(json.value("ok").toBool());
        write("broken.fugue", "not a workflow");
        QCOMPARE(run({path("broken.fugue")}), 2);
        QCOMPARE(run({}), 2); // no file
    }
};

QTEST_MAIN(TestCliLayoutCheck)
#include "test_cli_layout_check.moc"
