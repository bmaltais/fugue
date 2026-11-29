#include "engine/ssh_session.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QThread>

#include <sys/stat.h>
#include <unistd.h>

#include "engine/sandbox.h"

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

QString hexOf(int bytes) {
    QByteArray raw(bytes, 0);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(raw.data()), bytes / 4);
    return QString::fromLatin1(raw.toHex());
}

// A folder of mode 0700 owned by this user, made when it is not there; empty when it cannot be one.
bool privateFolder(const QString &path) {
    if (::mkdir(QFile::encodeName(path).constData(), 0700) != 0 && errno != EEXIST)
        return false;
    struct stat info {};
    if (::stat(QFile::encodeName(path).constData(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::getuid())
        return false;
    if ((info.st_mode & 077) != 0 && ::chmod(QFile::encodeName(path).constData(), 0700) != 0)
        return false;
    return true;
}

// The folder of one session's local socket: $XDG_RUNTIME_DIR/fugue/ssh-<16 hex> (0700; ssh makes the socket in it 0600), else the same
// under the temporary folder. Empty when none can be made.
QString makeSocketFolder() {
    QStringList bases;
    if (const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR"); !runtime.isEmpty())
        bases << QDir::cleanPath(runtime) + QStringLiteral("/fugue");
    bases << QDir::tempPath() + QStringLiteral("/fugue-%1").arg(::getuid());
    for (const QString &base : std::as_const(bases)) {
        const QString leaf = base + QStringLiteral("/ssh-") + hexOf(8);
        if (base.contains(QLatin1Char(':')) || (leaf + QStringLiteral("/s")).toUtf8().size() > kSocketPathMost)
            continue;
        if (!privateFolder(base))
            continue;
        // A Fugue that was killed leaves its folder (and a socket in it): those a week old are removed. A session ends within minutes of its last job.
        const QDateTime stale = QDateTime::currentDateTime().addDays(-7);
        for (const QFileInfo &old : QDir(base).entryInfoList(QStringList{QStringLiteral("ssh-*")}, QDir::Dirs | QDir::NoDotAndDotDot))
            if (old.lastModified() < stale)
                QDir(old.absoluteFilePath()).removeRecursively();
        if (::mkdir(QFile::encodeName(leaf).constData(), 0700) == 0)
            return leaf;
    }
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
    return joinSetting({destination, jump, helper, models, cache, QString::number(cacheMaxGb), QString::number(idleMs)});
}

QString sshDestinationOf(const QString &address) {
    const QString text = address.trimmed();
    return text.startsWith(QLatin1String("ssh://"), Qt::CaseInsensitive) ? text.mid(6) : QString();
}

bool validSshDestination(const QString &destination) {
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9._@:-]*$"));
    return ok.match(destination).hasMatch();
}

bool validSshJump(const QString &jump) {
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9._@:,-]*$"));
    return ok.match(jump).hasMatch();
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

QString sshResolvedHost(const QString &destination) {
    static QMutex lock;
    static QHash<QString, QString> memo;
    if (!validSshDestination(destination))
        return {};
    const QString key = destination + QChar(0x1f) + sshProgram() + QChar(0x1f) +
                        QString::number(QFileInfo(QDir::homePath() + QStringLiteral("/.ssh/config")).lastModified().toMSecsSinceEpoch());
    {
        QMutexLocker locker(&lock);
        const auto found = memo.constFind(key);
        if (found != memo.constEnd())
            return *found;
    }
    QProcess process; // `ssh -G` reads the configuration (and runs its `Match exec`, as ssh would); it does not connect
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(sshProgram(), {QStringLiteral("-G"), QStringLiteral("--"), destination});
    if (!process.waitForStarted(2000) || !process.waitForFinished(4000)) {
        process.kill();
        process.waitForFinished(1000);
        return {};
    }
    QString host;
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        QMutexLocker locker(&lock);
        memo.insert(key, host);
        return {};
    }
    for (const QByteArray &line : process.readAllStandardOutput().split('\n')) {
        const QString text = QString::fromUtf8(line).trimmed();
        if (text.startsWith(QLatin1String("hostname "), Qt::CaseInsensitive)) {
            host = text.mid(9).trimmed();
            break;
        }
    }
    QMutexLocker locker(&lock);
    memo.insert(key, host); // an answer that is "none" too: Settings asks on every redraw, and the configuration's time moves the key
    return host;
}

// --- the command and the script --------------------------------------------------------------

QStringList sshArguments(const SshHost &host, const QString &socketPath, int port) {
    QStringList arguments{QStringLiteral("-T"), QStringLiteral("-e"), QStringLiteral("none")};
    for (const char *option : {"BatchMode=yes", "ConnectTimeout=15", "ServerAliveInterval=15", "ServerAliveCountMax=4", "ExitOnForwardFailure=yes",
                               "StreamLocalBindUnlink=yes", "StreamLocalBindMask=0177", "ControlPath=none", "RemoteCommand=none", "ForwardAgent=no",
                               "ForwardX11=no", "LogLevel=ERROR"})
        arguments << QStringLiteral("-o") << QLatin1String(option);
    if (!host.jump.isEmpty())
        arguments << QStringLiteral("-J") << host.jump;
    arguments << QStringLiteral("-L") << QStringLiteral("%1:127.0.0.1:%2").arg(socketPath).arg(port);
    arguments << QStringLiteral("--") << host.destination << QStringLiteral("/bin/sh -s");
    return arguments;
}

QString sshServingLine(int port) { return QStringLiteral("fugue-helper: serving http://127.0.0.1:%1/fugue/v1/").arg(port); }

QByteArray sshScript(const SshHost &host, const QByteArray &key, int port) {
    // A function, so the shell has read all of it before the first command runs: the watcher below reads the rest of stdin, which must
    // not be script text. Single quotes everywhere a person's value goes in.
    QString text;
    const auto add = [&](const QString &line) { text += line + QLatin1Char('\n'); };
    add(QStringLiteral("fugue_ssh_main() {"));
    add(QStringLiteral("umask 077"));
    add(QStringLiteral("exec 3<&0")); // stdin of the session: a background job gets /dev/null instead, so the watcher is given it by number
    add(QStringLiteral("h=; w=; d=; u="));
    add(QStringLiteral("cleanup() { [ -z \"$h\" ] || kill \"$h\" 2>/dev/null || :; [ -z \"$w\" ] || kill \"$w\" 2>/dev/null || :; rm -rf \"$d\" \"$u\"; }"));
    add(QStringLiteral("trap cleanup EXIT HUP INT TERM"));
    add(QStringLiteral("d=$(mktemp -d \"${TMPDIR:-/tmp}/fugue-ssh.XXXXXX\") || exit 5"));
    add(QStringLiteral("u=\"$HOME/.cache/fugue/ssh-uploads/${d##*/}\""));
    add(QStringLiteral("mkdir -p \"$u\" || exit 5"));
    add(QStringLiteral("find \"$HOME/.cache/fugue/ssh-uploads\" -mindepth 1 -maxdepth 1 -mtime +1 -exec rm -rf {} + 2>/dev/null || :"));
    add(QStringLiteral("printf '%s\\n' '") + QString::fromLatin1(key) + QStringLiteral("' > \"$d/key\""));
    if (host.helper.isEmpty()) {
        add(QStringLiteral("helper=\"$HOME/.local/lib/fugue/fugue-helper-cuda\""));
        add(QStringLiteral("for c in cuda vulkan cpu; do if [ -x \"$HOME/.local/lib/fugue/fugue-helper-$c\" ]; then helper=\"$HOME/.local/lib/fugue/fugue-helper-$c\"; break; fi; done"));
    } else {
        add(QStringLiteral("helper=") + shellWord(host.helper));
    }
    add(QStringLiteral("if [ ! -x \"$helper\" ]; then echo \"fugue-ssh: no helper at $helper\" >&2; exit 4; fi"));
    if (host.models.isEmpty()) {
        add(QStringLiteral("models="));
        add(QStringLiteral("for m in \"$HOME/ComfyUI/models\" \"$HOME/fugue-models\" \"$HOME/.local/share/omarchy/agent-local/models\"; do if [ -d \"$m\" ]; then models=\"${models:+$models:}$m\"; fi; done"));
        add(QStringLiteral("if [ -z \"$models\" ]; then echo \"fugue-ssh: no model folders\" >&2; exit 3; fi"));
    } else {
        add(QStringLiteral("models=") + shellPath(host.models));
    }
    QString command = QStringLiteral("\"$helper\" --serve-http --listen 127.0.0.1 --port %1 --key-file \"$d/key\" --models \"$models\" --upload-dir \"$u\"").arg(port);
    if (!host.cache.isEmpty()) {
        command += QStringLiteral(" --cache ") + shellWord(host.cache);
        if (host.cacheMaxGb > 0)
            command += QStringLiteral(" --cache-max %1").arg(host.cacheMaxGb);
    }
    add(command + QStringLiteral(" </dev/null 3<&- &"));
    add(QStringLiteral("h=$!"));
    // Stdin ends when Fugue closes it, exits or dies, or when ssh does: the helper is ended and the key and uploads removed, even if this shell was killed.
    add(QStringLiteral("( cat <&3 >/dev/null; kill \"$h\" 2>/dev/null; rm -rf \"$d\" \"$u\" ) >/dev/null 2>&1 &"));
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
         QStringLiteral("Install it there (fugue pair %1), or set the Helper path of this provider.").arg(where)},
        {{QStringLiteral("fugue-ssh: no model folders")},
         QStringLiteral("%1 has none of the usual model folders.").arg(where),
         QStringLiteral("Set the Model folders of this provider.")},
        {{QStringLiteral("administratively prohibited"), QStringLiteral("Could not request local forwarding"), QStringLiteral("open failed"),
          QStringLiteral("forwarding is not allowed"), QStringLiteral("Address already in use")},
         QStringLiteral("%1 would not let ssh forward the port Fugue needs.").arg(where),
         QStringLiteral("Its sshd needs AllowTcpForwarding yes (and your ssh config must not forbid forwarding).")},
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
                if (line.contains(needle, Qt::CaseInsensitive))
                    return {each.message, each.hint, clean(line), true};
    const QString last = lines.isEmpty() ? QString() : clean(lines.last());
    return {QStringLiteral("ssh to %1 ended.").arg(where), QStringLiteral("Check that `ssh %1 true` works in a terminal.").arg(where), last, false};
}

