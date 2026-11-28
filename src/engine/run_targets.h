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

#include "engine/document.h"
#include "engine/error.h"
#include "engine/providers.h"
#include "engine/scheduler.h"

namespace fugue {

struct RunTarget {
    // "" is Automatic (follow the workflow, or the first provider that can); "local" is This computer (the workflow's choice only);
    // else a provider instance's name.
    QString name;
    // "auto", "local", "host" (a paired helper), "runpod", "cloud" (a service off this machine), "server" (a model server such as omarchy).
    QString kind;
    // "ready", "not_running" (a RunPod instance with no pod up), "not_answering", or "unknown" (not asked yet; Automatic and This computer).
    QString state;
    QString title;
};

QString targetKind(const ProviderInstance &instance);

// The state of a candidate as the window says it: a RunPod instance with no pod up is not running; one whose describe answered is ready;
// any other is not answering.
QString targetState(const Candidate &candidate);

// Whether the candidate could serve `capability`, as selectProvider reads it: enabled, and its description (what it said now, else
// what a paired helper last said) offers it. A helper-kind instance that has said nothing (a RunPod pod that is stopped) offers what the
// helper serves.
bool canRunCapability(const Candidate &candidate, const QString &capability);

// The workflow's choices: Automatic, This computer, then each enabled paired helper and RunPod instance in the user's order.
QList<RunTarget> workflowTargets(const QList<Candidate> &candidates);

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

// Describes every enabled instance (not a RunPod that has no pod up: that one is not asked), in parallel, and gives the candidates in the
// user's order, each with its answer or its error; `done` is called once, from the event loop. A paired helper that does not answer
// carries what it last said. `make` makes a provider (createProvider); a test gives fakes.
using MakeProvider = std::function<Result<std::shared_ptr<Provider>>(const ProviderInstance &)>;
void describeCandidates(const QList<ProviderInstance> &instances, std::function<void(QList<Candidate>)> done, const MakeProvider &make = {});

// The pre-run check (#405): the nodes a person placed (GraphCheck::pins) that the check says cannot run where they were placed, as one
// error each, naming the node and the target and why. A cached result that a host made earlier does not count (the check found no
// warning for it). Empty when every placed node can run.
Errors placementRefusals(const GraphCheck &check);

// Whether any node is placed (a node pin, or the workflow's Run on): the run asks for a check before it queues only then.
bool hasPlacement(const CompiledGraph &graph);

} // namespace fugue
