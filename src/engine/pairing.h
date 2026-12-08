#pragma once

// `fugue pair <ssh-host>` (epic #735, spec 8.7, 13.1): sets a paired host's helper up over ssh in one command.
//
// Three parts, each testable alone:
//   - detectRemote()  reads the host through a RemoteShell (read-only commands) into a RemoteState;
//   - planPairing()   turns options and a RemoteState into a PairPlan: the steps, each a remote command or a local change, or
//                     the problems that stop it. A pure function: no ssh, no files;
//   - runPairing()    runs the steps through a RemoteShell, then writes or removes the provider entry here.
// The real RemoteShell is SshShell (the system `ssh`, BatchMode); the tests use a shell that runs the command in a scratch HOME.
//
// Nothing secret is ever part of a command line: the key is made on the host, read back over the command's stdout and stored in
// providers.json; a step shows its command exactly as it runs.

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QLockFile;

#include "engine/error.h"
#include "engine/onnx_addon.h"
#include "engine/providers.h"
#include "engine/ssh_session.h"

namespace fugue {

// The result of one remote command.
struct RemoteResult {
    int exitCode = 0; // 255 and more for ssh itself failing; a start failure is -1
    QByteArray out;
    QString err;
};

// Runs one POSIX `sh` command on the host. `line` is called with each line the command writes (stdout and stderr), as it comes.
class RemoteShell {
public:
    virtual ~RemoteShell() = default;
    // false while a rollback runs: a Ctrl-C must not stop the command that puts things back.
    virtual void setCancellable(bool) {}
    virtual RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) = 0;
};

// The system `ssh`, BatchMode (no password prompt, so a host that needs one fails at once), the host as the person's ssh config names
// it. `cancelled` is polled while a command runs; true stops it.
class SshShell : public RemoteShell {
public:
    // `jump` is ssh's -J (an ssh provider's jump host); empty for none.
    explicit SshShell(QString host, std::function<bool()> cancelled = {}, QString jump = {});
    // A host with an ssh target (a RunPod pod): reached by the same arguments as its session (sshTargetArguments).
    explicit SshShell(SshHost host, std::function<bool()> cancelled = {});
    RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) override;
    void setCancellable(bool on) override { m_cancellable = on; }
    // A host that ssh could take for an option, or that has a character a config name never has.
    static bool validHost(const QString &host);
    // The ssh arguments: the host and `/bin/sh -s`, a command that every login shell (fish, csh, nu...) takes as it is. The command
    // itself travels on stdin (scriptFor), so no login shell ever parses it.
    QStringList arguments() const;
    // What goes to `sh -s`: the command written to a temporary file on the host and run by /bin/sh with `payload` as its stdin
    // (the payload as base64 in a here-document, so any bytes pass). The command never reads the script's own stdin.
    static QByteArray scriptFor(const QString &command, const QByteArray &payload);

private:
    SshHost m_target; // destination, jump and the target fields
    std::function<bool()> m_cancelled;
    bool m_cancellable = true;
};

// What the host is, from detectRemote().
struct RemoteState {
    QString home;
    QString arch;             // uname -m: x86_64, aarch64
    QString os;               // uname -s
    bool nvidia = false;      // nvidia-smi answers
    QString gpu;              // its first GPU's name
    QString cudaVersion;      // from nvidia-smi's header
    QString driver;           // nvidia-smi's driver_version ("580.95.05"), empty when it does not say
    // The ONNX CUDA add-on in <helper folder>/onnx-cuda (engine/onnx_addon.h): there when its manifest.json is; the stamp of the tarball
    // it came from, and "<addon_version>, ONNX Runtime <version>" from the manifest.
    bool addonInstalled = false;
    QString addonSha;
    QString addonVersion;
    bool nvcc = false;        // a CUDA toolkit (needed to build)
    QString tailnetIp;        // `tailscale ip -4`, empty without a tailnet
    bool systemdUser = false; // `systemctl --user` works
    bool linger = false;      // loginctl: lingering is on for the user
    bool curl = false;
    bool zstd = false;
    bool tar = false;
    bool bash = false;
    bool cmake = false;
    bool keyExists = false;
    QStringList running;          // backends whose installed helper binary is executed by a process now (any unit, any user process)
    bool serviceActive = false;   // `systemctl --user is-active fugue-helper.service`: a helper of the host's own runs now
    QStringList candidateFolders; // model folders found at the usual places
    QStringList installed;        // backends whose binary is in ~/.local/lib/fugue
    bool vulkanLoader = false;    // libvulkan.so.1 is there (the Vulkan helper needs it)
    // An existing fugue-helper.service, read from the host.
    bool hasUnit = false;
    QString unitText;
    QString catText;          // `systemctl --user cat fugue-helper.service`: the unit wherever systemd finds it, and its drop-ins
    QString unitBackend;      // cuda, vulkan, cpu from the binary's name
    QString unitListen;
    int unitPort = 0;
    QString unitKeyFile;
    QStringList unitModels;
    QStringList unitExtra;       // arguments of ExecStart this tool does not know: a rewrite would drop them
    QStringList unitKept;        // the fetch-cache flags and values of the unit (UnitExec::kept): a rewrite writes them again
    QStringList dropIns;         // files that add to the unit (systemctl --user cat)
    bool dropInExec = false;     // one of them sets ExecStart
    // Links under the model roots that leave them: {link, target}, found by a read-only scan of the roots in `scannedRoots`.
    QList<QPair<QString, QString>> outsideLinks;
    QStringList scannedRoots;
};

