#include "engine/rw_lock.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

namespace fugue {

RwLock::RwLock(const QString &path) : m_path(path), m_noFile(path.isEmpty()) {
    if (!m_noFile)
        open();
}

void RwLock::open() {
    if (m_fd >= 0)
        ::close(m_fd);
    QDir().mkpath(QFileInfo(m_path).path());
    m_fd = ::open(QFile::encodeName(m_path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
}

// Whether the open file is still the one at the path: the folder may have been removed (a person's rm -rf of the cache) since it
// was opened, and then a hold on it is a hold on a file nobody else will ever open.
bool RwLock::atPath() const {
    struct stat held {}, there {};
    return ::fstat(m_fd, &held) == 0 && ::stat(QFile::encodeName(m_path).constData(), &there) == 0 && held.st_dev == there.st_dev &&
           held.st_ino == there.st_ino;
}

RwLock::~RwLock() {
    if (m_fd >= 0)
        ::close(m_fd); // releases the hold
}

QString RwLock::storePathFor(const QString &resultsRoot) {
    return resultsRoot.isEmpty() ? QString() : QFileInfo(resultsRoot).absoluteDir().filePath(QStringLiteral("store.lock"));
}

RwLock::Got RwLock::attempt(int operation) {
    // A hold on a file that is no longer at the path (its folder was removed) is let go, the file opened again where it belongs and
    // the lock asked for again, a few times at most: a process that came after the removal locks the new file, and the two must
    // exclude each other.
    for (int reopened = 0;; ++reopened) {
        int locked;
        do
            locked = ::flock(m_fd, operation | LOCK_NB);
        while (locked != 0 && errno == EINTR);
        // EWOULDBLOCK: another holder has it. Any other answer (ENOLCK, EINVAL, EOPNOTSUPP: a file system that cannot lock)
        // says nobody can hold it against anyone.
        if (locked != 0)
            return errno == EWOULDBLOCK ? Got::Held : Got::Cannot;
        if (atPath() || reopened >= 3)
            return Got::Yes;
        ::flock(m_fd, LOCK_UN);
        open();
        if (m_fd < 0)
            return Got::Cannot;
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

RwLock::Alone RwLock::tryAlone(int waitMs) {
    if (m_noFile) {
        if (m_state == State::Shared)
            return Alone::Held;
        m_state = State::Exclusive;
        return Alone::Taken;
    }
    if (m_fd < 0)
        return Alone::Cannot;
    if (m_state == State::Shared)
        return Alone::Held;
    if (m_state == State::Exclusive)
        return Alone::Taken;
    const Got got = wait(LOCK_EX, waitMs);
    if (got != Got::Yes) // held by another, or a lock that cannot be had: nothing is removed
        return got == Got::Held ? Alone::Held : Alone::Cannot;
    m_state = State::Exclusive;
    return Alone::Taken;
}

void RwLock::release() {
    if (m_fd >= 0 && m_state != State::None)
        ::flock(m_fd, LOCK_UN);
    m_state = State::None;
}

} // namespace fugue
