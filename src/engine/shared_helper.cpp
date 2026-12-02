#include "shared_helper.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QThread>

#include <cerrno>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "engine/fugue_home.h"
#include "engine/paths.h"

namespace fugue {

bool perProcessHelperRequested() {
    const QString value = qEnvironmentVariable("FUGUE_HELPER_PER_PROCESS");
    return !value.isEmpty() && value != QLatin1String("0");
}

namespace {

constexpr int kPollMs = 25;

// "cuda" for .../fugue-helper-cuda; "helper" for any other program (a stand-in in a test).
QString backendOf(const QString &program) {
    const QString name = QFileInfo(program).fileName();
    static const QString head = QStringLiteral("fugue-helper-");
    return name.startsWith(head) && name.size() > head.size() ? name.mid(head.size()) : QStringLiteral("helper");
}

// The folder is the user's own, a real folder (not a link) and mode 0700, so no one else reaches the sockets in it. A folder of ours
// with a wider mode is narrowed; one that is not ours is refused.
QString checkFolder(const QString &folder) {
    const QByteArray path = QFile::encodeName(folder);
    if (::mkdir(path.constData(), 0700) != 0 && errno != EEXIST)
        return QStringLiteral("%1 cannot be made: %2").arg(folder, QString::fromLocal8Bit(::strerror(errno)));
    struct stat info {};
    if (::lstat(path.constData(), &info) != 0 || !S_ISDIR(info.st_mode))
        return QStringLiteral("%1 is not a folder").arg(folder);
    if (info.st_uid != ::geteuid())
        return QStringLiteral("%1 is not yours").arg(folder);
    if ((info.st_mode & 0777) != 0700 && ::chmod(path.constData(), 0700) != 0)
        return QStringLiteral("%1 is not mode 0700 and cannot be made so").arg(folder);
    return {};
}

// A flock on a file of the shared helper's folder, held for the life of the object. Polls instead of blocking, so a start that hangs
// in another process is waited for only so long.
class StartLock {
public:
    ~StartLock() {
        if (m_fd >= 0)
            ::close(m_fd); // the lock goes with the descriptor
    }
    bool acquire(const QString &path, int waitMs) {
        m_fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600); // CLOEXEC: the helper it starts must not inherit it
        if (m_fd < 0)
            return false;
        QElapsedTimer clock;
        clock.start();
        while (::flock(m_fd, LOCK_EX | LOCK_NB) != 0) {
            if ((errno != EWOULDBLOCK && errno != EINTR) || clock.elapsed() >= waitMs)
                return false;
            QThread::msleep(kPollMs);
        }
        return true;
    }

private:
    int m_fd = -1;
};

bool connectTo(QLocalSocket &socket, const QString &path, int waitMs) {
    socket.abort();
    socket.connectToServer(path);
    if (socket.waitForConnected(waitMs))
        return true;
    socket.abort();
    return false;
}

} // namespace

bool processRuns(qint64 pid) {
    QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
    if (pid <= 0 || !stat.open(QIODevice::ReadOnly))
        return false;
    const QByteArray text = stat.readAll();
    // The state is the field after the command's closing parenthesis; Z is a zombie (a helper that exited at once is one for the moment
    // before its parent, init for a detached one, collects it).
    const qsizetype after = text.lastIndexOf(')');
    const char state = after >= 0 && after + 2 < text.size() ? text.at(after + 2) : '?';
    return state != 'Z' && state != 'X' && state != '?';
}

bool waitForProcessEnd(qint64 pid, int ms) {
    QElapsedTimer clock;
    clock.start();
    while (processRuns(pid)) {
        if (clock.elapsed() >= ms)
            return false;
        QThread::msleep(5);
    }
    return true;
}

