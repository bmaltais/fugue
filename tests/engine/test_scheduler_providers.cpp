// The scheduler's provider side (spec 8.3 to 8.5, 9.2, 9.3, 9.6) and
// checkGraph (9.1, 10.3).
//
// Seams: Run, runGraph() and checkGraph() again, with FakeProvider instances
// whose jobs move only when the test moves them, and the ResidentModels of
// the environment.

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSemaphore>
#include <QtTest>

#include <atomic>

#include "engine/hash.h"
#include "engine/paths.h"
#include "engine/runpod.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

QJsonObject node(const QString &type, const QJsonObject &inputs) {
    return QJsonObject{{"type", type}, {"inputs", inputs}};
}

QJsonObject from(const QString &port) { return QJsonObject{{"from", port}}; }

QJsonObject model(const QString &name) { return QJsonObject{{"resource", "fugue/image-model"}, {"name", name}}; }

// g -> s: one provider node and a sink.
QJsonObject generateGraph(const QString &prompt, const QJsonObject &modelHandle = {}) {
    QJsonObject inputs{{"prompt", prompt}};
    if (!modelHandle.isEmpty())
        inputs.insert("model", modelHandle);
    return QJsonObject{{"g", node("fugue/generate", inputs)}, {"s", node("fugue/save", {{"value", from("g.text")}})}};
}

const QMap<QString, QByteArray> picture{{"result.txt", "a picture"}};

// A node of several jobs in turn (ProviderKernel::next): `parts` jobs, each placed in a part of the
// node's bar, the last one's result the node's. abandon() is counted.
class ChunkedKernel : public FakeGenerateKernel {
public:
    explicit ChunkedKernel(int parts) : m_parts(parts) {}
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> first = FakeGenerateKernel::request(context, selection);
        first.value().progressSpan = 1.0 / m_parts;
        return first;
    }
    Result<std::optional<JobRequest>> next(const NodeContext &, const Selection &selection, const JobResult &) override {
        if (++m_finished >= m_parts)
            return std::optional<JobRequest>();
        JobRequest request;
        request.capability = QStringLiteral("image.generate");
        request.model = selection.model.handle;
        request.params = QJsonObject{{"prompt", QStringLiteral("part %1").arg(m_finished.load())}};
        request.progressFrom = double(m_finished) / m_parts;
        request.progressSpan = 1.0 / m_parts;
        return std::optional<JobRequest>(request);
    }
    void abandon(const NodeContext &) override { ++m_abandoned; }
    std::atomic<int> m_finished{0};
    std::atomic<int> m_abandoned{0};

private:
    int m_parts;
};

// A provider node that can tell from its written prompt alone that it would fail (ProviderKernel::check).
class CheckingKernel : public FakeGenerateKernel {
public:
    Errors check(const NodeContext &context) const override {
        ++m_checked;
        if (context.input("prompt").text() == QLatin1String("bad"))
            return {makeInputError(QStringLiteral("input_invalid"), QStringLiteral("prompt"), QStringLiteral("A bad prompt."))};
        if (context.input("prompt").text() == QLatin1String("soft")) { // a finding a run may never meet: the kernel says warning
            Error warning = makeInputError(QStringLiteral("input_invalid"), QStringLiteral("prompt"), QStringLiteral("A soft prompt."));
            warning.severity = Error::Severity::Warning;
            return {warning};
        }
        if (context.input("prompt").text() == QLatin1String("gone"))
            return {makeError(QStringLiteral("model_missing"), QStringLiteral("The model is not here."))};
        return {};
    }
    mutable std::atomic<int> m_checked{0};
};

// A stage-like node (#395): it names no model to the provider (any ready one) and is given a model's files in the job.
class StagedKernel : public FakeGenerateKernel {
public:
    Requirement requirement(const NodeType &type, const Values &inputs) const override {
        Requirement requirement = FakeGenerateKernel::requirement(type, inputs);
        requirement.model = {};
        return requirement;
    }
};


// --- lists and Count on provider nodes (spec 2.7, 8.7, #785) ---

Value textList(const QStringList &names) {
    QList<Value> items;
    for (const QString &name : names)
        items.append(Value(name));
    return Value::list(items);
}

// fugue/many: a list of texts a test changes between runs.
std::shared_ptr<QStringList> addMany(World &world, const QStringList &items) {
    auto held = std::make_shared<QStringList>(items);
    world.type("fugue/many", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [held](const NodeContext &) -> Result<Values> { return Values{{"items", textList(*held)}}; });
    return held;
}

// A Sampler-like provider node: a prompt, a seed (widget seed, 0 to 20) and a Count, whose jobs carry the seed.
class CountedKernel : public FakeGenerateKernel {
public:
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> made = FakeGenerateKernel::request(context, selection);
        made.value().params.insert("seed", qint64(context.input("seed").number()));
        made.value().params.insert("has_count", context.inputs.contains("count"));
        return made;
    }
    bool keepsOnHost() const override { return m_keeps; }
    bool m_keeps = false;
};

// A node that means "plain" whatever its prompt says when the prompt starts with "old": the 3D View's camera of another photo.
class MeaningKernel : public FakeGenerateKernel {
public:
    Values effectiveInputs(const NodeContext &context, Errors *) const override {
        Values inputs = context.inputs;
        if (context.input("prompt").text().startsWith("old"))
            inputs.insert("prompt", Value("plain"));
        return inputs;
    }
};

void addCounted(World &world) {
    world.type("fugue/counted",
               "'inputs': [{'name': 'prompt', 'type': 'text', 'default': 'p'},"
               " {'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 20, 'default': 0},"
               " {'name': 'count', 'type': 'number', 'integer': true, 'min': 1, 'max': 16, 'default': 1, 'count_of': 'seed'}],"
               " 'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
               nullptr);
    world.kernels.add("fugue/counted", std::make_shared<CountedKernel>());
}

QStringList seedsOf(const FakeProvider &provider) {
    QStringList seeds;
    for (const QString &job : provider.jobs())
        seeds << QString::number(provider.submitted(job).params.value("seed").toInteger());
    return seeds;
}

QStringList promptsOf(const FakeProvider &provider) {
    QStringList prompts;
    for (const QString &job : provider.jobs())
        prompts << provider.submitted(job).params.value("prompt").toString();
    return prompts;
}

QStringList texts(const Value &list) {
    QStringList out;
    for (const Value &item : list.items())
        out << item.text();
    return out;
}

// Runs to the end, finishing each job as it is submitted with the text "<prompt>@<seed>". Gives the outcome.
RunOutcome runFinishing(Run &run, FakeProvider &provider) {
    run.start();
    int done = 0;
    while (!run.isFinished()) {
        QTest::qWait(5);
        const QStringList jobs = provider.jobs();
        for (; done < jobs.size(); ++done) {
            const JobRequest sent = provider.submitted(jobs.at(done));
            provider.finish(jobs.at(done), {{"result.txt", (sent.params.value("prompt").toString() + "@" + QString::number(sent.params.value("seed").toInteger())).toUtf8()}});
        }
    }
    return run.outcome();
}

QList<QJsonObject> eventsOf(const QList<QJsonObject> &events, const QString &name, const QString &id) {
    QList<QJsonObject> found;
    for (const QJsonObject &event : events)
        if (event.value("event").toString() == name && event.value("node").toString() == id)
            found.append(event);
    return found;
}

const char *manyGenerate = "{'m': {'type': 'fugue/many'},"
                           " 'g': {'type': 'fugue/generate', 'inputs': {'prompt': {'from': 'm.items'}}},"
                           " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}";


// A paired helper that keeps stage files: it answers keepBlobs with the blobs in `gone` as the ones it no longer has.
class KeepingProvider : public FakeProvider {
public:
    using FakeProvider::FakeProvider;
    void keepBlobs(const QStringList &blobs, Reply<QStringList> reply) override {
        asked.append(blobs);
        QStringList missing;
        for (const QString &blob : blobs)
            if (gone.contains(blob))
                missing.append(blob);
        reply(Result<QStringList>(missing));
    }
    QList<QStringList> asked;
    QStringList gone;
};

// fugue/kept: a provider node whose latent output stays on the host (a remote data handle whose blob is the sha256 of the job's text).
class KeptKernel : public FakeGenerateKernel {
public:
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &result) override {
        QFile file(result.outputs.value("result").toObject().value("path").toString());
        if (!file.open(QIODevice::ReadOnly))
            return makeError(QStringLiteral("node_bad_output"), QStringLiteral("The job gave no result.txt."));
        const QString blob = sha256Hex(file.readAll());
        return Values{{"latent", QJsonObject{{"data", "fugue/latent"}, {"hash", "sha256:" + blob},
                                             {"remote", QJsonObject{{"instance", "gx10"}, {"blob", blob}, {"size", 4}}}}}};
    }
    static QString sha256Hex(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }
};

// fugue/keptdepth: fugue/kept as an op that runs on the host's ONNX CUDA add-on (image.depth), so its job waits for the add-on.
class KeptDepthKernel : public KeptKernel {
public:
    Requirement requirement(const NodeType &type, const Values &inputs) const override {
        Requirement requirement = KeptKernel::requirement(type, inputs);
        requirement.capability = QStringLiteral("image.depth");
        requirement.model = {};
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> request = KeptKernel::request(context, selection);
        request->capability = QStringLiteral("image.depth");
        return request;
    }
};

// A paired helper (gx10) that keeps stage files, in `world`.
std::shared_ptr<KeepingProvider> keepingHelper(World &world) {
    const auto helper = std::make_shared<KeepingProvider>(imageDescription({"any"}));
    Description description = imageDescription({"any"});
    description.sharesFilesystem = false;
    description.engine = QStringLiteral("fake@gx10");
    helper->setDescription(description);
    ProviderInstance instance;
    instance.name = QStringLiteral("gx10");
    instance.type = QStringLiteral("fugue-helper");
    instance.address = QStringLiteral("http://gx10.example.ts.net:8787");
    world.providers.append(ProviderEntry{instance, helper});
    return helper;
}

// fugue/readkept: a provider node that reads a kept latent (its request names the latent's hash) and gives text.
class ReadKeptKernel : public FakeGenerateKernel {
public:
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> made = FakeGenerateKernel::request(context, selection);
        made.value().params = QJsonObject{{"read", context.input("latent").json().toObject().value("hash").toString()}};
        return made;
    }
};

// A paired helper: a remote instance that does not share this machine's files.
std::shared_ptr<FakeProvider> pairedHelper(World &world, const QString &name) {
    const auto helper = world.provider(name, {"any"}, "http://gx10.example.ts.net:8787");
    world.providers.last().instance.type = QStringLiteral("fugue-helper");
    Description description = imageDescription({"any"});
    description.sharesFilesystem = false;
    description.engine = QStringLiteral("fake@gx10"); // the host's own engine id, as a real helper's: its results are its own in the cache
    helper->setDescription(description);
    return helper;
}

QJsonObject elsewhere() {
    return QJsonObject{{"resource", "fugue/lora"}, {"hash", sha256(QByteArray("only-on-the-host"))}, {"name", "only-on-the-host.safetensors"}};
}

QJsonObject stagedGraph(const QJsonObject &modelHandle) {
    return QJsonObject{{"g", node("fugue/staged", {{"prompt", "a cat"}, {"model", modelHandle}})},
                       {"s", node("fugue/save", {{"value", from("g.text")}})}};
}

void addStagedType(World &world) {
    world.type("fugue/staged",
               "'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'model', 'type': 'fugue/lora', 'optional': true}],"
               "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
               nullptr);
    world.kernels.add("fugue/staged", std::make_shared<StagedKernel>());
}


// "Run on" (#405): a node of a capability a helper can run, which any instance here offers.
class RunOnKernel : public FakeGenerateKernel {
public:
    explicit RunOnKernel(QString capability = QStringLiteral("text.encode"), QString device = {}) : m_capability(std::move(capability)), m_device(std::move(device)) {}
    Requirement requirement(const NodeType &type, const Values &inputs) const override {
        Requirement requirement = FakeGenerateKernel::requirement(type, inputs);
        requirement.capability = m_capability;
        requirement.model = {};
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> request = FakeGenerateKernel::request(context, selection);
        request->capability = m_capability;
        if (!m_device.isEmpty())
            request->params.insert(QStringLiteral("device"), m_device);
        return request;
    }

private:
    QString m_capability, m_device;
};

Description stageDescription(bool sharesFiles, const QString &capability = QStringLiteral("text.encode")) {
    Description description = imageDescription({"any"});
    description.capabilities.first().capability = capability;
    description.sharesFilesystem = sharesFiles;
    return description;
}

// This machine and gx10 (a paired helper), both offering the stage; the graph's one node has `runOn` and `pin`.
struct RunOnWorld {
    World world;
    std::shared_ptr<FakeProvider> local;
    std::shared_ptr<FakeProvider> host;
    explicit RunOnWorld(const QString &capability = QStringLiteral("text.encode"), const QString &device = {}) {
        world.type("fugue/stage",
                   "'inputs': [{'name': 'prompt', 'type': 'text'}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
                   nullptr);
        world.kernels.add("fugue/stage", std::make_shared<RunOnKernel>(capability, device));
        local = world.provider("This machine", {"any"});
        local->setDescription(stageDescription(true, capability));
        host = pairedHelper(world, "gx10");
        host->setDescription([capability] {
            Description description = stageDescription(false, capability);
            description.engine = QStringLiteral("fake@gx10");
            return description;
        }());
    }
    CompiledGraph graph(const QString &runOn, const QString &pin = {}) {
        QJsonObject g = node("fugue/stage", {{"prompt", "a cat"}});
        if (!pin.isEmpty())
            g.insert("provider", pin);
        return world.graph(QJsonObject{{"g", g}, {"s", node("fugue/save", {{"value", from("g.text")}})}}, runOn);
    }
};

