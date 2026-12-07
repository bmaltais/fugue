#pragma once

// The window's runs (spec 9.8: "The window runs its own runs"), off the UI thread.
//
// RunService is the window's end of the engine. It owns one thread, the run thread, and
// everything a run touches lives there: its own Registry (node types, filled again after a
// reloadNodeTypes(), and the provider instances read again at each run's turn, as a
// `fugue __worker` does; an instance that has not changed keeps its provider, so the helper
// and the models it holds stay between runs, spec 9.3), the kernels, the
// result cache and file-hash memo (cli::Process), the Run objects and the engine lock. The UI
// thread only hands over a copy of the document and gets events back, so nothing it does
// waits on compiling, hashing, moving outputs into the store, a provider or the queue.
//
// A run started here goes through the same steps as `fugue run`: compile (with "run to
// here" as CompileOptions::target), a run folder (compiled.json, workflow.json, run.json,
// run.queued), an entry in the queue the window shares with every CLI worker
// (Queue::enqueueForThisProcess: live while the window lives), its turn (first in the queue
// and the engine lock, looked at every 50 ms on the run thread), then the scheduler's Run.
// A run that does not compile never gets a folder, like `fugue run`: it ends at once with a
// run.done whose errors are the compiler's.
//
// Video and audio results get {"label": "Video · 0:04", "width"?, "height"?} in place of a
// thumbnail, and a result with a file (Save Image's) also "file": its file name.
//
// Events come back as event(run, {...}) on the UI thread: the scheduler's (9.4), plus the
// run.queued and run.done of runs that never reached the scheduler. node.done, node.cached
// and node.preview also carry "thumbnails": {<output name>: {"url", "width", "height"}} for
// each image they hold (`shown.value` for a sink): a copy at most 512 px wide, made once
// per image on the run thread and kept under the thumbnail folder by content hash, so the
// canvas loads a small file (file:// URL) and never decodes a full-size result.
//
// check() is `fugue validate`'s view of the nodes (10.3) for the canvas: cached, stale,
// frozen or skipped, by path id, made on the run thread while no run is active (checkGraph
// waits on providers with an event loop of its own, which must not run inside a run), the
// latest request only. A check gives way to runs: one asked for, or a waiting one whose turn
// in the queue comes, ends it at once (a paired host's describe can take its whole transfer
// timeout), and it is made again once no run is active.
//
// Cancel (9.6): a waiting run leaves the queue and ends as cancelled; an active one is
// cancelled cooperatively. `fugue runs cancel` reaches an active window run through the run
// folder (RunFolder::requestCancel), which the run thread looks at while it runs.
//
// Lanes (spec 9.2, 9.8, #849). The thread above is the local lane's: this computer's GPU, `engine.lock`, the checks, the questions
// before a run and everything that is asked of a host. A run that asks for it (RunRequest::lanes) and whose nodes are all placed on one
// RunPod instance or one paired helper (laneInstanceFor, the CLI's own classifier, asked after the questions) is handed to that instance's
// lane thread, made when first needed: a RunThread of its own, with its own registry, providers, resident models, result cache,
// lane lock and hold of the result store. It starts and ends while a run of the local lane goes, and never checks. A lane thread
// is the same class as the local one, which asserts where only the local lane may go.
// Cancel reaches every thread (the one that has the run ends it), and one that comes before the hand-over is kept and applied behind it, so
// it is never lost. A run with a `serial` key waits, unqueued, while an earlier run with the same key is in another lane (or in none yet),
// so a tab never has two runs going. reloadNodeTypes() reaches every thread; closing the window cancels every lane and then waits.

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>

#include <functional>
#include <optional>

#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/error.h"
#include "engine/file_roots.h"
#include "engine/host_availability.h"
#include "engine/host_downloads.h"
#include "engine/node_kernel.h"
#include "engine/registry.h"

class QThread;

