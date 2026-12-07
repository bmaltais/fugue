#pragma once

// Which machine a provider instance is on, where it came from, and the list in machine order (the Providers page, spec 8.2).
//
// Nothing is stored for this: the machine is derived from what providers.json already holds, so an existing file needs no
// migration. The one optional field is `machine` (a name), for an entry the rules below put in the wrong place; an older Fugue keeps
// it, like any field it does not know.
//
// machineOf, first match wins:
//   - the entry's `machine` field: that name (the name "This computer" is this computer);
//   - `runpod`: the RunPod group (one account, every pod entry);
//   - `ssh`: the host of its destination;
//   - a helper `fugue pair` made (`managed.host`): that host, so it shares a group with the omarchy entry `network.json` found there;
//   - no address, or a loopback one: This computer;
//   - on the person's own network (placementOf): the host's first name ("gx10-f5f4.taild10b64.ts.net" is gx10-f5f4), an IP as it is;
//   - any other address (a service on the internet): the one group of cloud services.
//
// orderByMachine puts each machine's entries together, in the order the machines first appear, and keeps the order inside a machine, so
// the list on the screen is the list `choose` walks (a run goes to the first enabled instance that offers the work, 8.3). It is applied
// when the list is loaded and the file is rewritten that way by the next save.

#include "engine/providers.h"

#include <QList>
#include <QString>

namespace fugue {

enum class MachineKind { ThisComputer, Network, RunPod, Cloud };

struct Machine {
    QString id;    // what groups entries: "this", "host:<lower-case name>", "runpod", "cloud"
    QString title; // "This computer", "gx10-f5f4", "RunPod", "Cloud services"
    MachineKind kind = MachineKind::ThisComputer;
    bool operator==(const Machine &other) const { return id == other.id; }
    bool operator!=(const Machine &other) const { return id != other.id; }
};

Machine machineOf(const ProviderInstance &instance);

// The product an entry is, as the Providers page names it under its machine: "omarchy-local-ai", "Fugue helper", "Fugue helper over ssh",
// "Fugue helper on a pod"; empty for any other type (a cloud API, a model server the person added), which goes by its own name.
QString serviceProduct(const ProviderInstance &instance);

// Where an entry came from, for its dim line: Found (omarchy-local-ai's own servers, read from its files), Paired (`fugue pair` wrote it),
// Added (the person did), None (an entry on this computer: nothing to say).
enum class Origin { None, Found, Paired, Added };
Origin originOf(const ProviderInstance &instance);

// Whether the entry is one of `detected` (defaultProviderInstances(): what Fugue itself finds: omarchy-local-ai here and on paired hosts, this
// computer's Fugue helper), by name, type and address. Membership, not a guess from the name: an entry the person added, or one whose service
// is gone (the host unpaired, the helper uninstalled), is not found, so it keeps its fields and its Remove.
bool isFound(const ProviderInstance &instance, const QList<ProviderInstance> &detected);

// The same entries, each machine's together (see above). Stable.
QList<ProviderInstance> orderByMachine(QList<ProviderInstance> instances);

} // namespace fugue
