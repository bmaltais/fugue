#pragma once

// The ssh transport of an `ssh` provider instance (spec 8.7, "An SSH host"; epic #735): Fugue's helper on any machine the person can
// ssh into, reached through a tunnel to the helper's HTTP server, so every operation of a paired helper (upload, kept outputs, linked
// jobs, fetch, models, describe) works unchanged.
//
//   ssh -T -o BatchMode=yes -o ExitOnForwardFailure=yes -o ControlPath=none ... [-J jump]
//       -L <local socket>:127.0.0.1:<port> -- <destination> /bin/sh -s
//
// The remote script (sshScript) is sent on ssh's stdin, never in argv: it writes a fresh per-session key to a 0600 file, starts
// `<helper> --serve-http --listen 127.0.0.1 --port <port> --key-file <file> ...` and ends the helper when stdin closes (Fugue ends, ssh
// dies, the session is stopped). The local end is a Unix socket (mode 0600, in a 0700 folder of the runtime directory), spoken to with
// Qt's `unix+http` scheme (tests/engine/test_unix_http.cpp proves only that no proxy is used): no TCP port another user could take. Fugue sends nothing to it before
// the helper has printed its serving line, which it prints only after its bind succeeded.
//
// One SshSession per host (by its settings) per process, shared by every provider of that host, whatever thread it is on. It lives
// on a thread of its own. A session that ends (ssh dies, or the idle stop) ends its generation: the providers fail the jobs of that
// generation, and the next operation that may start one makes generation n+1.

#include <QByteArray>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

class QLocalSocket;

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "engine/error.h"
#include "engine/providers.h"

namespace fugue {

// How long a cold ssh session may take to come up (ssh, the forward, the helper): an answer from a host that was not up waits this long.
constexpr int kSshStartTimeoutMs = 30000;

// What makes one session: the settings of an `ssh` instance (providers.json: address "ssh://<destination>", jump, helper, models,
// cache, cache_max_gb, idle_timeout_s). Two instances with the same of these share a session.
struct SshHost {
    QString name;        // the instance's name, in messages only
    QString destination; // as the person's ssh config names it: an alias or user@host
    QString jump;        // ssh's -J syntax; empty for none
    QString hostName;    // the HostName consent judged, passed as -o HostName so ssh connects to exactly that (empty: the configuration's)
    QString helper;      // the program on the host; empty: the first installed fugue-helper-{cuda,vulkan,cpu}
    QString models;      // folders on the host, separated by ':'; empty: the usual ones that exist
    QString cache;       // --cache on the host; empty for none
    double cacheMaxGb = 0;
    int idleMs = 600000;      // the session ends this long after the last job activity
    int firstIdleMs = 120000; // ... or this long after it began, when it has not run a job (a picker must not hold a GPU for long)
    int startTimeoutMs = kSshStartTimeoutMs;
    // An "ssh target" of a host Fugue made itself (a RunPod pod): how ssh reaches it, apart from the person's ssh configuration. All empty/0
    // for an `ssh` instance, whose argv is then exactly what it was. See sshTargetArguments.
    int port = 0;              // -p; 0: none
    QString identityFile;      // -i, with IdentitiesOnly and no agent
    QString knownHostsFile;    // the only known_hosts (the system's is /dev/null)
    QString hostKeyAlias;      // the name the host key is filed under
    bool noUserConfig = false; // -F none: the person's ~/.ssh/config and /etc/ssh/ssh_config do not apply
    bool strictHostKey = false; // StrictHostKeyChecking=yes; false with a known_hosts file: accept-new (the first connect)
    QString stateHome;         // XDG_STATE_HOME for the helper on the host; empty: not set

