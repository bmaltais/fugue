#pragma once

// The scheduler (spec 9): runs a compiled graph to the end.
//
// The one entry point for a worker process is runGraph(): given a compiled
// graph, a run folder and a RunEnvironment (the registry with its node types
// and providers, kernels, result cache), it runs every node, writes run.json, compiled.json and
// events.jsonl into the run folder, and returns the outcome. Run is the same
// thing without blocking, for a caller that has its own event loop (the
// canvas). checkGraph() is the part `fugue validate` needs: the
// state of every node and the warnings a run would give, with nothing run.
//
// What a run does:
//   - Ready queue in dependency order (9.2). A node is looked at once all
//     the nodes it reads from have finished.
//   - Before a node runs, its inputs are resolved (defaults, upstream values,
//     a randomized seed made concrete), a provider node's provider and model
//     are selected (8.3), and its cache key is made (10.1). A hit is reported
//     as node.cached and the kernel is not called.
//   - Lanes: nodes with no `needs.gpu` run in parallel on up to cpuSlots
//     threads. GPU nodes, and jobs on a provider instance on this machine,
//     share one lane and run one at a time; `needs.gpu.parallel` opts a GPU
//     node out of the lane. Each provider instance runs one job at a time; a
//     remote instance does not take the GPU lane.
//   - Residency (9.3): among ready nodes of the GPU lane and of one provider
//     instance, one whose model is already resident goes first. When a node
//     of those lanes fails with out_of_memory, the least recently used
//     resident model it does not need is dropped and the node runs again; it
//     fails only when nothing is left to drop, and then its error names the
//     processes holding GPU memory (8.10). Before a GPU node starts,
//     free GPU memory (RunEnvironment::freeGpuMemoryMb, 8.10) is compared
//     with its `needs.gpu.vram_mb` and models are dropped the same way. A
//     provider instance whose last recorded model is dropped is told to shut
//     down: one Fugue started (the helper) gives its memory back that way.
//   - Errors are per node (9.5): the node gets node.error, every node
//     downstream is skipped with `upstream_failed`, other branches carry on.
//   - A node whose required input is linked to an output that came back
//     empty is skipped with `upstream_empty` (3.3).
//   - Cancel (9.6): nodes not yet started are skipped with `cancelled`;
//     running kernels see NodeContext::cancelled(); provider jobs are
//     cancelled and waited for. Nodes that finished stay cached.
//   - When a node finishes, its outputs go into the result cache: files move
//     into the store, a hard link stays in the node's folder, and the handles
//     passed on carry the store's path (9.7).
//   - A frozen node (10.4) takes the result of its frozen key whatever its
//     inputs are and whatever happened upstream: a node that failed upstream
//     does not make it skipped. If that result is gone, the run warns
//     (frozen_result_missing) and the node runs normally.
//
// Events (9.4) are appended to the run folder as they happen and emitted by
// Run::emitted. run.queued belongs to whoever queues the run in the queue the
// window and the workers share (9.8, engine/queue.h).
// A run writes run.started, the node events and run.done. Warnings travel in
// run.done's `errors` with severity warning.
//
// run.json while and after a run:
//   {"status": "running" | "ok" | "failed" | "cancelled", "pid", "started",
//    "ended", "workflow": {"path", "hash"},
//    "auto": {<node>: {<input>: <value resolved>}},
//    "providers": {<node>: {"instance", "engine", "model": <handle>}},
//    "nodes": {<node>: {"state", "key", "outputs", "reason"?, "error"?}},
//    "errors": [...]}
//
// Threads: everything here must be called from one thread that runs a Qt
// event loop, because providers answer through it. Kernels run on the run's
// own thread pool.

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>

#include "engine/compiler.h"
#include "engine/error.h"
#include "engine/gpu_memory.h"
#include "engine/model_library.h"
#include "engine/node_kernel.h"
#include "engine/host_addon.h"
#include "engine/providers.h"
#include "engine/registry.h"
#include "engine/remote_consent.h"
#include "engine/resident_models.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"