// A provider whose one job reports a preview frame and then finishes.
class PreviewingProvider : public Provider {
public:
    void describe(Reply<Description> reply) override { later(std::move(reply), Result<Description>(imageDescription({"flux"}))); }
    void submit(const JobRequest &request, Reply<QString> reply) override {
        m_request = request;
        later(std::move(reply), Result<QString>(QStringLiteral("job-1")));
    }
    void status(const QString &, Reply<JobStatus> reply) override { later(std::move(reply), Result<JobStatus>(m_status)); }
    void cancel(const QString &, Reply<QString> reply) override { later(std::move(reply), Result<QString>(m_status.state)); }
    void result(const QString &, Reply<JobResult> reply) override {
        const QString path = m_request.outputDir + "/result.txt";
        QFile file(path);
        if (file.open(QIODevice::WriteOnly))
            file.write("a picture");
        later(std::move(reply), Result<JobResult>(JobResult{{{"result", QJsonObject{{"path", path}}}}, {}}));
    }

    bool submitted() const { return !m_request.outputDir.isEmpty(); }
    void report(const QString &state, const QByteArray &preview) {
        m_status.state = state;
        m_status.progress = 0.25;
        m_status.preview = preview;
        emit statusChanged(QStringLiteral("job-1"), m_status);
    }

private:
    JobRequest m_request;
    JobStatus m_status;
};

} // namespace

class TestSchedulerProviders : public QObject {
    Q_OBJECT

private slots:
    // What a helper last said is kept on disk (#492): every test starts without it.
    void init() { QFile::remove(stateDir() + QStringLiteral("/paired_helpers.json")); }

    // --- provider nodes (8.3, 8.11) ---

    void aProviderNodeRunsAsAJobOnTheProviderSelected() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        const CompiledGraph graph = world.graph(generateGraph("a cat"));

        const RunFolder folder = world.folder();
        Run run(graph, folder, world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        const QString job = provider->jobs().first();
        const JobRequest sent = provider->submitted(job);
        QCOMPARE(sent.capability, QStringLiteral("image.generate"));
        QCOMPARE(sent.params.value("prompt").toString(), QStringLiteral("a cat"));
        QCOMPARE(sent.model.value("name").toString(), QStringLiteral("flux"));
        QCOMPARE(sent.outputDir, folder.path() + "/nodes/g");

        provider->progress(job, 0.5, "sampling");
        provider->finish(job, picture);
        QTRY_VERIFY(run.isFinished());

        const RunOutcome outcome = run.outcome();
        QCOMPARE(outcome.status, RunStatus::Ok);
        QCOMPARE(outcome.outputs.value("g").value("text").text(), QStringLiteral("a picture"));
        QCOMPARE(outcome.outputs.value("g").value("model").text(), QStringLiteral("flux"));
        const QList<QJsonObject> events = folder.events();
        QCOMPARE(trace(events), (QStringList{"run.started", "node.running g", "node.done g", "node.running s",
                                             "node.done s", "run.done ok"}));
        QJsonObject progress;
        for (const QJsonObject &event : events)
            if (event.value("event").toString() == QLatin1String("node.progress"))
                progress = event;
        QCOMPARE(progress.value("node").toString(), QStringLiteral("g"));
        QCOMPARE(progress.value("value").toDouble(), 0.5);
        QCOMPARE(progress.value("stage").toString(), QStringLiteral("sampling"));

        // run.json says which provider, engine and model served the node.
        const QJsonObject served = folder.state().value("providers").toObject().value("g").toObject();
        QCOMPARE(served.value("instance").toString(), QStringLiteral("This machine"));
        QCOMPARE(served.value("engine").toString(), QStringLiteral("fake"));
        QCOMPARE(served.value("model").toObject().value("name").toString(), QStringLiteral("flux"));

        // The same graph again is a cache hit: no second job.
        const Ran again = world.run(graph);
        QCOMPARE(again.outcome.status, RunStatus::Ok);
        QCOMPARE(provider->jobs().size(), 1);
        QCOMPARE(trace(again.events), (QStringList{"run.started", "node.cached g", "node.cached s", "run.done ok"}));
    }

    // The inputs a provider node means are what it runs with and is keyed by: another way to say the same is a cache hit.
    void aProviderNodeRunsAndIsKeyedByTheInputsItMeans() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.kernels.add("fugue/generate", std::make_shared<MeaningKernel>());
        {
            Run run(world.graph(generateGraph("old one")), world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(provider->jobs().size(), 1);
            QCOMPARE(provider->submitted(provider->jobs().first()).params.value("prompt").toString(), QStringLiteral("plain"));
            provider->finish(provider->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
        }
        for (const char *same : {"plain", "old two"}) {
            const Ran hit = world.run(world.graph(generateGraph(same)));
            QCOMPARE(trace(hit.events), (QStringList{"run.started", "node.cached g", "node.cached s", "run.done ok"}));
        }
        QCOMPARE(provider->jobs().size(), 1);
    }

    void theKeyUsesTheEngineAndModelNotTheInstance() {
        World world;
        const auto first = world.provider("This machine", {"flux"});
        const CompiledGraph graph = world.graph(generateGraph("a cat"));
        {
            Run run(graph, world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(first->jobs().size(), 1);
            first->finish(first->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
        }

        // The same engine and model at another address: the same key.
        world.providers.clear();
        const auto elsewhere = world.provider("Studio box", {"flux"}, "https://studio.example.ts.net");
        const Ran hit = world.run(graph);
        QCOMPARE(trace(hit.events), (QStringList{"run.started", "node.cached g", "node.cached s", "run.done ok"}));
        QVERIFY(elsewhere->jobs().isEmpty());

        // Another engine is another key, so the node runs.
        world.providers.clear();
        const auto other = world.provider("Other engine", {"flux"});
        other->setDescription(imageDescription({"flux"}, "other"));
        Run run(graph, world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(other->jobs().size(), 1);
        other->finish(other->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().ran, QStringList{"g"});
    }

    void aMissingModelIsAnErrorOnTheNodeWhenTheRunReachesIt() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        QJsonObject nodes = generateGraph("a cat", model("no-such-model"));
        nodes.insert("d", node("fugue/text", {{"text", "beside"}}));
        nodes.insert("t", node("fugue/save", {{"value", from("d.text")}}));

        const Ran ran = world.run(world.graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(ran.outcome.errors.size(), 1);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("model_missing"));
        QCOMPARE(ran.outcome.errors.first().severity, Error::Severity::Error);
        QCOMPARE(ran.outcome.errors.first().node, QStringLiteral("g"));
        QCOMPARE(traceOf(ran.events, {"g", "s"}),
                 (QStringList{"node.error g model_missing", "node.skipped s upstream_failed"}));
        QCOMPARE(ran.outcome.states.value("t"), NodeState::Cached);
        QVERIFY(provider->jobs().isEmpty());
    }

    void aJobsPreviewFrameBecomesAnEvent() {
        World world;
        auto provider = std::make_shared<PreviewingProvider>();
        ProviderInstance instance;
        instance.name = QStringLiteral("This machine");
        instance.type = QStringLiteral("fake");
        world.providers.append(ProviderEntry{instance, provider});

        const RunFolder folder = world.folder();
        Run run(world.graph(generateGraph("a cat")), folder, world.environment());
        run.start();
        QTRY_VERIFY(provider->submitted());
        // The status may come before the reply that carries the job id.
        provider->report("running", "png bytes");
        QTRY_VERIFY(!trace(folder.events(), true).filter("node.progress").isEmpty());
        provider->report("done", {});
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);

        QJsonObject preview;
        for (const QJsonObject &event : folder.events())
            if (event.value("event").toString() == QLatin1String("node.preview"))
                preview = event;
        QCOMPARE(preview.value("node").toString(), QStringLiteral("g"));
        QFile file(preview.value("image").toObject().value("path").toString());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("png bytes"));
    }

    void aFailedJobIsTheNodesError() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        const RunFolder folder = world.folder();
        Run run(world.graph(generateGraph("a cat")), folder, world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->fail(provider->jobs().first(), makeError("provider_unreachable", "The server went away."));
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("provider_unreachable"));
        QCOMPARE(run.outcome().errors.first().node, QStringLiteral("g"));
        QCOMPARE(traceOf(folder.events(), {"g", "s"}),
                 (QStringList{"node.running g", "node.error g provider_unreachable", "node.skipped s upstream_failed"}));
    }

    // node.error names the place off this computer the job went to (`host`), so the failure is said of it and not of this computer (owner's test,
    // 2026-12-08); a job that went to this computer has none.
    void aFailedJobOffThisComputerNamesWhereItWent() {
        for (const QString &address : {QString(), QStringLiteral("https://studio.example.ts.net")}) {
            World world;
            const auto provider = world.provider("Studio box", {"flux"}, address);
            const RunFolder folder = world.folder();
            Run run(world.graph(generateGraph("a cat")), folder, world.environment());
            run.start();
            QTRY_COMPARE(provider->jobs().size(), 1);
            provider->fail(provider->jobs().first(), makeError("model_missing", "No such file."));
            QTRY_VERIFY(run.isFinished());
            QJsonObject failed;
            for (const QJsonObject &event : folder.events())
                if (event.value("event").toString() == QLatin1String("node.error"))
                    failed = event;
            QCOMPARE(failed.value("node").toString(), QStringLiteral("g"));
            QCOMPARE(failed.value("host").toString(), address.isEmpty() ? QString() : QStringLiteral("Studio box"));
        }
    }

    // --- lanes (9.2) ---