    QString fingerprint() const;
};

// The host of an instance (its address without "ssh://", and its settings).
SshHost sshHostOf(const ProviderInstance &instance);
// `address` is "ssh://<destination>": the destination, empty when it is not.
QString sshDestinationOf(const QString &address);
// A destination or a jump list that ssh cannot take for an option (no leading '-', no spaces or control characters).
bool validSshDestination(const QString &destination);
bool validSshJump(const QString &jump);
// The program: $FUGUE_SSH (tests), else "ssh".
QString sshProgram();
// What `ssh -G` says of a destination (it reads the configuration and does not connect): the `HostName` ssh would connect to, and whether
// it goes through another host (ProxyJump or ProxyCommand), which makes a private or loopback HostName the proxy's network, not the person's.
struct SshResolved {
    QString host;         // empty when ssh cannot say (a failure or a timeout)
    bool proxied = false; // ProxyJump or ProxyCommand other than none
};
// Memoized per destination, ssh program and ~/.ssh/config's time (a failure or timeout for a minute). Blocks for at most 2 s (a `Match exec`
// is the person's own command): the command line and the session use it. Used for the consent question (engine/remote_consent.h).
SshResolved sshResolve(const QString &destination);
// The same without ever waiting: what is memoized, else {} while the answer is asked for on a pool thread (`sshResolvedChanged` is emitted when it
// comes). The window uses this (its redraws must not wait on ssh), after sshResolveInBackground(true).
SshResolved sshResolveCached(const QString &destination);
void sshResolveInBackground(bool on);
QObject *sshResolvedNotifier(); // signal `changed()` when a background answer arrived
QString sshResolvedHost(const QString &destination); // sshResolve(...).host, or the cached one in the window
// Whether the consent rule must treat this instance's host as the jump's network: a jump setting, or a proxy in ssh's configuration.
bool sshGoesThroughAProxy(const ProviderInstance &instance);

// The part of ssh's arguments that says WHERE and AS WHOM: -F none, -o HostName, -J, -p, -i and the known_hosts options. Before the `--`; the
// session (sshArguments) and the install (SshShell) both use it, so they reach a host the same way. An `ssh` instance gets only HostName and -J.
QStringList sshTargetArguments(const SshHost &host);
// The target's fields are ones ssh can take: port 1-65535 (0: none), absolute paths with no control characters, an alias of [a-z0-9-].
bool validSshTarget(const SshHost &host);

// ssh's arguments for a session whose local end is `socketPath` and whose helper listens on the host's `port`. With `unixDir` (an absolute
// folder on the host) a second forward, `localUnix` to `<unixDir>/sock`, is given too: the one a helper that serves on a Unix socket
// (--socket) is reached by. Which of the two carries the session is known from the helper's serving line.
QStringList sshArguments(const SshHost &host, const QString &socketPath, int port, const QString &localUnix = {}, const QString &unixDir = {});
// The script sent on ssh's stdin. `key` is in it, so it is never logged. Options newer than the first helper (--socket in `unixDir`,
// --exit-on-stdin-eof, --idle-exit) are given only to a helper whose usage lists them.
QByteArray sshScript(const SshHost &host, const QByteArray &key, int port, const QString &unixDir = {});
// Tests: how often (ms, 0: the 1 s it is) the host's watcher looks whether the helper has ended, before it removes the session's key and
// folders. Read each time a script is made.
void setSshWatchPeriodForTest(int ms);
// The line the helper prints once it listens, on TCP and on its Unix socket.
QString sshServingLine(int port);
QString sshServingUnixLine(const QString &unixDir);
// Why a session did not start or ended, from its output (ssh's own lines and the script's `fugue-ssh:` lines).
struct SshProblem {
    QString message; // one sentence, plain
    QString hint;    // what to do
    QString line;    // the line of the output it is about, trimmed and printable
    bool helperMissing = false; // the script found no helper at the path
    bool noModelFolders = false; // the script found none of the usual model folders and none was set
    bool known = false; // one of the cases below (a host key, a login, a forward...), not just ssh's last line
};
SshProblem sshProblem(const QString &log, const SshHost &host);

// The way to one session's helper.
struct SshTunnel {
    QString socket;    // the local Unix socket (FullLocalServerNameAttribute)
    QString authority; // the host of the request URL, one per socket: Qt's connection cache is keyed by the URL's host, not the socket
    QByteArray key;    // the bearer key of this session
    quint64 generation = 0;
    bool valid() const { return generation != 0; }
};

class SshSession : public QObject, public std::enable_shared_from_this<SshSession> {
    Q_OBJECT

public:
    // `error` is set (provider_unreachable) when the session could not start; the tunnel is then not valid.
    using Ready = std::function<void(const SshTunnel &tunnel, const Error &error)>;

    // The session of this host: made on first use, kept for the process.
    static std::shared_ptr<SshSession> forHost(const SshHost &host);
    // Ends every session (the application's quit) and waits for them. Also for a test: it forgets the sessions.
    static void stopAll();

    const SshHost &host() const { return m_host; }

