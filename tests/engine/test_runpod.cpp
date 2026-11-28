// The RunPod pod manager and provider (spec 8.7 "The `runpod` provider", epic #735) against a fake RunPod on a loopback server. No
// network: FUGUE_RUNPOD_API and FUGUE_RUNPOD_PROXY point at the server (honoured at loopback hosts only), and no real key is used.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QtTest>

#include "engine/providers.h"
#include "engine/providers_file.h"
#include "engine/remote_consent.h"
#include "engine/runpod.h"
#include "fake_http.h"
#include "provider_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

const QByteArray kApiKey = "rpa_TESTAPIKEY0123456789";

// A RunPod with a few GPUs in stock, one pod at a time.
struct FakeRunPod {
    FakeHttpServer server;
    QStringList inStock;     // GPU ids a create succeeds for
    int startingPolls = 1;   // GET /pods/pod1 says STARTING this many times first
    int proxyDownPolls = 1;  // the helper answers 502 this many times after RUNNING
    int pollsSeen = 0;
    int proxyPolls = 0;
    bool podGone = false;    // GET /pods/pod1 says 404
    bool neverUp = false;    // the pod runs, the helper never answers
    double price = 0.5;

    bool start() {
        if (!server.listen())
            return false;
        server.on("POST", "/v2/pods", [this](const HttpRequest &request) {
            const QJsonObject body = QJsonDocument::fromJson(request.body).object();
            const QString gpu = body.value("gpu").toObject().value("id").toString();
            if (!inStock.contains(gpu))
                return HttpResponse{400, R"({"title":"Bad Request","detail":"no capacity for this GPU"})", "application/problem+json"};
            pollsSeen = proxyPolls = 0;
            podGone = false;
            return HttpResponse{201, QJsonDocument(QJsonObject{{"id", "pod1"}, {"status", "PROVISIONING"}, {"cost", price},
                                                               {"gpu", QJsonObject{{"id", gpu}, {"name", "Name of " + gpu}}}}).toJson()};
        });
        server.on("GET", "/v2/pods/pod1", [this](const HttpRequest &) {
            if (podGone)
                return HttpResponse{404, R"({"detail":"no such pod"})"};
            const bool running = ++pollsSeen > startingPolls;
            return HttpResponse{200, QJsonDocument(QJsonObject{{"id", "pod1"}, {"status", running ? "RUNNING" : "STARTING"}}).toJson()};
        });
        server.on("POST", "/proxy/pod1/fugue/v1/describe", [this](const HttpRequest &) {
            if (neverUp || ++proxyPolls <= proxyDownPolls)
                return HttpResponse{502, "bad gateway", "text/plain"};
            return HttpResponse{200, R"({"engine":"fugue-helper","capabilities":["image.generate"],"shares_filesystem":false})"};
        });
        server.on("POST", "/proxy/pod1/fugue/v1/submit", [](const HttpRequest &) { return HttpResponse{200, R"({"job":"j1"})"}; });
        server.on("POST", "/v2/pods/pod1/action", [](const HttpRequest &) { return HttpResponse{204, {}}; });
        server.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const HttpRequest &) {
            return HttpResponse{200, R"({"gpus":[
                {"id":"NVIDIA A100 80GB PCIe","name":"A100","memory":80,"secure":true,"price":{"secure":1.64},"availability":"LOW"},
                {"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","memory":24,"secure":true,"price":{"secure":0.69},"availability":"HIGH"},
                {"id":"NVIDIA H100","name":"H100","memory":80,"secure":false,"price":{"secure":0}}]})"};
        });
        server.on("POST", "/v2/network-volumes", [](const HttpRequest &) { return HttpResponse{201, R"({"id":"vol9","name":"fugue-models"})"}; });
        return true;
    }
    int posts(const QByteArray &path) const { return int(server.requestsTo("POST", path).size()); }
};

