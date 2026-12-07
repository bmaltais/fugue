#pragma once

// The one control of a Providers line (spec 8.2, docs/ui-ergonomics.md): Start/Stop and a trash, in place of a switch. Which kind of entry
// has which control, what its labels say and what the trash question names as lost, in one pure function, so a new kind of entry adds one
// case here and the page draws it the same way.
//
// Kinds (the `kind` of the result):
//   "none"    found by the system: status only, nothing to start, stop or remove;
//   "routing" a cloud service, an http server, a host by address, a helper added by hand or by `fugue pair`, an ssh host: Start/Stop is
//             whether Fugue sends AI nodes there (`enabled`), and Stop deletes and uninstalls nothing (an ssh host's session of this Fugue
//             ends). A helper on a host Fugue can reach (`helperHost`) has a second trash choice: uninstall it from there too;
//   "pod"     a RunPod entry: Start asks with the prices, Stop ends this entry's pod, the trash waits while a pod is held.

#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include "engine/provider_machine.h"
#include "engine/providers.h"

namespace fugue {

struct LifecycleFacts {
    ProviderInstance instance;
    bool found = false;           // the system provides it and it is on (isFound and enabled)
    Origin origin = Origin::None; // where it came from (originOf)
    bool offMachine = false;      // it runs off this computer: pictures and prompts are sent, so a consent record may exist
    bool keySet = false;          // a key is stored (RunPod: the account key)
    bool gpusChosen = false;      // RunPod: the entry names at least one GPU
    bool podRecorded = false;     // RunPod: a pod, or a start that may have made one, is recorded
    bool podUp = false;           // RunPod: the pod is starting or ready
    bool keyMissing = false;      // it needs a key (an off-machine service, a helper by address) and has none: Start waits for it
    QStringList otherPods;        // RunPod: the other RunPod entries, in list order (they share the account and its key)
    QString helperHost;           // a helper `fugue pair` made, or an ssh host: the host it is installed on (uninstallTarget); empty: none
    bool hostBusy = false;        // an install, update or uninstall of its helper runs: the trash waits
};

// {kind, startLabel, stopLabel, state ("running" or "stopped"), stateWord, startLocked, trashLocked (each the reason, or empty),
//  trashLabel, trashChoices [{id, label}], question}. The labels are also the buttons' accessible names.
QVariantMap lifecycleOf(const LifecycleFacts &facts);

} // namespace fugue