SharedHelperPlace sharedHelperPlace(const QString &program) {
    SharedHelperPlace place;
    const QString base = baseRuntimeDir();
    if (base.isEmpty() || !QFileInfo(base).isDir()) {
        place.problem = QStringLiteral("this session has no runtime folder");
        return place;
    }
    place.folder = QDir(base).filePath(QStringLiteral("fugue-helper"));
    if (const QString why = checkFolder(place.folder); !why.isEmpty()) {
        place.problem = why;
        return place;
    }
    const QFileInfo file(program);
    // The key: the home, and which helper (where it is, how big and when it was written: a rebuilt one is another).
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QString &part : {fugueHome(), file.canonicalFilePath(), QString::number(file.size()),
                                QString::number(file.lastModified().toMSecsSinceEpoch())}) {
        hash.addData(part.toUtf8());
        hash.addData(QByteArray(1, '\n'));
    }
    const QString name = backendOf(program) + QLatin1Char('-') + QString::fromLatin1(hash.result().toHex().left(16));
    place.socket = QDir(place.folder).filePath(name + QStringLiteral(".sock"));
    place.lock = QDir(place.folder).filePath(name + QStringLiteral(".lock"));
    place.log = QDir(place.folder).filePath(name + QStringLiteral(".log"));
    if (QFile::encodeName(place.socket).size() >= int(sizeof(sockaddr_un::sun_path)))
        place.problem = QStringLiteral("the socket's path is too long for a Unix socket (%1)").arg(place.socket);
    return place;
}

bool connectRunningSharedHelper(QLocalSocket &socket, const QString &program) {
    const SharedHelperPlace place = sharedHelperPlace(program);
    return place.problem.isEmpty() && connectTo(socket, place.socket, 1000);
}

QString connectSharedHelper(QLocalSocket &socket, const QString &program, int idleSeconds, int timeoutMs) {
    const SharedHelperPlace place = sharedHelperPlace(program);
    if (!place.problem.isEmpty())
        return place.problem;
    if (connectTo(socket, place.socket, 1000))
        return {};
    // None answers: start one, alone. The call that holds the lock starts it and lets go once it listens; a call that waited for the
    // lock finds it running.
    QElapsedTimer clock;
    clock.start();
    StartLock lock;
    if (!lock.acquire(place.lock, timeoutMs))
        return QStringLiteral("another call is starting it and did not finish in %1 s").arg(timeoutMs / 1000);
    if (connectTo(socket, place.socket, 1000))
        return {};
    QFile::remove(place.socket); // a socket nobody listens on: its helper is gone (killed, or the machine went down)
    QProcess process;
    process.setProgram(program);
    process.setArguments({QStringLiteral("--serve"), QStringLiteral("--socket"), place.socket, QStringLiteral("--idle-exit"),
                          QString::number(qMax(1, idleSeconds))});
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(place.log, QIODevice::Truncate);
    qint64 pid = 0;
    if (!process.startDetached(&pid))
        return QStringLiteral("it could not be started: %1").arg(process.errorString());
    while (clock.elapsed() < timeoutMs) {
        if (connectTo(socket, place.socket, 200))
            return {};
        if (!processRuns(pid)) {
            // An older helper does not know --socket and says its usage; others say why they could not listen.
            QString why = QStringLiteral("it ended at once (a helper from before this feature does not take --socket)");
            if (const QStringList log = tailOfFile(place.log, 3); !log.isEmpty())
                why += QStringLiteral(": ") + log.join(QStringLiteral(" / "));
            return why;
        }
        QThread::msleep(kPollMs);
    }
    return QStringLiteral("it did not listen in %1 s").arg(timeoutMs / 1000);
}

qint64 peerProcessId(const QLocalSocket &socket) {
    const int descriptor = int(socket.socketDescriptor());
    struct ucred peer {};
    socklen_t size = sizeof peer;
    if (descriptor < 0 || ::getsockopt(descriptor, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0)
        return 0;
    return peer.pid;
}

QStringList tailOfFile(const QString &path, int lines) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    constexpr qint64 kTail = 16384;
    if (file.size() > kTail)
        file.seek(file.size() - kTail);
    QStringList all;
    for (const QByteArray &line : file.readAll().split('\n')) {
        const QString text = QString::fromUtf8(line).trimmed();
        if (!text.isEmpty())
            all.append(text.size() > 500 ? text.left(500) + QStringLiteral("…") : text);
    }
    return all.mid(qMax<qsizetype>(0, all.size() - lines));
}

} // namespace fugue
