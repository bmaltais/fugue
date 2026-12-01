#include "engine/rw_lock.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace fugue {

RwLock::RwLock(const QString &path) : m_noFile(path.isEmpty()) {
    if (m_noFile)
        return;
    QDir().mkpath(QFileInfo(path).path());
    m_fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
}

RwLock::~RwLock() {
    if (m_fd >= 0)
        ::close(m_fd); // releases the hold
}

QString RwLock::storePathFor(const QString &resultsRoot) {
    return resultsRoot.isEmpty() ? QString() : QFileInfo(resultsRoot).absoluteDir().filePath(QStringLiteral("store.lock"));
}

RwLock::Got RwLock::attempt(int operation) {
    for (;;) {
        if (::flock(m_fd, operation | LOCK_NB) == 0)
            return Got::Yes;
        if (errno == EINTR)
            continue;
        // EWOULDBLOCK: another holder has it. Any other answer (ENOLCK, EINVAL, EOPNOTSUPP: a file system that cannot lock)
        // says nobody can hold it against anyone.
        return errno == EWOULDBLOCK ? Got::Held : Got::Cannot;
    }
}

RwLock::Got RwLock::wait(int operation, int waitMs) {
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        const Got got = attempt(operation);
        if (got != Got::Held || timer.elapsed() >= waitMs)
            return got;
        QThread::msleep(10);
    }
}

bool RwLock::tryShared(int waitMs) {
    if (m_noFile) {
        m_state = m_state == State::None ? State::Shared : m_state;
        return true;
    }
    if (m_state != State::None)
        return true;
    // Only another holder refuses a share. A file that cannot be opened, or a file system that cannot lock, must not hold a run
    // back for ever: the share then counts as held and guards nothing (and what removes from the store is refused, below).
    const Got got = m_fd < 0 ? Got::Cannot : wait(LOCK_SH, waitMs);
    if (got == Got::Held)
        return false;
    m_state = State::Shared;
    return true;
}

bool RwLock::tryExclusive(int waitMs) {
    if (m_noFile) {
        if (m_state == State::Shared)
            return false;
        m_state = State::Exclusive;
        return true;
    }
    if (m_fd < 0 || m_state == State::Shared)
        return false;
    if (m_state == State::Exclusive)
        return true;
    if (wait(LOCK_EX, waitMs) != Got::Yes) // held by another, or a lock that cannot be had: nothing is removed
        return false;
    m_state = State::Exclusive;
    return true;
}

void RwLock::release() {
    if (m_fd >= 0 && m_state != State::None)
        ::flock(m_fd, LOCK_UN);
    m_state = State::None;
}

} // namespace fugue
