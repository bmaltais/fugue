// `fugue runpod status|gpus|start|stop` (spec 8.12, 13.6) as the real binary against a fake RunPod on loopback, over XDG folders of the
// test's own. The pod manager's rules are in tests/engine/test_runpod.cpp; here: the options, the JSON replies, the confirmation that
// a terminal gives and a pipe cannot, and that no pod is ever made without it.

#include <QCryptographicHash>
#include <QDir>
#include <QLockFile>
#include <QTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "../engine/fake_http.h"
#include "../test_paths.h"
#include "engine/json.h"
#include "engine/runpod.h"

using namespace fugue;
using namespace fugue::test;

namespace {
struct Outcome {
    int exitCode = -1;
    QByteArray out, err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QString firstCode() const { return json().value("errors").toArray().at(0).toObject().value("code").toString(); }
    QString firstMessage() const { return json().value("errors").toArray().at(0).toObject().value("message").toString(); }
    QString firstHint() const { return json().value("errors").toArray().at(0).toObject().value("hint").toString(); }
};
} // namespace

class TestCliRunPod : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    FakeHttpServer m_runpod;

    QString config() const { return m_dir.filePath("config/fugue"); }
    QString state() const { return m_dir.filePath("state/fugue"); }

    // The child runs while this process answers its requests, so the event loop must keep going: no waitForFinished.
    Outcome fugue(const QStringList &args) {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.insert("XDG_DATA_HOME", m_dir.filePath("data"));
        env.insert("XDG_STATE_HOME", m_dir.filePath("state"));
        env.insert("XDG_CACHE_HOME", m_dir.filePath("cache"));
        env.insert("XDG_CONFIG_HOME", m_dir.filePath("config"));
        env.insert("HOME", m_dir.filePath("home"));
        env.insert("FUGUE_RUNPOD_API", QString::fromUtf8(m_runpod.origin()) + "/v2");
        process.setProcessEnvironment(env);
        process.start(fugueBinary(), QStringList(args) << "--json");
        process.closeWriteChannel(); // no terminal: stdin is nothing
        Outcome outcome;
        if (!QTest::qWaitFor([&] { return process.state() == QProcess::NotRunning; }, 30000)) {
            process.kill();
            process.waitForFinished();
            return outcome;
        }
        outcome.exitCode = process.exitCode();
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

    void writeProviders(const QJsonObject &runpod) {
        QDir().mkpath(config());
        QVERIFY(writeJsonFile(config() + "/providers.json", QJsonObject{{"providers", QJsonArray{runpod}}}).isEmpty());
    }

    void writePod(const QDateTime &lastActivity, const QString &podId = QStringLiteral("pod123"), const QString &transport = {}) {
        RunPodState pod;
        pod.state = "ready";
        pod.transport = transport;
        pod.podId = podId;
        pod.gpuId = "NVIDIA GeForce RTX 4090";
        pod.gpuName = "RTX 4090";
        pod.pricePerHour = 0.5;
        pod.startedAt = QDateTime::currentDateTimeUtc().addSecs(-3600);
        pod.lastActivity = lastActivity;
        pod.idleMinutes = 10;
        QDir().mkpath(state());
        QVERIFY(writeJsonFile(state() + "/runpod.json", QJsonObject{{"RunPod", pod.toJson()}}).isEmpty());
    }

private slots:
    void initTestCase() {
        QVERIFY(m_runpod.listen());
        m_runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const HttpRequest &) {
            return HttpResponse{200, R"({"gpus":[{"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","memory":24,"secure":true,"price":{"secure":0.69},"availability":"HIGH"}]})"};
        });
        m_runpod.on("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY", [](const HttpRequest &) {
            return HttpResponse{200, R"({"dataCenters":[
                {"id":"US-KS-2","name":"US Kansas 2","region":"NORTH_AMERICA","globalNetwork":true,"networkVolumeTypes":["STANDARD"],"compliance":[],
                 "gpuAvailability":[{"id":"NVIDIA GeForce RTX 4090","name":"RTX 4090","availability":"MEDIUM"}]},
                {"id":"EU-RO-1","name":"EU Romania 1","region":"EUROPE","globalNetwork":false,"networkVolumeTypes":[],"compliance":["GDPR"],"gpuAvailability":[]}]})"};
        });
        m_runpod.on("GET", "/v2/pods/pod123", [](const HttpRequest &) { return HttpResponse{200, R"({"id":"pod123","status":"RUNNING"})"}; });
        m_runpod.on("POST", "/v2/pods/pod123/action", [](const HttpRequest &) { return HttpResponse{204, {}}; });
    }

    void init() {
        m_runpod.clearRequests();
        QDir(m_dir.filePath("state")).removeRecursively();
        QDir(m_dir.filePath("config")).removeRecursively();
        QDir().mkpath(config());
        QVERIFY(RunPodSecrets(config() + "/runpod-secrets.json").setApiKey("rpa_CLITESTKEY").isEmpty());
        writeProviders(QJsonObject{{"name", "RunPod"}, {"type", "runpod"}, {"gpus", "NVIDIA GeForce RTX 4090"}});
    }

    void noRunPodInstanceIsAUsageError() {
        QFile::remove(config() + "/providers.json");
        writeProviders(QJsonObject{{"name", "Other"}, {"type", "omarchy"}});
        const Outcome outcome = fugue({"runpod", "status"});
        QCOMPARE(outcome.exitCode, 1);
        QCOMPARE(outcome.firstCode(), QString("usage"));
        QVERIFY(m_runpod.requests().isEmpty());
    }

    void startNeedsAPersonAndSpendsNothingWithout() {
        const Outcome outcome = fugue({"runpod", "start"});
        QCOMPARE(outcome.exitCode, 1);
        QCOMPARE(outcome.firstCode(), QString("needs_confirmation"));
        // The price and the rule are in the refusal, so the person who runs it in a terminal has read them.
        QVERIFY(outcome.firstHint().contains("$0.69"));
        QVERIFY(outcome.firstHint().contains("per second"));
        QVERIFY(outcome.firstHint().contains("1. NVIDIA GeForce RTX 4090"));
        QVERIFY(outcome.firstHint().contains("an hour of credit"));
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods").isEmpty());
    }

    void startDoesNotReportAPodRunPodNoLongerHas() {
        writePod(QDateTime::currentDateTimeUtc(), "gone404"); // recorded as ready; RunPod answers 404 (its watchdog ended it)
        const Outcome outcome = fugue({"runpod", "start"});
        QCOMPARE(outcome.firstCode(), QString("needs_confirmation")); // a new start is asked for, not "ready"
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods").isEmpty());
    }

    // `start` on a ready pod rents nothing and succeeds whatever happens to the ONNX CUDA add-on: an older Fugue's pod (no ssh) says it
    // gets none; a pod whose key is gone is a warning, not a failed command (#997).
    void startOnAReadyPodSucceedsWhenTheAddonCannotBePutOn() {
        writePod(QDateTime::currentDateTimeUtc());
        Outcome outcome = fugue({"runpod", "start"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("state").toString(), QString("ready"));
        QVERIFY2(outcome.err.contains("started by an older Fugue"), outcome.err.constData());
        QVERIFY(!outcome.err.contains("has no ready pod"));
        writePod(QDateTime::currentDateTimeUtc(), "pod123", "ssh");
        outcome = fugue({"runpod", "start"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("state").toString(), QString("ready"));
        QVERIFY2(outcome.err.contains("WARNING: Fugue has no ssh key for pod pod123"), outcome.err.constData());
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods").isEmpty());
    }

    // `start` on a ready pod whose add-on another Fugue (the window) installs now: it says so and waits for that install, then says what it
    // recorded, instead of leaving at once with the old "failed" record (#997).
    void startWaitsForAnAddonAnotherFugueInstalls() {
        writePod(QDateTime::currentDateTimeUtc(), "pod123", "ssh");
        {
            const QJsonObject all = readJsonObject(state() + "/runpod.json").value();
            QJsonObject pod = all.value("RunPod").toObject();
            pod.insert("addon", "failed");
            pod.insert("addon_note", "curl: (22) The requested URL returned error: 403");
            QVERIFY(writeJsonFile(state() + "/runpod.json", QJsonObject{{"RunPod", pod}}).isEmpty());
        }
        // The other Fugue's install lock (PairHostLock "runpod-addon-pod123" in the child's state folder), let go of after 2 s with its record.
        const QString locks = state() + "/pair-locks";
        QDir().mkpath(locks);
        const QString name = QString::fromLatin1(QCryptographicHash::hash("runpod-addon-pod123", QCryptographicHash::Sha256).toHex().left(16));
        QLockFile other(locks + "/" + name + ".lock");
        other.setStaleLockTime(0);
        QVERIFY(other.tryLock(0));
        QTimer::singleShot(2000, this, [&] {
            QJsonObject all = readJsonObject(state() + "/runpod.json").value();
            QJsonObject pod = all.value("RunPod").toObject();
            pod.insert("addon", "installed");
            pod.insert("addon_note", "");
            QVERIFY(writeJsonFile(state() + "/runpod.json", QJsonObject{{"RunPod", pod}}).isEmpty());
            other.unlock();
        });
        const Outcome outcome = fugue({"runpod", "start"});
        QCOMPARE(outcome.exitCode, 0);
        QVERIFY2(outcome.err.contains("Another Fugue on this computer is installing the ONNX CUDA add-on on this pod; waiting for it."), outcome.err.constData());
        QVERIFY2(outcome.err.contains("The ONNX CUDA add-on is installed"), outcome.err.constData());
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods").isEmpty());
    }

    // The pod whose add-on it waits for is stopped (or replaced) by another Fugue meanwhile: the wait ends at once and says so, instead of
    // waiting on a pod that is gone or saying nothing.
    void startStopsWaitingWhenAnotherFugueReplacesThePod() {
        writePod(QDateTime::currentDateTimeUtc(), "pod123", "ssh");
        {
            const QJsonObject all = readJsonObject(state() + "/runpod.json").value();
            QJsonObject pod = all.value("RunPod").toObject();
            pod.insert("addon", "failed");
            pod.insert("addon_note", "curl: (22) The requested URL returned error: 403");
            QVERIFY(writeJsonFile(state() + "/runpod.json", QJsonObject{{"RunPod", pod}}).isEmpty());
        }
        const QString locks = state() + "/pair-locks";
        QDir().mkpath(locks);
        const QString name = QString::fromLatin1(QCryptographicHash::hash("runpod-addon-pod123", QCryptographicHash::Sha256).toHex().left(16));
        QLockFile other(locks + "/" + name + ".lock");
        other.setStaleLockTime(0);
        QVERIFY(other.tryLock(0));
        QTimer::singleShot(1000, this, [&] { // the other Fugue stops pod123 and starts pod456; pod123's install lock stays held (it is ending)
            QJsonObject all = readJsonObject(state() + "/runpod.json").value();
            QJsonObject pod = all.value("RunPod").toObject();
            pod.insert("pod_id", "pod456");
            pod.remove("addon");
            pod.remove("addon_note");
            QVERIFY(writeJsonFile(state() + "/runpod.json", QJsonObject{{"RunPod", pod}}).isEmpty());
        });
        const Outcome outcome = fugue({"runpod", "start"});
        other.unlock();
        QCOMPARE(outcome.exitCode, 0);
        QVERIFY2(outcome.err.contains("waiting for it."), outcome.err.constData());
        QVERIFY2(outcome.err.contains("Pod pod123 was stopped or replaced by another Fugue"), outcome.err.constData());
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods").isEmpty());
    }

    void gpusListsTheCatalog() {
        const Outcome outcome = fugue({"runpod", "gpus"});
        QCOMPARE(outcome.exitCode, 0);
        const QJsonObject gpu = outcome.data().value("gpus").toArray().at(0).toObject();
        QCOMPARE(gpu.value("id").toString(), QString("NVIDIA GeForce RTX 4090"));
        QCOMPARE(gpu.value("memory_gb").toInt(), 24);
        QCOMPARE(gpu.value("price_per_hour").toDouble(), 0.69);
    }

    // `datacenters` lists the valid ids with region, volume support and the stock of the provider's GPUs; `gpus` shows the chosen data center's stock.
    void datacentersListTheValidIdsWithStock() {
        const Outcome outcome = fugue({"runpod", "datacenters"});
        QCOMPARE(outcome.exitCode, 0);
        const QJsonArray list = outcome.data().value("datacenters").toArray();
        QCOMPARE(list.size(), 2);
        QCOMPARE(list.at(1).toObject().value("id").toString(), QString("US-KS-2")); // by id
        QCOMPARE(list.at(1).toObject().value("region").toString(), QString("NORTH_AMERICA"));
        QCOMPARE(list.at(1).toObject().value("network_volume_types").toArray().size(), 1);
        QCOMPARE(list.at(1).toObject().value("stock").toObject().value("NVIDIA GeForce RTX 4090").toString(), QString("MEDIUM"));
        QCOMPARE(list.at(0).toObject().value("stock").toObject().value("NVIDIA GeForce RTX 4090").toString(), QString("NONE")); // not offered there
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods").isEmpty());
        QVERIFY(m_runpod.requests().last().path.startsWith("/v2/catalog/datacenters")); // v2, nothing else asked
        writeProviders(QJsonObject{{"name", "RunPod"}, {"type", "runpod"}, {"gpus", "NVIDIA GeForce RTX 4090"}, {"datacenter", "EU-RO-1"}});
        const Outcome gpus = fugue({"runpod", "gpus"});
        QCOMPARE(gpus.exitCode, 0);
        QCOMPARE(gpus.data().value("datacenter").toString(), QString("EU-RO-1"));
        QCOMPARE(gpus.data().value("gpus").toArray().at(0).toObject().value("availability").toString(), QString("NONE")); // the global one said HIGH
    }

    // The data center list failing does not fail `gpus`: the global stock, with a note; the marker ignores case like `selected`.
    void gpusFallsBackToTheGlobalStockWhenTheDataCentersFail() {
        writeProviders(QJsonObject{{"name", "RunPod"}, {"type", "runpod"}, {"gpus", "NVIDIA GeForce RTX 4090"}, {"datacenter", "us-ks-2"}});
        const Outcome marked = fugue({"runpod", "datacenters"});
        QCOMPARE(marked.exitCode, 0);
        QVERIFY(marked.data().value("datacenters").toArray().at(1).toObject().value("selected").toBool());
        m_runpod.on("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY", [](const HttpRequest &) { return HttpResponse{503, R"({"detail":"later"})"}; });
        const Outcome outcome = fugue({"runpod", "gpus"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("gpus").toArray().at(0).toObject().value("availability").toString(), QString("HIGH"));
    }

    void statusSaysWhatIsRunningAndCostsSoFar() {
        writePod(QDateTime::currentDateTimeUtc().addSecs(-60));
        const Outcome outcome = fugue({"runpod", "status"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("state").toString(), QString("ready"));
        QCOMPARE(outcome.data().value("pod_id").toString(), QString("pod123"));
        QVERIFY(qAbs(outcome.data().value("cost_usd").toDouble() - 0.5) < 0.02); // an hour at $0.5
        QVERIFY(m_runpod.requestsTo("POST", "/v2/pods/pod123/action").isEmpty());   // not idle: left running
    }

    // Whoever looks keeps the rules: an idle pod is ended by `status`.
    void statusEndsAPodThatHasBeenIdleTooLong() {
        writePod(QDateTime::currentDateTimeUtc().addSecs(-30 * 60));
        const Outcome outcome = fugue({"runpod", "status"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("state").toString(), QString("stopped"));
        QCOMPARE(outcome.data().value("end_reason").toString(), QString("idle"));
        QCOMPARE(m_runpod.requestsTo("POST", "/v2/pods/pod123/action").size(), 1);
    }

    void stopEndsThePodWithoutAskingAndTerminateToo() {
        writePod(QDateTime::currentDateTimeUtc());
        Outcome outcome = fugue({"runpod", "stop"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("end_reason").toString(), QString("stopped"));
        writePod(QDateTime::currentDateTimeUtc());
        outcome = fugue({"runpod", "terminate"});
        QCOMPARE(outcome.exitCode, 0);
        QCOMPARE(outcome.data().value("end_reason").toString(), QString("terminated"));
    }
};

QTEST_GUILESS_MAIN(TestCliRunPod)
#include "test_cli_runpod.moc"
