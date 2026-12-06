// This computer's "Run AI nodes on" (settings.json's run_on, #941): the order the Run on is decided in (--on, the workflow's, the
// computer's, Automatic), a setting that names no provider, and that nothing writes it into a workflow. A place that is down is
// refused through the CLI (test_cli_canvas_places).

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/readiness.h"
#include "engine/registry.h"
#include "engine/run_targets.h"
#include "engine/settings.h"

using namespace fugue;

namespace {

void write(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

void setComputer(const QString &runOn) { QVERIFY(changeSetting(settingsPath(), "run_on", runOn).isEmpty()); }

Registry makeRegistry() {
    Registry registry;
    QByteArray manifest = "{'manifest': 1, 'id': 'fugue/note', 'version': '1.0.0', 'name': 'Note', 'sink': true, 'capabilities': 'latent.sample', 'runtime': {'kind': 'builtin'},"
                          " 'inputs': [{'name': 'text', 'type': 'text', 'default': 'x'}], 'outputs': [{'name': 'text', 'type': 'text'}]}";
    manifest.replace('\'', '"');
    if (hasErrors(registry.addManifest(QJsonDocument::fromJson(manifest).object())))
        qFatal("bad fixture manifest");
    return registry;
}

Document workflow(const QString &runOn) {
    const QString choice = runOn.isEmpty() ? QString() : QStringLiteral("\"run_on\": \"%1\", ").arg(runOn);
    return Document::load(QStringLiteral("{\"fugue\": 1, \"graph\": {%1\"nodes\": {\"a\": {\"type\": \"fugue/note\", \"version\": \"1.0.0\"}}}}")
                              .arg(choice).toUtf8()).value();
}

} // namespace

class TestRunDefault : public QObject {
    Q_OBJECT

    QTemporaryDir m_home;

private slots:
    void initTestCase() {
        qputenv("XDG_CONFIG_HOME", m_home.filePath("config").toUtf8());
        write(providersPath(), "{\"providers\": [{\"name\": \"gx10\", \"type\": \"fugue-helper\", \"address\": \"http://gx10.invalid:8787\", \"key\": \"k\"}]}");
    }
    void init() { QFile::remove(settingsPath()); }

    void theSettingIsAutomaticUntilItIsSetAndAutoTakesTheKeyOut() {
        QCOMPARE(currentSettings().runOn, QString("auto"));
        setComputer("gx10");
        QCOMPARE(currentSettings().runOn, QString("gx10"));
        setComputer("auto");
        QVERIFY(!readSettings(settingsPath()).document.contains("run_on"));
        QVERIFY(!changeSetting(settingsPath(), "run_on", QString()).isEmpty()); // not a value
    }

    void theOrderIsOnThenTheWorkflowThenTheComputer_data() {
        QTest::addColumn<QString>("computer");
        QTest::addColumn<QString>("asked");
        QTest::addColumn<QString>("written");
        QTest::addColumn<QString>("applies");
        const auto row = [](const char *name, const char *computer, const char *asked, const char *written, const char *applies) {
            QTest::newRow(name) << QString(computer) << QString(asked) << QString(written) << QString(applies);
        };
        row("nothing set", "auto", "", "", "");
        row("the computer's", "gx10", "", "", "gx10");
        row("the computer's local", "local", "", "", "local");
        row("the workflow beats it", "gx10", "", "local", "local");
        row("--on beats both", "gx10", "local", "gx10", "local");
        row("--on auto is true Automatic", "gx10", "auto", "local", "");
    }
    void theOrderIsOnThenTheWorkflowThenTheComputer() {
        QFETCH(QString, computer);
        QFETCH(QString, asked);
        QFETCH(QString, written);
        QFETCH(QString, applies);
        setComputer(computer);
        QCOMPARE(effectiveRunOn(asked, written), applies);
        // The compiled node, which the scheduler, the lanes, consent and the budget read, says the same; the document keeps its own words.
        const Document document = workflow(written);
        CompileOptions options;
        options.runOn = asked;
        const Registry registry = makeRegistry();
        const Compilation compiled = compile(document, registry, options);
        QVERIFY(compiled.ok());
        QCOMPARE(compiled->nodes.value("a").runOn, applies);
        QCOMPARE(document.graph.runOn, written);
        QCOMPARE(document.toJson().value("graph").toObject().value("run_on").toString(), written);
    }

