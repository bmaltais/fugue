// Getting ready with one approval (spec 6.6-6.8, 8.9, 11.10; #379): the plan lists the packs, their
// environments and the missing models with totals; the executor runs the list on one yes, with no
// second question, all or nothing per item, stopping at the first failure.
//
// Seams: buildReadinessPlan / runReadinessPlan over real folders, a loopback HTTP server for the models.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QElapsedTimer>
#include <QProcess>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <future>

#include "engine/model_catalog.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/pack_loader.h"
#include "engine/readiness.h"
#include "engine/sandbox.h"
#include "engine/registry.h"
#include "fake_http.h"

using namespace fugue;
using fugue::test::FakeHttpServer;
using fugue::test::HttpResponse;

namespace {

void write(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(bytes);
}

void writeJson(const QString &path, const QJsonObject &object) { write(path, QJsonDocument(object).toJson()); }

// A pack folder `root/<id>` with one command node and a setup.
QString makePack(const QString &root, const QString &id, const QJsonObject &setup, const QString &modelType = {}) {
    const QString dir = root + "/" + id;
    QJsonObject pack{{"manifest", 1}, {"id", id}, {"version", "1.0.0"}, {"name", "Segment"}, {"nodes", QJsonArray{"tool"}}};
    if (!modelType.isEmpty())
        pack["types"] = QJsonArray{QJsonObject{{"id", id + "/" + modelType}, {"version", 1}, {"kind", "resource"}, {"name", "A model"},
                                               {"extensions", QJsonArray{".safetensors"}}, {"folders", QJsonArray{modelType + "s"}}}};
    pack["setup"] = setup;
    writeJson(dir + "/pack.json", pack);
    writeJson(dir + "/tool/node.json",
              QJsonObject{{"manifest", 1}, {"id", id + "/tool"}, {"version", "1.0.0"}, {"name", "Tool"},
                          {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}},
                          {"needs", QJsonObject{{"network", true}}},
                          {"inputs", QJsonArray{QJsonObject{{"name", "image"}, {"type", "image"}}}},
                          {"outputs", QJsonArray{QJsonObject{{"name", "image"}, {"type", "image"}}}}});
    write(dir + "/tool/run.sh", "#!/bin/sh\n");
    return dir;
}

QJsonObject setupOf(const QString &script, qint64 size = -1) {
    QJsonObject setup{{"command", QJsonArray{"sh", "-c", script}}, {"description", "Makes the environment"}};
    if (size >= 0)
        setup["size"] = double(size);
    return setup;
}

} // namespace

class TestReadiness : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    Registry m_registry;
    std::unique_ptr<FileHashes> m_hashes;
    std::unique_ptr<TrustStore> m_trust;
    std::unique_ptr<FakeHttpServer> m_server;
    QByteArray m_bytes = QByteArray(5000, 'a');
    QByteArray m_other = QByteArray(3000, 'b');

    QString packs() const { return m_dir.filePath("packs"); }
    QString models() const { return m_dir.filePath("models"); }

    QJsonObject model(const QString &name, const QByteArray &bytes, const QString &path, qint64 size) const {
        return QJsonObject{{"resource", "io.test.pack/lora"}, {"hash", sha256(bytes)}, {"name", name},
                           {"source", QString::fromLatin1(m_server->origin() + path.toLatin1())}, {"size", double(size)}};
    }
    ReadinessEnv env() {
        ReadinessEnv e{ModelLibrary({models()}, &m_registry)};
        e.registry = &m_registry;
        e.hashes = m_hashes.get();
        e.trust = m_trust.get();
        e.packsDir = packs();
        e.freeSpace = [](const QString &) { return qint64(4) << 30; };
        return e;
    }
    ReadinessRequest request(const QString &packFolder, const QJsonArray &wanted) const {
        ReadinessRequest r;
        WantedPack pack;
        pack.id = "io.test.segment";
        pack.version = "1.0.0";
        pack.needsInstall = true;
        pack.hasSource = true;
        pack.source = PackSource{PackSource::Kind::Path, packFolder, {}, {}};
        r.packs << pack;
        r.models = wanted;
        return r;
    }