// --- the session ------------------------------------------------------------------------------

SshSession::SshSession(const SshHost &host) : m_host(host) {
    m_idle = new QTimer(this);
    m_idle->setSingleShot(true);
    connect(m_idle, &QTimer::timeout, this, &SshSession::stop);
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
    QMetaObject::invokeMethod(this, [this, guard = QPointer<QObject>(context), ready = std::move(ready)]() mutable {
        m_waiters.append({guard, std::move(ready)});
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
    const auto refuse = [this](const QString &why, const QString &hint) {
        m_state = State::Idle;
        settle(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 (ssh %2): %3").arg(m_host.name, m_host.destination, why), hint));
    };
    if (m_host.destination.isEmpty() || !validSshDestination(m_host.destination))
        return refuse(QStringLiteral("the destination is empty or not one ssh can take."), QStringLiteral("Set it in Settings > Providers, as your ssh config names the host (gx10, or user@host)."));
    if (!m_host.jump.isEmpty() && !validSshJump(m_host.jump))
        return refuse(QStringLiteral("the jump host is not one ssh can take."), QStringLiteral("Use ssh's own syntax: host, user@host or a comma list."));
    for (const QString &value : {m_host.helper, m_host.models, m_host.cache})
        if (hasControl(value))
            return refuse(QStringLiteral("a setting has a line break in it."), QStringLiteral("Check the helper path, the model folders and the cache of this provider."));
    m_dir = makeSocketFolder();
    if (m_dir.isEmpty())
        return refuse(QStringLiteral("Fugue cannot make a private folder for the tunnel's socket."), QStringLiteral("Check that $XDG_RUNTIME_DIR or the temporary folder is writable."));
    do {
        m_port = 20000 + int(QRandomGenerator::system()->bounded(40961));
    } while (m_port == 8765);
    m_tunnel = {};
    m_tunnel.socket = m_dir + QStringLiteral("/s");
    m_tunnel.authority = QFileInfo(m_dir).fileName();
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
            process->write(sshScript(m_host, m_tunnel.key, m_port)); // the key travels here, never in argv
        }
    });
    process->start(sshProgram(), sshArguments(m_host, m_tunnel.socket, m_port));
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
    // Something ssh or the script says that explains a failed request later (a forward refused): kept for the provider's error.
    const SshProblem problem = sshProblem(text, m_host);
    if (problem.known) {
        QMutexLocker locker(&m_lock);
        m_problem = problem;
    }
}

