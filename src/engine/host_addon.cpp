#include "engine/host_addon.h"

#include <QDateTime>
#include <QThread>

namespace fugue {

HostAddon::HostAddon()
    : HostAddon(Clock{[] { return QDateTime::currentMSecsSinceEpoch(); }, [](int ms) { QThread::msleep(ulong(ms)); }}) {}

HostAddon::HostAddon(Clock clock) : m_clock(std::move(clock)) {}

HostAddon::State HostAddon::state() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

QString HostAddon::reason() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_reason;
}

QString HostAddon::progress() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_progress;
}

bool HostAddon::offerable() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state == State::Failed || (m_state == State::Skipped && m_offerable);
}

QString HostAddon::statusText() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (m_state) {
    case State::Installing:
        return m_progress.isEmpty() ? QStringLiteral("Installing add-on...") : QStringLiteral("Installing add-on... %1").arg(m_progress);
    case State::Failed:
        return QStringLiteral("ONNX CUDA add-on not installed: %1").arg(m_reason);
    case State::Skipped:
        return m_reason.isEmpty() ? QString() : QStringLiteral("ONNX CUDA add-on not installed: %1").arg(m_reason);
    default:
        return {};
    }
}

void HostAddon::install(const Installer &installer) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_running)
            return; // one install at a time
        m_running = true;
        m_state = State::Installing;
        m_reason.clear();
        m_progress.clear();
    }
    const QString failure = installer([this](const QString &line) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Installing)
            m_progress = line;
    });
    std::lock_guard<std::mutex> lock(m_mutex);
    m_running = false;
    m_progress.clear();
    m_state = failure.isEmpty() ? State::Installed : State::Failed;
    m_reason = failure;
    m_offerable = !failure.isEmpty();
}

void HostAddon::expectInstall() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_running)
        return;
    m_state = State::Installing;
    m_reason.clear();
    m_progress.clear();
}

void HostAddon::markInstalled() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state = State::Installed;
    m_reason.clear();
    m_progress.clear();
}

void HostAddon::skip(const QString &reason, bool offerable) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == State::Installing)
        return;
    m_state = State::Skipped;
    m_reason = reason;
    m_offerable = offerable;
}

void HostAddon::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state = State::Idle;
    m_reason.clear();
    m_progress.clear();
    m_offerable = false;
}

HostAddon::Gate HostAddon::wait(qint64 timeoutMs, const std::function<bool()> &cancelled, const std::function<void(const QString &)> &shows) {
    const qint64 start = m_clock.nowMs();
    QString shown;
    for (;;) {
        State state;
        QString line;
        bool mendable;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            state = m_state;
            line = m_progress;
            mendable = m_state == State::Failed || (m_state == State::Skipped && m_offerable);
        }
        if (state != State::Installing)
            return state == State::Installed || state == State::Idle ? Gate::Ready : mendable ? Gate::Offer : Gate::Unusable;
        if (shows && line != shown) {
            shown = line;
            shows(line);
        }
        if (cancelled && cancelled())
            return Gate::Cancelled;
        if (m_clock.nowMs() - start >= timeoutMs)
            return Gate::TimedOut;
        m_clock.sleepMs(200);
    }
}

} // namespace fugue
