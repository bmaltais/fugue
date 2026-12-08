#pragma once

// The RunPod provider's pod manager (spec 8.12, epic #735): it rents one GPU pod from a stock RunPod image, waits for its public ssh
// port (ssh.direct), installs Fugue's helper over ssh, and ends the pod again. The jobs then go to that pod through an ssh session as to
// any ssh host (runpod-ssh design in the workbench).
//
// What it does, and what it never does:
//   - Calls only RunPod's REST v2 API (https://api.runpod.io/v2), through an injectable RunPodHttp, with `Authorization: Bearer
//     <key>`. A test replaces the address with a loopback server ($FUGUE_RUNPOD_API, ignored unless the host is loopback).
//   - Keeps the API key in runpod-secrets.json (config folder, 0600), never in providers.json. Each pod has its own ssh key pair and
//     known_hosts in <config>/runpod-pods/<podId>/ (0700). The pod id, its ssh address and what is needed to find the pod again after a
//     restart are in runpod.json in the state folder.
//   - "Stop" ends the pod with RunPod's terminate action and keeps the network volume: a stopped pod can lose its GPU to
//     another renter and then cannot resume (docs.runpod.io/pods/troubleshooting/zero-gpus), so a start always creates a new
//     pod on the same volume. Container disk is lost either way.
//   - Idle and budget are enforced from Fugue's side, by reap(): whoever runs it (the window every 30 s, any `fugue runpod`
//     command) ends a pod that has had no job for `idle_minutes` or has cost its session budget. Between Fugue processes a small
//     watchdog on the pod (runpod_pod_watch.sh, started by the bootstrap) ends it `idle_minutes` after the last ssh session, or at the
//     budget's deadline, with the pod's own RUNPOD_API_KEY.

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include <atomic>
#include <functional>
#include <optional>
#include <memory>

#include "engine/clock.h"
#include "engine/pairing.h"
#include "engine/provider.h"
#include "engine/providers.h"
#include "engine/release_signing.h"
#include "engine/result.h"
#include "engine/runpod_log.h"
#include "engine/ssh_session.h"

class QElapsedTimer;
class QNetworkAccessManager;
class QThread;

namespace fugue {

// The image a pod starts from: Fugue's small pod image (packaging/pod/: Ubuntu, sshd from PUBLIC_KEY, curl, tar, zstd; the helper tarball brings its
// CUDA libraries, the host the driver), at a fixed tag pinned by its digest. Not under ghcr.io/bmaltais/fugue-helper, which reads as unset.
inline const QString kRunPodDefaultImage = QStringLiteral("ghcr.io/bmaltais/fugue-pod:1@sha256:7f656d939e88cae85b80db060dd601fb1d6a3bf769d31af0d11d404d151b2432");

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
    QString image;          // default kRunPodDefaultImage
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
    static QString defaultImage() { return kRunPodDefaultImage; }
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

// The RunPod account key, one for every runpod instance. (A pod's own ssh key pair is a folder, runPodKeysRoot().)
class RunPodSecrets {
public:
    static QString defaultPath(); // <config folder>/runpod-secrets.json
    explicit RunPodSecrets(QString path = defaultPath());
    QString apiKey() const;
    Errors setApiKey(const QString &key); // empty clears it
    // A pod that an older Fugue started kept its helper key here: only the clean-up of it stays.
    Errors clearPodKey(const QString &podId);

private:
    QString m_path;
};

// Which RunPod account an entry's pods bill to: its `account` setting; empty is the default account (the only one for now).
QString runPodAccountOf(const ProviderInstance &instance);
// The API key every RunPod call for `instance` uses. The one place a key is chosen: there is one account and one key for now, so every
// entry gets the same key; with several accounts it gives the entry's account's.
QString runPodKeyFor(const ProviderInstance &instance, const QString &secretsPath = RunPodSecrets::defaultPath());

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
    QString account;         // the account the pod was made with, recorded at the start (empty: the default account; a file from before has none)
    QJsonObject describe;    // the helper's last describe answer: what a stopped pod is placed by
    // How a pod is reached (not secret; the key pair is in runPodKeysRoot()/<podId>/). Empty `transport`: a pod an older Fugue started
    // from the helper image, which this Fugue can only end ("legacy").
    QString transport;       // "ssh"
    QString sshHost;         // ssh.direct.host
    int sshPort = 0;         // ssh.direct.port
    QString sshUser;         // ssh.direct.username
    QString layout;          // "volume" (the helper, models and cache are on the network volume) or "disk"
    QString helperBuild;     // the helper's version once installed
    QString helperEngine;    // its engine build, "<fork>/<ggml>" (Description's pins): what tells two builds apart (dev builds share a version)
    QString watch;           // the pod's watchdog: "ok", "nokey" (it cannot end the pod), "moved" (the pod's address changed: the container may have restarted without it) or ""
    // Who is starting the pod (state "starting" only): the process and the last time it said it still is. A pod whose starter is gone is ended by the next reap.
    qint64 ownerPid = 0;
    QDateTime heartbeat;

