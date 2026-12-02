#include "engine/run_lane.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>

#include "engine/json.h"

namespace fugue {

namespace {

const QString kLocal = QStringLiteral("local");
const QString kLaneFile = QStringLiteral("lane.json");

// The folder (and lock) name of an instance: a hash, so the name's characters never reach a path.
QString idOf(const QString &instance) {
    return QString::fromLatin1(QCryptographicHash::hash(instance.toUtf8(), QCryptographicHash::Sha256).toHex().left(24));
}

QString lanesDir(const QString &queueDir) { return queueDir + QStringLiteral("/lanes"); }

QString lockOf(const QString &id, const QString &lockPath) {
    return lockPath.isEmpty() ? QString() : QFileInfo(lockPath).absolutePath() + QStringLiteral("/lane-") + id + QStringLiteral(".lock");
}

} // namespace

QString RunLane::name() const {
    if (isLocal())
        return kLocal;
    return instance.isEmpty() ? QStringLiteral("(unknown)") : instance;
}

RunLane localLane(const QString &queueDir, const QString &lockPath) {
    return RunLane{kLocal, {}, queueDir, lockPath, Queue::crossRootLockFor(lockPath)};
}

RunLane instanceLane(const QString &instance, const QString &queueDir, const QString &lockPath) {
    const QString id = idOf(instance);
    return RunLane{id, instance, lanesDir(queueDir) + QLatin1Char('/') + id, lockOf(id, lockPath), {}};
}

bool ensureLane(const RunLane &lane) {
    if (lane.isLocal())
        return true;
    const QString file = lane.queueDir + QLatin1Char('/') + kLaneFile;
    if (!QDir().mkpath(lane.queueDir))
        return false;
    if (QFile::exists(file))
        return true;
    return writeJsonFile(file, QJsonObject{{"instance", lane.instance}}).isEmpty();
}

QList<RunLane> runLanes(const QString &queueDir, const QString &lockPath) {
    if (queueDir.isEmpty())
        return {}; // no queue at all (a test's folders): QDir("") would be the current folder
    QList<RunLane> lanes{localLane(queueDir, lockPath)};
    for (const QString &id : QDir(lanesDir(queueDir)).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const QString dir = lanesDir(queueDir) + QLatin1Char('/') + id;
        const Result<QJsonObject> said = readJsonObject(dir + QLatin1Char('/') + kLaneFile);
        lanes.append(RunLane{id, said ? said->value("instance").toString() : QString(), dir, lockOf(id, lockPath), {}});
    }
    return lanes;
}

QList<LaneEntry> allEntries(const QString &queueDir, const QString &lockPath) {
    QList<LaneEntry> all;
    for (const RunLane &lane : runLanes(queueDir, lockPath))
        for (const QueueEntry &entry : lane.queue().entries())
            all.append({lane, entry});
    return all;
}

std::optional<LaneEntry> findRun(const QString &queueDir, const QString &lockPath, const QString &run) {
    for (const RunLane &lane : runLanes(queueDir, lockPath)) {
        QueueEntry entry;
        if (lane.queue().find(run, &entry))
            return LaneEntry{lane, entry};
    }
    return std::nullopt;
}

QSet<QString> queuedRuns(const QString &queueDir) {
    QSet<QString> runs;
    for (const LaneEntry &each : allEntries(queueDir, {}))
        runs.insert(each.entry.run);
    return runs;
}

} // namespace fugue
