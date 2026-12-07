#include "engine/ssh_session.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QThread>
#include <QThreadPool>
#include <QLocalSocket>

#include <atomic>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "engine/sandbox.h"

#include <QSet>
#include <cstring>

namespace fugue {

namespace {

constexpr int kSocketPathMost = 100; // sun_path is 108 bytes

QString joinSetting(const QStringList &parts) { return parts.join(QChar(0x1f)); }

bool hasControl(const QString &text) {
    for (const QChar c : text)
        if (c.unicode() < 0x20 || c.unicode() == 0x7f)
            return true;
    return false;
}

// A word for POSIX sh in single quotes; `~` and `~/` at its start are the host's home folder.
QString shellWord(const QString &value) {
    const auto quote = [](QString text) { return QLatin1Char('\'') + text.replace(QLatin1Char('\''), QStringLiteral("'\\''")) + QLatin1Char('\''); };
    if (value == QLatin1String("~"))
        return QStringLiteral("\"$HOME\"");
    if (value.startsWith(QLatin1String("~/")))
        return QStringLiteral("\"$HOME\"/") + quote(value.mid(2));
    return quote(value);
}

// "a:b:c" as a sh word each of whose folders is quoted.
QString shellPath(const QString &value) {
    QStringList words;
    for (const QString &part : value.split(QLatin1Char(':'), Qt::SkipEmptyParts))
        words.append(shellWord(part));
    return words.join(QLatin1Char(':'));
}

// Hosts whose sshd or ssh server refused the Unix-to-Unix forward (AllowStreamLocalForwarding no or remote, Dropbear): TCP is used there.
QMutex g_noUnixLock;
QSet<QString> g_noUnix;

QString hexOf(int bytes) {
    QByteArray raw(bytes, 0);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(raw.data()), bytes / 4);
    return QString::fromLatin1(raw.toHex());
}

// A folder of mode 0700 owned by this user, made when it is not there. Never a symbolic link, never another user's or a wider one: it is
// looked at with lstat and not changed (a folder of someone else's in a predictable place must not be followed or fixed up).
bool privateFolder(const QString &path) {
    const QByteArray name = QFile::encodeName(path);
    if (::mkdir(name.constData(), 0700) != 0 && errno != EEXIST)
        return false;
    struct stat info {};
    return ::lstat(name.constData(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::getuid() && (info.st_mode & 07777) == 0700;
}

// Whether something listens on the Unix socket (a session of another Fugue process is up there).
bool listening(const QString &path) {
    const QByteArray name = QFile::encodeName(path);
    sockaddr_un address {};
    if (name.size() >= int(sizeof(address.sun_path)))
        return false;
    address.sun_family = AF_UNIX;
    ::memcpy(address.sun_path, name.constData(), size_t(name.size()));
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return true; // cannot tell: not removed
    const int rc = ::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    const int why = errno;
    ::close(fd);
    return rc == 0 || why == EINPROGRESS || why == EAGAIN;
}

// The folder of one session's local socket (the socket is made in it by ssh, mode 0600): $XDG_RUNTIME_DIR/fugue/ssh-<16 hex> (0700), else a
// folder of mkdtemp under the temporary folder (0700, a name nobody can plant). Empty when none can be made.
QString makeSocketFolder() {
    if (const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR"); !runtime.isEmpty()) {
        const QString base = QDir::cleanPath(runtime) + QStringLiteral("/fugue");
        const QString leaf = base + QStringLiteral("/ssh-") + hexOf(8);
        if (!base.contains(QLatin1Char(':')) && (leaf + QStringLiteral("/s")).toUtf8().size() <= kSocketPathMost && privateFolder(base)) {
            // A Fugue that was killed leaves its folder and a socket nobody listens on: a day old and dead, it is removed. A session of another
            // process (even one that never idles out) listens, so it stays.
            const QDateTime stale = QDateTime::currentDateTime().addDays(-1);
            for (const QFileInfo &old : QDir(base).entryInfoList(QStringList{QStringLiteral("ssh-*")}, QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
                if (old.lastModified() < stale && !listening(old.absoluteFilePath() + QStringLiteral("/s")))
                    QDir(old.absoluteFilePath()).removeRecursively();
            if (::mkdir(QFile::encodeName(leaf).constData(), 0700) == 0)
                return leaf;
        }
    }
    QByteArray pattern = QFile::encodeName(QDir::tempPath() + QStringLiteral("/fugue-ssh-XXXXXX"));
    if (::mkdtemp(pattern.data()) && (QString::fromLocal8Bit(pattern) + QStringLiteral("/s")).toUtf8().size() <= kSocketPathMost)
        return QString::fromLocal8Bit(pattern);
    return {};
}

struct Registry {
    QMutex lock;
    QHash<QString, std::shared_ptr<SshSession>> sessions;
    QThread *thread = nullptr;
    bool quitHooked = false;
};

Registry &registry() {
    static Registry instance;
    return instance;
}

} // namespace

// --- the host ---------------------------------------------------------------------------------

QString SshHost::fingerprint() const {
    return joinSetting({destination, jump, helper, models, cache, QString::number(cacheMaxGb), QString::number(idleMs), QString::number(port),
                        identityFile, knownHostsFile, hostKeyAlias, noUserConfig ? QStringLiteral("1") : QStringLiteral("0"),
                        strictHostKey ? QStringLiteral("1") : QStringLiteral("0"), stateHome});
}

QString sshDestinationOf(const QString &address) {
    const QString text = address.trimmed();
    return text.startsWith(QLatin1String("ssh://"), Qt::CaseInsensitive) ? text.mid(6) : QString();
}

bool validSshDestination(const QString &destination) {
    // The host after a `user@` starts as a destination does: `me@-oProxyCommand=x` is no more a host than `-oProxyCommand=x`.
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9._@:-]*$"));
    return ok.match(destination).hasMatch() && !destination.contains(QLatin1String("@-"));
}

bool validSshJump(const QString &jump) {
    // Every hop by the rule of a destination: `a,-Efoo` is a hop that ssh would read as an option.
    const QStringList hops = jump.split(QLatin1Char(','));
    return !hops.isEmpty() && std::all_of(hops.cbegin(), hops.cend(), [](const QString &hop) { return validSshDestination(hop); });
}

namespace {
double numberOf(const QJsonValue &value) { return value.isString() ? value.toString().trimmed().toDouble() : value.toDouble(); }
} // namespace

SshHost sshHostOf(const ProviderInstance &instance) {
    SshHost host;
    host.name = instance.name;
    host.destination = sshDestinationOf(instance.address);
    const auto text = [&](const char *name) { return instance.settings.value(QLatin1String(name)).toString().trimmed(); };
    host.jump = text("jump");
    host.helper = text("helper");
    host.models = text("models");
    host.cache = text("cache");
    host.cacheMaxGb = std::max(0.0, numberOf(instance.settings.value(QStringLiteral("cache_max_gb"))));
    const double idle = instance.settings.contains(QStringLiteral("idle_timeout_s")) && !text("idle_timeout_s").isEmpty()
                            ? numberOf(instance.settings.value(QStringLiteral("idle_timeout_s")))
                            : 600;
    host.idleMs = idle <= 0 ? 0 : int(std::min(idle, 86400.0) * 1000); // 0: never
    host.firstIdleMs = host.idleMs == 0 ? 0 : std::min(host.idleMs, 120000);
    return host;
}

QString sshProgram() {
    const QString program = qEnvironmentVariable("FUGUE_SSH");
    return program.isEmpty() ? QStringLiteral("ssh") : program;
}

namespace {

struct Memo {
    SshResolved answer;
    qint64 expires = 0; // ms since epoch; 0 never (a success: its key holds the configuration's time)
};
QMutex &resolveLock() {
    static QMutex lock;
    return lock;
}
QHash<QString, Memo> &resolveMemo() {
    static QHash<QString, Memo> memo;
    return memo;
}
QSet<QString> &resolving() {
    static QSet<QString> set;
    return set;
}
std::atomic<bool> &resolveInBackground() {
    static std::atomic<bool> on{false};
    return on;
}

QString resolveKey(const QString &destination) {
    return destination + QChar(0x1f) + sshProgram() + QChar(0x1f) +
           QString::number(QFileInfo(QDir::homePath() + QStringLiteral("/.ssh/config")).lastModified().toMSecsSinceEpoch());
}

class Notifier : public QObject {
    Q_OBJECT
signals:
    void changed();
};

// Runs `ssh -G`: waits at most 2 s for it (it may run the person's `Match exec`).
SshResolved askSsh(const QString &destination) {
    SshResolved resolved;
    QProcess process;
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(sshProgram(), {QStringLiteral("-G"), QStringLiteral("--"), destination});
    if (!process.waitForStarted(1000) || !process.waitForFinished(2000)) {
        process.kill();
        process.waitForFinished(500);
        return resolved;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return resolved;
    for (const QByteArray &line : process.readAllStandardOutput().split('\n')) {
        const QString text = QString::fromUtf8(line).trimmed();
        const QString lower = text.toLower();
        const auto value = [&](int key) { return text.mid(key).trimmed(); };
        if (lower.startsWith(QLatin1String("hostname ")) && resolved.host.isEmpty())
            resolved.host = value(9);
        else if (lower.startsWith(QLatin1String("proxyjump ")) && !value(10).isEmpty() && value(10).compare(QLatin1String("none"), Qt::CaseInsensitive) != 0)
            resolved.proxied = true;
        else if (lower.startsWith(QLatin1String("proxycommand ")) && !value(13).isEmpty() && value(13).compare(QLatin1String("none"), Qt::CaseInsensitive) != 0)
            resolved.proxied = true;
    }
    return resolved;
}

SshResolved resolveNow(const QString &destination) {
    const QString key = resolveKey(destination);
    {
        QMutexLocker locker(&resolveLock());
        const auto found = resolveMemo().constFind(key);
        if (found != resolveMemo().constEnd() && (found->expires == 0 || found->expires > QDateTime::currentMSecsSinceEpoch()))
            return found->answer;
    }
    const SshResolved answer = askSsh(destination);
    QMutexLocker locker(&resolveLock());
    // An answer is kept (the configuration's time is in the key); a failure or a timeout for a minute, so a slow `Match exec` is not run on every redraw.
    resolveMemo().insert(key, {answer, answer.host.isEmpty() ? QDateTime::currentMSecsSinceEpoch() + 60000 : 0});
    return answer;
}

} // namespace

QObject *sshResolvedNotifier() {
    static Notifier *notifier = [] {
        auto *made = new Notifier; // lives for the process; its signal is for the thread the application is on
        if (QCoreApplication::instance())
            made->moveToThread(QCoreApplication::instance()->thread());
        return made;
    }();
    return notifier;
}

void sshResolveInBackground(bool on) { resolveInBackground().store(on); }

SshResolved sshResolve(const QString &destination) {
    if (!validSshDestination(destination))
        return {};
    return resolveNow(destination);
}

SshResolved sshResolveCached(const QString &destination) {
    if (!validSshDestination(destination))
        return {};
    if (!resolveInBackground().load())
        return resolveNow(destination);
    const QString key = resolveKey(destination);
    {
        QMutexLocker locker(&resolveLock());
        const auto found = resolveMemo().constFind(key);
        if (found != resolveMemo().constEnd() && (found->expires == 0 || found->expires > QDateTime::currentMSecsSinceEpoch()))
            return found->answer;
        if (resolving().contains(key))
            return {};
        resolving().insert(key);
    }
    sshResolvedNotifier(); // made here, on the calling (window) thread
    QThreadPool::globalInstance()->start([destination, key] {
        resolveNow(destination);
        {
            QMutexLocker locker(&resolveLock());
            resolving().remove(key);
        }
        QMetaObject::invokeMethod(sshResolvedNotifier(), "changed", Qt::QueuedConnection);
    });
    return {};
}

QString sshResolvedHost(const QString &destination) { return sshResolveCached(destination).host; }

bool sshGoesThroughAProxy(const ProviderInstance &instance) {
    if (!instance.settings.value(QStringLiteral("jump")).toString().trimmed().isEmpty())
        return true;
    return sshResolveCached(sshDestinationOf(instance.address)).proxied;
}

// --- the command and the script --------------------------------------------------------------

QStringList sshTargetArguments(const SshHost &host) {
    QStringList arguments;
    if (host.noUserConfig) // the person's `Host *` (ProxyJump, ControlMaster, IdentityAgent) must not apply
        arguments << QStringLiteral("-F") << QStringLiteral("none");
    if (!host.hostName.isEmpty()) // the machine consent judged, not whatever the configuration says by the time ssh reads it
        arguments << QStringLiteral("-o") << QStringLiteral("HostName=") + host.hostName;
    if (!host.jump.isEmpty())
        arguments << QStringLiteral("-J") << host.jump;
    if (host.port > 0)
        arguments << QStringLiteral("-p") << QString::number(host.port);
    if (!host.identityFile.isEmpty())
        arguments << QStringLiteral("-i") << host.identityFile << QStringLiteral("-o") << QStringLiteral("IdentitiesOnly=yes") << QStringLiteral("-o")
                  << QStringLiteral("IdentityAgent=none");
    if (!host.knownHostsFile.isEmpty())
        arguments << QStringLiteral("-o") << QStringLiteral("UserKnownHostsFile=") + host.knownHostsFile << QStringLiteral("-o")
                  << QStringLiteral("GlobalKnownHostsFile=/dev/null") << QStringLiteral("-o") << QStringLiteral("CheckHostIP=no");
    if (!host.hostKeyAlias.isEmpty())
        arguments << QStringLiteral("-o") << QStringLiteral("HostKeyAlias=") + host.hostKeyAlias;
    if (!host.knownHostsFile.isEmpty())
        arguments << QStringLiteral("-o") << (host.strictHostKey ? QStringLiteral("StrictHostKeyChecking=yes") : QStringLiteral("StrictHostKeyChecking=accept-new"));
    return arguments;
}

bool validSshTarget(const SshHost &host) {
    if (host.port < 0 || host.port > 65535)
        return false;
    for (const QString &path : {host.identityFile, host.knownHostsFile, host.stateHome})
        if (!path.isEmpty() && (!path.startsWith(QLatin1Char('/')) || hasControl(path)))
            return false;
    static const QRegularExpression alias(QStringLiteral("^[a-z0-9-]+$"));
    return host.hostKeyAlias.isEmpty() || alias.match(host.hostKeyAlias).hasMatch();
}

QStringList sshArguments(const SshHost &host, const QString &socketPath, int port, const QString &localUnix, const QString &unixDir) {
    QStringList arguments{QStringLiteral("-T"), QStringLiteral("-e"), QStringLiteral("none")};
    for (const char *option : {"BatchMode=yes", "ConnectTimeout=15", "ServerAliveInterval=15", "ServerAliveCountMax=4", "ExitOnForwardFailure=yes",
                               "StreamLocalBindUnlink=yes", "StreamLocalBindMask=0177", "ControlPath=none", "RemoteCommand=none", "ForwardAgent=no",
                               "ForwardX11=no", "LogLevel=ERROR"})
        arguments << QStringLiteral("-o") << QLatin1String(option);
    arguments << sshTargetArguments(host);
    arguments << QStringLiteral("-L") << QStringLiteral("%1:127.0.0.1:%2").arg(socketPath).arg(port);
    // OpenSSH's Unix-to-Unix forward (-L local_socket:remote_socket). It does not touch the host until a request comes, so it is harmless when
    // the helper turns out to serve on TCP, and ExitOnForwardFailure only judges the local end.
    if (!unixDir.isEmpty() && !localUnix.isEmpty())
        arguments << QStringLiteral("-L") << QStringLiteral("%1:%2/sock").arg(localUnix, unixDir);
    arguments << QStringLiteral("--") << host.destination << QStringLiteral("/bin/sh -s");
    return arguments;
}

QString sshServingLine(int port) { return QStringLiteral("fugue-helper: serving http://127.0.0.1:%1/fugue/v1/").arg(port); }

QString sshServingUnixLine(const QString &unixDir) { return QStringLiteral("fugue-helper: serving unix:%1/sock").arg(unixDir); }

namespace {
std::atomic<int> g_watchPeriodMs{0};
} // namespace

void setSshWatchPeriodForTest(int ms) { g_watchPeriodMs = ms; }

QByteArray sshScript(const SshHost &host, const QByteArray &key, int port, const QString &unixDir) {
    // A function, so the shell has read all of it before the first command runs: the watcher below reads the rest of stdin, which must
    // not be script text. Single quotes everywhere a person's value goes in.
    QString text;
    const auto add = [&](const QString &line) { text += line + QLatin1Char('\n'); };
    add(QStringLiteral("fugue_ssh_main() {"));
    add(QStringLiteral("umask 077"));
    add(QStringLiteral("exec 3<&0")); // stdin of the session: a background job gets /dev/null instead, so the watcher is given it by number
    add(QStringLiteral("h=; w=; d=; u=; us=; eof="));
    add(QStringLiteral("cleanup() { [ -z \"$h\" ] || kill \"$h\" 2>/dev/null || :; [ -z \"$w\" ] || kill \"$w\" 2>/dev/null || :; rm -rf \"$d\" \"$u\" \"$us\"; }"));
    add(QStringLiteral("trap cleanup EXIT HUP INT TERM"));
    add(QStringLiteral("d=$(mktemp -d \"${TMPDIR:-/tmp}/fugue-ssh.XXXXXX\") || exit 5"));
    add(QStringLiteral("echo $$ > \"$d/pid\""));
    // Leftovers of a session that was killed (SIGKILL runs no trap): the person's own folders, over a day old, whose shell is gone. A session
    // that has run for days (idle time 0) is alive and stays.
    // (the Unix socket's folders are fugue-ssh-<hex> in `unixDir`'s parent: they hold a pid file too)
    const QString unixSweep = unixDir.isEmpty() ? QString() : QLatin1Char(' ') + shellWord(QFileInfo(unixDir).path()) + QStringLiteral("/fugue-ssh-*");
    add(QStringLiteral("for x in \"$HOME\"/.cache/fugue/ssh-uploads/* \"${TMPDIR:-/tmp}\"/fugue-ssh.*") + unixSweep + QStringLiteral("; do"));
    add(QStringLiteral("  if [ -L \"$x\" ] || [ ! -d \"$x\" ] || [ ! -O \"$x\" ] || [ \"$x\" = \"$d\" ] || [ \"$x\" = \"$u\" ]; then continue; fi"));
    add(QStringLiteral("  p=$(cat \"$x/pid\" 2>/dev/null) || p=; case $p in ''|*[!0-9]*) ;; *) if kill -0 \"$p\" 2>/dev/null; then continue; fi ;; esac"));
    add(QStringLiteral("  if [ -n \"$(find \"$x\" -maxdepth 0 -mtime +1 2>/dev/null)\" ]; then rm -rf \"$x\"; fi"));
    add(QStringLiteral("done"));
    add(QStringLiteral("printf '%s\\n' '") + QString::fromLatin1(key) + QStringLiteral("' > \"$d/key\""));
    if (host.helper.isEmpty()) {
        add(QStringLiteral("helper=\"$HOME/.local/lib/fugue/fugue-helper-cuda\""));
        add(QStringLiteral("for c in cuda vulkan cpu; do if [ -x \"$HOME/.local/lib/fugue/fugue-helper-$c\" ]; then helper=\"$HOME/.local/lib/fugue/fugue-helper-$c\"; break; fi; done"));
    } else {
        add(QStringLiteral("helper=") + shellWord(host.helper));
    }
    add(QStringLiteral("if [ ! -x \"$helper\" ]; then echo \"fugue-ssh: no helper at $helper\" >&2; exit 4; fi"));
    // A helper service of the host's own on the same GPU: the session still starts; the person is told (SshSession::notice).
    add(QStringLiteral("if systemctl --user is-active --quiet fugue-helper.service </dev/null 2>/dev/null; then echo \"fugue-ssh: service-active\" >&2; fi"));
    if (host.models.isEmpty()) {
        add(QStringLiteral("models="));
        add(QStringLiteral("for m in \"$HOME/ComfyUI/models\" \"$HOME/fugue-models\" \"$HOME/.local/share/omarchy/agent-local/models\"; do if [ -d \"$m\" ]; then models=\"${models:+$models:}$m\"; fi; done"));
        // A host with a fetch cache is a fresh host, not a broken one: the helper starts on an empty ~/fugue-models (it must name a folder, and
        // may not use the cache as one), and the window says "No models found". With no cache either, there is nothing to fetch into.
        const QString none = QStringLiteral("echo \"fugue-ssh: no model folders\" >&2; exit 3");
        if (host.cache.isEmpty())
            add(QStringLiteral("if [ -z \"$models\" ]; then ") + none + QStringLiteral("; fi"));
        else
            add(QStringLiteral("if [ -z \"$models\" ]; then if mkdir -p \"$HOME/fugue-models\" 2>/dev/null; then models=\"$HOME/fugue-models\"; else ") + none + QStringLiteral("; fi; fi"));
    } else {
        add(QStringLiteral("models=") + shellPath(host.models));
    }
    // Options newer than the first helper are given only to a helper that lists them in its usage (the way the image's entrypoint asks): an installed
    // helper older than --upload-dir is used as it is, and then keeps the default uploads folder, which this session neither makes nor removes.
    add(QStringLiteral("usage=$(\"$helper\" --serve-http </dev/null 2>&1 || :)"));
    add(QStringLiteral("has_option() { printf '%s\\n' \"$usage\" | tr -s ' []|,' '\\n' | grep -qxF -- \"$1\"; }"));
    // On the helper's own Unix socket (--socket) in a folder this script makes (mkdir fails when the name is taken: then TCP), else on loopback TCP.
    // The folder is `unixDir`, the one the forward's remote end names.
    const QString listenTcp = QStringLiteral("set -- --serve-http --listen 127.0.0.1 --port %1 --key-file \"$d/key\" --models \"$models\"").arg(port);
    if (!unixDir.isEmpty()) {
        const QString dir = shellWord(unixDir);
        add(QStringLiteral("if has_option --socket && mkdir -m 700 ") + dir + QStringLiteral(" 2>/dev/null; then us=") + dir +
            QStringLiteral("; echo $$ > \"$us/pid\"; set -- --serve-http --socket \"$us/sock\" --key-file \"$d/key\" --models \"$models\"; else ") + listenTcp + QStringLiteral("; fi"));
    } else {
        add(listenTcp);
    }
    add(QStringLiteral("if has_option --upload-dir; then u=\"$HOME/.cache/fugue/ssh-uploads/${d##*/}\"; mkdir -p \"$u\" || exit 5; echo $$ > \"$u/pid\"; set -- \"$@\" --upload-dir \"$u\"; fi"));
    if (!host.cache.isEmpty()) {
        QString cache = QStringLiteral("if has_option --cache; then set -- \"$@\" --cache ") + shellWord(host.cache);
        if (host.cacheMaxGb > 0)
            cache += QStringLiteral(" --cache-max %1").arg(host.cacheMaxGb);
        add(cache + QStringLiteral("; fi"));
    }
    // The idle exit is a safety net behind Fugue's own idle stop (a black-holed network keeps the host's sshd, and so this script, for hours): a
    // minute later than that stop, so Fugue's wins when it can.
    if (host.idleMs > 0)
        add(QStringLiteral("if has_option --idle-exit; then set -- \"$@\" --idle-exit %1; fi").arg(host.idleMs / 1000 + 60));
    // A helper that ends itself when its stdin closes is given the session's stdin (fd 3). An older one is kept from it and a watcher reads fd 3.
    add(QStringLiteral("if has_option --exit-on-stdin-eof; then eof=1; set -- \"$@\" --exit-on-stdin-eof; fi"));
    // The helper's remembered model hashes live under XDG_STATE_HOME: set only when the host says where (a pod's network volume).
    const QString env = host.stateHome.isEmpty() ? QString() : QStringLiteral("XDG_STATE_HOME=") + shellWord(host.stateHome) + QLatin1Char(' ');
    add(QStringLiteral("if [ -n \"$eof\" ]; then ") + env + QStringLiteral("\"$helper\" \"$@\" <&3 3<&- & else ") + env +
        QStringLiteral("\"$helper\" \"$@\" </dev/null 3<&- & fi"));
    add(QStringLiteral("h=$!"));
    // Stdin ends when Fugue closes it, exits or dies, or when ssh does: the helper is ended and the key and uploads removed, even if this shell was killed.
    // With --exit-on-stdin-eof the helper ends itself and the watcher only waits for it (it must not read the stdin the helper has). A helper
    // that ended after this shell was killed is a zombie until PID 1 reaps it, and a container's PID 1 (`sleep infinity`, no --init) never
    // does: kill -0 still finds it, so its state in /proc (Z) counts as ended too.
    add(QStringLiteral("if [ -n \"$eof\" ]; then ( while kill -0 \"$h\" 2>/dev/null; do s=$(cat \"/proc/$h/stat\" 2>/dev/null) || s=; s=${s##*\\) }; "
                       "[ \"${s%% *}\" != Z ] || break; sleep %1; done; rm -rf \"$d\" \"$u\" \"$us\" ) >/dev/null 2>&1 &")
                   .arg(g_watchPeriodMs.load() > 0 ? QString::number(g_watchPeriodMs.load() / 1000.0) : QStringLiteral("1")));
    add(QStringLiteral("else ( cat <&3 >/dev/null; kill \"$h\" 2>/dev/null; rm -rf \"$d\" \"$u\" \"$us\" ) >/dev/null 2>&1 & fi"));
    add(QStringLiteral("w=$!"));
    add(QStringLiteral("rc=0; wait \"$h\" || rc=$?"));
    add(QStringLiteral("exit \"$rc\""));
    add(QStringLiteral("}"));
    add(QStringLiteral("fugue_ssh_main"));
    return text.toUtf8();
}

// --- what ssh says ----------------------------------------------------------------------------

SshProblem sshProblem(const QString &log, const SshHost &host) {
    const QString where = host.destination;
    struct Case {
        QStringList needles;
        QString message;
        QString hint;
    };
    const QList<Case> cases{
        {{QStringLiteral("REMOTE HOST IDENTIFICATION HAS CHANGED")},
         QStringLiteral("the host key of %1 has changed, so Fugue will not connect.").arg(where),
         QStringLiteral("Check that it is the right machine, then remove the old entry from ~/.ssh/known_hosts (ssh-keygen -R %1).").arg(where)},
        {{QStringLiteral("Host key verification failed"), QStringLiteral("host key is known")},
         QStringLiteral("the host key of %1 is not known yet.").arg(where),
         QStringLiteral("Run `ssh %1` once in a terminal, check the fingerprint and accept it.").arg(where)},
        {{QStringLiteral("Permission denied ("), QStringLiteral("agent refused operation"), QStringLiteral("incorrect passphrase")},
         QStringLiteral("ssh could not log in to %1 without asking you for something.").arg(where),
         QStringLiteral("Load your key into ssh-agent (ssh-add): a passphrase or password cannot be typed here.")},
        {{QStringLiteral("fugue-ssh: no helper at")},
         QStringLiteral("there is no Fugue helper on %1 at that path.").arg(where),
         QStringLiteral("Install it there (fugue pair --ssh %1), or set the Helper path of this provider.").arg(where)},
        {{QStringLiteral("fugue-ssh: no model folders")},
         QStringLiteral("%1 has none of the usual model folders.").arg(where),
         QStringLiteral("Set the Model folders of this provider.")},
        {{QStringLiteral("administratively prohibited"), QStringLiteral("Could not request local forwarding"), QStringLiteral("open failed"),
          QStringLiteral("forwarding is not allowed"), QStringLiteral("Address already in use")},
         QStringLiteral("%1 would not let ssh forward the port Fugue needs.").arg(where),
         QStringLiteral("Its sshd needs AllowTcpForwarding yes (Dropbear: no -j or -k), and your ssh config must not forbid forwarding.")},
        {{QStringLiteral("streamlocal")},
         QStringLiteral("%1 would not let ssh forward a Unix socket.").arg(where),
         QStringLiteral("Its sshd needs AllowStreamLocalForwarding yes (the default); Dropbear cannot do it.")},
        {{QStringLiteral("cannot listen on")},
         QStringLiteral("the helper on %1 could not listen on its port, three times.").arg(where),
         QStringLiteral("Try again.")},
        {{QStringLiteral("Could not resolve hostname"), QStringLiteral("Connection refused"), QStringLiteral("timed out"), QStringLiteral("No route to host"),
          QStringLiteral("Network is unreachable"), QStringLiteral("Connection closed by"), QStringLiteral("Connection reset")},
         QStringLiteral("ssh cannot reach %1.").arg(where),
         QStringLiteral("Check that `ssh %1` works in a terminal.").arg(where)},
    };
    const QStringList lines = log.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const auto clean = [](const QString &line) { return sandbox::printable(line.trimmed()).left(300); };
    for (const Case &each : cases)
        for (const QString &needle : each.needles)
            for (const QString &line : lines)
                if (line.contains(needle, Qt::CaseInsensitive)) {
                    SshProblem found;
                    found.message = each.message;
                    found.hint = each.hint;
                    found.line = clean(line);
                    found.known = true;
                    found.helperMissing = each.needles.contains(QStringLiteral("fugue-ssh: no helper at"));
                    found.noModelFolders = each.needles.contains(QStringLiteral("fugue-ssh: no model folders"));
                    return found;
                }
    const QString last = lines.isEmpty() ? QString() : clean(lines.last());
    return {QStringLiteral("ssh to %1 ended.").arg(where), QStringLiteral("Check that `ssh %1 true` works in a terminal.").arg(where), last, false};
}

// --- the session ------------------------------------------------------------------------------

SshSession::SshSession(const SshHost &host) : m_host(host) {
    m_idle = new QTimer(this);
    m_idle->setSingleShot(true);
    connect(m_idle, &QTimer::timeout, this, [this] { stop(); });
    m_startLimit = new QTimer(this);
    m_startLimit->setSingleShot(true);
    connect(m_startLimit, &QTimer::timeout, this, [this] {
        SshProblem problem = sshProblem(m_log.join(QLatin1Char('\n')), m_host);
        if (!problem.known)
            problem.message = QStringLiteral("%1 did not answer in %2 seconds.").arg(m_host.destination).arg(m_host.startTimeoutMs / 1000);
        endProcess();
        settle(makeError(QStringLiteral("provider_unreachable"),
                         QStringLiteral("%1 (ssh %2): %3%4").arg(m_host.name, m_host.destination, problem.message,
                                                                  problem.line.isEmpty() ? QString() : QStringLiteral(" ssh said: ") + problem.line),
                         problem.hint));
    });
    m_grace = new QTimer(this);
    m_grace->setSingleShot(true);
    connect(m_grace, &QTimer::timeout, this, [this] {
        if (!m_process)
            return;
        if (!m_terminated) {
            m_terminated = true;
            m_process->terminate();
            m_grace->start(5000);
        } else {
            m_process->kill();
        }
    });
}

std::shared_ptr<SshSession> SshSession::forHost(const SshHost &host) {
    Registry &reg = registry();
    QMutexLocker locker(&reg.lock);
    const QString key = host.fingerprint();
    if (const auto found = reg.sessions.constFind(key); found != reg.sessions.constEnd())
        return *found;
    if (!reg.thread) {
        reg.thread = new QThread;
        reg.thread->setObjectName(QStringLiteral("fugue-ssh"));
        reg.thread->start();
    }
    if (!reg.quitHooked && QCoreApplication::instance()) {
        reg.quitHooked = true;
        QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, QCoreApplication::instance(), [] { SshSession::stopAll(); });
        // The command line never runs an event loop, so there is no aboutToQuit: the application's destructor ends the sessions, while the
        // registry and the thread are still there (the static registry is destroyed after it).
        qAddPostRoutine([] { SshSession::stopAll(); });
    }
    std::shared_ptr<SshSession> session(new SshSession(host));
    session->moveToThread(reg.thread);
    reg.sessions.insert(key, session);
    return session;
}

void SshSession::stopAll() {
    Registry &reg = registry();
    QHash<QString, std::shared_ptr<SshSession>> sessions;
    QThread *thread = nullptr;
    {
        QMutexLocker locker(&reg.lock);
        sessions = std::exchange(reg.sessions, {});
        thread = std::exchange(reg.thread, nullptr);
    }
    for (const std::shared_ptr<SshSession> &session : std::as_const(sessions))
        QMetaObject::invokeMethod(session.get(), [session] { session->shutdownNow(); }, Qt::BlockingQueuedConnection);
    if (thread) {
        thread->quit();
        thread->wait(5000);
        delete thread;
    }
}

void SshSession::acquire(QObject *context, Ready ready) {
    static std::atomic<quint64> tickets{0};
    const quint64 ticket = ++tickets;
    // The answer is a signal to `context` over a queued connection: Qt makes that safe when `context` is destroyed on its own thread meanwhile
    // (a QPointer read here, on the session's thread, would not be). The connection is made before the request is posted.
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = connect(this, &SshSession::acquired, context,
                          [connection, ticket, ready = std::move(ready)](quint64 answered, const SshTunnel &tunnel, const Error &error) {
                              if (answered != ticket)
                                  return;
                              QObject::disconnect(*connection);
                              ready(tunnel, error);
                          }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(this, [this, ticket] {
        m_waiters.append(ticket);
        begin();
    }, Qt::QueuedConnection);
}

void SshSession::touch() {
    QMetaObject::invokeMethod(this, [this] {
        if (m_state != State::Up)
            return;
        m_used = true;
        armIdle();
    }, Qt::QueuedConnection);
}

void SshSession::restart(const QString &note) {
    if (!note.isEmpty()) {
        QMutexLocker locker(&m_lock);
        m_restartNote = note;
    }
    QMetaObject::invokeMethod(this, [this, note] { stop(note); }, Qt::QueuedConnection);
}

std::optional<SshTunnel> SshSession::current() const {
    QMutexLocker locker(&m_lock);
    return m_current;
}

bool SshSession::isCurrent(quint64 generation) const {
    QMutexLocker locker(&m_lock);
    return generation != 0 && m_current && m_current->generation == generation;
}

SshProblem SshSession::lastProblem() const {
    QMutexLocker locker(&m_lock);
    return m_problem;
}

void SshSession::clearRestartNote() {
    QMutexLocker locker(&m_lock);
    m_restartNote.clear();
}

QString SshSession::restartNote() const {
    QMutexLocker locker(&m_lock);
    return m_restartNote;
}

void SshSession::markStale() {
    // On the session's thread, where its state is: a helper that is starting may have begun before the install too.
    QMetaObject::invokeMethod(this, [this] {
        if (m_state != State::Up && m_state != State::Starting)
            return;
        QMutexLocker locker(&m_lock);
        m_stale = m_tunnel.generation;
    }, Qt::QueuedConnection);
}

void SshSession::markStaleFor(const SshHost &host) {
    Registry &reg = registry();
    QMutexLocker locker(&reg.lock);
    if (const auto found = reg.sessions.constFind(host.fingerprint()); found != reg.sessions.constEnd())
        (*found)->markStale();
}

bool SshSession::isStale(quint64 generation) const {
    QMutexLocker locker(&m_lock);
    return generation != 0 && generation == m_stale;
}

SshSession::Hold SshSession::hold() {
    {
        QMutexLocker locker(&m_lock);
        ++m_holds;
    }
    const std::shared_ptr<SshSession> self = shared_from_this();
    return Hold(self.get(), [self](void *) {
        QMutexLocker locker(&self->m_lock);
        --self->m_holds;
    });
}

bool SshSession::restartIfStale(quint64 generation) {
    {
        QMutexLocker locker(&m_lock);
        if (generation == 0 || generation != m_stale || m_holds > 0 || !m_current || m_current->generation != generation)
            return false;
        m_stale = 0;
        m_current.reset(); // over at once for every provider (tunnelDown): a job from now on waits for the next one
    }
    restart(QStringLiteral("%1's helper was restarted to load the ONNX CUDA add-on just installed.").arg(m_host.name.isEmpty() ? m_host.destination : m_host.name));
    return true;
}

QString SshSession::notice() const {
    QMutexLocker locker(&m_lock);
    return m_notice;
}

void SshSession::armIdle() {
    const int ms = m_used ? m_host.idleMs : m_host.firstIdleMs;
    if (ms > 0)
        m_idle->start(ms);
    else
        m_idle->stop();
}

void SshSession::begin() {
    switch (m_state) {
    case State::Up:
        return settle({});
    case State::Idle:
        m_attempts = 0;
        return attempt();
    case State::Starting:
    case State::Stopping: // started again when it has stopped (finished)
        return;
    }
}

void SshSession::attempt() {
    m_state = State::Starting;
    ++m_attempts;
    m_log.clear();
    m_partial.clear();
    {
        QMutexLocker locker(&m_lock);
        m_notice.clear();
        m_problem = {}; // what an earlier attempt said must not stick to this one
    }
    const auto refuse = [this](const QString &why, const QString &hint) {
        m_state = State::Idle;
        settle(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 (ssh %2): %3").arg(m_host.name, m_host.destination, why), hint));
    };
    if (m_host.destination.isEmpty() || !validSshDestination(m_host.destination))
        return refuse(QStringLiteral("the destination is empty or not one ssh can take."), QStringLiteral("Set it in Settings > Providers, as your ssh config names the host (gx10, or user@host)."));
    if (!m_host.jump.isEmpty() && !validSshJump(m_host.jump))
        return refuse(QStringLiteral("the jump host is not one ssh can take."), QStringLiteral("Use ssh's own syntax: host, user@host or a comma list."));
    if (!validSshTarget(m_host))
        return refuse(QStringLiteral("the port, key or known_hosts file is not one ssh can take."), QStringLiteral("Stop the pod and start it again."));
    for (const QString &value : {m_host.helper, m_host.models, m_host.cache})
        if (hasControl(value))
            return refuse(QStringLiteral("a setting has a line break in it."), QStringLiteral("Check the helper path, the model folders and the cache of this provider."));
    m_dir = makeSocketFolder();
    if (m_dir.isEmpty())
        return refuse(QStringLiteral("Fugue cannot make a private folder for the tunnel's socket."), QStringLiteral("Check that $XDG_RUNTIME_DIR or the temporary folder is writable."));
    do {
        m_port = 20000 + int(QRandomGenerator::system()->bounded(40961));
    } while (m_port == 8765);
    // A folder name nobody else can guess, in /tmp: the remote end of the Unix forward must be known before the script runs, so the script
    // makes this folder itself (mode 700, and fails when the name exists) instead of mktemp.
    m_unixDir = qEnvironmentVariable("FUGUE_SSH_REMOTE_TMP", QStringLiteral("/tmp")) + QStringLiteral("/fugue-ssh-") + hexOf(16); // the variable: a test seam
    if (const QMutexLocker locker(&g_noUnixLock); g_noUnix.contains(noUnixKey()))
        m_unixDir.clear(); // this host refused the Unix forward before
    // The host consent judged is the host ssh connects to: asked again here (memoized, so the same answer) and given as -o HostName.
    m_host.hostName.clear();
    if (const QString resolved = sshResolve(m_host.destination).host; !resolved.isEmpty() && !resolved.startsWith(QLatin1Char('-')) && !hasControl(resolved) &&
                                                                      !resolved.contains(QLatin1Char(' ')))
        m_host.hostName = resolved;
    m_tunnel = {};
    m_tunnel.socket = m_dir + QStringLiteral("/s");
    m_tunnel.authority = QStringLiteral("ssh-") + hexOf(8); // sshTunnelUrl's form, whatever the folder is called
    m_tunnel.key = hexOf(32).toLatin1();
    m_tunnel.generation = ++m_generations;
    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::MergedChannels);
    QProcess *process = m_process;
    connect(process, &QProcess::readyRead, this, &SshSession::read);
    connect(process, &QProcess::finished, this, [this, process] {
        if (process == m_process)
            finished();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process != m_process || error != QProcess::FailedToStart)
            return;
        m_startLimit->stop();
        const QString why = process->errorString();
        endProcess();
        settle(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 (ssh %2): ssh could not be started: %3.").arg(m_host.name, m_host.destination, why),
                         QStringLiteral("Is ssh installed? Fugue runs `%1`.").arg(sshProgram())));
    });
    connect(process, &QProcess::started, this, [this, process] {
        if (process == m_process) {
            process->write(sshScript(m_host, m_tunnel.key, m_port, m_unixDir)); // the key travels here, never in argv
        }
    });
    process->start(sshProgram(), sshArguments(m_host, m_tunnel.socket, m_port, m_dir + QStringLiteral("/u"), m_unixDir));
    m_startLimit->start(m_host.startTimeoutMs);
}

void SshSession::read() {
    if (!m_process)
        return;
    m_partial += m_process->readAll();
    qsizetype end;
    while ((end = m_partial.indexOf('\n')) >= 0) {
        const QString text = QString::fromUtf8(m_partial.left(end));
        m_partial.remove(0, end + 1);
        line(text);
    }
    if (m_partial.size() > 65536)
        m_partial.clear();
}

void SshSession::line(const QString &raw) {
    QString text = sandbox::printable(raw.trimmed()).left(500);
    if (text.isEmpty())
        return;
    if (!m_tunnel.key.isEmpty())
        text.replace(QString::fromLatin1(m_tunnel.key), QStringLiteral("…")); // never in a log or a message
    m_log.append(text);
    while (m_log.size() > 40)
        m_log.removeFirst();
    if (m_state == State::Starting && text.startsWith(sshServingLine(m_port)))
        return becameUp();
    if (m_state == State::Starting && !m_probe && !m_unixDir.isEmpty() && text.startsWith(sshServingUnixLine(m_unixDir))) { // its Unix socket: the other forward
        m_tunnel.socket = m_dir + QStringLiteral("/u");
        return probeUnix();
    }
    if (text == QLatin1String("fugue-ssh: service-active")) {
        QMutexLocker locker(&m_lock);
        m_notice = QStringLiteral("%1 also runs Fugue's helper service; two helpers share its GPU memory").arg(m_host.destination);
        return;
    }
    // Something ssh or the script says that explains a failed request later (a forward refused): kept for the provider's error.
    const SshProblem problem = sshProblem(text, m_host);
    if (problem.known) {
        QMutexLocker locker(&m_lock);
        m_problem = problem;
    }
}

// ssh listens on the local socket whether or not the host lets it forward, so only a request shows. Any answer (the helper's 401 for a
// request with no key) means the forward works; the connection closed with nothing, or no answer in time, means it does not.
void SshSession::probeUnix() {
    auto *socket = new QLocalSocket(this);
    m_probe = socket;
    const auto refused = [this, socket] {
        if (socket == m_probe)
            unixRefused();
    };
    connect(socket, &QLocalSocket::connected, socket, [socket] { socket->write("GET /fugue/v1/ HTTP/1.0\r\nHost: probe\r\n\r\n"); });
    connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
        if (socket != m_probe)
            return;
        dropProbe();
        becameUp();
    });
    connect(socket, &QLocalSocket::errorOccurred, this, [refused](QLocalSocket::LocalSocketError) { refused(); });
    connect(socket, &QLocalSocket::disconnected, this, refused);
    QTimer::singleShot(5000, socket, refused);
    socket->connectToServer(m_dir + QStringLiteral("/u"));
}