    QJsonObject toJson() const;
    static RunPodState fromJson(const QJsonObject &object);
    bool recorded() const { return active() || state == QLatin1String("creating") || !nonce.isEmpty(); } // a pod, or a start that may have made one
    bool active() const { return state == QLatin1String("starting") || state == QLatin1String("ready"); }
};

QString runPodStatePath();
RunPodState loadRunPodState(const QString &instance, const QString &path = runPodStatePath());
// "ssh://<user>@<host>:<port>" of a ready pod that was started over ssh (display text), empty when there is none.
QString runPodAddress(const RunPodState &state);
// Where a pod keeps its ssh key pair and known_hosts: <config folder>/runpod-pods. One folder per pod id (0700).
QString runPodKeysRoot();
// Where the pod's helper, models, cache and state are: on the network volume (/workspace) or on the container disk.
struct RunPodLayout {
    QString lib;       // the helper's folder (PairOptions.libDir; empty: pairing's default)
    QString models;
    QString cache;
    QString stateHome; // XDG_STATE_HOME; empty: the helper's default
};
// `workspace` and `home` are /workspace and /root on a pod; a test gives its own.
RunPodLayout runPodLayout(bool volume, const QString &workspace = QStringLiteral("/workspace"), const QString &home = QStringLiteral("/root"));
// The ssh target of a pod that has `state` (state.sshHost etc.): its destination, port, key pair and known_hosts in keysRoot/<podId>/, the layout
// of runPodLayout and the session's idle time. The destination is empty when the state does not name a valid host. `firstConnect` (the
// bootstrap alone) accepts the pod's host key into its known_hosts; every later connection requires it.
SshHost runPodSshHostOf(const QString &instanceName, const RunPodState &state, const QString &keysRoot = runPodKeysRoot(), bool firstConnect = false);
// The ssh target of the ready pod of this instance (runpod.json and the key folder), or none: no pod, a legacy one, or its key is gone.
std::optional<SshHost> runPodSshHost(const ProviderInstance &instance, const QString &statePath = runPodStatePath(), const QString &keysRoot = runPodKeysRoot());
// A runpod instance whose pod is ready and reachable gets `address` = runPodAddress (display text, and the key of the describe memo) and `pod` = its
// id; no instance gets a key.
QList<ProviderInstance> resolveRunPodInstances(QList<ProviderInstance> instances, const QString &statePath = runPodStatePath(), const QString &keysRoot = runPodKeysRoot());
// A pod an older Fugue started from the helper image is recorded: this Fugue can only end it.
bool runPodIsLegacy(const QString &instanceName, const QString &statePath = runPodStatePath());

// Dollars as people read them: "$0.69".
QString moneyText(double usd);
// What a line of a starting pod's log says of its image: a step of the pull (Pulling, Downloading, Extracting, Pull complete...), the
// container made or started, or nothing of either. Only RunPod's own ("system") lines count.
enum class RunPodPullStage { None, Pull, Container };
RunPodPullStage runPodPullStage(const RunPodLogLine &line);
// The part of a pod's name that belongs to an instance: letters of its name and a short hash of it. Names are fugue-helper-<slug>-<nonce>.
QString runPodSlug(const QString &instanceName);

class RunPod : public QObject {
    Q_OBJECT

public:
    struct Options {
        int pollMs = 3000;                 // between looks at a starting pod
        int readyTimeoutMs = 20 * 60000;   // a pod that is not ready by then (ssh port, bootstrap and install included) is ended (it would bill for nothing)
        int sshDirectTimeoutMs = 120000;   // a RUNNING pod that has no public ssh port this long after the pod's last image pull line is ended (and another made elsewhere)
        int imagePullCeilingMs = 12 * 60000; // ... and one still pulling its image this long after it first ran without a port (inside readyTimeoutMs,
                                             // leaving its last minutes to the bootstrap and the install)
        RunPodLog::TransportFactory logTransport; // the pod's log, read while the port is waited for (null: the Qt one)
        int bootstrapTimeoutMs = 90000;    // sshd may lag behind ssh.direct: a refused connection is tried again every bootstrapRetryMs for this long
        int bootstrapRetryMs = 3000;
        int tickMs = 30000;                // between the idle and budget checks of startReaping()
        int heartbeatMs = 15000;           // a start in progress writes its heartbeat this often
        int ownerGoneMs = 180000;          // a starting pod whose starter has no heartbeat for this long and is no longer a process is ended by reap()
        int quitEndMs = 5000;              // ~RunPod waits at most this long for RunPod to end a pod that is still starting
        QString statePath = runPodStatePath();
        QString secretsPath = RunPodSecrets::defaultPath();
        QString keysRoot = runPodKeysRoot();
        QString workspace = QStringLiteral("/workspace"); // the network volume's mount on the pod, and the pod's home (tests: scratch folders)
        QString home = QStringLiteral("/root");
        Clock clock;
        // Seams (all blocking, called on a worker thread; empty: the real one).
        std::function<Result<SignedRelease>()> helperSource;                                    // the verified prebuilt helper; refuses the start when there is none
        std::function<std::unique_ptr<RemoteShell>(const SshHost &, std::function<bool()>)> shell; // ssh to the pod
        std::function<PairOutcome(const QString &podId, const PairOptions &, RemoteShell &, const std::function<Result<Description>(const ProviderInstance &)> &describe, PairCallbacks)> install; // runPodInstall
        std::function<Result<Description>(const SshHost &)> describe; // the helper on the pod answers, through a session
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
    // Ends the pod when it has been idle too long or its budget is spent. `done` gets the reason, empty when it is left running. A helper
    // update going on the pod, in this process or another live one on this computer (its PairHostLock), is not idle,
    // unless its lock is older than the holder's cap (a stuck holder).
    void reap(std::function<void(const QString &reason)> done);
    // reap() every tickMs.
    void startReaping();

