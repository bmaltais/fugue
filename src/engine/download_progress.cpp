#include "engine/download_progress.h"

#include <QStringList>

#include <cmath>

namespace fugue {

void DownloadRate::add(qint64 nowMs, qint64 bytes) {
    if (!m_samples.empty() && (bytes < m_samples.back().bytes || nowMs < m_samples.back().timeMs))
        m_samples.clear();
    m_samples.push_back({nowMs, bytes});
    while (m_samples.size() > 2 && nowMs - m_samples.front().timeMs > m_windowMs)
        m_samples.pop_front();
}

double DownloadRate::bytesPerSecond() const {
    if (m_samples.size() < 2)
        return 0;
    const qint64 ms = m_samples.back().timeMs - m_samples.front().timeMs;
    return ms > 0 ? double(m_samples.back().bytes - m_samples.front().bytes) * 1000.0 / double(ms) : 0;
}

namespace {

// 1200 -> "1,200"
QString grouped(qint64 n) {
    QString digits = QString::number(n);
    for (qsizetype at = digits.size() - 3; at > 0; at -= 3)
        digits.insert(at, QLatin1Char(','));
    return digits;
}

QString speedText(double bytesPerSecond) {
    const double mb = bytesPerSecond / 1e6;
    if (mb >= 10)
        return QStringLiteral("%1 MB/s").arg(qint64(std::llround(mb)));
    if (mb >= 1)
        return QStringLiteral("%1 MB/s").arg(mb, 0, 'f', 1);
    return QStringLiteral("%1 KB/s").arg(qint64(std::llround(bytesPerSecond / 1e3)));
}

QString timeLeftText(qint64 seconds) {
    if (seconds < 90)
        return QStringLiteral("about %1 s left").arg(std::max<qint64>(1, seconds));
    if (seconds < 3600)
        return QStringLiteral("about %1 min left").arg((seconds + 30) / 60);
    const qint64 minutes = (seconds + 30) / 60;
    return QStringLiteral("about %1 h %2 min left").arg(minutes / 60).arg(minutes % 60);
}

} // namespace

QString formatDownloadProgress(const QString &label, qint64 done, qint64 total, double bytesPerSecond) {
    done = std::max<qint64>(0, done);
    const bool known = total > 0;
    if (known && done > total)
        done = total;
    QStringList parts;
    if (!label.isEmpty())
        parts << label;
    const bool small = (known ? total : done) < 1000000; // under 1 MB: KB, so a tiny file does not read "0 / 0 MB"
    const double unit = small ? 1e3 : 1e6;
    const QString suffix = small ? QStringLiteral("KB") : QStringLiteral("MB");
    const auto inUnit = [unit](qint64 bytes) { return grouped(qint64(std::llround(double(bytes) / unit))); };
    parts << (known ? QStringLiteral("%1 / %2 %3").arg(inUnit(done), inUnit(total), suffix) : QStringLiteral("%1 %2").arg(inUnit(done), suffix));
    if (bytesPerSecond > 0) {
        parts << speedText(bytesPerSecond);
        if (known && done < total)
            parts << timeLeftText(qint64(std::ceil(double(total - done) / bytesPerSecond)));
    }
    return parts.join(QStringLiteral("  "));
}

std::optional<DownloadSample> parseDownloadProgressLine(const QString &line) {
    static const QString prefix = QStringLiteral("fugue-progress: ");
    if (!line.startsWith(prefix))
        return std::nullopt;
    const QStringList words = line.mid(prefix.size()).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.size() < 2)
        return std::nullopt;
    bool totalOk = false, doneOk = false;
    DownloadSample sample;
    sample.total = words.at(0).toLongLong(&totalOk);
    sample.done = words.at(1).toLongLong(&doneOk);
    if (!totalOk || !doneOk || sample.total < 0 || sample.done < 0)
        return std::nullopt;
    sample.label = QStringList(words.mid(2)).join(QLatin1Char(' '));
    return sample;
}

} // namespace fugue
