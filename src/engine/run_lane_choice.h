#pragma once

// Which lane a run goes in (run_lane.h, spec 9.8, #849): a function of the graph that is enqueued, the node types and the configured
// provider instances. Nothing is asked of any host and no check is made, so the answer is the same wherever it is asked (the window's
// start, the command line's, the worker) and cannot change between a check and the start.
//
// A run is in the lane of instance X when, among the nodes that may run:
//   1. there is at least one provider node, and every one is placed on X by its own pin, or by the workflow's Run on for a stage a helper
//      can run (the one rule the scheduler and the paired-placement check use too, applyRunOn); Automatic is never a lane;
//   2. X is a RunPod instance or a paired HTTP helper (type fugue-helper with an address that is not this machine's), enabled, and not
//      this computer (placementOf is not ThisMachine, and its address is none of this computer's own, thisComputerAddress);
//      an SSH host is not (its session is per process: two processes would start two helpers on one GPU), nor is a cloud service;
//   3. no other node declares `needs.gpu` (it would use this computer's GPU).
// The nodes that may run are those a sink needs, following a literal Switch: a lazy input that a node whose other inputs are all literal
// declines (its kernel's lazyInputs) does not count. Anything else, or anything unknown, is the local lane (safe).
//
// The scheduler's last line is RunOptions::onlyInstance (scheduler.h): a node that would run elsewhere ends in an error before it runs.

#include <QList>
#include <QString>

#include <functional>
#include <optional>

#include "engine/compiler.h"
#include "engine/node_kernel.h"
#include "engine/providers.h"
#include "engine/registry.h"

namespace fugue {

// The instance whose lane the graph runs in, or empty for the local lane.
QString laneInstanceFor(const CompiledGraph &graph, const Registry &registry, const Kernels &kernels, const QList<ProviderInstance> &instances);

// Whether `instance` may be a lane: enabled, a RunPod instance or a paired HTTP helper, and not this computer (the 2nd rule above).
bool isLaneInstance(const ProviderInstance &instance);
// A lane run asks again at its turn, with the providers read again then (they may have changed while it waited: the name may now
// be this computer's, or another kind of instance): nothing when `instance` is still one of `instances` and a lane, else the error
// `placed_elsewhere`, which ends the run before anything runs. The one function the command line's worker and the window's lane thread call.
std::optional<Error> laneInstanceError(const QString &instance, const QList<ProviderInstance> &instances);

// Whether `host` (an address's host: an IP or a name) is this computer: one of its interfaces' addresses (loopback included), its host
// name, or a name that resolves to either (looked up for at most 1.5 s; one that does not answer in time counts as this computer, the
// safe answer). A name that is none is another machine.
bool isThisComputer(const QString &host);
// For tests of a run that goes through a fake host on this machine: replaces isThisComputer for the process (an empty function undoes it).
void setThisComputerForTest(std::function<bool(const QString &host)> isThis);

} // namespace fugue