// The ExecStart of a helper unit: its binary and flags. `home` replaces %h. Empty binary when there is no ExecStart.
struct UnitExec {
    QStringList extra; // arguments that are none of the flags below
    QStringList kept;  // fetch-cache flags with their values (--cache, --cache-max, --fetch-hosts): a rewrite keeps them
    QString binary;
    QString backend;
    QString listen;
    int port = 0;
    QString keyFile;
    QStringList models;
};
// Reads like systemd: `\` line continuations, the prefixes - @ : + ! of the program, single and double quotes, backslash escapes, an
// empty `ExecStart=` that resets, the last effective one winning. A repeated flag takes its last value, as the helper does.
UnitExec parseUnitExec(const QString &unitText, const QString &home);

// The text a read gives (the output of the detection script): `key=value` lines, the unit between `unit_begin` and `unit_end`.
RemoteState parseDetection(const QString &text);

// The roots the link scan looks in for these options and this state: the ones named, else the unit's, else the candidates.
QStringList rootsToScan(const QStringList &named, const RemoteState &state);

struct PairOptions {
    QString host;                // as ssh knows it
    QString name;                // the provider's name; empty: the host's short name
    int port = 0;                // 0: the unit's, else 8765
    QStringList models;          // roots; `~/` is the host's home
    bool addLinkTargets = false; // also add the folders the links under the roots point to
    QString listen;              // an address to bind when there is no tailnet; never 0.0.0.0
    enum class Source { Release, Build } source = Source::Release;
    QString releaseBase;         // https://github.com/<repo>/releases/download/<tag> (or .../helper-main); a test gives a file:// folder
    QString releaseLabel;        // what the plan calls it: "release v0.1.0", "helper-main pre-release"; empty: "release"
    QString sourceRoot;          // a checkout, for Build: helper/ and bin/build-helper
    bool remove = false;
    bool forgetKey = false;      // with remove: the key file goes too
    bool enableLinger = false;   // asked and agreed by the person
    bool jobsNice = true;
    QString keyFile;             // an absolute path (or ~/...) on the host; else the unit's, else ~/.config/fugue/helper.key
    // The sha256 of each asset of the release, by file name, from its SHA256SUMS after its signature was verified here
    // (engine/release_signing.h, fetchSignedRelease). A release install needs the line of its asset.
    QMap<QString, QString> assetSha256;
    bool allowOtherAddress = false; // the person agreed to an address that is not on the tailnet or this host
    bool sourceDirty = false;       // helper/ or bin/build-helper differ from HEAD (the caller checks)
    bool sourceIsGit = false;
    bool allowDirty = false;        // --dirty: send the working tree, not HEAD
    // `--ssh` (spec 8.7, 13.1): an `ssh` provider. The program is installed or upgraded as for a paired host, but no unit, key, listen
    // address or tailnet: Fugue starts the helper per session. The entry is {type ssh, address ssh://<host>, helper, jump?, models?, cache?}.
    bool ssh = false;
    bool uninstall = false;         // ssh and remove: the program goes too (else only the entry)
    QString jump;                   // ssh: the entry's jump host (-J); kept from the entry when empty
    QString cache;                  // ssh: the entry's --cache folder on the host; kept when empty
    // Where the helper program and its libraries are installed (a RunPod pod's network volume): an absolute plain path on the host; empty:
    // ~/.local/lib/fugue. The detection (detectRemote's `libDir`) must be given the same folder, so it finds what is installed there.
    QString libDir;
    // The longest the ONNX CUDA add-on's download may take (seconds, retries included: fugue_dl stops it there), whatever the host's speed.
    int addonMaxSeconds = 1500;
};

