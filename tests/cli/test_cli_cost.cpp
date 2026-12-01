// What a run will cost, through the command line (#403, spec 8.12): `fugue validate` says "Cost: $0.003" and carries `cost` in its
// JSON for a Generate Image routed to a fal.ai instance (its describe is local: no network is reached), and says nothing of cost for
// a workflow that runs only on this computer.
// Seam: the real `fugue` subprocess with a scratch HOME and a providers.json holding a made-up key.

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

class TestCliCost : public QObject {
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

    void write(const QString &name, const QByteArray &text) const {
        QFile file(path(name));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(text);
        file.close();
    }

    QJsonObject data(const QString &flow) const { return QJsonDocument::fromJson(fugue({"validate", flow, "--json"})).object().value("data").toObject(); }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QVERIFY(QDir().mkpath(path("home/work")));
        QVERIFY(QDir().mkpath(path("home/.config/fugue")));
        write("home/.config/fugue/providers.json", R"({"providers": [{"name": "fal", "type": "fal", "key": "fal-test-key-0123456789abcdef"}]})");
        QFile::setPermissions(path("home/.config/fugue/providers.json"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        write("home/work/paid.fugue", R"({"fugue": 1, "graph": {"nodes": {
          "g": {"type": "fugue/generate-image", "version": "1.1.0", "inputs": {"prompt": "a dot", "width": 1024, "height": 1536,
                "model": {"resource": "fugue/image-model", "name": "fal-ai/flux/dev"}}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g.image"}}}}}})");
        write("home/work/local.fugue", R"({"fugue": 1, "graph": {"nodes": {
          "src": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "hello"}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "src.text"}}}}}})");
    }

    void validateSaysWhatAPaidNodeWouldCost() {
        // FLUX.1 [dev] on fal.ai at 1024 x 1536: 1.5 megapixels, billed as 2, at $0.025.
        const QJsonObject paid = data("paid.fugue");
        const QJsonObject cost = paid.value("cost").toObject();
        QVERIFY2(paid.contains("cost"), "the JSON has no cost");
        QCOMPARE(cost.value("usd").toDouble(), 0.05);
        QCOMPARE(cost.value("nodes").toInt(), 1);
        QCOMPARE(cost.value("known").toInt(), 1);
        QVERIFY(!cost.value("at_least").toBool());
        QCOMPARE(cost.value("node_usd").toObject().value("g").toDouble(), 0.05);
        QVERIFY2(fugue({"validate", "paid.fugue"}).contains("Cost: $0.05"), "the text has no cost line");
    }

    void aWorkflowThatStaysOnThisComputerHasNoCost() {
        QVERIFY(!data("local.fugue").contains("cost"));
        QVERIFY(!fugue({"validate", "local.fugue"}).contains("Cost"));
    }
};

QTEST_GUILESS_MAIN(TestCliCost)
#include "test_cli_cost.moc"
