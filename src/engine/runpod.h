#pragma once

// The RunPod provider's pod manager (spec 8.12, epic #735): it rents one GPU pod that runs the
// fugue-helper image, waits until the helper answers through RunPod's https proxy, and ends the pod again. The jobs then go to
// that pod as to any paired fugue-helper (remote_helper_provider.h).
//
// What it does, and what it never does:
//   - Calls only RunPod's REST v2 API (https://api.runpod.io/v2), through an injectable RunPodHttp, with `Authorization: Bearer
//     <key>`, and the helper's own address (https://<podId>-8765.proxy.runpod.net) with the pod's key. A test replaces both
//     addresses with a loopback server ($FUGUE_RUNPOD_API, $FUGUE_RUNPOD_PROXY; ignored unless the host is loopback).
//   - Keeps the API key and each pod's helper key in runpod-secrets.json (config folder, 0600), never in providers.json. The
//     pod id and what is needed to find the pod again after a restart are in runpod.json in the state folder.
//   - "Stop" ends the pod with RunPod's terminate action and keeps the network volume: a stopped pod can lose its GPU to
//     another renter and then cannot resume (docs.runpod.io/pods/troubleshooting/zero-gpus), so a start always creates a new
//     pod on the same volume. Container disk is lost either way.
//   - Idle and budget are enforced from Fugue's side, by reap(): whoever runs it (the window every 30 s, any `fugue runpod`
//     command) ends a pod that has had no job for `idle_minutes` or has cost its session budget. Between Fugue processes the
//     pod's own helper ends it after FUGUE_HELPER_IDLE_MINUTES (15) idle minutes, when RunPod gives the pod RUNPOD_API_KEY and
//     RUNPOD_POD_ID (packaging/docker/helper-entrypoint.sh, `--idle-terminate-minutes`).

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <optional>
#include <memory>

#include "engine/clock.h"
#include "engine/provider.h"
#include "engine/providers.h"
#include "engine/result.h"

class QNetworkAccessManager;

namespace fugue {

constexpr int kRunPodHelperPort = 8765;

struct RunPodReply {
    int status = 0; // 0: nothing answered
    QByteArray body;
    QString error;
};

// One HTTP call. A test gives its own (or leaves the Qt one and a loopback server).
class RunPodHttp {
public:
    using Done = std::function<void(const RunPodReply &)>;
    virtual ~RunPodHttp() = default;
    virtual void send(const QByteArray &method, const QUrl &url, const QByteArray &body, const QByteArray &bearer, Done done) = 0;
};
// What RunPod says about a failed reply: the `detail` of its problem+json, else `title`, else the start of the body.
QString runPodDetail(const RunPodReply &reply);
// The Qt one: https only (or loopback), no redirect followed, 30 s without an answer is status 0.
std::unique_ptr<RunPodHttp> makeRunPodHttp();

// What an instance's providers.json entry says (every field optional).
struct RunPodSettings {
    QString image;          // default ghcr.io/bmaltais/fugue-helper:<this Fugue's version>
    QStringList gpus;       // GPU type ids, in order of preference
    QString cloud = QStringLiteral("SECURE");
    QString volumeId;       // a network volume, mounted at /workspace
    QString dataCenter;     // the volume's data center (the pod must be placed there)
    int containerDiskGb = 40;
    int idleMinutes = 10;
    double budgetUsd = 2;   // per session; 0 is none (a default that caps a session that never goes idle; spec 8.12)

    // Why these settings cannot start a pod (a volume on the COMMUNITY cloud, a volume with no data center); empty when they can.
    QString problem() const;

    static RunPodSettings fromInstance(const ProviderInstance &instance);
    // A release build: ghcr.io/bmaltais/fugue-helper:v<version> (the tag the image workflow pushes for a release tag); a development build: :main.
    // Never :latest. `release` and `version` are given for tests; the no-argument form reads this build's.
    static QString defaultImage();
    static QString defaultImage(bool release, const QString &version);
};

struct RunPodGpu {
    QString id;
    QString name;
    int memoryGb = 0;
    double pricePerHour = 0; // USD for one GPU in the asked cloud
    QString availability;    // NONE, LOW, MEDIUM, HIGH or empty
};

// What one data center says about a GPU type (listDataCenters, include=GPU_AVAILABILITY).
struct RunPodGpuStock {
    QString id;
    QString name;
    QString availability; // NONE, LOW, MEDIUM or HIGH
};

// One RunPod data center (spec 8.12; GET /v2/catalog/datacenters, operationId listDataCenters).
struct RunPodDataCenter {
    QString id;                       // EU-RO-1: what `datacenter` and dataCenterIds hold
    QString name;                     // "EU Romania 1"
    QString region;                   // NORTH_AMERICA, EUROPE, ... as RunPod says it
    QStringList compliance;
    QStringList networkVolumeTypes;   // STANDARD, HIGH_PERFORMANCE; empty: no network volumes here
    bool globalNetwork = false;
    bool hasStock = false;            // the answer carried a gpuAvailability array; without one the stock is unknown, never "none" (a start never refuses on stock)
    QList<RunPodGpuStock> gpus;

