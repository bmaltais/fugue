#include "engine/gpu_peaks.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutexLocker>

#include <algorithm>

#include "engine/atomic_file.h"
#include "engine/json.h"
#include "engine/paths.h"

namespace fugue {

QString GpuPeaks::defaultPath() { return stateDir() + QStringLiteral("/gpu_peaks.json"); }

GpuPeaks::GpuPeaks(QString path) : m_path(std::move(path)) {}

GpuPeaks &GpuPeaks::shared() {
    static GpuPeaks peaks;
    return peaks;
}

const QJsonObject &GpuPeaks::read() const {
    const QFileInfo info(m_path);
    const QDateTime time = info.exists() ? info.lastModified() : QDateTime();
    const qint64 size = info.exists() ? info.size() : -1;
    if (time != m_readTime || size != m_readSize) {
        const Result<QJsonObject> json = readJsonObject(m_path);
        m_read = json ? json.value() : QJsonObject();
        m_readTime = time;
        m_readSize = size;
    }
    return m_read;
}

QString GpuPeaks::workKey(const QString &capability, const QStringList &files, QSize size, int frames) {
    QStringList named;
    for (const QString &file : files) {
        const QFileInfo info(file);
        named << QStringLiteral("%1:%2").arg(info.fileName()).arg(info.size());
    }
    named.sort();
    const QString sized = size.isValid() && !size.isEmpty() ? QStringLiteral("%1x%2").arg(size.width()).arg(size.height()) : QString();
    return QStringList{capability, named.join(QLatin1Char(',')), sized, QString::number(qMax(0, frames))}.join(QLatin1Char('|'));
}

void GpuPeaks::record(const QString &device, const QString &work, qint64 peakMb) {
    if (peakMb <= 0 || device.isEmpty() || work.isEmpty())
        return;
    const QMutexLocker lock(&m_mutex);
    m_readSize = -2; // read it again: another process may have written since
    QJsonObject root = read();
    QJsonObject devices = root.value(QStringLiteral("devices")).toObject();
    QJsonObject works = devices.value(device).toObject();
    // A counter orders the works by their last record, so the oldest go first when there are too many.
    const qint64 order = root.value(QStringLiteral("next")).toInteger() + 1;
    works.insert(work, QJsonObject{{"peak_mb", peakMb}, {"order", order}});
    while (works.size() > kKept) {
        auto oldest = std::min_element(works.begin(), works.end(), [](const QJsonValueRef &a, const QJsonValueRef &b) {
            return a.toObject().value(QStringLiteral("order")).toInteger() < b.toObject().value(QStringLiteral("order")).toInteger();
        });
        works.erase(oldest);
    }
    devices.insert(device, works);
    root.insert(QStringLiteral("format"), 1);
    root.insert(QStringLiteral("next"), order);
    root.insert(QStringLiteral("devices"), devices);
    makeFolder(QFileInfo(m_path).absolutePath());
    writeJsonFile(m_path, root);
    m_readSize = -2; // what was written is read back at the next lookup
}

std::optional<qint64> GpuPeaks::peak(const QString &device, const QString &work) const {
    const QMutexLocker lock(&m_mutex);
    const QJsonValue found = read().value(QStringLiteral("devices")).toObject().value(device).toObject().value(work);
    if (!found.isObject())
        return std::nullopt;
    const qint64 mb = found.toObject().value(QStringLiteral("peak_mb")).toInteger();
    return mb > 0 ? std::optional<qint64>(mb) : std::nullopt;
}

} // namespace fugue
