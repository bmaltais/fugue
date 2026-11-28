// Download on run (spec 8.3): a run placed on a host that lacks models lists them, asks once, has the host fetch each file by its source and
// starts by itself; the source of a model is found by its own record, by name and size, or through the workflow's own file a swapped file stands
// in for; the person chooses a version; the CLI does the same with --fetch-missing.
//
// Seam: RunService on its own run thread with a fake host (a FakeProvider at a private address) and a fake fetch; what the host has and where
// sources come from are given through RunSetup. No window, no network. The tests wait on events, never on a fixed time.

#include <QSignalSpy>
#include <QtTest>

#include <atomic>
#include <mutex>

#include "../engine/scheduler_support.h"
#include "cli/commands.h"
#include "cli/compile_step.h"
#include "engine/host_downloads.h"
#include "engine/model_use.h"
#include "nodes/builtin.h"
#include "run/run_service.h"

using namespace fugue;
using namespace fugue::test;

namespace {

const QString kHash = QStringLiteral("sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
const QString kOtherHash = QStringLiteral("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
const QString kFp8Hash = QStringLiteral("sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");
const qint64 kSize = 7751105712;

class SampleKernel : public FakeGenerateKernel {
public:
    Requirement requirement(const NodeType &type, const Values &inputs) const override {
        Requirement requirement = FakeGenerateKernel::requirement(type, inputs);
        requirement.capability = QStringLiteral("latent.sample");
        requirement.model = {};
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> request = FakeGenerateKernel::request(context, selection);
        request->capability = QStringLiteral("latent.sample");
        return request;
    }
};

KnownSource known(const QString &name, qint64 size, const QString &url, const QString &hash, const QString &from = QStringLiteral("catalog")) {
    return {name, QStringLiteral("fugue/diffusion-model"), size, QUrl(url), hash, from};
}

// The lookup a test gives the service: the sources it names, the files "on this machine" by name, and the host folders.
SourceLookup lookupOf(const QList<KnownSource> &sources, const QJsonArray &documentModels = {}, qint64 localSize = kSize) {
    SourceLookup lookup;
    lookup.known = sources;
    lookup.documentModels = documentModels;
    lookup.local = [localSize](const QJsonObject &handle) -> std::optional<LocalModel> {
        return LocalModel{QStringLiteral("/models/") + handle.value("name").toString(), localSize};
    };
    lookup.hostFolder = [](const QString &) { return QStringLiteral("loras"); };
    return lookup;
}

HostModelNeed need(const QJsonObject &handle, const QString &node = QStringLiteral("s"), const QString &host = QStringLiteral("gx10")) {
    return {node, host, handle.value("name").toString(), handle};
}

QJsonObject handleOf(const QString &name, const QString &hash = {}, qint64 size = -1, const QString &source = {}) {
    QJsonObject handle{{"resource", "fugue/diffusion-model"}, {"name", name}};
    if (!hash.isEmpty())
        handle.insert("hash", hash);
    if (size > 0)
        handle.insert("size", double(size));
    if (!source.isEmpty())
        handle.insert("source", source);
    return handle;
}

const QString kHub = QStringLiteral("https://huggingface.co/acme/klein/resolve/0123456789abcdef0123456789abcdef01234567/");

} // namespace

class TestRunDownloads : public QObject {
    Q_OBJECT

    // The service, its run thread's fake host and what the tests give it.
    struct Rig {
        QTemporaryDir dir;
        std::shared_ptr<FakeProvider> host;
        std::unique_ptr<RunService> service;
        // Used on the run thread and the test's: guarded.
        std::mutex mutex;
        QList<QJsonObject> fetched;                  // the jobs, as the host got them
        std::function<Errors(const HostFetchJob &, const std::function<bool()> &)> onFetch;
        QList<KnownSource> sources;
        QJsonArray documentModels;
        std::atomic<bool> hostHas{false};
        std::atomic<int> fetchCalls{0};

        Rig() {
            RunSetup setup;
            setup.addNodeTypes = [](Registry &registry) {
                nodes::addBuiltinNodeTypes(registry); // the port types (fugue/diffusion-model)
                const Errors added = registry.addManifest(json("{'manifest': 1, 'id': 'fugue/with-model', 'version': '1.0.0', 'name': 'Fake', 'runtime': {'kind': 'builtin'},"
                                               "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/diffusion-model', 'optional': true}],"
                                               "'outputs': [{'name': 'text', 'type': 'text'}]}"));
                if (!added.isEmpty())
                    qFatal("%s", qPrintable(added.first().message));
            };
            setup.addKernels = [](Kernels &kernels) { kernels.add("fugue/with-model", std::make_shared<SampleKernel>()); };
            auto *self = this;
            setup.registerProviders = [self](Registry &registry) {
                if (!self->host) {
                    Description description = imageDescription({"any"}, "fake@gx10");
                    description.capabilities.first().capability = QStringLiteral("latent.sample");
                    self->host = std::make_shared<FakeProvider>(description);
                }
                ProviderInstance instance;
                instance.name = QStringLiteral("gx10");
                instance.type = QStringLiteral("http");
                instance.address = QStringLiteral("http://192.168.1.5:8787");
                return registry.setProviders({ProviderEntry{instance, self->host}});
            };
            const QString root = dir.path();
            setup.runsRoot = root + "/runs";
            setup.queueDir = root + "/queue";
            setup.lockPath = root + "/engine.lock";
            setup.cacheRoot = root + "/results";
            setup.hashesPath = root + "/hashes.json";
            setup.consentPath = root + "/remote-consent.json";
            setup.thumbnailDir = root + "/thumbnails";
            setup.collectGarbage = false;
            setup.hostHas = [self](const QString &, const QJsonObject &handle) {
                // The host has the workflow's own file once it was fetched (what a re-read list says), nothing else.
                std::lock_guard<std::mutex> lock(self->mutex);
                for (const QJsonObject &job : std::as_const(self->fetched))
                    if (job.value("sha256").toString() == handle.value("hash").toString())
                        return HostHas::Has;
                return self->hostHas.load() ? HostHas::Has : HostHas::Lacks;
            };
            setup.sourceLookup = [self](const Registry *, const QJsonArray &) {
                SourceLookup lookup = lookupOf(self->sources, self->documentModels);
                lookup.hostHas = [self](const QString &, const QJsonObject &handle) {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    for (const QJsonObject &job : std::as_const(self->fetched))
                        if (job.value("sha256").toString() == handle.value("hash").toString())
                            return HostHas::Has;
                    return HostHas::Lacks;
                };
                lookup.hostMemoryMb = [self](const QString &) -> std::optional<qint64> { return self->memoryMb; };
                return lookup;
            };
            setup.fetchOnHost = [self](const ProviderInstance &, const HostFetchJob &job, const std::function<void(qint64, qint64)> &progress,
                                       const std::function<bool()> &cancelled) -> Errors {
                ++self->fetchCalls;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    self->fetched.append(QJsonObject{{"name", job.name}, {"sha256", job.sha256}, {"size", double(job.size)}, {"source", job.source.toString()}});
                }
                progress(job.size / 2, job.size);
                if (self->onFetch)
                    return self->onFetch(job, cancelled);
                return {};
            };
            service = std::make_unique<RunService>(setup);
        }
        qint64 memoryMb = -1;
        ~Rig() { service.reset(); }

        // A run of one node placed on the host, reading `handle`.
        RunRequest request(const QJsonObject &handle) const {
            QJsonObject node{{"type", "fugue/with-model"}, {"version", "1.0.0"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"model", handle}}}};
            QJsonObject doc{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{{"s", node}, {"o", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "s.text"}}}}}}}}}}}};
            if (!documentModels.isEmpty())
                doc.insert("requires", QJsonObject{{"models", documentModels}});
            RunRequest made;
            made.document = Document::fromJson(doc).value();
            return made;
        }
        QJsonObject workflowOf(const QString &run) const {
            QFile file(dir.path() + "/runs/" + run + "/workflow.json");
            return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
        }
    };

    static QJsonObject modelOf(const QJsonObject &workflow) {
        return workflow.value("graph").toObject().value("nodes").toObject().value("s").toObject().value("inputs").toObject().value("model").toObject();
    }