// The host, not the session's settings (a changed idle time is the same sshd); and where its socket folder would be (a test's scratch folder).
QString SshSession::noUnixKey() const { return m_host.destination + QLatin1Char('|') + m_host.jump + QLatin1Char('|') + QFileInfo(m_unixDir).path(); }

void SshSession::dropProbe() {
    if (QLocalSocket *socket = std::exchange(m_probe, nullptr)) {
        socket->disconnect();
        socket->abort();
        socket->deleteLater();
    }
}

void SshSession::unixRefused() {
    dropProbe();
    {
        QMutexLocker locker(&g_noUnixLock);
        g_noUnix.insert(noUnixKey());
    }
    endProcess();
    m_attempts = 0;
    attempt();
    QMutexLocker locker(&m_lock);
    m_notice = QStringLiteral("%1 does not let ssh forward Unix sockets (sshd AllowStreamLocalForwarding), so Fugue uses a TCP port there").arg(m_host.destination);
}

void SshSession::becameUp() {
    m_startLimit->stop();
    m_state = State::Up;
    m_used = false;
    {
        QMutexLocker locker(&m_lock);
        m_current = m_tunnel;
        m_problem = {};
        m_restartNote.clear();
    }
    armIdle();
    settle({});
}

void SshSession::settle(const Error &error) {
    const QList<quint64> waiters = std::exchange(m_waiters, {});
    const SshTunnel tunnel = error.code.isEmpty() ? m_tunnel : SshTunnel{};
    for (const quint64 ticket : waiters)
        emit acquired(ticket, tunnel, error);
}