// One step of a plan.
struct PairStep {
    enum class Kind {
        Remote,       // a command on the host
        ReadKey,      // a command whose stdout is the key (never shown, never logged); kept for SaveProvider
        SaveProvider, // here: add or update the provider entry
        RemoveProvider,
    };
    Kind kind = Kind::Remote;
    QString title;    // one line for a person
    QString command;  // Remote and ReadKey: exactly what runs, as POSIX sh
    QByteArray stdinBytes;
    QString stdinNote; // what the stdin is, for the display ("the unit file", "helper/ and bin/build-helper as a tar")
    QStringList localStdinArgv; // when set, the stdin is that local command's stdout (tar of the sources)
    QString localStdinDir;      // its working folder
    bool changes = true;        // false for a check that changes nothing
    bool showOutput = false;    // long: its lines are progress
    // The ONNX CUDA add-on: runs only after the whole plan went well (the helper is live, checked and its marker removed), and never fails
    // or cancels the run: a failure, a timeout or a stop is a note in the outcome (failNote says what that means for the person).
    bool optional = false;
    QString failNote;
};

struct PairPlan {
    Errors problems;         // errors stop the plan; warnings go with it
    QList<PairStep> steps;
    QString mode;            // install, upgrade, remove
    QString backend;
    QString asset;           // the release asset, for a release install
    QStringList roots;
    QStringList linkTargets; // folders the links under the roots lead to that are not roots yet
    QStringList candidates;  // folders to offer when no roots are known (the plan then has no steps)
    bool needsModels = false;
    bool cacheDefaulted = false; // an ssh host: the entry's cache is the default ~/fugue-cache, not what --cache said
    QString confirmAddress;  // an address off the tailnet: the plan has no steps until the person agrees (PairOptions::allowOtherAddress)
    PairStep rollback;       // puts back what this run's switch changed, and only that (Remote); empty command: nothing to do
    PairStep cleanup;        // after a whole run went well: removes this run's switch marker (best effort); empty command: nothing
    int rollbackFrom = -1;   // a failure at this step or later runs it
    OnnxAddonDecision onnxAddon; // what the plan does about the ONNX CUDA add-on (a release install only)
    ProviderInstance provider; // what is written here (the key is added by the run)
    QString unitText;
    bool ok() const { return !hasErrors(problems); }
};

// The helper's default port, and the unit's and key's places on the host.
constexpr int kPairDefaultPort = 8765;

// What a helper may listen on. Refused: anything that is not a literal IP address (hostnames, brackets, zones), every form of the
// unspecified address (0.0.0.0, ::, ::ffff:0.0.0.0, ::0, 0.0.0.0/8), broadcast and multicast. Trusted: the tailnet (100.64.0.0/10,
// fd7a:115c:a1e0::/48) and loopback. Other: a private or public address the key would cross in clear over http: it needs a yes.
enum class AddressKind { Refused, Trusted, Other };
AddressKind classifyAddress(const QString &address);
bool bindableAddress(const QString &address); // not Refused
// The provider name for a host: `user@`, the domain and a port are dropped; an address is kept whole.
QString shortHostName(const QString &host);
// The helper unit's text.
QString pairUnitText(const QString &binary, const QString &listen, int port, const QStringList &models, const QString &keyFile,
                     const QStringList &kept = {});
// '...' quoting for POSIX sh.
QString shellQuote(const QString &text);
// The helper a release installs on a host: "cuda", or "vulkan" on an x86_64 host whose NVIDIA driver is known and older than kCudaMinDriver.
QString releaseBackendFor(const RemoteState &state);
// The release asset for a host, or empty (then `why` says what exists).
QString releaseAssetFor(const RemoteState &state, QString *why = nullptr);

PairPlan planPairing(const PairOptions &options, const RemoteState &state);

// The read-only commands detectRemote runs, shown to the person before they run. Each is a whole `sh` command.
// `libDir`: the folder the helper program lives in (PairOptions::libDir); empty: ~/.local/lib/fugue.
QString detectionScript(const QString &libDir = {});
QString linkScanScript(const QStringList &roots);
// Runs the detection (and the link scan of the roots that apply). An error when the host cannot be reached or answers nothing.
Result<RemoteState> detectRemote(RemoteShell &shell, const QStringList &namedRoots, const std::function<void(const QString &)> &shown = {},
                                 const QString &libDir = {});

