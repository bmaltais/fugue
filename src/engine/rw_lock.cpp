#include "engine/rw_lock.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>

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

bool RwLock::attempt(int operation) {
    return ::flock(m_fd, operation | LOCK_NB) == 0;
}

bool RwLock::wait(int operation, int waitMs) {
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        if (attempt(operation))
            return true;
        if (timer.elapsed() >= waitMs)
            return false;
        QThread::msleep(10);
    }
}

bool RwLock::tryShared(int waitMs) {
    if (m_noFile) {
        m_state = m_state == State::None ? State::Shared : m_state;
        return true;
    }
    if (m_fd < 0)
        return false;
    if (m_state != State::None)
        return true;
    if (!wait(LOCK_SH, waitMs))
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
    if (!wait(LOCK_EX, waitMs))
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
