// The run queue panel and the lanes of the queue (spec 9.8, #849): the rows and the count (what the window's busy checks read, such as a
// host update's) include the runs of every lane, a lane made while the window lives is watched, a dead run of any lane is ended when the
// queue is read, and moving to the front and cancelling find a run in its own lane.
//
// Seam: RunQueue on temporary queue and run folders, as the CLI's `fugue run` leaves them (test_run_queue.cpp); a Lock held in the test is
// the worker of a run that is going.

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/queue.h"
#include "engine/run_folder.h"
#include "engine/run_lane.h"
#include "run/run_queue.h"

using namespace fugue;

class TestRunQueueLanes : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

    RunQueuePaths paths() const { return {m_dir.filePath("runs"), m_dir.filePath("queue"), m_dir.filePath("engine.lock")}; }
    RunLane lane(const QString &instance) const { return instanceLane(instance, m_dir.filePath("queue"), m_dir.filePath("engine.lock")); }
    RunLane local() const { return localLane(m_dir.filePath("queue"), m_dir.filePath("engine.lock")); }

    // A run `fugue run` queued in `where`: its folder and its entry.
    void queued(const RunLane &where, const QString &id, bool first = false) {
        const Result<RunFolder> folder = RunFolder::create(m_dir.filePath("runs"), id);
        QVERIFY(folder.ok());
        QVERIFY(folder->queued("/w/" + id + ".fugue"));
        QVERIFY(ensureLane(where));
        QVERIFY(where.queue().enqueue(id, "/w/" + id + ".fugue", first));
    }
    static QStringList runs(const QVariantList &rows) {
        QStringList list;
        for (const QVariant &row : rows)
            list << row.toMap().value("run").toString();
        return list;
    }
    QString statusOf(const QString &id) const { return RunFolder::open(m_dir.filePath("runs"), id)->state().value("status").toString(); }

private slots:
    void init() { QDir(m_dir.path()).removeRecursively(); QDir().mkpath(m_dir.path()); }

    // A lane made while the window lives (its folder and the one above it did not exist) is seen at once, and so is the next entry of a
    // lane the window already watches: the count is what the window's busy checks read.
    void aLaneMadeWhileTheWindowLivesIsSeenAsItFillsAndCountsAsBusy() {
        RunQueue list(paths());
        QVERIFY(list.entries().isEmpty());
        QSignalSpy changed(&list, &RunQueue::changed);
        queued(lane("pod"), "run-a");
        QTRY_COMPARE(list.count(), 1);
        QCOMPARE(runs(list.entries()), QStringList{"run-a"});
        changed.clear();
        queued(lane("pod"), "run-b");
        QTRY_COMPARE(list.count(), 2); // the lane's own folder is watched now
        queued(lane("gx10"), "run-c");
        QTRY_COMPARE(list.count(), 3);
        QVERIFY(changed.count() > 0);
    }

    // Each lane counts its own positions: 0 the run going, then the waiting ones; the local lane's rows come first.
    void rowsOfEveryLaneFollowTheLocalOnesAndPositionsAreCountedPerLane() {
        Lock localWorker(paths().lockPath), podWorker(lane("pod").lockPath);
        QVERIFY(localWorker.tryAcquire() && podWorker.tryAcquire());
        queued(lane("pod"), "pod-a");
        queued(local(), "local-a");
        queued(lane("pod"), "pod-b");
        queued(local(), "local-b");
        QVERIFY(local().queue().activate("local-a"));
        QVERIFY(lane("pod").queue().activate("pod-a"));
        RunQueue list(paths());
        QCOMPARE(runs(list.entries()), (QStringList{"local-a", "local-b", "pod-a", "pod-b"}));
        QList<int> positions;
        for (const QVariant &row : list.entries())
            positions << row.toMap().value("position").toInt();
        QCOMPARE(positions, (QList<int>{0, 1, 0, 1}));
        QCOMPARE(list.entries().at(2).toMap().value("status").toString(), QStringLiteral("running"));
        // Each row names its lane, and the panel names it only once more than one lane has a row (laneCount).
        QStringList lanes;
        for (const QVariant &row : list.entries())
            lanes << row.toMap().value("lane").toString();
        QCOMPARE(lanes, (QStringList{"local", "local", "pod", "pod"}));
        QCOMPARE(list.laneCount(), 2);
        QVERIFY(local().queue().remove("local-a") && local().queue().remove("local-b")); // the local lane has no row any more
        list.refresh();
        QCOMPARE(list.laneCount(), 1);
    }

    // The queue is read: a lane's run whose worker is gone is ended, and a live one of another lane is not.
    void aDeadRunOfALaneIsEndedWhileALiveOneOfAnotherGoesOn() {
        queued(lane("pod"), "pod-dead");
        queued(local(), "local-live");
        QVERIFY(lane("pod").queue().activate("pod-dead"));
        QVERIFY(local().queue().activate("local-live"));
        Lock localWorker(paths().lockPath);
        QVERIFY(localWorker.tryAcquire()); // the pod's worker is gone: nobody holds its lane's lock
        RunQueue list(paths());
        QCOMPARE(runs(list.entries()), QStringList{"local-live"});
        QCOMPARE(statusOf("pod-dead"), QStringLiteral("failed"));
        QVERIFY(!findRun(m_dir.filePath("queue"), m_dir.filePath("engine.lock"), "pod-dead"));
    }

    // "Queue front" and Cancel find the run in its lane.
    void moveToFrontAndCancelFindARunInItsLane() {
        Lock podWorker(lane("pod").lockPath);
        QVERIFY(podWorker.tryAcquire());
        queued(lane("pod"), "pod-a");
        QVERIFY(lane("pod").queue().activate("pod-a"));
        queued(lane("pod"), "pod-b");
        queued(lane("pod"), "pod-c");
        queued(local(), "local-a");
        RunQueue list(paths());
        QCOMPARE(runs(list.entries()), (QStringList{"local-a", "pod-a", "pod-b", "pod-c"}));
        QVERIFY(list.moveToFront("pod-c"));
        list.refresh();
        QCOMPARE(runs(list.entries()), (QStringList{"local-a", "pod-a", "pod-c", "pod-b"}));
        list.cancel("pod-c");
        list.refresh();
        QCOMPARE(runs(list.entries()), (QStringList{"local-a", "pod-a", "pod-b"}));
        QCOMPARE(statusOf("pod-c"), QStringLiteral("cancelled"));
        QCOMPARE(statusOf("pod-b"), QStringLiteral("queued"));
        QCOMPARE(statusOf("local-a"), QStringLiteral("queued"));
    }
};

QTEST_MAIN(TestRunQueueLanes)
#include "test_run_queue_lanes.moc"
