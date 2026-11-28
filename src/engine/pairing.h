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
#include <QString>
#include <QStringList>

#include <functional>

#include "engine/error.h"
#include "engine/providers.h"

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
    virtual RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) = 0;
};

// The system `ssh`, BatchMode (no password prompt, so a host that needs one fails at once), the host as the person's ssh config names
// it. `cancelled` is polled while a command runs; true stops it.
class SshShell : public RemoteShell {
public:
    explicit SshShell(QString host, std::function<bool()> cancelled = {});
    RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) override;
    // A host that ssh could take for an option, or that has a character a config name never has.
    static bool validHost(const QString &host);
    // The ssh arguments for `command`.
    QStringList arguments(const QString &command) const;

private:
    QString m_host;
    std::function<bool()> m_cancelled;
};

// What the host is, from detectRemote().
struct RemoteState {
    QString home;
    QString arch;             // uname -m: x86_64, aarch64
    QString os;               // uname -s
    bool nvidia = false;      // nvidia-smi answers
    QString gpu;              // its first GPU's name
    QString cudaVersion;      // from nvidia-smi's header
    bool nvcc = false;        // a CUDA toolkit (needed to build)
    QString tailnetIp;        // `tailscale ip -4`, empty without a tailnet
    bool systemdUser = false; // `systemctl --user` works
    bool linger = false;      // loginctl: lingering is on for the user
    bool curl = false;
    bool zstd = false;
    bool tar = false;
    bool keyExists = false;
    QStringList candidateFolders; // model folders found at the usual places
    QStringList installed;        // backends whose binary is in ~/.local/lib/fugue
    // An existing fugue-helper.service, read from the host.
    bool hasUnit = false;
    QString unitText;
    QString unitBackend;      // cuda, vulkan, cpu from the binary's name
    QString unitListen;
    int unitPort = 0;
    QString unitKeyFile;
    QStringList unitModels;
    // Links under the model roots that leave them: {link, target}, found by a read-only scan of the roots in `scannedRoots`.
    QList<QPair<QString, QString>> outsideLinks;
    QStringList scannedRoots;
};

// The ExecStart of a helper unit: its binary and flags. `home` replaces %h. Empty binary when there is no ExecStart.
struct UnitExec {
    QString binary;
    QString backend;
    QString listen;
    int port = 0;
    QString keyFile;
    QStringList models;
};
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
    QString releaseBase;         // https://github.com/<repo>/releases/download/<tag>; a test gives a file:// folder
    QString sourceRoot;          // a checkout, for Build: helper/ and bin/build-helper
    bool remove = false;
    bool forgetKey = false;      // with remove: the key file goes too
    bool enableLinger = false;   // asked and agreed by the person
    bool jobsNice = true;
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
    ProviderInstance provider; // what is written here (the key is added by the run)
    QString unitText;
    bool ok() const { return !hasErrors(problems); }
};

// The helper's default port, and the unit's and key's places on the host.
constexpr int kPairDefaultPort = 8765;

// Whether `address` can be bound by a paired helper: not empty, not 0.0.0.0, not ::.
bool bindableAddress(const QString &address);
// The provider name for a host: `user@`, the domain and a port are dropped; an address is kept whole.
QString shortHostName(const QString &host);
// The helper unit's text.
QString pairUnitText(const QString &binary, const QString &listen, int port, const QStringList &models, const QString &keyFile);
// '...' quoting for POSIX sh.
QString shellQuote(const QString &text);
// The release asset for a host, or empty (then `why` says what exists).
QString releaseAssetFor(const RemoteState &state, QString *why = nullptr);

PairPlan planPairing(const PairOptions &options, const RemoteState &state);

// The read-only commands detectRemote runs, shown to the person before they run. Each is a whole `sh` command.
QString detectionScript();
QString linkScanScript(const QStringList &roots);
// Runs the detection (and the link scan of the roots that apply). An error when the host cannot be reached or answers nothing.
Result<RemoteState> detectRemote(RemoteShell &shell, const QStringList &namedRoots, const std::function<void(const QString &)> &shown = {});

struct PairCallbacks {
    std::function<void(int index, const PairStep &step)> stepStarted;
    std::function<void(int index, const PairStep &step, bool ok)> stepDone;
    std::function<void(const QString &line)> line;
    std::function<bool()> cancelled;
};

struct PairOutcome {
    Errors errors;
    bool ok = false;
    int stepsDone = 0;
    ProviderInstance provider; // as written, with its key (empty after a removal)
    bool removed = false;
};

// Runs the steps in order; the first failure stops it and says which step. `providersPath` is the providers.json written.
PairOutcome runPairing(const PairPlan &plan, RemoteShell &shell, const QString &providersPath, const PairCallbacks &callbacks = {});

} // namespace fugue