namespace fugue {

class FileHashes;
class RunTimes;

// What a process needs to run graphs. Everything pointed at must outlive the
// runs that use it. One environment serves every run of a process.
struct RunEnvironment {
    // Node types, and the provider instances in the user's order (8.3); there
    // may be none when no node needs a provider.
    const Registry *registry = nullptr;
    const Kernels *kernels = nullptr;
    ResultCache *cache = nullptr;
    FileHashes *hashes = nullptr;
    // Optional. Shared by the runs of a process so a model stays loaded
    // between them. Without it there is no residency preference.
    ResidentModels *models = nullptr;
    // Optional. Gets the time of each node that runs (node.done), for the run time estimate (engine/run_times.h, #603).
    RunTimes *times = nullptr;

    // Free GPU memory in MB, measured as 8.10 says (GpuMemoryProbe); unset
    // means it is not measured. Before a GPU node that declares
    // `needs.gpu.vram_mb` starts, resident models are dropped, least recently
    // used first, while this is short of it.
    std::function<qint64()> freeGpuMemoryMb;
    // The processes holding GPU memory (gpuProcesses(), nvidia-smi), named in
    // the error of a GPU node that ran out of memory with nothing left to
    // drop (8.10); unset means they are not named.
    std::function<QList<GpuProcess>()> gpuProcesses;

    // How many CPU nodes run at once; 0 means the number of cores minus one,
    // at least one (9.2).
    int cpuSlots = 0;
    // Time for `seconds` in node.done and the times in run.json; the system
    // clock when unset. (Event times are RunFolder's.)
    Clock clock;
    // A randomized seed (`{"auto": "random"}`) within min..max, both
    // included; a random generator when unset.
    std::function<qint64(qint64 min, qint64 max)> randomSeed;