private slots:
    void aMissingModelWithAKnownSourceAsksFetchesAndRuns() {
        Rig rig;
        rig.sources = {known("flux-2-klein-4b.safetensors", kSize, kHub + "flux-2-klein-4b.safetensors", kHash)};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QStringList events;
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            events << event.value("event").toString();
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash, kSize)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject plan = asked.first().at(1).toJsonObject();
        const QJsonObject row = plan.value("models").toArray().first().toObject();
        QCOMPARE(row.value("model").toString(), QStringLiteral("flux-2-klein-4b.safetensors"));
        QCOMPARE(row.value("size").toDouble(), double(kSize));
        QCOMPARE(row.value("source_host").toString(), QStringLiteral("huggingface.co"));
        QCOMPARE(row.value("host").toString(), QStringLiteral("gx10"));
        QVERIFY(plan.value("downloadable").toBool());
        QCOMPARE(rig.fetchCalls.load(), 0); // nothing is sent before the yes
        QVERIFY(!events.contains("run.queued"));

        rig.service->answerHostDownloads(run, true, asked.first().at(2).toInt());
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(rig.fetchCalls.load(), 1);
        QCOMPARE(rig.fetched.first().value("name").toString(), QStringLiteral("loras/flux-2-klein-4b.safetensors"));
        QCOMPARE(rig.fetched.first().value("sha256").toString(), kHash);
        QCOMPARE(rig.fetched.first().value("source").toString(), kHub + "flux-2-klein-4b.safetensors");
        QVERIFY(events.contains("run.downloading")); // the progress the window shows
        QCOMPARE(rig.service->downloadingRuns(), 0);
    }

    void aModelWithNoSourceIsRefusedAndNothingIsFetched() {
        Rig rig;
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QJsonObject done;
        QStringList events;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            events << event.value("event").toString();
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("mine.safetensors", {}, 1234)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject plan = asked.first().at(1).toJsonObject();
        QVERIFY(!plan.value("downloadable").toBool());
        const QJsonObject row = plan.value("models").toArray().first().toObject();
        QVERIFY(row.value("unknown_source").toBool());
        QVERIFY(row.value("why").toString().contains("doesn't know where to download"));
        rig.service->answerHostDownloads(run, true, 1); // a yes cannot start what has no source
        rig.service->answerHostDownloads(run, false, 1);
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(done.value("status").toString(), QStringLiteral("cancelled"));
        QCOMPARE(rig.fetchCalls.load(), 0);
        QVERIFY(!events.contains("run.queued"));
    }

    void cancelOnTheQuestionSendsNothing() {
        Rig rig;
        rig.sources = {known("a.safetensors", 100, kHub + "a.safetensors", kHash)};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QJsonObject done;
        QStringList events;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            events << event.value("event").toString();
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("a.safetensors", kHash, 100)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->answerHostDownloads(run, false, 1);
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(done.value("status").toString(), QStringLiteral("cancelled"));
        QCOMPARE(rig.fetchCalls.load(), 0);
        QVERIFY(!events.contains("run.queued"));
        QCOMPARE(rig.service->downloadingRuns(), 0);
    }

    void cancelDuringTheDownloadStopsItAndNoRunStarts() {
        Rig rig;
        rig.sources = {known("a.safetensors", 100, kHub + "a.safetensors", kHash)};
        std::atomic<bool> sawStop{false};
        rig.onFetch = [&](const HostFetchJob &, const std::function<bool()> &cancelled) -> Errors {
            while (!cancelled())
                QThread::msleep(5); // the host works until it is told to stop: waits on the condition, not on a time
            sawStop = true;
            return Errors{makeError("cancelled", "The download was stopped.")};
        };
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QJsonObject done;
        QStringList events;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            events << event.value("event").toString();
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("a.safetensors", kHash, 100)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->answerHostDownloads(run, true, 1);
        QTRY_COMPARE(rig.fetchCalls.load(), 1);
        rig.service->answerHostDownloads(run, false, 1); // Cancel in the dialog while it downloads
        QTRY_VERIFY(sawStop.load());
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(done.value("status").toString(), QStringLiteral("cancelled"));
        QTRY_COMPARE(rig.service->downloadingRuns(), 0);
        QVERIFY(!events.contains("run.queued"));
    }

    void aFailedFetchEndsTheRunWithTheHostsWords() {
        Rig rig;
        rig.sources = {known("a.safetensors", 100, kHub + "a.safetensors", kHash)};
        rig.onFetch = [](const HostFetchJob &, const std::function<bool()> &) -> Errors {
            return Errors{makeError("download_failed", "gx10 could not get loras/a.safetensors: the sha256 is not the one asked for")};
        };
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QJsonObject done;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("a.safetensors", kHash, 100)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->answerHostDownloads(run, true, 1);
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(done.value("status").toString(), QStringLiteral("failed"));
        QVERIFY(done.value("errors").toArray().first().toObject().value("message").toString().contains("sha256"));
    }

    // The owner's case: the template's own file (a source and a hash) was swapped for a local one (a hash, no source).
    void theWorkflowsOwnFileIsFetchedForTheHostAndTheRunReadsIt() {
        Rig rig;
        rig.documentModels = QJsonArray{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kFp8Hash}, {"name", "flux-2-klein-4b-fp8.safetensors"},
                                                    {"source", kHub + "flux-2-klein-4b-fp8.safetensors"}, {"size", 3900000000.0}}};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        // The person's file: its own hash, no source.
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash, kSize)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject row = asked.first().at(1).toJsonObject().value("models").toArray().first().toObject();
        QCOMPARE(row.value("model").toString(), QStringLiteral("flux-2-klein-4b-fp8.safetensors"));
        QCOMPARE(row.value("substitute").toString(), QStringLiteral("flux-2-klein-4b.safetensors"));
        rig.service->answerHostDownloads(run, true, 1);
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(rig.fetched.first().value("sha256").toString(), kFp8Hash);
        QCOMPARE(rig.fetched.first().value("source").toString(), kHub + "flux-2-klein-4b-fp8.safetensors");
        // The run reads the workflow's own file on the host; the file on screen (the request's document) was not changed.
        const QJsonObject model = modelOf(rig.workflowOf(run));
        QCOMPARE(model.value("hash").toString(), kFp8Hash);
        QCOMPARE(model.value("name").toString(), QStringLiteral("flux-2-klein-4b-fp8.safetensors"));
    }

    void whenTheHostHasTheWorkflowsOwnFileThereIsNothingToAsk() {
        Rig rig;
        rig.documentModels = QJsonArray{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kFp8Hash}, {"name", "flux-2-klein-4b-fp8.safetensors"},
                                                    {"source", kHub + "flux-2-klein-4b-fp8.safetensors"}, {"size", 3900000000.0}}};
        rig.fetched.append(QJsonObject{{"sha256", kFp8Hash}}); // the host lists it already (Get ready's "Get it on" fetched it)
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash, kSize)));
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(asked.size(), 0);
        QCOMPARE(rig.fetchCalls.load(), 0);
        QCOMPARE(modelOf(rig.workflowOf(run)).value("hash").toString(), kFp8Hash);
    }

    void aChosenVersionIsWhatTheHostFetchesAndTheRunReads() {
        Rig rig;
        rig.sources = {known("flux-2-klein-4b-bf16.safetensors", 8000000000, kHub + "flux-2-klein-4b-bf16.safetensors", kHash),
                       known("flux-2-klein-4b-fp8.safetensors", 4000000000, kHub + "flux-2-klein-4b-fp8.safetensors", kFp8Hash),
                       known("flux-2-klein-9b-Q8_0.gguf", 4000000000, kHub + "flux-2-klein-9b-Q8_0.gguf", kOtherHash)};
        rig.memoryMb = 6000;
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b-bf16.safetensors", kHash, 8000000000)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject row = asked.first().at(1).toJsonObject().value("models").toArray().first().toObject();
        const QJsonArray versions = row.value("variants").toArray();
        QCOMPARE(versions.size(), 2); // the same model only: the other model's file is not a version
        QCOMPARE(versions.at(0).toObject().value("label").toString(), QStringLiteral("bf16"));
        QCOMPARE(versions.at(1).toObject().value("label").toString(), QStringLiteral("fp8"));
        QVERIFY(!versions.at(0).toObject().value("fits").toBool());   // 8 GB in 6 GB
        QVERIFY(versions.at(1).toObject().value("recommended").toBool());
        rig.service->chooseHostDownloadVariant(run, 0, 1);
        QTRY_COMPARE(asked.size(), 2);
        QCOMPARE(asked.last().at(1).toJsonObject().value("models").toArray().first().toObject().value("model").toString(), QStringLiteral("flux-2-klein-4b-fp8.safetensors"));
        rig.service->answerHostDownloads(run, true, asked.last().at(2).toInt());
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(rig.fetched.first().value("sha256").toString(), kFp8Hash);
        QCOMPARE(rig.fetched.first().value("source").toString(), kHub + "flux-2-klein-4b-fp8.safetensors");
        QCOMPARE(rig.fetched.first().value("name").toString(), QStringLiteral("loras/flux-2-klein-4b-fp8.safetensors"));
        QCOMPARE(modelOf(rig.workflowOf(run)).value("hash").toString(), kFp8Hash);
    }

    void aRowWithOneKnownVersionHasNoPicker() {
        const SourceLookup lookup = lookupOf({known("flux-2-klein-4b-bf16.safetensors", 8000000000, kHub + "flux-2-klein-4b-bf16.safetensors", kHash)});
        const HostDownloadPlan plan = planHostDownloads({need(handleOf("flux-2-klein-4b-bf16.safetensors", kHash, 8000000000))}, lookup);
        QCOMPARE(plan.items.size(), 1);
        QCOMPARE(plan.items.first().variants.size(), 1);
        QVERIFY(plan.toJson().value("models").toArray().first().toObject().value("variants").toArray().isEmpty());
    }

    void theSourceIsFoundByTheHandleThenByHashThenByNameAndSize() {
        const QList<KnownSource> sources = {known("Qwen3-4B-Q8_0.gguf", 4280000000, kHub + "Qwen3-4B-Q8_0.gguf", kOtherHash, "template Klein")};
        SourceLookup lookup = lookupOf(sources);
        // 1. The handle's own source wins.
        const auto own = findModelSource(handleOf("x.gguf", kHash, 10, kHub + "x.gguf"), lookup);
        QVERIFY(own);
        QCOMPARE(own->via, QStringLiteral("workflow"));
        // 2. By hash, whatever the name.
        const auto byHash = findModelSource(handleOf("renamed.gguf", kOtherHash, 1), lookup);
        QVERIFY(byHash);
        QCOMPARE(byHash->url.toString(), kHub + "Qwen3-4B-Q8_0.gguf");
        // 3. A hashless file by name and size (the folder is not part of it); the hash is the source's, so the host can check the download.
        const auto byName = findModelSource(handleOf("qwen3/Qwen3-4B-Q8_0.gguf", {}, 4280000000), lookup);
        QVERIFY(byName);
        QCOMPARE(byName->sha256, kOtherHash);
        QCOMPARE(byName->via, QStringLiteral("template Klein"));
        // The size is the local file's when the handle has none; another size is another file.
        QVERIFY(findModelSource(handleOf("Qwen3-4B-Q8_0.gguf"), lookupOf(sources, {}, 4280000000)));
        QVERIFY(!findModelSource(handleOf("Qwen3-4B-Q8_0.gguf", {}, 99), lookup));
        QVERIFY(!findModelSource(handleOf("nothing-like-it.gguf", {}, 4280000000), lookup));
    }

    void aKnownSourceWithNoHashTakesTheLocalFilesHash() {
        // A source known by name and size only: the plan keeps no hash, and the downloads hash the local file first and tell the host.
        SourceLookup lookup = lookupOf({known("a.safetensors", 100, kHub + "a.safetensors", QString())});
        const HostDownloadPlan plan = planHostDownloads({need(handleOf("a.safetensors", {}, 100))}, lookup);
        QVERIFY(plan.allDownloadable());
        QVERIFY(plan.items.first().sha256.isEmpty());
        QCOMPARE(plan.items.first().localPath, QStringLiteral("/models/a.safetensors"));
        QTemporaryDir dir;
        QFile file(dir.filePath("a.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("abc");
        file.close();
        HostDownloadPlan local = plan;
        local.items[0].localPath = file.fileName();
        FileHashes hashes(dir.filePath("hashes.json"));
        QString sent;
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        const Errors errors = runHostDownloads(local, {gx}, hashes, {}, [] { return false; },
                                               [&](const ProviderInstance &, const HostFetchJob &job, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
                                                   sent = job.sha256;
                                                   return Errors();
                                               });
        QVERIFY(errors.isEmpty());
        QCOMPARE(sent, sha256(QByteArrayView("abc")));
    }

    void theCliListsTheModelsAndFetchesOnlyWithTheFlag() {
        QTemporaryDir home;
        cli::Context context;
        context.log = [](const QString &) {};
        const QList<ProviderInstance> instances = [] {
            ProviderInstance gx;
            gx.name = QStringLiteral("gx10");
            return QList<ProviderInstance>{gx};
        }();
        int fetched = 0;
        cli::FetchMissing options;
        options.offered = true;
        options.sourceLookup = [](const Registry *, const QJsonArray &) { return lookupOf({known("a.safetensors", 100, kHub + "a.safetensors", kHash)}); };
        options.fetch = [&](const ProviderInstance &, const HostFetchJob &job, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
            ++fetched;
            return job.sha256 == kHash ? Errors() : Errors{makeError("download_failed", "wrong hash")};
        };
        const QList<HostModelNeed> lacking = {need(handleOf("a.safetensors", kHash, 100))};
        // Without the flag: refused, the list and a hint that names the flag; nothing fetched.
        const Errors refused = cli::hostDownloadProblems(lacking, instances, context, options);
        QCOMPARE(refused.size(), 1);
        QCOMPARE(refused.first().code, QStringLiteral("model_missing"));
        QVERIFY2(refused.first().message.contains("a.safetensors") && refused.first().message.contains("huggingface.co") && refused.first().message.contains("gx10"),
                 qPrintable(refused.first().message));
        QVERIFY(refused.first().hint.contains("--fetch-missing"));
        QCOMPARE(fetched, 0);
        // With it: fetched, and the run may go on.
        options.allowed = true;
        QVERIFY(cli::hostDownloadProblems(lacking, instances, context, options).isEmpty());
        QCOMPARE(fetched, 1);
        // A model with no source is never fetched, flag or not, and the message says so.
        fetched = 0;
        const Errors sourceless = cli::hostDownloadProblems({need(handleOf("mine.safetensors", {}, 5))}, instances, context, options);
        QCOMPARE(sourceless.size(), 1);
        QVERIFY(sourceless.first().message.contains("doesn't know where to download it"));
        QCOMPARE(fetched, 0);
    }
};

QTEST_GUILESS_MAIN(TestRunDownloads)
#include "test_run_downloads.moc"
