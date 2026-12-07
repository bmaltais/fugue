// Download on run (spec 8.3): a run placed on a host that lacks models lists them, asks once, has the host fetch each file by its source and
// starts by itself; the source of a model is found by its own record, by name and size, or through the workflow's own file a swapped file stands
// in for; the person chooses a version; the CLI does the same with --fetch-missing.
//
// Seam: RunService on its own run thread with a fake host (a FakeProvider at a private address) and a fake fetch; what the host has and where
// sources come from are given through RunSetup. No window, no network. The tests wait on events, never on a fixed time.

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <mutex>

#include "../engine/scheduler_support.h"
#include "cli/commands.h"
#include "cli/compile_step.h"
#include "engine/host_downloads.h"
#include "engine/host_models.h"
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
    return {name, QStringLiteral("fugue/diffusion-model"), size, QUrl(url), hash, from, {}, 0, {}, {}};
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
        // #814: what the host lists (by name, for the plan), what it answers a request to hash, and the names it was asked to hash.
        HostModelList hostList;
        QJsonObject hostReply;
        QList<QStringList> hashAsks;
        std::unique_ptr<HostModelCache> kept;

        Rig() {
            RunSetup setup;
            setup.addNodeTypes = [](Registry &registry) {
                nodes::addBuiltinNodeTypes(registry); // the port types (fugue/diffusion-model)
                const Errors added = registry.addManifest(json("{'manifest': 1, 'id': 'fugue/with-model', 'version': '1.0.0', 'name': 'Fake', 'runtime': {'kind': 'builtin'}, 'capabilities': ['latent.sample'],"
                                               "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/diffusion-model', 'optional': true}],"
                                               "'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]}")); // the fake kernel's two
                if (!added.isEmpty())
                    qFatal("%s", qPrintable(added.first().message));
            };
            // One of Fugue's own kernels: it reads a model on this machine and declares no capabilities.
            setup.addNodeTypes = [first = setup.addNodeTypes](Registry &registry) {
                first(registry);
                const Errors added = registry.addManifest(json("{'manifest': 1, 'id': 'fugue/local-kernel', 'version': '1.0.0', 'name': 'Kernel', 'runtime': {'kind': 'builtin'},"
                                                               "'inputs': [{'name': 'model', 'type': 'fugue/diffusion-model', 'optional': true}],"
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
            setup.downloadStopWaitMs = 100;
            kept = std::make_unique<HostModelCache>(root + "/host_models");
            kept->setResultsRoot(setup.cacheRoot);
            setup.hostModels = kept.get();
            setup.verifyIntervalMs = 50;
            setup.askToHash = [self](const ProviderInstance &instance, const QStringList &names, const std::function<void(bool)> &done) {
                QJsonObject reply;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    self->hashAsks.append(names);
                    reply = self->hostReply;
                }
                if (!reply.isEmpty())
                    self->kept->record(instance, reply);
                QTimer::singleShot(0, [done] { done(true); });
            };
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
                if (!self->localFile.isEmpty()) {
                    const QString path = self->localFile;
                    lookup.local = [path](const QJsonObject &) -> std::optional<LocalModel> { return LocalModel{path, QFileInfo(path).size()}; };
                    lookup.uploadOffer = [self](const QString &, qint64) { return self->offer; };
                }
                lookup.hostFile = [self](const QString &, const QJsonObject &handle, qint64 size) -> std::optional<HostFileMatch> {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    return self->hostList.match(handle, size);
                };
                return lookup;
            };
            setup.fetchOnHost = [self](const ProviderInstance &, const HostFetchJob &job, const std::function<void(qint64, qint64)> &progress,
                                       const std::function<bool()> &cancelled) -> Errors {
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    self->fetched.append(QJsonObject{{"name", job.name}, {"sha256", job.sha256}, {"size", double(job.size)}, {"source", job.source.toString()}});
                }
                ++self->fetchCalls; // after the append: a test that waits for the count then reads `fetched` (it crashed reading an empty list)
                progress(job.size / 2, job.size);
                if (self->onFetch)
                    return self->onFetch(job, cancelled);
                return {};
            };
            setup.uploadOnHost = [self](const ProviderInstance &, const HostUploadJob &job, const std::function<void(qint64, qint64)> &progress,
                                        const std::function<bool()> &cancelled) -> Errors {
                ++self->uploadCalls;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    self->uploaded.append(QJsonObject{{"name", job.name}, {"sha256", job.sha256}, {"size", double(job.size)}, {"path", job.path}});
                }
                progress(job.size / 2, job.size);
                return self->onUpload ? self->onUpload(job, cancelled) : Errors();
            };
            service = std::make_unique<RunService>(setup);
        }
        qint64 memoryMb = -1;
        // #756: a file of this computer that has no source, whether the host takes it, and the uploads the host got.
        QString localFile;
        UploadOffer offer;
        std::atomic<int> uploadCalls{0};
        QList<QJsonObject> uploaded;
        std::function<Errors(const HostUploadJob &, const std::function<bool()> &)> onUpload;
        ~Rig() { service.reset(); }

        // A run of one node placed on the host, reading `handle`.
        RunRequest request(const QJsonObject &handle, bool alsoLocal = false, bool kernel = false) const {
            QJsonObject node{{"type", "fugue/with-model"}, {"version", "1.0.0"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"model", handle}}}};
            // A second reader of the same file that nobody placed: it reads it on this computer.
            QJsonObject local{{"type", "fugue/with-model"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"model", handle}}}};
            const QJsonObject from{{"from", "s.text"}};
            const QJsonObject preview{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", from}}}};
            QJsonObject nodes{{"s", node}, {"o", preview}};
            if (alsoLocal) {
                nodes.insert("l", local);
                nodes.insert("o2", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "l.text"}}}}}});
            }
            if (kernel) {
                nodes.insert("k", QJsonObject{{"type", "fugue/local-kernel"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"model", handle}}}});
                nodes.insert("o3", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "k.text"}}}}}});
            }
            QJsonObject doc{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}};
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

    // The rig's host, as its provider registers it: what its kept uses are filed under.
    static ProviderInstance gx10Instance() {
        ProviderInstance instance;
        instance.name = QStringLiteral("gx10");
        instance.type = QStringLiteral("http");
        instance.address = QStringLiteral("http://192.168.1.5:8787");
        return instance;
    }

    // What the host lists (#814): one file, hashed or not.
    static HostModelList listOf(const QString &name, qint64 size, const QString &sha = {}) {
        HostModelList list;
        list.host = QStringLiteral("gx10");
        list.fetchedAt = QDateTime::currentDateTimeUtc();
        HostModel file;
        file.name = name;
        file.size = size;
        file.sha256 = sha;
        file.folder = name.section('/', 0, 0);
        list.models = {file};
        return list;
    }

    // The node's job on the fake host ends with a result, so the run ends.
    static void finishJobs(Rig &rig) {
        QTRY_VERIFY([&] {
            QStringList jobs;
            rig.service->onRunThread([&] {
                jobs = rig.host->jobs();
                for (const QString &job : std::as_const(jobs))
                    rig.host->finish(job, {{"result.txt", "a picture"}});
            });
            return !jobs.isEmpty();
        }());
    }

    static QJsonArray recordedModels(qint64 size = kSize) {
        return QJsonArray{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kHash}, {"name", "flux-2-klein-4b.safetensors"},
                                      {"source", kHub + "flux-2-klein-4b.safetensors"}, {"size", double(size)}}};
    }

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
        QJsonObject done;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash, kSize)));
        QTRY_COMPARE(queuedRun, run);
        // The host's job ends (the fake gives its picture), so the run ends and says what it did.
        QTRY_VERIFY([&] {
            QStringList jobs;
            rig.service->onRunThread([&] {
                jobs = rig.host->jobs();
                for (const QString &job : std::as_const(jobs))
                    rig.host->finish(job, {{"result.txt", "a picture"}});
            });
            return !jobs.isEmpty();
        }());
        QTRY_VERIFY(!done.isEmpty());
        // The run says what it did: one line among its notices.
        QStringList notes;
        for (const QJsonValue &error : done.value("errors").toArray())
            if (error.toObject().value("code").toString() == QLatin1String("model_replaced_on_host"))
                notes << error.toObject().value("message").toString();
        QCOMPARE(notes, QStringList{QStringLiteral("gx10 runs flux-2-klein-4b-fp8.safetensors in place of your flux-2-klein-4b.safetensors.")});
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

    // The curated model catalog (#65): a family's tested versions are known sources, so the picker of a run that needs a model of that family
    // offers them with the catalog's labels, and a version that says how much memory it needs is judged by that, not by its size and a fifth.
    void aCatalogFamilyAddsItsVersionsToTheDownloadPicker() {
        const auto version = [](const QString &label, const QString &name, QChar digit, qint64 size, qint64 memory) {
            QJsonObject v{{"label", label}, {"name", name}, {"size", double(size)}, {"sha256", QString(64, digit)},
                          {"license", label == "Q8_0" ? "Apache-2.0 (re-published)" : "Apache-2.0"}, {"license_url", "https://www.apache.org/licenses/LICENSE-2.0"},
                          {"url", "https://huggingface.co/acme/klein/resolve/" + QString(40, 'a') + "/" + name},
                          {"tested", QJsonObject{{"date", "2026-12-03"}, {"nodes", QJsonArray{"fugue/sample"}}}}};
            if (memory > 0)
                v.insert("memory_mb", double(memory));
            return v;
        };
        QTemporaryDir templates;
        QFile file(templates.filePath("models/flux2-klein-4b.json"));
        QVERIFY(QDir().mkpath(templates.filePath("models")) && file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(QJsonObject{{"family", "FLUX.2 Klein 4B"}, {"resource", "fugue/diffusion-model"},
                                             {"versions", QJsonArray{version("bf16", "flux-2-klein-4b.safetensors", 'a', 7751105712, 7500),
                                                                     version("fp8", "flux-2-klein-4b-fp8.safetensors", 'b', 4070624520, 0),
                                                                     version("Q8_0", "flux-2-klein-4b-Q8_0.gguf", 'c', 4300644928, 7700)}}}).toJson());
        file.close();
        qputenv("FUGUE_TEMPLATES", templates.path().toUtf8());
        const QList<KnownSource> sources = knownModelSources(nullptr);
        qunsetenv("FUGUE_TEMPLATES");
        QVERIFY(std::any_of(sources.cbegin(), sources.cend(), [](const KnownSource &s) { return s.label == "bf16" && s.memoryMb == 7500; }));

        SourceLookup lookup = lookupOf(sources);
        lookup.hostMemoryMb = [](const QString &) -> std::optional<qint64> { return 7600; };
        const QString fp8Hash = QStringLiteral("sha256:") + QString(64, 'b');
        const HostDownloadPlan plan = planHostDownloads({need(handleOf("flux-2-klein-4b-fp8.safetensors", fp8Hash, 4070624520))}, lookup);
        QCOMPARE(plan.items.size(), 1);
        const QList<DownloadVariant> &versions = plan.items.first().variants;
        QCOMPARE(versions.size(), 3); // the workflow's own file first, then the others, best quality first
        QCOMPARE(versions.at(0).label, QStringLiteral("fp8"));
        QCOMPARE(versions.at(1).label, QStringLiteral("bf16"));
        QCOMPARE(versions.at(2).label, QStringLiteral("Q8_0"));
        QCOMPARE(versions.at(1).name, QStringLiteral("flux-2-klein-4b.safetensors"));
        QCOMPARE(versions.at(1).source, QUrl("https://huggingface.co/acme/klein/resolve/" + QString(40, 'a') + "/flux-2-klein-4b.safetensors"));
        QVERIFY(versions.at(0).fits);  // 3882 MiB and a fifth in 7600
        QVERIFY(versions.at(1).fits);  // 7392 MiB and a fifth by its size (8870), but the catalog says 7500: it fits
        QVERIFY(!versions.at(2).fits); // 4100 MiB and a fifth by its size (4920), but the catalog says 7700: it does not
        QVERIFY(versions.at(1).recommended && !versions.at(0).recommended && !versions.at(2).recommended); // the largest that fits
        // Each version carries its license to the question, and the item says the chosen one's (#65).
        QCOMPARE(versions.at(0).license, QStringLiteral("Apache-2.0"));
        QCOMPARE(versions.at(2).license, QStringLiteral("Apache-2.0 (re-published)"));
        QCOMPARE(versions.at(1).licenseUrl, QStringLiteral("https://www.apache.org/licenses/LICENSE-2.0"));
        const QJsonObject asked = plan.toJson().value("models").toArray().first().toObject();
        QCOMPARE(asked.value("license").toString(), QStringLiteral("Apache-2.0"));
        QCOMPARE(asked.value("variants").toArray().at(2).toObject().value("license").toString(), QStringLiteral("Apache-2.0 (re-published)"));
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
        // 3. A hashless file by name and size (the folder is not part of it), confirmed by the hash of the file here: the host then checks the
        // download against the source's hash, which is the file's.
        lookup.localHash = [](const QString &) { return kOtherHash; };
        const auto byName = findModelSource(handleOf("qwen3/Qwen3-4B-Q8_0.gguf", {}, 4280000000), lookup);
        QVERIFY(byName);
        QCOMPARE(byName->sha256, kOtherHash);
        QCOMPARE(byName->via, QStringLiteral("template Klein"));
        // The size is the local file's when the handle has none; another size is another file.
        SourceLookup sized = lookupOf(sources, {}, 4280000000);
        sized.localHash = lookup.localHash;
        QVERIFY(findModelSource(handleOf("Qwen3-4B-Q8_0.gguf"), sized));
        QVERIFY(!findModelSource(handleOf("Qwen3-4B-Q8_0.gguf", {}, 99), lookup));
        QVERIFY(!findModelSource(handleOf("nothing-like-it.gguf", {}, 4280000000), lookup));
    }

    // The same name and size are not the same file: a fine-tune of the same architecture shares both. The hash of the file here decides.
    void aNameAndSizeMatchIsConfirmedByTheLocalFilesHash() {
        const QList<KnownSource> sources = {known("model.safetensors", 1000, kHub + "model.safetensors", kOtherHash)};
        SourceLookup lookup = lookupOf(sources, {}, 1000);
        lookup.localHash = [](const QString &) { return kHash; }; // my own fine-tune
        QVERIFY(!findModelSource(handleOf("model.safetensors", {}, 1000), lookup));
        const HostDownloadPlan plan = planHostDownloads({need(handleOf("model.safetensors", {}, 1000))}, lookup);
        QVERIFY(plan.items.first().unknownSource); // sourceless: nothing is fetched under the catalog's name
        QVERIFY(!plan.allDownloadable());
        lookup.localHash = [](const QString &) { return kOtherHash; };
        QVERIFY(findModelSource(handleOf("model.safetensors", {}, 1000), lookup));
        lookup.localHash = nullptr; // a file that cannot be hashed cannot be confirmed
        QVERIFY(!findModelSource(handleOf("model.safetensors", {}, 1000), lookup));
        // A handle with a hash of its own is not given another file's source because the name and size agree.
        SourceLookup hashed = lookupOf(sources, {}, 1000);
        QVERIFY(!findModelSource(handleOf("model.safetensors", kHash, 1000), hashed));
    }

    // A file replaces the person's only where every reader of it is on the one host: a local reader, or one on another host, refuses it.
    void aReplacementNeedsEveryReaderOnThatHost() {
        QJsonArray recorded{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kFp8Hash}, {"name", "flux-2-klein-4b-fp8.safetensors"},
                                        {"source", kHub + "flux-2-klein-4b-fp8.safetensors"}, {"size", 3900000000.0}}};
        const QJsonObject mine = handleOf("flux-2-klein-4b.safetensors", kHash, kSize);
        SourceLookup lookup = lookupOf({}, recorded);
        lookup.readers = {{kHash, {QStringLiteral("gx10")}}};
        HostDownloadPlan plan = planHostDownloads({need(mine)}, lookup);
        QVERIFY(plan.allDownloadable());
        QCOMPARE(plan.uses().value(kHash).value("hash").toString(), kFp8Hash);
        // Also read on this computer.
        lookup.readers = {{kHash, {QStringLiteral("gx10"), QString()}}};
        plan = planHostDownloads({need(mine)}, lookup);
        QVERIFY(!plan.allDownloadable());
        QVERIFY(plan.items.first().replaceRefused);
        QVERIFY2(plan.items.first().why.contains("also uses"), qPrintable(plan.items.first().why));
        QVERIFY(plan.uses().isEmpty());
        // Missing on two hosts, one file each: the hash would be replaced for both.
        lookup.readers = {{kHash, {QStringLiteral("gx10"), QStringLiteral("spark")}}};
        plan = planHostDownloads({need(mine, "s", "gx10"), need(mine, "t", "spark")}, lookup);
        QCOMPARE(plan.items.size(), 2);
        for (const HostDownload &item : plan.items)
            QVERIFY(item.replaceRefused && !item.downloadable());
        QVERIFY(plan.uses().isEmpty());
        // No version either where it would change a file read elsewhere.
        const QList<KnownSource> others = {known("flux-2-klein-4b-bf16.safetensors", 8000000000, kHub + "a.safetensors", kHash),
                                           known("flux-2-klein-4b-fp8.safetensors", 4000000000, kHub + "b.safetensors", kFp8Hash)};
        SourceLookup versions = lookupOf(others);
        versions.readers = {{kHash, {QStringLiteral("gx10"), QString()}}};
        plan = planHostDownloads({need(handleOf("flux-2-klein-4b-bf16.safetensors", kHash, 8000000000))}, versions);
        QCOMPARE(plan.items.first().variants.size(), 1);
        QVERIFY(!plan.choose(0, 1));
        // Two runs with different swapped-in files of the same original are not one question.
        HostDownload first, second;
        first.host = second.host = QStringLiteral("gx10");
        first.model = second.model = QStringLiteral("flux-2-klein-4b-fp8.safetensors");
        first.replaces = kHash;
        second.replaces = kOtherHash;
        QVERIFY(first.key() != second.key());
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

    // A mixed graph: the same file is read by a node on the host and by one on this computer, so the host cannot take the workflow's file for it.
    void aFileAlsoReadOnThisComputerIsNotReplacedForTheHost() {
        Rig rig;
        rig.documentModels = QJsonArray{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kFp8Hash}, {"name", "flux-2-klein-4b-fp8.safetensors"},
                                                    {"source", kHub + "flux-2-klein-4b-fp8.safetensors"}, {"size", 3900000000.0}}};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash, kSize), true));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject plan = asked.first().at(1).toJsonObject();
        QVERIFY(!plan.value("downloadable").toBool());
        QVERIFY(plan.value("models").toArray().first().toObject().value("why").toString().contains("also uses"));
        rig.service->answerHostDownloads(run, true, 1); // nothing to start
        rig.service->answerHostDownloads(run, false, 1);
        QTRY_COMPARE(rig.service->downloadingRuns(), 0);
        QCOMPARE(rig.fetchCalls.load(), 0);
    }

    // A kernel of Fugue's own (no capabilities) reads the swapped-in file here while a stage reads it on the host: no replacement.
    void aKernelReadingTheFileLocallyBlocksTheReplacement() {
        Rig rig;
        rig.documentModels = QJsonArray{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kFp8Hash}, {"name", "flux-2-klein-4b-fp8.safetensors"},
                                                    {"source", kHub + "flux-2-klein-4b-fp8.safetensors"}, {"size", 3900000000.0}}};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash, kSize), false, true));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject plan = asked.first().at(1).toJsonObject();
        QVERIFY(!plan.value("downloadable").toBool());
        QVERIFY(plan.value("models").toArray().first().toObject().value("why").toString().contains("also uses"));
        rig.service->answerHostDownloads(run, false, 1);
        QTRY_COMPARE(rig.service->downloadingRuns(), 0);
        QCOMPARE(rig.fetchCalls.load(), 0);
    }

    // The contract of answerHostDownloads: a yes is for the question as shown, and only the lead's.
    void aYesForAnOlderQuestionAsksAgain() {
        Rig rig;
        rig.sources = {known("flux-2-klein-4b-bf16.safetensors", 8000000000, kHub + "a.safetensors", kHash),
                       known("flux-2-klein-4b-fp8.safetensors", 4000000000, kHub + "b.safetensors", kFp8Hash)};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b-bf16.safetensors", kHash, 8000000000)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->chooseHostDownloadVariant(run, 0, 1); // the list changes: revision 2
        QTRY_COMPARE(asked.size(), 2);
        rig.service->answerHostDownloads(run, true, asked.first().at(2).toInt()); // a yes to the first list
        QTRY_COMPARE(asked.size(), 3); // asked again, nothing fetched
        QCOMPARE(rig.fetchCalls.load(), 0);
        rig.service->answerHostDownloads(run, true, asked.last().at(2).toInt());
        QTRY_COMPARE(rig.fetchCalls.load(), 1);
        QCOMPARE(rig.fetched.first().value("sha256").toString(), kFp8Hash);
    }

    // Closing the window while a host does not answer: the fetch is left behind and touches nothing that was freed.
    void quittingDuringAFetchThatDoesNotAnswerIsSafe() {
        Rig rig;
        rig.sources = {known("a.safetensors", 100, kHub + "a.safetensors", kHash)};
        std::atomic<bool> release{false}, ended{false};
        rig.onFetch = [&](const HostFetchJob &, const std::function<bool()> &) -> Errors {
            while (!release.load())
                QThread::msleep(5); // a poll that hangs: it does not even look at the stop
            ended = true;
            return {};
        };
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        const QString run = rig.service->start(rig.request(handleOf("a.safetensors", kHash, 100)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->answerHostDownloads(run, true, 1);
        QTRY_COMPARE(rig.fetchCalls.load(), 1);
        rig.service.reset(); // the window quits; the wait for the fetch is given up after downloadStopWaitMs
        release = true;
        QTRY_VERIFY(ended.load()); // it ends later and finds nobody to tell
        QTest::qWait(50);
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

    // #756: no source is known, the file is here and the host takes uploads: the question offers "Upload from this computer" with the file, its
    // size and an estimate from the last upload's speed (or says the time is measured once it starts), says a pod with no volume does not keep
    // it, and the yes sends the file (hashed here first) through the same progress and the same run.
    void aModelWithNoSourceIsUploadedWhenTheHostTakesItAndTheFileIsHere() {
        Rig rig;
        QFile file(rig.dir.filePath("mine.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(QByteArray(3000, 'm')) == 3000);
        file.close();
        rig.localFile = file.fileName();
        rig.offer = UploadOffer{true, 1000.0, 0};
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QStringList stages;
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.downloading"))
                stages << event.value("stage").toString();
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        const QString run = rig.service->start(rig.request(handleOf("mine.safetensors", {}, 3000)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject plan = asked.first().at(1).toJsonObject();
        const QJsonObject row = plan.value("models").toArray().first().toObject();
        QVERIFY(plan.value("downloadable").toBool());
        QCOMPARE(plan.value("uploads").toInt(), 1);
        QCOMPARE(plan.value("fetches").toInt(), 0);
        QVERIFY(row.value("uploadable").toBool());
        QCOMPARE(row.value("upload_path").toString(), file.fileName()); // what leaves this machine is named
        QCOMPARE(row.value("upload_persists").toInt(), 0);
        QVERIFY2(row.value("upload_time").toString().contains("last upload"), qPrintable(row.value("upload_time").toString()));
        QCOMPARE(rig.uploadCalls.load(), 0); // nothing is sent before the yes

        rig.service->answerHostDownloads(run, true, asked.first().at(2).toInt());
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(rig.uploadCalls.load(), 1);
        QCOMPARE(rig.fetchCalls.load(), 0);
        QCOMPARE(rig.uploaded.first().value("name").toString(), QStringLiteral("loras/mine.safetensors"));
        QCOMPARE(rig.uploaded.first().value("size").toDouble(), 3000.0);
        QVERIFY(rig.uploaded.first().value("sha256").toString().startsWith("sha256:"));
        QVERIFY(stages.contains("uploading"));
    }

    void anUploadThatIsStoppedEndsTheRunAsCancelled() {
        Rig rig;
        QFile file(rig.dir.filePath("mine.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(QByteArray(100, 'm')) == 100);
        file.close();
        rig.localFile = file.fileName();
        rig.offer = UploadOffer{true, -1, 1};
        rig.onUpload = [](const HostUploadJob &, const std::function<bool()> &cancelled) -> Errors {
            for (int i = 0; i < 500 && !cancelled(); ++i)
                QThread::msleep(10);
            return cancelled() ? Errors{makeError("cancelled", "stopped")} : Errors();
        };
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QJsonObject done;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("mine.safetensors", {}, 100)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject row = asked.first().at(1).toJsonObject().value("models").toArray().first().toObject();
        QVERIFY(row.value("upload_time").toString().contains("measured once it starts")); // no speed yet
        rig.service->answerHostDownloads(run, true, asked.first().at(2).toInt());
        QTRY_COMPARE(rig.uploadCalls.load(), 1);
        rig.service->cancel(run); // the same Cancel as for a download
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(done.value("status").toString(), QStringLiteral("cancelled"));
    }

    // #756 on the command line: opt-in. Without --upload-missing the model still refuses the run, and the message names the flag; with it the
    // file is sent and the run goes on. A host that does not take uploads keeps the old refusal.
    void theCliSendsAFileOnlyWithUploadMissing() {
        QTemporaryDir home;
        QFile file(home.filePath("mine.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(QByteArray(500, 'm')) == 500);
        file.close();
        cli::Context context;
        static QStringList logged;
        logged.clear();
        context.log = [](const QString &line) { logged << line; };
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        int sent = 0;
        bool takes = true;
        cli::FetchMissing options;
        options.offered = true;
        options.sourceLookup = [&](const Registry *, const QJsonArray &) {
            SourceLookup lookup = lookupOf({});
            const QString path = file.fileName();
            lookup.local = [path](const QJsonObject &) -> std::optional<LocalModel> { return LocalModel{path, 500}; };
            lookup.uploadOffer = [&takes](const QString &, qint64) { return UploadOffer{takes, -1, 1}; };
            return lookup;
        };
        options.upload = [&](const ProviderInstance &, const HostUploadJob &job, const std::function<void(qint64, qint64)> &progress, const std::function<bool()> &) {
            ++sent;
            progress(job.size, job.size);
            return job.name == "loras/mine.safetensors" && job.path == file.fileName() ? Errors() : Errors{makeError("upload_failed", "wrong job")};
        };
        const QList<HostModelNeed> lacking = {need(handleOf("mine.safetensors", {}, 500))};
        const Errors refused = cli::hostDownloadProblems(lacking, {gx}, context, options);
        QCOMPARE(refused.size(), 1);
        QCOMPARE(refused.first().code, QStringLiteral("model_missing"));
        QVERIFY2(refused.first().hint.contains("--upload-missing"), qPrintable(refused.first().hint));
        QVERIFY2(refused.first().message.contains(file.fileName()), qPrintable(refused.first().message)); // the file that would leave is named
        QCOMPARE(sent, 0);
        options.uploadAllowed = true;
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(sent, 1);
        QVERIFY(!logged.filter("Uploading (1 of 1)").isEmpty());
        // A host that takes no uploads: refused as before, the flag unmentioned.
        sent = 0;
        takes = false;
        const Errors plain = cli::hostDownloadProblems(lacking, {gx}, context, options);
        QCOMPARE(plain.size(), 1);
        QVERIFY(plain.first().message.contains("doesn't know where to download it"));
        QVERIFY(!plain.first().hint.contains("--upload-missing"));
        QCOMPARE(sent, 0);
    }

    // The real-pod finding: the models were in the catalog (a source known) and on this computer, and `--upload-missing` sent nothing, so the
    // pod downloaded them all. With the flag the file here is sent and nothing is fetched; with `--fetch-missing` alone the host fetches.
    void theCliSendsAKnownModelThatIsHereWithUploadMissing() {
        QTemporaryDir dir;
        QFile file(dir.filePath("mine.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(QByteArray(500, 'm')) == 500);
        file.close();
        cli::Context context;
        context.log = [](const QString &) {};
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        int sent = 0;
        int fetched = 0;
        cli::FetchMissing options;
        options.offered = true;
        options.sourceLookup = [&](const Registry *, const QJsonArray &) {
            SourceLookup lookup = lookupOf({known("mine.safetensors", 500, kHub + "mine.safetensors", kHash)});
            const QString path = file.fileName();
            lookup.local = [path](const QJsonObject &) -> std::optional<LocalModel> { return LocalModel{path, 500}; };
            lookup.localHash = [](const QString &) { return kHash; };
            lookup.uploadOffer = [](const QString &, qint64) { return UploadOffer{true, -1, 1}; };
            return lookup;
        };
        options.upload = [&](const ProviderInstance &, const HostUploadJob &job, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
            ++sent;
            return job.sha256 == kHash && job.path == file.fileName() ? Errors() : Errors{makeError("upload_failed", "wrong job")};
        };
        options.fetch = [&](const ProviderInstance &, const HostFetchJob &, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
            ++fetched;
            return Errors();
        };
        const QList<HostModelNeed> lacking = {need(handleOf("mine.safetensors", kHash, 500))};
        options.allowed = true; // --fetch-missing alone: the host downloads
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(fetched, 1);
        QCOMPARE(sent, 0);
        fetched = 0;
        options.uploadAllowed = true; // --upload-missing: this computer sends it
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(sent, 1);
        QCOMPARE(fetched, 0);
    }

    // #756: the workflow pins a hash, and the file here with that name has another: it is not offered, nothing leaves this computer.
    void aSameNamedFileWithAnotherHashIsNotOffered() {
        const QString local = QStringLiteral("sha256:") + QString(64, 'd');
        SourceLookup lookup = lookupOf({});
        lookup.local = [](const QJsonObject &) -> std::optional<LocalModel> { return LocalModel{QStringLiteral("/models/mine.safetensors"), 777}; };
        lookup.uploadOffer = [](const QString &, qint64) { return UploadOffer{true, -1, 1}; };
        lookup.localHash = [&local](const QString &) { return local; };
        HostDownloadPlan other = planHostDownloads({need(handleOf("mine.safetensors", kHash, 1234))}, lookup);
        QVERIFY(!other.items.first().uploadable);
        QVERIFY(other.items.first().why.contains("hash differs"));
        QVERIFY(!other.allDownloadable());
        lookup.localHash = [](const QString &) { return kHash; };
        HostDownloadPlan same = planHostDownloads({need(handleOf("mine.safetensors", kHash, 1234))}, lookup);
        QVERIFY(same.items.first().uploadable);
        QCOMPARE(same.items.first().size, qint64(777)); // the file's own size, not the handle's
        // A hash that could not be had in the plan is checked before the first byte goes.
        lookup.localHash = {};
        HostDownloadPlan unchecked = planHostDownloads({need(handleOf("mine.safetensors", kHash, 1234))}, lookup);
        QVERIFY(unchecked.items.first().uploadable);
        QTemporaryDir dir;
        QFile file(dir.filePath("mine.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(QByteArray(50, 'z')) == 50);
        file.close();
        unchecked.items[0].localPath = file.fileName();
        FileHashes hashes(dir.filePath("h.json"));
        int sent = 0;
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        const Errors refused = runHostDownloads(unchecked, {gx}, hashes, {}, [] { return false; }, {},
                                                [&sent](const ProviderInstance &, const HostUploadJob &, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
                                                    ++sent;
                                                    return Errors();
                                                });
        QCOMPARE(refused.size(), 1);
        QVERIFY(refused.first().message.contains("hash differs"));
        QCOMPARE(sent, 0);
    }

    // A model Fugue knows a source for but that is also here is sent when the person asked for uploads (--upload-missing, `preferUpload`): the
    // host does not download again what this computer has. Without the ask the host fetches it, as before. A file here that is not that
    // model (another size or hash) is never sent in its place.
    void aKnownModelThatIsHereIsUploadedWhenUploadsAreAsked() {
        const QList<KnownSource> sources = {known("mine.safetensors", 1234, kHub + "mine.safetensors", kHash)};
        SourceLookup lookup = lookupOf(sources, {}, 1234);
        lookup.uploadOffer = [](const QString &, qint64) { return UploadOffer{true, -1, 1}; };
        lookup.localHash = [](const QString &) { return kHash; };
        const QList<HostModelNeed> lacking = {need(handleOf("mine.safetensors", kHash, 1234))};
        const HostDownloadPlan fetched = planHostDownloads(lacking, lookup);
        QVERIFY(!fetched.items.first().uploadable); // not asked: the host downloads
        QCOMPARE(fetched.toFetch().size(), 1);

        lookup.preferUpload = true;
        const HostDownloadPlan sent = planHostDownloads(lacking, lookup);
        QVERIFY(sent.items.first().uploadable);
        QVERIFY(sent.allDownloadable());
        QCOMPARE(sent.toUpload().size(), 1);
        QCOMPARE(sent.toFetch().size(), 0);
        QCOMPARE(sent.items.first().sha256, kHash);

        lookup.localHash = [](const QString &) { return kOtherHash; }; // another file of that name
        const HostDownloadPlan other = planHostDownloads(lacking, lookup);
        QVERIFY(!other.items.first().uploadable);
        QCOMPARE(other.toFetch().size(), 1);

        lookup.localHash = [](const QString &) { return kHash; };
        lookup.local = [](const QJsonObject &) -> std::optional<LocalModel> { return LocalModel{QStringLiteral("/models/mine.safetensors"), 99}; };
        QVERIFY(!planHostDownloads(lacking, lookup).items.first().uploadable); // another size

        lookup.local = {}; // not here
        QCOMPARE(planHostDownloads(lacking, lookup).toFetch().size(), 1);
    }

    // #762: the CLI says "runs X in place of your Y" only for a run that goes on, not for one refused for want of --fetch-missing.
    void theCliSaysAReplacementOnlyWhenTheRunGoesOn() {
        QTemporaryDir home;
        cli::Context context;
        static QStringList logged;
        logged.clear();
        context.log = [](const QString &line) { logged << line; };
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        cli::FetchMissing options;
        options.offered = true;
        options.documentModels = QJsonArray{QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", kFp8Hash}, {"name", "flux-2-klein-4b-fp8.safetensors"},
                                                        {"source", kHub + "flux-2-klein-4b-fp8.safetensors"}, {"size", 3900000000.0}}};
        options.sourceLookup = [&](const Registry *, const QJsonArray &) { return lookupOf({}, options.documentModels); };
        options.fetch = [](const ProviderInstance &, const HostFetchJob &, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
            return Errors();
        };
        const QList<HostModelNeed> lacking = {need(handleOf("flux-2-klein-4b.safetensors", kHash, kSize))};
        QVERIFY(!cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty()); // refused: --fetch-missing is not given
        QVERIFY2(logged.filter("in place of").isEmpty(), qPrintable(logged.join('\n')));
        options.allowed = true;
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(logged.filter("in place of").size(), 1);
    }

    // #814: the host lists the workflow's file by its name and exact size and has not hashed it: no question, the run starts at once and
    // reads the host's file by name and size (a handle with no hash), its node says it is not verified, and the host is asked to hash it.
    void aFileTheHostHasByNameAndSizeIsUsedAtOnceAndHashed() {
        Rig rig;
        rig.documentModels = recordedModels();
        const QString onHost = QStringLiteral("diffusion_models/flux-2-klein-4b.safetensors");
        rig.hostList = listOf(onHost, kSize);
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QString queuedRun;
        QJsonObject done;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(asked.size(), 0);
        QCOMPARE(rig.fetchCalls.load(), 0);
        const QJsonObject read = modelOf(rig.workflowOf(run));
        QVERIFY(!read.contains("hash"));
        QCOMPARE(read.value("name").toString(), onHost);
        QCOMPARE(read.value("size").toDouble(), double(kSize));
        QCOMPARE(read.value("on_host").toString(), QStringLiteral("gx10"));
        QCOMPARE(read.value("expects").toString(), kHash);
        {
            std::lock_guard<std::mutex> lock(rig.mutex);
            QVERIFY(!rig.hashAsks.isEmpty());
            QCOMPARE(rig.hashAsks.first(), QStringList{onHost}); // only that file
        }
        finishJobs(rig);
        QTRY_VERIFY(!done.isEmpty());
        bool said = false;
        for (const QJsonValue &error : done.value("errors").toArray())
            said |= error.toObject().value("code").toString() == QLatin1String("model_unverified_on_host") && error.toObject().value("node").toString() == QLatin1String("s");
        QVERIFY(said);
        QCOMPARE(rig.kept->unverified(gx10Instance()).size(), 1); // waits for the host's hash
    }

    // #814: the hash arrives and is another file's: the node is warned (after the run ended) and the result made with it is dropped.
    void aHashThatDiffersWarnsTheNodeAndDropsItsResult() {
        Rig rig;
        rig.documentModels = recordedModels();
        const QString onHost = QStringLiteral("diffusion_models/flux-2-klein-4b.safetensors");
        rig.hostList = listOf(onHost, kSize);
        QJsonObject done;
        QJsonObject warned;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
            if (event.value("event").toString() == QLatin1String("run.warnings"))
                warned = event;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        finishJobs(rig);
        QTRY_VERIFY(!done.isEmpty());
        const auto marked = [&] {
            int count = 0;
            for (const QFileInfo &info : QDir(rig.dir.path() + "/results/keys").entryInfoList({"*.json"}, QDir::Files)) {
                QFile file(info.absoluteFilePath());
                if (file.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(file.readAll()).object().contains("made_with"))
                    ++count;
            }
            return count;
        };
        QCOMPARE(marked(), 1); // the node's result, keyed by the host's file, not by the workflow's hash
        QVERIFY(warned.isEmpty());
        {
            std::lock_guard<std::mutex> lock(rig.mutex);
            rig.hostReply = QJsonObject{{"models", QJsonArray{QJsonObject{{"name", onHost}, {"size", double(kSize)}, {"sha256", kOtherHash.mid(7)},
                                                                          {"folder", "diffusion_models"}}}}};
        }
        QTRY_VERIFY(!warned.isEmpty()); // asked again on the next tick, which finds the hash
        const QJsonObject warning = warned.value("errors").toArray().first().toObject();
        QCOMPARE(warning.value("code").toString(), QStringLiteral("model_hash_differs"));
        QCOMPARE(warning.value("node").toString(), QStringLiteral("s"));
        QVERIFY2(warning.value("message").toString().contains("dropped"), qPrintable(warning.value("message").toString()));
        QCOMPARE(marked(), 0);
        QVERIFY(rig.kept->unverified(gx10Instance()).isEmpty());
        // Kept with the run, for a window that opens it later.
        QFile events(rig.dir.path() + "/runs/" + run + "/events.jsonl");
        QVERIFY(events.open(QIODevice::ReadOnly));
        QVERIFY(events.readAll().contains("\"run.warnings\""));
    }

    // #814: the host has a file of the name and another size: one question, "Use it?", in place of a download; a yes runs it with that file.
    void aFileOfTheSameNameAndAnotherSizeIsAskedAboutOnce() {
        Rig rig;
        rig.documentModels = recordedModels();
        const QString onHost = QStringLiteral("diffusion_models/flux-2-klein-4b.safetensors");
        rig.hostList = listOf(onHost, kSize + 1000);
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        const QString run = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(asked.size(), 1);
        const QJsonObject plan = asked.first().at(1).toJsonObject();
        QCOMPARE(plan.value("fetches").toInt(), 0);
        QVERIFY(plan.value("downloadable").toBool());
        const QJsonObject row = plan.value("models").toArray().first().toObject();
        QVERIFY(row.value("same_name").toBool());
        QCOMPARE(row.value("host_file").toString(), onHost);
        QCOMPARE(row.value("host_size").toDouble(), double(kSize + 1000));
        rig.service->answerHostDownloads(run, true, asked.first().at(2).toInt());
        QTRY_COMPARE(queuedRun, run);
        QCOMPARE(rig.fetchCalls.load(), 0);
        QCOMPARE(modelOf(rig.workflowOf(run)).value("size").toDouble(), double(kSize + 1000));
        QVERIFY(!modelOf(rig.workflowOf(run)).contains("hash"));
        QVERIFY(rig.kept->unverified(gx10Instance()).isEmpty()); // chosen knowingly: nothing waits to be dropped
    }

    // #997: "Always use gx10's copy of this file": a yes with it ticked is kept per host and file with the remembered consents; the next run
    // does not ask and says in its output that it read the host's file; another file of that host (another size) asks again.
    void alwaysUsingAHostsFileIsKeptAndSkipsTheQuestion() {
        Rig rig;
        rig.documentModels = recordedModels();
        const QString onHost = QStringLiteral("diffusion_models/flux-2-klein-4b.safetensors");
        rig.hostList = listOf(onHost, kSize + 1000);
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QJsonObject done;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        const QString first = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->answerHostDownloads(first, true, asked.first().at(2).toInt(), true);
        finishJobs(rig);
        QTRY_VERIFY(!done.isEmpty());
        QFile file(rig.dir.path() + "/remote-consent.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject kept = QJsonDocument::fromJson(file.readAll()).object();
        QCOMPARE(kept.value("hostFiles").toObject().value("gx10").toObject().value("files").toArray().size(), 1);

        // The same file again: nothing is asked, the run reads the host's file and says so.
        done = {};
        rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        finishJobs(rig);
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(asked.size(), 1);
        bool said = false;
        for (const QJsonValue &error : done.value("errors").toArray())
            said |= error.toObject().value("code").toString() == QLatin1String("model_other_size_on_host");
        QVERIFY(said);

        // The host's file changed (another size): another file, so it asks again.
        rig.hostList = listOf(onHost, kSize + 2000);
        done = {};
        rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(asked.size(), 2);
    }

    // #997: the question's rows leave out a trusted file, so a row index chosen in the question is the plan's item among the listed ones.
    void chooseCountsOnlyTheRowsTheQuestionLists() {
        HostDownload trusted;
        trusted.sameName = true;
        trusted.trusted = true;
        trusted.model = QStringLiteral("own.safetensors");
        HostDownload fetch;
        fetch.model = QStringLiteral("a.safetensors");
        fetch.hostName = QStringLiteral("diffusion_models/a.safetensors");
        DownloadVariant first, second;
        first.name = QStringLiteral("a.safetensors");
        second.name = QStringLiteral("a-fp8.safetensors");
        second.size = 100;
        fetch.variants = {first, second};
        HostDownloadPlan plan;
        plan.items = {trusted, fetch};
        QVERIFY(plan.choose(0, 1)); // row 0 is the download, not the trusted file
        QCOMPARE(plan.items.at(1).variant, 1);
        QCOMPARE(plan.items.at(1).model, QStringLiteral("a-fp8.safetensors"));
        QVERIFY(!plan.choose(1, 1)); // only one row
    }

    // #997: what a yes is kept for names the workflow's file by its hash, and the host's own file's hash is compared apart from the key.
    void theTrustKeyNamesTheWorkflowsFileByItsHash() {
        HostDownload item;
        item.resource = QStringLiteral("fugue/diffusion-model");
        item.model = QStringLiteral("a.safetensors");
        item.size = 10;
        item.hostFile = QStringLiteral("a.safetensors");
        item.hostSize = 11;
        item.baseHash = QStringLiteral("sha256:aa");
        HostDownload other = item;
        other.baseHash = QStringLiteral("sha256:bb"); // another workflow file of the same name and size
        QVERIFY(item.trustKey() != other.trustKey());
        other = item;
        other.hostHash = QStringLiteral("sha256:cc"); // the host's hash is not in the key
        QCOMPARE(item.trustKey(), other.trustKey());
    }

    // #997: a plain yes keeps nothing, and a no (even with the box ticked) keeps nothing: the question comes back.
    void aYesWithoutAlwaysAndANoKeepNothing() {
        Rig rig;
        rig.documentModels = recordedModels();
        rig.hostList = listOf(QStringLiteral("diffusion_models/flux-2-klein-4b.safetensors"), kSize + 1000);
        QSignalSpy asked(rig.service.get(), &RunService::hostDownloadsNeeded);
        QString queuedRun;
        connect(rig.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queuedRun = run;
        });
        const QString yes = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(asked.size(), 1);
        rig.service->answerHostDownloads(yes, true, asked.first().at(2).toInt());
        QTRY_COMPARE(queuedRun, yes);
        QVERIFY(!QFileInfo::exists(rig.dir.path() + "/remote-consent.json"));
        const QString no = rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(asked.size(), 2);
        rig.service->answerHostDownloads(no, false, asked.last().at(2).toInt(), true);
        QTest::qWait(100);
        QVERIFY(!QFileInfo::exists(rig.dir.path() + "/remote-consent.json"));
        rig.service->start(rig.request(handleOf("flux-2-klein-4b.safetensors", kHash)));
        QTRY_COMPARE(asked.size(), 3);
    }

    // #814 on the command line: a file the host has by name and size runs at once (the replacement) and is asked to be hashed; one of another
    // size refuses with the list and names --use-host-files, which uses it.
    void theCliUsesAHostsFileByNameAndAsksForAnotherSize() {
        QTemporaryDir home;
        cli::Context context;
        context.log = [](const QString &) {};
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        HostModelList list = listOf(QStringLiteral("diffusion_models/a.safetensors"), 100);
        HostModelCache kept(home.filePath("host_models"));
        QMap<QString, QStringList> asked;
        cli::FetchMissing options;
        options.offered = true;
        options.hostModels = &kept;
        options.askToHash = [&](const QMap<QString, QStringList> &names) { asked = names; };
        options.sourceLookup = [&list](const Registry *, const QJsonArray &) {
            SourceLookup lookup = lookupOf({known("a.safetensors", 100, kHub + "a.safetensors", kHash)});
            lookup.hostFile = [&list](const QString &, const QJsonObject &handle, qint64 size) -> std::optional<HostFileMatch> { return list.match(handle, size); };
            return lookup;
        };
        Uses replacements;
        options.replacements = &replacements;
        Errors notes;
        options.notes = &notes;
        const QList<HostModelNeed> lacking = {need(handleOf("a.safetensors", kHash))};
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(notes.size(), 1); // the node's warning, for the output and the run
        QCOMPARE(notes.first().code, QStringLiteral("model_unverified_on_host"));
        QCOMPARE(notes.first().node, QStringLiteral("s"));
        QCOMPARE(notes.first().severity, Error::Severity::Warning);
        QCOMPARE(asked.value("gx10"), QStringList{QStringLiteral("diffusion_models/a.safetensors")});
        QCOMPARE(replacements.value(kHash).value("on_host").toString(), QStringLiteral("gx10"));
        QCOMPARE(kept.unverified(gx).size(), 1);

        list = listOf(QStringLiteral("diffusion_models/a.safetensors"), 120);
        const Errors refused = cli::hostDownloadProblems(lacking, {gx}, context, options);
        QCOMPARE(refused.size(), 1);
        QVERIFY2(refused.first().message.contains("has a file named diffusion_models/a.safetensors"), qPrintable(refused.first().message));
        QVERIFY(refused.first().hint.contains("--use-host-files"));
        options.useHostFiles = true;
        notes.clear();
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(replacements.value(kHash).value("size").toDouble(), 120.0);
        QCOMPARE(notes.size(), 1);
        QCOMPARE(notes.first().code, QStringLiteral("model_other_size_on_host"));
        QVERIFY2(notes.first().message.contains("its size differs"), qPrintable(notes.first().message));
    }

    // A look (`canvas places`, #847): the run's own plan for the host, and nothing the run would do with it: no hash asked of the host, no
    // note, no replacement, nothing kept, nothing refused. The plan says what the run then asks: a file of the same name and another size.
    void aLookIsTheRunsPlanAndDoesNothing() {
        QTemporaryDir home;
        cli::Context context;
        context.log = [](const QString &) {};
        ProviderInstance gx;
        gx.name = QStringLiteral("gx10");
        HostModelList list = listOf(QStringLiteral("diffusion_models/a.safetensors"), 100);
        HostModelCache kept(home.filePath("host_models"));
        QMap<QString, QStringList> asked;
        cli::FetchMissing options;
        options.offered = true;
        options.allowed = true;
        options.hostModels = &kept;
        options.askToHash = [&](const QMap<QString, QStringList> &names) { asked = names; };
        options.sourceLookup = [&list](const Registry *, const QJsonArray &) {
            SourceLookup lookup = lookupOf({known("a.safetensors", 100, kHub + "a.safetensors", kHash)});
            lookup.hostFile = [&list](const QString &, const QJsonObject &handle, qint64 size) -> std::optional<HostFileMatch> { return list.match(handle, size); };
            return lookup;
        };
        Uses replacements;
        options.replacements = &replacements;
        Errors notes;
        options.notes = &notes;
        HostDownloadPlan plan;
        options.planned = &plan;
        const QList<HostModelNeed> lacking = {need(handleOf("a.safetensors", kHash))};
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(plan.items.size(), 1);
        QVERIFY(plan.items.first().present); // by name and size: the run reads it, nothing to get
        QVERIFY(asked.isEmpty() && notes.isEmpty() && replacements.isEmpty() && kept.unverified(gx).isEmpty());
        list = listOf(QStringLiteral("diffusion_models/a.safetensors"), 120);
        QVERIFY(cli::hostDownloadProblems(lacking, {gx}, context, options).isEmpty());
        QCOMPARE(plan.items.size(), 1);
        QVERIFY(plan.items.first().sameName && !plan.items.first().present); // the run asks about it (--use-host-files)
        QVERIFY(plan.toFetch().isEmpty());
        QVERIFY(asked.isEmpty() && notes.isEmpty() && replacements.isEmpty());
        QVERIFY(cli::hostDownloadProblems({}, {gx}, context, options).isEmpty());
        QVERIFY(plan.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestRunDownloads)
#include "test_run_downloads.moc"