    bool supportsVolumes() const { return !networkVolumeTypes.isEmpty(); }
    // The stock of GPU type `gpuId` here: NONE when the array does not list it; empty when the answer had no array (unknown).
    QString stockOf(const QString &gpuId) const;
    // "Europe", "North America": the region as words.
    QString regionText() const;
};
// The data center with this id (case-insensitive), or null.
const RunPodDataCenter *findDataCenter(const QList<RunPodDataCenter> &list, const QString &id);
// The catalog's GPUs with their availability as data center `dc` has it (null: the global catalog as it is).
QList<RunPodGpu> gpusAt(QList<RunPodGpu> catalog, const RunPodDataCenter *dc);
// The GPU ids of `wanted` that `dc` has no stock of (availability NONE, or not listed in its array); empty for a null data center or one with no array.
// A start only moves these last; it never refuses on them.
QStringList outOfStock(const RunPodDataCenter *dc, const QStringList &wanted);

// The keys. One RunPod account key for every runpod instance; one helper key per pod.
class RunPodSecrets {
public:
    static QString defaultPath(); // <config folder>/runpod-secrets.json
    explicit RunPodSecrets(QString path = defaultPath());
    QString apiKey() const;
    Errors setApiKey(const QString &key); // empty clears it
    QString podKey(const QString &podId) const;
    Errors setPodKey(const QString &podId, const QString &key);
    Errors clearPodKey(const QString &podId);

private:
    QString m_path;
};

// The GPUs a start would try, in order, each with the catalog's price per hour; what the person is asked about and says yes to.
struct RunPodQuote {
    QList<RunPodGpu> gpus;
    double highest = 0;
    QString text; // the whole question
};
// The GPU a new instance starts with (the window fills it in once the catalog answers, and the picker's Recommended): the cheapest
// priced one with at least `minGb` that RunPod does not say is gone (availability NONE), else the cheapest priced one; empty when
// nothing has a price.
QString defaultRunPodGpu(const QList<RunPodGpu> &catalog, int minGb = 24);

// Refuses (usage) a GPU the catalog has no price for, none chosen, or a budget under six minutes of the dearest GPU.
Result<RunPodQuote> makeRunPodQuote(const RunPodSettings &settings, const QList<RunPodGpu> &catalog);

// What is kept of a pod, by instance name, in <state folder>/runpod.json.
struct RunPodState {
    QString state; // "" (never started), "starting", "ready", "stopped"
    QString nonce;           // the intent of a start: the pod is named after it, so a pod the answer never reached can be found
    QString podId;
    QString gpuId;
    QString gpuName;
    double pricePerHour = 0;
    QDateTime startedAt;
    QDateTime lastActivity;
    QDateTime endedAt;       // when the last pod ended
    double budgetUsd = 0;    // the session's, as it was at the start
    int idleMinutes = 10;
    QString volumeId;
    QString endReason;       // "idle", "budget", "stopped", "terminated", "lost"
    double lastCostUsd = 0;  // what the last session cost
    QJsonObject describe;    // the helper's last describe answer: what a stopped pod is placed by

    QJsonObject toJson() const;
    static RunPodState fromJson(const QJsonObject &object);
    bool recorded() const { return active() || state == QLatin1String("creating") || !nonce.isEmpty(); } // a pod, or a start that may have made one
    bool active() const { return state == QLatin1String("starting") || state == QLatin1String("ready"); }
};

QString runPodStatePath();
RunPodState loadRunPodState(const QString &instance, const QString &path = runPodStatePath());
// The address a ready pod's helper answers at, empty when there is none.
QString runPodAddress(const RunPodState &state);
// A providers.json list where each `runpod` instance that has a ready pod carries its helper's address and key, so the rest of Fugue
// takes it for a paired fugue-helper (isPairedHelper). Other instances are returned as they are.
QList<ProviderInstance> resolveRunPodInstances(QList<ProviderInstance> instances, const QString &statePath = runPodStatePath(),
                                               const RunPodSecrets &secrets = RunPodSecrets());

// Dollars as people read them: "$0.69".
QString moneyText(double usd);
// The part of a pod's name that belongs to an instance: letters of its name and a short hash of it. Names are fugue-helper-<slug>-<nonce>.
QString runPodSlug(const QString &instanceName);

class RunPod : public QObject {
    Q_OBJECT

public:
    struct Options {
        int pollMs = 3000;                 // between looks at a starting pod
        int readyTimeoutMs = 20 * 60000;   // a pod that is not answering by then is ended (it would bill for nothing)
        int tickMs = 30000;                // between the idle and budget checks of startReaping()
        QString statePath = runPodStatePath();
        QString secretsPath = RunPodSecrets::defaultPath();
        Clock clock;
    };

    // `http` is kept by the caller (or null: the Qt one).
    explicit RunPod(const ProviderInstance &instance, RunPodHttp *http = nullptr, QObject *parent = nullptr);
    RunPod(const ProviderInstance &instance, RunPodHttp *http, Options options, QObject *parent = nullptr);
    ~RunPod() override;

    using Done = std::function<void(const Result<QJsonObject> &)>;

