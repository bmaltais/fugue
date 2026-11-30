#include "engine/upload_speed.h"

#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>

#include <cmath>

namespace fugue {

namespace {
QMutex &lock() {
    static QMutex mutex;
    return mutex;
}
} // namespace

QString uploadSpeedsPath() { return stateDir() + QStringLiteral("/upload_speeds.json"); }

std::optional<double> lastUploadSpeed(const QString &host, const QString &path) {
    QMutexLocker locker(&lock());
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    const double speed = QJsonDocument::fromJson(file.readAll()).object().value(host).toDouble(0);
    if (speed <= 0)
        return std::nullopt;
    return speed;
}

void recordUploadSpeed(const QString &host, qint64 bytes, double seconds, const QString &path) {
    if (host.isEmpty() || bytes < (qint64(1) << 20) || seconds < 1.0) // a few chunks over a second say nothing about the line
        return;
    QMutexLocker locker(&lock());
    QJsonObject speeds;
    if (QFile file(path); file.open(QIODevice::ReadOnly))
        speeds = QJsonDocument::fromJson(file.readAll()).object();
    speeds.insert(host, double(bytes) / seconds);
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile out(path);
    if (out.open(QIODevice::WriteOnly)) {
        out.write(QJsonDocument(speeds).toJson(QJsonDocument::Compact));
        out.commit();
    }
}

QString uploadTimeText(qint64 bytes, double bytesPerSecond) {
    if (bytes <= 0 || bytesPerSecond <= 0)
        return {};
    const qint64 minutes = qint64(std::ceil(double(bytes) / bytesPerSecond / 60.0));
    const qint64 rounded = minutes < 10 ? minutes : (minutes + 2) / 5 * 5; // a guess: to the nearest 5 minutes from 10
    if (bytes / bytesPerSecond < 60)
        return QStringLiteral("under a minute");
    if (rounded == 1)
        return QStringLiteral("about a minute");
    if (rounded < 60)
        return QStringLiteral("about %1 minutes").arg(rounded);
    return QStringLiteral("about %1 h %2 min").arg(rounded / 60).arg(rounded % 60);
}

} // namespace fugue