ProviderInstance instance(const QJsonObject &settings = {}) {
    ProviderInstance made;
    made.name = "RunPod";
    made.type = "runpod";
    made.settings = QJsonObject{{"gpus", "NVIDIA A100 80GB PCIe,NVIDIA GeForce RTX 4090"}, {"volume_id", "vol1"}, {"datacenter", "EU-RO-1"}};
    for (auto it = settings.begin(); it != settings.end(); ++it)
        made.settings.insert(it.key(), it.value());
    return made;
}

} // namespace

class TestRunPod : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    FakeRunPod m_fake;
    QDateTime m_time;
    QString statePath() const { return runPodStatePath(); }               // in the test's own state and config folders (initTestCase)
    QString secretsPath() const { return RunPodSecrets::defaultPath(); }

    std::unique_ptr<RunPod> make(const ProviderInstance &provider = instance()) {
        RunPod::Options options;
        options.pollMs = 10;
        options.readyTimeoutMs = 3000;
        options.statePath = statePath();
        options.secretsPath = secretsPath();
        options.clock = [this] { return m_time; };
        return std::make_unique<RunPod>(provider, nullptr, options);
    }

    Result<QJsonObject> run(const std::function<void(RunPod::Done)> &call) {
        std::optional<Result<QJsonObject>> got;
        call([&](const Result<QJsonObject> &outcome) { got = outcome; });
        if (!QTest::qWaitFor([&] { return got.has_value(); }, 5000))
            return Result<QJsonObject>(makeError(QStringLiteral("internal"), QStringLiteral("No reply.")));
        return *got;
    }
    Result<QJsonObject> start(RunPod &pod) { return run([&](RunPod::Done done) { pod.start(done); }); }

    QByteArray fileText(const QString &path) const {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

private slots:
    void initTestCase() {
        qputenv("XDG_STATE_HOME", m_dir.filePath("state").toUtf8());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath("config").toUtf8());
        QVERIFY(m_fake.start());
        qputenv("FUGUE_RUNPOD_API", m_fake.server.origin() + "/v2");
        qputenv("FUGUE_RUNPOD_PROXY", m_fake.server.origin() + "/proxy");
    }

    void init() {
        QFile::remove(statePath());
        QFile::remove(secretsPath());
        m_fake.server.clearRequests();
        m_fake.inStock = {"NVIDIA GeForce RTX 4090"};
        m_fake.startingPolls = m_fake.proxyDownPolls = 1;
        m_fake.neverUp = m_fake.podGone = false;
        m_fake.price = 0.5;
        m_time = QDateTime(QDate(2026, 11, 28), QTime(10, 0), QTimeZone::UTC);
        QVERIFY(RunPodSecrets(secretsPath()).setApiKey(QString::fromLatin1(kApiKey)).isEmpty());
    }

    // The first GPU is out of stock: the next is tried. The pod gets the image, a fresh key, the port and the volume, and the manager waits
    // for RunPod to say RUNNING and for the helper to answer describe with the pod's key.
    void createFallsBackThroughGpusAndWaitsUntilReady() {
        auto pod = make();
        QStringList progress;
        connect(pod.get(), &RunPod::progress, this, [&](const QString &line) { progress << line; });
        const Result<QJsonObject> started = start(*pod);
        QVERIFY2(started.ok(), qPrintable(started.errors().value(0).message));
        QCOMPARE(started->value("state").toString(), QString("ready"));
        QCOMPARE(started->value("pod_id").toString(), QString("pod1"));
        QCOMPARE(started->value("gpu_id").toString(), QString("NVIDIA GeForce RTX 4090"));
        QCOMPARE(started->value("price_per_hour").toDouble(), 0.5);
        QCOMPARE(started->value("address").toString(), QString::fromUtf8(m_fake.server.origin() + "/proxy/pod1"));

        const QList<HttpRequest> creates = m_fake.server.requestsTo("POST", "/v2/pods");
        QCOMPARE(creates.size(), 2); // the A100, refused, then the 4090
        const QJsonObject first = QJsonDocument::fromJson(creates.at(0).body).object();
        QCOMPARE(first.value("gpu").toObject().value("id").toString(), QString("NVIDIA A100 80GB PCIe"));
        const QJsonObject body = QJsonDocument::fromJson(creates.at(1).body).object();
        QCOMPARE(body.value("gpu").toObject().value("id").toString(), QString("NVIDIA GeForce RTX 4090"));
        QVERIFY(body.value("image").toString().startsWith("ghcr.io/bmaltais/fugue-helper:"));
        QCOMPARE(body.value("cloud").toString(), QString("SECURE"));
        QCOMPARE(body.value("ports").toArray().at(0).toString(), QString("8765/http"));
        QCOMPARE(body.value("disk").toInt(), 40);
        QCOMPARE(body.value("dataCenterIds").toArray().at(0).toString(), QString("EU-RO-1"));
        const QJsonObject mount = body.value("mounts").toObject().value("network").toArray().at(0).toObject();
        QCOMPARE(mount.value("volumeId").toString(), QString("vol1"));
        QCOMPARE(mount.value("path").toString(), QString("/workspace"));
        const QString podKey = body.value("env").toObject().value("FUGUE_HELPER_KEY").toString();
        QVERIFY(podKey.size() >= 32);
        QCOMPARE(creates.at(1).headers.value("authorization"), "Bearer " + kApiKey);

        // The helper was asked with the pod's key (not the account's), and more than once: it answered 502 first.
        const QList<HttpRequest> asked = m_fake.server.requestsTo("POST", "/proxy/pod1/fugue/v1/describe");
        QVERIFY(asked.size() >= 2);
        QCOMPARE(asked.last().headers.value("authorization"), "Bearer " + podKey.toUtf8());
        QVERIFY(!progress.isEmpty());
        QVERIFY(progress.last().contains("Ready"));
        // The key is kept in the secrets store with the pod id.
        QCOMPARE(RunPodSecrets(secretsPath()).podKey("pod1"), podKey);
        QCOMPARE(loadRunPodState("RunPod", statePath()).describe.value("engine").toString(), QString("fugue-helper"));
    }

    void everyGpuOutOfStockIsOneErrorNamingThemAndStartsNothing() {
        m_fake.inStock = {};
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QCOMPARE(started.errors().first().code, QString("provider_unreachable"));
        QVERIFY(started.errors().first().message.contains("NVIDIA A100 80GB PCIe"));
        QVERIFY(started.errors().first().message.contains("NVIDIA GeForce RTX 4090"));
        QCOMPARE(pod->status().value("state").toString(), QString("stopped"));
        QVERIFY(!pod->busy());
    }

    void noKeyAndNoGpuAreRefusedBeforeAnyCall() {
        RunPodSecrets(secretsPath()).setApiKey({});
        auto pod = make();
        Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QCOMPARE(started.errors().first().code, QString("usage"));
        QVERIFY(started.errors().first().message.contains("API key"));
        RunPodSecrets(secretsPath()).setApiKey(QString::fromLatin1(kApiKey));
        started = start(*make(instance({{"gpus", ""}})));
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("no GPU"));
        QVERIFY(m_fake.server.requests().isEmpty());
    }

    // No job for idle_minutes ends the pod (terminate: a stopped pod can lose its GPU, so a start always makes a new one); a job
    // that is going counts as activity.
    void idleEndsThePodAndTouchRestartsTheCount() {
        auto pod = make(instance({{"idle_minutes", 10}}));
        QVERIFY(start(*pod).ok());
        m_time = m_time.addSecs(9 * 60);
        QString reason = "unset";
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QCOMPARE(m_fake.posts("/v2/pods/pod1/action"), 0);

        pod->touch(); // 9 minutes in: a job
        m_time = m_time.addSecs(9 * 60);
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QCOMPARE(m_fake.posts("/v2/pods/pod1/action"), 0);

        m_time = m_time.addSecs(2 * 60);
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString("idle"));
        const QList<HttpRequest> actions = m_fake.server.requestsTo("POST", "/v2/pods/pod1/action");
        QCOMPARE(actions.size(), 1);
        QCOMPARE(QJsonDocument::fromJson(actions.first().body).object().value("action").toString(), QString("terminate"));
        const QJsonObject status = pod->status();
        QCOMPARE(status.value("state").toString(), QString("stopped"));
        QCOMPARE(status.value("end_reason").toString(), QString("idle"));
        QVERIFY(status.value("pod_id").toString().isEmpty());
        QVERIFY(RunPodSecrets(secretsPath()).podKey("pod1").isEmpty()); // the pod's key is forgotten with it
    }

    // The session budget ends the pod at the limit, whatever the idle time.
    void budgetEndsThePodAndTheCostIsKept() {
        auto pod = make(instance({{"budget_usd", 0.25}, {"idle_minutes", 600}}));
        QVERIFY(start(*pod).ok());
        m_time = m_time.addSecs(29 * 60); // 0.5 per hour: $0.2417
        QString reason = "unset";
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QVERIFY(qAbs(pod->status().value("cost_usd").toDouble() - 0.2417) < 0.001);
        m_time = m_time.addSecs(2 * 60); // $0.2583
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString("budget"));
        const QJsonObject status = pod->status();
        QCOMPARE(status.value("state").toString(), QString("stopped"));
        QCOMPARE(status.value("end_reason").toString(), QString("budget"));
        QVERIFY(qAbs(status.value("last_cost_usd").toDouble() - 0.2583) < 0.001);
        QCOMPARE(status.value("cost_usd").toDouble(), status.value("last_cost_usd").toDouble()); // it no longer grows
    }

    void terminateEndsThePodAndAnUnknownPodIsNoFailure() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        Result<QJsonObject> ended = run([&](RunPod::Done done) { pod->terminate(done); });
        QVERIFY(ended.ok());
        QCOMPARE(ended->value("state").toString(), QString("stopped"));
        QCOMPARE(ended->value("end_reason").toString(), QString("terminated"));
        QCOMPARE(m_fake.posts("/v2/pods/pod1/action"), 1);
        // Nothing left: no second call.
        ended = run([&](RunPod::Done done) { pod->terminate(done); });
        QVERIFY(ended.ok());
        QCOMPARE(m_fake.posts("/v2/pods/pod1/action"), 1);
    }

    // Fugue restarts: the state file and the secrets say the pod is still there. A start adopts it (no second pod) and a pod RunPod no
    // longer has is forgotten.
    void aRestartFindsTheRunningPodAndAdoptsIt() {
        {
            auto first = make();
            QVERIFY(start(*first).ok());
        }
        m_fake.server.clearRequests();
        auto again = make();
        QCOMPARE(again->status().value("state").toString(), QString("ready"));
        QCOMPARE(again->status().value("pod_id").toString(), QString("pod1"));
        const Result<QJsonObject> started = start(*again);
        QVERIFY(started.ok());
        QCOMPARE(m_fake.posts("/v2/pods"), 0); // no new pod
        QCOMPARE(started->value("pod_id").toString(), QString("pod1"));

        m_fake.podGone = true;
        const Result<QJsonObject> refreshed = run([&](RunPod::Done done) { again->refresh(done); });
        QVERIFY(refreshed.ok());
        QCOMPARE(refreshed->value("state").toString(), QString("stopped"));
        QCOMPARE(refreshed->value("end_reason").toString(), QString("lost"));
    }

    // A pod that never answers is ended at the deadline, so it does not bill for nothing.
    void aPodThatNeverAnswersIsEndedAtTheDeadline() {
        m_fake.neverUp = true;
        RunPod::Options options;
        options.pollMs = 10;
        options.readyTimeoutMs = 150;
        options.statePath = statePath();
        options.secretsPath = secretsPath();
        options.clock = [this] { return m_time; };
        RunPod pod(instance(), nullptr, options);
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QCOMPARE(started.errors().first().code, QString("provider_unreachable"));
        QCOMPARE(m_fake.posts("/v2/pods/pod1/action"), 1);
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
    }

    void theKeysAreNeverWrittenToProvidersJsonOrTheStateFile() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const QString podKey = RunPodSecrets(secretsPath()).podKey("pod1");
        QVERIFY(!podKey.isEmpty());
        // What the rest of Fugue loads carries the helper's address and key (so it is a paired helper) ...
        QList<ProviderInstance> loaded = resolveRunPodInstances({instance()}, statePath(), RunPodSecrets(secretsPath()));
        QCOMPARE(loaded.first().address, QString::fromUtf8(m_fake.server.origin() + "/proxy/pod1"));
        QCOMPARE(loaded.first().key, podKey);
        ProviderInstance real = loaded.first(); // at RunPod's own address (the test's is loopback, which is this machine)
        real.address = "https://pod1-8765.proxy.runpod.net";
        QVERIFY(isPairedHelper(real));
        QVERIFY(!isPairedHelper(instance())); // ... and one without a pod is no host yet
        // ... but saving them writes neither.
        const QString providers = m_dir.filePath("providers.json");
        QVERIFY(saveProviderInstances(providers, loaded).isEmpty());
        const QByteArray written = fileText(providers);
        QVERIFY(!written.contains(kApiKey));
        QVERIFY(!written.contains(podKey.toUtf8()));
        QVERIFY(!written.contains("proxy"));
        QVERIFY(!fileText(statePath()).contains(podKey.toUtf8()));
        QVERIFY(!fileText(statePath()).contains(kApiKey));
        QCOMPARE(QFileInfo(secretsPath()).permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther | QFileDevice::WriteGroup | QFileDevice::WriteOther),
                 QFileDevice::Permissions());
        // Nor does what the manager says while it works.
        QVERIFY(!QJsonDocument(pod->status()).toJson().contains(podKey.toUtf8()));
    }

    // The question names RunPod and the GPU; a changed GPU or cloud is another thing agreed to, and a pod that is not up is still off-machine.
    void theConsentQuestionNamesRunPodAndTheGpu() {
        const ProviderInstance a = instance();
        QCOMPARE(placementOf(a), Placement::OffMachine);
        QVERIFY(anyOffMachine({a}));
        QVERIFY(hostOf(a).contains("RunPod"));
        QVERIFY(hostOf(a).contains("NVIDIA A100 80GB PCIe"));
        const Error question = consentNeededError({RemoteUse{a.name, hostOf(a), consentFingerprint(a), {"pictures", "prompts"}, {"n"}}});
        QVERIFY(question.message.contains("RunPod pod on NVIDIA A100 80GB PCIe"));
        QVERIFY(question.message.contains("pictures and prompts"));
        QVERIFY(consentFingerprint(instance({{"gpus", "NVIDIA H100"}})) != consentFingerprint(a));
        QVERIFY(consentFingerprint(instance({{"cloud", "COMMUNITY"}})) != consentFingerprint(a));
        QCOMPARE(consentFingerprint(instance({{"idle_minutes", 3}})), consentFingerprint(a)); // the idle time is not a data question
    }

    // A pod that is down is placed by what its helper said the last time, and the first job started there brings it up.
    void aJobPlacedOnAStoppedPodStartsItAndGoesToTheHelper() {
        m_fake.startingPolls = m_fake.proxyDownPolls = 0;
        ProviderInstance stopped = instance();
        {
            Result<std::shared_ptr<Provider>> made = createProvider(stopped);
            QVERIFY(made.ok());
            const Result<Description> none = await<Description>([&](Reply<Description> reply) { made.value()->describe(reply); });
            QVERIFY(!none.ok()); // no pod has run yet: nothing to place by
            QCOMPARE(none.errors().first().code, QString("provider_unreachable"));
        }
        auto first = make(stopped);
        QVERIFY(start(*first).ok());
        QVERIFY(run([&](RunPod::Done done) { first->stop(done); }).ok());
        m_fake.server.clearRequests();

        Result<std::shared_ptr<Provider>> made = createProvider(stopped);
        QVERIFY(made.ok());
        const Result<Description> described = await<Description>([&](Reply<Description> reply) { made.value()->describe(reply); });
        QVERIFY(described.ok());
        QVERIFY(described->offer("image.generate"));
        QVERIFY(!described->sharesFilesystem);
        QCOMPARE(m_fake.posts("/v2/pods"), 0); // describing costs nothing

        JobRequest request;
        request.capability = "image.generate";
        request.outputDir = m_dir.path();
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { made.value()->submit(request, reply); });
        QVERIFY2(job.ok(), qPrintable(job.errors().value(0).message));
        QCOMPARE(job.value(), QString("j1"));
        QCOMPARE(m_fake.posts("/v2/pods"), 2); // the A100 refused, the 4090 given: a new pod, not a resume
        QCOMPARE(m_fake.posts("/proxy/pod1/fugue/v1/submit"), 1);
        // What the instance carries once the pod is up makes it a paired helper's address.
        QCOMPARE(resolveRunPodInstances({stopped}).first().address, QString::fromUtf8(m_fake.server.origin() + "/proxy/pod1"));
    }

    void theCatalogListsGpusWithVramAndPriceCheapestFirst() {
        auto pod = make();
        std::optional<Result<QList<RunPodGpu>>> got;
        pod->gpus([&](const Result<QList<RunPodGpu>> &list) { got = list; });
        QTRY_VERIFY(got.has_value());
        QVERIFY(got->ok());
        QCOMPARE(got->value().size(), 2); // the H100 is not in the secure cloud
        QCOMPARE(got->value().at(0).id, QString("NVIDIA GeForce RTX 4090"));
        QCOMPARE(got->value().at(0).memoryGb, 24);
        QCOMPARE(got->value().at(0).pricePerHour, 0.69);
        QCOMPARE(got->value().at(1).memoryGb, 80);
    }

    void aVolumeIsMadeInADataCenter() {
        auto pod = make();
        Result<QJsonObject> made = run([&](RunPod::Done done) { pod->createVolume(200, "EU-RO-1", done); });
        QVERIFY(made.ok());
        QCOMPARE(made->value("volume_id").toString(), QString("vol9"));
        const QJsonObject body = QJsonDocument::fromJson(m_fake.server.requestsTo("POST", "/v2/network-volumes").first().body).object();
        QCOMPARE(body.value("size").toInt(), 200);
        QCOMPARE(body.value("dataCenter").toString(), QString("EU-RO-1"));
        made = run([&](RunPod::Done done) { pod->createVolume(5, "EU-RO-1", done); });
        QVERIFY(!made.ok());
        QCOMPARE(m_fake.posts("/v2/network-volumes"), 1);
    }

    void aTestAddressThatIsNotLoopbackIsIgnored() {
        qputenv("FUGUE_RUNPOD_API", "https://api.example.com/v2");
        qputenv("FUGUE_RUNPOD_PROXY", "http://10.0.0.5:9");
        QCOMPARE(RunPod::apiBase(), QString("https://api.runpod.io/v2"));
        QCOMPARE(RunPod::proxyAddress("abc"), QString("https://abc-8765.proxy.runpod.net"));
        qputenv("FUGUE_RUNPOD_API", m_fake.server.origin() + "/v2");
        qputenv("FUGUE_RUNPOD_PROXY", m_fake.server.origin() + "/proxy");
    }
};

QTEST_GUILESS_MAIN(TestRunPod)
#include "test_runpod.moc"
