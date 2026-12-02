// `fugue model check-catalog <models folder> [--templates <folder>]` (spec 13.1, 8.9, fugue-workflows #65) as the real binary on scratch
// folders: the judge CI runs on a pull request's models/, the same reading (ModelCatalog::readFeedFolder) a person's Fugue makes of the
// feed's copy. The rules of one file are tested in tests/engine/test_model_catalog.cpp; here is the command: what it counts, what it
// says, its exit code, the templates' models against the catalog, and that it writes nothing.

#include "../test_paths.h"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <map>

namespace {

const QString kCommit = QString(40, 'a');

QJsonObject version(const QString &label, const QString &name, QChar digit, qint64 size) {
    return QJsonObject{{"label", label}, {"name", name}, {"size", double(size)}, {"sha256", QString(64, digit)}, {"license", "Apache-2.0"},
                       {"url", "https://huggingface.co/acme/klein/resolve/" + kCommit + "/" + name},
                       {"tested", QJsonObject{{"date", "2026-12-03"}, {"nodes", QJsonArray{"fugue/sample"}}}}};
}

QJsonObject family(const QString &name, const QJsonArray &versions) {
    return QJsonObject{{"family", name}, {"resource", "fugue/diffusion-model"}, {"versions", versions}};
}

} // namespace

class TestCliCheckCatalog : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

    void write(const QString &relative, const QByteArray &bytes) {
        const QString path = m_dir.filePath(relative);
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(bytes);
    }
    void writeJson(const QString &relative, const QJsonObject &object) { write(relative, QJsonDocument(object).toJson()); }
    void freshCatalog() {
        QDir(m_dir.filePath("root")).removeRecursively();
        writeJson("root/models/flux2-klein-4b.json",
                  family("FLUX.2 Klein 4B", {version("bf16", "flux-2-klein-4b.safetensors", 'a', 7751105712), version("fp8", "flux-2-klein-4b-fp8.safetensors", 'b', 4070624520)}));
        writeJson("root/models/publishers.json", QJsonObject{{"publishers", QJsonArray()}});
    }
    QJsonObject template_(const QJsonObject &model) { return QJsonObject{{"fugue", 1}, {"requires", QJsonObject{{"models", QJsonArray{model}}}}}; }
    QJsonObject modelOf(const QString &name, QChar digit, qint64 size) {
        return QJsonObject{{"resource", "fugue/diffusion-model"}, {"name", name}, {"hash", "sha256:" + QString(64, digit)}, {"size", double(size)},
                           {"source", "https://huggingface.co/acme/klein/resolve/" + kCommit + "/" + name}};
    }
    std::map<QString, qint64> snapshot() const {
        std::map<QString, qint64> out;
        QDirIterator it(m_dir.path(), QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            out[it.filePath()] = it.fileInfo().lastModified().toMSecsSinceEpoch() + it.fileInfo().size();
        }
        return out;
    }
    QJsonObject run(const QStringList &args, int *exitCode) const {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.insert("XDG_DATA_HOME", m_dir.filePath("data"));
        env.insert("XDG_STATE_HOME", m_dir.filePath("state"));
        env.insert("XDG_CACHE_HOME", m_dir.filePath("cache"));
        env.insert("XDG_CONFIG_HOME", m_dir.filePath("config"));
        env.insert("HOME", m_dir.filePath("home"));
        process.setProcessEnvironment(env);
        process.start(fugueBinary(), QStringList{"model", "check-catalog"} << args << "--json");
        process.closeWriteChannel();
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
            return {};
        }
        *exitCode = process.exitCode();
        return QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    }
    static QString messages(const QJsonObject &reply) {
        QStringList out;
        for (const QJsonValue &error : reply.value("errors").toArray())
            out << error.toObject().value("message").toString();
        return out.join('\n');
    }

