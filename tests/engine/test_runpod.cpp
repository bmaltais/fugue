// The RunPod pod manager and provider (spec 8.12, epic #735) against a fake RunPod on a loopback server. No network: FUGUE_RUNPOD_API
// points at the server (honoured at loopback hosts only), no real key is used, and ssh to the pod is a fake shell (or fake_ssh.sh).

#include <QDir>
#include <QEventLoop>
#include <QTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCryptographicHash>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimeZone>
#include <QtTest>

#include <atomic>
#include <csignal>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

#include "engine/helper_update.h"
#include "engine/json.h"
#include "engine/pairing.h"
#include "engine/paths.h"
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
    int noDirectPolls = 1;   // ... then RUNNING without ssh.direct this many times
    int pollsSeen = 0;
    bool podGone = false;    // GET /pods/pod123 says 404
    bool neverDirect = false; // RUNNING, and ssh.direct stays null (Community hosts)
    QString sshHost = "10.0.0.9";
    double price = 9.99;     // what the pod object says: never used, the catalog's price is
    int createStatus = 0;    // when set, the create answers this (and still makes the pod when `createMakes`)
    bool createMakes = false;
    QString lastName;
    QString idOverride;
    int actionStatus = 204;
    int actionCalls = 0;
    std::function<void()> onAction; // called when the pod's action is asked (the state file at that moment can be looked at)
    QString podStatusOverride;
    int extraPages = 0;      // the list is cursor-paginated: this many more pages follow the first (each with a pod that is a stray)
    bool endlessPages = false; // every page says there is another
    bool dcNoArray = false;  // ... and EU-RO-1 comes without a gpuAvailability array
    QString defaultDc = "US-KS-2"; // the data center a create with no dataCenterIds lands in
    QStringList noDirectDcs;       // a pod made in one of these never gets ssh.direct
    QString podDc;                 // the data center of the pod made last
    bool dcCatalog = false;  // GET /v2/catalog/datacenters answers the three data centers below (else 404)

    bool start() {
        if (!server.listen())
            return false;
        server.on("POST", "/v2/pods", [this](const HttpRequest &request) {
            const QJsonObject body = QJsonDocument::fromJson(request.body).object();
            const QString gpu = body.value("gpu").toObject().value("id").toString();
            if (!inStock.contains(gpu))
                return HttpResponse{400, R"({"title":"Bad Request","detail":"no capacity for this GPU"})", "application/problem+json"};
            pollsSeen = 0;
            podGone = false;
            podDc = body.contains("dataCenterIds") ? body.value("dataCenterIds").toArray().at(0).toString() : defaultDc;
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
            QJsonObject pod{{"id", "pod123"}, {"status", !podStatusOverride.isEmpty() ? podStatusOverride : running ? "RUNNING" : "STARTING"}};
            pod["dataCenterId"] = podDc;
            const bool direct = !neverDirect && !noDirectDcs.contains(podDc) && pollsSeen > startingPolls + noDirectPolls;
            pod["ssh"] = QJsonObject{{"direct", direct ? QJsonValue(QJsonObject{{"host", sshHost}, {"port", 2222}, {"username", "root"}}) : QJsonValue(QJsonValue::Null)}};
            return HttpResponse{200, QJsonDocument(pod).toJson()};
        });
        server.on("POST", "/v2/pods/pod123/action", [this](const HttpRequest &) { ++actionCalls; if (onAction) onAction(); return HttpResponse{actionStatus, {}}; });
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

// What the pod's ssh says to the bootstrap: the lines the script prints, or ssh itself failing (255).
struct FakeBootstrap {
    int calls = 0;
    int refusals = 0;       // the first this many connects fail with 255
    bool alwaysRefuse = false;
    QString watch = "ok";
    QString helper = "none";
    QStringList scripts;
    qsizetype payloadSize = 0;
    QList<SshHost> hosts;   // the target of each shell asked for
    QStringList addonCommands; // the optional steps (ONNX CUDA add-on) it was asked to run, in the order
    bool addonFail = false;
    std::function<void()> onAddon; // called on the install's worker while the add-on step runs
};
class FakeShell : public RemoteShell {
public:
    explicit FakeShell(FakeBootstrap *state) : m_state(state) {}
    RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) override {
        if (command.startsWith("ADDON")) { // the deferred ONNX CUDA add-on step
            m_state->addonCommands << command;
            m_state->scripts << command;
            if (m_state->onAddon)
                m_state->onAddon();
            if (m_state->addonFail)
                return {7, {}, "not enough free space: needs about 6 GB, /x has 1 GB"};
            return {0, {}, {}};
        }
        if (command.startsWith("touch ")) { // the ready marker after the install: not a bootstrap
            m_state->scripts << command;
            return {0, {}, {}};
        }
        ++m_state->calls;
        m_state->scripts << command;
        m_state->payloadSize = stdinBytes.size();
        if (m_state->alwaysRefuse || m_state->calls <= m_state->refusals)
            return {255, {}, "ssh: connect to host 10.0.0.9 port 2222: Connection refused"};
        line("fugue-pod: watch=" + m_state->watch);
        line("fugue-pod: helper=" + m_state->helper);
        return {0, {}, {}};
    }

private:
    FakeBootstrap *m_state;
};

// The install the manager asks for (podInstallOptions) and how it goes.
struct FakeInstall {
    int calls = 0;
    bool fail = false;
    QString podId;
    PairOptions options;
    QList<PairStep> deferred; // handed back by a good install, as runPodInstall does for the add-on
    int planCalls = 0;        // the add-on's own look at a ready pod (planPodAddon)
    PairOutcome planned;      // what that look finds
};

// The starting pod's log: every 20 ms it asks `script` for RunPod's system line at that many ms since the stream opened (empty: none).
class ScriptedPodLog : public RunPodSseTransport {
public:
    explicit ScriptedPodLog(std::function<QByteArray(qint64)> script) : m_script(std::move(script)) {}
    void open(const QUrl &, const QByteArray &, const QByteArray &, Callbacks callbacks) override {
        m_calls = std::move(callbacks);
        m_calls.head(200, {}); // event ids sort as text (RunPodLog drops a repeat): the counter is zero-padded
        m_clock.start();
        QObject::connect(&m_timer, &QTimer::timeout, [this] {
            const QByteArray line = m_script ? m_script(m_clock.elapsed()) : QByteArray();
            if (!line.isEmpty())
                m_calls.data("id: 1/" + QByteArray::number(++m_count).rightJustified(6, '0') + "\ndata: {\"ts\":\"2026-12-07T20:40:00Z\",\"source\":\"system\",\"line\":\"" + line + "\"}\n\n");
        });
        m_timer.start(20);
    }
    void cancel() override { m_timer.stop(); }

private:
    std::function<QByteArray(qint64)> m_script;
    Callbacks m_calls;
    QTimer m_timer;
    QElapsedTimer m_clock;
    int m_count = 0;
};

} // namespace