void SshSession::becameUp() {
    m_startLimit->stop();
    m_state = State::Up;
    m_used = false;
    {
        QMutexLocker locker(&m_lock);
        m_current = m_tunnel;
        m_problem = {};
    }
    armIdle();
    settle({});
}

void SshSession::settle(const Error &error) {
    const QList<Waiter> waiters = std::exchange(m_waiters, {});
    const SshTunnel tunnel = error.code.isEmpty() ? m_tunnel : SshTunnel{};
    for (const Waiter &waiter : waiters) {
        if (!waiter.context)
            continue;
        QMetaObject::invokeMethod(waiter.context.data(), [ready = waiter.ready, tunnel, error] { ready(tunnel, error); }, Qt::QueuedConnection);
    }
}

void SshSession::cleanup() {
    if (!m_dir.isEmpty()) {
        QDir(m_dir).removeRecursively();
        m_dir.clear();
    }
}

// The process is over or must be: forgets it (killing it when it still runs) and removes the socket's folder.
void SshSession::endProcess() {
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
void SshSession::stop() {
    if (m_state != State::Up || !m_process)
        return;
    const quint64 generation = m_tunnel.generation;
    m_state = State::Stopping;
    m_idle->stop();
    {
        QMutexLocker locker(&m_lock);
        m_current.reset();
    }
    emit ended(generation, QString());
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
