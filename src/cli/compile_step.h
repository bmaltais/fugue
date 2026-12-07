#pragma once

// Where the CLI meets the compiler (engine/compiler.h) and the providers. `fugue
// validate`, `compile`, `run` and `workflow describe` all compile through here and
// nowhere else, so a flag such as --provider means the same thing in each.

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include "cli/commands.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/gpu_estimate.h"
#include "engine/host_downloads.h"
#include "engine/input_use.h"
#include "engine/run_targets.h"
#include "engine/budget_check.h"
#include "engine/cost_estimate.h"
#include "engine/run_times.h"

namespace fugue::cli {

// The flags that change a compile: `--to <node>` and `--provider <name>`.
struct CompileSettings {
    QString target;
    QString provider;
    QString runOn; // `--on <name|local|auto>`: replaces the workflow's "Run on" for this compile
    QString pauses = QStringLiteral("fail"); // CompileOptions::pauses: a command line has no person to wait for (`--continue-pauses` says "continue")
};

// compileForRun (engine/compile_for_run.h) with the configured providers (registerProviders) and
// the user's trust, so a pin to an unknown instance is unknown_provider. A providers.json that cannot be used fails the compile; a provider
// instance that cannot be made is a warning among the errors.
Compilation compileDocument(const Document &document, Registry &registry, const CompileSettings &settings = {});

// [{"input", "why"}] for a node's "not_used" (validate and workflow describe).
QJsonArray notUsedJson(const QList<UnusedInput> &unused);

// What validate reports.
struct Validation {
    // The compiler's errors and warnings and, when the graph compiles, the scheduler's
    // checkGraph() warnings (a missing model, a frozen result that is gone: 8.5, 10.4).
    Errors errors;
    // Per node (10.3), by path id: {"state": "cached" | "stale" | "frozen" | "skipped",
    // "reason"?} with the compiler's reason for a node it left out. Empty when the
    // graph does not compile.
    QJsonObject nodes;
    // The cache key the check made for each node whose key could be made (GraphCheck::keys), by path id: what Freeze keeps (10.4).
    QMap<QString, QString> keys;
    // The GPU memory a run would hold at its peak, per place (engine/gpu_estimate.h, #602); none when nothing would run on a GPU.
    QList<GpuPlaceEstimate> gpu;
    // How long a run would take, from the runs before it (engine/run_times.h, #603); hasEstimate() false when not known.
    RunTimeEstimate runTime;
    // What it would cost on the paid services it is routed to, from their prices (engine/cost_estimate.h, #403); hasEstimate() false when
    // no node of a paid service would run or is cached.
    CostEstimate cost;
};

// Nothing runs. checkGraph() asks the providers to describe themselves only when some
// node needs one. `workflow` is the file the document came from: a relative `file` input is
// that file's folder's (file_roots.h inputFilePath).
Validation validateDocument(const Document &document, Context &context, const QString &workflow);

// A monthly budget (#403 part 4, engine/budget_check.h) against a run: the figures of every service of `estimate` that has one, the refusals
// they make unless `leave` covers them (budget_exceeded, budget_unpriced; a ledger that does not read: before a run folder is made), and a warning
// (budget_near, severity warning) for a service the run takes to kBudgetWarnPercent of its month.
struct BudgetVerdict {
    QList<BudgetFigure> figures;
    Errors refused;
    Errors warnings;
    // `figures` as `run --json` says them ({"budget": [...]}), empty when none.
    QJsonArray toJson() const;
};
// The monthly budget a run is held to: asked of remoteConsentProblems through FetchMissing::budget, which decides it as soon as the estimate is
// made, before the consent and before any model is downloaded or any file sent to a host (a run refused for its budget has moved nothing).
struct BudgetCheck {
    BudgetLeave leave;
    BudgetWay way = BudgetWay::Settings;
    BudgetVerdict verdict; // out: what the check found, empty while it was not made (no service with a budget on the run)
};

// Download on run for the CLI (spec 8.3, 13.1): `--fetch-missing` and what a test replaces.
struct FetchMissing {
    bool offered = false;      // the command takes --fetch-missing (`fugue run`): the refusal names it
    bool allowed = false;      // --fetch-missing: the hosts fetch what they lack
    bool uploadAllowed = false; // --upload-missing: this computer sends the files no source is known for (#756), and the models it has that a source is known for
    bool useHostFiles = false; // --use-host-files: a host's own file of the model's name and another size is used (#814)
    QJsonArray documentModels; // Document::recordedModels() of the workflow (or its requires.models), for the sources it records
    HostHasFn hostHas;         // tests: what a host has (default the kept lists)
    std::function<SourceLookup(const Registry *, const QJsonArray &)> sourceLookup; // tests (default defaultSourceLookup)
    FetchHostFn fetch;         // tests: how a host fetches a file (default fetchOnHost)
    UploadHostFn upload;       // tests: how a file of this computer is sent to a host (default uploadOnHost)
    // Out: where the person's file stands in for the workflow's own and a host gets the workflow's, the hash of the first to the handle of
    // the second (model_use.h Uses): the run reads that handle. Filled when the models are there or fetched; the caller applies it.
    Uses *replacements = nullptr;
    QMap<QString, QStringList> readers; // filled by remoteConsentProblems: the hosts that read each model hash (modelReaders)
    // Tests: the kept lists and uses (default HostModelCache::shared()) and how hosts are asked to hash named files (default askHostsToHash).
    HostModelCache *hostModels = nullptr;
    // Out: the run's warnings on its nodes (#814: model_unverified_on_host, model_other_size_on_host, model_hash_differs), for its output and
    // the run itself. Null: they are said on the log instead.
    Errors *notes = nullptr;
    std::function<void(const QMap<QString, QStringList> &names)> askToHash;
    // Out: what the run would cost on its paid services (#403), from the check remoteConsentProblems makes anyway, or, when none is needed (no
    // service off this computer and no node placed elsewhere), from one made for it, asking only the enabled instances that could bill (mayBillPerJob: a provider
    // module that runs here and states a price; never an ssh host), when the caller asks for the figure. Left alone when neither (nothing to pay).
    CostEstimate *cost = nullptr;
    // The monthly budget to hold the run to (#403 part 4): made right after the estimate, which is then made for it, and its refusals returned
    // before anything else is looked at. Null: no budget is checked here.
    BudgetCheck *budget = nullptr;
    // Out, a look and no run (`canvas places`, #847): the hosts' download plan as the run would make it, and nothing more: no note, no hash asked
    // of a host, nothing fetched or sent, no refusal for what the plan lacks (the caller reads the plan). Empty when the hosts lack nothing.
    HostDownloadPlan *planned = nullptr;
};

// What a run does about the models its hosts lack: one `model_missing` error that lists them (name, size, where each comes from, the host that
// gets it; or "not on <host>, and Fugue doesn't know where to download it"), its hint naming `--fetch-missing` when the models can be fetched
// and what to do otherwise; with `fetchMissing.allowed` and every model fetchable, the hosts fetch them (a line of progress each, on the
// context's log) and the result is empty. Models no source is known for are never fetched, whatever the flag: nothing is sent to a host then,
// unless the file is on this computer and the host takes uploads: `--upload-missing` (`uploadAllowed`) sends it (#756), and without the flag
// the refusal names it.
// A host's file of the model's name and exact size that it has not hashed (#814) is no download: the run reads it by name and size (in
// `replacements`), a line says it is not verified, and the host is asked to hash it in the background. One of the name and another size
// is listed with "Use it?" and the hint names `--use-host-files`, which uses it. A file a host hashed since and found to be another is
// said on the log (its results were dropped).
Errors hostDownloadProblems(const QList<HostModelNeed> &lacking, const QList<ProviderInstance> &instances, Context &context,
                            const FetchMissing &fetchMissing);

// The off-machine provider instances the registry holds (remote_consent.h).
QList<ProviderInstance> registeredInstances(const Registry &registry);

// What a run of `graph` would send off this machine without the person having allowed it (8.2, #404): one consent_needed error
// naming each service and what leaves, or none. The person's kept answers (remote-consent.json, pruned of instances that are
// gone) and `allowedNow` (--allow-remote) count. Looks at the graph as a run would (checkGraph) only when some instance is
// off-machine. `workflow` is as for validateDocument.
// Before that, a node a person placed on another computer (a pin, or Run on) whose target cannot run it, or whose host's model list lacks
// a model it needs, is refused with an error naming the node, the target and why (run_targets.h preRunRefusals), as the window's run is.
// A node whose host lacks a model is not refused when Fugue can say where the model comes from: after the consent, `fugue run` lists the models
// (hostDownloadProblems) and refuses, naming `--fetch-missing`, or with `--fetch-missing` has each host fetch its files and goes on.
// The monthly budget (`fetchMissing.budget`) is decided first of all, right after the estimate: before the consent, and before any download or upload.
Errors remoteConsentProblems(const CompiledGraph &graph, Context &context, const QString &workflow, const QJsonObject &allowedNow,
                             const FetchMissing &fetchMissing = {});

BudgetVerdict budgetVerdict(const CostEstimate &estimate, const Context &context, const BudgetLeave &leave, BudgetWay way);
// Whether an enabled instance that may bill has `monthly_budget_usd`: the cost estimate is then made for the budget's sake.
bool anyBudget(const QList<ProviderInstance> &instances);
// `--over-budget` names, each checked to be a provider instance (`unknown_provider` otherwise).
Result<QStringList> overBudgetNames(const QStringList &names, const Context &context);

// `--allow-remote` names as {"<name>": "<fingerprint>"} of the registered instances (what remoteConsentProblems and the worker
// compare against), or unknown_provider for a name that is not one. The run folder keeps the fingerprints, not the names.
Result<QJsonObject> allowRemoteFingerprints(const QStringList &names, const Context &context);

} // namespace fugue::cli