namespace fugue {

class RunThread;

// Where a window's runs keep their files and how its registry is filled. The defaults are
// the user's folders (spec 1.4); tests point every path into a temporary folder.
struct RunSetup {
    std::function<void(Registry &)> addNodeTypes;
    std::function<void(Kernels &)> addKernels;
    // Puts the provider instances into a registry, on the run thread (providers are QObjects
    // that answer through its event loop). Default: cli::registerProviders (providers.json).
    std::function<Errors(Registry &)> registerProviders;
    // The canvas last used in a Canvas view, from any thread (canvas/active_canvas.h); a Canvas Region with no
    // canvas chosen reads it (#246). None: the newest canvas of the root.
    std::function<QString()> activeCanvas;
    QString runsRoot;     // default RunFolder::defaultRoot()
    QString queueDir;     // default Queue::defaultDir()
    QString lockPath;     // default Queue::defaultLockPath()
    QString cacheRoot;    // default ResultCache::defaultRoot()
    QString hashesPath;   // default FileHashes::defaultPath()
    QString trustPath;    // default TrustStore::defaultPath(): the packs the user allowed (6.7)
    QString consentPath;  // default RemoteConsent::defaultPath(): the off-machine services the user allowed (8.2, #404)
    QString spendPath;    // default SpendLedger::defaultPath(): what each paid service has cost this month (8.10, #403 part 4)
    QString thumbnailDir; // default <cache>/thumbnails
    // The file roots of 13.6 the runs are held to; none: not limited (spec Appendix A, #19).
    std::optional<FileRoots> roots;
    // Download on run (spec 8.3), for tests: what a placed node's host has (default the kept lists of its helpers), where a model's source is
    // found (default defaultSourceLookup: the workflow, the catalogs, the templates) and how a host fetches a file (default fetchOnHost).
    HostHasFn hostHas;
    std::function<SourceLookup(const Registry *, const QJsonArray &documentModels)> sourceLookup;
    FetchHostFn fetchOnHost;
    UploadHostFn uploadOnHost; // how a file of this computer is sent to a host that has no source for it (#756; default uploadOnHost)
    // How long closing the window waits for fetches to stop (they ask their host to, and a host that does not answer is left behind).
    int downloadStopWaitMs = 5000;
    // A host's file a run reads by name and size before the host hashed it (#814): the kept lists and uses (default HostModelCache::shared()),
    // how a host is asked to hash named files (default requestHostHashes, which keeps the reply there) and how often it is asked again
    // until each file is hashed.
    HostModelCache *hostModels = nullptr;
    std::function<void(const ProviderInstance &, const QStringList &names, const std::function<void(bool answered)> &done)> askToHash;
    int verifyIntervalMs = 20000;
    // Run folders and the result store are collected (10.5) at most once an hour, as the
    // CLI worker does; off in tests, whose folders are temporary.
    bool collectGarbage = true;
    // For tests, called on the window's thread as a run is on its way to its lane, before the lane has it: a Cancel that comes now is the
    // one that must not be lost.
    std::function<void(const QString &run)> beforeHandOver;
    // For tests, called on each run thread (the local one and every lane's) as the window closes, before its run is ended: a thread that takes
    // time to wind down (a kernel that does not stop at once) shows whether the threads close side by side or one after the other.
    std::function<void()> duringShutdown;
};

struct RunRequest {
    Document document;
    QString id; // the run's id, when its caller already said it (newRunId()); empty: a new one
    QString workflow; // the file it came from, absolute, or empty for an unsaved one
    QString target;   // "run to here": the path id to stop at, or empty
    QString entered;  // the group instance the canvas shows, as a path id: its sinks work (5.5)
    QString pauses;   // CompileOptions::pauses: a check after a Continue uses its answers ("stored")
    QString from;     // "run from here": the path id to start at (CompileOptions::from)
    QList<InputOverride> overrides; // values for single inputs of single group instances (CompileOptions::overrides)
    bool first = false; // ahead of the waiting runs ("run first")
    // A live preview: it starts without the pre-run placement check (a placed target that is down fails its node with the reason), so a
    // start never waits seconds on a host that does not answer.
    bool live = false;
    // Path ids whose pictures this run does not make (#263): the canvas shows none for them.
    QSet<QString> noPictures;
    // The run may go in the lane of one RunPod instance or paired helper, when all its nodes are placed there (spec 9.2). A canvas action
    // and a live preview leave it false: they stay on this computer.
    bool lanes = false;
    // The runs of one key (the tab's id) never go at once: a run is not queued while an earlier run of its key is in another lane, or
    // not placed in one yet; it waits (deferred), and Cancel, "run first" and closing the window work on it as on a queued one. Empty: no key.
    QString serial;
    // The paid services whose monthly budget the person said this run may go past, and those it may send a node nobody can price to (the
    // question's "Run anyway", #403 part 4: the kinds it asked), by instance name. For this run alone.
    QStringList overBudget;
    QStringList unpricedBudget;
    // The runs of one click of Run are a batch: alike, so one question about the month's budget covers them and the figure it shows is theirs
    // together (`batchRuns` of them). A run that is not of one leaves it empty.
    QString batch;
    int batchRuns = 1;
    // This computer's Run AI nodes on as it was at Run (#941): start() reads it when unset, and every compile of the run uses it, so a
    // setting changed while a question is open moves no run the person said yes to.
    std::optional<ComputerRunOn> computer;
};

// A copy of the image a result handle names (its "path", "hash"), at most 512 wide, in `dir`, made once per content: {"url", "width", "height",
// "source"}, or {} when the file cannot be read. Every thread of the window makes thumbnails (each lane's does), so two may make the same one at
// once; the file is written under a name of its own and renamed. Exposed for tests.
QJsonObject runThumbnailOf(const QJsonObject &handle, const QString &dir);

class RunService : public QObject {
    Q_OBJECT

public:
    explicit RunService(RunSetup setup, QObject *parent = nullptr);
    // Cancels what is running, waits for it to end (at most a few seconds, then ends its
    // folder as cancelled), and stops the run thread.
    ~RunService() override;

