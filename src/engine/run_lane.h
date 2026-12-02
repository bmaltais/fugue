#pragma once

// Lanes of the run queue (spec 9.8, #849). A run is in exactly one lane for its whole life. The `local` lane is the queue of 9.8
// as it was: `queue/`, `engine.lock` and the cross-root GPU lock. A run whose nodes all run on one RunPod pod or one paired HTTP helper
// (laneInstanceFor, run_lane_choice.h) is in the lane of that instance: its own queue folder `queue/lanes/<id>/` and lock
// `lane-<id>.lock` beside engine.lock, no cross-root lock (it uses no local GPU). Each lane is an ordinary Queue and Lock, so its turn,
// "run first", its order and the discarding of dead entries (Queue::discardDead, which proves liveness with the lane's own lock) work
// per lane with no change; only what lists or finds runs goes over every lane, through the functions here.
//
// Why folders and not a field: discardDead ends every active entry whose lock it can take, and an older Fugue lists plain files of
// `queue/` only, so it never sees a lane's entry and never ends a live remote run; a lane field in one folder would make every
// observer's liveness rule depend on it.
//
// The id is a hash of the instance's name, so any name (`..`, `/`, `local`) is a safe folder and lock name; the name itself is in
// `lane.json` inside the lane's folder. Lanes are found by listing the folder, so the entries of an instance that was deleted or renamed
// meanwhile are still found, and ended.

#include <QList>
#include <QSet>
#include <QString>

#include <optional>

#include "engine/queue.h"

namespace fugue {

struct RunLane {
    QString id;            // "local", or the folder name under `lanes/` (a hash of the instance name)
    QString instance;      // the provider instance the lane serves; empty for the local lane
    QString queueDir;
    QString lockPath;      // the lane's lock; empty when the base has no lock (a test's folders)
    QString crossRootLock; // the local lane's second lock (Queue::crossRootLockFor), empty for the others

    bool isLocal() const { return id == QLatin1String("local"); }
    // What people and `runs list --json` call it: "local", or the instance's name ("(unknown)" when its lane.json is gone).
    QString name() const;
    Queue queue() const { return Queue(queueDir); }
    // The lane's turn lock, as the run that has the turn holds it for its whole life (rw_lock.h's order: first).
    Lock makeLock() const { return Lock(lockPath, crossRootLock); }
};

// An entry of a lane's queue.
struct LaneEntry {
    RunLane lane;
    QueueEntry entry;
};

// The local lane for the queue folder and engine lock of a process (Queue::defaultDir(), Queue::defaultLockPath(), or a test's own).
RunLane localLane(const QString &queueDir, const QString &lockPath);
// The lane of the instance named `instance`. Nothing is written (ensureLane does).
RunLane instanceLane(const QString &instance, const QString &queueDir, const QString &lockPath);
// Makes the lane's folder and writes its lane.json (the instance's name) unless it is there. False when it could not be written.
bool ensureLane(const RunLane &lane);

// Every lane on disk (none for an empty queue folder): the local one first, then each folder under `<queueDir>/lanes/` in name order, with the instance's name read from
// its lane.json. A folder with no readable lane.json is still a lane (its entries are found and ended), named "(unknown)".
QList<RunLane> runLanes(const QString &queueDir, const QString &lockPath);
// Each lane's entries in its queue order (the active one first), the local lane's first.
QList<LaneEntry> allEntries(const QString &queueDir, const QString &lockPath);
// The run's entry in whichever lane has it; nothing when it has none (ended, or never queued).
std::optional<LaneEntry> findRun(const QString &queueDir, const QString &lockPath, const QString &run);
// The ids of every run in any lane's queue: queued or going.
QSet<QString> queuedRuns(const QString &queueDir);

} // namespace fugue
