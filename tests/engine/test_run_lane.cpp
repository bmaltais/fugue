// The lanes of the run queue (engine/run_lane.h, spec 9.8, #849): where a lane lives for any instance name, how lanes are found on disk,
// and that each lane proves its runs' liveness with its own lock.
//
// Seam: RunLane, Queue and Lock over a temporary state folder; a lock held in this process is another process's, as every Lock opens
// its own file.

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/queue.h"
#include "engine/run_lane.h"

using namespace fugue;

class TestRunLane : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_count = 0;
    QString m_queue, m_lock;

    static QString runId(int n) { return QStringLiteral("20261201-000000-%1-r%2").arg(n, 3, 10, QLatin1Char('0')).arg(n); }

private slots:
    void init() {
        const QString base = m_dir.filePath(QString::number(++m_count));
        m_queue = base + "/state/queue";
        m_lock = base + "/state/engine.lock";
    }

    // An instance's name is only ever a hash in a path: ".." or "/" cannot leave the lanes folder, and a name "local" is not the local lane.
    void anyInstanceNameIsASafeFolderAndLockName() {
        QSet<QString> ids;
        for (const QString &name : {QStringLiteral(".."), QStringLiteral("/"), QStringLiteral("a/../../b"), QStringLiteral("local"),
                                    QStringLiteral(""), QStringLiteral("Gx10 \xc3\xa9"), QStringLiteral("gx10")}) {
            const RunLane lane = instanceLane(name, m_queue, m_lock);
            QVERIFY2(QRegularExpression("^[0-9a-f]{24}$").match(lane.id).hasMatch(), qPrintable(name));
            QCOMPARE(lane.queueDir, m_queue + "/lanes/" + lane.id);
            QCOMPARE(lane.lockPath, QFileInfo(m_lock).absolutePath() + "/lane-" + lane.id + ".lock");
            QVERIFY(!lane.isLocal());
            QVERIFY(lane.crossRootLock.isEmpty()); // a remote lane uses no local GPU
            QVERIFY(!ids.contains(lane.id));
            ids.insert(lane.id);
        }
        QVERIFY(instanceLane("gx10", m_queue, m_lock).id == instanceLane("gx10", m_queue, m_lock).id);
        const RunLane local = localLane(m_queue, m_lock);
        QVERIFY(local.isLocal());
        QCOMPARE(local.queueDir, m_queue);
        QCOMPARE(local.lockPath, m_lock);
        QCOMPARE(local.name(), QStringLiteral("local"));
        QVERIFY(!ids.contains(local.id));
        QVERIFY(ensureLane(instanceLane("..", m_queue, m_lock)));
        QVERIFY(!QDir(QFileInfo(m_queue).absolutePath() + "/..").entryList().contains("lane.json")); // nothing written outside the lane's folder
        QCOMPARE(QDir(m_queue + "/lanes").entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
    }

    void lanesAreListedFromDiskLocalFirstWithTheirInstanceNames() {
        QCOMPARE(runLanes(m_queue, m_lock).size(), 1); // no lanes folder: the local lane only
        const RunLane pod = instanceLane("pod", m_queue, m_lock), host = instanceLane("gx10", m_queue, m_lock);
        QVERIFY(ensureLane(pod));
        QVERIFY(ensureLane(host));
        QVERIFY(ensureLane(host)); // again: nothing changes
        const QList<RunLane> lanes = runLanes(m_queue, m_lock);
        QCOMPARE(lanes.size(), 3);
        QVERIFY(lanes.first().isLocal());
        QSet<QString> names;
        for (const RunLane &lane : lanes.mid(1)) {
            names.insert(lane.name());
            QVERIFY(lane.lockPath.endsWith("/lane-" + lane.id + ".lock"));
        }
        QCOMPARE(names, (QSet<QString>{"pod", "gx10"}));
        QVERIFY(runLanes(QString(), m_lock).isEmpty()); // no queue folder at all
    }

    // A deleted or renamed instance leaves its lane's entries behind: they are listed, found and can be ended; a lane whose
    // lane.json is gone is still a lane.
    void aLaneOfAnInstanceThatIsGoneIsStillFound() {
        const RunLane gone = instanceLane("old-pod", m_queue, m_lock);
        QVERIFY(ensureLane(gone));
        QVERIFY(gone.queue().enqueue(runId(1), "/w/a.fugue", false));
        QVERIFY(QFile::remove(gone.queueDir + "/lane.json"));
        const std::optional<LaneEntry> found = findRun(m_queue, m_lock, runId(1));
        QVERIFY(found);
        QCOMPARE(found->lane.id, gone.id);
        QCOMPARE(found->lane.queueDir, gone.queueDir);
        QCOMPARE(found->lane.name(), QStringLiteral("(unknown)"));
        QVERIFY(found->lane.instance.isEmpty());
        QVERIFY(!findRun(m_queue, m_lock, runId(2)));
    }

    void everyReaderSeesEveryLanesEntriesEachInItsOwnOrder() {
        const RunLane local = localLane(m_queue, m_lock), pod = instanceLane("pod", m_queue, m_lock);
        QVERIFY(ensureLane(pod));
        QVERIFY(local.queue().enqueue(runId(1), "/w/a.fugue", false));
        QVERIFY(pod.queue().enqueue(runId(2), "/w/b.fugue", false));
        QVERIFY(pod.queue().enqueue(runId(3), "/w/c.fugue", false));
        QVERIFY(pod.queue().enqueue(runId(4), "/w/d.fugue", true)); // first: within its own lane
        const QList<LaneEntry> all = allEntries(m_queue, m_lock);
        QStringList order;
        for (const LaneEntry &each : all)
            order << each.lane.name() + ":" + each.entry.run.right(2);
        QCOMPARE(order, (QStringList{"local:r1", "pod:r4", "pod:r2", "pod:r3"}));
        QCOMPARE(queuedRuns(m_queue), (QSet<QString>{runId(1), runId(2), runId(3), runId(4)}));
        QVERIFY(queuedRuns(QString()).isEmpty());
        QCOMPARE(findRun(m_queue, m_lock, runId(3))->lane.name(), QStringLiteral("pod"));
        QCOMPARE(findRun(m_queue, m_lock, runId(1))->lane.name(), QStringLiteral("local"));
    }

    // An older Fugue reads `queue/` for plain files, so it sees no entry of a lane, and its discardDead cannot end one.
    void anOlderFugueListsPlainFilesOnlyAndSeesNoLaneEntry() {
        const RunLane pod = instanceLane("pod", m_queue, m_lock);
        QVERIFY(ensureLane(pod));
        QVERIFY(pod.queue().enqueue(runId(1), "/w/a.fugue", false));
        QVERIFY(pod.queue().activate(runId(1)));
        QVERIFY(Queue(m_queue).entries().isEmpty());
        QVERIFY(!Queue(m_queue).find(runId(1)));
        Lock engine(m_lock); // an older Fugue's discardDead can take the engine lock: it ends the active entries of its folder only
        QVERIFY(Queue(m_queue).discardDead(engine).isEmpty());
        QVERIFY(findRun(m_queue, m_lock, runId(1)));
    }

    // Each lane's own lock proves its runs alive: the dead run of one lane is ended while the other lane's live run goes on, and the
    // reverse, once each (a second look finds nothing).
    void eachLaneProvesItsOwnRunsAliveWithItsOwnLock() {
        const RunLane local = localLane(m_queue, m_lock), pod = instanceLane("pod", m_queue, m_lock);
        QVERIFY(ensureLane(pod));
        QVERIFY(local.queue().enqueue(runId(1), "/w/a.fugue", false));
        QVERIFY(pod.queue().enqueue(runId(2), "/w/b.fugue", false));
        QVERIFY(local.queue().activate(runId(1)));
        QVERIFY(pod.queue().activate(runId(2)));
        const auto look = [&](const RunLane &lane) {
            Lock probe(lane.lockPath);
            return lane.queue().discardDead(probe);
        };
        {
            // Both workers alive: each holds its own lane's lock.
            Lock localWorker(m_lock), podWorker(pod.lockPath);
            QVERIFY(localWorker.tryAcquire());
            QVERIFY(podWorker.tryAcquire());
            QVERIFY(look(local).isEmpty());
            QVERIFY(look(pod).isEmpty());
        }
        {
            // The lane's worker was killed (its lock went with it), the local one lives on.
            Lock localWorker(m_lock);
            QVERIFY(localWorker.tryAcquire());
            QVERIFY(look(local).isEmpty());
            QCOMPARE(look(pod), QStringList{runId(2)});
            QVERIFY(look(pod).isEmpty()); // ended once
            QVERIFY(!findRun(m_queue, m_lock, runId(2)));
            QVERIFY(findRun(m_queue, m_lock, runId(1)));
        }
        QVERIFY(pod.queue().enqueue(runId(3), "/w/c.fugue", false));
        QVERIFY(pod.queue().activate(runId(3)));
        {
            // The reverse: the local worker died, the lane's lives on.
            Lock podWorker(pod.lockPath);
            QVERIFY(podWorker.tryAcquire());
            QVERIFY(look(pod).isEmpty());
            QCOMPARE(look(local), QStringList{runId(1)});
            QVERIFY(findRun(m_queue, m_lock, runId(3)));
        }
    }
};

QTEST_GUILESS_MAIN(TestRunLane)
#include "test_run_lane.moc"
