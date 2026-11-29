// The RunPod pod manager and provider (spec 8.12, epic #735) against a fake RunPod on a loopback server. No
// network: FUGUE_RUNPOD_API and FUGUE_RUNPOD_PROXY point at the server (honoured at loopback hosts only), and no real key is used.

#include <QDir>
#include <QEventLoop>
#include <QTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimeZone>
#include <QtTest>

#include "engine/json.h"
#include "engine/providers.h"
#include "engine/providers_file.h"
#include "engine/remote_consent.h"
#include "engine/runpod.h"
#include "engine/runpod_provider.h"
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
    int startingPolls = 1;   // GET /pods/pod123 says STARTING this many times first
    int proxyDownPolls = 1;  // the helper answers 502 this many times after RUNNING
    int pollsSeen = 0;
    int proxyPolls = 0;
    bool podGone = false;    // GET /pods/pod123 says 404
    bool neverUp = false;    // the pod runs, the helper never answers
    QString idleFailed;      // what the helper's describe says about its idle stop failing
    double price = 9.99;     // what the pod object says: never used, the catalog's price is
    int createStatus = 0;    // when set, the create answers this (and still makes the pod when `createMakes`)
    bool createMakes = false;
    QString lastName;
    QString idOverride;
    int actionStatus = 204;
    int actionCalls = 0;
    QString podStatusOverride;
    int extraPages = 0;      // the list is cursor-paginated: this many more pages follow the first (each with a pod that is a stray)
    bool endlessPages = false; // every page says there is another
    bool dcNoArray = false;  // ... and EU-RO-1 comes without a gpuAvailability array
    bool dcCatalog = false;  // GET /v2/catalog/datacenters answers the three data centers below (else 404)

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
            lastName = body.value("name").toString();
            if (createStatus && !createMakes)
                return HttpResponse{createStatus, "oops", "text/plain"};
            if (createStatus)
                return HttpResponse{createStatus, "oops", "text/plain"}; // made, but the answer says no
            return HttpResponse{201, QJsonDocument(QJsonObject{{"id", idOverride.isEmpty() ? "pod123" : idOverride}, {"status", "PROVISIONING"}, {"cost", price},
                                                               {"gpu", QJsonObject{{"id", gpu}, {"name", "Name of " + gpu}}}}).toJson()};
        });
        server.on("GET", "/v2/pods/pod123", [this](const HttpRequest &) {
            if (podGone)
                return HttpResponse{404, R"({"detail":"no such pod"})"};
            const bool running = ++pollsSeen > startingPolls;
            return HttpResponse{200, QJsonDocument(QJsonObject{{"id", "pod123"}, {"status", !podStatusOverride.isEmpty() ? podStatusOverride : running ? "RUNNING" : "STARTING"}}).toJson()};
        });
        server.on("POST", "/proxy/pod123/fugue/v1/describe", [this](const HttpRequest &) {
            if (neverUp || ++proxyPolls <= proxyDownPolls)
                return HttpResponse{502, "bad gateway", "text/plain"};
            QJsonObject described{{"engine", "fugue-helper"}, {"capabilities", QJsonArray{"image.generate"}}, {"shares_filesystem", false}};
            if (!idleFailed.isEmpty())
                described["idle_stop"] = QJsonObject{{"enabled", true}, {"minutes", 15}, {"state", "watching"}, {"failed", idleFailed}};
            return HttpResponse{200, QJsonDocument(described).toJson()};
        });
        server.on("POST", "/proxy/pod123/fugue/v1/submit", [](const HttpRequest &) { return HttpResponse{200, R"({"job":"j1"})"}; });
        server.on("POST", "/v2/pods/pod123/action", [this](const HttpRequest &) { ++actionCalls; return HttpResponse{actionStatus, {}}; });
        const auto page = [this](int n) {
            return [this, n](const HttpRequest &) {
                QJsonArray pods;
                if (n == 0) {
                    pods = QJsonArray{QJsonObject{{"id", "stray1abc"}, {"name", "fugue-helper-" + runPodSlug("RunPod") + "-aaaa"}, {"status", "RUNNING"}},
                                      QJsonObject{{"id", "other1abc"}, {"name", "someone-elses"}, {"status", "RUNNING"}},
                                      QJsonObject{{"id", "mate1abc"}, {"name", "fugue-helper-" + runPodSlug("Other") + "-bbbb"}, {"status", "RUNNING"}},
                                      QJsonObject{{"id", "two1abc"}, {"name", "fugue-helper-" + runPodSlug("RunPod 2") + "-cccc"}, {"status", "RUNNING"}}}; // a second RunPod entry's pod is not "RunPod"'s
                } else {
                    pods.append(QJsonObject{{"id", QString("stray%1abc").arg(n + 1)}, {"name", "fugue-helper-" + runPodSlug("RunPod") + "-p" + QString::number(n)}, {"status", "RUNNING"}});
                }
                if (createMakes && n == extraPages)
                    pods.append(QJsonObject{{"id", "pod123"}, {"name", lastName}, {"status", "RUNNING"}});
                if (extraPages == 0 && !endlessPages)
                    return HttpResponse{200, QJsonDocument(pods).toJson()}; // a bare list
                const bool more = endlessPages || n < extraPages;
                return HttpResponse{200, QJsonDocument(QJsonObject{{"pods", pods}, {"pagination", QJsonObject{{"nextCursor", more ? QJsonValue(QString("c+%1/=").arg(n + 1)) : QJsonValue()}, {"hasNextPage", more}}}}).toJson()};
            };
        };
        server.on("GET", "/v2/pods", page(0));
        for (int n = 1; n <= 25; ++n)
            server.on("GET", "/v2/pods?cursor=" + QUrl::toPercentEncoding(QString("c+%1/=").arg(n)), page(n));
        server.on("POST", "/v2/pods/ab12/action", [this](const HttpRequest &) { ++actionCalls; return HttpResponse{500, "no", "text/plain"}; });
        for (int n = 2; n <= 4; ++n)
            server.on("POST", QString("/v2/pods/stray%1abc/action").arg(n).toUtf8(), [this](const HttpRequest &) { ++actionCalls; return HttpResponse{204, {}}; });
        server.on("POST", "/v2/pods/stray1abc/action", [this](const HttpRequest &) { ++actionCalls; return HttpResponse{204, {}}; });
        server.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const HttpRequest &) {
            return HttpResponse{200, R"({"gpus":[
                {"id":"NVIDIA A100 80GB PCIe","name":"A100","memory":80,"secure":true,"price":{"secure":1.64},"availability":"LOW"},
                {"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","memory":24,"secure":true,"price":{"secure":0.69},"availability":"HIGH"},
                {"id":"NVIDIA H100","name":"H100","memory":80,"secure":false,"price":{"secure":0}}]})"};
        });
        server.on("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY", [this](const HttpRequest &) {
            if (!dcCatalog)
                return HttpResponse{404, R"({"detail":"no"})"};
            if (dcNoArray)
                return HttpResponse{200, R"({"dataCenters":[{"id":"EU-RO-1","name":"EU Romania 1","region":"EUROPE","globalNetwork":false,"networkVolumeTypes":["STANDARD"],"compliance":[]}]})"};
            return HttpResponse{200, R"({"dataCenters":[
                {"id":"US-KS-2","name":"US Kansas 2","region":"NORTH_AMERICA","globalNetwork":true,"networkVolumeTypes":["STANDARD","HIGH_PERFORMANCE"],"compliance":["SOC_2_TYPE_2"],
                 "gpuAvailability":[{"id":"NVIDIA A100 80GB PCIe","name":"A100","availability":"LOW"},{"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","availability":"LOW"}]},
                {"id":"EU-RO-1","name":"EU Romania 1","region":"EUROPE","globalNetwork":false,"networkVolumeTypes":["STANDARD"],"compliance":["GDPR"],
                 "gpuAvailability":[{"id":"NVIDIA A100 80GB PCIe","name":"A100","availability":"NONE"},{"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","availability":"HIGH"}]},
                {"id":"AP-JP-1","name":"Japan 1","region":"ASIA","globalNetwork":false,"networkVolumeTypes":[],"compliance":[]}]})"};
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
        // An event loop that the reply ends at once: qWaitFor sleeps up to 10 ms between looks, 20 ms or more per loopback request.
        std::optional<Result<QJsonObject>> got;
        QEventLoop loop;
        call([&](const Result<QJsonObject> &outcome) {
            got = outcome;
            loop.quit();
        });
        if (!got.has_value()) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        if (!got.has_value())
            return Result<QJsonObject>(makeError(QStringLiteral("internal"), QStringLiteral("No reply.")));
        return *got;
    }
    Result<QJsonObject> start(RunPod &pod) { return run([&](RunPod::Done done) { pod.start(done); }); }

    QByteArray fileText(const QString &path) const {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

private slots:
    void theDefaultImageIsTheReleaseTagInAReleaseBuildAndMainOtherwise() {
        QCOMPARE(RunPodSettings::defaultImage(true, "0.2.0"), QString("ghcr.io/bmaltais/fugue-helper:v0.2.0"));
        QCOMPARE(RunPodSettings::defaultImage(true, "0.2.0-test7"), QString("ghcr.io/bmaltais/fugue-helper:v0.2.0-test7"));
        QCOMPARE(RunPodSettings::defaultImage(false, "0.2.0"), QString("ghcr.io/bmaltais/fugue-helper:main"));
        QCOMPARE(RunPodSettings::defaultImage(true, ""), QString("ghcr.io/bmaltais/fugue-helper:main"));
        QVERIFY(!RunPodSettings::defaultImage().endsWith(":latest"));
    }
    // A new instance's first GPU: the cheapest priced one with 24 GB that is not gone, else the cheapest priced one.
    void theFirstGpuIsTheCheapestWith24GbThatIsThere() {
        const QList<RunPodGpu> catalog{{"small", "A4000", 16, 0.25, "HIGH"}, {"gone", "3090", 24, 0.30, "NONE"}, {"free", "4090", 24, 0.69, "LOW"},
                                       {"unpriced", "L4", 24, 0, "HIGH"}, {"big", "A100", 80, 1.64, "HIGH"}};
        QCOMPARE(defaultRunPodGpu(catalog), QString("free"));
        QCOMPARE(defaultRunPodGpu({{"small", "A4000", 16, 0.25, "HIGH"}, {"tiny", "T4", 12, 0.20, ""}}), QString("tiny"));
        QCOMPARE(defaultRunPodGpu({{"unpriced", "L4", 24, 0, "HIGH"}}), QString());
    }
    // The settings' defaults: the budget is $2 unless one is set (0 is none), idle 10 minutes.
    void anUnsetBudgetIsTwoDollarsAndZeroIsNone() {
        ProviderInstance instance;
        instance.type = "runpod";
        QCOMPARE(RunPodSettings::fromInstance(instance).budgetUsd, 2.0);
        QCOMPARE(RunPodSettings::fromInstance(instance).idleMinutes, 10);
        instance.settings.insert("budget_usd", "0");
        QCOMPARE(RunPodSettings::fromInstance(instance).budgetUsd, 0.0);
    }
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
        m_fake.idleFailed.clear();
        m_fake.price = 9.99;
        m_fake.createStatus = m_fake.actionCalls = 0;
        m_fake.createMakes = false;
        m_fake.dcCatalog = false;
        m_fake.dcNoArray = false;
        m_fake.idOverride.clear();
        m_fake.actionStatus = 204;
        m_fake.podStatusOverride.clear();
        QFile::remove(statePath() + ".corrupt");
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
        QCOMPARE(started->value("pod_id").toString(), QString("pod123"));
        QCOMPARE(started->value("gpu_id").toString(), QString("NVIDIA GeForce RTX 4090"));
        QCOMPARE(started->value("price_per_hour").toDouble(), 0.69); // the catalog's price of the GPU given, not the pod object's 9.99
        QCOMPARE(started->value("address").toString(), QString::fromUtf8(m_fake.server.origin() + "/proxy/pod123"));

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
        QCOMPARE(body.value("env").toObject().value("PORT").toString(), QString("8765"));
        QCOMPARE(body.value("gpu").toObject().value("minCudaVersion").toString(), QString("12.9"));
        QVERIFY(body.value("image").toString() == "ghcr.io/bmaltais/fugue-helper:main"); // never :latest
        QVERIFY(body.value("name").toString().startsWith("fugue-helper-" + runPodSlug("RunPod") + "-")); // named after the instance and the nonce
        QCOMPARE(body.value("name").toString().size(), QString("fugue-helper-" + runPodSlug("RunPod") + "-").size() + 12);
        QVERIFY(loadRunPodState("RunPod", statePath()).nonce.isEmpty()); // settled: the sweep at ready time found no extra pod
        QCOMPARE(creates.at(1).headers.value("authorization"), "Bearer " + kApiKey);

        // The helper was asked with the pod's key (not the account's), and more than once: it answered 502 first.
        const QList<HttpRequest> asked = m_fake.server.requestsTo("POST", "/proxy/pod123/fugue/v1/describe");
        QVERIFY(asked.size() >= 2);
        QCOMPARE(asked.last().headers.value("authorization"), "Bearer " + podKey.toUtf8());
        QVERIFY(!progress.isEmpty());
        QVERIFY(progress.last().contains("Ready"));
        // The key is kept in the secrets store with the pod id.
        QCOMPARE(RunPodSecrets(secretsPath()).podKey("pod123"), podKey);
        QCOMPARE(loadRunPodState("RunPod", statePath()).describe.value("engine").toString(), QString("fugue-helper"));
    }

    // listDataCenters (GET /v2/catalog/datacenters?include=GPU_AVAILABILITY): the id, name, region, volume types and the stock of each GPU; a data
    // center that does not list a GPU does not offer it (NONE), one with no gpuAvailability offers none.
    void dataCentersCarryRegionVolumesAndPerGpuStock() {
        m_fake.dcCatalog = true;
        auto pod = make();
        std::optional<Result<QList<RunPodDataCenter>>> got;
        pod->dataCenters([&](const Result<QList<RunPodDataCenter>> &list) { got = list; });
        QTRY_VERIFY(got.has_value());
        QVERIFY(got->ok());
        const QList<RunPodDataCenter> &list = got->value();
        QCOMPARE(list.size(), 3);
        QCOMPARE(list.at(0).id, QString("AP-JP-1")); // sorted by id
        QVERIFY(!list.at(0).supportsVolumes());
        const RunPodDataCenter *ro = findDataCenter(list, "eu-ro-1");
        QVERIFY(ro);
        QCOMPARE(ro->name, QString("EU Romania 1"));
        QCOMPARE(ro->regionText(), QString("Europe"));
        QCOMPARE(ro->compliance, QStringList{"GDPR"});
        QVERIFY(ro->supportsVolumes());
        QCOMPARE(ro->stockOf("NVIDIA GeForce RTX 4090"), QString("HIGH"));
        QCOMPARE(ro->stockOf("NVIDIA A100 80GB PCIe"), QString("NONE"));
        QCOMPARE(ro->stockOf("NVIDIA H100"), QString("NONE")); // not offered
        QCOMPARE(findDataCenter(list, "US-KS-2")->regionText(), QString("North America"));
        QVERIFY(findDataCenter(list, "nowhere") == nullptr);
        // The catalog's availability is replaced by the data center's.
        const QList<RunPodGpu> at = gpusAt({{"NVIDIA A100 80GB PCIe", "A100", 80, 1.64, "LOW"}, {"NVIDIA GeForce RTX 4090", "RTX 4090", 24, 0.69, "LOW"}}, ro);
        QCOMPARE(at.at(0).availability, QString("NONE"));
        QCOMPARE(at.at(1).availability, QString("HIGH"));
        QCOMPARE(m_fake.server.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").size(), 1);
    }

    // With a data center chosen the start tries the GPUs that have stock there first and says so, the others last; the id sent is RunPod's spelling.
    void aStartTriesGpusWithStockInTheChosenDataCenterFirst() {
        m_fake.dcCatalog = true;
        m_fake.inStock = {"NVIDIA A100 80GB PCIe", "NVIDIA GeForce RTX 4090"}; // the pool would give the A100: the data center lists none of it
        auto pod = make(instance({{"datacenter", "eu-ro-1"}}));
        QStringList progress;
        connect(pod.get(), &RunPod::progress, this, [&](const QString &line) { progress << line; });
        const Result<QJsonObject> started = start(*pod);
        QVERIFY2(started.ok(), qPrintable(started.errors().value(0).message));
        QCOMPARE(started->value("gpu_id").toString(), QString("NVIDIA GeForce RTX 4090"));
        const QList<HttpRequest> creates = m_fake.server.requestsTo("POST", "/v2/pods");
        QCOMPARE(creates.size(), 1); // the 4090 went first and was given
        QCOMPARE(QJsonDocument::fromJson(creates.at(0).body).object().value("dataCenterIds").toArray().at(0).toString(), QString("EU-RO-1"));
        QCOMPARE(progress.filter("NVIDIA A100 80GB PCIe has no stock listed in EU-RO-1: tried last").size(), 1);
    }

    // Stock never refuses a start: every GPU out of stock in the data center is still tried (last), and RunPod answers.
    void aStartNeverRefusesOnStock() {
        m_fake.dcCatalog = true;
        m_fake.inStock = {"NVIDIA A100 80GB PCIe"};
        auto pod = make(instance({{"gpus", "NVIDIA A100 80GB PCIe"}}));
        QVERIFY(start(*pod).ok());
        QCOMPARE(m_fake.server.requestsTo("POST", "/v2/pods").size(), 1);
    }

    // A reply without gpuAvailability says nothing about stock: every GPU is tried in the person's order.
    void aReplyWithoutAStockArrayTriesEveryGpuInOrder() {
        m_fake.dcCatalog = true;
        m_fake.dcNoArray = true;
        auto pod = make();
        QStringList progress;
        connect(pod.get(), &RunPod::progress, this, [&](const QString &line) { progress << line; });
        QVERIFY(start(*pod).ok());
        const QList<HttpRequest> creates = m_fake.server.requestsTo("POST", "/v2/pods");
        QCOMPARE(creates.size(), 2);
        QCOMPARE(QJsonDocument::fromJson(creates.at(0).body).object().value("gpu").toObject().value("id").toString(), QString("NVIDIA A100 80GB PCIe"));
        QVERIFY(progress.filter("tried last").isEmpty());
    }

    // Any data center (empty): no dataCenterIds, and the data centers are not even asked for. A data center RunPod does not list, or a failed
    // list, is said and the GPUs are tried in order as before.
    void anyDataCenterSendsNoIdsAndAnUnknownOneIsAskedForAnyway() {
        m_fake.dcCatalog = true;
        auto pod = make(instance({{"volume_id", ""}, {"datacenter", ""}}));
        QVERIFY(start(*pod).ok());
        const QJsonObject body = QJsonDocument::fromJson(m_fake.server.requestsTo("POST", "/v2/pods").last().body).object();
        QVERIFY(!body.contains("dataCenterIds"));
        QVERIFY(m_fake.server.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").isEmpty());

        init();
        m_fake.dcCatalog = true;
        auto other = make(instance({{"volume_id", ""}, {"datacenter", "MARS-1"}}));
        QStringList progress;
        connect(other.get(), &RunPod::progress, this, [&](const QString &line) { progress << line; });
        QVERIFY(start(*other).ok());
        QVERIFY(!progress.filter("lists no data center MARS-1").isEmpty());
        QCOMPARE(QJsonDocument::fromJson(m_fake.server.requestsTo("POST", "/v2/pods").last().body).object().value("dataCenterIds").toArray().at(0).toString(), QString("MARS-1"));

        init(); // the list fails (404): the same, said
        auto failing = make();
        progress.clear();
        connect(failing.get(), &RunPod::progress, this, [&](const QString &line) { progress << line; });
        QVERIFY(start(*failing).ok());
        QVERIFY(!progress.filter("Could not check the stock in EU-RO-1").isEmpty());
        QCOMPARE(m_fake.server.requestsTo("POST", "/v2/pods").size(), 2); // the A100 was tried and refused by the pool, as before
    }

    // The helper's own idle stop says in describe that it cannot end the pod: the status row and `fugue runpod status` carry it.
    void aPodThatCannotEndItselfIsWarnedAbout() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        QVERIFY(pod->status().value("helper_warning").toString().isEmpty());
        m_fake.idleFailed = QStringLiteral("RunPod accepted terminate but the pod is still running");
        const Result<QJsonObject> refreshed = run([&](RunPod::Done done) { pod->refresh(done); });
        QVERIFY(refreshed.ok());
        QCOMPARE(refreshed->value("helper_warning").toString(), m_fake.idleFailed);
        m_fake.idleFailed.clear();
        QVERIFY(run([&](RunPod::Done done) { pod->refresh(done); })->value("helper_warning").toString().isEmpty());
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

    // A model fetch onto the pod is activity, as a job is (#405): the idle stop must not end the pod under a long download.
    void aFetchThatIsGoingCountsAsActivity() {
        m_time = QDateTime(QDate(2020, 1, 1), QTime(10, 0), QTimeZone::UTC); // the helper reads the real clock: later than this
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const QDateTime before = loadRunPodState("RunPod", statePath()).lastActivity;
        QVERIFY(before.isValid());
        ProviderInstance running = instance();
        running.address = QStringLiteral("http://127.0.0.1:9"); // nothing answers: only the touch is looked at
        RunPodHelper helper(running);
        bool answered = false;
        helper.fetchStatus(QStringLiteral("diffusion_models/z.gguf"), [&](const Result<QJsonObject> &) { answered = true; });
        QTRY_VERIFY(answered);
        QVERIFY(loadRunPodState("RunPod", statePath()).lastActivity > before);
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
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 0);

        pod->touch(); // 9 minutes in: a job
        m_time = m_time.addSecs(9 * 60);
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 0);

        m_time = m_time.addSecs(2 * 60);
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString("idle"));
        const QList<HttpRequest> actions = m_fake.server.requestsTo("POST", "/v2/pods/pod123/action");
        QCOMPARE(actions.size(), 1);
        QCOMPARE(QJsonDocument::fromJson(actions.first().body).object().value("action").toString(), QString("terminate"));
        const QJsonObject status = pod->status();
        QCOMPARE(status.value("state").toString(), QString("stopped"));
        QCOMPARE(status.value("end_reason").toString(), QString("idle"));
        QVERIFY(status.value("pod_id").toString().isEmpty());
        QVERIFY(RunPodSecrets(secretsPath()).podKey("pod123").isEmpty()); // the pod's key is forgotten with it
    }

    // The session budget ends the pod at the limit, whatever the idle time.
    void budgetEndsThePodAndTheCostIsKept() {
        auto pod = make(instance({{"budget_usd", 0.25}, {"idle_minutes", 600}}));
        QVERIFY(start(*pod).ok());
        m_time = m_time.addSecs(20 * 60); // $0.69 per hour: $0.23
        QString reason = "unset";
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QVERIFY(qAbs(pod->status().value("cost_usd").toDouble() - 0.23) < 0.001);
        m_time = m_time.addSecs(3 * 60); // $0.2645
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString("budget"));
        const QJsonObject status = pod->status();
        QCOMPARE(status.value("state").toString(), QString("stopped"));
        QCOMPARE(status.value("end_reason").toString(), QString("budget"));
        QVERIFY(qAbs(status.value("last_cost_usd").toDouble() - 0.2645) < 0.001);
        QCOMPARE(status.value("cost_usd").toDouble(), status.value("last_cost_usd").toDouble()); // it no longer grows
    }

    void terminateEndsThePodAndAnUnknownPodIsNoFailure() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        Result<QJsonObject> ended = run([&](RunPod::Done done) { pod->terminate(done); });
        QVERIFY(ended.ok());
        QCOMPARE(ended->value("state").toString(), QString("stopped"));
        QCOMPARE(ended->value("end_reason").toString(), QString("terminated"));
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        // Nothing left: no second call.
        ended = run([&](RunPod::Done done) { pod->terminate(done); });
        QVERIFY(ended.ok());
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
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
        QCOMPARE(again->status().value("pod_id").toString(), QString("pod123"));
        const Result<QJsonObject> started = start(*again);
        QVERIFY(started.ok());
        QCOMPARE(m_fake.posts("/v2/pods"), 0); // no new pod
        QCOMPARE(started->value("pod_id").toString(), QString("pod123"));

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
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
    }

    void theKeysAreNeverWrittenToProvidersJsonOrTheStateFile() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const QString podKey = RunPodSecrets(secretsPath()).podKey("pod123");
        QVERIFY(!podKey.isEmpty());
        // What the rest of Fugue loads carries the helper's address and key (so it is a paired helper) ...
        QList<ProviderInstance> loaded = resolveRunPodInstances({instance()}, statePath(), RunPodSecrets(secretsPath()));
        QCOMPARE(loaded.first().address, QString::fromUtf8(m_fake.server.origin() + "/proxy/pod123"));
        QCOMPARE(loaded.first().key, podKey);
        ProviderInstance real = loaded.first(); // at RunPod's own address (the test's is loopback, which is this machine)
        real.address = "https://pod123-8765.proxy.runpod.net";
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

    // No job ever starts a pod: describe and submit on an instance with no pod say to start it first, and call nothing.
    void aJobPlacedOnAStoppedPodFailsAndStartsNothing() {
        Result<std::shared_ptr<Provider>> made = createProvider(instance());
        QVERIFY(made.ok());
        const Result<Description> described = await<Description>([&](Reply<Description> reply) { made.value()->describe(reply); });
        QVERIFY(!described.ok());
        QVERIFY(described.errors().first().hint.contains("Start the RunPod pod first"));
        JobRequest request;
        request.capability = "image.generate";
        request.outputDir = m_dir.path();
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { made.value()->submit(request, reply); });
        QVERIFY(!job.ok());
        QVERIFY(job.errors().first().hint.contains("Start the RunPod pod first"));
        QVERIFY(m_fake.server.requests().isEmpty());
    }

    // A pod whose helper has no upload (an old image): a job over 70 MB of files fails before sending, and says the helper is too old
    // (RunPod's proxy takes about 100 MB). A newer helper's upload is test_remote_helper_upload's.
    void aJobOver90MbToAnOldPodsHelperFailsBeforeSending() {
        ProviderInstance up = instance();
        up.address = QString::fromLatin1(m_fake.server.origin() + "/proxy/pod123"); // its describe lists no "upload"
        up.key = "k";
        m_fake.proxyDownPolls = 0;
        Result<std::shared_ptr<Provider>> made = createProvider(up);
        QVERIFY(made.ok());
        QTemporaryFile big(m_dir.filePath("big-XXXXXX"));
        QVERIFY(big.open());
        QVERIFY(big.resize(91LL << 20));
        JobRequest request;
        request.capability = "image.edit";
        request.inputs = QJsonObject{{"image", QJsonObject{{"path", big.fileName()}}}};
        request.outputDir = m_dir.path();
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { made.value()->submit(request, reply); });
        QVERIFY(!job.ok());
        QVERIFY(job.errors().first().message.contains("70 MB"));
        QVERIFY(job.errors().first().message.contains("too old"));
        QVERIFY(m_fake.server.requestsTo("POST", "/proxy/pod123/fugue/v1/submit").isEmpty());
    }

    void aStartWithAnUnpricedGpuOrBadSettingsIsRefusedBeforeAnyPod() {
        Result<QJsonObject> started = start(*make(instance({{"gpus", "NVIDIA A100 80GB PCIe,NVIDIA Not In The Catalog"}})));
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("NVIDIA Not In The Catalog"));
        started = start(*make(instance({{"cloud", "COMMUNITY"}})));
        QVERIFY(!started.ok()); // a volume needs the secure cloud
        QVERIFY(started.errors().first().message.contains("SECURE"));
        started = start(*make(instance({{"datacenter", ""}})));
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("data center"));
        started = start(*make(instance({{"budget_usd", 0.05}})));
        QVERIFY(!started.ok()); // under six minutes of the dearest GPU
        QCOMPARE(m_fake.posts("/v2/pods"), 0);
    }

    // The question lists every GPU in order with its catalog price, the credit rule and the budget; Community says so.
    void theQuestionListsEveryGpuWithItsPrice() {
        auto pod = make(instance({{"budget_usd", 5}}));
        std::optional<Result<RunPodQuote>> got;
        pod->quote([&](const Result<RunPodQuote> &quote) { got = quote; });
        QTRY_VERIFY(got.has_value());
        QVERIFY(got->ok());
        const QString text = got->value().text;
        QVERIFY(text.indexOf("1. NVIDIA A100 80GB PCIe (80 GB), $1.64 per hour") >= 0);
        QVERIFY(text.indexOf("2. NVIDIA GeForce RTX 4090 (24 GB), $0.69 per hour") > text.indexOf("1. NVIDIA A100"));
        QVERIFY(text.contains("an hour of credit"));
        QVERIFY(text.contains("$5.00"));
        QVERIFY(!text.contains("Community hosts are third parties"));
        QCOMPARE(got->value().highest, 1.64);
        QVERIFY(hostOf(instance({{"cloud", "COMMUNITY"}, {"volume_id", ""}})).contains("Community"));
        QVERIFY(hostOf(instance()).contains("Cloudflare"));
        QVERIFY(consentFingerprint(instance({{"image", "ghcr.io/x/y@sha256:abc"}})) != consentFingerprint(instance()));
    }

    // A create whose answer never came (a 5xx) is looked for by its name before anything is said: found, it is used, once.
    void aCreateThatAnsweredWithAnErrorIsFoundByItsName() {
        m_fake.createStatus = 524;
        m_fake.createMakes = true;
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY2(started.ok(), qPrintable(started.errors().value(0).message));
        QCOMPARE(started->value("pod_id").toString(), QString("pod123"));
        QVERIFY(m_fake.posts("/v2/pods") <= 2); // (the fake closes the connection on the error, and Qt may send the same body once more: same name, one pod)
        QCOMPARE(m_fake.server.requestsTo("GET", "/v2/pods").size(), 2); // looked for by name and found, then the sweep at ready time
    }

    void aCreateThatNeverShowsIsSaidPlainlyAndLeavesNoRecord() {
        m_fake.createStatus = 500;
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("No pod named"));
        QVERIFY(loadRunPodState("RunPod", statePath()).recorded()); // the intent holds the instance until the sweep settles it
        QCOMPARE(pod->status().value("state").toString(), QString("stopped"));
    }

    void aPodIdThatIsNotAnIdIsNotUsed() {
        m_fake.idOverride = "../../x";
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("pod id"));
        QCOMPARE(pod->status().value("state").toString(), QString("stopped"));
    }

    void aFailedTerminateKeepsTheStateAndSaysSo() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        m_fake.actionStatus = 500;
        const Result<QJsonObject> ended = run([&](RunPod::Done done) { pod->stop(done); });
        QVERIFY(!ended.ok());
        QVERIFY(ended.errors().first().message.contains("NOT ended"));
        QCOMPARE(pod->status().value("state").toString(), QString("ready")); // still recorded, so it can be tried again
        // A 409 is not "ended": RunPod is asked, and says it still runs.
        m_fake.actionStatus = 409;
        QVERIFY(!run([&](RunPod::Done done) { pod->stop(done); }).ok());
        QCOMPARE(pod->status().value("state").toString(), QString("ready"));
        m_fake.podStatusOverride = "TERMINATED"; // ... and when it says it is gone, it is
        QVERIFY(run([&](RunPod::Done done) { pod->stop(done); }).ok());
        QCOMPARE(pod->status().value("state").toString(), QString("stopped"));
    }

    // A pod RunPod reports as ERROR still exists: it is ended, not forgotten.
    void anErrorPodIsTerminated() {
        m_fake.podStatusOverride = "ERROR";
        auto pod = make();
        QVERIFY(!start(*pod).ok());
        QCOMPARE(m_fake.actionCalls, 1);
        QCOMPARE(pod->status().value("state").toString(), QString("stopped"));
    }

    // A start nobody is waiting for any more (its process died) is ended by the idle check, like a ready pod.
    void aStaleStartingPodIsReaped() {
        auto pod = make();
        RunPodState stale;
        stale.state = "starting";
        stale.podId = "pod123";
        stale.pricePerHour = 0.69;
        stale.startedAt = m_time.addSecs(-30 * 60);
        stale.lastActivity = stale.startedAt;
        QDir().mkpath(QFileInfo(statePath()).path());
        QVERIFY(writeJsonFile(statePath(), QJsonObject{{"RunPod", stale.toJson()}}).isEmpty());
        QString reason;
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_VERIFY(!reason.isEmpty());
        QCOMPARE(m_fake.actionCalls, 1);
    }

    // A runpod.json that does not read is copied aside and never overwritten; nothing starts.
    void aCorruptStateFileIsKeptAndRefusesAStart() {
        QDir().mkpath(QFileInfo(statePath()).path());
        QFile bad(statePath());
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("{not json");
        bad.close();
        auto pod = make();
        QVERIFY(pod->status().value("state_problem").toString().contains("does not read"));
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QCOMPARE(fileText(statePath()), QByteArray("{not json"));
        QVERIFY(QFileInfo::exists(statePath() + ".corrupt"));
        QCOMPARE(m_fake.posts("/v2/pods"), 0);
    }

    // A create sent over a connection that is cut before the answer is sent once, never again (Qt could not rewind the body): the server
    // sees one POST, and the start says so plainly.
    void aCreateCutBeforeTheAnswerIsSentOnlyOnce() {
        QTcpServer cutter;
        QVERIFY(cutter.listen(QHostAddress::LocalHost, 0));
        int posts = 0;
        connect(&cutter, &QTcpServer::newConnection, &cutter, [&] {
            while (QTcpSocket *socket = cutter.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [&posts, socket] {
                    if (socket->peek(5).startsWith("POST "))
                        ++posts;
                    socket->readAll();
                    socket->abort(); // closed before any answer
                });
            }
        });
        qputenv("FUGUE_RUNPOD_API", "http://127.0.0.1:" + QByteArray::number(cutter.serverPort()) + "/v2");
        // the catalog also goes there: give the quote by hand through a fake that answers it
        FakeHttpServer catalog;
        QVERIFY(catalog.listen());
        qputenv("FUGUE_RUNPOD_API", catalog.origin() + "/v2");
        catalog.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const HttpRequest &) {
            return HttpResponse{200, R"({"gpus":[{"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","memory":24,"secure":true,"price":{"secure":0.69}}]})"};
        });
        class Split : public RunPodHttp {
        public:
            RunPodHttp *inner;
            quint16 cutPort;
            void send(const QByteArray &m, const QUrl &u, const QByteArray &b, const QByteArray &k, Done d) override {
                QUrl to = u;
                if (m == "POST" && u.path() == "/v2/pods")
                    to.setPort(cutPort);
                inner->send(m, to, b, k, d);
            }
        } split;
        auto real = makeRunPodHttp();
        split.inner = real.get();
        split.cutPort = cutter.serverPort();
        RunPod::Options options;
        options.pollMs = 10;
        options.statePath = statePath();
        options.secretsPath = secretsPath();
        options.clock = [this] { return m_time; };
        RunPod pod(instance({{"gpus", "NVIDIA GeForce RTX 4090"}}), &split, options);
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QCOMPARE(posts, 1);
        QCOMPARE(pod.status().value("pending_cleanup").toBool(), true); // the intent is kept: a pod it may have made is looked for
        qputenv("FUGUE_RUNPOD_API", m_fake.server.origin() + "/v2");
    }

    // The intent is kept after an uncertain create; the next check lists pods by that name and ends them.
    void theSweepEndsAPodAnUncertainCreateLeft() {
        m_fake.createStatus = 500; // never shows by name in the three checks
        auto pod = make();
        QVERIFY(!start(*pod).ok());
        QVERIFY(pod->status().value("pending_cleanup").toBool());
        m_fake.createMakes = true; // ... and now it does
        m_fake.actionCalls = 0;
        QString reason = "unset";
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(m_fake.actionCalls, 1);
        QTRY_VERIFY(!pod->status().value("pending_cleanup").toBool());
    }

    // A start that died while creating no longer holds the instance: the sweep (or Clean up) frees it.
    void aCrashedCreatingStateIsCleanedUp() {
        RunPodState crashed;
        crashed.state = "creating";
        crashed.nonce = "abcdef123456";
        crashed.startedAt = m_time.addSecs(-10 * 60);
        QDir().mkpath(QFileInfo(statePath()).path());
        QVERIFY(writeJsonFile(statePath(), QJsonObject{{"RunPod", crashed.toJson()}}).isEmpty());
        auto pod = make();
        QVERIFY(loadRunPodState("RunPod", statePath()).recorded());
        const Result<QJsonObject> cleaned = run([&](RunPod::Done done) { pod->cleanUp(done); });
        QVERIFY(cleaned.ok());
        QVERIFY(!loadRunPodState("RunPod", statePath()).recorded());
    }

    void theYesIsForTheQuoteThatWasShown() {
        auto pod = make();
        RunPodQuote other;
        other.text = "another question";
        const Result<QJsonObject> started = run([&](RunPod::Done done) { pod->start(done, other); });
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("changed"));
        QCOMPARE(m_fake.posts("/v2/pods"), 0);
    }

    void anIdThatIsPlausibleButShortIsEndedByIdAndAFailureIsSaidTruthfully() {
        m_fake.idOverride = "ab12";
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("could NOT be ended"));
    }

    // The slug carries a hash of the whole name and ends at its first dash, so one entry's pod prefix never starts another's.
    void podPrefixesOfSimilarNamesDoNotNest() {
        const QStringList names{"RunPod", "RunPod 2", "runpod-2", "runpod", "Run Pod", "RunPod 22"};
        for (const QString &a : names)
            for (const QString &b : names)
                if (a != b)
                    QVERIFY2(!("fugue-helper-" + runPodSlug(a) + "-x").startsWith("fugue-helper-" + runPodSlug(b) + "-"), qPrintable(a + " / " + b));
    }

    void strayPodsAreListedAndEndedById() {
        auto pod = make();
        Result<QJsonObject> found = run([&](RunPod::Done done) { pod->strays(done); });
        QVERIFY(found.ok());
        QCOMPARE(found->value("pods").toArray().size(), 1); // neither the other renter-named pod nor "RunPod 2"'s is ours
        QCOMPARE(found->value("pods").toArray().at(0).toObject().value("id").toString(), QString("stray1abc"));
        const Result<QJsonObject> ended = run([&](RunPod::Done done) { pod->terminateId("stray1abc", done); });
        QVERIFY(ended.ok());
        QCOMPARE(m_fake.posts("/v2/pods/stray1abc/action"), 1);
        QVERIFY(!run([&](RunPod::Done done) { pod->terminateId("../x", done); }).ok());
    }

    void podListsAreFollowedAcrossPages() {
        m_fake.extraPages = 2; // three pages: strays on each
        auto pod = make();
        const Result<QJsonObject> found = run([&](RunPod::Done done) { pod->strays(done); });
        QVERIFY(found.ok());
        QCOMPARE(found->value("pods").toArray().size(), 3);
        QCOMPARE(m_fake.server.requestsTo("GET", "/v2/pods").size(), 1);
        QCOMPARE(m_fake.server.requestsTo("GET", "/v2/pods?cursor=c%2B2%2F%3D").size(), 1); // the cursor goes back verbatim, percent-encoded
    }

    void theSweepFindsAPodOnALaterPage() {
        m_fake.createStatus = 500;
        m_fake.extraPages = 1;
        auto pod = make();
        QVERIFY(!start(*pod).ok());
        QVERIFY(pod->status().value("pending_cleanup").toBool());
        m_fake.createMakes = true; // the pod is on the second page
        m_fake.actionCalls = 0;
        pod->reap([](const QString &) {});
        QTRY_COMPARE(m_fake.actionCalls, 1);
        QTRY_VERIFY(!pod->status().value("pending_cleanup").toBool());
    }

    void aListThatNeverEndsIsAnErrorNotAPartialList() {
        m_fake.endlessPages = true;
        auto pod = make();
        const Result<QJsonObject> found = run([&](RunPod::Done done) { pod->strays(done); });
        QVERIFY(!found.ok());
        QVERIFY(found.errors().first().message.contains("20 pages"));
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
        qputenv("FUGUE_RUNPOD_API", "http://127.0.0.2:9/v2"); // loopback, but only 127.0.0.1, ::1 and localhost count
        QCOMPARE(RunPod::apiBase(), QString("https://api.runpod.io/v2"));
        QCOMPARE(RunPod::apiBase(), QString("https://api.runpod.io/v2"));
        QCOMPARE(RunPod::proxyAddress("abc"), QString("https://abc-8765.proxy.runpod.net"));
        qputenv("FUGUE_RUNPOD_API", m_fake.server.origin() + "/v2");
        qputenv("FUGUE_RUNPOD_PROXY", m_fake.server.origin() + "/proxy");
    }
};

QTEST_GUILESS_MAIN(TestRunPod)
#include "test_runpod.moc"