void SshSession::cleanup() {
    if (!m_dir.isEmpty()) {
        QDir(m_dir).removeRecursively();
        m_dir.clear();
    }
}

// The process is over or must be: forgets it (killing it when it still runs) and removes the socket's folder.
void SshSession::endProcess() {
    dropProbe();
    m_startLimit->stop();
    m_grace->stop();
    m_idle->stop();
    m_terminated = false;
    m_state = State::Idle;
    if (QProcess *process = std::exchange(m_process, nullptr)) {
        process->disconnect(this);
        if (process->state() != QProcess::NotRunning) {
            connect(process, &QProcess::finished, process, &QObject::deleteLater);
            process->kill();
        } else {
            process->deleteLater();
        }
    }
    cleanup();
    QMutexLocker locker(&m_lock);
    m_current.reset();
}

void SshSession::finished() {
    read(); // what it said last
    if (!m_partial.isEmpty())
        line(QString::fromUtf8(std::exchange(m_partial, {})));
    const State was = m_state;
    const quint64 generation = m_tunnel.generation;
    const QString log = m_log.join(QLatin1Char('\n'));
    const int code = m_process ? m_process->exitCode() : -1;
    endProcess();
    if (was == State::Starting) {
        if (log.contains(QLatin1String("cannot listen on")) && m_attempts < 3)
            return attempt(); // another port
        SshProblem problem = sshProblem(log, m_host);
        if (problem.line.isEmpty())
            problem.line = QStringLiteral("ssh exited with code %1").arg(code);
        return settle(makeError(QStringLiteral("provider_unreachable"),
                                QStringLiteral("%1 (ssh %2): %3 ssh said: %4").arg(m_host.name, m_host.destination, problem.message, problem.line), problem.hint));
    }
    if (was == State::Up) {
        SshProblem problem = sshProblem(log, m_host);
        const QString why = problem.known ? problem.message + (problem.line.isEmpty() ? QString() : QStringLiteral(" ssh said: ") + problem.line)
                                          : (problem.line.isEmpty() ? QStringLiteral("ssh exited with code %1.").arg(code) : QStringLiteral("ssh said: ") + problem.line);
        emit ended(generation, why);
    }
    if (!m_waiters.isEmpty())
        begin(); // an operation waited while it stopped
}