    void aProviderInstanceRunsOneJobAtATime() {
        World world;
        const auto provider = world.provider("Studio box", {"flux"}, "https://studio.example.ts.net");
        const QJsonObject nodes{{"g1", node("fugue/generate", {{"prompt", "one"}})},
                                {"g2", node("fugue/generate", {{"prompt", "two"}})},
                                {"s1", node("fugue/save", {{"value", from("g1.text")}})},
                                {"s2", node("fugue/save", {{"value", from("g2.text")}})}};
        const RunFolder folder = world.folder();
        Run run(world.graph(nodes), folder, world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        // Both were ready in the same pass, and only one was started.
        QCOMPARE(traceOf(folder.events(), {"g1", "g2"}), QStringList{"node.running g1"});
        provider->finish(provider->jobs().at(0), picture);
        QTRY_COMPARE(provider->jobs().size(), 2);
        provider->finish(provider->jobs().at(1), {{"result.txt", "another"}});
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(traceOf(folder.events(), {"g1", "g2"}),
                 (QStringList{"node.running g1", "node.done g1", "node.running g2", "node.done g2"}));
    }

    void twoInstancesRunTheirJobsSideBySide() {
        World world;
        const auto first = world.provider("Studio box", {"flux"}, "https://studio.example.ts.net");
        const auto second = world.provider("Other box", {"flux"}, "https://other.example.ts.net");
        QJsonObject pinned = node("fugue/generate", {{"prompt", "two"}});
        pinned.insert("provider", "Other box");
        const QJsonObject nodes{{"g1", node("fugue/generate", {{"prompt", "one"}})},
                                {"g2", pinned},
                                {"s1", node("fugue/save", {{"value", from("g1.text")}})},
                                {"s2", node("fugue/save", {{"value", from("g2.text")}})}};
        Run run(world.graph(nodes), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(first->jobs().size(), 1);
        QTRY_COMPARE(second->jobs().size(), 1);
        first->finish(first->jobs().first(), picture);
        second->finish(second->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aJobOnThisMachineTakesTheGpuLane() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        QSemaphore entered;
        QSemaphore released;
        world.kernel("fugue/gpu", [&](const NodeContext &context) -> Result<Values> {
            entered.release();
            released.acquire();
            return Values{{"text", context.input("text")}};
        });
        const QJsonObject nodes{{"a", node("fugue/gpu", {{"text", "x"}})},
                                {"g", node("fugue/generate", {{"prompt", "one"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})},
                                {"t", node("fugue/save", {{"value", from("g.text")}})}};
        const RunFolder folder = world.folder();
        Run run(world.graph(nodes), folder, world.environment());
        run.start();
        QTRY_VERIFY(entered.available() > 0);
        // The GPU node holds the lane, so the local job has not been started.
        QCOMPARE(traceOf(folder.events(), {"a", "g"}), QStringList{"node.running a"});
        released.release();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->finish(provider->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(traceOf(folder.events(), {"a", "g"}),
                 (QStringList{"node.running a", "node.done a", "node.running g", "node.done g"}));
    }

    void aJobOnARemoteInstanceDoesNotTakeTheGpuLane() {
        World world;
        const auto provider = world.provider("Studio box", {"flux"}, "https://studio.example.ts.net");
        QSemaphore released;
        world.kernel("fugue/gpu", [&](const NodeContext &context) -> Result<Values> {
            released.acquire();
            return Values{{"text", context.input("text")}};
        });
        const QJsonObject nodes{{"a", node("fugue/gpu", {{"text", "x"}})},
                                {"g", node("fugue/generate", {{"prompt", "one"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})},
                                {"t", node("fugue/save", {{"value", from("g.text")}})}};
        Run run(world.graph(nodes), world.folder(), world.environment());
        run.start();
        // The job is submitted while the GPU node is still running.
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->finish(provider->jobs().first(), picture);
        released.release();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    // --- cancel (9.6) ---

    void cancelCancelsTheProviderJobAndWaitsForIt() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        QStringList states;
        connect(provider.get(), &Provider::statusChanged, this,
                [&](const QString &, const JobStatus &status) { states.append(status.state); });
        const RunFolder folder = world.folder();
        Run run(world.graph(generateGraph("a cat")), folder, world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        run.cancel();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(states, QStringList{"cancelled"});
        QCOMPARE(run.outcome().status, RunStatus::Cancelled);
        QVERIFY(run.outcome().errors.isEmpty());
        QCOMPARE(trace(folder.events()),
                 (QStringList{"run.started", "node.running g", "node.skipped g cancelled", "node.skipped s cancelled",
                              "run.done cancelled"}));
    }

    // --- a node of several jobs (#138) ---

    void aNodeCanRunSeveralJobsInTurnAndItsBarSpansThemAll() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.type("fugue/generate-chunks",
                   "'inputs': [{'name': 'prompt', 'type': 'text'}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
                   nullptr);
        const auto kernel = std::make_shared<ChunkedKernel>(2);
        world.kernels.add("fugue/generate-chunks", kernel);
        const QJsonObject nodes{{"g", node("fugue/generate-chunks", {{"prompt", "a cat"}})},
                                {"s", node("fugue/save", {{"value", from("g.text")}})}};
        const RunFolder folder = world.folder();
        Run run(world.graph(nodes), folder, world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->progress(provider->jobs().at(0), 0.5, "chunk");
        provider->finish(provider->jobs().at(0), picture);
        QTRY_COMPARE(provider->jobs().size(), 2); // the next job, on the same provider
        QCOMPARE(provider->submitted(provider->jobs().at(1)).params.value("prompt").toString(), QStringLiteral("part 1"));
        QCOMPARE(provider->submitted(provider->jobs().at(1)).outputDir, provider->submitted(provider->jobs().at(0)).outputDir);
        provider->progress(provider->jobs().at(1), 0.5, "chunk");
        provider->finish(provider->jobs().at(1), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QCOMPARE(kernel->m_abandoned.load(), 0);
        QList<double> values;
        for (const QJsonObject &event : folder.events())
            if (event.value("event").toString() == QLatin1String("node.progress"))
                values.append(event.value("value").toDouble());
        QCOMPARE(values, (QList<double>{0.25, 0.75}));
    }

    void cancellingANodeOfSeveralJobsLetsItCleanUp() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.type("fugue/generate-chunks",
                   "'inputs': [{'name': 'prompt', 'type': 'text'}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
                   nullptr);
        const auto kernel = std::make_shared<ChunkedKernel>(3);
        world.kernels.add("fugue/generate-chunks", kernel);
        const QJsonObject nodes{{"g", node("fugue/generate-chunks", {{"prompt", "a cat"}})},
                                {"s", node("fugue/save", {{"value", from("g.text")}})}};
        Run run(world.graph(nodes), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->finish(provider->jobs().at(0), picture);
        QTRY_COMPARE(provider->jobs().size(), 2);
        run.cancel();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Cancelled);
        QCOMPARE(kernel->m_abandoned.load(), 1);
    }

    void aFailedNodeIsAbandonedToo() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.type("fugue/generate-chunks",
                   "'inputs': [{'name': 'prompt', 'type': 'text'}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
                   nullptr);
        const auto kernel = std::make_shared<ChunkedKernel>(3);
        world.kernels.add("fugue/generate-chunks", kernel);
        const QJsonObject nodes{{"g", node("fugue/generate-chunks", {{"prompt", "a cat"}})},
                                {"s", node("fugue/save", {{"value", from("g.text")}})}};
        Run run(world.graph(nodes), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->fail(provider->jobs().at(0), makeError("helper_failed", "no"));
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(kernel->m_abandoned.load(), 1);
    }

    // --- residency (9.3) ---

    void aNodeThatReusesTheLoadedModelGoesFirst() {
        World world;
        const auto provider = world.provider("This machine", {"flux", "sdxl"});
        const QJsonObject nodes{{"g1", node("fugue/generate", {{"prompt", "one"}, {"model", model("flux")}})},
                                {"g2", node("fugue/generate", {{"prompt", "two"}, {"model", model("sdxl")}})},
                                {"g3", node("fugue/generate", {{"prompt", "three"}, {"model", model("flux")}})},
                                {"s1", node("fugue/save", {{"value", from("g1.text")}})},
                                {"s2", node("fugue/save", {{"value", from("g2.text")}})},
                                {"s3", node("fugue/save", {{"value", from("g3.text")}})}};
        Run run(world.graph(nodes), world.folder(), world.environment());
        run.start();
        QStringList served;
        for (int i = 0; i < 3; ++i) {
            QTRY_COMPARE(provider->jobs().size(), i + 1);
            const QString job = provider->jobs().at(i);
            served.append(provider->submitted(job).model.value("name").toString());
            provider->finish(job, {{"result.txt", QByteArray::number(i)}});
        }
        QTRY_VERIFY(run.isFinished());
        // In path order sdxl would be second; flux is loaded, so g3 goes before g2.
        QCOMPARE(served, (QStringList{"flux", "flux", "sdxl"}));
        QCOMPARE(run.outcome().ran.mid(0, 1), QStringList{"g1"});
        QVERIFY(run.outcome().ran.indexOf("g3") < run.outcome().ran.indexOf("g2"));
    }

    void outOfMemoryDropsTheLeastRecentlyUsedModelAndTriesAgain() {
        World world;
        const QJsonObject lora{{"resource", "fugue/lora"}, {"hash", sha256Of("lora")}, {"name", "detail.safetensors"}};
        const QString own = resourceIdentity(lora);
        std::atomic<int> attempts{0};
        world.kernel("fugue/gpu-model", [&](const NodeContext &) -> Result<Values> {
            if (++attempts == 1)
                return makeError("out_of_memory", "The GPU ran out of memory.");
            return Values{{"text", "loaded"}};
        });
        world.models.put("old");
        world.models.put(own);
        world.models.put("recent");

        const QJsonObject nodes{{"a", node("fugue/gpu-model", {{"model", lora}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        const Ran ran = world.run(world.graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(attempts.load(), 2);
        // Only the least recently used went, and the node's own model was used.
        QCOMPARE(world.models.keys(), (QStringList{"recent", own}));
        QCOMPARE(traceOf(ran.events, {"a"}), (QStringList{"node.running a", "node.running a", "node.done a"}));
    }

    void outOfMemoryWithNothingToDropIsTheNodesError() {
        World world;
        const QJsonObject lora{{"resource", "fugue/lora"}, {"hash", sha256Of("lora")}, {"name", "detail.safetensors"}};
        world.kernel("fugue/gpu-model", [](const NodeContext &) -> Result<Values> {
            return makeError("out_of_memory", "The GPU ran out of memory.");
        });
        world.models.put(resourceIdentity(lora)); // the node's own model is never the one dropped

        const QJsonObject nodes{{"a", node("fugue/gpu-model", {{"model", lora}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        const Ran ran = world.run(world.graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("out_of_memory"));
        QCOMPARE(world.calls.count("a"), 1);
        QCOMPARE(world.models.keys().size(), 1);
    }

    void beforeGpuWorkModelsAreDroppedWhileMemoryIsShort() {
        World world;
        world.type("fugue/gpu-big",
                   "'needs': {'gpu': {'api': 'any', 'vram_mb': 4000}},"
                   "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("text")}}; });
        world.models.put("oldest");
        world.models.put("older");
        world.models.put("newest");
        RunEnvironment environment = world.environment();
        // 8 GB in all, and each loaded model holds 3 GB.
        environment.freeGpuMemoryMb = [&world] { return qint64(8000 - 3000 * world.models.keys().size()); };

        const QJsonObject nodes{{"a", node("fugue/gpu-big", {{"text", "x"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        const RunOutcome outcome = runGraph(world.graph(nodes), world.folder(), environment);
        QCOMPARE(outcome.status, RunStatus::Ok);
        // 4 GB were needed: two models had to go, least recently used first.
        QCOMPARE(world.models.keys(), QStringList{"newest"});
    }

    // An unsaved workflow made from a template has no folder of its own: the store its document names is (14.2). A `skill`
    // input reaches the kernel as that folder, and as nothing when the document names no store.
    void anUnsavedWorkflowsSkillIsReadFromTheStoreItsDocumentNames() {
        World world;
        world.type("fugue/read-skill",
                   "'inputs': [{'name': 'skill', 'type': 'text', 'widget': 'skill'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("skill")}}; });
        const QString skill = inputsDir() + "/skills-0123456789/skills/poster";
        QVERIFY(QDir().mkpath(skill));
        QFile file(skill + "/SKILL.md");
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("---\nname: poster\ndescription: d\n---\n");
        file.close();
        const QJsonObject nodes{{"a", node("fugue/read-skill", {{"skill", "poster"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        RunOptions options;
        options.document = QJsonObject{{"skill_store", "0123456789"}};
        const RunOutcome found = runGraph(world.graph(nodes), world.folder(), world.environment(), options);
        QCOMPARE(found.status, RunStatus::Ok);
        QCOMPARE(found.outputs.value("a").value("text").text(), QFileInfo(skill).canonicalFilePath());

        const RunOutcome none = runGraph(world.graph(nodes), world.folder(), world.environment());
        QCOMPARE(none.status, RunStatus::Failed);
        QCOMPARE(none.errors.value(0).code, QString("skill_invalid"));
    }

    // 8.10: a provider Fugue started (the helper) gives its memory back only by stopping, so
    // when the last model it was recorded holding is dropped, it is told to shut down.
    void droppingTheLastModelOfAProviderShutsItDown() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.type("fugue/gpu-big",
                   "'needs': {'gpu': {'api': 'any', 'vram_mb': 4000}},"
                   "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("text")}}; });
        RunEnvironment environment = world.environment();
        environment.freeGpuMemoryMb = [&world] { return qint64(8000 - 6000 * world.models.keys().size()); };

        const QJsonObject nodes{{"g", node("fugue/generate", {{"prompt", "one"}, {"model", model("flux")}})},
                                {"a", node("fugue/gpu-big", {{"text", from("g.text")}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        Run run(world.graph(nodes), world.folder(), environment);
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->finish(provider->jobs().first(), {{"result.txt", "cat"}});
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QVERIFY(world.models.keys().isEmpty());
        QTRY_COMPARE(provider->shutdowns(), 1);
    }

    // A node's own persistent program is among its models: making room for the node does not
    // stop the program it is about to use (7.3).
    void makingRoomKeepsTheNodesOwnProgram() {
        World world;
        QVERIFY(!hasErrors(world.registry.addManifest(json(
            "{'manifest': 1, 'id': 'fugue/gpu-prog', 'version': '1.0.0', 'name': 'Fake',"
            " 'runtime': {'kind': 'command', 'mode': 'persistent', 'entry': './run.sh'},"
            " 'needs': {'gpu': {'api': 'any', 'vram_mb': 4000}},"
            " 'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]}"))));
        world.kernel("fugue/gpu-prog", [](const NodeContext &context) -> Result<Values> {
            return Values{{"text", context.input("text")}};
        });
        world.models.put("program:fugue/gpu-prog"); // least recently used
        world.models.put("other");
        RunEnvironment environment = world.environment();
        environment.freeGpuMemoryMb = [&world] { return qint64(8000 - 3000 * world.models.keys().size()); };
        const QJsonObject nodes{{"a", node("fugue/gpu-prog", {{"text", "x"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        QCOMPARE(runGraph(world.graph(nodes), world.folder(), environment).status, RunStatus::Ok);
        QCOMPARE(world.models.keys(), QStringList{"program:fugue/gpu-prog"});
    }

    // A model on an instance with a job in flight is in use: it is not dropped.
    void makingRoomKeepsTheModelOfABusyInstance() {
        World world;
        const auto provider = world.provider("Studio", {"flux"}, "https://studio.example.ts.net");
        world.type("fugue/gpu-big",
                   "'needs': {'gpu': {'api': 'any', 'vram_mb': 4000}},"
                   "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("text")}}; });
        world.models.put("Studio\nflux");
        RunEnvironment environment = world.environment();
        environment.freeGpuMemoryMb = [] { return qint64(1000); };
        const QJsonObject nodes{{"a", node("fugue/generate", {{"prompt", "one"}, {"model", model("flux")}})},
                                {"b", node("fugue/gpu-big", {{"text", "x"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})},
                                {"t", node("fugue/save", {{"value", from("b.text")}})}};
        Run run(world.graph(nodes), world.folder(), environment);
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        QTRY_COMPARE(world.calls.count("b"), 1); // it ran while Studio was busy
        QVERIFY(world.models.contains("Studio\nflux"));
        QCOMPARE(provider->shutdowns(), 0);
        provider->finish(provider->jobs().first(), {{"result.txt", "cat"}});
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aFinalOutOfMemoryNamesWhatHoldsGpuMemory() {
        World world;
        world.kernel("fugue/gpu-model", [](const NodeContext &) -> Result<Values> {
            return makeError("out_of_memory", "The GPU ran out of memory.");
        });
        RunEnvironment environment = world.environment();
        environment.gpuProcesses = [] { return QList<GpuProcess>{GpuProcess{4242, "sd-server", 9876}}; };
        const QJsonObject lora{{"resource", "fugue/lora"}, {"hash", sha256Of("lora")}, {"name", "detail.safetensors"}};
        const QJsonObject nodes{{"a", node("fugue/gpu-model", {{"model", lora}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        const RunOutcome outcome = runGraph(world.graph(nodes), world.folder(), environment);
        QCOMPARE(outcome.status, RunStatus::Failed);
        const Error error = outcome.errors.first();
        QCOMPARE(error.code, QStringLiteral("out_of_memory"));
        QVERIFY2(error.message.contains("sd-server (pid 4242, 9.6 GB)"), qPrintable(error.message));
        QVERIFY2(error.hint.contains("omarchy-agent-local stop"), qPrintable(error.hint));
    }

    // --- checkGraph: what validate shows (9.1, 10.3, 8.5) ---

    void checkTellsCachedFromStaleAndRunsNothing() {
        World world;
        const char *graph = "{'a': {'type': 'fugue/text', 'inputs': {'text': 'fox'}},"
                            " 'b': {'type': 'fugue/join', 'inputs': {'a': {'from': 'a.text'}, 'b': '%1'}},"
                            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'b.text'}}}}";
        const CompiledGraph ranGraph = world.graph(QString::fromLatin1(graph).arg("!").toUtf8());

        GraphCheck check = checkGraph(ranGraph, world.environment());
        QCOMPARE(check.states.value("a"), NodeState::Stale);
        QCOMPARE(check.states.value("s"), NodeState::Stale);
        QCOMPARE(world.calls.total(), 0);
        QVERIFY(!QDir(world.dir.filePath("runs")).exists());

        const Ran ran = world.run(ranGraph);
        const QList<CacheEntry> before = world.cache->entries();
        world.clock.advance(3600);

        check = checkGraph(ranGraph, world.environment());
        QCOMPARE(check.states.value("a"), NodeState::Cached);
        QCOMPARE(check.states.value("b"), NodeState::Cached);
        QCOMPARE(check.states.value("s"), NodeState::Cached);
        QCOMPARE(check.keys, ran.outcome.keys);
        QVERIFY(check.warnings.isEmpty());

        check = checkGraph(world.graph(QString::fromLatin1(graph).arg("?").toUtf8()), world.environment());
        QCOMPARE(check.states.value("a"), NodeState::Cached);
        QCOMPARE(check.states.value("b"), NodeState::Stale);
        QCOMPARE(check.states.value("s"), NodeState::Stale);

        // Looking is not using: nothing ran and no last-used time moved.
        QCOMPARE(world.calls.total(), 3);
        const QList<CacheEntry> after = world.cache->entries();
        QCOMPARE(after.size(), before.size());
        for (int i = 0; i < after.size(); ++i)
            QCOMPARE(after.at(i).lastUsed, before.at(i).lastUsed);
        QCOMPARE(QDir(world.dir.filePath("runs")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
    }

    void checkShowsFrozenNodesAndWarnsWhenTheResultIsGone() {
        World world;
        const QJsonObject plain{{"a", node("fugue/text", {{"text", "fox"}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        const Ran ran = world.run(world.graph(plain));
        const QString key = ran.outcome.keys.value("a");
        QVERIFY(world.cache->hold(key, {"me", {}}));

        QJsonObject a = node("fugue/text", {{"text", "owl"}});
        a.insert("frozen", key);
        QJsonObject frozen = plain;
        frozen.insert("a", a);
        GraphCheck check = checkGraph(world.graph(frozen), world.environment());
        QCOMPARE(check.states.value("a"), NodeState::Frozen);
        QCOMPARE(check.states.value("s"), NodeState::Cached);
        QVERIFY(check.warnings.isEmpty());

        world.cache->letGo(key, "me");
        world.cache->clear();
        check = checkGraph(world.graph(frozen), world.environment());
        QCOMPARE(check.states.value("a"), NodeState::Stale);
        QCOMPARE(check.warnings.size(), 1);
        QCOMPARE(check.warnings.first().code, QStringLiteral("frozen_result_missing"));
        QCOMPARE(check.warnings.first().severity, Error::Severity::Warning);
        QCOMPARE(check.warnings.first().node, QStringLiteral("a"));
    }

    void checkCallsARandomizedSeedStale() {
        World world;
        const QJsonObject nodes{{"a", node("fugue/seeded", {{"seed", QJsonObject{{"auto", "random"}}}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        world.run(world.graph(nodes));
        const GraphCheck check = checkGraph(world.graph(nodes), world.environment());
        QCOMPARE(check.states.value("a"), NodeState::Stale);
        QCOMPARE(check.states.value("s"), NodeState::Stale);
        QCOMPARE(world.nextSeed, qint64(1001)); // checking drew no seed
    }

    // A provider kernel's own check is a warning on the node under validate, whether or not a provider serves it, and
    // is not asked by a run.
    void checkAsksAProviderKernelWhatItCanTellFromTheWrittenValues() {
        World world;
        const auto kernel = std::make_shared<CheckingKernel>();
        world.kernels.add("fugue/generate", kernel);
        GraphCheck check = checkGraph(world.graph(generateGraph("bad", model("no-such-model"))), world.environment());
        QCOMPARE(kernel->m_checked.load(), 1);
        // The kernel's own finding is an error (#600); the missing model stays a warning, as Get ready can fetch it.
        QStringList codes;
        for (const Error &error : check.checkErrors) {
            QCOMPARE(error.severity, Error::Severity::Error);
            codes << error.code + ":" + error.node + ":" + error.input;
        }
        QVERIFY2(codes.contains("input_invalid:g:prompt"), qPrintable(codes.join(", ")));
        QStringList warnings;
        for (const Error &warning : check.warnings) {
            QCOMPARE(warning.severity, Error::Severity::Warning);
            warnings << warning.code + ":" + warning.node + ":" + warning.input;
        }
        QVERIFY2(warnings.contains("model_missing:g:"), qPrintable(warnings.join(", ")));

        const auto provider = world.provider("This machine", {"flux"});
        check = checkGraph(world.graph(generateGraph("a cat", model("flux"))), world.environment());
        QVERIFY(check.warnings.isEmpty());
        QVERIFY(check.checkErrors.isEmpty());
        QCOMPARE(kernel->m_checked.load(), 2);
        QVERIFY(provider->jobs().isEmpty());
    }

    // A provider node's sizes are predicted as any node's (#601): the check asks its kernel.
    void checkPredictsAProviderNodesSizes() {
        struct Sizing : FakeGenerateKernel {
            PictureSizes outputSizes(const NodeContext &) const override { return {{"text", QSize(30, 20)}}; }
        };
        World world;
        world.kernels.add("fugue/generate", std::make_shared<Sizing>());
        world.provider("This machine", {"flux"});
        const GraphCheck check = checkGraph(world.graph(generateGraph("a cat")), world.environment());
        QCOMPARE(check.sizes.value("g").value("text"), QSize(30, 20));
    }

    // A kernel that says warning keeps it: a warning on the node, not a check error (the Dynamic Prompt's choice-dependent findings).
    // A model_missing is a warning wherever the node sits, wired or not.
    void checkKeepsAWarningTheKernelSetAndSplitsModelMissingTheSameForUnwiredNodes() {
        World world;
        world.kernels.add("fugue/generate", std::make_shared<CheckingKernel>());
        for (const bool wired : {true, false}) {
            for (const QString &prompt : {QStringLiteral("soft"), QStringLiteral("gone")}) {
                QJsonObject nodes = generateGraph(prompt);
                if (!wired)
                    nodes.remove("s");
                const GraphCheck check = checkGraph(world.graph(nodes), world.environment());
                const QString what = prompt + (wired ? " wired" : " unwired");
                QVERIFY2(check.checkErrors.isEmpty(), qPrintable(what));
                QStringList warnings;
                for (const Error &warning : check.warnings)
                    if (warning.severity == Error::Severity::Warning)
                        warnings << warning.code + ":" + warning.node;
                QVERIFY2(warnings.contains((prompt == "soft" ? "input_invalid" : "model_missing") + QString(":g")), qPrintable(what + ": " + warnings.join(",")));
            }
        }
    }

    // An unwired node's file literal is read as a run reads it: a relative one from the saved workflow's folder, "~" as the
    // home folder. A file that is not there is still the node's error.
    void checkReadsAnUnwiredNodesFileTheWayARunDoes() {
        World world;
        class FileKernel : public NodeKernel {
        public:
            Result<Values> run(const NodeContext &) override { return Values{}; }
            Errors check(const NodeContext &context) const override {
                const QString path = context.input("path").text();
                if (path.isEmpty() || QFileInfo::exists(path)) // not known: not judged
                    return {};
                return {makeInputError(QStringLiteral("file_not_found"), QStringLiteral("path"), QStringLiteral("No file at %1").arg(path))};
            }
        };
        world.kernels.add("fugue/load", std::make_shared<FileKernel>());
        QDir folder(world.dir.path());
        QVERIFY(folder.mkpath("flow/inputs"));
        QFile file(folder.filePath("flow/inputs/x.png"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        RunOptions options;
        options.workflow = folder.filePath("flow/w.fugue");
        const auto check = [&](const QString &path) {
            return checkGraph(world.graph(QJsonObject{{"l", node("fugue/load", {{"path", path}})}}), world.environment(), options);
        };
        QVERIFY2(check("inputs/x.png").checkErrors.isEmpty(), "a relative file is the workflow folder's");
        QCOMPARE(check("inputs/y.png").checkErrors.size(), 1);
        QVERIFY(check("inputs/y.png").checkErrors.first().message.contains(folder.filePath("flow/inputs/y.png")));
        // An unsaved workflow has no folder: the run's own answer is the error, not a second one here.
        options.workflow.clear();
        QVERIFY(check("inputs/x.png").checkErrors.isEmpty());
    }

    // 8.9: a node that loads a model from disk; validate warns while its file is not there.
    void checkReportsAModelThatIsNotOnDiskAsAWarning() {
        World world;
        const QJsonObject lora{{"resource", "fugue/lora"}, {"hash", sha256Of("check-lora")}, {"name", "check.safetensors"}};
        const QJsonObject nodes{{"a", node("fugue/gpu-model", {{"model", lora}})},
                                {"s", node("fugue/save", {{"value", from("a.text")}})}};
        const GraphCheck check = checkGraph(world.graph(nodes), world.environment());
        QCOMPARE(check.warnings.size(), 1);
        QCOMPARE(check.warnings.first().code, QStringLiteral("model_missing"));
        QCOMPARE(check.warnings.first().severity, Error::Severity::Warning);
        QCOMPARE(check.warnings.first().node, QStringLiteral("a"));
        QCOMPARE(check.warnings.first().input, QStringLiteral("model"));
        QCOMPARE(world.calls.count("a"), 0);

        // In Fugue's models folder (the test's own data folder), it is found.
        const QString path = dataDir() + "/models/lora/check.safetensors";
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("check-lora");
        file.close();
        const GraphCheck fine = checkGraph(world.graph(nodes), world.environment());
        QVERIFY(QFile::remove(path));
        QVERIFY2(fine.warnings.isEmpty(), qPrintable(fine.warnings.value(0).message));
    }

    // 8.5: the provider checks do not depend on the rest of the node's inputs being known.
    void checkReportsAMissingModelWhenTheSeedIsRandomized() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.type("fugue/generate-seeded",
                   "'inputs': [{'name': 'prompt', 'type': 'text'},"
                   " {'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999},"
                   " {'name': 'model', 'type': 'fugue/image-model', 'optional': true}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]",
                   nullptr);
        world.kernels.add("fugue/generate-seeded", std::make_shared<FakeGenerateKernel>());
        const QJsonObject nodes{{"g", node("fugue/generate-seeded", {{"prompt", "a cat"},
                                                                     {"seed", QJsonObject{{"auto", "random"}}},
                                                                     {"model", model("no-such-model")}})},
                                {"s", node("fugue/save", {{"value", from("g.text")}})}};
        const GraphCheck check = checkGraph(world.graph(nodes), world.environment());
        QCOMPARE(check.states.value("g"), NodeState::Stale);
        QCOMPARE(check.warnings.size(), 1);
        QCOMPARE(check.warnings.first().code, QStringLiteral("model_missing"));
        QCOMPARE(check.warnings.first().severity, Error::Severity::Warning);
        QCOMPARE(check.warnings.first().node, QStringLiteral("g"));
        QCOMPARE(world.nextSeed, qint64(1000)); // checking drew no seed
    }

    void checkReportsProviderProblemsWhenAnInputIsLinkedToANodeThatHasNotRun() {
        World world; // no provider at all
        QJsonObject nodes = generateGraph("unused", model("flux"));
        nodes.insert("p", node("fugue/text", {{"text", "a cat"}}));
        nodes.insert("g", node("fugue/generate", {{"prompt", from("p.text")}}));
        GraphCheck check = checkGraph(world.graph(nodes), world.environment());
        QCOMPARE(check.states.value("p"), NodeState::Stale);
        QCOMPARE(check.states.value("g"), NodeState::Stale);
        QCOMPARE(check.warnings.size(), 1);
        QCOMPARE(check.warnings.first().code, QStringLiteral("capability_unavailable"));
        QCOMPARE(check.warnings.first().node, QStringLiteral("g"));

        // With a provider that lacks the model, the linked prompt does not hide model_missing.
        nodes.insert("g", node("fugue/generate", {{"prompt", from("p.text")}, {"model", model("no-such-model")}}));
        const auto provider = world.provider("This machine", {"flux"});
        check = checkGraph(world.graph(nodes), world.environment());
        QCOMPARE(check.warnings.size(), 1);
        QCOMPARE(check.warnings.first().code, QStringLiteral("model_missing"));
    }

    // --- the host's ONNX CUDA add-on installs in the background (#997) ---

    void aJobOfAnOpThatNeedsTheAddonWaitsForItAndThenGoes() {
        RunOnWorld w(QStringLiteral("image.depth"));
        HostAddons addons;
        const auto addon = addons.get("gx10");
        addon->expectInstall();
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        const RunFolder folder = w.world.folder();
        Run run(w.graph("gx10"), folder, env);
        run.start();
        QTRY_VERIFY(folder.events().size() > 3);
        QTest::qWait(450); // several polls: nothing went
        QCOMPARE(w.host->jobs().size(), 0);
        addon->markInstalled();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aJobOfAnyOtherOpNeverWaits() {
        RunOnWorld w; // text.encode
        HostAddons addons;
        addons.get("gx10")->expectInstall();
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
    }

    void aHostWithNoAddonEntryNeverWaits() { // this computer: nobody made an entry for it
        RunOnWorld w(QStringLiteral("image.depth"));
        HostAddons addons;
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
    }

    void aHostThatCannotRunTheAddonFailsACudaNodePlainly() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("cuda"));
        HostAddons addons;
        addons.get("gx10")->skip("driver too old (535; needs 580)", false);
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("onnx_addon_unusable"));
        QVERIFY(run.outcome().errors.first().message.contains("driver too old"));
        QCOMPARE(w.host->jobs().size(), 0);
    }

    void aHostThatCannotRunTheAddonLetsADeviceAutoNodeGoOn() { // the helper falls back to the processor and says why
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("auto"));
        HostAddons addons;
        addons.get("gx10")->skip("driver too old (535; needs 580)", false);
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aProcessorNodeIsNeverGatedByTheAddon() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("cpu"));
        HostAddons addons;
        addons.get("gx10")->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        env.offerAddon = [](const QString &, const QString &, std::function<void(bool)>) { QFAIL("a processor node must not ask"); };
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aFailedInstallWithNobodyToAskFailsACudaNodeAndSaysWhatToDo() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("cuda"));
        HostAddons addons;
        addons.get("gx10")->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("onnx_addon_missing"));
        QVERIFY(run.outcome().errors.first().hint.contains("fugue pair --ssh gx10 --upgrade"));
        QCOMPARE(w.host->jobs().size(), 0); // no silent fallback
    }

    // With nobody to ask (the command line), a device auto node runs on the processor as before the add-on (the helper says why in its log):
    // only a node told to use CUDA needs it.
    void aFailedInstallWithNobodyToAskLetsADeviceAutoNodeGoOn() {
        for (const QString &device : {QString(), QStringLiteral("auto")}) {
            RunOnWorld w(QStringLiteral("image.depth"), device);
            HostAddons addons;
            addons.get("gx10")->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
            RunEnvironment env = w.world.environment();
            env.addons = &addons;
            Run run(w.graph("gx10"), w.world.folder(), env);
            run.start();
            QTRY_COMPARE(w.host->jobs().size(), 1);
            w.host->finish(w.host->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
            QCOMPARE(run.outcome().status, RunStatus::Ok);
        }
    }

    // A pod's (a fresh `fugue run` finds its failed add-on recorded): a device auto node runs on the pod's processor; a device cuda one
    // fails early, and the hint is the command that installs it on the running pod, its name quoted for the shell.
    void aPodsMissingAddonWithNobodyToAskNamesRunPodStart() {
        for (const QString &device : {QStringLiteral("auto"), QStringLiteral("cuda")}) {
            RunOnWorld w(QStringLiteral("image.depth"), device);
            for (auto &entry : w.world.providers)
                if (entry.instance.name == QLatin1String("gx10"))
                    entry.instance.type = QStringLiteral("runpod");
            HostAddons addons;
            noteRecordedAddon(*addons.get("gx10"), [] {
                RunPodState recorded;
                recorded.state = QStringLiteral("ready");
                recorded.addon = QStringLiteral("failed");
                recorded.addonNote = QStringLiteral("not enough free space");
                return recorded;
            }());
            RunEnvironment env = w.world.environment();
            env.addons = &addons;
            RunOptions options;
            options.remoteAllowed = {"gx10"}; // a pod is off this machine: the person allowed it
            Run run(w.graph("gx10"), w.world.folder(), env, options);
            run.start();
            if (device == QLatin1String("auto")) {
                QTRY_COMPARE(w.host->jobs().size(), 1);
                w.host->finish(w.host->jobs().first(), picture);
                QTRY_VERIFY(run.isFinished());
                QCOMPARE(run.outcome().status, RunStatus::Ok);
                continue;
            }
            QTRY_VERIFY(run.isFinished());
            QCOMPARE(run.outcome().errors.first().code, QStringLiteral("onnx_addon_missing"));
            QVERIFY2(run.outcome().errors.first().hint.contains("fugue runpod start --provider gx10`"), qPrintable(run.outcome().errors.first().hint));
            QCOMPARE(w.host->jobs().size(), 0);
        }
    }

    // A name the shell would split is quoted in the hint.
    void aPodsHintQuotesItsNameForTheShell() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("cuda"));
        for (auto &entry : w.world.providers)
            if (entry.instance.name == QLatin1String("gx10")) {
                entry.instance.type = QStringLiteral("runpod");
                entry.instance.name = QStringLiteral("My pod");
            }
        HostAddons addons;
        addons.get("My pod")->skip("not enough free space", true);
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        RunOptions options;
        options.remoteAllowed = {"My pod"};
        Run run(w.graph("My pod"), w.world.folder(), env, options);
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("onnx_addon_missing"));
        QVERIFY2(run.outcome().errors.first().hint.contains("fugue runpod start --provider 'My pod'`"), qPrintable(run.outcome().errors.first().hint));
    }

    void aYesToTheOfferInstallsItAndTheJobGoesAfter() {
        RunOnWorld w(QStringLiteral("image.depth"));
        HostAddons addons;
        const auto addon = addons.get("gx10");
        addon->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
        int retries = 0;
        addon->setRetry([&] {
            ++retries;
            addon->markInstalled(); // the real one starts a worker; the state it ends in is what a run sees
        });
        QString asked;
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        env.offerAddon = [&](const QString &instance, const QString &text, std::function<void(bool)> answer) {
            asked = instance + ": " + text;
            answer(true);
        };
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        QCOMPARE(retries, 1);
        QVERIFY(asked.startsWith("gx10: ") && asked.contains("0.7 GB"));
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aNoToTheOfferFailsTheNode() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("cuda"));
        HostAddons addons;
        const auto addon = addons.get("gx10");
        addon->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
        addon->setRetry([] { QFAIL("a no must not install"); });
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        env.offerAddon = [](const QString &, const QString &, std::function<void(bool)> answer) { answer(false); };
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("onnx_addon_missing"));
        QCOMPARE(w.host->jobs().size(), 0);
    }

    // Device auto runs on the processor without the add-on: a no to the offer lets it go on there, as on a host that has none.
    void aNoToTheOfferLetsADeviceAutoNodeGoOn() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("auto"));
        HostAddons addons;
        addons.get("gx10")->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
        int asked = 0;
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        env.offerAddon = [&asked](const QString &, const QString &, std::function<void(bool)> answer) {
            ++asked;
            answer(false);
        };
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QCOMPARE(asked, 1);
    }

    // Another Fugue (the window) installs the pod's add-on while a `fugue run` reads the record of before: a device cuda node fails with that,
    // not with the old failure and its "install it" hint; a device auto node goes on (the processor, as for a missing add-on).
    void anInstallInAnotherFugueFailsACudaNodeWithNobodyToAsk() {
        for (const QString &device : {QStringLiteral("auto"), QStringLiteral("cuda")}) {
            RunOnWorld w(QStringLiteral("image.depth"), device);
            HostAddons addons;
            RunPodState recorded;
            recorded.state = QStringLiteral("ready");
            recorded.podId = QStringLiteral("pod123abc");
            recorded.transport = QStringLiteral("ssh");
            recorded.addon = QStringLiteral("failed");
            recorded.addonNote = QStringLiteral("curl: (22) The requested URL returned error: 403");
            noteRecordedAddon(*addons.get("gx10"), recorded, [](const QString &) { return true; });
            QVERIFY(addons.get("gx10")->elsewhere());
            RunEnvironment env = w.world.environment();
            env.addons = &addons;
            Run run(w.graph("gx10"), w.world.folder(), env);
            run.start();
            if (device == QLatin1String("auto")) {
                QTRY_COMPARE(w.host->jobs().size(), 1);
                w.host->finish(w.host->jobs().first(), picture);
                QTRY_VERIFY(run.isFinished());
                QCOMPARE(run.outcome().status, RunStatus::Ok);
                continue;
            }
            QTRY_VERIFY(run.isFinished());
            const Error error = run.outcome().errors.first();
            QCOMPARE(error.code, QStringLiteral("onnx_addon_installing"));
            QVERIFY2(error.message.contains("being installed on this pod by another Fugue; try again in a few minutes"), qPrintable(error.message));
            QVERIFY(!error.message.contains("403"));
            QCOMPARE(w.host->jobs().size(), 0);
        }
    }

    // The failure says one sentence, then the last install's own words once: no reason nested in a reason.
    void aMissingAddonSaysWhyOnce() {
        RunOnWorld w(QStringLiteral("image.depth"), QStringLiteral("cuda"));
        HostAddons addons;
        addons.get("gx10")->install([](const std::function<void(const QString &)> &) { return QStringLiteral("curl: (22) The requested URL returned error: 403"); });
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().errors.first().message,
                 QStringLiteral("gx10 has no ONNX CUDA add-on, and this step needs it. Last install: curl: (22) The requested URL returned error: 403."));
    }

    // The question says the step "needs" the add-on only when it is told to use CUDA; device auto would run on the processor without it.
    void theOfferSaysNeedsOnlyForACudaStep() {
        for (const QString &device : {QStringLiteral("auto"), QStringLiteral("cuda")}) {
            RunOnWorld w(QStringLiteral("image.depth"), device);
            HostAddons addons;
            addons.get("gx10")->install([](const std::function<void(const QString &)> &) { return QStringLiteral("not enough free space"); });
            QString asked;
            RunEnvironment env = w.world.environment();
            env.addons = &addons;
            env.offerAddon = [&](const QString &, const QString &text, std::function<void(bool)> answer) {
                asked = text;
                answer(false);
            };
            Run run(w.graph("gx10"), w.world.folder(), env);
            run.start();
            if (device == QLatin1String("auto")) { // a no: the processor
                QTRY_COMPARE(w.host->jobs().size(), 1);
                w.host->finish(w.host->jobs().first(), picture);
            }
            QTRY_VERIFY(run.isFinished());
            if (device == QLatin1String("cuda"))
                QVERIFY2(asked.contains("which this step needs") && !asked.contains("faster"), qPrintable(asked));
            else
                QVERIFY2(asked.contains("runs faster with") && !asked.contains("needs"), qPrintable(asked));
        }
    }

    // The node's wait for the add-on is no part of its time (node.done's seconds, the next estimate's), and it is said as a wait (stage "addon").
    void theWaitForTheAddonIsNotTheNodesTime() {
        RunOnWorld w(QStringLiteral("image.depth"));
        HostAddons addons;
        const auto addon = addons.get("gx10");
        addon->expectInstall();
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        const RunFolder folder = w.world.folder();
        Run run(w.graph("gx10"), folder, env);
        run.start();
        QTest::qWait(700);
        addon->markInstalled();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        bool waited = false;
        double seconds = -1;
        for (const QJsonObject &event : folder.events()) {
            if (event.value("event") == QLatin1String("node.progress") && event.value("stage") == QLatin1String("addon"))
                waited = true;
            if (event.value("event") == QLatin1String("node.done") && event.value("node") == QLatin1String("g")) // the job's node
                seconds = event.value("seconds").toDouble();
        }
        QVERIFY(waited);
        QVERIFY2(seconds >= 0 && seconds < 0.5, qPrintable(QString::number(seconds)));
    }

    // A node that runs again in the same run (the host lost its kept result) is timed afresh: the first run's wait for the add-on is not
    // taken off the second run's time (which would clamp it to 0), and a second wait has its own time limit (not onnx_addon_timeout at once).
    void aNodeThatRunsAgainIsTimedWithoutItsEarlierWait() {
        World world;
        const auto helper = keepingHelper(world);
        Description description = imageDescription({"any"});
        description.sharesFilesystem = false;
        description.engine = QStringLiteral("fake@gx10");
        CapabilityOffer depth;
        depth.capability = QStringLiteral("image.depth");
        depth.models.append(offeredModel("any"));
        description.capabilities.append(depth);
        helper->setDescription(description);
        world.type("fugue/keptdepth", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.kernels.add("fugue/keptdepth", std::make_shared<KeptDepthKernel>());
        world.type("fugue/readkept", "'inputs': [{'name': 'latent', 'type': 'fugue/latent'}], 'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/readkept", std::make_shared<ReadKeptKernel>());
        HostAddons addons;
        const auto addon = addons.get("gx10");
        addon->expectInstall();
        RunEnvironment env = world.environment();
        env.addons = &addons;
        const RunFolder folder = world.folder();
        Run run(world.graph("{'k': {'type': 'fugue/keptdepth', 'provider': 'gx10', 'inputs': {'prompt': 'a'}},"
                            " 'r': {'type': 'fugue/readkept', 'provider': 'gx10', 'inputs': {'latent': {'from': 'k.latent'}}},"
                            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'r.text'}}}}"),
                folder, env);
        run.start();
        // The first run of k waits long for the add-on: most of its time limit.
        const int limit = PairOptions().addonMaxSeconds + 120;
        QTest::qWait(250);
        world.clock.advance(limit - 60);
        QTest::qWait(250);
        addon->markInstalled();
        int done = 0, reads = 0, makes = 0;
        bool waitedAgain = false;
        while (!run.isFinished()) {
            QTest::qWait(5);
            if (reads == 1 && !waitedAgain) { // the second run of k waits again (the add-on is installed again), 90 s: within its own limit
                waitedAgain = true;
                QTest::qWait(250);
                world.clock.advance(90);
                QTest::qWait(250);
                addon->markInstalled();
            }
            const QStringList jobs = helper->jobs();
            for (; done < jobs.size(); ++done) {
                const JobRequest sent = helper->submitted(jobs.at(done));
                if (sent.params.contains("read")) {
                    if (++reads == 1) { // k's result is gone: k runs again
                        addon->expectInstall();
                        helper->fail(jobs.at(done), makeError("blob_missing", "No such blob."));
                    } else {
                        helper->finish(jobs.at(done), {{"result.txt", "read"}});
                    }
                } else if (++makes == 1) {
                    helper->finish(jobs.at(done), {{"result.txt", "a@0"}});
                } else { // the second run of k works 4 s, much less than the first one's wait
                    world.clock.advance(4);
                    helper->finish(jobs.at(done), {{"result.txt", "a@0"}});
                }
            }
        }
        QVERIFY2(run.outcome().status == RunStatus::Ok, qPrintable(World::dump(run.outcome().errors)));
        QCOMPARE(makes, 2);
        QList<double> seconds;
        for (const QJsonObject &event : folder.events())
            if (event.value("event") == QLatin1String("node.done") && event.value("node") == QLatin1String("k"))
                seconds << event.value("seconds").toDouble();
        QCOMPARE(seconds.size(), 2);
        QCOMPARE(seconds.last(), 4.0); // its own work, not its wait (90 s), nor 0 from the first run's wait taken off
    }

    void aCancelledRunStopsWaitingForTheAddon() {
        RunOnWorld w(QStringLiteral("image.depth"));
        HostAddons addons;
        addons.get("gx10")->expectInstall();
        RunEnvironment env = w.world.environment();
        env.addons = &addons;
        Run run(w.graph("gx10"), w.world.folder(), env);
        run.start();
        QTest::qWait(300);
        run.cancel();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Cancelled);
        QCOMPARE(w.host->jobs().size(), 0);
    }

    // --- the workflow's "Run on" (#405) ---

    void runOnAHostSendsAStageThereWhateverIsLocal() {
        RunOnWorld w;
        Run run(w.graph("gx10"), w.world.folder(), w.world.environment());
        run.start();
        QTRY_COMPARE(w.host->jobs().size(), 1);
        QCOMPARE(w.local->jobs().size(), 0);
        w.host->finish(w.host->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void runOnLocalNeverUsesAHostEvenWhenThisMachineCannotServe() {
        RunOnWorld w;
        w.local->setDescribeErrors({makeError("provider_unreachable", "down.")});
        Run run(w.graph("local"), w.world.folder(), w.world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(w.host->jobs().size(), 0);
    }

    void withoutARunOnTheOrderStaysAsItWas() {
        RunOnWorld w;
        Run run(w.graph({}), w.world.folder(), w.world.environment());
        run.start();
        QTRY_COMPARE(w.local->jobs().size(), 1);
        QCOMPARE(w.host->jobs().size(), 0);
        w.local->finish(w.local->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
    }

    void aNodePinBeatsRunOn() {
        RunOnWorld w;
        Run run(w.graph("gx10", "This machine"), w.world.folder(), w.world.environment());
        run.start();
        QTRY_COMPARE(w.local->jobs().size(), 1);
        QCOMPARE(w.host->jobs().size(), 0);
        w.local->finish(w.local->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
    }

    void runOnAHostThatIsDownRefusesTheRunWithTheReasonAndStartsNothing() {
        RunOnWorld w;
        w.host->setDescribeErrors({makeError("provider_unreachable", "gx10 (http://gx10.example.ts.net:8787): timed out.")});
        Run run(w.graph("gx10"), w.world.folder(), w.world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(w.local->jobs().size(), 0); // no silent fallback
        const Errors errors = run.outcome().errors;
        QVERIFY(!errors.isEmpty());
        QCOMPARE(errors.first().code, QStringLiteral("provider_unreachable"));
        QVERIFY2(errors.first().message.contains("gx10 is not answering"), qPrintable(errors.first().message));
    }

    // The same refusal for this computer's default (#941) names the setting, not the workflow.
    void aDefaultPlaceThatIsDownSaysItIsThisComputers() {
        RunOnWorld w;
        w.host->setDescribeErrors({makeError("provider_unreachable", "gx10 (http://gx10.example.ts.net:8787): timed out.")});
        auto graph = w.graph("gx10");
        for (auto node = graph.nodes.begin(); node != graph.nodes.end(); ++node)
            node->runOnByDefault = true;
        Run run(graph, w.world.folder(), w.world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        const QString message = run.outcome().errors.value(0).message;
        QVERIFY2(message.contains("this computer runs AI nodes there") && !message.contains("this workflow"), qPrintable(message));
    }

    void runOnAnUnknownNameIsUnknownProvider() {
        RunOnWorld w;
        Run run(w.graph("nowhere"), w.world.folder(), w.world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("unknown_provider"));
        QCOMPARE(w.local->jobs().size(), 0);
    }

    void aNonStageNodeIgnoresRunOn() {
        World world;
        const auto local = world.provider("This machine", {"flux"});
        const auto host = pairedHelper(world, "gx10");
        Run run(world.graph(generateGraph("a cat"), "gx10"), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(local->jobs().size(), 1); // image.generate is not a stage a helper runs
        QCOMPARE(host->jobs().size(), 0);
        local->finish(local->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
    }

    void aPackNodePinnedToAHostIsRefusedInPlainWordsAndStartsNothing() {
        World world;
        const auto local = world.provider("This machine", {"any"});
        const auto host = pairedHelper(world, "gx10");
        Result<NodeType> type = NodeType::fromJson(json("{'manifest': 1, 'id': 'io.example.tools/shrink', 'version': '1.0.0', 'name': 'Shrink',"
                                                        " 'runtime': {'kind': 'command', 'entry': './shrink'},"
                                                        " 'inputs': [], 'outputs': [{'name': 'text', 'type': 'text'}]}"));
        QVERIFY(type.ok());
        type->packVersion = QStringLiteral("1.0.0");
        QVERIFY(!hasErrors(world.registry.add(*type)));
        world.registry.setPackVersion("io.example.tools", QStringLiteral("1.0.0"));
        QJsonObject g = node("io.example.tools/shrink", {});
        g.insert("provider", "gx10");
        Run run(world.graph(QJsonObject{{"g", g}, {"s", node("fugue/save", {{"value", from("g.text")}})}}), world.folder(), world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("pack_runs_here_only"));
        QVERIFY(run.outcome().errors.first().message.contains(QStringLiteral("pack nodes run on this computer only")));
        QCOMPARE(host->jobs().size(), 0);
        QCOMPARE(local->jobs().size(), 0);
    }

    // --- model files that are not on this machine (#395) ---

    void anAppWhoseModelIsOnlyOnThePairedHelperRunsThereAndRunJsonSaysSo() {
        World world;
        addStagedType(world);
        const auto local = world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        const RunFolder folder = world.folder();
        Run run(world.graph(stagedGraph(elsewhere())), folder, world.environment());
        run.start();
        QTRY_COMPARE(helper->jobs().size(), 1);
        helper->finish(helper->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QCOMPARE(local->jobs().size(), 0);
        const QJsonObject served = folder.state().value("providers").toObject().value("g").toObject();
        QCOMPARE(served.value("instance").toString(), QStringLiteral("gx10"));
        QVERIFY(served.value("remote").toBool());
    }

    void aGoneHelperWithALocalCopyRunsHere() {
        World world;
        addStagedType(world);
        const auto local = world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        helper->setDescribeErrors({makeError("provider_unreachable", "cannot reach it: timed out.")});
        const QString path = dataDir() + "/models/lora/staged-here.safetensors";
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("staged-here");
        file.close();
        const QJsonObject here{{"resource", "fugue/lora"}, {"hash", sha256Of("staged-here")}, {"name", "staged-here.safetensors"}};
        Run run(world.graph(stagedGraph(here)), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(local->jobs().size(), 1);
        local->finish(local->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(helper->jobs().size(), 0);
        QVERIFY(QFile::remove(path));
    }

    // An input the provider serves by name (no sha256) is not a model file missing here: the run stays where the order puts it.
    void aNameOnlyInputDoesNotSendTheNodeToThePairedHelper() {
        World world;
        addStagedType(world);
        const auto local = world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        const QJsonObject byName{{"resource", "fugue/lora"}, {"name", "served-by-name"}};
        Run run(world.graph(stagedGraph(byName)), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(local->jobs().size(), 1);
        local->finish(local->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(helper->jobs().size(), 0);
    }

    // A cached node did not run anywhere: run.json does not say it ran remotely.
    void aCacheHitIsNotRecordedAsRemote() {
        World world;
        addStagedType(world);
        const auto helper = pairedHelper(world, "gx10");
        const CompiledGraph graph = world.graph(stagedGraph(elsewhere()));
        {
            Run run(graph, world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(helper->jobs().size(), 1);
            helper->finish(helper->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
        }
        const RunFolder folder = world.folder();
        Run again(graph, folder, world.environment());
        again.start();
        QTRY_VERIFY(again.isFinished());
        QCOMPARE(helper->jobs().size(), 1);
        QVERIFY(!folder.state().value("providers").toObject().value("g").toObject().value("remote").toBool());
    }

    // #492: a result made on the helper stays in the cache under its engine id; with the host down it is served from there.
    void aResultMadeOnTheHelperIsServedFromTheCacheWhileItIsDown() {
        World world;
        addStagedType(world);
        const auto local = world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        const CompiledGraph graph = world.graph(stagedGraph(elsewhere()));
        {
            Run run(graph, world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(helper->jobs().size(), 1);
            helper->finish(helper->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
        }
        helper->setDescribeErrors({makeError("provider_unreachable", "cannot reach it: timed out.")});
        Run again(graph, world.folder(), world.environment());
        again.start();
        QTRY_VERIFY(again.isFinished());
        QCOMPARE(again.outcome().status, RunStatus::Ok);
        QCOMPARE(again.outcome().states.value("g"), NodeState::Cached);
        QCOMPARE(helper->jobs().size(), 1);
        QCOMPARE(local->jobs().size(), 0);
    }

    // The same with another input: nothing is cached for it, so the host being gone is the error, not a hang or a local run.
    void aCacheMissWhileTheHelperIsDownStillSaysSo() {
        World world;
        addStagedType(world);
        const auto local = world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        {
            Run run(world.graph(stagedGraph(elsewhere())), world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(helper->jobs().size(), 1);
            helper->finish(helper->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
        }
        helper->setDescribeErrors({makeError("provider_unreachable", "cannot reach it: timed out.")});
        QJsonObject other = stagedGraph(elsewhere());
        other.insert("g", node("fugue/staged", {{"prompt", "a dog"}, {"model", elsewhere()}}));
        Run run(world.graph(other), world.folder(), world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("provider_unreachable"));
        QCOMPARE(local->jobs().size(), 0);
    }

    // #491: a host that could never serve the node (it did not offer its capability when it last answered) is not named: the node fails
    // at selection with the model that is missing here, and no job is started on this machine to fail late.
    void aGoneHelperThatNeverOfferedTheCapabilityDoesNotHideTheMissingModel() {
        World world;
        addStagedType(world);
        const auto local = world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        Description offered = imageDescription({"any"});
        offered.capabilities = {CapabilityOffer{QStringLiteral("text.generate"), {}}};
        offered.engine = QStringLiteral("fake@gx10");
        rememberPairedHelper(world.providers.last().instance, offered);
        helper->setDescribeErrors({makeError("provider_unreachable", "cannot reach it: timed out.")});
        Run run(world.graph(stagedGraph(QJsonObject{{"resource", "fugue/lora"}, {"hash", sha256Of("not-anywhere")}, {"name", "not-anywhere.safetensors"}})),
                world.folder(), world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("model_missing"));
        QCOMPARE(local->jobs().size(), 0);
    }

    // Memory stands in only for a choice the live host could not make differently: a host that offered several models would pick one now.
    void aHelperThatOfferedSeveralModelsDoesNotAnswerFromTheCacheWhileDown() {
        World world;
        addStagedType(world);
        world.provider("This machine", {"any"});
        const auto helper = world.provider("gx10", {"a", "b"}, "http://gx10.example.ts.net:8787");
        world.providers.last().instance.type = QStringLiteral("fugue-helper");
        Description description = imageDescription({"a", "b"}, "fake@gx10");
        description.sharesFilesystem = false;
        helper->setDescription(description);
        const CompiledGraph graph = world.graph(stagedGraph(elsewhere()));
        {
            Run run(graph, world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(helper->jobs().size(), 1);
            helper->finish(helper->jobs().first(), picture);
            QTRY_VERIFY(run.isFinished());
        }
        helper->setDescribeErrors({makeError("provider_unreachable", "cannot reach it: timed out.")});
        Run again(graph, world.folder(), world.environment());
        again.start();
        QTRY_VERIFY(again.isFinished());
        QCOMPARE(again.outcome().status, RunStatus::Failed);
        QCOMPARE(again.outcome().errors.first().code, QStringLiteral("provider_unreachable"));
    }

    void aGoneHelperAndNoLocalCopyIsAClearErrorNotAHang() {
        World world;
        addStagedType(world);
        world.provider("This machine", {"any"});
        const auto helper = pairedHelper(world, "gx10");
        helper->setDescribeErrors({makeError("provider_unreachable", "cannot reach it: timed out.")});
        Run run(world.graph(stagedGraph(elsewhere())), world.folder(), world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        const Error error = run.outcome().errors.first();
        QCOMPARE(error.code, QStringLiteral("provider_unreachable"));
        QVERIFY(error.message.contains("gx10"));
        QCOMPARE(error.node, QStringLiteral("g"));
    }

    // --- a provider node mapped over a list (2.7, 8.7): one job per item, the instance held for all ---

    void aListIntoAProviderNodeSubmitsOneJobPerItemInOrder() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addMany(world, {"a", "b", "c"});
        const RunFolder folder = world.folder();
        Run run(world.graph(manyGenerate), folder, world.environment());
        run.start();

        // One job at a time: the next goes in when the one before it ends.
        QTRY_COMPARE(provider->jobs().size(), 1);
        QTest::qWait(30);
        QCOMPARE(provider->jobs().size(), 1);
        QCOMPARE(provider->submitted(provider->jobs().at(0)).outputDir, folder.path() + "/nodes/g/item-0");
        provider->progress(provider->jobs().at(0), 0.5, "sampling");
        provider->finish(provider->jobs().at(0), {{"result.txt", "A"}});
        QTRY_COMPARE(provider->jobs().size(), 2);
        QCOMPARE(provider->submitted(provider->jobs().at(1)).outputDir, folder.path() + "/nodes/g/item-1");
        provider->finish(provider->jobs().at(1), {{"result.txt", "B"}});
        QTRY_COMPARE(provider->jobs().size(), 3);
        provider->finish(provider->jobs().at(2), {{"result.txt", "C"}});
        QTRY_VERIFY(run.isFinished());

        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QCOMPARE(promptsOf(*provider), (QStringList{"a", "b", "c"}));
        QCOMPARE(texts(run.outcome().outputs.value("g").value("text")), (QStringList{"A", "B", "C"}));
        const QList<QJsonObject> events = folder.events();
        const QList<QJsonObject> items = eventsOf(events, "node.item", "g");
        QCOMPARE(items.size(), 3);
        QCOMPARE(items.at(2).value("item").toInt(), 2);
        QCOMPARE(eventsOf(events, "node.running", "g").size(), 1);
        // The progress of the first job is the first item's: (0 + 0.5) / 3.
        const QList<QJsonObject> bars = eventsOf(events, "node.progress", "g");
        QCOMPARE(bars.size(), 1);
        QCOMPARE(bars.first().value("item").toInt(), 0);
        QCOMPARE(bars.first().value("items").toInt(), 3);
        QVERIFY(qAbs(bars.first().value("value").toDouble() - 0.5 / 3) < 1e-9);
        const QJsonObject record = folder.state().value("nodes").toObject().value("g").toObject();
        QCOMPARE(record.value("items").toArray().size(), 3);
        QCOMPARE(record.value("items").toArray().at(1).toObject().value("state").toString(), QStringLiteral("done"));
        // One selection for the node.
        QCOMPARE(folder.state().value("providers").toObject().value("g").toObject().value("instance").toString(), QStringLiteral("This machine"));
    }

    void aMappedProviderNodeHoldsItsInstanceForEveryItem() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addMany(world, {"a", "b", "c"});
        // A second node on the same instance: it waits for every item of the first, whichever of the two starts first.
        QJsonObject nodes = json(manyGenerate);
        nodes.insert("h", node("fugue/generate", {{"prompt", "other"}}));
        nodes.insert("t", node("fugue/save", {{"value", from("h.text")}}));
        Run run(world.graph(nodes), world.folder(), world.environment());
        const RunOutcome outcome = runFinishing(run, *provider);
        QCOMPARE(outcome.status, RunStatus::Ok);
        const QStringList prompts = promptsOf(*provider);
        QCOMPARE(prompts.size(), 4);
        QVERIFY2(prompts == (QStringList{"other", "a", "b", "c"}) || prompts == (QStringList{"a", "b", "c", "other"}), qPrintable(prompts.join(",")));
    }

    void aSecondRunServesEveryProviderItemAndAChangedItemRunsAlone() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        const auto source = addMany(world, {"a", "b", "c"});
        const CompiledGraph graph = world.graph(manyGenerate);
        {
            Run run(graph, world.folder(), world.environment());
            QCOMPARE(runFinishing(run, *provider).status, RunStatus::Ok);
        }
        QCOMPARE(provider->jobs().size(), 3);
        {
            Run run(graph, world.folder(), world.environment());
            const RunOutcome again = runFinishing(run, *provider);
            QCOMPARE(again.status, RunStatus::Ok);
            QCOMPARE(texts(again.outputs.value("g").value("text")), (QStringList{"a@0", "b@0", "c@0"}));
        }
        QCOMPARE(provider->jobs().size(), 3); // all served from the cache
        *source = QStringList{"a", "B", "c"};
        Run run(graph, world.folder(), world.environment());
        const RunOutcome changed = runFinishing(run, *provider);
        QCOMPARE(provider->jobs().size(), 4);
        QCOMPARE(promptsOf(*provider).last(), QStringLiteral("B"));
        QCOMPARE(texts(changed.outputs.value("g").value("text")), (QStringList{"a@0", "B@0", "c@0"}));
    }

    void aFailedProviderItemStopsTheNodeAndTheRerunStartsThere() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addMany(world, {"a", "b", "c"});
        const CompiledGraph graph = world.graph(manyGenerate);
        {
            Run run(graph, world.folder(), world.environment());
            run.start();
            QTRY_COMPARE(provider->jobs().size(), 1);
            provider->finish(provider->jobs().at(0), {{"result.txt", "A"}});
            QTRY_COMPARE(provider->jobs().size(), 2);
            provider->fail(provider->jobs().at(1), makeError("node_failed", "the engine broke"));
            QTRY_VERIFY(run.isFinished());
            QCOMPARE(run.outcome().status, RunStatus::Failed);
            const Error error = run.outcome().errors.first();
            QCOMPARE(error.item, 1);
            QVERIFY2(error.message.startsWith("Item 2 of 3:"), qPrintable(error.message));
            QCOMPARE(provider->jobs().size(), 2); // item 3 never started
        }
        Run run(graph, world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 3); // item 1 is cached: the rerun starts at item 2
        QCOMPARE(promptsOf(*provider).at(2), QStringLiteral("b"));
        provider->finish(provider->jobs().at(2), {{"result.txt", "B"}});
        QTRY_COMPARE(provider->jobs().size(), 4);
        provider->finish(provider->jobs().at(3), {{"result.txt", "C"}});
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void cancellingAMappedProviderNodeCancelsTheItemInFlightAndStartsNoMore() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addMany(world, {"a", "b", "c"});
        Run run(world.graph(manyGenerate), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->finish(provider->jobs().at(0), {{"result.txt", "A"}});
        QTRY_COMPARE(provider->jobs().size(), 2);
        run.cancel();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Cancelled);
        QCOMPARE(provider->jobs().size(), 2);
        QCOMPARE(run.outcome().states.value("g"), NodeState::Skipped);
        // The provider was told to cancel the job in flight, and the one that ended stays done.
        QString inFlight, ended;
        provider->status(provider->jobs().at(1), [&](const Result<JobStatus> &status) { inFlight = status ? status->state : QString(); });
        provider->status(provider->jobs().at(0), [&](const Result<JobStatus> &status) { ended = status ? status->state : QString(); });
        QTRY_COMPARE(inFlight, QStringLiteral("cancelled"));
        QTRY_COMPARE(ended, QStringLiteral("done"));
    }

    void aListOfModelsIntoAProviderNodeIsRefused() {
        World world;
        world.provider("This machine", {"flux", "dev"});
        world.type("fugue/models", "'inputs': [], 'outputs': [{'name': 'model', 'type': 'fugue/image-model', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> {
                       return Values{{"model", Value::list({Value(model("flux")), Value(model("dev"))})}};
                   });
        Run run(world.graph("{'m': {'type': 'fugue/models'}, 'g': {'type': 'fugue/generate', 'inputs': {'prompt': 'x', 'model': {'from': 'm.model'}}},"
                " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}"),
                world.folder(), world.environment());
        run.start();
        QTRY_VERIFY(run.isFinished());
        QVERIFY(!run.outcome().errors.isEmpty());
        QCOMPARE(run.outcome().errors.first().code, QStringLiteral("list_not_mapped"));
    }

    void everyKeptItemIsCheckedAndOnlyTheOnesTheHostLostRunAgain() {
        World world;
        const auto helper = keepingHelper(world);
        addMany(world, {"a", "b", "c"});
        world.type("fugue/kept", "'sink': true, 'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.kernels.add("fugue/kept", std::make_shared<KeptKernel>());
        const CompiledGraph graph = world.graph("{'m': {'type': 'fugue/many'}, 'k': {'type': 'fugue/kept', 'inputs': {'prompt': {'from': 'm.items'}}}}");
        {
            Run run(graph, world.folder(), world.environment());
            const RunOutcome made = runFinishing(run, *helper);
            QVERIFY2(made.status == RunStatus::Ok, qPrintable(World::dump(made.errors)));
        }
        QCOMPARE(helper->jobs().size(), 3);
        QVERIFY(helper->asked.isEmpty());

        // The host still has all three: one question for the node, no job.
        {
            Run run(graph, world.folder(), world.environment());
            QCOMPARE(runFinishing(run, *helper).status, RunStatus::Ok);
        }
        QCOMPARE(helper->jobs().size(), 3);
        QCOMPARE(helper->asked.size(), 1);
        QCOMPARE(helper->asked.first().size(), 3);

        // It lost the second: that item alone runs again, with the warning.
        helper->gone = {KeptKernel::sha256Hex("b@0")};
        Run run(graph, world.folder(), world.environment());
        const RunOutcome outcome = runFinishing(run, *helper);
        QCOMPARE(outcome.status, RunStatus::Ok);
        QCOMPARE(helper->jobs().size(), 4);
        QCOMPARE(promptsOf(*helper).last(), QStringLiteral("b"));
        QStringList warned;
        for (const Error &error : outcome.errors)
            if (error.code == QLatin1String("kept_result_missing"))
                warned << error.message;
        QCOMPARE(warned.size(), 1);
        QVERIFY2(warned.first().startsWith("Item 2 of 3:"), qPrintable(warned.first()));
        QCOMPARE(outcome.outputs.value("k").value("latent").items().size(), 3);
    }

    // A frozen result whose files stay on a paired host (10.4, #735) is asked for like any kept result: the lease is renewed, and one
    // the host lost is a missing frozen result, so the node runs.
    void aFrozenResultKeptOnAHostIsAskedForAndRunsAgainWhenTheHostLostIt() {
        World world;
        const auto helper = keepingHelper(world);
        world.type("fugue/kept", "'sink': true, 'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.kernels.add("fugue/kept", std::make_shared<KeptKernel>());
        const auto graph = [&](const QString &prompt, const QString &frozen) {
            QJsonObject k{{"type", "fugue/kept"}, {"inputs", QJsonObject{{"prompt", prompt}}}};
            if (!frozen.isEmpty())
                k.insert("frozen", frozen);
            return world.graph(QJsonObject{{"k", k}});
        };
        const auto go = [&](const CompiledGraph &compiled) {
            Run run(compiled, world.folder(), world.environment());
            return runFinishing(run, *helper);
        };
        const QString key = go(graph("a", {})).keys.value("k");
        QVERIFY(world.cache->contains(key));

        const RunOutcome served = go(graph("b", key));
        QCOMPARE(served.states.value("k"), NodeState::Frozen);
        QCOMPARE(helper->asked.size(), 1);
        QCOMPARE(helper->jobs().size(), 1);

        helper->gone = {KeptKernel::sha256Hex("a@0")};
        const RunOutcome lost = go(graph("b", key));
        QVERIFY2(lost.status == RunStatus::Ok, qPrintable(World::dump(lost.errors)));
        QCOMPARE(helper->jobs().size(), 2);
        QCOMPARE(lost.states.value("k"), NodeState::Cached);
        QCOMPARE(lost.errors.first().code, QStringLiteral("frozen_result_missing"));
    }

    void aLostKeptBlobRemakesOnlyTheItemOfTheReaderInFlightAndEachItemOnce() {
        World world;
        const auto helper = keepingHelper(world);
        addMany(world, {"a", "b", "c"});
        world.type("fugue/kept", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.kernels.add("fugue/kept", std::make_shared<KeptKernel>());
        world.type("fugue/readkept", "'inputs': [{'name': 'latent', 'type': 'fugue/latent'}], 'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/readkept", std::make_shared<ReadKeptKernel>());
        // Both nodes are pinned to the host, so the latents stay on it.
        const char *graph = "{'m': {'type': 'fugue/many'}, 'k': {'type': 'fugue/kept', 'provider': 'gx10', 'inputs': {'prompt': {'from': 'm.items'}}},"
                            " 'r': {'type': 'fugue/readkept', 'provider': 'gx10', 'inputs': {'latent': {'from': 'k.latent'}}},"
                            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'r.text'}}}}";
        Run run(world.graph(graph), world.folder(), world.environment());
        run.start();
        int done = 0, reads = 0;
        while (!run.isFinished()) {
            QTest::qWait(5);
            const QStringList jobs = helper->jobs();
            for (; done < jobs.size(); ++done) {
                const JobRequest sent = helper->submitted(jobs.at(done));
                if (sent.params.contains("read")) {
                    ++reads;
                    if (reads == 2 || reads == 4) // item 2 of the reader loses its latent, and later item 3 does
                        helper->fail(jobs.at(done), makeError("blob_missing", "No such blob."));
                    else
                        helper->finish(jobs.at(done), {{"result.txt", "read"}});
                } else {
                    helper->finish(jobs.at(done), {{"result.txt", sent.params.value("prompt").toString().toUtf8()}});
                }
            }
        }
        QVERIFY2(run.outcome().status == RunStatus::Ok, qPrintable(World::dump(run.outcome().errors)));
        QStringList made;
        for (const QString &job : helper->jobs())
            if (helper->submitted(job).params.contains("prompt"))
                made << helper->submitted(job).params.value("prompt").toString();
        QCOMPARE(made, (QStringList{"a", "b", "c", "b", "c"})); // the lost ones only, once each
        QCOMPARE(reads, 5);
    }

    // #805: the helper's upscale ran out of GPU memory (a card shared with another program) and said so as out_of_memory,
    // not node_failed: the scheduler drops the least recently used resident model and sends the job again.
    void aJobThatRunsOutOfMemoryIsSentAgainAfterADrop() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        world.models.put("old");
        Run run(world.graph(generateGraph("a cat")), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->fail(provider->jobs().at(0), makeError("out_of_memory", "upscale: the GPU ran out of memory (need 836 MB, available 697 MB)"));
        QTRY_COMPARE(provider->jobs().size(), 2);
        QVERIFY(!world.models.contains("old"));
        provider->finish(provider->jobs().at(1), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
    }

    void aJobThatRunsOutOfMemoryWithNothingToDropFailsWithTheCodeAndTheNumbers() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        Run run(world.graph(generateGraph("a cat")), world.folder(), world.environment());
        run.start();
        QTRY_COMPARE(provider->jobs().size(), 1);
        provider->fail(provider->jobs().at(0), makeError("out_of_memory", "upscale: the GPU ran out of memory (need 836 MB, available 697 MB)"));
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Failed);
        const Error error = run.outcome().errors.first();
        QCOMPARE(error.code, QStringLiteral("out_of_memory"));
        QVERIFY2(error.message.contains("available 697 MB"), qPrintable(error.message));
        QCOMPARE(provider->jobs().size(), 1);
    }

    void anItemOutOfMemoryIsTriedAgainAloneAndTheNodeKeepsItsInstance() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addMany(world, {"a", "b", "c"});
        world.models.put("old"); // something to drop
        QJsonObject nodes = json(manyGenerate);
        nodes.insert("h", node("fugue/generate", {{"prompt", "other"}}));
        nodes.insert("t", node("fugue/save", {{"value", from("h.text")}}));
        Run run(world.graph(nodes), world.folder(), world.environment());
        run.start();
        int done = 0;
        bool failedOnce = false;
        while (!run.isFinished()) {
            QTest::qWait(5);
            const QStringList jobs = provider->jobs();
            for (; done < jobs.size(); ++done) {
                const QString prompt = provider->submitted(jobs.at(done)).params.value("prompt").toString();
                if (prompt == QLatin1String("b") && !failedOnce) {
                    failedOnce = true;
                    provider->fail(jobs.at(done), makeError("out_of_memory", "The GPU ran out of memory."));
                } else {
                    provider->finish(jobs.at(done), {{"result.txt", prompt.toUtf8()}});
                }
            }
        }
        QVERIFY2(run.outcome().status == RunStatus::Ok, qPrintable(World::dump(run.outcome().errors)));
        const QStringList prompts = promptsOf(*provider);
        // Item a once, item b twice (the retry), item c: and no other node's job in between.
        QVERIFY2(prompts == (QStringList{"other", "a", "b", "b", "c"}) || prompts == (QStringList{"a", "b", "b", "c", "other"}), qPrintable(prompts.join(",")));
        QVERIFY(!world.models.contains("old"));
    }

    void aListOfSeedsCountsUpFromEachSeed() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        world.type("fugue/seeds", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'seeds', 'type': 'number', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"seeds", Value::list({Value(10), Value(15)})}}; });
        const char *graph = "{'q': {'type': 'fugue/seeds'}, 'c': {'type': 'fugue/counted', 'inputs': {'seed': {'from': 'q.seeds'}, 'count': 2}},"
                            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'c.text'}}}}";
        Run run(world.graph(graph), world.folder(), world.environment());
        const RunOutcome outcome = runFinishing(run, *provider);
        QVERIFY2(outcome.status == RunStatus::Ok, qPrintable(World::dump(outcome.errors)));
        QCOMPARE(seedsOf(*provider), (QStringList{"10", "11", "15", "16"}));
    }

    // --- Count (2.7, 14.3): items at seed, seed + 1, ... ---

    void aCountMakesOneJobPerSeedAndNoCountReachesTheKernelOrTheKey() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        const char *three = "{'c': {'type': 'fugue/counted', 'inputs': {'seed': 5, 'count': 3}}, 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'c.text'}}}}";
        Run run(world.graph(three), world.folder(), world.environment());
        const RunOutcome outcome = runFinishing(run, *provider);
        QVERIFY2(outcome.status == RunStatus::Ok, qPrintable(World::dump(outcome.errors)));
        QCOMPARE(seedsOf(*provider), (QStringList{"5", "6", "7"}));
        QCOMPARE(texts(outcome.outputs.value("c").value("text")), (QStringList{"p@5", "p@6", "p@7"}));
        for (const QString &job : provider->jobs())
            QVERIFY(!provider->submitted(job).params.value("has_count").toBool());

        // Count 1 is the node as it was: one job, no list, and the key of an item of the batch is the single node's key.
        const char *single = "{'c': {'type': 'fugue/counted', 'inputs': {'seed': 6, 'count': 1}}, 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'c.text'}}}}";
        Run alone(world.graph(single), world.folder(), world.environment());
        const RunOutcome one = runFinishing(alone, *provider);
        QCOMPARE(provider->jobs().size(), 3); // the item at seed 6 was a cache hit
        QVERIFY(!one.outputs.value("c").value("text").isList());
        QCOMPARE(one.outputs.value("c").value("text").text(), QStringLiteral("p@6"));
    }

    void raisingCountMakesOnlyTheNewItemsAndASingleRunFirstMakesItAHit() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        const auto graphOf = [&](int count, int seed) {
            return world.graph(QJsonObject{{"c", node("fugue/counted", {{"seed", seed}, {"count", count}})},
                                           {"s", node("fugue/save", {{"value", from("c.text")}})}});
        };
        {
            Run run(graphOf(1, 3), world.folder(), world.environment()); // a single run at seed 3
            QCOMPARE(runFinishing(run, *provider).status, RunStatus::Ok);
        }
        {
            Run run(graphOf(4, 2), world.folder(), world.environment()); // seeds 2, 3, 4, 5: the one at 3 is a hit
            QCOMPARE(runFinishing(run, *provider).status, RunStatus::Ok);
        }
        QCOMPARE(seedsOf(*provider), (QStringList{"3", "2", "4", "5"}));
        {
            Run run(graphOf(5, 2), world.folder(), world.environment()); // 4 to 5: one job
            const RunOutcome outcome = runFinishing(run, *provider);
            QCOMPARE(texts(outcome.outputs.value("c").value("text")), (QStringList{"p@2", "p@3", "p@4", "p@5", "p@6"}));
        }
        QCOMPARE(seedsOf(*provider), (QStringList{"3", "2", "4", "5", "6"}));
    }

    void aCountWrapsItsSeedsPastTheSeedsMaximum() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        Run run(world.graph(QJsonObject{{"c", node("fugue/counted", {{"seed", 19}, {"count", 3}})}, {"s", node("fugue/save", {{"value", from("c.text")}})}}),
                world.folder(), world.environment());
        runFinishing(run, *provider);
        QCOMPARE(seedsOf(*provider), (QStringList{"19", "20", "0"}));
    }

    void aRandomSeedIsDrawnOncePerNodeAndRecorded() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        world.nextSeed = 11;
        const RunFolder folder = world.folder();
        Run run(world.graph(QJsonObject{{"c", node("fugue/counted", {{"seed", QJsonObject{{"auto", "random"}}}, {"count", 3}})},
                                        {"s", node("fugue/save", {{"value", from("c.text")}})}}),
                folder, world.environment());
        runFinishing(run, *provider);
        QCOMPARE(seedsOf(*provider), (QStringList{"11", "12", "13"}));
        QCOMPARE(folder.state().value("auto").toObject().value("c").toObject().value("seed").toInt(), 11);
        QCOMPARE(world.nextSeed, qint64(12)); // drawn once
    }

    void countMultipliesAListOfPromptsRunMajor() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        addMany(world, {"x", "y"});
        const char *graph = "{'m': {'type': 'fugue/many'}, 'c': {'type': 'fugue/counted', 'inputs': {'prompt': {'from': 'm.items'}, 'seed': 1, 'count': 2}},"
                            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'c.text'}}}}";
        Run run(world.graph(graph), world.folder(), world.environment());
        const RunOutcome outcome = runFinishing(run, *provider);
        QCOMPARE(outcome.status, RunStatus::Ok);
        QCOMPARE(promptsOf(*provider), (QStringList{"x", "x", "y", "y"}));
        QCOMPARE(seedsOf(*provider), (QStringList{"1", "2", "1", "2"}));
        QCOMPARE(texts(outcome.outputs.value("c").value("text")), (QStringList{"x@1", "x@2", "y@1", "y@2"}));
    }

    void theItemRecordOfACountNamesItsIndexAndSeedDownTheLinks() {
        World world;
        const auto provider = world.provider("This machine", {"flux"});
        addCounted(world);
        auto seen = std::make_shared<QList<QJsonObject>>();
        auto lock = std::make_shared<QMutex>();
        world.type("fugue/after", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [seen, lock](const NodeContext &context) -> Result<Values> {
                       QMutexLocker guard(lock.get());
                       seen->append(context.usedUpstream.value("c").toObject().value("item").toObject());
                       return Values{{"text", context.input("text")}};
                   });
        const char *graph = "{'c': {'type': 'fugue/counted', 'inputs': {'seed': 4, 'count': 3}},"
                            " 'd': {'type': 'fugue/after', 'inputs': {'text': {'from': 'c.text'}}},"
                            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'd.text'}}}}";
        Run run(world.graph(graph), world.folder(), world.environment());
        QCOMPARE(runFinishing(run, *provider).status, RunStatus::Ok);
        QCOMPARE(seen->size(), 3);
        for (int k = 0; k < 3; ++k) {
            QCOMPARE(seen->at(k).value("index").toInt(), k); // each call of Count gives one value: its item is its index
            QCOMPARE(seen->at(k).value("of").toInt(), 3);
            QCOMPARE(seen->at(k).value("seed").toInt(), 4 + k);
        }
    }

private:
    static QString sha256Of(const QByteArray &bytes) { return sha256(bytes); }
};

QTEST_GUILESS_MAIN(TestSchedulerProviders)
#include "test_scheduler_providers.moc"
