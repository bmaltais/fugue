#pragma once

// Keeping the hosts `fugue pair` set up on this Fugue's engine build (spec 8.7, "Keeping managed hosts up to date").
//
// A host is *managed* when `fugue pair` installed its helper: the provider entry (a paired `fugue-helper` or an `ssh` host) carries
// `"managed": {"by": "fugue pair", "host": <ssh host>, "source": "release" | "build"}`. Only a managed host is ever updated; a hand-made
// entry is never touched, and a helper built on the host (`--build`) is offered an update but never given one on its own.
// When the helper's build (the #772 handshake: describe's `build`) differs from the engine pins this Fugue was built with, Settings
// offers "Update <host>" and the CLI's hints name `fugue pair`. The update takes a prebuilt helper, verified like any release
// (engine/release_signing.h): this Fugue's own release when it is a release build, else the rolling `helper-main` build when its
// manifest's pins are this build's. It runs pairing's own plan (an upgrade, with the per-run rollback marker, the unit's flags kept),
// never asks a question, and refuses what would need a person.

#include <QString>

#include <optional>

#include "engine/pairing.h"
#include "engine/provider.h"
#include "engine/providers.h"
#include "engine/release_signing.h"
#include "engine/runpod.h"

namespace fugue {

// The entry's mark, when `fugue pair` made it: the ssh host to reach it with and whether it is an ssh host (else a paired unit).
struct ManagedHost {
    QString host;
    bool ssh = false;
    QString jump; // an ssh host's jump host (-J), from the entry
    // The mark's `source` is "build": the helper was built on the host with `--build`. A mark without `source` (a `fugue pair` older than
    // the field) counts as a release, as every mark did before.
    bool built = false;
};
std::optional<ManagedHost> managedHost(const ProviderInstance &instance);

// The engine build a helper must be to match: the fork and ggml commits pinned in helper/CMakeLists.txt.
struct EnginePins {
    QString fork;
    QString ggml;
    bool operator==(const EnginePins &other) const { return fork == other.fork && ggml == other.ggml; }
};
EnginePins thisFugueEnginePins();

// Whether to offer an update, and why (or why not), as a sentence for a person.
struct HelperUpdateOffer {
    bool offered = false;
    // Whether update_hosts may run it without the click: only for another engine build of a release install. A helper built on the host
    // (ManagedHost::built) is the person's own and waits for the click. So does a CUDA helper that only lacks ONNX Runtime's
    // (helperLacksOnnxCuda): it may be a `--build` from before the mark's `source`, which nothing else tells apart.
    bool automatic = false;
    QString reason;
};
// `described` is what the helper last said (null: unknown, nothing is offered). Offered only for a managed, enabled entry whose
// helper reports another build than `pins` (or none: older than the handshake), or lacks ONNX Runtime's CUDA (helperLacksOnnxCuda).
HelperUpdateOffer helperUpdateOffer(const ProviderInstance &instance, const Description *described, const EnginePins &pins);

// A CUDA helper older than the tarball that carries ONNX Runtime's CUDA provider (#1060): it does not say `onnxruntime_cuda`, so its
// ONNX nodes run on the processor (its separate add-on may never have installed), whatever its engine pins. A newer helper that says
// false (built on the host with `--build` before it fetched the bundle, #1062) is the person's own build: an update would replace it
// with a prebuilt one, so it is left. An older `--build` helper says nothing either, so this offer is never automatic
// (HelperUpdateOffer::automatic).
bool helperLacksOnnxCuda(const Description &described);

// The hint for a helper of another build (the scheduler's linked_jobs_off, `fugue pair`'s check): the command that updates it when it
// is managed, else what to do by hand.
QString helperUpdateHint(const ProviderInstance &instance);

// The helper-main pre-release, verified (its SHA256SUMS signature, then helper-main.json against its line). When the manifest's pins
// are not `pins`: an error with `requireMatch` (an update), else a warning beside the value (`fugue pair --from-main` asked for it).
Result<SignedRelease> fetchHelperMain(const EnginePins &pins, bool requireMatch, const QByteArray &publicKeyPem = releasePublicKeyPem(),
                                      const std::function<bool()> &cancelled = {}, const QString &base = {});

// This Fugue's release tag (FUGUE_RELEASE_TAG, else v<version>) in a release build; empty in a development build.
QString thisFugueReleaseTag();

// Where a host update downloads from, verified: the release `releaseTag` when it is set (a release build), else the helper-main
// pre-release when its manifest's pins are `pins`; otherwise an error that says so (no prebuilt helper of this build exists yet).
// `mainBase` and `releaseBase` (empty: GitHub's) and `publicKeyPem` are for tests.
Result<SignedRelease> fetchHelperUpdateSource(const QString &releaseTag, const EnginePins &pins, const QByteArray &publicKeyPem = releasePublicKeyPem(),
                                              const std::function<bool()> &cancelled = {}, const QString &mainBase = {}, const QString &releaseBase = {});

// The pairing options of an update of `instance` from `source`: its name, host, transport and jump host, a release install from the
// verified sums (and the sums this build carries, as the extra check). The rest comes from the host and the entry, as a rerun of
// `fugue pair` keeps it.
PairOptions helperUpdateOptions(const ProviderInstance &instance, const ManagedHost &managed, const SignedRelease &source);

// Reads the host, plans the upgrade of `instance` and runs it (runPairing, with `callbacks`: its verify is the check that the new
// helper answers with the expected build, and a failure from the switch on, or a verify error, puts the previous one back;
// confirmRollback is not asked). It holds the host's PairHostLock (`host_busy` when another pairing or update has it). Refused before
// anything changes: a host where the helper is not installed any more, a plan that needs a person (model folders, an address off the
// tailnet, unit arguments the rewrite would drop), an entry whose address is not the one the update would write (the person edited it:
// an update never undoes that; `fugue pair` in a terminal settles it), and any plan problem.
//
// `Mode::Install` is the same run for an ssh entry whose host has no helper yet (Settings' "Install helper", the window's `fugue pair
// --ssh <dest>`): it needs the plan to be an install, not an upgrade (a host that has one is refused: Update does that), and the entry
// gets the `managed` mark from it, so host updates keep it afterwards. Nothing else differs: the same plan, lock, rollback and check.
enum class UpdateMode { Upgrade, Install };
PairOutcome updateManagedHelper(const ProviderInstance &instance, const PairOptions &options, RemoteShell &shell, const QString &providersPath,
                                PairCallbacks callbacks, UpdateMode mode = UpdateMode::Upgrade);

// The ssh destination an entry stands for, as an install reaches it (never a managed mark: the entry has none yet), or nullopt when its
// address is no valid destination or it is not an ssh entry.
std::optional<ManagedHost> installTarget(const ProviderInstance &instance);
// Like helperUpdateOptions for an install on `target`: the entry's own model folders (the host's usual ones when it has none).
PairOptions helperInstallOptions(const ProviderInstance &instance, const ManagedHost &target, const SignedRelease &source);

// The pairing options of the helper install on a RunPod pod (spec "RunPod as an ssh host" 3.2): a release install only (Build is never
// offered for a pod), ssh (no unit, key or address), from the verified `source`. With a network volume (`state.volumeId`) the helper
// lives in /workspace/fugue/lib with the models and cache beside it in /workspace; without one it is in the default folder and the models
// and cache are under ~/fugue. The pod is no provider entry: runPodInstall takes the save step out.
PairOptions podInstallOptions(const RunPodState &state, const SignedRelease &source);

// What the pod's helper says of itself, asked by the verify of runPodInstall for the helper it just installed (a session on the pod,
// restarted first). `candidate` is the plan's entry: its `helper` setting is the program that was installed.
using PodDescribe = std::function<Result<Description>(const ProviderInstance &candidate)>;

// Installs or upgrades the helper on pod `podId` through `shell` (planPairing, then runPairing without its save step), holding the
// PairHostLock `runpod-<podId>`. Then it asks `describe` and the helper must report `expected` (updatedBuildProblems); another answer, or
// none, puts the previous helper back (on a first install: removes it), as a host update does. Refused with `usage`: options that are not
// an ssh release install (Build), or a plan that needs a person (no model folders, an address).
PairOutcome runPodInstall(const QString &podId, const PairOptions &options, RemoteShell &shell, const PodDescribe &describe, const EnginePins &expected,
                          PairCallbacks callbacks = {});

// Takes the helper of `instance` off `target`, its managed mark (Settings' trash, "Uninstall"; a hand-made entry's host is never touched): the plan of `fugue pair <host> --remove` for a paired unit
// (the service stops, the unit and the program go; the key file stays) or `fugue pair --ssh <dest> --remove --uninstall` for an ssh host
// (the program goes; refused while anything on the host runs it). It holds the host's PairHostLock and runs only the host's steps: the
// entry is the caller's to remove (Settings' removeProvider, which also forgets the consent).
PairOutcome uninstallHelper(const ProviderInstance &instance, const ManagedHost &target, RemoteShell &shell, const PairCallbacks &callbacks = {});

// After an update: the helper must report `expected` (an update that answers with another build is a failure, and is put back).
Errors updatedBuildProblems(const QString &name, const Description &described, const EnginePins &expected);

} // namespace fugue