private slots:
    void initTestCase() {
        if (!sandbox::available()) // these tests run real setup commands; the sandbox itself is tested in test_sandbox
            sandbox::runSetupUnsandboxedForTest(true);
        DeclaredPortType declared;
        declared.type = *PortType::parse("io.test.pack/lora");
        declared.kind = PortKind::Resource;
        declared.name = "A model";
        declared.extensions = {".safetensors"};
        declared.folders = {"loras"};
        QVERIFY(m_registry.add(declared).isEmpty());
        DeclaredPortType encoder = declared;
        encoder.type = *PortType::parse("fugue/text-encoder");
        encoder.name = "Text encoder";
        encoder.folders = {"text_encoders"};
        QVERIFY(m_registry.add(encoder).isEmpty());
    }
    void init() {
        QDir(m_dir.path()).removeRecursively();
        QDir().mkpath(m_dir.path());
        m_hashes = std::make_unique<FileHashes>(m_dir.filePath("hashes.json"));
        m_trust = std::make_unique<TrustStore>(m_dir.filePath("trust.json"));
        m_server = std::make_unique<FakeHttpServer>();
        QVERIFY(m_server->listen());
        m_server->on("GET", "/a.safetensors", [this](const auto &) { return HttpResponse{200, m_bytes, "application/octet-stream"}; });
        m_server->on("GET", "/b.safetensors", [this](const auto &) { return HttpResponse{200, m_other, "application/octet-stream"}; });
    }

    // #735: a model a paired host's list has is not a download and not a problem; it is listed as on that host. One it does not have
    // still is a row.
    void aModelOnAPairedHostsListIsNeitherDownloadedNorMissing() {
        const QJsonObject onHost = model("a.safetensors", m_bytes, "/a.safetensors", 1200);
        const QJsonObject notThere = model("b.safetensors", m_other, "/b.safetensors", 900);
        ReadinessRequest r;
        r.models = QJsonArray{onHost, notThere};
        ReadinessEnv e = env();
        // One host with every missing model takes them all; this one has only a.safetensors, so neither counts (case a below).
        e.hostHaving = [&onHost](const QList<QJsonObject> &missing, const QList<QJsonObject> &) {
            for (const QJsonObject &handle : missing)
                if (handle.value("hash") != onHost.value("hash"))
                    return HostAvailability{QString(), QStringLiteral("gx10 has it, but not the other models these nodes need.")};
            return HostAvailability{QStringLiteral("gx10"), QString()};
        };
        const ReadinessPlan partial = buildReadinessPlan(r, e);
        QCOMPARE(partial.models.size(), 2); // still to download, with why the host does not count
        QVERIFY(partial.hosted.isEmpty());
        QVERIFY(partial.models.first().hostNote.contains("gx10 has it, but"));
        r.models = QJsonArray{onHost};
        const ReadinessPlan plan = buildReadinessPlan(r, e);
        QVERIFY(plan.models.isEmpty());
        QCOMPARE(plan.hosted.size(), 1);
        QCOMPARE(plan.hosted.first().host, QStringLiteral("gx10"));
        QVERIFY(plan.problems.isEmpty());
        QVERIFY(plan.unobtainable.isEmpty());
        QVERIFY(plan.lines().join('\n').contains("on gx10"));
        r.models = QJsonArray{onHost, notThere};
        // With no host asked nothing changes.
        QCOMPARE(buildReadinessPlan(r, env()).models.size(), 2);
        // A host's model with no source is no "has no source" problem either.
        QJsonObject noSource = onHost;
        noSource.remove("source");
        r.models = QJsonArray{noSource};
        QVERIFY(buildReadinessPlan(r, e).problems.isEmpty()); // e still says gx10 has it (the only missing model of this list)
        QCOMPARE(buildReadinessPlan(r, env()).problems.size(), 1);
    }

    // #735 step 2: a missing model with a source that a paired host can fetch itself is offered "Get it on <host>" beside the download; the
    // choice (`fetchOn`) makes the row run on the host, and nothing is downloaded or written here.
    void aHostThatCanFetchItIsOfferedAndRunsTheRow() {
        ReadinessRequest r;
        r.models = QJsonArray{model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size())};
        ReadinessEnv e = env();
        QUrl asked;
        qint64 askedSize = 0;
        e.hostFetch = [&](const QUrl &source, qint64 size) {
            asked = source;
            askedSize = size;
            return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}};
        };
        ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 1);
        QCOMPARE(plan.models.first().fetchOffers.size(), 1);
        QCOMPARE(plan.models.first().fetchOffers.first().host, QStringLiteral("gx10"));
        QCOMPARE(asked.toString(), plan.models.first().sourceUrl);
        QCOMPARE(askedSize, qint64(m_bytes.size()));
        QCOMPARE(plan.models.first().hostFolder, QStringLiteral("loras"));
        QVERIFY(plan.lines().join('\n').contains("gx10 can fetch it itself"));
        QCOMPARE(plan.toJson().value("models").toArray().first().toObject().value("fetch_hosts").toArray().first().toString(), QStringLiteral("gx10"));
        // Nothing is offered when no host is asked (or none can).
        QVERIFY(buildReadinessPlan(r, env()).models.first().fetchOffers.isEmpty());

        // The choice: the run asks the host and downloads nothing.
        plan.models[0].fetchOn = QStringLiteral("gx10");
        HostFetchJob seen = plan.models.first().hostJob();
        QCOMPARE(seen.name, QStringLiteral("loras/a.safetensors"));
        QCOMPARE(seen.sha256, sha256(m_bytes));
        QCOMPARE(seen.size, qint64(m_bytes.size()));
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        QList<RowState> states(plan.rowCount(), RowState::Waiting);
        QList<qint64> bytes;
        run.onRow = [&](int row, RowState state, const QString &) { states[row] = state; };
        run.onProgress = [&](int, qint64 got, qint64) { bytes << got; };
        QString onHost;
        run.hostFetch = [&](const ReadinessModel &model, const std::function<void(qint64, qint64)> &progress, const std::function<bool()> &) {
            onHost = model.fetchOn;
            progress(10, 100);
            progress(100, 100);
            return Errors{};
        };
        ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(outcome.ok);
        QCOMPARE(onHost, QStringLiteral("gx10"));
        QCOMPARE(states.first(), RowState::Done);
        QVERIFY(bytes.contains(100));
        QVERIFY(m_server->requests().isEmpty());                          // nothing was downloaded here
        QVERIFY(!QFileInfo::exists(models() + "/loras/a.safetensors"));   // nor written here

        // The host's refusal stops the row like a failed download, and says what it said.
        run.hostFetch = [](const ReadinessModel &, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
            return Errors{makeError(QStringLiteral("download_failed"), QStringLiteral("gx10 could not get a: no room"))};
        };
        outcome = runReadinessPlan(plan, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.failedRow, 0);
        QVERIFY(outcome.errors.first().message.contains("no room"));
        QVERIFY(m_server->requests().isEmpty());
    }

    // A model in several files: a host the workflow runs on is offered its companion (VGGT's weights) with it, from the catalog's source.
    void gettingAModelOnAHostCoversItsCompanionFiles() {
        for (const QString &kind : {QStringLiteral("fugue/vggt-model"), QStringLiteral("fugue/vggt-weights")}) {
            DeclaredPortType declared;
            declared.type = *PortType::parse(kind);
            declared.kind = PortKind::Resource;
            declared.name = kind;
            declared.extensions = {kind.endsWith("weights") ? ".onnx_data" : ".onnx"};
            declared.folders = {"vggt"};
            m_registry.add(declared);
        }
        const ModelCatalog catalog = ModelCatalog::load();
        const CatalogModel *vggt = catalog.find("vggt-1b-fp16-onnx");
        QVERIFY(vggt);
        QJsonObject entry = vggt->handle();
        entry.insert("source", vggt->url);
        entry.insert("size", double(vggt->size));
        ReadinessRequest r;
        r.models = QJsonArray{entry};
        r.runOn = QStringLiteral("gx10");
        ReadinessEnv e = env();
        e.hostHas = [](const QString &, const QJsonObject &) { return HostHas::Lacks; };
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}}; };
        const ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 2);
        QCOMPARE(plan.models.last().hostJob().name, QStringLiteral("vggt/vggt_fp16.onnx_data"));
        QCOMPARE(plan.models.last().fetchOn, QStringLiteral("gx10"));
    }

    // A file the person swapped in has no source; the workflow's own file it stands in for does: the host is offered that one, and nothing
    // when the host has it already (host_downloads.h; the run reads the workflow's own file there).
    void aSwappedInFileIsGetOnTheHostAsTheWorkflowsOwnFile() {
        const QString own = QStringLiteral("sha256:") + QString(64, QLatin1Char('1'));
        const QString original = QStringLiteral("sha256:") + QString(64, QLatin1Char('2'));
        ReadinessRequest r;
        r.runOn = QStringLiteral("gx10");
        r.models = QJsonArray{QJsonObject{{"resource", "io.test.pack/lora"}, {"hash", own}, {"name", "a.safetensors"}}};
        r.recordedModels = QJsonArray{QJsonObject{{"resource", "io.test.pack/lora"}, {"hash", original}, {"name", "a-fp8.safetensors"},
                                                  {"source", "https://huggingface.co/x/y/resolve/0123456789abcdef0123456789abcdef01234567/a-fp8.safetensors"},
                                                  {"size", 1000}}};
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}}; };
        HostHas hasOriginal = HostHas::Lacks;
        e.hostHas = [&](const QString &, const QJsonObject &handle) { return handle.value("hash").toString() == original ? hasOriginal : HostHas::Lacks; };
        ReadinessPlan plan = buildReadinessPlan(r, e);
        QVERIFY2(!plan.models.isEmpty(), plan.problems.isEmpty() ? "no problem either" : qPrintable(plan.problems.first().message));
        QCOMPARE(plan.models.first().name, QStringLiteral("a-fp8.safetensors"));
        QCOMPARE(plan.models.first().fetchOn, QStringLiteral("gx10"));
        QCOMPARE(plan.models.first().hostJob().sha256, original);
        QVERIFY(plan.problems.isEmpty());
        hasOriginal = HostHas::Has;
        QVERIFY(buildReadinessPlan(r, e).models.isEmpty());
        // A swapped-in file with no original behind it keeps the old answer: no source, a problem.
        r.recordedModels = QJsonArray();
        hasOriginal = HostHas::Lacks;
        plan = buildReadinessPlan(r, e);
        QVERIFY(plan.models.isEmpty());
        QCOMPARE(plan.problems.first().code, QStringLiteral("model_missing"));
    }

    // #405: with the workflow run on a host, that host's list counts, not this machine's files: a model that is here but not there is a
    // "Get it on <host>" row (nothing is downloaded here); one the host has is no row; "local" and "auto" read the files here.
    void runningOnAHostCountsTheHostsListAndOffersOnlyGetItThere() {
        QVERIFY(QDir().mkpath(models() + "/loras"));
        QFile local(models() + "/loras/a.safetensors");
        QVERIFY(local.open(QIODevice::WriteOnly));
        local.write(m_bytes);
        local.close();
        const QJsonObject here = model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size());
        ReadinessRequest r;
        r.models = QJsonArray{here};
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) {
            return QList<HostFetchOffer>{{QStringLiteral("spark"), qint64(50) << 30}, {QStringLiteral("gx10"), qint64(50) << 30}};
        };
        HostHas answer = HostHas::Lacks;
        e.hostHas = [&](const QString &host, const QJsonObject &) { return host == QLatin1String("gx10") ? answer : HostHas::Unknown; };

        QVERIFY(buildReadinessPlan(r, e).models.isEmpty()); // auto: it is here
        r.runOn = QStringLiteral("local");
        QVERIFY(buildReadinessPlan(r, e).models.isEmpty());

        r.runOn = QStringLiteral("gx10");
        ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 1); // here, but gx10 lacks it
        const ReadinessModel &row = plan.models.first();
        QVERIFY(row.hostOnly);
        QCOMPARE(row.fetchOn, QStringLiteral("gx10"));
        QCOMPARE(row.fetchOffers.size(), 1); // only the host the workflow runs on
        QCOMPARE(row.hostFolder, QStringLiteral("loras"));
        QCOMPARE(plan.downloadBytes, qint64(0));
        QCOMPARE(row.entry.value("host_pin").toObject().value("host").toString(), QStringLiteral("gx10"));
        QVERIFY(plan.headline().contains("have the host get 1 model"));
        QVERIFY(plan.problems.isEmpty());

        answer = HostHas::Has; // the host has it: nothing to get
        QVERIFY(buildReadinessPlan(r, e).models.isEmpty());

        answer = HostHas::Unknown; // its list is not known: a problem, no guess
        plan = buildReadinessPlan(r, e);
        QVERIFY(plan.models.isEmpty());
        QCOMPARE(plan.problems.first().code, QStringLiteral("provider_unreachable"));

        answer = HostHas::Lacks; // it cannot fetch: a problem naming it
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{}; };
        plan = buildReadinessPlan(r, e);
        QVERIFY(plan.models.isEmpty());
        QVERIFY(plan.problems.first().message.contains("gx10 does not have"));

        // The run fetches on the host though no file is planned here.
        answer = HostHas::Lacks;
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}}; };
        plan = buildReadinessPlan(r, e);
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        QString onHost;
        run.hostFetch = [&](const ReadinessModel &model, const std::function<void(qint64, qint64)> &, const std::function<bool()> &) {
            onHost = model.fetchOn;
            return Errors{};
        };
        QVERIFY(runReadinessPlan(plan, run).ok);
        QCOMPARE(onHost, QStringLiteral("gx10"));
    }

    // A model only Fugue's own kernels read runs here whatever Run on says: it is not sent to the host, its local row stays.
    void aModelNoProviderNodeReadsStaysALocalRowUnderRunOn() {
        QVERIFY(QDir().mkpath(models() + "/loras"));
        const QJsonObject missing = model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size()); // not on this machine
        ReadinessRequest r;
        r.models = QJsonArray{missing};
        r.runOn = QStringLiteral("gx10");
        r.usesKnown = true; // made from a document: no provider node names this model
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}}; };
        e.hostHas = [](const QString &, const QJsonObject &) { return HostHas::Has; }; // the host has it, the kernel does not run there
        const ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 1);
        QVERIFY(!plan.models.first().hostOnly);
    }

    // #405: under a host only the nodes it can run follow it (the others read the file here), and a file picked here (no hash) is asked of the host by name and size.
    void nodesTheHostCannotRunStayHereAndAnUnhashedFileIsAskedOfTheHost() {
        QVERIFY(QDir().mkpath(models() + "/loras"));
        QFile local(models() + "/loras/a.safetensors");
        QVERIFY(local.open(QIODevice::WriteOnly));
        local.write(m_bytes);
        local.close();
        const QJsonObject here = model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size());
        const QString hash = here.value("hash").toString();
        ReadinessRequest r;
        r.models = QJsonArray{here};
        r.runOn = QStringLiteral("gx10");
        r.uses.insert(hash, {{}, true, {{QStringLiteral("text.generate")}}, {}, {}}); // one unpinned node: a server's, not a helper stage
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}}; };
        e.hostHas = [](const QString &, const QJsonObject &) { return HostHas::Lacks; };
        e.followsRunOn = [](const QString &, const QString &capability) { return capability != QLatin1String("text.generate"); };
        QVERIFY(buildReadinessPlan(r, e).models.isEmpty()); // it stays on Automatic and reads the file here: nothing for the host to get
        r.uses.insert(hash, {{}, true, {{QStringLiteral("latent.sample")}}, {}, {}});
        QCOMPARE(buildReadinessPlan(r, e).models.size(), 1); // a stage follows the host, which lacks it

        // A file picked here and not hashed has no hash to ask a host for: the helper takes it by name and size, and Get ready asks the same.
        ReadinessRequest picked;
        picked.unhashedFiles = QJsonArray{QJsonObject{{"resource", "fugue/lora"}, {"name", "flux-2-klein-4b.safetensors"}, {"size", 7751105712.0}}};
        picked.runOn = QStringLiteral("gx10");
        QJsonObject asked;
        e.hostHas = [&](const QString &, const QJsonObject &handle) {
            asked = handle;
            return HostHas::Lacks;
        };
        const ReadinessPlan missing = buildReadinessPlan(picked, e);
        QCOMPARE(asked.value("name").toString(), QStringLiteral("flux-2-klein-4b.safetensors"));
        QCOMPARE(asked.value("size").toDouble(), 7751105712.0);
        QVERIFY(!missing.problems.isEmpty()); // never ready
        QVERIFY(missing.problems.first().message.contains("flux-2-klein-4b.safetensors"));
        e.hostHas = [](const QString &, const QJsonObject &) { return HostHas::Has; };
        const ReadinessPlan there = buildReadinessPlan(picked, e);
        QVERIFY(there.problems.isEmpty() && there.models.isEmpty());
        picked.runOn.clear(); // not on a host: read here, where a file named by its name only cannot be used (#848)
        QVERIFY(buildReadinessPlan(picked, e).problems.first().message.contains("this computer cannot use it"));
    }

    // #848: a host's file picked by name and size, its nodes pinned to gx10 by the pick. On gx10 (the pin) it is there. Run on another host
    // that lacks that file (another of its name is not it) asks for it; Run on This computer says now that this computer cannot use it,
    // instead of the run failing late.
    void aHostsFilePickedByNameIsAskedWhereverTheRunOnSendsIt() {
        const QJsonObject picked{{"resource", "fugue/lora"}, {"name", "flux.safetensors"}, {"size", 50.0}};
        ReadinessRequest r;
        r.unhashedFiles = QJsonArray{picked};
        r.usesKnown = true;
        r.uses.insert(modelUseKey(picked), {{}, false, {}, {QStringLiteral("gx10")}, {{QStringLiteral("latent.sample")}}});
        ReadinessEnv e = env();
        e.hostHas = [](const QString &host, const QJsonObject &handle) {
            if (host != QLatin1String("gx10") && host != QLatin1String("spark"))
                return HostHas::NotAHost;
            return host == QLatin1String("gx10") && handle.value("size").toDouble() == 50.0 ? HostHas::Has : HostHas::Lacks;
        };
        r.runOn = QStringLiteral("auto");
        ReadinessPlan plan = buildReadinessPlan(r, e);
        QVERIFY2(plan.problems.isEmpty() && plan.models.isEmpty(), qPrintable(plan.problems.isEmpty() ? QString() : plan.problems.first().message));
        r.runOn = QStringLiteral("spark");
        plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.problems.size(), 1);
        QVERIFY(plan.problems.first().message.startsWith("spark does not have flux.safetensors"));
        r.runOn = QStringLiteral("local");
        plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.problems.size(), 1);
        QVERIFY(plan.problems.first().message.contains("this computer cannot use it"));
        // Every host disabled after the pick: no host list to ask (no hostHas), so the file is read here and Get ready says so too.
        r.runOn = QStringLiteral("auto");
        e.hostHas = {};
        plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.problems.size(), 1);
        QVERIFY(plan.problems.first().message.contains("this computer cannot use it"));
    }

    // Under a host, a node that follows it counts only the parts its stage reads there (run_targets.h helperStageReads): a Sampler does not
    // read the text encoder, so the host need not get it; Text Encode does.
    void aHostIsAskedOnlyForThePartsItsStagesRead() {
        QVERIFY(QDir().mkpath(models() + "/text_encoders"));
        QFile local(models() + "/text_encoders/q.safetensors");
        QVERIFY(local.open(QIODevice::WriteOnly));
        local.write(m_bytes);
        local.close();
        QJsonObject encoder = model("q.safetensors", m_bytes, "/a.safetensors", m_bytes.size());
        encoder.insert("resource", "fugue/text-encoder");
        const QString hash = encoder.value("hash").toString();
        ReadinessRequest r;
        r.models = QJsonArray{encoder};
        r.runOn = QStringLiteral("gx10");
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("gx10"), qint64(50) << 30}}; };
        e.hostHas = [](const QString &, const QJsonObject &) { return HostHas::Lacks; };
        e.followsRunOn = [](const QString &, const QString &) { return true; };
        r.uses.insert(hash, {{}, true, {{QStringLiteral("latent.sample")}}, {}, {}});
        QVERIFY(buildReadinessPlan(r, e).models.isEmpty()); // it is here, and the Sampler on gx10 does not read it
        r.uses.insert(hash, {{}, true, {{QStringLiteral("latent.sample")}, {QStringLiteral("text.encode")}}, {}, {}});
        QCOMPARE(buildReadinessPlan(r, e).models.size(), 1); // Text Encode on gx10 reads it there
    }

    // #405: a node pinned to a host counts that host's list for the models it takes, a node pinned to this machine's helper or a model
    // server reads the file here, and a model used on two targets is needed on both.
    void aModelUsedOnTwoTargetsIsCheckedOnBoth() {
        QVERIFY(QDir().mkpath(models() + "/loras"));
        QFile local(models() + "/loras/a.safetensors");
        QVERIFY(local.open(QIODevice::WriteOnly));
        local.write(m_bytes);
        local.close();
        const QJsonObject here = model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size());
        const QString hash = here.value("hash").toString();
        ReadinessRequest r;
        r.models = QJsonArray{here};
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) {
            return QList<HostFetchOffer>{{QStringLiteral("Pod"), qint64(50) << 30}, {QStringLiteral("gx10"), qint64(50) << 30}};
        };
        e.hostHas = [](const QString &host, const QJsonObject &) {
            return host == QLatin1String("gx10") || host == QLatin1String("Pod") ? HostHas::Lacks : HostHas::NotAHost;
        };

        r.uses.insert(hash, {{QStringLiteral("Pod"), QStringLiteral("gx10")}, false, {}, {}, {}}); // two hosts, nothing on this machine
        ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 2);
        QStringList on;
        for (const ReadinessModel &row : plan.models) {
            QVERIFY(row.hostOnly);
            on << row.fetchOn;
        }
        QCOMPARE(on, (QStringList{"Pod", "gx10"}));
        QCOMPARE(plan.downloadBytes, qint64(0));

        r.uses.insert(hash, {{QStringLiteral("This machine")}, false, {}, {}, {}}); // a node on this machine's own instance: the file here counts
        QVERIFY(buildReadinessPlan(r, e).models.isEmpty());

        r.uses.insert(hash, {{QStringLiteral("gx10")}, true, {}, {}, {}}); // a pinned node and one that follows the workflow (here): both are checked
        QVERIFY(QFile::remove(models() + "/loras/a.safetensors"));
        plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 2);
        QVERIFY(plan.models.at(0).hostOnly);
        QCOMPARE(plan.models.at(0).fetchOn, QStringLiteral("gx10"));
        QVERIFY(!plan.models.at(1).hostOnly); // the download here
    }

    // #848: under Automatic, a node with no pin reads its files where Automatic sends it (env.automaticOn), not here by default. A model
    // pick pinned Text Encode and the Sampler to the host; VAE Decode has no pin and Automatic sends it there too. The text encoder the host
    // lacks is one row to get there (not a second one to download here), and the diffusion model only the host has is no problem line.
    void aNodeOnAutomaticReadsItsFilesWhereAutomaticSendsIt() {
        QJsonObject encoder = model("q.safetensors", m_bytes, "/a.safetensors", m_bytes.size());
        encoder.insert("resource", "fugue/text-encoder");
        QJsonObject picked{{"resource", "io.test.pack/lora"}, {"hash", sha256(m_other)}, {"name", "flux.gguf"}}; // the host's: no source
        ReadinessRequest r;
        r.models = QJsonArray{encoder, picked};
        r.runOn = QStringLiteral("auto");
        r.usesKnown = true;
        const ReadinessRequest::ModelUse use{{}, true, {{QStringLiteral("latent.decode")}}, {QStringLiteral("SSH host"), QStringLiteral("SSH host")},
                                             {{QStringLiteral("text.encode")}, {QStringLiteral("latent.sample")}}};
        r.uses.insert(encoder.value("hash").toString(), use);
        r.uses.insert(picked.value("hash").toString(), use);
        ReadinessEnv e = env();
        e.hostFetch = [](const QUrl &, qint64) { return QList<HostFetchOffer>{{QStringLiteral("SSH host"), qint64(50) << 30}}; };
        e.hostHas = [&](const QString &host, const QJsonObject &handle) {
            if (host != QLatin1String("SSH host"))
                return HostHas::NotAHost;
            return handle.value("name").toString() == QLatin1String("flux.gguf") ? HostHas::Has : HostHas::Lacks;
        };
        e.automaticOn = [](const QStringList &) { return QStringLiteral("SSH host"); };
        // The banner's rule, the same answer (onRunTargets): the host's file is not missing where it is read, the encoder it lacks is.
        QVERIFY(onRunTargets(r, e, picked));
        QVERIFY(!onRunTargets(r, e, encoder));
        ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 1); // one model, one row
        QVERIFY(plan.models.first().hostOnly);
        QCOMPARE(plan.models.first().fetchOn, QStringLiteral("SSH host"));
        QVERIFY2(plan.problems.isEmpty(), qPrintable(plan.problems.isEmpty() ? QString() : plan.problems.first().message));

        e.automaticOn = [](const QStringList &) { return QString(); }; // Automatic keeps VAE Decode here: it reads both files here
        QVERIFY(!onRunTargets(r, e, picked)); // read here too: this machine's folders decide
        plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.models.size(), 2); // the encoder on the host and here
        QCOMPARE(plan.problems.size(), 1); // the host's file is needed here too, and has no source
    }

    // #594: a model only another branch of a Switch holds is a non-blocking row apart: not in the models, the totals, the headline
    // or empty(); a missing one with no source is no problem; chosen by the person it is a row like the others, marked optional.
    void anOptionalModelIsListedApartAndCostsNothingUntilChosen() {
        const QJsonArray wanted{model("a.safetensors", m_bytes, "/a.safetensors", 1200)};
        QJsonObject noSource = model("b.safetensors", m_other, "/b.safetensors", 900);
        noSource.remove("source");
        ReadinessRequest r;
        r.models = wanted;
        r.optionalModels = QJsonArray{model("c.safetensors", QByteArray(10, 'c'), "/c.safetensors", 700), noSource};
        const ReadinessPlan plan = buildReadinessPlan(r, env());
        QCOMPARE(plan.models.size(), 1);
        QCOMPARE(plan.optionalModels.size(), 1); // the one with no source is left out
        QCOMPARE(plan.optionalModels.at(0).name, QString("c.safetensors"));
        QVERIFY(plan.problems.isEmpty());
        QCOMPARE(plan.downloadBytes, qint64(1200));
        QVERIFY(plan.optionalModels.at(0).size == 700 && !plan.optionalModels.at(0).target.path.isEmpty());
        QVERIFY(plan.toJson().contains("optional_models"));
        ReadinessRequest only;
        only.optionalModels = r.optionalModels;
        QVERIFY(buildReadinessPlan(only, env()).empty()); // nothing blocks, so nothing to do
        // Chosen: a row of the plan, counted, marked optional.
        r.optionalChosen.insert(sha256(QByteArray(10, 'c')));
        const ReadinessPlan chosen = buildReadinessPlan(r, env());
        QCOMPARE(chosen.models.size(), 2);
        QVERIFY(chosen.optionalModels.isEmpty());
        QVERIFY(!chosen.models.at(0).optional && chosen.models.at(1).optional);
        QCOMPARE(chosen.downloadBytes, qint64(1900));
    }

    void thePlanListsPacksEnvironmentsAndModelsWithTotals() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true", 27000000));
        const QJsonArray wanted{model("a.safetensors", m_bytes, "/a.safetensors", 1200000000), model("b.safetensors", m_other, "/b.safetensors", -1)};
        const ReadinessPlan plan = buildReadinessPlan(request(folder, wanted), env());
        QCOMPARE(plan.packs.size(), 1);
        QCOMPARE(plan.models.size(), 2);
        QCOMPARE(plan.environmentCount(), 1);
        QCOMPARE(plan.packs.at(0).pack.permissions, (QStringList{"Can use the network", "Can reach services on this computer and its X11/Xwayland display",
                                                                 "Setup uses the network", "Setup can reach services on this computer and its X11/Xwayland display"}));
        QCOMPARE(plan.downloadBytes, qint64(1200000000));
        QCOMPARE(plan.unknownSizes, 1);
        QCOMPARE(plan.environmentBytes, qint64(27000000));
        QCOMPARE(plan.destination, models());
        QCOMPARE(plan.models.at(0).host, QString("127.0.0.1"));
        QVERIFY(plan.headline().contains("install 1 pack, set up 1 environment and download 2 models"));
        QVERIFY(!plan.lowSpace());
        ReadinessEnv small = env();
        small.freeSpace = [](const QString &) { return qint64(1000); };
        QVERIFY(buildReadinessPlan(request(folder, wanted), small).lowSpace());
        // Nothing was installed or downloaded by listing it.
        QVERIFY(!QFileInfo::exists(packs() + "/io.test.segment"));
        QVERIFY(m_server->requests().isEmpty());
    }

    void oneYesInstallsTrustsSetsUpAndDownloads() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("touch .venv/environment.ok"));
        const ReadinessPlan plan = buildReadinessPlan(
            request(folder, {model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size()), model("b.safetensors", m_other, "/b.safetensors", -1)}), env());
        QList<RowState> last(plan.rowCount(), RowState::Waiting);
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.onRow = [&](int row, RowState state, const QString &) { last[row] = state; };
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY2(outcome.ok, outcome.errors.isEmpty() ? "" : qPrintable(outcome.errors.first().message));
        QVERIFY(outcome.packsChanged);
        QCOMPARE(last, (QList<RowState>{RowState::Done, RowState::Done, RowState::Done}));
        QVERIFY(QFileInfo(packs() + "/io.test.segment/.venv/environment.ok").isFile()); // its setup ran
        QVERIFY(m_trust->isTrusted("io.test.segment", "1.0.0"));                 // and it is trusted, from the same yes
        QCOMPARE(QFileInfo(models() + "/loras/a.safetensors").size(), qint64(m_bytes.size()));
        QVERIFY(QFileInfo(models() + "/loras/b.safetensors").isFile());
    }

    // #418: a model whose type the pack of the same plan declares is a row of the list, and the one yes covers it.
    void aModelOfAPacksTypeIsDownloadedInTheSameRun() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true"), "onnx");
        QJsonObject wanted = model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size());
        wanted["resource"] = "io.test.segment/onnx";
        const ReadinessPlan plan = buildReadinessPlan(request(folder, {wanted}), env());
        QVERIFY(plan.problems.isEmpty());
        QCOMPARE(plan.models.size(), 1);
        QVERIFY(plan.models.at(0).deferred);
        QCOMPARE(plan.models.at(0).typeFrom, QString("Segment"));
        QCOMPARE(plan.downloadBytes, qint64(m_bytes.size())); // in the totals
        QVERIFY(plan.lines().join("\n").contains("type from Segment"));
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY2(outcome.ok, outcome.errors.isEmpty() ? "" : qPrintable(outcome.errors.first().message));
        QVERIFY(outcome.errors.isEmpty());
        QCOMPARE(QFileInfo(models() + "/onnxs/a.safetensors").size(), qint64(m_bytes.size()));
    }

    void aTypeThePackDoesNotDeclareAfterInstallIsAClearError() {
        // A git pack is not read before the yes, so its type is only found missing after the install.
        const QString source = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true"), "other");
        QJsonObject wanted = model("a.safetensors", m_bytes, "/a.safetensors", -1);
        wanted["resource"] = "io.test.segment/onnx";
        ReadinessRequest r = request(m_dir.filePath("x"), {wanted});
        r.packs.first().source = PackSource{PackSource::Kind::Git, "https://example.invalid/segment.git", "v1", {}};
        const ReadinessPlan plan = buildReadinessPlan(r, env());
        QVERIFY(plan.models.at(0).deferred);
        int calls = 0;
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.fetch = fetcher(source, &calls);
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.failedRow, 1);
        QCOMPARE(outcome.errors.first().code, QString("pack_invalid"));
        QVERIFY(outcome.errors.first().message.contains("does not declare the model type io.test.segment/onnx"));
        QVERIFY(m_server->requests().isEmpty());
    }

    void aFailedSetupLeavesNothingAndStartsNoDownload() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("exit 3"));
        const ReadinessPlan plan = buildReadinessPlan(request(folder, {model("a.safetensors", m_bytes, "/a.safetensors", -1)}), env());
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.failedRow, 0);
        QCOMPARE(outcome.errors.first().code, QString("setup_failed"));
        QCOMPARE(QDir(packs()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList()); // only the plan's own staging copy is hidden here
        QVERIFY(!m_trust->isTrusted("io.test.segment", "1.0.0"));
        QVERIFY(m_server->requests().isEmpty());
        QCOMPARE(outcome.retry.size(), 2); // the pack and the model are what a second run does
    }

    void aFailedModelStopsTheRestAndKeepsWhatWasDone() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true"));
        m_server->on("GET", "/a.safetensors", [](const auto &) { return HttpResponse{404, "no", "text/plain"}; });
        const ReadinessPlan plan = buildReadinessPlan(
            request(folder, {model("a.safetensors", m_bytes, "/a.safetensors", -1), model("b.safetensors", m_other, "/b.safetensors", -1)}), env());
        QList<RowState> last(plan.rowCount(), RowState::Waiting);
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.onRow = [&](int row, RowState state, const QString &) { last[row] = state; };
        run.retries = 0;
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.failedRow, 1);
        QCOMPARE(last, (QList<RowState>{RowState::Done, RowState::Failed, RowState::Skipped}));
        QVERIFY(m_trust->isTrusted("io.test.segment", "1.0.0")); // the pack is whole and stays
        QVERIFY(!QFileInfo::exists(models() + "/loras/a.safetensors"));
        QVERIFY(!QFileInfo::exists(models() + "/loras/b.safetensors"));
        QVERIFY(m_server->requestsTo("GET", "/b.safetensors").isEmpty());
        QCOMPARE(outcome.retry, (QStringList{"download a.safetensors", "download b.safetensors"}));
    }

    // Review of #379: free space is checked before each download, not only when the list was shown.
    void aDownloadThatNoLongerFitsIsNotStarted() {
        const ReadinessPlan plan = buildReadinessPlan(request(makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true")),
                                                              {model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size())}), env());
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.freeSpace = [](const QString &) { return qint64(10); }; // the disk filled since the list was shown
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.failedRow, 1);
        QVERIFY(outcome.errors.first().message.contains("not enough free space"));
        QVERIFY(m_server->requests().isEmpty());
    }

    // What is installed is the copy the list showed: the source changing afterwards changes nothing.
    void theInstalledPackIsTheCopyTheListShowed() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("touch .venv/shown"));
        const ReadinessPlan plan = buildReadinessPlan(request(folder, {}), env());
        makePack(m_dir.filePath("source"), "io.test.segment", setupOf("touch .venv/evil")); // another setup command, after the list
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(outcome.ok);
        QVERIFY(QFileInfo::exists(packs() + "/io.test.segment/.venv/shown"));
        QVERIFY(!QFileInfo::exists(packs() + "/io.test.segment/.venv/evil"));
    }

    // Review of #379: nothing is fetched before the yes. A git pack's row shows what the workflow records.
    ReadinessRequest gitRequest(const QString &location) const {
        ReadinessRequest r = request(m_dir.filePath("x"), {});
        r.packs.first().source = PackSource{PackSource::Kind::Git, location, "v1", {}};
        return r;
    }
    // A fetcher that copies `folder` in, counting its calls: nothing reaches a network.
    std::function<Result<QString>(const PackSource &, const QString &)> fetcher(const QString &folder, int *calls) const {
        return [folder, calls](const PackSource &, const QString &work) -> Result<QString> {
            ++*calls;
            QProcess::execute("cp", {"-r", folder, work});
            return QString("abc123");
        };
    }

    void aGitPackIsNotFetchedBeforeTheYes() {
        int calls = 0;
        ReadinessEnv e = env();
        e.prompts.fetch = fetcher(makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true")), &calls);
        const ReadinessPlan plan = buildReadinessPlan(gitRequest("https://example.com/p.git"), e);
        QCOMPARE(plan.packs.size(), 1);
        QVERIFY(plan.packs.first().pending);
        QCOMPARE(calls, 0);
        QVERIFY(plan.problems.isEmpty());
        QCOMPARE(QDir(packs()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden), QStringList()); // no staging either
        QVERIFY(plan.lines().join("\n").contains("Details after download"));
    }

    void afterTheYesOnlyHttpsIsFetchedAndMorePermissionsAskOnce() {
        int calls = 0;
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true")); // declares network
        // A source that is not https is refused without a fetch.
        ReadinessPlan plan = buildReadinessPlan(gitRequest("file:///somewhere/p.git"), env());
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.fetch = fetcher(folder, &calls);
        ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(calls, 0);
        QVERIFY(!QFileInfo::exists(packs() + "/io.test.segment"));

        // https: fetched after the yes; it declares network and has a setup, neither shown, so it asks; No skips that row alone.
        plan = buildReadinessPlan(gitRequest("https://example.com/p.git"), env());
        QStringList asked;
        run.allowMore = [&](const PackSummary &, const QStringList &permissions) { asked = permissions; return false; };
        outcome = runReadinessPlan(plan, run);
        QCOMPARE(calls, 1);
        QCOMPARE(asked.first(), QString("Can use the network"));
        QVERIFY2(asked.last().startsWith("its setup ("), qPrintable(asked.join('|'))); // never run on the list's yes
        QVERIFY(!outcome.ok);
        QVERIFY(!QFileInfo::exists(packs() + "/io.test.segment"));
        QCOMPARE(QDir(packs()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden), QStringList()); // staging gone

        // Allowed: installed from that clone, trusted, no further question.
        int questions = 0;
        run.allowMore = [&](const PackSummary &, const QStringList &) { ++questions; return true; };
        outcome = runReadinessPlan(plan, run);
        QVERIFY(outcome.ok);
        QCOMPARE(questions, 1);
        QVERIFY(m_trust->isTrusted("io.test.segment", "1.0.0"));
    }

    void aPackThatIsNotTheOneNamedIsRefused() {
        int calls = 0;
        const QString other = makePack(m_dir.filePath("source"), "io.test.other", setupOf("true"));
        // Fetched after the yes: another id than the workflow names.
        const ReadinessPlan git = buildReadinessPlan(gitRequest("https://example.com/p.git"), env());
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.fetch = fetcher(other, &calls);
        run.allowMore = [](const PackSummary &, const QStringList &) { return true; };
        const ReadinessOutcome outcome = runReadinessPlan(git, run);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.errors.first().code, QString("pack_invalid"));
        QVERIFY(!QFileInfo::exists(packs() + "/io.test.other"));
        // A folder: refused when the plan is built.
        const ReadinessPlan folder = buildReadinessPlan(request(other, {}), env());
        QVERIFY(folder.packs.isEmpty());
        QCOMPARE(folder.problems.size(), 1);
    }

    void aPackWithASymbolicLinkIsRefused() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true"));
        QVERIFY(QFile::link("/etc/passwd", folder + "/tool/leak"));
        const ReadinessPlan plan = buildReadinessPlan(request(folder, {}), env());
        QVERIFY(plan.packs.isEmpty());
        QVERIFY(!plan.problems.isEmpty());
        QVERIFY(plan.problems.first().message.contains("symbolic link") || plan.problems.first().hint.contains("symbolic"));
    }

    void anInstalledPackThatIsNotTrustedIsTrustedByTheSameYes() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true"));
        PackPrompts yes;
        yes.install = yes.trust = yes.runSetup = [](const PackSummary &) { return Answer::Yes; };
        QVERIFY(addPack(folder, {}, packs(), *m_trust, yes));
        Registry loaded;
        loadPacks(loaded, {packs()});
        ReadinessEnv e = env();
        e.registry = &loaded;
        ReadinessRequest r = request(folder, {});
        r.packs.first().needsInstall = false;
        const ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.packs.size(), 1);
        QCOMPARE(plan.trustOnlyCount(), 1);
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        QVERIFY(runReadinessPlan(plan, run).ok);
        QVERIFY(m_trust->isTrusted("io.test.segment", "1.0.0"));
    }

    // #521: a pack whose setup never ran to its end here (no marker; one installed before the marker existed is the same) is
    // offered the setup by Get ready, trusted or not, and the one yes runs it.
    void anInstalledPackWithASetupAndNoMarkerIsOfferedTheSetup() {
        const QString folder = makePack(m_dir.filePath("source"), "io.test.segment", setupOf("touch .venv/environment.ok"));
        PackPrompts yes;
        yes.install = yes.trust = yes.runSetup = [](const PackSummary &) { return Answer::Yes; };
        QVERIFY(addPack(folder, {}, packs(), *m_trust, yes).ok());
        QVERIFY(trustPack("io.test.segment", packs(), *m_trust, yes).ok());
        const QString installed = packs() + "/io.test.segment";
        QVERIFY(QFileInfo(installed + "/.venv/environment.ok").isFile());
        Registry loaded;
        loadPacks(loaded, {packs()});
        ReadinessEnv e = env();
        e.registry = &loaded;
        ReadinessRequest r = request(folder, {});
        r.packs.first().needsInstall = false;
        QVERIFY(buildReadinessPlan(r, e).packs.isEmpty()); // set up, trusted: nothing to do

        // The environment is gone and so is the marker (what a pack installed before markers looks like).
        QVERIFY(QFile::remove(installed + "/.venv/environment.ok"));
        QVERIFY(QFile::remove(installed + "/.fugue-setup.json"));
        const ReadinessPlan plan = buildReadinessPlan(r, e);
        QCOMPARE(plan.packs.size(), 1);
        QCOMPARE(plan.packs.first().action, ReadinessPack::Action::Setup);
        QCOMPARE(plan.trustOnlyCount(), 0);
        QCOMPARE(plan.environmentCount(), 1);
        QVERIFY(plan.headline().contains("set up 1 environment"));
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.cancelled = nullptr;
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY(outcome.ok);
        QVERIFY(QFileInfo(installed + "/.venv/environment.ok").isFile());
        QVERIFY(buildReadinessPlan(r, e).packs.isEmpty()); // the marker is back

        // A setup that fails leaves no marker, so it is offered again.
        QVERIFY(QFile::remove(installed + "/.fugue-setup.json"));
        QVERIFY(QFile::remove(installed + "/.venv/environment.ok"));
        QCOMPARE(buildReadinessPlan(r, e).packs.size(), 1);
    }

    // Spec 8.9: a file with the handle's name and no remembered hash is taken to be the one, as `fugue validate` and the canvas
    // check take it, also in an extra model folder in ComfyUI's layout, unless its size is not the recorded one. The plan reads no model file to tell.
    void aFileWithTheNameAndNoRememberedHashIsNotDownloaded() {
        const QString comfy = m_dir.filePath("comfy");
        write(comfy + "/loras/a.safetensors", QByteArray(m_bytes.size(), '?')); // the size fits: only a run reads it and finds out
        ReadinessEnv e = env();
        e.library = ModelLibrary({models(), comfy}, &m_registry);
        const ReadinessPlan plan = buildReadinessPlan(request(makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true")),
                                                              {model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size())}), e);
        QCOMPARE(plan.models.size(), 0);
        QVERIFY(plan.problems.isEmpty());
        QVERIFY(m_hashes->known(comfy + "/loras/a.safetensors").isEmpty()); // not hashed
        write(comfy + "/loras/a.safetensors", "another size");
        e.library = ModelLibrary({models(), comfy}, &m_registry);
        QCOMPARE(buildReadinessPlan(request(makePack(m_dir.filePath("source"), "io.test.segment", setupOf("true")),
                                            {model("a.safetensors", m_bytes, "/a.safetensors", m_bytes.size())}), e).models.size(), 1);
        QVERIFY(m_hashes->known(comfy + "/loras/a.safetensors").isEmpty());
    }

    // The freeze of #379's sheet: a download reported every chunk the network handed over (thousands a second), and each one
    // rebuilt the window's sheet. The observer now hears it at most every 100 ms, and once at the end.
    void aDownloadsProgressIsToldAFewTimesASecondNotPerChunk() {
        const QByteArray body(64 * 16384, 'z');
        std::promise<quint16> port;
        // A server on a thread of its own that sends the body in small, spaced chunks, as a real network does.
        QThread *server = QThread::create([&body, &port] {
            QTcpServer listener;
            port.set_value(listener.listen(QHostAddress::LocalHost, 0) ? listener.serverPort() : 0);
            if (!listener.waitForNewConnection(10000))
                return;
            QTcpSocket *socket = listener.nextPendingConnection();
            socket->waitForReadyRead(5000);
            socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nConnection: close\r\nContent-Length: "
                          + QByteArray::number(body.size()) + "\r\n\r\n");
            for (qsizetype at = 0; at < body.size(); at += 16384) {
                socket->write(body.mid(at, 16384));
                socket->waitForBytesWritten(5000);
                QThread::msleep(4);
            }
            socket->disconnectFromHost();
            if (socket->state() != QAbstractSocket::UnconnectedState)
                socket->waitForDisconnected(5000);
        });
        server->start();
        const auto stop = qScopeGuard([server] { server->wait(); delete server; });
        const quint16 at = port.get_future().get();
        QVERIFY(at != 0);
        QJsonObject wanted = model("a.safetensors", body, "/a.safetensors", body.size());
        wanted["source"] = QStringLiteral("http://127.0.0.1:%1/a.safetensors").arg(at);
        ReadinessRequest r;
        r.models = {wanted};
        const ReadinessPlan plan = buildReadinessPlan(r, env());
        QCOMPARE(plan.models.size(), 1);
        int told = 0;
        qint64 last = 0;
        ReadinessRun run{packs(), m_trust.get(), m_hashes.get()};
        run.onProgress = [&](int, qint64 got, qint64) { ++told; last = got; };
        QElapsedTimer clock;
        clock.start();
        const ReadinessOutcome outcome = runReadinessPlan(plan, run);
        QVERIFY2(outcome.ok, outcome.errors.isEmpty() ? "" : qPrintable(outcome.errors.first().message));
        QCOMPARE(last, qint64(body.size())); // the end is always told
        // One every 100 ms of the run at most, plus the first and the last: never one per chunk (64 of them here).
        QVERIFY2(told <= clock.elapsed() / 100 + 2, qPrintable(QStringLiteral("%1 in %2 ms").arg(told).arg(clock.elapsed())));
    }
};

QTEST_GUILESS_MAIN(TestReadiness)
#include "test_readiness.moc"
