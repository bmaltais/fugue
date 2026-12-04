// Style and Style Blend (spec 14.2): the prompt and a style's text made one.
//
// Seam: the registered kernels, called as the scheduler calls them. The end-to-end test runs
// the shipped `fugue` in an empty home: Style needs no provider.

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
#include "engine/document.h"
#include "engine/node_kernel.h"
#include "engine/prompt_styles.h"
#include "engine/registry.h"
#include "engine/sweep.h"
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

    // A style named with an empty Description (set by a command, a sweep or an agent) is the library's text, and the key has it.
    void aStyleAloneIsTheLibrarysText() {
        const PromptStyle tintype = *PromptStyles::load().find("tintype");
        const Values alone{{"prompt", "a fox"}, {"style", "tintype"}};
        const auto node = m_kernels.node("fugue/style");
        const Result<Values> made = node->run(context("fugue/style", alone));
        QCOMPARE(made.value().value("text").text(), composeStyled({"a fox", tintype.description, {}}));
        Values edit = alone;
        edit.insert("use", "Edit a photo");
        QCOMPARE(node->run(context("fugue/style", edit)).value().value("text").text(),
                 composeStyled({"a fox", tintype.edit, tintype.keep, StyleUse::Edit}));
        QVERIFY(node->keyExtra(context("fugue/style", alone).inputs).contains(tintype.description));
        QVERIFY(node->keyExtra(context("fugue/style", alone).inputs) != node->keyExtra(context("fugue/style", edit).inputs));
        Values typed = alone;
        typed.insert("description", "In oils.");
        QVERIFY(node->keyExtra(context("fugue/style", typed).inputs).isEmpty());

        const auto blended = m_kernels.provider("fugue/style-blend");
        QCOMPARE(blend(alone).params.value("prompt").toString(),
                 QString("Idea: a fox\n\nStyle: ") + tintype.description);
        QVERIFY(blended->keyExtra(context("fugue/style-blend", alone).inputs) != blended->keyExtra(context("fugue/style-blend", typed).inputs));
    }

    void blendWithNothingToBlendIsAnErrorNotACall() {
        const Result<JobRequest> made = m_kernels.provider("fugue/style-blend")
                                            ->request(context("fugue/style-blend", {{"keep", "Keep the sky."}, {"use", "Edit a photo"}}), selection());
        QVERIFY(!made.ok());
        QVERIFY2(made.error().message.contains("Prompt"), qPrintable(made.error().message));
    }

    // A mistyped id with nothing typed is an error, not the prompt alone.
    void anUnknownStyleWithNoDescriptionIsAnError() {
        const Result<JobRequest> made = m_kernels.provider("fugue/style-blend")
                                            ->request(context("fugue/style-blend", {{"prompt", "a fox"}, {"style", "tintyp"}}), selection());
        QVERIFY(!made.ok());
        QVERIFY2(made.error().message.contains("tintyp"), qPrintable(made.error().message));
        QVERIFY(!nodes::unknownStyle(Values{{"style", Value(QString("tintype"))}}).has_value());
        QVERIFY(!nodes::unknownStyle(Values{{"style", Value(QString("tintyp"))}, {"description", Value(QString("typed"))}}).has_value());
    }

    // A sweep over `style` fills the boxes still holding the style's before; typed ones stay.
    void aSweptStyleRefillsTheBoxesOfTheStyleBefore() {
        const PromptStyles library = PromptStyles::load();
        const PromptStyle tintype = *library.find("tintype");
        const PromptStyle aged = *library.find("aged-1970s-print");
        const Result<Document> document = Document::load(
            QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{
                {"s", QJsonObject{{"type", "fugue/style"}, {"version", "1.0.0"},
                                  {"inputs", QJsonObject{{"prompt", "a fox"}, {"style", "tintype"},
                                                         {"description", tintype.description}, {"negative", "hands"}}}}},
                {"p", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"},
                                  {"inputs", QJsonObject{{"value", QJsonObject{{"from", "s.text"}}}}}}}}}}}})
                .toJson());
        QVERIFY(document.ok());
        const Result<SweepPlan> plan = planSweep(document.value(), {*parseSweepAxis("s.style=tintype,aged-1970s-print")}, "p", m_registry);
        QVERIFY2(plan.ok(), plan.ok() ? "" : qPrintable(plan.error().message));
        const auto box = [&](int cell, const char *name) {
            return plan->cells.at(cell).bound.graph.nodes.value("s").inputs.value(name).toJson().toString();
        };
        QCOMPARE(box(0, "description"), tintype.description);
        QCOMPARE(box(1, "description"), aged.description);
        QCOMPARE(box(1, "negative"), QString("hands"));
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
        // Only the style given on the command line: its text is used, over the box a style before it had filled.
        QVERIFY(flow.open(QIODevice::ReadOnly));
        QByteArray filled = flow.readAll();
        flow.close();
        const PromptStyle tintype = *PromptStyles::load().find("tintype");
        filled.replace("not-here", "tintype").replace("In oils.", QJsonDocument(QJsonArray{tintype.description}).toJson(QJsonDocument::Compact).mid(2).chopped(2));
        QVERIFY(flow.open(QIODevice::WriteOnly | QIODevice::Truncate));
        flow.write(filled);
        flow.close();
        const QByteArray set = fugue({"run", flow.fileName(), "--wait", "--json", "--set", "styled.style=aged-1970s-print"});
        QVERIFY2(set.contains("kept loose for decades"), set.constData());
    }
};

QTEST_GUILESS_MAIN(TestPromptStyle)
#include "test_prompt_style.moc"
