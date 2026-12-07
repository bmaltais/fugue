#include "engine/host_addon.h"

namespace fugue {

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
        if (m_elsewhere)
            return QStringLiteral("Installing add-on in another Fugue on this computer...");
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
    int generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_running)
            return; // one install at a time
        m_running = true;
        m_elsewhere = false;
        m_state = State::Installing;
        m_reason.clear();
        m_progress.clear();
        generation = m_generation;
    }
    const QString failure = installer([this, generation](const QString &line) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::Installing && m_generation == generation)
            m_progress = line;
    });
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_generation != generation)
        return; // the host was reset meanwhile: what this install found is of a host that is gone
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
    m_elsewhere = false;
    m_state = State::Installing;
    m_reason.clear();
    m_progress.clear();
}

void HostAddon::cancelExpected() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_running || m_state != State::Installing)
        return;
    m_state = State::Idle;
    m_elsewhere = false;
    m_progress.clear();
}

void HostAddon::expectedElsewhere() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_running)
        return;
    m_state = State::Installing;
    m_elsewhere = true;
    m_reason.clear();
    m_progress.clear();
}

void HostAddon::markInstalled() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_elsewhere = false;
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
    resetLocked();
}

void HostAddon::resetLocked() {
    m_elsewhere = false;
    m_state = State::Idle;
    m_reason.clear();
    m_progress.clear();
    m_offerable = false;
    m_retry = nullptr;
    m_running = false;
    ++m_generation;
    m_abort->store(true);
    m_abort = std::make_shared<std::atomic<bool>>(false);
}

bool HostAddon::follow(const QString &pod) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (pod == m_pod)
        return false;
    const bool had = !m_pod.isEmpty();
    m_pod = pod;
    if (had)
        resetLocked(); // what was known is of a pod that is gone
    return had;
}

QString HostAddon::pod() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pod;
}

void HostAddon::installingElsewhere() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_running || m_state == State::Installing)
        return;
    m_state = State::Installing;
    m_elsewhere = true;
    m_reason.clear();
    m_progress.clear();
}

void HostAddon::elsewhereOver() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_elsewhere)
        return;
    m_elsewhere = false;
    if (m_state == State::Installing && !m_running)
        m_state = State::Idle;
}

bool HostAddon::elsewhere() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_elsewhere && m_state == State::Installing;
}

bool HostAddon::hasRetry() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return bool(m_retry);
}

std::function<bool()> HostAddon::abortFlag() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return [flag = m_abort] { return flag->load(); };
}

std::optional<HostAddon::Gate> HostAddon::gate() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (m_state) {
    case State::Installing:
        return std::nullopt;
    case State::Installed:
    case State::Idle:
        return Gate::Ready;
    default:
        return (m_state == State::Failed || m_offerable) ? Gate::Offer : Gate::Unusable;
    }
}

void HostAddon::setRetry(std::function<void()> again) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_retry = std::move(again);
}

bool HostAddon::retry() {
    std::function<void()> again;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_retry || m_state == State::Installing || m_state == State::Installed || m_running)
            return false;
        again = m_retry;
    }
    again(); // outside the lock: it calls expectInstall()
    return true;
}

std::shared_ptr<HostAddon> HostAddons::get(const QString &name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::shared_ptr<HostAddon> &entry = m_hosts[name];
    if (!entry)
        entry = std::make_shared<HostAddon>();
    return entry;
}

std::shared_ptr<HostAddon> HostAddons::find(const QString &name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_hosts.find(name);
    return found == m_hosts.end() ? nullptr : found->second;
}

void HostAddons::forget(const QString &name) {
    std::shared_ptr<HostAddon> gone;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_hosts.find(name);
        if (found == m_hosts.end())
            return;
        gone = found->second;
        m_hosts.erase(found);
    }
    gone->reset();
}

std::shared_ptr<HostAddons> HostAddons::shared() {
    static const std::shared_ptr<HostAddons> all = std::make_shared<HostAddons>();
    return all;
}

} // namespace fugue
