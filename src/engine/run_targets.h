#pragma once

// Where a node can run (#405, spec 8.3): the targets the window offers for the whole workflow ("Run on") and for one node, and the
// pins they set. A target is a provider instance, or "This computer" for the workflow as a whole. What a node's menu lists is what
// selectProvider would accept for the node's capability (an enabled instance that offers it), so a pin is never set on a target that
// cannot run the node. Pure over descriptions already fetched; describeCandidates() fetches them.

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/error.h"
#include "engine/host_models.h"
#include "engine/model_library.h"
#include "engine/gpu_memory.h"
#include "engine/providers.h"
#include "engine/scheduler.h"
#include "../../helper/src/stage_reads.h"

namespace fugue {

struct RunTarget {
    // "" is Automatic (follow the workflow, or the first provider that can); "local" is This computer (the workflow's choice only);
    // else a provider instance's name.
    QString name;
    // "auto", "local", "host" (a paired helper), "runpod", "cloud" (a service off this machine), "server" (a model server such as omarchy).
    QString kind;
    // "ready", "not_running" (a RunPod instance with no pod up), "not_answering", "no_helper" (This computer, with no Fugue helper installed),
    // or "unknown" (not asked yet; Automatic).
    QString state;
    QString title;
};

// Whether a place in `state` cannot run a stage now: "not_running", "not_answering" or "no_helper". The one list the window's Run on, the
// PhotoCraft panel's tone and its Generate blocker read.
bool placeCannotRun(const QString &state);
// The one sentence, translated, for This computer with no Fugue helper ("no_helper").
QString noHelperText();

QString targetKind(const ProviderInstance &instance);

// The state of a candidate as the window says it: a RunPod instance with no pod up is not running; one whose describe answered is ready;
// any other is not answering.
QString targetState(const Candidate &candidate);

// Whether the candidate could serve `capability`, as selectProvider reads it: enabled, and its description (what it said now, else
// what a paired helper last said) offers it. A helper-kind instance that has said nothing (a RunPod pod that is stopped) offers what the
// helper serves.
bool canRunCapability(const Candidate &candidate, const QString &capability);

// The workflow's choices: Automatic, This computer, then each enabled paired helper and RunPod instance in the user's order. This computer is
// ready when it has a Fugue helper (`localHelper`, localHelperInstalled()), else "no_helper": nothing here runs a stage.
QList<RunTarget> workflowTargets(const QList<Candidate> &candidates, bool localHelper);
// Whether this computer has a Fugue helper to run stages (helperProgram finds one; FUGUE_HELPER set empty is none).
bool localHelperInstalled();

// The choices for one node that needs `capability`: Automatic first, then only the instances that can run it, in the user's order.
// This computer is the local helper's own instance (a stage) or a model server on this machine.
QList<RunTarget> nodeTargets(const QList<Candidate> &candidates, const QString &capability);

// What a node asks for, as its type declares it (NodeType::capabilities): one list per provider node, any of whose capabilities serves it
// (a sampler that does three stages lists three). Nothing for a node no provider serves. A group instance has one list for each provider
// node inside it.
using CapabilitiesOf = std::function<QList<QStringList>(const QString &node)>;

// Whether the target can serve every list of `needs` (a node that needs nothing is not placed anywhere).
bool canRunAll(const Candidate &candidate, const QList<QStringList> &needs);

struct PinOutcome {
    QStringList pinned;  // the nodes now pinned to the target (or cleared, for Automatic)
    QStringList refused; // the nodes the target cannot run: left as they were
};

// Pins `nodes` of `document` to `target` (an instance name; empty clears the pin), all or none of each node: a node whose capabilities the
// target cannot serve is refused. The pin is the person's own: the host-pin marker a model pick left is dropped, so nothing removes
// it later. A group instance takes the pin as one node, which its inner nodes inherit; it is refused when any inner node cannot run there.
PinOutcome pinNodes(Document &document, const QStringList &nodes, const QString &target, const QList<Candidate> &candidates,
                    const CapabilitiesOf &capabilitiesOf);

// Whether a node that asks for `capability` follows the workflow's Run on `target` ("local" or an instance name): it does unless the target is
// a configured, enabled instance that is known not to offer the capability. Only the nodes the target can run follow it; the others stay
// on Automatic. An unknown name follows (the run says there is no such provider).
bool followsRunOn(const QList<Candidate> &candidates, const QString &target, const QString &capability);

// The workflow's "Run on" applied to a provider node whose own pin is in `requirement.nodePin` (empty for none; the node's pin wins): a stage a
// helper can run (helperCapabilities) follows the workflow's choice, unless that target is known not to offer the capability
// (followsRunOn), which leaves the node on Automatic. "local" sets `runLocal`, any other name becomes the pin. Returns whether Run on placed the
// node. The one rule of the scheduler (placementFor), the paired-placement check and the lane a run goes in (run_lane_choice.h).
bool applyRunOn(Requirement &requirement, const QString &runOn, const QList<Candidate> &candidates);

// A pack's program is installed and trusted on this computer only, so a pack node whose pin (its own, its group's, the workflow's or
// --provider) names an ssh host, a pod or a paired helper is refused in plain words (`pack_runs_here_only`), never run here under a host's
// name. Nothing for a node that is not a pack node, or whose pin is none of those. The workflow's Run on stays advisory: a pack node it names
// a host for runs on this computer. The one rule of the check while editing (the compiler) and of the run (the scheduler).
std::optional<Error> packPinnedToHost(const NodeType &type, const QString &path, const QString &pin, const QList<ProviderInstance> &instances);

// Describes every enabled instance (not a RunPod that has no pod up: that one is not asked), in parallel, and gives the candidates in the
// user's order, each with its answer or its error; `done` is called once, from the event loop. A paired helper that does not answer
// carries what it last said. `make` makes a provider (createProvider); a test gives fakes.
using MakeProvider = std::function<Result<std::shared_ptr<Provider>>(const ProviderInstance &)>;
void describeCandidates(const QList<ProviderInstance> &instances, std::function<void(QList<Candidate>)> done, const MakeProvider &make = {});

// An enabled instance on another computer: an ssh host, a remote helper, or a RunPod instance (with its pod up or not).
bool isHostInstance(const ProviderInstance &instance);
// providers.json's entries as they are written, read without the pods' state and the keys (cheap enough to ask while the window paints);
// the defaults when there is no file. `unreadable` is set when the file is there and cannot be read (the instances are then empty).
QList<ProviderInstance> configuredInstancesQuick(bool *unreadable = nullptr);

// The one place AI nodes go on a computer that has no usable GPU: the only enabled host (an ssh host, a RunPod instance, a remote helper)
// among `instances`, so that "Run AI nodes on: Automatic" works there as it does with a local card. Empty when this computer has a GPU, or
// there is no host or more than one (then Automatic stays as it was and the person chooses).
QString soleHostForNoGpu(const QList<ProviderInstance> &instances, bool localHasGpu);
// Whether this computer has a GPU Fugue can use: NVIDIA, or a Vulkan device that is not a CPU. Found once and kept (it may take seconds on
// first use). FUGUE_LOCAL_GPU (0/1, false/true, no/yes, off/on) says it without asking (tests).
bool localHasUsableGpu();
// Whether a Vulkan device is a GPU for AI nodes: a discrete card, or unified memory with a heap of 16 GB or more (not an integrated or virtual one).
bool gpuCountsAsUsable(const GpuDevice &device);
// FUGUE_LOCAL_GPU's text: 0/false/no/off is none, 1/true/yes/on is present (any case); anything else: unset.
std::optional<bool> parseLocalGpuSetting(const QByteArray &text);

// This computer's "Run AI nodes on" (settings.json's run_on, #941; ComputerRunOn, compiler.h) as it can be used now. "auto" (the default)
// is soleHostForNoGpu(instances, localHasGpu) on a computer with no GPU; a choice the person made ("local" or a name) is never replaced.
ComputerRunOn computerRunOn(const QString &setting, const QList<ProviderInstance> &instances, std::optional<bool> localHasGpu = std::nullopt);
// Over settings.json and providers.json as they are now. A providers.json that cannot be read calls nothing missing: the run says why.
ComputerRunOn computerRunOn(std::optional<bool> localHasGpu = std::nullopt);

// The Run on that applies, the one place the order is decided: `asked` (`--on`), else the workflow's graph.run_on, else this computer's
// setting, else Automatic. "auto" at either of the first two is Automatic itself, not "ask the next". Empty: Automatic. What is saved and
// exported stays graph.run_on as written: nothing writes this answer into a workflow.
QString effectiveRunOn(const QString &asked, const QString &workflow);

// The warning of a setting that names no configured instance.
Error missingRunOnDefault(const QString &name);

// The pre-run check (#405): the nodes a person placed (GraphCheck::pins) that no provider could be chosen for (GraphCheck::unplaced), as one
// error each, naming the node and the target and why, whatever code the target's answer failed with. A cached result that a host made
// earlier does not count (the check found no warning for it). Empty when every placed node can run.
Errors placementRefusals(const GraphCheck &check);

// A model a placed node reads, and the host it was placed on.
struct HostModelNeed {
    QString node;  // path id
    QString host;  // the instance's name
    QString model; // the handle's name, for the message
    QJsonObject handle;
    bool companion = false; // a file the catalog lists with a model of the node (CatalogModel::companions), not one it names
};
// Whether a stage of `capability` that runs on a helper host, which does not share this machine's files, reads a model part of resource type
// `resource` there: only Text Encode reads the text encoders (text encoder, CLIP vision, tokenizer), and the Sampler of an edit of a model
// that reads them there (`facts`, stage_reads.h; with none, a plain sample); only Text Encode and the Sampler the LoRAs; every stage the
// rest. A capability no helper serves reads every part. The job still names every part, and the helper stands in for one it does not have
// and the stage does not read (helper/src/stage_reads.h, the one list): so a host needs only these.
bool helperStageReads(const QString &capability, const QString &resource, const fugue_helper::StageFacts &facts = {});
// The hashed models each node of `pins` (path id to target, GraphCheck::pins) reads on its host (helperStageReads), through the links of its
// Resource ports, with the companion files the catalog lists for them; nodes placed on "local" or nothing read none.
QList<HostModelNeed> hostModelNeeds(const CompiledGraph &graph, const Registry &registry, const QMap<QString, QString> &pins);
// The hosts the readers of each model are placed on, by hash, else (a file not hashed yet) by readiness.h modelUseKey ("" is this computer: a node nobody placed, or placed on "local"). A reader is a
// stage (a type with capabilities) at its pin, or a node with no capabilities that makes data (Fugue's own kernels) on this machine; through its
// Resource links it reads the handles of the loaders upstream: on this machine all of them, on a host the parts its stage reads there
// (helperStageReads), as hostModelNeeds. Only
// a model every reader of which is on one host may be replaced by another file for the run on that host (download on run, spec 8.3).
// A node `states` (GraphCheck::states) has as failed or skipped will not run and reads nothing.
QMap<QString, QStringList> modelReaders(const CompiledGraph &graph, const Registry &registry, const QMap<QString, QString> &pins,
                                        const QMap<QString, NodeState> &states = {});
// The check's `warnings` less each model_missing on a node's input whose file every reader runs on a host that has (onRunTarget): the
// readers as modelReaders finds them, placed where the check routed them (a route to a host instance; any other runs here). A model picked
// from a host's list is not missing where the node runs (#848). The other warnings are kept as they are.
Errors withoutModelsOnRunTargets(const Errors &warnings, const CompiledGraph &graph, const Registry &registry, const GraphCheck &check,
                                 const QList<ProviderInstance> &instances, const HostHasFn &hostHas);
// One error for each need whose host has a fresh, error-free list that lacks the model (`model_missing`, naming node, model and host).
// A host that is not a paired helper or whose list is unknown or stale is not refused here: its name is added to `unknownHosts`.
Errors hostModelRefusals(const QList<HostModelNeed> &needs, const HostHasFn &hostHas, QStringList *unknownHosts = nullptr);
// The needs whose host has a fresh, error-free list that lacks the model, in order, one for each node and model; what hostModelRefusals
// refuses and what download on run (host_downloads.h) offers to fetch. Hosts whose list is not known are added to `unknownHosts`.
QList<HostModelNeed> hostModelLacks(const QList<HostModelNeed> &needs, const HostHasFn &hostHas, QStringList *unknownHosts = nullptr);
// Asks each paired helper of `hosts` for its model list, once, and waits (an event loop of its own, on the calling thread) until all
// answered, `timeoutMs` passed, or `abort` was called (a Cancel or another Run). The calling thread talks to the host itself and keeps the
// reply with `keepIn->record()`: it never touches the refresh state of HostModelCache, which belongs to the window's thread.
// `make` and `keepIn` (default the shared cache) are for tests.
void askHostsOnce(const QList<ProviderInstance> &instances, const QStringList &hosts, int timeoutMs = 8000, const HostModelCache::Make &make = {},
                  CheckAbort *abort = nullptr, HostModelCache *keepIn = nullptr);
// askHostsOnce that also asks each host of `names` to hash those files (the `models` operation's `hash` with `names`, #814): the host answers at
// once and hashes in the background. For a command line; the window's run thread uses requestHostHashes, which does not wait.
void askHostsToHash(const QList<ProviderInstance> &instances, const QMap<QString, QStringList> &names, int timeoutMs = 8000,
                    const HostModelCache::Make &make = {}, HostModelCache *keepIn = nullptr);
// The same for one host, without waiting: the reply is kept (`keepIn->record()`, which settles what it can) and `done` is told from the event
// loop whether the host answered. The calling thread needs an event loop.
void requestHostHashes(const ProviderInstance &instance, const QStringList &names, const std::function<void(bool answered)> &done = {},
                       const HostModelCache::Make &make = {}, HostModelCache *keepIn = nullptr);
// The whole check a run makes before it queues, for the window and the CLI: placementRefusals(), then each placed node's models against
// the host's list (asked once, by askHostsOnce, when it is unknown). Only a node that would run needs its models there: a cached result
// sends nothing (`check.states`). `hostHas` and `make` are for tests (default: the kept lists, real providers).
// With `lacking` the models a host lacks are not refused: they are given back there, for download on run to offer them (host_downloads.h),
// and the errors are the placement refusals only.
Errors preRunRefusals(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, const QList<ProviderInstance> &instances,
                      const HostHasFn &hostHas = {}, const HostModelCache::Make &make = {}, CheckAbort *abort = nullptr, HostModelCache *keepIn = nullptr,
                      QList<HostModelNeed> *lacking = nullptr);

// Whether the run needs the placement check before it queues: a node's pin or the workflow's Run on names a target that is another
// computer (a paired helper, a RunPod instance, anything off this machine) or is no instance at all. A target on this machine (the local
// helper, a model server here) is not asked: an old workflow that pins its local helper starts without a check.
bool placedElsewhere(const CompiledGraph &graph, const QList<ProviderInstance> &instances);

// `followsRunOn` for ReadinessEnv: over the providers.json of now, with what each paired helper last said (nothing is asked).
std::function<bool(const QString &host, const QString &capability)> followsRunOnFunction();

} // namespace fugue
