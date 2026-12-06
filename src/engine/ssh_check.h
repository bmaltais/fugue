#pragma once

// The Test of an `ssh` provider in Settings > Providers (spec 8.7, "An SSH host"): connects (starting the session), runs describe and says in
// one line what answered: the GPU, the helper and engine build, and whether it is the build this Fugue was made for; or why not.

#include <QString>

#include <functional>
#include <optional>

#include "engine/provider.h"
#include "engine/providers.h"

namespace fugue {

struct SshCheck {
    bool ok = false;
    QString text; // "Connected: NVIDIA GB10, helper 0.1.0, engine 51cb935 (matches this Fugue)", or the error, with ssh's own line
    QString hint; // what to do, for an error
    QString warning; // not an error: "gx10 also runs Fugue's helper service; two helpers share its GPU memory"
    std::optional<Description> described; // what it answered, when it did
    bool noModelFolders = false; // the host has none of the usual model folders and the entry names none: its folders must be added by hand
    bool helperMissing = false; // the host answered and there is no helper at the path (fugue-ssh: no helper at): Install helper is for this, not for an old build
};

// Called once, from the event loop. The session stays up afterwards for the idle stop to end (a Test then a run needs one connection).
// `withFolders` (the Settings Test) also asks the host's `models` and adds a line each for the model folders found and the fetch cache
// (engine/host_folders.h); `pair` and the helper update leave it off and ask only describe.
void checkSshHost(const ProviderInstance &instance, std::function<void(const SshCheck &)> done, bool withFolders = false);

// The line for an answer (a test checks it without a host).
QString sshConnectedText(const Description &description, const QString &name);

} // namespace fugue