struct PairCallbacks {
    std::function<void(int index, const PairStep &step)> stepStarted;
    std::function<void(int index, const PairStep &step, bool ok)> stepDone;
    std::function<void(const QString &line)> line;
    // A download's progress (download_progress.h), as the one formatted text it is now: `Download ONNX CUDA add-on  412 / 1,200 MB  18 MB/s
    // about 45 s left`. The caller shows it in place of the last one. Null: progress is not shown (and never goes to `line`).
    std::function<void(const QString &text)> progress;
    std::function<bool()> cancelled;
    // The optional steps (the ONNX CUDA add-on) are not run by runPairing but handed back in the outcome: the caller runs them when it wants,
    // with the limits it wants (a RunPod start has a ready limit that a 1.1 GB download must not be able to cancel).
    bool deferOptional = false;
    // Called with the provider as it would be saved (address and key), after the unit runs and before the entry is written: the check
    // that the helper answers. Errors from it (an error, not a warning) roll the host back and nothing is written here.
    std::function<Errors(const ProviderInstance &)> verify;
    // Asked before a rollback that follows a failed `verify` (a person may prefer to look at the new helper first). Null: yes.
    std::function<bool()> confirmRollback;
};

struct PairOutcome {
    Errors errors;
    bool ok = false;
    int stepsDone = 0;
    ProviderInstance provider; // as written, with its key (empty after a removal)
    bool removed = false;
    bool rolledBack = false;
    QStringList notes;         // things to tell the person that are not errors (a kept setting, an add-on that did not install)
    QString addonFailure;      // why the add-on's own step failed, in the host's words (curl's line), with no sentence around it; "" when it did not
    OnnxAddonDecision onnxAddon; // where the ONNX CUDA add-on stands after the run (the plan's, with Installed once its step went well)
    QList<PairStep> deferred;    // optional steps not run because the caller asked (PairCallbacks::deferOptional): runOptionalSteps runs them
};

// Runs the steps in order; the first failure stops it and says which step. `providersPath` is the providers.json written.
// Puts the previous program, libraries and unit back and restarts (the plan's rollback), when the plan went as far as switching. Used
// when the helper starts but does not answer. `rolledBack` of the outcome is false when there was nothing to go back to.
PairOutcome rollbackPairing(const PairPlan &plan, RemoteShell &shell, const PairCallbacks &callbacks = {});
PairOutcome runPairing(const PairPlan &plan, RemoteShell &shell, const QString &providersPath, const PairCallbacks &callbacks = {});
// Runs `steps` (the optional ones): each failure, timeout or stop is a note in `outcome`, never an error, and `outcome.onnxAddon` follows.
// `shell` is the caller's own, so its stop is the caller's choice. Called by runPairing at the end of a whole run unless the caller deferred them.
void runOptionalSteps(const QList<PairStep> &steps, RemoteShell &shell, PairOutcome &outcome, const PairCallbacks &callbacks = {});

// One `fugue pair` or host update (engine/helper_update.h) of a host at a time on this machine, across processes: a lock file in the
// state folder, by host. Held while the object lives; a lock left by a process that died is taken over.
class PairHostLock {
public:
    // `waitMs`: how long to keep trying for a lock another process holds (0: one try).
    explicit PairHostLock(const QString &host, int waitMs = 0);
    ~PairHostLock();
    // Whether a live process (this one included) holds `host`'s lock, judged as QLockFile judges a lock stale (its owner's pid is gone, or is
    // another program now), without taking it: a look that took it, however briefly, could make the holder-to-be's one try fail.
    static bool heldByAnyone(const QString &host, qint64 maxAgeMs = 0) { return holder(host, maxAgeMs) != 0; }
    // Who holds `host`'s lock, judged as heldByAnyone: its pid, -1 for another computer, 0 for nobody. `maxAgeMs` > 0: a lock taken longer ago
    // than that is nobody's, whatever its holder (a live but stuck one: a stopped CLI, a hung ssh), for a caller that knows its holders' cap.
    static qint64 holder(const QString &host, qint64 maxAgeMs = 0);
    bool locked() const { return m_locked; }
    // `host_busy`, for a lock that could not be taken.
    Error busy() const;

private:
    QString m_host;
    std::unique_ptr<QLockFile> m_file;
    bool m_locked = false;
};

} // namespace fugue