    // Optional. The ONNX CUDA add-on of each ssh host and RunPod pod, by instance name (engine/host_addon.h, #997): a job of an op that runs on the
    // add-on (capabilityNeedsOnnxAddon) waits for a host whose add-on is still installing, and no other job ever does. Unset, or a host with no
    // entry (this computer): nothing waits.
    HostAddons *addons = nullptr;
    // Optional. The add-on of an instance did not install and a yes could mend it: asks the person (the window's usual question) and calls
    // `answer` once with their answer, from any thread. Unset: there is nobody to ask, and the node fails with what to do by hand.
    std::function<void(const QString &instance, const QString &text, std::function<void(bool yes)> answer)> offerAddon;
};

struct RunOptions {
    // The workflow file the graph came from, absolute, or empty. It goes
    // into run.json and into the cache's `used_by`.
    QString workflow;
    // The workflow document as the run was started (Document::toJson()), or empty
    // for a run that did not start from one. Handed to kernels as
    // NodeContext::document.
    QJsonObject document;
    // What the caller wants said with the run though no node caused it, such as a
    // provider instance that could not be made. They join run.done's `errors` and the
    // outcome with severity warning; they do not fail the run.
    Errors warnings;
    // The folders nodes may read and write under (13.6), or none: not limited.
    std::optional<FileRoots> roots;
    // The off-machine provider instances (remote_consent.h) the person has allowed, by name. A node that would run on another
    // one fails with consent_needed before anything is sent (8.2, #404).
    QSet<QString> remoteAllowed;
    // The provider instances whose monthly budget (`monthly_budget_usd`, engine/spend_ledger.h, #403 part 4) the person said this run may go
    // past (`overBudget`), and those it may send a node nobody can price to (`unpricedBudget`): a node that would take a service over its budget
    // ends in `budget_exceeded`, and one that cannot be priced while a budget is set in `budget_unpriced`, before anything is sent, unless its
    // instance is in the set for that kind. Two sets, because a yes is for what was asked. `fugue run --over-budget <instance>` fills both and the
    // window's "Run anyway" the kinds its question named, for that run alone.
    QSet<QString> overBudget;
    QSet<QString> unpricedBudget;
    // The spend ledger's file (engine/spend_ledger.h); empty: the state folder's own. Tests.
    QString spendPath;
    // For a run in the lane of one provider instance (engine/run_lane.h, spec 9.8): the instance's name. The run holds no lock of the local
    // GPU, so a node that would use it, or run on another instance, ends in an error (`placed_elsewhere`) before it runs and is never
    // sent elsewhere: a provider node whose instance is another, and a node that declares `needs.gpu`. A cached result is served as ever
    // (nothing runs); a result made again (a kept file the host lost) is as a node that runs. Empty: no limit.
    QString onlyInstance;
    // A check made for one answer (the cost figure, #403) that needs only some instances to describe themselves: their names. Any other is
    // left unasked and unused, so a stdio module is not started, and an ssh host gets no session (and so no second helper on its GPU) for a
    // figure that has nothing to do with it. Empty: every enabled instance is asked, as a run does.
    QSet<QString> describeOnly;
};

// The state of a node (10.3).
enum class NodeState {
    Cached,  // its result is in the cache (after a run: it ran, or was a hit)
    Stale,   // it would run
    Running, // only while a run is going
    Frozen,  // it takes its frozen result
    Error,
    Skipped,
};
QString nodeStateName(NodeState state); // "cached", "stale", ...

struct RunOutcome {
    RunStatus status = RunStatus::Unknown; // ok, failed or cancelled once the run is over
    // Every node error, each naming its node by path id, plus warnings.
    Errors errors;
    QMap<QString, NodeState> states;  // by path id
    QMap<QString, QString> keys;      // the cache key of each node that got one
    QMap<QString, Values> outputs;    // what each finished node produced
    QStringList ran;                  // the nodes whose kernel ran, in finishing order
    QStringList waiting;              // the Pause and Choose Images nodes the run ended at (`waiting_for_you`, 9.2, #784)
    QMap<QString, NodeRoute> routes;  // the instance each provider node was routed to, and what it sends (cached nodes too)
    // The target a provider node was told to run on (its own pin, else the workflow's Run on for a helper's stage; "local" is this
    // machine), by path id: the nodes a person placed, which a run refuses before it starts when the target is gone (#405).
    QMap<QString, QString> pins;
    // Under validate only: the provider nodes no provider could be chosen for, whatever the reason (the target did not answer, the
    // describe failed with any code, it lacks the capability): their warnings are the reasons. A placed node among them refuses the run.
    QSet<QString> unplaced;
    // Under validate only: what a kernel's own check() reported, errors naming their node (and input), kept apart from
    // `errors` (warnings) because a run would fail on each (10.3, #600).
    Errors checkErrors;
    // Under validate only: the sizes the kernels predicted (GraphCheck::sizes).
    QMap<QString, PictureSizes> sizes;
    // Under validate only: for each mapped node (a list, a Count), how many of its items would run (the others are cached).
    QMap<QString, int> items;
    // And how many items each has in all (the cached ones too): what the nodes after it map over.
    QMap<QString, int> itemTotals;
};

// One run. start() returns at once; finished() comes later from the event
// loop, after run.done has been written. Destroying a Run that has not
// finished cancels it and waits for its running kernels to return, but ends
// nothing: no run.done, no final status, no hash memo saved. Whoever destroys
// a Run early ends its folder (RunFolder::finish).
class Run : public QObject {
    Q_OBJECT

public:
    Run(const CompiledGraph &graph, const RunFolder &folder, const RunEnvironment &environment,
        const RunOptions &options = {}, QObject *parent = nullptr);
    ~Run() override;