    // Starts the session when it is not up, and calls `ready` on `context`'s thread when it is (or could not start). Any thread. The answer
    // comes by a queued signal connection, which is safe against `context` being destroyed meanwhile on its own thread.
    void acquire(QObject *context, Ready ready);
    // Job activity: the idle stop counts from here. Any thread.
    void touch();
    // Ends the generation that is up, as the idle stop ends it (its jobs fail as the session's end, saying `note` when there is one); the
    // next acquire starts a new one. After a host update (engine/helper_update.h): the helper that answers is then the new program, not the
    // one still running. Any thread.
    void restart(const QString &note = {});
    // The note of the last restart() that gave one ("gx10 was just updated ..."), until a session is up again; empty otherwise. A job that
    // fails because its session ended says this instead of the generic line. Any thread.
    QString restartNote() const;
    void clearRestartNote();
    // The helper that is up (or starting) began before the ONNX CUDA add-on was installed on its host, so its ONNX Runtime has no CUDA
    // provider: its generation is marked, and the next job restarts it first (restartIfStale) once nothing holds it. A session that is not
    // up needs nothing. Any thread; applied on the session's thread.
    void markStale();
    // markStale() of the session of `host`, when this process has one: none is made for it. Any thread.
    static void markStaleFor(const SshHost &host);
    bool isStale(quint64 generation) const;
    // A use of the session that a restart would kill: a job out, a request, a transfer or a fetch on the host, from any provider of any
    // instance that shares it. Held while the returned object lives. Any thread.
    using Hold = std::shared_ptr<void>;
    Hold hold();
    // Restarts the session (as restart(), with a note saying why) when `generation` is the one up, it is marked stale and nothing holds it.
    // True when it did. Any thread.
    bool restartIfStale(quint64 generation);
    // The tunnel of the generation that is up now. Any thread.
    std::optional<SshTunnel> current() const;
    bool isCurrent(quint64 generation) const;
    // The last line of ssh's output that says why a connection fails (a forward refused, a host key), plainly; empty when none.
    SshProblem lastProblem() const;
    // A warning the host's script raised once the session started (not an error): "<host> also runs Fugue's helper service; two helpers
    // share its GPU memory", when `systemctl --user is-active fugue-helper` says so. Empty when none. Any thread.
    QString notice() const;

signals:
    void acquired(quint64 ticket, const SshTunnel &tunnel, const Error &error); // the answer to an acquire (internal)
    // A generation that was up has ended: `why` is empty for the idle stop and the quit, else the plain reason. From the session's thread.
    void ended(quint64 generation, const QString &why);

private:
    enum class State { Idle, Starting, Up, Stopping };

    explicit SshSession(const SshHost &host);
    void begin();
    void attempt();
    void read();
    void line(const QString &text);
    void becameUp();
    void probeUnix();       // the helper serves on its Unix socket: is the forward to it allowed? (sshd AllowStreamLocalForwarding, Dropbear)
    void dropProbe();
    QString noUnixKey() const;
    void unixRefused();     // it is not: this host is remembered, and the session starts again on TCP
    void failed(const SshProblem &problem);
    void finished();
    void stop(const QString &why = {}); // `why`: what `ended` says (empty: the idle stop)
    void shutdownNow();
    void endProcess();
    void settle(const Error &error);
    void cleanup();
    void armIdle();

    SshHost m_host;
    State m_state = State::Idle;
    QProcess *m_process = nullptr;
    QList<quint64> m_waiters; // tickets
    SshTunnel m_tunnel;       // of the attempt that is starting or up
    int m_port = 0;
    QLocalSocket *m_probe = nullptr; // the probe of the Unix forward, while it runs
    QString m_unixDir;        // the folder on the host for the helper's Unix socket, if it can use one
    int m_attempts = 0;       // starts for one acquire round ("cannot listen": another port)
    quint64 m_generations = 0;
    QStringList m_log;        // the last lines of its output, the key scrubbed
    QByteArray m_partial;
    QString m_dir;            // the runtime folder of the attempt
    bool m_used = false;      // a job's activity was seen in this generation
    QTimer *m_idle = nullptr; // children, so they move to the session's thread with it
    QTimer *m_startLimit = nullptr;
    QTimer *m_grace = nullptr;
    bool m_terminated = false;

    mutable QMutex m_lock;
    std::optional<SshTunnel> m_current; // guarded by m_lock
    SshProblem m_problem;               // guarded by m_lock
    QString m_notice;                   // guarded by m_lock
    QString m_restartNote;              // guarded by m_lock
    quint64 m_stale = 0;                // guarded by m_lock: the generation markStale() found up
    int m_holds = 0;                    // guarded by m_lock: the Holds that live
};

} // namespace fugue