    // A ready pod whose helper is another build than this Fugue's is upgraded over ssh (runPodInstall), only while `busy()` is false (no run
    // going or waiting), once per pod in this process; its session restarts as part of the check. Quiet otherwise (progress() says what happened).
    void updateHelper(const std::function<bool()> &busy);

    // A job started or is going: the idle time counts from now (at most one write in 5 s).
    void touch();

    // {instance, state, pod_id, gpu, gpu_id, price_per_hour, elapsed_s, cost_usd, budget_usd, idle_minutes, idle_in_s (a ready pod whose idle
    // stop counts down only), address, volume_id, image, end_reason, last_cost_usd}. Read from the state file at the clock's now.
    QJsonObject status() const;
    // The same from the state file as the caller read it (`file`: readJsonObject of options' statePath), so a caller that shows every
    // entry each second reads it once.
    QJsonObject status(const Result<QJsonObject> &file) const;
    // The words before a start: the GPU, its price, "billed per second", and that RunPod needs an hour of credit.
    QString costNotice(double pricePerHour) const;

    // The API's URL (RunPod's, or $FUGUE_RUNPOD_API at a loopback host).
    static QString apiBase();

    const ProviderInstance &instance() const { return m_instance; }
    // The key this manager's RunPod calls carry: runPodKeyFor its instance, with the account the state records while a pod is recorded
    // (the pod is ended with the key of the account that made it), else the entry's `account` setting.
    QString apiKey() const;
    // The settings changed (providers.json was saved): the next start uses them. A pod that is up keeps what it started with.
    void setInstance(const ProviderInstance &instance);
    bool busy() const { return m_busy; }

signals:
    void progress(const QString &line);
    // A download's progress line (download_progress.h): each one replaces the last, until the next progress() line.
    void progressInPlace(const QString &line);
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
    bool updatingWithinCap() const;
    double costOf(const RunPodState &state) const;
    void beginCreate(std::shared_ptr<Attempt> attempt);
    void create(std::shared_ptr<Attempt> attempt);
    void created(std::shared_ptr<Attempt> attempt, const QJsonObject &pod);
    void adopt(const RunPodState &state, Done done);
    void waitUntilReady(const QString &podId, std::shared_ptr<Attempt> attempt, Done done);
    struct PortWait;
    void watchImagePull(const QString &podId, std::shared_ptr<PortWait> wait);
    void provision(const QString &podId, std::shared_ptr<Attempt> attempt, const QString &user, const QString &host, int port, Done done, std::shared_ptr<QElapsedTimer> clock);
    void preflight(std::shared_ptr<Attempt> attempt, std::function<void(const Result<QJsonObject> &)> next);
    void startWorker(std::function<void()> work);
    void pruneKeyFolders();
    void beat();
    void endStartingPod();
    void ended(const RunPodState &old, const QString &reason);

    ProviderInstance m_instance;
    RunPodSettings m_settings;
    RunPodHttp *m_http = nullptr;
    std::unique_ptr<RunPodHttp> m_ownHttp;
    Options m_options;
    bool m_busy = false;
    QTimer m_tick;
    QDateTime m_touched;
    std::shared_ptr<std::atomic<bool>> m_cancel = std::make_shared<std::atomic<bool>>(false); // set by the destructor: workers stop
    std::shared_ptr<std::atomic<bool>> m_provisionStop = std::make_shared<std::atomic<bool>>(false); // set when the pod ends: the install on it stops
    QList<QThread *> m_workers;
    QSet<QString> m_helperChecked; // pod ids whose helper was looked at in this process
    bool m_updating = false;
    QDateTime m_updateStarted;           // when m_updating began (updatingWithinCap)
    std::function<bool()> m_updateBusy; // updateHelper's last `busy`, to ask again at the tick
    bool m_updateWaits = false;          // updateHelper gave way to an install that holds the pod: the tick asks again
    std::shared_ptr<std::atomic<bool>> m_runsBusyNow = std::make_shared<std::atomic<bool>>(true); // the last answer of updateHelper's `busy`
    bool m_closing = false;    // ~RunPod is ending a pod that is still starting: nothing else begins
    QTimer m_beat;             // the heartbeat of a start in progress
    std::shared_ptr<std::function<void()>> m_waitStep; // the wait for a starting pod
    std::unique_ptr<RunPodLog> m_pullLog;              // the starting pod's log while its port is waited for: image pull lines keep the wait going
};

} // namespace fugue