    // A computer with no GPU whose only engine is a host: Automatic is that host (the GPU probe is given, never asked).
    void automaticIsTheLoneHostOnAComputerWithNoGpu() {
        const auto host = [](const QString &name, const QString &type, const QString &address, bool enabled = true) {
            ProviderInstance instance;
            instance.name = name;
            instance.type = type;
            instance.address = address;
            instance.enabled = enabled;
            return instance;
        };
        const ProviderInstance ssh = host("gx10", "ssh", "ssh://gx10");
        const ProviderInstance pod = host("pod", "runpod", ""); // no pod up: still where the work goes, and the run says to start it
        const ProviderInstance server = host("This machine", "omarchy", "");
        QCOMPARE(soleHostForNoGpu({server, ssh}, false), QString("gx10"));
        QCOMPARE(soleHostForNoGpu({server, pod}, false), QString("pod"));
        QCOMPARE(soleHostForNoGpu({server, ssh}, true), QString()); // a local GPU: Automatic is as it was
        QCOMPARE(soleHostForNoGpu({server}, false), QString());
        QCOMPARE(soleHostForNoGpu({ssh, pod}, false), QString()); // two hosts: the person chooses
        QCOMPARE(soleHostForNoGpu({host("off", "ssh", "ssh://gx10", false), pod}, false), QString("pod")); // a disabled one is not a host
        QCOMPARE(soleHostForNoGpu({host("blank", "ssh", "")}, false), QString()); // no destination yet
        // Through the setting: auto and the empty default follow it; a choice the person made never does.
        QCOMPARE(computerRunOn("auto", {ssh}, false).target, QString("gx10"));
        QCOMPARE(computerRunOn("", {ssh}, false).target, QString("gx10"));
        QCOMPARE(computerRunOn("auto", {ssh}, true).target, QString());
        QCOMPARE(computerRunOn("local", {ssh}, false).target, QString("local"));
        QCOMPARE(computerRunOn("pod", {ssh, pod}, false).target, QString("pod"));
        QCOMPARE(computerRunOn("gone", {ssh}, false).missing, QString("gone"));
    }
    void anIntegratedGpuIsNotAGpuForAiNodesButABigUnifiedOneIs() {
        GpuDevice device;
        device.kind = GpuDevice::Kind::Discrete;
        device.heapMb = 8 * 1024;
        QVERIFY(gpuCountsAsUsable(device));
        device.kind = GpuDevice::Kind::Unified;
        device.heapMb = 2 * 1024; // a laptop's iGPU
        QVERIFY(!gpuCountsAsUsable(device));
        device.heapMb = 96 * 1024; // Strix Halo, GB10
        QVERIFY(gpuCountsAsUsable(device));
        device.kind = GpuDevice::Kind::Cpu;
        QVERIFY(!gpuCountsAsUsable(device));
    }
    void theLocalGpuSettingReadsTheUsualWords() {
        for (const char *no : {"0", "false", "No", "OFF", " off "})
            QCOMPARE(parseLocalGpuSetting(no), std::optional<bool>(false));
        for (const char *yes : {"1", "TRUE", "yes", "On"})
            QCOMPARE(parseLocalGpuSetting(yes), std::optional<bool>(true));
        QVERIFY(!parseLocalGpuSetting("").has_value());
        QVERIFY(!parseLocalGpuSetting("maybe").has_value());
    }
    void readingOnlyTheMissingNameNeverAsksTheGpu() {
        struct Restore {
            ~Restore() { qputenv("FUGUE_LOCAL_GPU", "1"); }
        } restore;
        qputenv("FUGUE_LOCAL_GPU", "garbage"); // not a word: the probe would run for real if asked; `true` skips it
        QCOMPARE(computerRunOn("gone", {}, true).missing, QString("gone"));
        QCOMPARE(computerRunOn("auto", {}, true).target, QString());
    }
    void theWholeChainFollowsTheLoneHostWhenThisComputerHasNoGpu() {
        struct Restore {
            ~Restore() { qputenv("FUGUE_LOCAL_GPU", "1"); }
        } restore; // the test environment says every machine has a GPU
        qputenv("FUGUE_LOCAL_GPU", "0");
        write(providersPath(), "{\"providers\": [{\"name\": \"box\", \"type\": \"ssh\", \"address\": \"ssh://box\"}]}");
        QCOMPARE(computerRunOn().target, QString("box"));
        QCOMPARE(effectiveRunOn({}, {}), QString("box"));
        QCOMPARE(effectiveRunOn({}, "auto"), QString()); // a workflow that says Automatic is Automatic
        setComputer("local");
        QCOMPARE(effectiveRunOn({}, {}), QString("local"));
        qputenv("FUGUE_LOCAL_GPU", "1");
        QFile::remove(settingsPath());
        QCOMPARE(effectiveRunOn({}, {}), QString());
        write(providersPath(), "{\"providers\": [{\"name\": \"gx10\", \"type\": \"fugue-helper\", \"address\": \"http://gx10.invalid:8787\", \"key\": \"k\"}]}");
    }
    void aSettingThatNamesNoProviderIsAutomaticAndSaysSo() {
        setComputer("gone");
        QCOMPARE(computerRunOn().target, QString());
        QCOMPARE(computerRunOn().missing, QString("gone"));
        const Registry registry = makeRegistry();
        const Compilation compiled = compile(workflow({}), registry, {});
        QVERIFY(compiled.ok());
        QCOMPARE(compiled->nodes.value("a").runOn, QString());
        const Errors problems = compiled.problems();
        QCOMPARE(problems.size(), 1);
        QCOMPARE(problems.first().severity, Error::Severity::Warning);
        QVERIFY2(problems.first().message.contains("gone"), qPrintable(problems.first().message));
        // Nothing is said where no node asks a provider, and a run keeps the answer it was given.
        QVERIFY(compile(Document::load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}").value(), registry, {}).problems().isEmpty());
        CompileOptions held;
        held.computer = ComputerRunOn{"local", {}};
        const Compilation kept = compile(workflow({}), registry, held);
        QCOMPARE(kept->nodes.value("a").runOn, QString("local"));
        QVERIFY(kept->nodes.value("a").runOnByDefault);
        QVERIFY(kept.problems().isEmpty());
        // A workflow with its own Run on never asks the setting, so nothing is said.
        QVERIFY(compile(workflow("local"), registry, {}).problems().isEmpty());
    }

    void getReadyCountsByWhatAppliesAndTheWorkflowIsNotWritten() {
        setComputer("gx10");
        const Registry registry = makeRegistry();
        const Document document = workflow({});
        QCOMPARE(requestFor(document, registry).runOn, QString("gx10"));
        QVERIFY(!document.toJson().value("graph").toObject().contains("run_on"));
        QCOMPARE(requestFor(workflow("local"), registry).runOn, QString("local"));
    }
};

QTEST_GUILESS_MAIN(TestRunDefault)
#include "test_run_default.moc"
