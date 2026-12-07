#pragma once

// What a Providers line honestly says about a service that is not started by a click: whether it answered (spec 8.2, Providers page).
//
// "Ready" used to mean "configured". A line now says what is known: Online / Running only after the service answered a describe, "Not
// checked" before it has, and the reason when it did not ("Not answering", "Key refused", "Not found"). The check is one describe per
// service on this computer or the person's own network, made when the page opens (providers_checker.h); a cloud service is not asked
// (it would cost a call and send the key to be told what the key already says), and an ssh host is asked only by its own Test.

#include "engine/provider.h"
#include "engine/providers.h"

#include <QString>

namespace fugue {

enum class CheckState { NotChecked, Checking, Answered, NoAnswer, KeyRefused, NotFound };

struct ProviderCheck {
    CheckState state = CheckState::NotChecked;
    QString reason; // one short plain sentence for NoAnswer, KeyRefused and NotFound; empty otherwise
    qint64 at = 0;  // when it was made (ms since the epoch)
    int models = 0; // what an Answered describe offered (models over every capability), for "answered, 3 models"
};

// The check a describe's reply amounts to. The providers report an unreachable service, a refused key and an absent setup all as errors,
// told apart by their words (they share the code provider_unreachable).
ProviderCheck checkOf(const Result<Description> &described, qint64 now);

// How a service starts, which is what its status may claim.
enum class ServiceKind {
    FoundLocal,  // omarchy-local-ai's servers on this computer, read from its files; asked
    LocalHelper, // Fugue's helper on this computer: a child process started by the first run; never asked (asking would start it)
    Network,     // omarchy-local-ai, a Fugue helper or a model server at an address on this computer's network or loopback; asked
    Cloud,       // a service on the internet; not asked
    RunPod,      // a pod: its state is its own (the page sets Pod running)
    Ssh,         // an ssh host: its own Test
};

ServiceKind serviceKindOf(const ProviderInstance &instance);
// Whether the page asks this entry when it opens.
bool isCheckedOnOpen(const ProviderInstance &instance);

struct Readiness {
    QString id;     // "running", "runningEmpty" (answered, no models), "online", "idle", "stopped", "notChecked", "checking", "notAnswering", "keyRefused", "notFound"
    QString reason; // the check's reason, when it has one
};

// The word a line shows when nothing blocks it (it is enabled, it has its key, it is not an ssh host in the middle of a Test).
// `helperInstalled` says whether this computer has a Fugue helper to start (the local helper's own check).
Readiness readinessOf(ServiceKind kind, const ProviderCheck &check, bool helperInstalled);

} // namespace fugue