    // The GPU types of the instance's cloud with VRAM and price, cheapest first. Needs the API key.
    void gpus(std::function<void(const Result<QList<RunPodGpu>> &)> done);
    // The data centers with their per-GPU stock, by name, region, compliance and network volume types. Needs the API key.
    void dataCenters(std::function<void(const Result<QList<RunPodDataCenter>> &)> done);
    // Makes a network volume (10 to 4096 GB) and answers its id and data center.
    void createVolume(int sizeGb, const QString &dataCenter, Done done);

    // Rents the pod and waits until its helper answers. Starts nothing when one is already there (it is adopted). Progress is a line
    // per step (progress()). `done` gets status().
    // `shown`: the question the person said yes to; a fresh quote that differs refuses the start.
    void start(Done done, std::optional<RunPodQuote> shown = std::nullopt);
    // Ends every pod named after a start that was never settled, and frees the instance of a start that died.
    void cleanUp(Done done);
    // The question before a start, from the catalog as it is now.
    void quote(std::function<void(const Result<RunPodQuote> &)> done);
    // The fugue-helper-* pods on the account that this Fugue does not record: {"pods": [{id, name, status}]}.
    void strays(Done done);
    // Ends a pod by id (one `strays` listed).
    void terminateId(const QString &podId, Done done);
    // Why runpod.json cannot be written (it does not read): empty when it can. A copy of it is kept beside it.
    QString stateProblem() const;
    // Ends the pod (RunPod's terminate), keeping the volume. `reason`: "stopped", "idle", "budget", "terminated".
    void stop(Done done, const QString &reason = QStringLiteral("stopped"));
    // The same, for a pod this Fugue does not remember too: asks RunPod to end the pod the state names and forgets it, and a pod
    // RunPod no longer knows is no failure.
    void terminate(Done done);
    // Looks at a pod a restart found: still there, or gone. A pod that is gone is forgotten.
    void refresh(Done done);
    // Ends the pod when it has been idle too long or its budget is spent. `done` gets the reason, empty when it is left running.
    void reap(std::function<void(const QString &reason)> done);
    // reap() every tickMs.
    void startReaping();

    // A job started or is going: the idle time counts from now (at most one write in 5 s).
    void touch();

    // {instance, state, pod_id, gpu, gpu_id, price_per_hour, elapsed_s, cost_usd, budget_usd, idle_minutes, idle_in_s, address, volume_id,
    // image, end_reason, last_cost_usd}. Read from the state file at the clock's now.
    QJsonObject status() const;
    // The words before a start: the GPU, its price, "billed per second", and that RunPod needs an hour of credit.
    QString costNotice(double pricePerHour) const;

    // The URLs: the API's (RunPod's, or $FUGUE_RUNPOD_API at a loopback host) and a pod's helper.
    static QString apiBase();
    static QString proxyAddress(const QString &podId);

    const ProviderInstance &instance() const { return m_instance; }
    // The settings changed (providers.json was saved): the next start uses them. A pod that is up keeps what it started with.
    void setInstance(const ProviderInstance &instance);
    bool busy() const { return m_busy; }

signals:
    void progress(const QString &line);
    void changed(); // the state file changed

private:
    struct Attempt;
    void listPods(std::function<void(const QString &error, const QJsonArray &pods)> done);
    void listPodsPage(const QString &cursor, const QJsonArray &sofar, int page, std::function<void(const QString &, const QJsonArray &)> done);
    void api(const QByteArray &method, const QString &path, const QByteArray &body, RunPodHttp::Done done);
    void finish(Done done, const Result<QJsonObject> &result);
    Result<QJsonObject> failure(const QString &code, const QString &message, const QString &hint = {}) const;
    Result<QJsonObject> keyMissing() const;
    RunPodState state() const;
    bool save(const RunPodState &state);
    void giveUp(std::shared_ptr<Attempt> attempt, const Result<QJsonObject> &why, bool keepNonce = false);
    void sweep(const QString &keepId, std::function<void(bool)> done);
    bool update(const std::function<bool(RunPodState &)> &change);
    void findPod(std::shared_ptr<Attempt> attempt, int tries, const QString &why);
    QDateTime now() const;
    double costOf(const RunPodState &state) const;
    void create(std::shared_ptr<Attempt> attempt);
    void created(std::shared_ptr<Attempt> attempt, const QJsonObject &pod);
    void adopt(const RunPodState &state, Done done);
    void waitUntilReady(const QString &podId, const QString &podKey, Done done);
    void probeHelper(const QString &podId, const QString &podKey, std::function<void(bool, const QJsonObject &)> answered);
    void ended(const RunPodState &old, const QString &reason);

    ProviderInstance m_instance;
    RunPodSettings m_settings;
    RunPodHttp *m_http = nullptr;
    std::unique_ptr<RunPodHttp> m_ownHttp;
    Options m_options;
    bool m_busy = false;
    QTimer m_tick;
    QDateTime m_touched;
    QString m_helperWarning; // what the pod's own helper says in describe about its idle stop failing (idle_stop.failed); empty when fine
    std::shared_ptr<std::function<void()>> m_waitStep; // the wait for a starting pod
};

} // namespace fugue