    // Starts a run and returns its id at once; everything else happens on the run thread.
    QString start(const RunRequest &request);
    void cancel(const QString &run);
    // The person's answer to remoteConsentNeeded for a run: yes keeps it (per instance) and the run goes on, no cancels the run.
    // `revision` is the one remoteConsentNeeded gave: a yes for a question that has changed since starts nothing and asks again.
    void answerRemote(const QString &run, bool allow, int revision);
    // The person's answer to budgetQuestionNeeded: yes lets the run (and the runs that joined the question) go past what was asked, for that run
    // alone; no cancels it. `revision` is the one budgetQuestionNeeded gave: a yes for a question that has widened since starts nothing and asks again.
    void answerBudget(const QString &run, bool allow, int revision);
    // The person's answer to hostDownloadsNeeded for a run: yes has the hosts fetch the models (progress comes as `run.downloading` events
    // of each run of the question) and then starts the runs, no (or a cancel while they download) stops the fetches and ends the runs as
    // cancelled. A yes for a question that is not the lead's, or that cannot be downloaded (a model with no source), does nothing.
    // `remember` (a yes only, #997): "Always use the host's copy": the host files the question offered to use are kept per host and file with
    // the remembered consents, and later runs do not ask about them.
    void answerHostDownloads(const QString &run, bool allow, int revision, bool remember = false);
    // The person's answer to addonQuestionNeeded for a run: yes installs the ONNX CUDA add-on on the host that lacks it (a node of the run waits
    // for it), no fails the nodes that need it. A run that ends first drops the question.
    void answerAddon(const QString &run, bool allow);
    // The version of model `item` (its place among the models of the question) the person chose in the question of `run`: the plan changes,
    // and hostDownloadsNeeded says it again with a newer revision. Nothing started is changed.
    void chooseHostDownloadVariant(const QString &run, int item, int variant);
    // The state of every node, answered by checked() with the same ticket. A newer request
    // replaces one not made yet.
    void check(const RunRequest &request, int ticket);

    // A thumbnail of the image file at `path` (a Load Image's input, before any run), made on
    // the run thread like a result's (cached by path, time and size) and answered by
    // filePreviewed() with the same token: {"url", "width", "height"}, or {"missing": true}
    // for a file that is gone, unreadable, not an image or outside the runs' file roots. With `video` (a Load Video's input) the
    // file is probed instead and answered as a video result's player is: {"type": "video", "mediaPath", "frames", "fps", ...}.
    void previewFile(const QString &token, const QString &path, bool video = false);

    // The results of a finished run again, answered by event() with the run's own id: its node
    // and run.done events from the run folder (see RunThread::replay).
    void replay(const QString &run);
    // The folder the run folders are in (RunSetup::runsRoot, else the user's): what History and the App view's takes read.
    QString runsRoot() const { return m_runsRoot; }
    // The result cache's folder (RunSetup::cacheRoot, else the user's): the open documents hold their frozen results there (engine/freeze.h).
    QString cacheRoot() const { return m_cacheRoot; }

    // Tests; blocks on the run thread. How many runs wait on the download question or on their downloads.
    int downloadingRuns() const;
    // Tests; blocks on the run thread. How many runs wait on an off-machine question or a monthly budget's (the runs a yes or a no will answer).
    int askedRuns() const;
    // A run held back for an earlier run of its tab (RunRequest::serial) has no queue entry: the Queue area lists it from here
    // (the `run.held` event; it is dropped at the run's `run.queued`, `run.started` or `run.done`). `lane`: "local" or the instance's name.
    struct HeldRun {
        QString run;
        QString workflow;
        QString lane;
        qint64 since = 0; // ms since the epoch
    };
    QList<HeldRun> heldRuns() const { return m_held; }
    bool isHeld(const QString &run) const;
    // "Run first" of a held run: when it is let go it is queued ahead of the waiting runs of its lane.
    void runFirst(const QString &run);

