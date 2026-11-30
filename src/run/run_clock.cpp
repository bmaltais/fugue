#include "run/run_clock.h"

#include <algorithm>

namespace fugue {

RunClock::RunClock(Now now) : m_now(std::move(now)) {}

QString RunClock::format(qint64 seconds) {
    const qint64 s = std::max<qint64>(0, seconds);
    const qint64 h = s / 3600, m = s % 3600 / 60, r = s % 60;
    return h > 0 ? QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(r, 2, 10, QLatin1Char('0'))
                 : QStringLiteral("%1:%2").arg(m).arg(r, 2, 10, QLatin1Char('0'));
}

void RunClock::start() {
    m_started = std::max<qint64>(1, now());
    m_ended = -1;
    m_status.clear();
}

void RunClock::stop(const QString &status) {
    if (!running())
        return;
    m_ended = std::max(now(), m_started);
    m_status = status;
}

void RunClock::clear() {
    m_started = m_ended = -1;
    m_status.clear();
}

qint64 RunClock::seconds() const {
    if (m_started < 0)
        return 0;
    return std::max<qint64>(0, ((m_ended >= 0 ? m_ended : now()) - m_started) / 1000);
}

QString RunClock::line(bool waitingForYou) const {
    if (m_started < 0)
        return {};
    const QString t = time();
    if (running())
        return tr("Running · %1").arg(t);
    if (waitingForYou)
        return tr("Waiting for you · %1").arg(t);
    if (m_status == QLatin1String("failed"))
        return tr("Failed after %1").arg(t);
    if (m_status == QLatin1String("cancelled"))
        return tr("Cancelled after %1").arg(t);
    return tr("Done in %1").arg(t);
}

} // namespace fugue