    QString id() const;
    bool isFinished() const;
    RunOutcome outcome() const; // complete once finished

public slots:
    void start();
    // Cooperative (9.6). finished() still comes, with status cancelled
    // unless every node had finished already.
    void cancel();

signals:
    // Every event as it is appended to events.jsonl, without `run` and `time`.
    void emitted(const QJsonObject &event);
    void finished(const fugue::RunOutcome &outcome);

private:
    class Private;
    std::unique_ptr<Private> d;
};

// Runs the graph to the end and returns its outcome: the entry point for a
// run worker (`fugue run`). It blocks, running an event loop of its own, so
// the thread needs a QCoreApplication but no running loop. `cancel`, when
// given, is polled about ten times a second: setting it cancels the run, so
// a signal handler can ask for a cancel by storing true.
//
// The caller makes the run folder (RunFolder::create) and compiles the graph;
// runGraph writes compiled.json, run.json and the events. It does not queue:
// one run at a time across processes is the caller's job (9.8).
RunOutcome runGraph(const CompiledGraph &graph, const RunFolder &folder, const RunEnvironment &environment,
                    const RunOptions &options = {}, const std::atomic<bool> *cancel = nullptr);

// What `fugue validate` shows beyond compile errors (9.1, 10.3).
struct GraphCheck {
    // cached, frozen or stale for every node of the graph.
    QMap<QString, NodeState> states;
    QMap<QString, QString> keys; // of the nodes whose key could be made
    // The instance each provider node would be routed to (8.3) with what it would send there; a node with no instance
    // (nothing serves it) has none. With the stale states, remoteUses() says what a run would send off this machine.
    QMap<QString, NodeRoute> routes;
    // The nodes that were placed on a target (RunOutcome::pins): placementRefusals() reads what stopped them from `warnings`.
    QMap<QString, QString> pins;
    // The nodes no provider could be chosen for (RunOutcome::unplaced): placementRefusals() refuses the placed ones among them.
    QSet<QString> unplaced;
    // Warnings only: frozen_result_missing, and what would stop a provider
    // node (model_missing and the other 8.5 codes), which a run that reaches
    // the node reports as errors.
    Errors warnings;
    // What the nodes' kernels reported from check() (a formula that does not parse): errors, each naming its node and,
    // when it has one, its input, that a run of the same values would fail on. No run is needed to know them.
    Errors checkErrors;
    // The size of the pictures each node would make, by path id and output name, known before a run (#601): from the
    // kernels' outputSizes() through the links. A cached node's are the prediction too; what is downstream of it reads its real result.
    QMap<QString, PictureSizes> sizes;
    // For each mapped node, how many of its items would run (RunOutcome::items): the time estimate's count (#603).
    QMap<QString, int> items;
    QMap<QString, int> itemTotals; // and how many it has in all
    // What each provider instance that was asked said of itself, by instance name (its GPU and memory, for the memory
    // estimate: engine/gpu_estimate.h, #602).
    QMap<QString, Description> described;
    // The model folders as the check read them (its files' listing kept), when a node needed them: the estimate resolves its
    // handles with it instead of walking the folders again.
    std::optional<ModelLibrary> library;
    // Ended early by CheckAbort::abort(): what is above is incomplete.
    bool aborted = false;
};

// Ends a checkGraph that waits on providers, from the thread it runs on (from something
// that thread's event loop delivers meanwhile, such as a run whose turn has come). One per
// check; abort() before the check starts makes it return at once.
class CheckAbort {
public:
    void abort();
    // Whether abort() was called, in the check or in a wait that came after it (the pre-run check's ask of a host).
    bool wasAborted() const { return m_aborted; }
    // Makes abort() end a wait of the caller's own (`quit` runs at once when already aborted); disarmed with an empty function.
    void whileWaiting(std::function<void()> quit);

private:
    friend GraphCheck checkGraph(const CompiledGraph &, const RunEnvironment &, const RunOptions &, CheckAbort *);
    std::function<void()> m_quit;
    bool m_aborted = false;
};

// Looks at the graph as a run would, running nothing and changing nothing:
// no kernel is called, no event is written and the cache is only read.
// Providers are asked to describe themselves, so this also blocks on an
// event loop of its own. A node is stale when its result is not cached, when
// anything upstream is stale, or when its key cannot be known yet (a
// randomized seed, a node type that is not deterministic).
GraphCheck checkGraph(const CompiledGraph &graph, const RunEnvironment &environment, const RunOptions &options = {},
                      CheckAbort *abort = nullptr);

} // namespace fugue

Q_DECLARE_METATYPE(fugue::RunOutcome)
