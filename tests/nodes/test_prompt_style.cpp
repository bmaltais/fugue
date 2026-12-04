// Style and Style Blend (spec 14.2): the prompt and a style's text made one.
//
// Seam: the registered kernels, called as the scheduler calls them. The end-to-end test runs
// the shipped `fugue` in an empty home: Style needs no provider.

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/node_kernel.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"

using namespace fugue;

class TestPromptStyle : public QObject {
    Q_OBJECT

private:
    Registry m_registry;
    Kernels m_kernels;

    NodeContext context(const QString &id, Values given) {
        NodeContext c;
        c.type = m_registry.nodeType(id);
        for (const InputSpec &spec : c.type->inputs)
            if (!given.contains(spec.name) && !spec.defaultValue.isUndefined())
                given.insert(spec.name, Value(spec.defaultValue));
        c.inputs = given;
        return c;
    }
    static Selection selection() {
        Selection chosen;
        chosen.model.handle = QJsonObject{{"resource", "fugue/text-model"}, {"name", "qwen"}};
        return chosen;
    }
    JobRequest blend(const Values &given) {
        const Result<JobRequest> made = m_kernels.provider("fugue/style-blend")->request(context("fugue/style-blend", given), selection());
        if (!made)
            qFatal("%s", qPrintable(made.error().message));
        return made.value();
    }

private slots:
    void initTestCase() {
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void styleJoinsTheBoxesAndPassesTheNegativeOn() {
        const auto run = [&](const Values &given) {
            const Result<Values> made = m_kernels.node("fugue/style")->run(context("fugue/style", given));
            return made.value();
        };
        const Values boxes{{"prompt", "a fox"}, {"description", "In oils."}, {"keep", "Keep the sky."}, {"negative", "blurry"}};
        QCOMPARE(run(boxes).value("text").text(), QString("a fox. In oils."));
        QCOMPARE(run(boxes).value("negative").text(), QString("blurry"));
        Values edit = boxes;
        edit.insert("use", "Edit a photo");
        QCOMPARE(run(edit).value("text").text(), QString("In oils. Keep the sky. Also: a fox"));
        QCOMPARE(run({}).value("text").text(), QString());
        QVERIFY(m_registry.nodeType("fugue/style")->capabilities.isUndefined());
    }

    void blendAsksTheModelWithTheIdeaAndTheStyleAndNeverThinks() {
        const Values boxes{{"prompt", "two foxes"}, {"description", "In oils."}, {"keep", "Keep the sky."}, {"seed", 7}};
        const JobRequest fresh = blend(boxes);
        QCOMPARE(fresh.capability, QString("text.generate"));
        QCOMPARE(fresh.params.value("prompt").toString(), QString("Idea: two foxes\n\nStyle: In oils."));
        QVERIFY(fresh.params.value("system").toString().contains("quoted text"));
        QCOMPARE(fresh.params.value("thinking"), QJsonValue(false));
        QCOMPARE(fresh.params.value("seed").toInt(), 7);
        Values edit = boxes;
        edit.insert("use", "Edit a photo");
        QCOMPARE(blend(edit).params.value("prompt").toString(),
                 QString("Style instruction: In oils.\n\nKeep: Keep the sky.\n\nFurther wishes: two foxes"));
        QCOMPARE(blend({{"prompt", "a fox"}, {"description", "A poster of {prompt}."}}).params.value("prompt").toString(),
                 QString("Style: A poster of a fox."));
        // The instructions are part of the key, and each use has its own.
        const auto kernel = m_kernels.provider("fugue/style-blend");
        QVERIFY(!kernel->keyExtra(boxes).isEmpty());
        QVERIFY(kernel->keyExtra(boxes) != kernel->keyExtra(edit));
    }

    void blendsAnswerIsTheBarePromptWithTheNegative() {
        const auto kernel = m_kernels.provider("fugue/style-blend");
        const Result<Values> made = kernel->outputs(
            context("fugue/style-blend", {{"negative", "blurry"}, {"seed", 3}}), selection(),
            JobResult{QJsonObject{{"text", "<think>hm</think>\nPrompt: \"Two foxes in oils.\""}}, {}});
        QVERIFY(made.ok());
        QCOMPARE(made.value().value("text").text(), QString("Two foxes in oils."));
        QCOMPARE(made.value().value("negative").text(), QString("blurry"));
        QCOMPARE(made.value().value("seed").json().toInt(), 3);
        QCOMPARE(made.value().value("model").json().toObject().value("name").toString(), QString("qwen"));
    }

    void styleRunsAndValidatesCleanWithNoProviderSetUp() {
        const QTemporaryDir dir;
        const QJsonObject nodes{
            {"styled", QJsonObject{{"type", "fugue/style"}, {"version", "1.0.0"},
                                   {"inputs", QJsonObject{{"prompt", "a fox"}, {"style", "not-here"}, {"description", "In oils."}}}}},
            {"preview", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"},
                                    {"inputs", QJsonObject{{"value", QJsonObject{{"from", "styled.text"}}}}}}}};
        QFile flow(dir.filePath("flow.fugue"));
        QVERIFY(flow.open(QIODevice::WriteOnly));
        flow.write(QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}).toJson());
        flow.close();
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *name : {"QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "FUGUE_NODE_MANIFESTS", "FUGUE_HOME"})
            env.remove(QString::fromLatin1(name));
        for (const char *name : {"HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME", "XDG_CONFIG_HOME"})
            env.insert(QString::fromLatin1(name), dir.filePath(QString::fromLatin1(name)));
        const auto fugue = [&](const QStringList &args) {
            QProcess process;
            process.setProcessEnvironment(env);
            process.setWorkingDirectory(dir.path());
            process.start(fugueBinary(), args);
            process.waitForFinished(60000);
            return process.readAllStandardOutput();
        };
        const QJsonObject checked = QJsonDocument::fromJson(fugue({"validate", flow.fileName(), "--json"})).object();
        QCOMPARE(checked.value("data").toObject().value("valid").toBool(), true);
        QVERIFY2(checked.value("warnings").toArray().isEmpty(), QJsonDocument(checked).toJson());
        const QByteArray ran = fugue({"run", flow.fileName(), "--wait", "--json"});
        QVERIFY2(ran.contains("a fox. In oils."), ran.constData());
    }
};

QTEST_GUILESS_MAIN(TestPromptStyle)
#include "test_prompt_style.moc"