class TestRunPod : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    FakeRunPod m_fake;
    FakeBootstrap m_boot;
    FakeInstall m_install;
    bool m_helperExists = true;
    QDateTime m_time;
    std::function<QByteArray(qint64)> m_podLog; // what the starting pod's log says (ScriptedPodLog); none: nothing
    QString keysRoot() const { return runPodKeysRoot(); }
    QString statePath() const { return runPodStatePath(); }               // in the test's own state and config folders (initTestCase)
    QString secretsPath() const { return RunPodSecrets::defaultPath(); }

    // The manager's options with fakes for what needs a real pod: ssh is a FakeShell, the install a FakeInstall, the helper source a stand-in.
    RunPod::Options options() {
        RunPod::Options options;
        options.pollMs = 10;
        options.readyTimeoutMs = 3000;
        options.sshDirectTimeoutMs = 3000;
        options.bootstrapTimeoutMs = 3000;
        options.bootstrapRetryMs = 10;
        options.statePath = statePath();
        options.secretsPath = secretsPath();
        options.addonLockWaitMs = 0; // a held lock is the test's own: no waiting for it
        options.logTransport = [this] { return std::make_unique<ScriptedPodLog>(m_podLog); };
        options.clock = [this] { return m_time; };
        options.helperSource = [this]() -> Result<SignedRelease> {
            if (!m_helperExists)
                return Result<SignedRelease>(makeError(QStringLiteral("download_failed"), QStringLiteral("no helper-main")));
            SignedRelease release;
            release.base = "file:///nowhere";
            release.label = "release vtest";
            return Result<SignedRelease>(release);
        };
        options.shell = [this](const SshHost &host, std::function<bool()>) -> std::unique_ptr<RemoteShell> {
            m_boot.hosts << host;
            return std::make_unique<FakeShell>(&m_boot);
        };
        options.install = [this](const QString &podId, const PairOptions &pair, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &describe,
                                 PairCallbacks callbacks) {
            ++m_install.calls;
            m_install.podId = podId;
            m_install.options = pair;
            PairOutcome outcome;
            PairStep step;
            step.title = "Download the helper";
            callbacks.stepStarted(0, step);
            if (m_install.fail) {
                outcome.errors << makeError(QStringLiteral("setup_failed"), QStringLiteral("The helper does not run on the pod."), QStringLiteral("See its log."));
                return outcome;
            }
            outcome.ok = describe(ProviderInstance()).ok();
            if (outcome.ok)
                outcome.deferred = m_install.deferred;
            return outcome;
        };
        options.describe = [](const SshHost &) {
            Description described;
            described.helperVersion = "9.9.9";
            described.engineFork = thisFugueEnginePins().fork; // this Fugue's build: its add-on is the pod's
            described.engineGgml = thisFugueEnginePins().ggml;
            return Result<Description>(described);
        };
        options.addonPlan = [this](const PairOptions &, RemoteShell &) {
            ++m_install.planCalls;
            return m_install.planned;
        };
        return options;
    }
    std::unique_ptr<RunPod> make(const ProviderInstance &provider = instance()) { return std::make_unique<RunPod>(provider, nullptr, options()); }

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

    // A PairHostLock's file (its path, QLockFile's format) as process `pid` would leave it, written `ageSecs` ago.
    static QString lockPath(const QString &host) {
        return stateDir() + "/pair-locks/" + QString::fromLatin1(QCryptographicHash::hash(host.toUtf8(), QCryptographicHash::Sha256).toHex().left(16)) + ".lock";
    }
    static bool writeLock(const QString &host, qint64 pid, int ageSecs = 0) {
        QDir().mkpath(stateDir() + "/pair-locks");
        QFile file(lockPath(host));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        file.write(QByteArray::number(pid) + "\n" + QCoreApplication::applicationName().toUtf8() + "\n" + QSysInfo::machineHostName().toUtf8() + "\n");
        return file.setFileTime(QDateTime::currentDateTime().addSecs(-ageSecs), QFileDevice::FileModificationTime);
    }
    // A live process that is not this one (a child that waits to be ended); endChild() ends it.
    static pid_t liveChild() {
        const pid_t child = fork();
        if (child == 0) {
            pause();
            _exit(0);
        }
        return child;
    }
    static void endChild(pid_t child) {
        kill(child, SIGKILL);
        waitpid(child, nullptr, 0);
    }

    // Another process's write to the instance's record: `fields` put over it.
    void setRecord(const QJsonObject &fields) {
        QFile file(statePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QJsonObject all = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        QJsonObject record = all.value("RunPod").toObject();
        for (auto it = fields.begin(); it != fields.end(); ++it)
            record.insert(it.key(), it.value());
        all.insert("RunPod", record);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(QJsonDocument(all).toJson());
    }

    QByteArray fileText(const QString &path) const {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

private slots:
    // Fugue's pod image at a fixed tag pinned by its digest, never latest, and not read as the old helper image; a person's image wins.
    void theDefaultImageIsFuguesPodImageAtAFixedTagAndDigest() {
        QVERIFY(RunPodSettings::defaultImage().startsWith("ghcr.io/bmaltais/fugue-pod:1@sha256:"));
        QCOMPARE(RunPodSettings::defaultImage().section("@sha256:", 1).size(), 64);
        QCOMPARE(RunPodSettings::fromInstance(instance({{"image", RunPodSettings::defaultImage()}})).image, RunPodSettings::defaultImage());
        QCOMPARE(RunPodSettings::fromInstance(instance()).image, RunPodSettings::defaultImage());
        QCOMPARE(RunPodSettings::fromInstance(instance({{"image", "me/mine:1"}})).image, QString("me/mine:1"));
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
        // ssh and ssh-keygen: fake ones (the key pair is a fixed text), so no real key is made and nothing touches ~/.ssh.
        qputenv("FUGUE_SSH", QFINDTESTDATA("fake_ssh.sh").toUtf8());
        const QString keygen = m_dir.filePath("fake-ssh-keygen.sh");
        QFile script(keygen);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\nwhile [ $# -gt 0 ]; do [ \"$1\" = -f ] && f=$2; shift; done\n"
                     "printf 'PRIVATE\\n' >\"$f\" && printf 'ssh-ed25519 AAAAFAKEPUBLICKEY fugue-pod\\n' >\"$f.pub\"\n");
        script.close();
        QVERIFY(QFile::setPermissions(keygen, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("FUGUE_SSH_KEYGEN", keygen.toUtf8());
    }

    void init() {
        QFile::remove(statePath());
        QFile::remove(secretsPath());
        QDir(keysRoot()).removeRecursively();
        m_boot = FakeBootstrap();
        m_install = FakeInstall();
        m_helperExists = true;
        m_podLog = nullptr;
        m_fake.server.clearRequests();
        m_fake.inStock = {"NVIDIA GeForce RTX 4090"};
        m_fake.startingPolls = m_fake.noDirectPolls = 1;
        m_fake.neverDirect = m_fake.podGone = false;
        m_fake.price = 9.99;
        m_fake.createStatus = m_fake.actionCalls = 0;
        m_fake.createMakes = false;
        m_fake.dcCatalog = false;
        m_fake.noDirectDcs.clear();
        m_fake.defaultDc = "US-KS-2";
        m_fake.dcNoArray = false;
        m_fake.idOverride.clear();
        m_fake.actionStatus = 204;
        m_fake.podStatusOverride.clear();
        m_fake.onAction = nullptr;
        QFile::remove(statePath() + ".corrupt");
        m_time = QDateTime(QDate(2026, 11, 28), QTime(10, 0), QTimeZone::UTC);
        QVERIFY(RunPodSecrets(secretsPath()).setApiKey(QString::fromLatin1(kApiKey)).isEmpty());
    }

    // The first GPU is out of stock: the next is tried. The pod gets RunPod's base image, only the ssh port, the per-pod public key and the volume;
    // the manager waits for RUNNING and ssh.direct, bootstraps the pod over ssh, installs the helper and keeps how the pod is reached.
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
        QCOMPARE(started->value("ssh").toString(), QString("ssh://root@10.0.0.9:2222"));

        const QList<HttpRequest> creates = m_fake.server.requestsTo("POST", "/v2/pods");
        QCOMPARE(creates.size(), 2); // the A100, refused, then the 4090
        const QJsonObject first = QJsonDocument::fromJson(creates.at(0).body).object();
        QCOMPARE(first.value("gpu").toObject().value("id").toString(), QString("NVIDIA A100 80GB PCIe"));
        const QJsonObject body = QJsonDocument::fromJson(creates.at(1).body).object();
        QCOMPARE(body.value("gpu").toObject().value("id").toString(), QString("NVIDIA GeForce RTX 4090"));
        QCOMPARE(body.value("cloud").toString(), QString("SECURE"));
        QCOMPARE(body.value("ports").toArray(), QJsonArray{"22/tcp"}); // only sshd listens on the network
        QCOMPARE(body.value("disk").toInt(), 40);
        QCOMPARE(body.value("dataCenterIds").toArray().at(0).toString(), QString("EU-RO-1"));
        const QJsonObject mount = body.value("mounts").toObject().value("network").toArray().at(0).toObject();
        QCOMPARE(mount.value("volumeId").toString(), QString("vol1"));
        QCOMPARE(mount.value("path").toString(), QString("/workspace"));
        QCOMPARE(body.value("env").toObject(), (QJsonObject{{"PUBLIC_KEY", "ssh-ed25519 AAAAFAKEPUBLICKEY fugue-pod"}})); // no helper key, no port
        QCOMPARE(body.value("gpu").toObject().value("minCudaVersion").toString(), QString("13.0"));
        QCOMPARE(body.value("image").toString(), RunPodSettings::defaultImage());
        QVERIFY(body.value("name").toString().startsWith("fugue-helper-" + runPodSlug("RunPod") + "-")); // named after the instance and the nonce
        QCOMPARE(body.value("name").toString().size(), QString("fugue-helper-" + runPodSlug("RunPod") + "-").size() + 12);
        QVERIFY(loadRunPodState("RunPod", statePath()).nonce.isEmpty()); // settled: the sweep at ready time found no extra pod
        QCOMPARE(creates.at(1).headers.value("authorization"), "Bearer " + kApiKey);

        // The key pair is the pod's own: folder 0700 and key 0600, renamed from the nonce to the pod id.
        QVERIFY(QFileInfo::exists(keysRoot() + "/pod123/id_ed25519"));
        QCOMPARE(QFileInfo(keysRoot() + "/pod123").permissions() & 0x0077, QFileDevice::Permissions());
        QCOMPARE(QFileInfo(keysRoot() + "/pod123/id_ed25519").permissions() & 0x0077, QFileDevice::Permissions());
        QCOMPARE(QDir(keysRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot), QStringList{"pod123"});

        // The bootstrap went to the pod's ssh address with the pod's key, accepting its host key (the first connect); the helper install after it with the
        // key required. The install is pairing's release plan for a pod (a volume: the helper on it).
        QCOMPARE(m_boot.hosts.size(), 2);
        const SshHost &boot = m_boot.hosts.at(0);
        QCOMPARE(boot.destination, QString("root@10.0.0.9"));
        QCOMPARE(boot.port, 2222);
        QCOMPARE(boot.identityFile, keysRoot() + "/pod123/id_ed25519");
        QCOMPARE(boot.knownHostsFile, keysRoot() + "/pod123/known_hosts");
        QCOMPARE(boot.hostKeyAlias, QString("fugue-pod-pod123"));
        QVERIFY(boot.noUserConfig);
        QVERIFY(!boot.strictHostKey);
        QVERIFY(m_boot.hosts.at(1).strictHostKey);
        QCOMPARE(m_boot.calls, 1);
        QVERIFY(m_boot.scripts.first().contains("--idle-s 600 --deadline "));
        QVERIFY(m_boot.scripts.first().contains(" --grace-s 60 ")); // no session exists while the helper installs: the idle clock waits (finding 5)
        QVERIFY(m_boot.payloadSize > 100); // the watchdog
        QCOMPARE(m_install.calls, 1);
        QCOMPARE(m_install.podId, QString("pod123"));
        QCOMPARE(m_install.options.libDir, QString("/workspace/fugue/lib"));
        QVERIFY(m_install.options.ssh);
        QVERIFY(progress.contains("The pod runs; ssh at 10.0.0.9:2222."));
        QVERIFY(progress.contains("Installing Fugue's helper on the pod (about 630 MB, then the ONNX CUDA add-on, about 0.7 GB)..."));
        QVERIFY(progress.contains("Download the helper"));
        QCOMPARE(progress.last(), QString("Helper 9.9.9 answers. Ready."));

        const RunPodState saved = loadRunPodState("RunPod", statePath());
        QCOMPARE(saved.transport, QString("ssh"));
        QCOMPARE(saved.sshHost, QString("10.0.0.9"));
        QCOMPARE(saved.sshPort, 2222);
        QCOMPARE(saved.sshUser, QString("root"));
        QCOMPARE(saved.layout, QString("volume"));
        QCOMPARE(saved.helperBuild, QString("9.9.9"));
        QCOMPARE(saved.watch, QString("ok"));
        QCOMPARE(runPodSshHostOf("RunPod", saved, keysRoot()).helper, QString("/workspace/fugue/lib/fugue-helper-cuda"));
    }

    // Without a volume the helper goes to the container disk and the layout says so.
    void aPodWithoutAVolumeKeepsTheHelperOnItsDisk() {
        auto pod = make(instance({{"volume_id", ""}, {"datacenter", ""}}));
        QVERIFY(start(*pod).ok());
        QCOMPARE(loadRunPodState("RunPod", statePath()).layout, QString("disk"));
        QVERIFY(m_install.options.libDir.isEmpty());
        QVERIFY(!QJsonDocument::fromJson(m_fake.server.requestsTo("POST", "/v2/pods").first().body).object().contains("mounts"));
    }

    // RUNNING with no public ssh port for sshDirectTimeoutMs: the pod is ended (a next GPU would be another paid pod) and the person is told why.
    void aPodWithNoPublicSshPortIsEnded() {
        m_fake.neverDirect = true;
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 100;
        RunPod pod(instance(), nullptr, o);
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("no public ssh port"));
        QVERIFY(started.errors().first().hint.contains("Secure cloud"));
        QCOMPARE(m_fake.posts("/v2/pods"), 2); // the first GPU has no stock; the second made the pod, and no third is tried
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        QCOMPARE(m_boot.calls, 0);
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
        QVERIFY(!QFileInfo::exists(keysRoot() + "/pod123"));
    }

    // The public ssh port depends on the data center: a pod without one is ended and the same GPU is asked for again in the data centers the catalog
    // lists for it, minus the bad one.
    void aPodWithNoPublicSshPortIsReplacedInAnotherDataCenter() {
        m_fake.dcCatalog = true;
        m_fake.noDirectDcs = {"US-KS-2"};
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 100;
        RunPod pod(instance({{"volume_id", ""}, {"datacenter", ""}}), nullptr, o);
        QStringList progress;
        connect(&pod, &RunPod::progress, this, [&](const QString &line) { progress << line; });
        const Result<QJsonObject> started = start(pod);
        QVERIFY2(started.ok(), qPrintable(started.errors().value(0).message));
        QCOMPARE(started->value("state").toString(), QString("ready"));
        const QList<HttpRequest> creates = m_fake.server.requestsTo("POST", "/v2/pods");
        QCOMPARE(creates.size(), 3); // the A100 refused, the 4090 in US-KS-2 (no ssh port), the 4090 again
        const QJsonObject first = QJsonDocument::fromJson(creates.at(1).body).object(), second = QJsonDocument::fromJson(creates.at(2).body).object();
        QVERIFY(!first.contains("dataCenterIds"));
        QCOMPARE(second.value("gpu").toObject().value("id").toString(), QString("NVIDIA GeForce RTX 4090"));
        QCOMPARE(second.value("dataCenterIds").toArray(), (QJsonArray{"AP-JP-1", "EU-RO-1"})); // listed for the GPU, without US-KS-2
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1); // the first pod was ended; the second is the ready one
        QVERIFY(!progress.filter("after the pod ran in US-KS-2; ending that pod and trying another data center.").isEmpty());
    }

    // A data center the person (or the volume) chose is the only one allowed: no retry elsewhere.
    void aChosenDataCenterIsNeverLeftForAPodWithoutASshPort() {
        m_fake.dcCatalog = true;
        m_fake.noDirectDcs = {"EU-RO-1"};
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 100;
        RunPod pod(instance(), nullptr, o); // datacenter EU-RO-1
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("no public ssh port"));
        QCOMPARE(m_fake.posts("/v2/pods"), 1);
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
    }

    // Only RunPod's own lines about the image count: Docker's pull steps and the container being made.
    void pullStagesAreReadFromSystemLines() {
        const auto stage = [](const QString &source, const QString &text) { return runPodPullStage(RunPodLogLine{QDateTime(), source, text}); };
        QCOMPARE(stage("system", "2.1.1-cuda1290-ubuntu2404 Pulling from runpod/base"), RunPodPullStage::Pull);
        QCOMPARE(stage("system", "50056620a99c Extracting"), RunPodPullStage::Pull);
        QCOMPARE(stage("system", "50056620a99c Pull complete"), RunPodPullStage::Pull);
        QCOMPARE(stage("system", "create container runpod/base:2.1.1-cuda1290-ubuntu2404"), RunPodPullStage::Container);
        QCOMPARE(stage("container", "Downloading model.gguf"), RunPodPullStage::None); // the pod's own program, not the image
        QCOMPARE(stage("system", "pod migrated"), RunPodPullStage::None);
    }

    // A fresh host pulls the image before the port can come: its pull lines keep the wait going well past sshDirectTimeoutMs.
    void anImageStillDownloadingKeepsThePortWaitGoing() {
        m_fake.neverDirect = true;
        m_podLog = [](qint64 ms) { return ms < 500 ? QByteArray("50056620a99c Downloading") : ms < 540 ? QByteArray("create container runpod/base") : QByteArray(); };
        QTimer::singleShot(600, this, [this] { m_fake.neverDirect = false; }); // the container runs and the port comes
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 150;
        RunPod pod(instance(), nullptr, o);
        QStringList progress;
        connect(&pod, &RunPod::progress, this, [&](const QString &line) { progress << line; });
        const Result<QJsonObject> started = start(pod);
        QVERIFY2(started.ok(), qPrintable(started.errors().value(0).message));
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 0); // never ended
        QVERIFY(!progress.filter("still downloading its image").isEmpty());
    }

    // Silence after the container started counts as before: no port by sshDirectTimeoutMs after it, and the pod is ended.
    void noPortAfterTheContainerStartedEndsThePod() {
        m_fake.neverDirect = true;
        m_podLog = [](qint64 ms) { return ms < 200 ? QByteArray("50056620a99c Extracting") : ms < 240 ? QByteArray("create container runpod/base") : QByteArray(); };
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 150;
        RunPod pod(instance(), nullptr, o);
        QStringList progress;
        connect(&pod, &RunPod::progress, this, [&](const QString &line) { progress << line; });
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("no public ssh port"));
        QVERIFY(!progress.filter("after the container started; ending the pod.").isEmpty());
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
    }

    // A pull that never ends still gives up at the ceiling, ends the pod and says the image was downloading.
    void anEndlessImagePullEndsAtTheCeiling() {
        m_fake.neverDirect = true;
        m_podLog = [](qint64) { return QByteArray("50056620a99c Downloading"); };
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 100;
        o.imagePullCeilingMs = 400;
        RunPod pod(instance(), nullptr, o);
        QElapsedTimer took;
        took.start();
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QVERIFY2(started.errors().first().message.contains("The image was still downloading"), qPrintable(started.errors().first().message));
        QVERIFY(took.elapsed() >= 400);
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
    }

    // At most three pods per start, and every one of them ended.
    void noMoreThanThreePodsAreMadeForOneStart() {
        m_fake.dcCatalog = true;
        m_fake.neverDirect = true; // every data center
        RunPod::Options o = options();
        o.sshDirectTimeoutMs = 100;
        RunPod pod(instance({{"volume_id", ""}, {"datacenter", ""}, {"gpus", "NVIDIA GeForce RTX 4090"}}), nullptr, o);
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("no public ssh port"));
        QCOMPARE(m_fake.posts("/v2/pods"), 3);
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 3); // each pod was ended
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
        QVERIFY(!QFileInfo::exists(keysRoot() + "/pod123"));
        QVERIFY(QDir(keysRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }

    // sshd may lag behind ssh.direct: a refused connect is tried again; one that never works ends the pod.
    void theBootstrapRetriesARefusedConnectAndEndsThePodWhenItNeverWorks() {
        m_boot.refusals = 2;
        QVERIFY(start(*make()).ok());
        QCOMPARE(m_boot.calls, 3);
        QCOMPARE(m_install.calls, 1);

        init();
        m_boot.alwaysRefuse = true;
        RunPod::Options o = options();
        o.bootstrapTimeoutMs = 100;
        RunPod pod(instance(), nullptr, o);
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("Connection refused"));
        QCOMPARE(m_install.calls, 0);
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1); // ended, not left billing
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
        QVERIFY(!QFileInfo::exists(keysRoot() + "/pod123"));
    }

    // The watchdog's start grace ends once the helper is verified: a `touch .../.fugue-pod/ready` runs after a good install, never after a failed one.
    void aGoodInstallTouchesTheReadyMarker() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        QVERIFY(m_boot.scripts.last().startsWith("touch ") && m_boot.scripts.last().contains("/.fugue-pod/ready"));
    }
    // The ONNX CUDA add-on does not hold the start (#997): the pod is Ready and its marker is touched when the helper answers, the add-on
    // installs afterwards in the background under its own hard cap, and its failure is a note and a state (HostAddon), never a failed start.
    void theAddonInstallsInTheBackgroundAfterTheStartIsReadyAndItsFailureIsOnlyANote() {
        PairStep addon;
        addon.title = "Download the ONNX CUDA add-on";
        addon.command = "ADDON curl --max-time 1500 --retry 3 x";
        addon.optional = true;
        m_install.deferred = {addon};
        m_boot.addonFail = true;
        QStringList progress;
        int settled = 0;
        auto pod = make();
        QObject::connect(pod.get(), &RunPod::progress, [&progress](const QString &line) { progress << line; });
        QObject::connect(pod.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*pod).ok());
        QCOMPARE(pod->status().value("state").toString(), QString("ready"));
        // addonSettled, not the state: the worker turns the state Failed before the pod's thread has emitted the note it queued.
        QTRY_COMPARE(settled, 1);
        QCOMPARE(pod->addon()->state(), HostAddon::State::Failed);
        QVERIFY(pod->addon()->reason().contains("not enough free space"));
        QVERIFY(pod->addon()->offerable()); // a run that needs it offers the install again
        QCOMPARE(m_boot.addonCommands.size(), 1);
        const QRegularExpressionMatch cap = QRegularExpression("--max-time ([0-9]+) ").match(m_boot.addonCommands.first());
        QVERIFY(cap.hasMatch());
        QCOMPARE(cap.captured(1).toInt(), PairOptions().addonMaxSeconds); // its own cap, not what is left of the start's limit
        QVERIFY(std::any_of(progress.cbegin(), progress.cend(), [](const QString &l) { return l.contains("The ONNX CUDA add-on was not installed (not enough free space"); }));
        // The log says what it means for a pod (its retry, not a host's "run the update again"); the reason is the cause alone, said once
        // wherever a run or the providers list puts it in a sentence of its own.
        QVERIFY(std::any_of(progress.cbegin(), progress.cend(), [](const QString &l) { return l.contains("`fugue runpod start` tries again"); }));
        QCOMPARE(pod->addon()->reason(), QString("not enough free space: needs about 6 GB, /x has 1 GB"));
        int ready = -1, addonAt = -1;
        for (int i = 0; i < int(m_boot.scripts.size()); ++i) {
            if (m_boot.scripts.at(i).startsWith("touch ") && m_boot.scripts.at(i).contains("/.fugue-pod/ready"))
                ready = i;
            if (m_boot.scripts.at(i).startsWith("ADDON"))
                addonAt = i;
        }
        QVERIFY2(ready >= 0 && addonAt > ready, qPrintable(m_boot.scripts.join("|"))); // the marker comes before the add-on
    }
    // The start's answer comes with the add-on already Installing, so whoever got it (`fugue runpod start`) can wait for addonSettled() before it
    // ends (its ~RunPod would stop the install). The end is a line in the pod's log, and is recorded for a later process.
    void aGoodAddonInstallEndsInstalledWithALogLineASignalAndARecord() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        QStringList progress;
        int settled = 0;
        auto pod = make();
        QObject::connect(pod.get(), &RunPod::progress, [&progress](const QString &line) { progress << line; });
        QObject::connect(pod.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*pod).ok());
        QVERIFY(pod->addon()->state() == HostAddon::State::Installing || pod->addon()->state() == HostAddon::State::Installed);
        QTRY_COMPARE(settled, 1);
        QCOMPARE(pod->addon()->state(), HostAddon::State::Installed);
        QVERIFY2(progress.contains("The ONNX CUDA add-on is installed on the pod."), qPrintable(progress.join("|")));
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString("installed"));
    }
    // A failed add-on is recorded with why; a fresh process (`fugue run`) finds it, so a step that needs it is stopped before the helper
    // (the gate's Offer, which the command line answers with the command that installs it). An installed one goes on; an ended pod has none.
    void aFreshProcessKnowsTheRecordedAddon() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        m_boot.addonFail = true;
        int settled = 0;
        auto pod = make();
        QObject::connect(pod.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*pod).ok());
        QTRY_COMPARE(settled, 1);
        const RunPodState recorded = loadRunPodState("RunPod", statePath());
        QCOMPARE(recorded.addon, QString("failed"));
        QVERIFY(recorded.addonNote.contains("not enough free space"));
        HostAddons fresh;
        noteRecordedPodAddons(fresh, statePath());
        QVERIFY(fresh.find("RunPod"));
        QCOMPARE(fresh.find("RunPod")->gate(), std::optional<HostAddon::Gate>(HostAddon::Gate::Offer));
        QVERIFY(fresh.find("RunPod")->reason().contains("not enough free space"));
        auto later = make(); // another process's manager of the same pod
        QCOMPARE(later->addon()->state(), HostAddon::State::Skipped);
        QVERIFY(later->addon()->offerable());
        QVERIFY(run([&](RunPod::Done done) { pod->stop(done); }).ok());
        HostAddons afterStop;
        noteRecordedPodAddons(afterStop, statePath());
        QVERIFY(!afterStop.find("RunPod"));
    }
    // `fugue runpod start` on a ready pod without the add-on: it is looked for and installed, no new pod rented; one that is there already
    // is only recorded.
    void installAddonOnAReadyPodPutsTheMissingAddonOn() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        m_boot.addonFail = true;
        auto first = make();
        int settled = 0;
        QObject::connect(first.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*first).ok());
        QTRY_COMPARE(settled, 1);
        QCOMPARE(m_boot.addonCommands.size(), 1);
        const int creates = m_fake.posts("/v2/pods");
        m_boot.addonFail = false;
        m_install.planned.ok = true;
        m_install.planned.deferred = {addon};
        auto again = make();
        settled = 0;
        QStringList progress;
        QObject::connect(again.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QObject::connect(again.get(), &RunPod::progress, [&progress](const QString &line) { progress << line; });
        QVERIFY(run([&](RunPod::Done done) { again->installAddon(done); }).ok());
        QTRY_COMPARE(settled, 1);
        QCOMPARE(again->addon()->state(), HostAddon::State::Installed);
        QCOMPARE(m_install.planCalls, 1);
        QCOMPARE(m_boot.addonCommands.size(), 2);
        QCOMPARE(m_fake.posts("/v2/pods"), creates); // nothing rented
        QVERIFY(progress.contains("The ONNX CUDA add-on is installed on the pod."));
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString("installed"));
        // Already there: nothing runs, the record says so.
        m_install.planned.deferred.clear();
        m_install.planned.onnxAddon.state = OnnxAddonState::Installed;
        auto third = make();
        QCOMPARE(third->addon()->state(), HostAddon::State::Installed);
        QVERIFY(run([&](RunPod::Done done) { third->installAddon(done); }).ok());
        QCOMPARE(third->addon()->state(), HostAddon::State::Installed);
        QCOMPARE(m_boot.addonCommands.size(), 2);
    }
    // No ready pod: nothing to put it on.
    void installAddonWithNoReadyPodIsAnError() {
        auto pod = make();
        const Result<QJsonObject> got = run([&](RunPod::Done done) { pod->installAddon(done); });
        QVERIFY(!got.ok());
        QCOMPARE(m_install.planCalls, 0);
    }
    // #1011: the add-on is planned from this Fugue's release, so a pod whose helper is another build (a newer CLI, an older window's pod) is
    // not given this release's add-on under that helper: an error, nothing planned or downloaded.
    void installAddonLeavesAHelperOfAnotherBuildAlone() {
        QVERIFY(start(*make()).ok());
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.planned.ok = true;
        m_install.planned.deferred = {addon};
        RunPod::Options o = options();
        o.describe = [](const SshHost &) {
            Description described;
            described.helperVersion = "8.0.0";
            described.engineFork = described.engineGgml = "old";
            return Result<Description>(described);
        };
        RunPod other(instance(), nullptr, o);
        const Result<QJsonObject> got = run([&](RunPod::Done done) { other.installAddon(done); });
        QVERIFY(!got.ok());
        const QString message = got.errors().first().message;
        QVERIFY2(message.contains("built from engine old with ggml old, and this Fugue from " + thisFugueEnginePins().fork.left(7)), qPrintable(message));
        QVERIFY(!message.contains("8.0.0")); // the version says nothing of the build (dev builds share one)
        QVERIFY(got.errors().first().hint.contains("`fugue runpod stop`"));
        QCOMPARE(m_install.planCalls, 0);
        QVERIFY(m_boot.addonCommands.isEmpty());
    }
    // #1011: the add-on's install holds the pod's helper lock too (runPodInstall's), so it never runs while the helper is switched. It gives
    // way at once and records nothing. This process's own update installs the add-on after it: Idle here, never Failed. Another Fugue's is
    // waited for as that Fugue's own install is (Installing elsewhere, the CLI waits), until its lock is free.
    void anAddonInstallGivesWayToAHelperUpdate() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const QString podId = loadRunPodState("RunPod", statePath()).podId;
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.planned.ok = true;
        m_install.planned.deferred = {addon};
        int settled = 0;
        QStringList progress;
        QObject::connect(pod.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QObject::connect(pod.get(), &RunPod::progress, [&progress](const QString &line) { progress << line; });
        {
            const PairHostLock updating(QStringLiteral("runpod-") + podId); // this process's
            QVERIFY(updating.locked());
            QVERIFY(run([&](RunPod::Done done) { pod->installAddon(done); }).ok());
            QTRY_COMPARE(settled, 1);
            QCOMPARE(pod->addon()->state(), HostAddon::State::Idle);
        }
        const pid_t other = liveChild();
        QVERIFY(writeLock(QStringLiteral("runpod-") + podId, other));
        QVERIFY(podAddonInstallingElsewhere(podId));
        QVERIFY(run([&](RunPod::Done done) { pod->installAddon(done); }).ok());
        QTRY_COMPARE(settled, 2);
        QVERIFY(pod->addon()->elsewhere());
        QVERIFY(std::any_of(progress.cbegin(), progress.cend(), [](const QString &l) { return l.contains("updating the pod's helper; the ONNX CUDA add-on waits for it"); }));
        pod->followRecord();
        QVERIFY(pod->addon()->elsewhere()); // still held
        endChild(other);
        pod->followRecord();
        QVERIFY(!pod->addon()->elsewhere());
        QFile::remove(lockPath(QStringLiteral("runpod-") + podId));
        QVERIFY(m_boot.addonCommands.isEmpty());
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString());
    }
    // #1011: while an add-on install holds the pod nothing of a helper update is looked at or fetched; it is looked at again when the
    // install is over (addonSettled). One that finds the pod's lock held anyway (host_busy) is tried again then too. (an add-on install) is tried again later, not given up for this process.
    void aHelperUpdateThatFindsThePodBusyIsTriedAgain() {
        QVERIFY(start(*make()).ok());
        const QString podId = loadRunPodState("RunPod", statePath()).podId;
        int installs = 0, describes = 0;
        bool busy = true;
        RunPod::Options o = options();
        o.describe = [&describes](const SshHost &) {
            ++describes;
            Description described;
            described.engineFork = described.engineGgml = "old";
            return Result<Description>(described);
        };
        o.install = [&](const QString &, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &, PairCallbacks) {
            ++installs;
            PairOutcome outcome;
            if (busy)
                outcome.errors << makeError(QStringLiteral("host_busy"), QStringLiteral("busy"));
            return outcome;
        };
        RunPod adopted(instance(), nullptr, o);
        {
            const PairHostLock installing(QStringLiteral("runpod-addon-") + podId);
            adopted.updateHelper([] { return false; });
            QTest::qWait(20);
            QCOMPARE(describes, 0);
        }
        QStringList progress;
        QObject::connect(&adopted, &RunPod::progress, [&progress](const QString &line) { progress << line; });
        emit adopted.addonSettled(); // the install is over
        QTRY_VERIFY(std::any_of(progress.cbegin(), progress.cend(), [](const QString &l) { return l.contains("its helper is updated after that"); }));
        QCOMPARE(installs, 1);
        busy = false;
        emit adopted.addonSettled();
        QTRY_COMPARE(installs, 2);
    }
    // #1029: an update that gave way to another process's add-on install has no signal of its own when that is over: the tick asks again.
    void aHelperUpdateThatGaveWayToAnotherInstallIsTriedAgainByTheTick() {
        QVERIFY(start(*make()).ok());
        const QString podId = loadRunPodState("RunPod", statePath()).podId;
        int describes = 0;
        RunPod::Options o = options();
        o.tickMs = 10;
        o.describe = [&describes](const SshHost &) {
            ++describes;
            Description described;
            described.engineFork = thisFugueEnginePins().fork;
            described.engineGgml = thisFugueEnginePins().ggml;
            return Result<Description>(described);
        };
        RunPod adopted(instance(), nullptr, o);
        adopted.startReaping();
        {
            const PairHostLock installing(QStringLiteral("runpod-addon-") + podId); // stands for another Fugue's
            adopted.updateHelper([] { return false; });
            QTest::qWait(50);
            QCOMPARE(describes, 0);
        }
        QTRY_COMPARE(describes, 1);
    }
    // #1029: this process's own helper update is no idle time (its lock may be older than the cap a look trusts), and the old helper's add-on
    // verdict is gone from the record before the install lets go of the pod: a CLI that waits on the add-on never reads it as the new one's.
    void aHelperUpdateIsNotIdleAndDropsTheOldAddonVerdictWhileItHoldsThePod() {
        QVERIFY(start(*make(instance({{"idle_minutes", 10}}))).ok());
        setRecord({{"addon", "installed"}, {"helper_engine", "old/old"}});
        std::atomic<bool> verified{false}, go{false};
        bool current = false;
        RunPod::Options o = options();
        o.describe = [&current](const SshHost &) {
            Description described;
            described.helperVersion = current ? "10.0.0" : "9.9.9";
            described.engineFork = current ? thisFugueEnginePins().fork : QStringLiteral("old");
            described.engineGgml = current ? thisFugueEnginePins().ggml : QStringLiteral("old");
            return Result<Description>(described);
        };
        o.install = [&](const QString &, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &describe, PairCallbacks) {
            current = true;
            PairOutcome outcome;
            outcome.ok = describe(ProviderInstance()).ok();
            verified = true;
            while (!go) // runPodInstall still holds the helper lock here
                QThread::msleep(2);
            return outcome;
        };
        RunPod adopted(instance({{"idle_minutes", 10}}), nullptr, o);
        const std::shared_ptr<void> release(nullptr, [&go](void *) { go = true; }); // a failed check below must not leave the worker waiting
        adopted.updateHelper([] { return false; });
        QTRY_VERIFY(verified.load());
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString());
        m_time = m_time.addSecs(20 * 60);
        QString reason = "unset";
        adopted.reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 0);
        go = true;
        QTRY_COMPARE(loadRunPodState("RunPod", statePath()).helperBuild, QString("10.0.0"));
    }
    // #1029: an update stuck past the helper lock's cap (a hung ssh step) no longer holds the pod: the idle stop ends it, as it would a
    // stuck holder's lock.
    void aHelperUpdateStuckPastItsCapNoLongerHoldsThePod() {
        QVERIFY(start(*make(instance({{"idle_minutes", 10}, {"budget_usd", 0}}))).ok());
        std::atomic<bool> entered{false}, go{false};
        RunPod::Options o = options();
        o.describe = [](const SshHost &) {
            Description described;
            described.engineFork = described.engineGgml = "old";
            return Result<Description>(described);
        };
        o.install = [&](const QString &, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &, PairCallbacks) {
            entered = true;
            while (!go)
                QThread::msleep(2);
            return PairOutcome();
        };
        RunPod adopted(instance({{"idle_minutes", 10}, {"budget_usd", 0}}), nullptr, o);
        const std::shared_ptr<void> release(nullptr, [&go](void *) { go = true; });
        adopted.updateHelper([] { return false; });
        QTRY_VERIFY(entered.load());
        m_time = m_time.addSecs(3 * 3600); // far past the helper lock's cap
        QString reason = "unset";
        adopted.reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString("idle"));
    }
    // A start whose add-on install is left over from before (record "failed") and another Fugue that holds the pod's install lock: this one
    // says so, leaves the holder's record alone (here it already wrote "installed"), and keeps no Failed of its own that a retry would act on.
    // It is Installing elsewhere until that lock is free, never Idle: Idle is Ready to a waiting run, which would go to a pod whose add-on is
    // still being unpacked (the window's yes while `fugue runpod start` installs).
    void anInstallThatFindsAnotherFugueInstallingLeavesItsRecordAlone() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        m_boot.addonFail = true;
        auto first = make();
        int settled = 0;
        QObject::connect(first.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*first).ok());
        QTRY_COMPARE(settled, 1);
        const QString podId = loadRunPodState("RunPod", statePath()).podId;
        auto again = make();
        QCOMPARE(again->addon()->state(), HostAddon::State::Skipped);
        setRecord({{"addon", "installed"}, {"addon_note", ""}}); // the holder finished meanwhile and wrote its record
        auto other = std::make_unique<PairHostLock>(QStringLiteral("runpod-addon-") + podId);
        QVERIFY(other->locked());
        m_install.planned.ok = true;
        m_install.planned.deferred = {addon};
        settled = 0;
        QStringList progress;
        QObject::connect(again.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QObject::connect(again.get(), &RunPod::progress, [&progress](const QString &line) { progress << line; });
        QVERIFY(run([&](RunPod::Done done) { again->installAddon(done); }).ok());
        QTRY_COMPARE(settled, 1);
        QVERIFY2(std::any_of(progress.cbegin(), progress.cend(), [](const QString &l) { return l.startsWith("Another Fugue on this computer is installing"); }), qPrintable(progress.join("|")));
        QCOMPARE(m_boot.addonCommands.size(), 1);                              // nothing downloaded here
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString("installed")); // the holder's record stands
        QVERIFY(again->addon()->elsewhere());                                    // not known here, and not Failed
        QCOMPARE(again->addon()->gate(), std::nullopt);                          // a run waits
        again->followRecord();
        QVERIFY(again->addon()->elsewhere()); // the lock is still held
        other.reset();
        again->followRecord();
        QCOMPARE(again->addon()->state(), HostAddon::State::Installed); // what the holder recorded
    }
    // The window outlives its pod: another process stops it and starts a new one whose add-on failed. The add-on the window's runs wait on
    // follows the record's pod: what it knew of the old pod (Installed) is forgotten, the new pod's failure is offered, and a yes has a retry.
    void anotherProcesssNewPodReplacesTheAddonState() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        RunPod::Options o = options();
        o.addons = std::make_shared<HostAddons>();
        auto pod = std::make_unique<RunPod>(instance(), nullptr, o);
        int settled = 0;
        QObject::connect(pod.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*pod).ok());
        QTRY_COMPARE(settled, 1);
        QCOMPARE(pod->addon()->state(), HostAddon::State::Installed);
        const QString first = loadRunPodState("RunPod", statePath()).podId;
        QCOMPARE(pod->addon()->pod(), first);
        pod->followRecord(); // the same pod: nothing changes
        QCOMPARE(pod->addon()->state(), HostAddon::State::Installed);
        // another process: stop, then a start whose add-on failed (curl refused the download)
        setRecord({{"pod_id", "secondpod42"}, {"addon", "failed"}, {"addon_note", "curl: (22) The requested URL returned error: 403"}});
        pod->followRecord();
        const std::shared_ptr<HostAddon> now = pod->addon();
        QCOMPARE(now->pod(), QString("secondpod42"));
        QCOMPARE(now->gate(), std::optional<HostAddon::Gate>(HostAddon::Gate::Offer));
        QCOMPARE(now->reason(), QString("curl: (22) The requested URL returned error: 403"));
        QVERIFY(now->hasRetry()); // the window's yes installs it on the new pod
        // A `fugue run` process that had read the old pod's state follows the record the same way.
        HostAddons process;
        process.get("RunPod")->follow(first);
        process.get("RunPod")->markInstalled();
        noteRecordedPodAddons(process, statePath());
        QCOMPARE(process.find("RunPod")->gate(), std::optional<HostAddon::Gate>(HostAddon::Gate::Offer));
    }

    // A record of "failed" read while another Fugue holds the pod's install lock is not the verdict: the add-on is Installing elsewhere (a run
    // waits, or the command line says so), and once the lock is free the record that install left is read.
    void aRecordReadWhileAnotherFugueInstallsIsInstallingElsewhere() {
        RunPodState recorded;
        recorded.state = QStringLiteral("ready");
        recorded.podId = QStringLiteral("thirdpod77");
        recorded.transport = QStringLiteral("ssh");
        recorded.addon = QStringLiteral("failed");
        recorded.addonNote = QStringLiteral("curl: (22) The requested URL returned error: 403");
        HostAddon addon;
        {
            const PairHostLock other(QStringLiteral("runpod-addon-thirdpod77"));
            QVERIFY(other.locked());
            noteRecordedAddon(addon, recorded); // the real lock check
            QVERIFY(addon.elsewhere());
            QCOMPARE(addon.gate(), std::nullopt);
            QVERIFY(addon.statusText().contains("another Fugue"));
            noteRecordedAddon(addon, recorded);
            QVERIFY(addon.elsewhere()); // still going
        }
        recorded.addon = QStringLiteral("installed");
        recorded.addonNote.clear();
        noteRecordedAddon(addon, recorded);
        QVERIFY(!addon.elsewhere());
        QCOMPARE(addon.state(), HostAddon::State::Installed);
    }

    // The window's add-on failed (or the person declined it): that is this process's last word, not the pod's. Another Fugue's install that
    // is going is followed (a run waits instead of failing), and so is the "installed" it records; an older failure does not replace this
    // process's own reason.
    void aFailedOrSkippedAddonFollowsAnotherFuguesInstall() {
        RunPodState recorded;
        recorded.state = QStringLiteral("ready");
        recorded.podId = QStringLiteral("fourthpod9");
        recorded.transport = QStringLiteral("ssh");
        recorded.addon = QStringLiteral("failed");
        recorded.addonNote = QStringLiteral("an older failure");
        bool held = false;
        const auto elsewhere = [&held](const QString &) { return held; };
        for (const bool failed : {true, false}) {
            HostAddon addon;
            addon.follow(recorded.podId);
            if (failed)
                addon.install([](const std::function<void(const QString &)> &) { return QStringLiteral("curl: (28) timed out"); });
            else
                addon.skip(QStringLiteral("too little start time"), true);
            held = false;
            recorded.addon = QStringLiteral("failed");
            noteRecordedAddon(addon, recorded, elsewhere);
            QCOMPARE(addon.state(), failed ? HostAddon::State::Failed : HostAddon::State::Skipped);
            QVERIFY(addon.reason() != QStringLiteral("an older failure"));
            held = true; // `fugue runpod start` installs it now
            noteRecordedAddon(addon, recorded, elsewhere);
            QVERIFY(addon.elsewhere());
            QCOMPARE(addon.gate(), std::nullopt);
            held = false;
            recorded.addon = QStringLiteral("installed"); // it wrote its verdict before letting go
            noteRecordedAddon(addon, recorded, elsewhere);
            QCOMPARE(addon.state(), HostAddon::State::Installed);
        }
        // The "installed" record alone, with no lock seen in between (the install was quick): followed too.
        HostAddon declined;
        declined.follow(recorded.podId);
        declined.skip(QStringLiteral("too little start time"), true);
        noteRecordedAddon(declined, recorded, [](const QString &) { return false; });
        QCOMPARE(declined.state(), HostAddon::State::Installed);
    }

    // The look at another Fugue's install never takes the pod's install lock: a look and the installer's try at the same instant must not
    // leave the installer without it (it installed nothing, silently). It judges the lock as QLockFile does: a live holder, this one included.
    void theLookAtAnotherFuguesInstallNeverTakesTheLock() {
        const QString pod = QStringLiteral("fifthpod11");
        QVERIFY(!podAddonInstallingElsewhere(pod));
        {
            const PairHostLock installer(QStringLiteral("runpod-addon-") + pod);
            QVERIFY(installer.locked());
            QVERIFY(podAddonInstallingElsewhere(pod));
        }
        QVERIFY(!podAddonInstallingElsewhere(pod));
        // While a look runs the lock stays free for the installer's one try.
        std::atomic<bool> stop{false};
        std::thread looker([&] {
            while (!stop.load())
                podAddonInstallingElsewhere(pod);
        });
        for (int i = 0; i < 200; ++i) {
            const PairHostLock installer(QStringLiteral("runpod-addon-") + pod);
            QVERIFY(installer.locked());
        }
        stop = true;
        looker.join();
    }

    // The window restarted with "failed" recorded: a yes to the offer (HostAddon::retry) runs this pod's look and install, as a fresh start's
    // offer does; a look that fails ends Failed with why, never Installing for ever.
    void aRetryOfARecordedFailedAddonInstallsIt() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        m_boot.addonFail = true;
        auto first = make();
        int settled = 0;
        QObject::connect(first.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*first).ok());
        QTRY_COMPARE(settled, 1);
        // A look that fails: the run that asked is told why.
        m_install.planned.ok = false;
        m_install.planned.errors = {makeError(QStringLiteral("provider_unreachable"), QStringLiteral("ssh timed out."))};
        auto restarted = make();
        QCOMPARE(restarted->addon()->gate(), std::optional<HostAddon::Gate>(HostAddon::Gate::Offer));
        QVERIFY(restarted->addon()->retry());
        QCOMPARE(restarted->addon()->gate(), std::optional<HostAddon::Gate>()); // Installing at once: the run waits
        QTRY_COMPARE(restarted->addon()->state(), HostAddon::State::Failed);
        QVERIFY2(restarted->addon()->reason().contains("ssh timed out"), qPrintable(restarted->addon()->reason()));
        // A yes again, the pod reachable now: installed and recorded.
        m_boot.addonFail = false;
        m_install.planned = PairOutcome();
        m_install.planned.ok = true;
        m_install.planned.deferred = {addon};
        settled = 0;
        QObject::connect(restarted.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(restarted->addon()->retry());
        QTRY_COMPARE(settled, 1);
        QCOMPARE(restarted->addon()->state(), HostAddon::State::Installed);
        QCOMPARE(m_boot.addonCommands.size(), 2);
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString("installed"));
    }
    // Stop names the volume only when the pod has one.
    void stopMentionsTheVolumeOnlyWhenThereIsOne() {
        for (const bool volume : {true, false}) {
            init();
            QStringList progress;
            auto pod = make(volume ? instance() : instance({{"volume_id", ""}, {"datacenter", ""}}));
            QObject::connect(pod.get(), &RunPod::progress, [&progress](const QString &line) { progress << line; });
            QVERIFY(start(*pod).ok());
            QVERIFY(run([&](RunPod::Done done) { pod->stop(done); }).ok());
            const auto ending = std::find_if(progress.cbegin(), progress.cend(), [](const QString &l) { return l.startsWith("Ending pod "); });
            QVERIFY(ending != progress.cend());
            QCOMPARE(ending->contains("volume"), volume);
        }
    }
    // The pod ends: its add-on state goes with it (the next pod starts with none), and a retry of the old install is forgotten.
    void endingThePodResetsItsAddon() {
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.deferred = {addon};
        int settled = 0;
        auto pod = make();
        QObject::connect(pod.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        QVERIFY(start(*pod).ok());
        QTRY_COMPARE(settled, 1); // the install's record and its queued settle are done before the stop
        QCOMPARE(pod->addon()->state(), HostAddon::State::Installed);
        QVERIFY(run([&](RunPod::Done done) { pod->stop(done); }).ok());
        QCOMPARE(pod->addon()->state(), HostAddon::State::Idle);
        QVERIFY(!pod->addon()->retry());
    }
    void aFailedInstallDoesNotTouchTheReadyMarker() {
        m_install.fail = true;
        auto pod = make();
        QVERIFY(!start(*pod).ok());
        for (const QString &script : std::as_const(m_boot.scripts))
            QVERIFY(!script.contains("/.fugue-pod/ready"));
    }

    // A helper that does not install (or does not answer) leaves a useless pod: it is ended and the reason is the person's.
    void aFailedInstallEndsThePod() {
        m_install.fail = true;
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("does not run on the pod"));
        QVERIFY(started.errors().first().message.contains("ended"));
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        QCOMPARE(pod->status().value("state").toString(), QString("stopped"));
        QCOMPARE(pod->status().value("end_reason").toString(), QString("lost"));
        QVERIFY(!QFileInfo::exists(keysRoot() + "/pod123"));
    }

    // The pod's key folder cannot be put in place: the pod that was just made is ended, not left billing with no way in.
    void aKeyFolderThatCannotBeKeptEndsThePod() {
        QVERIFY(QDir().mkpath(keysRoot() + "/pod123/stuck"));
        QVERIFY(QFile::setPermissions(keysRoot() + "/pod123", QFileDevice::ReadOwner | QFileDevice::ExeOwner)); // it cannot be emptied or replaced
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QFile::setPermissions(keysRoot() + "/pod123", QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("key folder"));
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        QCOMPARE(m_boot.calls, 0);
    }

    // Finding 4: the pod is recorded (its id saved) before its key folder is renamed from the nonce, so a crash between the two leaves a record of the
    // pod and no stray folder; the record of a pod that was ended again no longer names it.
    void thePodIsRecordedBeforeItsKeyFolderIsMovedToItsId() {
        QVERIFY(QDir().mkpath(keysRoot() + "/pod123/stuck"));
        QVERIFY(QFile::setPermissions(keysRoot() + "/pod123", QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        QString recorded, folders;
        m_fake.onAction = [&] {
            recorded = loadRunPodState("RunPod", statePath()).podId; // when the pod is being ended
            folders = QDir(keysRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).join(',');
        };
        auto pod = make();
        QVERIFY(!start(*pod).ok());
        QFile::setPermissions(keysRoot() + "/pod123", QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QCOMPARE(recorded, QString("pod123"));
        QVERIFY2(folders.contains("pod123") && folders.split(',').size() == 2, qPrintable(folders)); // the nonce folder is still there beside the stuck one
        QVERIFY(loadRunPodState("RunPod", statePath()).podId.isEmpty());
    }

    // Finding 4: a state file that does not read records nothing; that is no reason to remove the key folders of pods that exist.
    void aStateThatDoesNotReadPrunesNoKeyFolder() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        QVERIFY(QDir().mkpath(keysRoot() + "/another"));
        m_fake.onAction = [this] { QFile file(statePath()); QVERIFY(file.open(QIODevice::WriteOnly)); file.write("{not json"); };
        QVERIFY(run([&](RunPod::Done done) { pod->terminate(done); }).ok());
        QVERIFY(QFileInfo::exists(keysRoot() + "/another"));
    }

    // Nothing is rented when there is no prebuilt helper of this build, or no OpenSSH.
    void aStartIsRefusedBeforeTheCreateWithoutAHelperOrOpenSsh() {
        m_helperExists = false;
        Result<QJsonObject> started = start(*make());
        QVERIFY(!started.ok());
        QCOMPARE(started.errors().first().code, QString("usage"));
        QVERIFY(started.errors().first().message.contains("No prebuilt Fugue helper of this build"));
        QCOMPARE(m_fake.posts("/v2/pods"), 0);
        QVERIFY(!QDir(keysRoot()).exists());

        m_helperExists = true;
        const QByteArray keygen = qgetenv("FUGUE_SSH_KEYGEN");
        qputenv("FUGUE_SSH_KEYGEN", "/nonexistent/ssh-keygen");
        started = start(*make());
        qputenv("FUGUE_SSH_KEYGEN", keygen);
        QVERIFY(!started.ok());
        QVERIFY(started.errors().first().message.contains("OpenSSH"));
        QCOMPARE(m_fake.posts("/v2/pods"), 0);
    }

    // The pod's key folders go with the pod, and one nobody records is swept.
    void theKeyFolderGoesWithThePodAndOrphansAreSwept() {
        QVERIFY(QDir().mkpath(keysRoot() + "/orphan"));
        auto pod = make();
        QVERIFY(start(*pod).ok());
        QVERIFY(!QFileInfo::exists(keysRoot() + "/orphan")); // the sweep at ready time
        QVERIFY(QFileInfo::exists(keysRoot() + "/pod123"));
        QVERIFY(run([&](RunPod::Done done) { pod->terminate(done); }).ok());
        QVERIFY(!QFileInfo::exists(keysRoot() + "/pod123"));
    }

    // The real bootstrap script and the real ssh arguments, through fake_ssh.sh (which runs the script in a scratch home): the folders, the watchdog
    // (watch=ok when the pod's environment has RunPod's key and pod id, watch=nokey when not) and the pid of the watchdog it started.
    void theBootstrapScriptSetsUpTheFoldersAndStartsTheWatchdog() {
        const QString fakeDir = m_dir.filePath("fakessh");
        const QString home = fakeDir + "/root@10.0.0.9/home";
        QVERIFY(QDir().mkpath(home));
        qputenv("FAKE_SSH_DIR", fakeDir.toUtf8());
        QFile environ(m_dir.filePath("environ"));
        QVERIFY(environ.open(QIODevice::WriteOnly));
        environ.write(QByteArray("RUNPOD_API_KEY=secretkey\0RUNPOD_POD_ID=pod123\0", 46));
        environ.close();
        qputenv("FUGUE_POD_WATCH_API", m_fake.server.origin()); // the watchdog's own seam (loopback only): nothing is called for a minute
        const auto realShell = [this, home](RunPod::Options &o) {
            o.shell = {};
            o.workspace = home + "/workspace";
            o.home = home;
        };
        auto watchdogPid = [&] { return QFile(home + "/.fugue-pod/watch.pid").open(QIODevice::ReadOnly) ? fileText(home + "/.fugue-pod/watch.pid").trimmed().toInt() : 0; };
        const auto stopWatchdog = [&] {
            if (const int pid = watchdogPid())
                ::kill(-pid, SIGTERM); // its own process group (setsid): the shell and its sleep
        };

        qputenv("FUGUE_POD_WATCH_ENVIRON", environ.fileName().toUtf8());
        RunPod::Options o = options();
        realShell(o);
        RunPod withKey(instance(), nullptr, o);
        const Result<QJsonObject> started = start(withKey);
        stopWatchdog();
        QVERIFY2(started.ok(), qPrintable(started.errors().value(0).message));
        QCOMPARE(loadRunPodState("RunPod", statePath()).watch, QString("ok"));
        QVERIFY(QFileInfo(home + "/workspace/fugue/lib").isDir());
        QVERIFY(QFileInfo(home + "/workspace/models").isDir());
        QVERIFY(QFileInfo(home + "/workspace/cache").isDir());
        QVERIFY(QFileInfo(home + "/workspace/state").isDir());
        QVERIFY(QFileInfo(home + "/.fugue-pod/watch.sh").isExecutable());
        QVERIFY(watchdogPid() > 0);
        QVERIFY(!fileText(home + "/.fugue-pod/watch.sh").isEmpty());
        // The argv: the pod target, before the destination.
        QStringList argv;
        for (const QString &name : QDir(fakeDir).entryList({"ssh.*.log"}, QDir::Files))
            if (const QString text = QString::fromUtf8(fileText(fakeDir + "/" + name)); text.contains("arg:-p\narg:2222") && text.contains("accept-new"))
                argv = text.split('\n');
        QVERIFY(argv.contains("arg:-F") && argv.contains("arg:none"));
        QVERIFY(argv.contains("arg:StrictHostKeyChecking=accept-new")); // the bootstrap alone accepts the pod's host key; every later connection requires it
        QVERIFY(!argv.contains("arg:StrictHostKeyChecking=yes"));
        QVERIFY(argv.contains("arg:HostKeyAlias=fugue-pod-pod123"));
        QVERIFY(argv.indexOf("arg:IdentitiesOnly=yes") < argv.indexOf("arg:--"));
        QVERIFY(m_install.calls == 1);

        init();
        qputenv("FUGUE_POD_WATCH_ENVIRON", "/nonexistent/environ");
        RunPod without(instance(), nullptr, o);
        QVERIFY(start(without).ok());
        stopWatchdog();
        QCOMPARE(loadRunPodState("RunPod", statePath()).watch, QString("nokey"));
        QVERIFY(!without.status().value("helper_warning").toString().isEmpty());
        qunsetenv("FUGUE_POD_WATCH_ENVIRON");
        qunsetenv("FUGUE_POD_WATCH_API");
        qunsetenv("FAKE_SSH_DIR");
    }

    // The pod says it cannot end itself (RunPod gave it no key): the status row and `fugue runpod status` carry the warning.
    void aPodThatCannotEndItselfIsWarnedAbout() {
        m_boot.watch = "nokey";
        auto pod = make();
        const Result<QJsonObject> started = start(*pod);
        QVERIFY(started.ok());
        QVERIFY(started->value("helper_warning").toString().contains("cannot end itself"));
        QCOMPARE(started->value("watch").toString(), QString("nokey"));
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
        RunPodSshHelper helper(running, RemoteProviderOptions());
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
        QVERIFY(!QFileInfo::exists(keysRoot() + "/pod123")); // the pod's key pair goes with it
    }

    // The add-on installs in the background and the person may not be running anything: the pod is not idle while it goes, and the count starts when it ends.
    void anInstallingAddonIsNotIdle() {
        auto pod = make(instance({{"idle_minutes", 10}}));
        QVERIFY(start(*pod).ok());
        pod->addon()->expectInstall();
        m_time = m_time.addSecs(20 * 60);
        QString reason = "unset";
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString());
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 0);
        pod->addon()->markInstalled();
        pod->reap([&](const QString &why) { reason = why; });
        QTRY_COMPARE(reason, QString("idle"));
    }

    // #1011: another Fugue's add-on install on the pod (a `fugue runpod start`) holds its lock: a window or `fugue runpod status` does not
    // idle-stop the pod under it. A dead owner's lock file holds nothing.
    void anotherFuguesAddonInstallIsNotIdleButADeadOrStuckOnesIs() {
        auto pod = make(instance({{"idle_minutes", 10}}));
        QVERIFY(start(*pod).ok());
        const QString podId = loadRunPodState("RunPod", statePath()).podId;
        const QString host = QStringLiteral("runpod-addon-") + podId;
        m_time = m_time.addSecs(20 * 60);
        QString reason = "unset";
        const auto reaped = [&]() -> QString {
            reason = "unset";
            pod->reap([&](const QString &why) { reason = why; });
            return QTest::qWaitFor([&] { return reason != "unset"; }) ? reason : QStringLiteral("no answer");
        };
        {
            const PairHostLock installing(host); // a live holder, taken now
            QVERIFY(installing.locked());
            QCOMPARE(reaped(), QString());
            QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 0);
            // The same live holder, stuck past the add-on's cap (a stopped CLI, a hung ssh): no longer a reason to keep the pod.
            QFile file(lockPath(host));
            QVERIFY(file.open(QIODevice::ReadWrite));
            QVERIFY(file.setFileTime(QDateTime::currentDateTime().addSecs(-(PairOptions().addonMaxSeconds + 300)), QFileDevice::FileModificationTime));
            file.close();
            QVERIFY(!podAddonInstallingElsewhere(podId));
        }
        // A process that is gone.
        const pid_t child = liveChild();
        endChild(child);
        QVERIFY(writeLock(host, child));
        QVERIFY(!podAddonInstallingElsewhere(podId));
        QCOMPARE(reaped(), QString("idle"));
        QFile::remove(lockPath(host));
    }
    // #1011: the end of an add-on install is the pod's last activity, written with its verdict while its lock is still held: an idle check
    // that finds the lock free never finds the pod idle since before a long install (the queued touch() after it has not run yet).
    void anAddonInstallsEndIsWrittenAsActivityBeforeItsLockGoes() {
        auto pod = make(instance({{"idle_minutes", 10}}));
        QVERIFY(start(*pod).ok());
        const QString host = QStringLiteral("runpod-addon-") + loadRunPodState("RunPod", statePath()).podId;
        std::atomic<bool> entered{false}, go{false};
        m_boot.onAddon = [&] {
            entered = true;
            while (!go)
                QThread::msleep(1);
        };
        PairStep addon;
        addon.command = "ADDON x";
        addon.optional = true;
        m_install.planned.ok = true;
        m_install.planned.deferred = {addon};
        QVERIFY(run([&](RunPod::Done done) { pod->installAddon(done); }).ok());
        QTRY_VERIFY(entered.load());
        m_time = m_time.addSecs(20 * 60); // the install took 20 minutes
        go = true;
        QElapsedTimer waited; // no events from here: the queued touch() cannot run
        waited.start();
        while (PairHostLock::heldByAnyone(host) && waited.elapsed() < 5000)
            QThread::msleep(1);
        QCOMPARE(loadRunPodState("RunPod", statePath()).lastActivity.toSecsSinceEpoch(), m_time.toSecsSinceEpoch());
        QTRY_COMPARE(pod->addon()->state(), HostAddon::State::Installed);
        m_boot.onAddon = nullptr;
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

    // The key is chosen in one place (runPodKeyFor, the manager's apiKey): every call of a start and a stop carries it. The start records the
    // pod's account (empty: the default, the only one for now), so it can be ended with the key that made it; a state file from before accounts
    // has no `account` and still loads and stops.
    void everyCallCarriesTheEntrysKeyAndTheStartRecordsTheAccount() {
        auto pod = make();
        QCOMPARE(runPodKeyFor(instance(), secretsPath()), QString::fromLatin1(kApiKey));
        QCOMPARE(pod->apiKey(), QString::fromLatin1(kApiKey));
        QVERIFY(start(*pod).ok());
        const QJsonObject saved = QJsonDocument::fromJson(fileText(statePath())).object().value("RunPod").toObject();
        QVERIFY(saved.contains("account"));
        QCOMPARE(saved.value("account").toString(), QString());
        QVERIFY(!m_fake.server.requests().isEmpty());
        for (const HttpRequest &request : m_fake.server.requests())
            QCOMPARE(request.headers.value("authorization"), "Bearer " + kApiKey);

        QJsonObject old = saved; // as a Fugue from before accounts wrote it
        old.remove("account");
        QVERIFY(writeJsonFile(statePath(), QJsonObject{{"RunPod", old}}).isEmpty());
        QCOMPARE(loadRunPodState("RunPod", statePath()).account, QString());
        QVERIFY(loadRunPodState("RunPod", statePath()).active());
        m_fake.server.clearRequests();
        auto again = make();
        QVERIFY(run([&](RunPod::Done done) { again->stop(done); }).ok());
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        for (const HttpRequest &request : m_fake.server.requests())
            QCOMPARE(request.headers.value("authorization"), "Bearer " + kApiKey);
        QVERIFY(!loadRunPodState("RunPod", statePath()).active());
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

    // A start that is not ready by the deadline (here: the bootstrap is slow) is ended at it, so it does not bill for nothing.
    void aPodThatIsNotReadyAtTheDeadlineIsEnded() {
        m_boot.alwaysRefuse = true;
        RunPod::Options o = options();
        o.readyTimeoutMs = 150;
        o.bootstrapRetryMs = 20;
        RunPod pod(instance(), nullptr, o);
        const Result<QJsonObject> started = start(pod);
        QVERIFY(!started.ok());
        QCOMPARE(started.errors().first().code, QString("provider_unreachable"));
        QCOMPARE(m_fake.posts("/v2/pods/pod123/action"), 1);
        QCOMPARE(pod.status().value("state").toString(), QString("stopped"));
    }

    void theKeysAreNeverWrittenToProvidersJsonOrTheStateFile() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const QString privateKey = QString::fromUtf8(fileText(keysRoot() + "/pod123/id_ed25519")).trimmed();
        QVERIFY(!privateKey.isEmpty());
        const QList<ProviderInstance> loaded = resolveRunPodInstances({instance()}, statePath());
        QVERIFY(loaded.first().key.isEmpty()); // no bearer key to carry: a session makes its own
        const QString providers = m_dir.filePath("providers.json");
        QVERIFY(saveProviderInstances(providers, loaded).isEmpty());
        const QByteArray written = fileText(providers);
        QVERIFY(!written.contains(kApiKey));
        QVERIFY(!written.contains("ssh://"));
        QVERIFY(!written.contains("AAAAFAKEPUBLICKEY"));
        for (const QByteArray &file : {fileText(statePath()), QJsonDocument(pod->status()).toJson()}) {
            QVERIFY(!file.contains(kApiKey));
            QVERIFY(!file.contains(privateKey.toUtf8()));
            QVERIFY(!file.contains("AAAAFAKEPUBLICKEY"));
        }
        QCOMPARE(QFileInfo(secretsPath()).permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther | QFileDevice::WriteGroup | QFileDevice::WriteOther),
                 QFileDevice::Permissions());
        QVERIFY(!RunPodSecrets(secretsPath()).apiKey().isEmpty());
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

    // --- a ready pod is an ssh host (S5) ---------------------------------------------------------------

    void aReadyPodResolvesToAnSshAddressAndTheOrdinarySshHelper() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const RunPodState ready = loadRunPodState("RunPod", statePath());
        const QList<ProviderInstance> resolved = resolveRunPodInstances({instance()}, statePath());
        QCOMPARE(resolved.first().address, QStringLiteral("ssh://%1@%2:%3").arg(ready.sshUser, ready.sshHost).arg(ready.sshPort));
        QCOMPARE(resolved.first().pod, ready.podId); // what is kept of the host (its models) is this pod's
        QVERIFY(resolved.first().key.isEmpty());
        QVERIFY(usesSshSession(resolved.first()));
        QVERIFY(isPairedHelper(resolved.first()));
        Result<std::shared_ptr<Provider>> made = createProvider(instance());
        QVERIFY(made.ok());
        QVERIFY(dynamic_cast<RunPodSshHelper *>(made.value().get()));
        // Its pod's (cli::registerProviders makes another for another pod at the same address: its key and host key are that pod's).
        QCOMPARE(dynamic_cast<RunPodSshHelper *>(made.value().get())->podId(), ready.podId);
        const std::optional<SshHost> host = runPodSshHost(instance(), statePath(), keysRoot());
        QVERIFY(host);
        QCOMPARE(host->identityFile, keysRoot() + "/pod123/id_ed25519");
        QCOMPARE(host->port, ready.sshPort);
        // A pod whose key folder is gone is no host: the provider says there is no pod.
        QDir(keysRoot() + "/pod123").removeRecursively();
        QVERIFY(resolveRunPodInstances({instance()}, statePath()).first().address.isEmpty());
        QVERIFY(dynamic_cast<RunPodIdleProvider *>(createProvider(instance()).value().get()));
        // ... and it says so, not "no pod running": the pod is still there, and billing (finding 6).
        Result<Description> said = Result<Description>(Description());
        bool answered = false;
        const std::shared_ptr<Provider> idle = createProvider(instance()).value();
        idle->describe([&](const Result<Description> &result) { said = result; answered = true; });
        QTRY_VERIFY(answered);
        QVERIFY(!said.ok());
        QVERIFY2(said.errors().first().message.contains("ssh key is gone"), qPrintable(said.errors().first().message));
        QVERIFY(said.errors().first().hint.contains("Stop it"));
    }

    void aPodAnOlderFugueStartedCanOnlyBeEnded() {
        QJsonObject legacy{{"state", "ready"}, {"pod_id", "oldpod1"}};
        QFile file(statePath());
        QVERIFY(QDir().mkpath(QFileInfo(statePath()).path()));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(QJsonObject{{"RunPod", legacy}}).toJson());
        file.close();
        QVERIFY(resolveRunPodInstances({instance()}, statePath()).first().address.isEmpty());
        QVERIFY(runPodIsLegacy("RunPod", statePath()));
        const Result<std::shared_ptr<Provider>> made = createProvider(instance());
        QVERIFY(made.ok());
        const Result<Description> described = await<Description>([&](Reply<Description> reply) { made.value()->describe(reply); });
        QVERIFY(!described.ok());
        QVERIFY(described.errors().first().message.contains("older Fugue"));
    }

    void aStoredFugueHelperImageReadsAsTheDefault() {
        QCOMPARE(RunPodSettings::fromInstance(instance({{"image", "ghcr.io/bmaltais/fugue-helper@sha256:abc"}})).image, RunPodSettings::defaultImage());
    }

    // A ready pod whose helper is another build is upgraded, once, and only while no run is going; the new build is remembered.
    void aStaleHelperIsUpgradedOnceWhenNoRunIsGoing() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        QCOMPARE(m_install.calls, 1);
        bool current = false;
        auto fresh = [&] {
            RunPod::Options o = options();
            o.describe = [&current](const SshHost &) {
                Description described;
                described.helperVersion = current ? "10.0.0" : "9.9.9";
                described.engineFork = current ? thisFugueEnginePins().fork : QStringLiteral("old");
                described.engineGgml = current ? thisFugueEnginePins().ggml : QStringLiteral("old");
                return Result<Description>(described);
            };
            o.install = [&current, this](const QString &, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &describe, PairCallbacks) {
                ++m_install.calls;
                current = true;
                PairOutcome outcome;
                outcome.ok = describe(ProviderInstance()).ok();
                return outcome;
            };
            return std::make_unique<RunPod>(instance(), nullptr, o);
        };
        auto adopted = fresh();
        adopted->updateHelper([] { return true; }); // a run is going: nothing
        QTest::qWait(50);
        QCOMPARE(m_install.calls, 1);
        adopted->updateHelper([] { return false; });
        QTRY_COMPARE(loadRunPodState("RunPod", statePath()).helperBuild, QString("10.0.0"));
        QCOMPARE(m_install.calls, 2);
        adopted->updateHelper([] { return false; }); // once per pod in a process
        QTest::qWait(50);
        QCOMPARE(m_install.calls, 2);
    }

    // #1011: the pod's helper is of another engine build than the record says (another Fugue updated it): the recorded add-on verdict was
    // the old helper's, so it is cleared and read again at the next look. The version is not compared (dev builds share one), and a record
    // from before engines were recorded is not judged.
    void aHelperOfAnotherEngineBuildClearsTheRecordedAddon() {
        QVERIFY(start(*make()).ok());
        const QString ours = thisFugueEnginePins().fork + "/" + thisFugueEnginePins().ggml;
        QCOMPARE(loadRunPodState("RunPod", statePath()).helperEngine, ours); // the start records it
        const auto look = [this] {
            auto adopted = make(); // its describe: this Fugue's engine, version 9.9.9
            adopted->updateHelper([] { return false; });
            QTRY_COMPARE(loadRunPodState("RunPod", statePath()).helperEngine, thisFugueEnginePins().fork + "/" + thisFugueEnginePins().ggml);
        };
        setRecord({{"addon", "installed"}, {"helper_engine", ""}}); // an older record
        look();
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString("installed"));
        setRecord({{"addon", "unusable"}, {"addon_note", "the driver is too old"}, {"helper_engine", "old/old"}});
        look();
        QCOMPARE(loadRunPodState("RunPod", statePath()).addon, QString());
        QCOMPARE(loadRunPodState("RunPod", statePath()).addonNote, QString());
    }

    // The update's new helper has an add-on to install too: it goes in the background as a start's does, and the old state is reset.
    void aHelperUpdateThatDefersTheAddonInstallsItInTheBackground() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        pod->addon()->skip("old state", false);
        bool current = false;
        RunPod::Options o = options();
        o.describe = [&current](const SshHost &) {
            Description described;
            described.helperVersion = current ? "10.0.0" : "9.9.9";
            described.engineFork = current ? thisFugueEnginePins().fork : QStringLiteral("old");
            described.engineGgml = current ? thisFugueEnginePins().ggml : QStringLiteral("old");
            return Result<Description>(described);
        };
        o.install = [&current](const QString &, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &describe, PairCallbacks) {
            current = true;
            PairOutcome outcome;
            outcome.ok = describe(ProviderInstance()).ok();
            PairStep step;
            step.command = "ADDON x";
            step.optional = true;
            outcome.deferred = {step};
            return outcome;
        };
        m_boot.addonCommands.clear();
        auto adopted = std::make_unique<RunPod>(instance(), nullptr, o);
        int settled = 0;
        QObject::connect(adopted.get(), &RunPod::addonSettled, [&settled] { ++settled; });
        adopted->updateHelper([] { return false; });
        QTRY_COMPARE(settled, 1);
        QCOMPARE(adopted->addon()->state(), HostAddon::State::Installed);
        QCOMPARE(m_boot.addonCommands.size(), 1);
    }

    // Finding 2: a run that is queued while the update looks or downloads comes first (the pod's session is the run's own): the update gives way before the
    // switch, is tried again when the queue is empty, and is never cut off once the switch has begun.
    void aRunThatComesFirstStopsTheHelperUpdateBeforeTheSwitch() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        std::atomic<bool> entered{false}, go{false}, sawCancel{false};
        int installs = 0;
        bool current = false, switchFirst = false;
        auto fresh = [&] {
            RunPod::Options o = options();
            o.describe = [&current](const SshHost &) {
                Description described;
                described.helperVersion = current ? "10.0.0" : "9.9.9";
                described.engineFork = current ? thisFugueEnginePins().fork : QStringLiteral("old");
                described.engineGgml = current ? thisFugueEnginePins().ggml : QStringLiteral("old");
                return Result<Description>(described);
            };
            o.install = [&](const QString &, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &describe, PairCallbacks callbacks) {
                ++installs;
                entered = true;
                while (!go)
                    QThread::msleep(2);
                PairOutcome outcome;
                if (switchFirst) { // the switch has begun: a run that comes now waits, it does not cut the update
                    PairStep step;
                    step.title = "Switch to the new program";
                    callbacks.stepStarted(0, step);
                    QThread::msleep(100);
                }
                if (callbacks.cancelled()) {
                    sawCancel = true;
                    return outcome;
                }
                current = true;
                outcome.ok = describe(ProviderInstance()).ok();
                return outcome;
            };
            return std::make_unique<RunPod>(instance(), nullptr, o);
        };
        auto adopted = fresh();
        adopted->updateHelper([] { return false; });
        QTRY_VERIFY(entered.load());
        adopted->updateHelper([] { return true; }); // a run was queued meanwhile (RunQueue::changed)
        go = true;
        QTRY_VERIFY(sawCancel.load());
        QTRY_VERIFY(!adopted->busy());
        QCOMPARE(loadRunPodState("RunPod", statePath()).helperBuild, QString("9.9.9")); // not updated
        // The queue is empty again: the update is tried again, and a run that comes after the switch began does not cut it.
        entered = false;
        go = false;
        sawCancel = false;
        switchFirst = true;
        adopted->updateHelper([] { return false; });
        QTRY_VERIFY(entered.load());
        adopted->updateHelper([] { return true; });
        go = true;
        QTRY_COMPARE(loadRunPodState("RunPod", statePath()).helperBuild, QString("10.0.0"));
        QVERIFY(!sawCancel.load());
        QCOMPARE(installs, 2);
    }

    // Finding 3: RunPod gives a ready pod another ssh address (a restart: the container disk is cleared, the watchdog with it). The new address is
    // taken, the watchdog is no longer claimed, and the status warns that the pod cannot end itself.
    void aPodThatMovedIsNoLongerClaimedToHaveAWatchdog() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        QCOMPARE(loadRunPodState("RunPod", statePath()).watch, QString("ok"));
        QVERIFY(pod->status().value("helper_warning").toString().isEmpty());
        m_fake.sshHost = "10.0.0.77";
        const Result<QJsonObject> refreshed = run([&](RunPod::Done done) { pod->refresh(done); });
        QVERIFY(refreshed.ok());
        const RunPodState moved = loadRunPodState("RunPod", statePath());
        QCOMPARE(moved.sshHost, QString("10.0.0.77"));
        QVERIFY(moved.watch != QString("ok"));
        QVERIFY(refreshed->value("helper_warning").toString().contains("another ssh address"));
        m_fake.sshHost = "10.0.0.9";
    }

    // Finding 5: the watchdog's idle clock starts after the ready timeout, the longest a start can take, so a slow install cannot get the pod ended mid-Start.
    void theWatchdogsIdleClockWaitsForTheLongestStart() {
        RunPod::Options o = options();
        o.readyTimeoutMs = 20 * 60000;
        RunPod pod(instance(), nullptr, o);
        QVERIFY(start(pod).ok());
        QVERIFY2(m_boot.scripts.first().contains(" --grace-s 1200 "), qPrintable(m_boot.scripts.first()));
    }

    // The default describe of a pod (worker thread -> the main thread's SshSession) reaches the helper through fake ssh.
    void theDefaultDescribeHopReachesTheHelperThroughTheSession() {
        auto pod = make();
        QVERIFY(start(*pod).ok());
        const RunPodState ready = loadRunPodState("RunPod", statePath());
        const QString dest = ready.sshUser + "@" + ready.sshHost;
        const QString root = m_dir.filePath("hop");
        QVERIFY(QDir().mkpath(root + "/run") && QDir().mkpath(root + "/rtmp") && QDir().mkpath(root + "/" + dest));
        QVERIFY(QFile::setPermissions(root + "/run", QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        // The script runs the pod's helper path, which a test machine has not: the wrapper puts the fake helper in its place.
        const QString podHelper = runPodSshHostOf("RunPod", ready, keysRoot()).helper;
        const QString wrapper = root + "/ssh-wrapper.sh";
        QFile script(wrapper);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(QStringLiteral("#!/bin/sh\nsed -u \"s#%1#%2#g\" | exec %3 \"$@\"\n").arg(podHelper, QFINDTESTDATA("fake_ssh_helper.sh"), QFINDTESTDATA("fake_ssh.sh")).toUtf8());
        script.close();
        QVERIFY(QFile::setPermissions(wrapper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        FakeHttpServer server;
        const QString socket = root + "/srv.sock";
        QVERIFY(server.listenLocal(socket));
        QFile target(root + "/" + dest + "/target");
        QVERIFY(target.open(QIODevice::WriteOnly));
        target.write(socket.toUtf8());
        target.close();
        server.on("POST", "/fugue/v1/describe", [](const HttpRequest &) {
            const QJsonObject body{{"protocol", 1}, {"engine", "sdcpp"}, {"shares_filesystem", false}, {"backend", "cuda"}, {"capabilities", QJsonArray{"image.generate"}},
                                   {"build", QJsonObject{{"helper", "7.7.7"}, {"fork", thisFugueEnginePins().fork}, {"ggml", thisFugueEnginePins().ggml}}}};
            return HttpResponse{200, QJsonDocument(body).toJson(QJsonDocument::Compact)};
        });
        const QByteArray oldSsh = qgetenv("FUGUE_SSH");
        qputenv("FUGUE_SSH", wrapper.toUtf8());
        qputenv("FAKE_SSH_DIR", root.toUtf8());
        qputenv("XDG_RUNTIME_DIR", (root + "/run").toUtf8());
        qputenv("FUGUE_SSH_REMOTE_TMP", (root + "/rtmp").toUtf8());
        RunPod::Options o = options();
        o.describe = nullptr; // the real one: describeOnPod
        o.install = nullptr;
        o.shell = nullptr;
        RunPod adopted(instance(), nullptr, o);
        adopted.updateHelper([] { return false; });
        QTRY_COMPARE_WITH_TIMEOUT(loadRunPodState("RunPod", statePath()).helperBuild, QString("7.7.7"), 10000);
        SshSession::stopAll();
        qputenv("FUGUE_SSH", oldSsh);
        for (const char *name : {"FAKE_SSH_DIR", "XDG_RUNTIME_DIR", "FUGUE_SSH_REMOTE_TMP"})
            qunsetenv(name);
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
        QVERIFY(text.contains("network volume keeps Fugue's helper"));
        QVERIFY(text.contains("watchdog on the pod"));
        QCOMPARE(got->value().highest, 1.64);
        QVERIFY(hostOf(instance({{"cloud", "COMMUNITY"}, {"volume_id", ""}})).contains("Community"));
        QVERIFY(hostOf(instance()).contains("over ssh"));
        QVERIFY(!hostOf(instance()).contains("Cloudflare"));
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

    // Finding 1a: the process that starts a pod goes away (the window quits, `fugue runpod start` is interrupted) before the bootstrap: the
    // manager's destructor ends the pod at once, so it does not bill until a later reap.
    void aStartThatIsCutShortEndsItsPodWhenItsManagerGoes() {
        m_fake.startingPolls = 100000; // the pod never gets past STARTING: the start is still waiting
        bool called = false;
        {
            auto pod = make();
            pod->start([&](const Result<QJsonObject> &) { called = true; });
            QTRY_COMPARE(loadRunPodState("RunPod", statePath()).state, QString("starting"));
            QCOMPARE(m_fake.actionCalls, 0);
        }
        QCOMPARE(m_fake.actionCalls, 1);
        const RunPodState after = loadRunPodState("RunPod", statePath());
        QCOMPARE(after.state, QString("stopped"));
        QVERIFY(after.podId.isEmpty());
        QVERIFY(!called);
    }

    // Finding 1b: a starting pod records who starts it. Its starter gone (no heartbeat for ownerGoneMs, and no such process) ends it at the next
    // reap, not after the 20 minutes of the ready timeout; a live starter, or a fresh heartbeat, keeps it.
    void aStartingPodWhoseStarterIsGoneIsReapedSoon() {
        const auto write = [&](qint64 pid, int heartbeatAgeSecs) {
            RunPodState s;
            s.state = "starting";
            s.podId = "pod123";
            s.pricePerHour = 0.69;
            s.startedAt = m_time.addSecs(-heartbeatAgeSecs - 10);
            s.lastActivity = s.startedAt;
            s.ownerPid = pid;
            s.heartbeat = m_time.addSecs(-heartbeatAgeSecs);
            QDir().mkpath(QFileInfo(statePath()).path());
            QVERIFY(writeJsonFile(statePath(), QJsonObject{{"RunPod", s.toJson()}}).isEmpty());
        };
        const qint64 gone = 2147483000; // above any pid_max
        const auto reap = [&]() -> QString {
            RunPod::Options o = options();
            o.readyTimeoutMs = 20 * 60000;
            auto pod = std::make_unique<RunPod>(instance(), nullptr, o);
            QString reason;
            bool answered = false;
            pod->reap([&](const QString &why) { reason = why; answered = true; });
            if (!QTest::qWaitFor([&] { return answered; }, 5000))
                return QStringLiteral("no answer");
            return reason;
        };
        write(gone, 60); // the starter was heard of a minute ago
        QCOMPARE(reap(), QString());
        write(QCoreApplication::applicationPid(), 600); // silent for ten minutes, but still a process
        QCOMPARE(reap(), QString());
        QCOMPARE(m_fake.actionCalls, 0);
        write(gone, 240);
        QCOMPARE(reap(), QString("abandoned"));
        QCOMPARE(m_fake.actionCalls, 1);
        // A start in progress writes the heartbeat itself.
        init();
        m_fake.startingPolls = 100000;
        {
            auto pod = make();
            pod->start([](const Result<QJsonObject> &) {});
            QTRY_COMPARE(loadRunPodState("RunPod", statePath()).state, QString("starting"));
            const RunPodState s = loadRunPodState("RunPod", statePath());
            QCOMPARE(s.ownerPid, QCoreApplication::applicationPid());
            QVERIFY(s.heartbeat.isValid());
        }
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
        // The catalog answers; only the create goes to the cutter (Split, below).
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
        RunPod pod(instance({{"gpus", "NVIDIA GeForce RTX 4090"}}), &split, options());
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
        QCOMPARE(RunPod::apiBase(), QString("https://api.runpod.io/v2"));
        qputenv("FUGUE_RUNPOD_API", "http://127.0.0.2:9/v2"); // loopback, but only 127.0.0.1, ::1 and localhost count
        QCOMPARE(RunPod::apiBase(), QString("https://api.runpod.io/v2"));
        qputenv("FUGUE_RUNPOD_API", m_fake.server.origin() + "/v2");
    }
};

QTEST_GUILESS_MAIN(TestRunPod)
#include "test_runpod.moc"