private slots:
    void aGoodCatalogPassesAndNothingIsWritten() {
        freshCatalog();
        write("root/t/workflow.fugue", QJsonDocument(template_(modelOf("flux-2-klein-4b-fp8.safetensors", 'b', 4070624520))).toJson());
        write("root/q/workflow.fugue", QJsonDocument(template_(modelOf("qwen3-8b.gguf", 'e', 5))).toJson()); // no catalog for its family: not the catalog's business
        const auto before = snapshot();
        int exitCode = -1;
        const QJsonObject reply = run({m_dir.filePath("root/models"), "--templates", m_dir.filePath("root")}, &exitCode);
        QVERIFY2(exitCode == 0, qPrintable(messages(reply)));
        const QJsonObject data = reply.value("data").toObject();
        QCOMPARE(data.value("files").toInt(), 1); // publishers.json is no model file
        QCOMPARE(data.value("versions").toInt(), 2);
        QCOMPARE(data.value("templates").toInt(), 2);
        QVERIFY(snapshot() == before);
    }

    void aVersionTheFugueJudgeRefusesFailsTheCommandWithItsSentence() {
        freshCatalog();
        QJsonObject bad = version("bf16", "flux-2-klein-4b.safetensors", 'a', 7751105712);
        bad.insert("memory_mb", 100); // less than its own file
        writeJson("root/models/flux2-klein-4b.json", family("FLUX.2 Klein 4B", {bad, version("fp8", "flux-2-klein-4b-fp8.safetensors", 'b', 4070624520)}));
        int exitCode = -1;
        const QJsonObject reply = run({m_dir.filePath("root/models")}, &exitCode);
        QCOMPARE(exitCode, 1);
        QVERIFY2(messages(reply).contains("memory_mb is less than its file's size"), qPrintable(messages(reply)));
        QCOMPARE(reply.value("errors").toArray().size(), 1); // the other version is fine
    }

    // The family is Fugue's table's, not a substring of the name: the 9B file named for the 4B family is refused by the same code that refuses it in a window.
    void theFamilyIsTheOneFuguesTableGives() {
        freshCatalog();
        writeJson("root/models/flux2-klein-9b.json", family("FLUX.2 Klein 4B", {version("bf16", "flux-2-klein-9b.safetensors", 'c', 9000000000)}));
        int exitCode = -1;
        const QJsonObject reply = run({m_dir.filePath("root/models")}, &exitCode);
        QCOMPARE(exitCode, 1);
        QVERIFY2(messages(reply).contains("says the family FLUX.2 Klein 4B, but its name says FLUX.2 Klein 9B"), qPrintable(messages(reply)));
    }

    void whatTheFileSaysIsCleanInTheSentence() {
        freshCatalog();
        writeJson("root/models/flux2-klein-9b.json", family(QString("FLUX.2 ") + QChar(0x1b) + "[31mKlein" + QChar(0x202e) + " 4B", {version("bf16", "flux-2-klein-9b.safetensors", 'c', 9000000000)}));
        QProcess process;
        process.start(fugueBinary(), {"model", "check-catalog", m_dir.filePath("root/models")});
        QVERIFY(process.waitForFinished(60000));
        const QByteArray all = process.readAllStandardOutput() + process.readAllStandardError();
        QVERIFY(!all.isEmpty());
        QVERIFY2(!all.contains('\x1b') && !all.contains("\xe2\x80\xae"), all.constData());
        QCOMPARE(process.exitCode(), 1);
    }

    void aTemplateModelThatIsNotAVersionOfItsFamilyFailsTheCommand() {
        freshCatalog();
        write("root/old/workflow.fugue", QJsonDocument(template_(modelOf("flux-2-klein-4b-fp8.safetensors", 'f', 4070624520))).toJson()); // another hash
        QJsonObject moved = modelOf("flux-2-klein-4b.safetensors", 'a', 7751105712);
        moved.insert("source", "https://example.org/x");
        write("root/moved/workflow.fugue", QJsonDocument(template_(moved)).toJson());
        int exitCode = -1;
        const QJsonObject reply = run({m_dir.filePath("root/models"), "--templates", m_dir.filePath("root")}, &exitCode);
        QCOMPARE(exitCode, 1);
        const QString said = messages(reply);
        QVERIFY2(said.contains("old/workflow.fugue: requires flux-2-klein-4b-fp8.safetensors, which is not a version of FLUX.2 Klein 4B"), qPrintable(said));
        QVERIFY2(said.contains("moved/workflow.fugue") && said.contains("source that differs"), qPrintable(said));
        QCOMPARE(reply.value("errors").toArray().size(), 2);
    }

    void aFolderWithNoModelFilesOrNoFolderIsAnError() {
        freshCatalog();
        QDir(m_dir.filePath("root/models")).removeRecursively();
        QDir().mkpath(m_dir.filePath("root/models"));
        int exitCode = -1;
        QJsonObject reply = run({m_dir.filePath("root/models")}, &exitCode);
        QCOMPARE(exitCode, 1);
        QVERIFY2(messages(reply).contains("no model files"), qPrintable(messages(reply)));
        reply = run({m_dir.filePath("root/nowhere")}, &exitCode);
        QCOMPARE(exitCode, 1);
        QCOMPARE(reply.value("errors").toArray().at(0).toObject().value("code").toString(), QStringLiteral("usage"));
    }
};

QTEST_GUILESS_MAIN(TestCliCheckCatalog)
#include "test_cli_check_catalog.moc"