// The idle stop, and the end of a process that is up: stdin closes, which ends the helper on the host (the script); terminate and kill
// follow if ssh does not end.
void SshSession::stop(const QString &why) {
    if (m_state != State::Up || !m_process)
        return;
    const quint64 generation = m_tunnel.generation;
    m_state = State::Stopping;
    m_idle->stop();
    {
        QMutexLocker locker(&m_lock);
        m_current.reset();
    }
    emit ended(generation, why);
    m_terminated = false;
    m_process->closeWriteChannel();
    m_grace->start(5000);
}

// The application's quit: ends the process now, waiting for it.
void SshSession::shutdownNow() {
    m_startLimit->stop();
    m_grace->stop();
    m_idle->stop();
    if (QProcess *process = std::exchange(m_process, nullptr)) {
        process->disconnect(this);
        process->closeWriteChannel();
        if (!process->waitForFinished(3000)) {
            process->terminate();
            if (!process->waitForFinished(2000)) {
                process->kill();
                process->waitForFinished(2000);
            }
        }
        delete process;
    }
    m_state = State::Idle;
    cleanup();
    {
        QMutexLocker locker(&m_lock);
        m_current.reset();
    }
    settle(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 (ssh %2): Fugue is closing.").arg(m_host.name, m_host.destination)));
}

} // namespace fugue

#include "ssh_session.moc"