    // Tests; blocks on the run thread. How many runs are held back, unqueued, for an earlier run of their tab (RunRequest::serial).
    int deferredRuns() const;

    // Calls `call` on the run thread and waits for it (tests: a FakeProvider lives there).
    void onRunThread(const std::function<void()> &call);
    // The same on the lane thread of `instance`; false (and `call` not called) when that lane has no thread yet. Tests.
    bool onLaneThread(const QString &instance, const std::function<void()> &call);
    // The instances that have a lane thread now. Tests.
    QStringList laneThreads() const;

    // The packs changed (#70): the run thread fills its registries again (RunSetup::addNodeTypes)
    // before it next uses each, never under a run or a check in flight. The next compile (a run
    // started, a check) takes the new types, and the next run to start runs them, so an updated
    // command node runs its new files. A run already waiting keeps what it was compiled to.
    // Takes effect when this returns (the count is atomic, not queued behind a start under way, #223).
    void reloadNodeTypes();

signals:
    void event(const QString &run, const QJsonObject &event);
    // nodes: {<path id>: {"state", "reason"?, "runsOn"? ("<instance> (<host>)" for a node routed off this machine)}}; problems: the compiler's and checkGraph's
    // errors and warnings;
    // checkErrors: only what the nodes' kernels' check() found (#600), the errors that show on their nodes.
    // gpu: what the run would hold on each GPU and whether it fits (engine/gpu_estimate.h gpuEstimateJson, #602).
    // runTime: how long the run would take (RunTimeEstimate::toJson, #603); empty when it is not known.
    // cost: what it would cost on its paid services (CostEstimate::toJson, #403); empty when no node of a paid service would run or is cached.
    void checked(int ticket, const QJsonObject &nodes, const QJsonArray &problems, const QJsonArray &checkErrors, const QJsonObject &gpu,
                 const QJsonObject &runTime, const QJsonObject &cost);
    void filePreviewed(const QString &token, const QString &path, const QJsonObject &thumbnail);
    // A run would send data off this machine to services the person has not allowed (8.2, #404): `services` is
    // [{"instance", "host", "sends": [..], "text"}]. The run waits (no folder, not queued) for answerRemote.
    void remoteConsentNeeded(const QString &run, const QJsonArray &services, int revision);
    // A run would take a paid service past its monthly budget, or send a job nobody can price to one that has a budget (#403 part 4): `services` is
    // BudgetFigure::toJson of each such service. The run waits (no folder, not queued) for answerBudget.
    void budgetQuestionNeeded(const QString &run, const QJsonArray &services, int revision);
    // A run is placed on a host that lacks models (spec 8.3, download on run): `plan` is HostDownloadPlan::toJson, `models` each with its
    // host, size and source host, and `downloadable` false when some model has no known source (only Cancel is then offered). The run waits
    // like it does for the off-machine question; answerHostDownloads answers.
    void hostDownloadsNeeded(const QString &run, const QJsonObject &plan, int revision);
    // A node of a running run needs a host's ONNX CUDA add-on, which did not install, and a yes could: `text` is the question (size, time). The
    // run is going on meanwhile; answerAddon answers.
    void addonQuestionNeeded(const QString &run, const QString &text, int revision);

private:
    // The lane thread of `instance`, made when first asked for; null once the window is closing.
    RunThread *laneFor(const QString &instance);
    // The local thread's hand-over of a run (RunThread::handOver): to its lane's thread, with a cancel behind it when one came meanwhile.
    void handOver(const QString &run, const QString &instance, const std::function<void(RunThread *)> &deliver);
    // A run's event, seen from the window: which runs are held, and nothing is kept of a run's cancel once it ends.
    void noted(const QString &run, const QJsonObject &event);

    struct LaneThread {
        QThread *thread = nullptr;
        RunThread *worker = nullptr;
    };
    RunSetup m_setup;
    QString m_runsRoot;
    QString m_cacheRoot;
    QThread *m_thread;
    RunThread *m_worker;
    QHash<QString, LaneThread> m_lanes; // by the instance's name
    QSet<QString> m_started;            // runs start() made and that have not ended
    QSet<QString> m_cancelling;         // of those, the ones cancelled: a hand-over that comes later is cancelled behind
    QList<HeldRun> m_held;
    bool m_closing = false;
};

} // namespace fugue
