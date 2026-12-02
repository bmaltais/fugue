// Lanes of the run queue from the command line (spec 9.8, #849): a run whose nodes all run on one RunPod pod or paired helper has a
// queue and a lock of its own (engine/run_lane.h), so it goes while a local run goes, and what lists, finds, cancels and ends runs
// looks in every lane.
//
// Seam: the `fugue` command line as a subprocess (fugue_with_fakes, as test_cli_run.cpp), with queue entries of lanes written by hand
// where a worker is not the point (the entry a worker of a lane has, and a process that is or is not its worker), and real workers
// where it is.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include <functional>
#include <memory>

#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../test_paths.h"
#include "engine/queue.h"
#include "engine/run_folder.h"
#include "engine/run_lane.h"

using namespace fugue;

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QList<QJsonObject> lines() const {
        QList<QJsonObject> list;
        for (const QByteArray &line : out.trimmed().split('\n'))
            list.append(QJsonDocument::fromJson(line).object());
        return list;
    }
};

QJsonObject manifest(const QString &id, bool sink) {
    return QJsonObject{{"manifest", 1}, {"id", id}, {"version", "1.0.0"}, {"name", id}, {"runtime", QJsonObject{{"kind", "builtin"}}},
                       {"inputs", QJsonArray()}, {"outputs", QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}}}, {"sink", sink}};
}

QByteArray flow(const QByteArray &nodes) { return "{\"fugue\": 1, \"graph\": {\"nodes\": {" + nodes + "}}}"; }

// Holds a lock file the way a worker does (flock), from this process, until destroyed.
struct Held {
    explicit Held(const QString &file) {
        QDir().mkpath(QFileInfo(file).path());
        fd = ::open(QFile::encodeName(file).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            fd = -1;
        }
    }
    ~Held() { release(); }
    void release() {
        if (fd >= 0)
            ::close(fd);
        fd = -1;
    }
    int fd = -1;
};

// A process that is the worker of `run` as far as /proc says (isRunWorker: `__worker <run>` among its arguments), doing nothing.
struct FakeWorker {
    explicit FakeWorker(const QString &run) {
        process.start("sh", {"-c", "read -r line; :", "__worker", run}); // waits on its stdin (a pipe nobody writes), no child process to leave behind
        started = process.waitForStarted();
    }
    ~FakeWorker() {
        process.kill();
        process.waitForFinished();
    }
    qint64 pid() const { return process.processId(); }
    QProcess process;
    bool started = false;
};

} // namespace

class TestCliLanes : public QObject {
    Q_OBJECT

    QTemporaryDir *m_dir = nullptr;
    int m_runs = 0;

    QString path(const QString &name) const { return m_dir->filePath(name); }
    QString runsRoot() const { return path("cache/fugue/runs"); }
    QString queueDir() const { return path("state/fugue/queue"); }
    QString lockPath() const { return path("state/fugue/engine.lock"); }
    QString gate() const { return path("gate"); }
    RunLane local() const { return localLane(queueDir(), lockPath()); }
    RunLane laneOf(const QString &instance) const { return instanceLane(instance, queueDir(), lockPath()); }

    void write(const QString &file, const QByteArray &bytes) const {
        QDir().mkpath(QFileInfo(file).path());
        QFile handle(file);
        QVERIFY2(handle.open(QIODevice::WriteOnly), qPrintable(file));
        handle.write(bytes);
    }

    Outcome fugue(const QStringList &args) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.remove("DISPLAY");
        env.remove("WAYLAND_DISPLAY");
        env.insert("XDG_CACHE_HOME", path("cache"));
        env.insert("XDG_STATE_HOME", path("state"));
        env.insert("XDG_CONFIG_HOME", path("config"));
        QDir().mkpath(path("runtime"));
        env.insert("XDG_RUNTIME_DIR", path("runtime"));
        env.remove("FUGUE_BASE_XDG_RUNTIME_DIR");
        env.insert("HOME", path("home"));
        env.insert("FUGUE_NODE_MANIFESTS", path("manifests"));
        env.insert("FUGUE_TEST_GATE", gate());
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(fugueFakeBinary(), args);
        Outcome outcome;
        if (!process.waitForFinished(120000)) {
            process.kill();
            process.waitForFinished();
            qWarning("fugue timed out: %s", qPrintable(args.join(' ')));
            return outcome;
        }
        outcome.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

    QString statusOf(const QString &id) const {
        const auto folder = RunFolder::open(runsRoot(), id);
        return folder.ok() ? folder->state().value("status").toString() : QString();
    }

    QString newRunId() { return QStringLiteral("20261201-000000-000-lane%1").arg(++m_runs); }

    // A run folder in `status` and an entry in `lane`'s queue, as a starter and a worker leave them: `entryClass` 0 is active. With
    // `worker` the entry names that process (a stand-in that is the run's worker as far as /proc says), else a gone one.
    QString fabricate(const RunLane &lane, const QString &status, const QString &entryClass, qint64 pid, const QString &id = {}, const QString &started = {}) {
        const QString run = id.isEmpty() ? newRunId() : id;
        auto folder = RunFolder::create(runsRoot(), run);
        if (!folder.ok()) {
            qWarning("cannot make run %s", qPrintable(run));
            return {};
        }
        QJsonObject state{{"status", status}};
        if (!started.isEmpty())
            state.insert("started", started);
        folder->writeState(state);
        if (!ensureLane(lane))
            return {};
        write(lane.queueDir + "/" + entryClass + "-0000000000000" + QString::number(m_runs % 10) + "-" + run,
              QJsonDocument(QJsonObject{{"run", run}, {"pid", double(pid)}}).toJson());
        return run;
    }

    // A run of a lane with a live stand-in for its worker.
    struct Live {
        QString id;
        std::unique_ptr<FakeWorker> worker;
    };
    Live fabricateLive(const RunLane &lane, const QString &status, const QString &entryClass, const QString &started = {}) {
        Live live;
        live.id = newRunId();
        live.worker = std::make_unique<FakeWorker>(live.id);
        if (!live.worker->started || fabricate(lane, status, entryClass, live.worker->pid(), live.id, started).isEmpty())
            qFatal("cannot make a live run");
        return live;
    }

    static qint64 deadPid() {
        const pid_t child = ::fork();
        if (child == 0)
            ::_exit(0);
        int status = 0;
        ::waitpid(child, &status, 0);
        return child;
    }

    static bool processAlive(qint64 pid) { return pid > 0 && ::kill(pid_t(pid), 0) == 0; }

    QJsonObject listed(const QJsonArray &runs, const QString &id) const {
        for (const QJsonValue &run : runs)
            if (run.toObject().value("id").toString() == id)
                return run.toObject();
        return {};
    }

private slots:
    void init() {
        delete m_dir;
        m_dir = new QTemporaryDir;
        QVERIFY(m_dir->isValid());
        write(path("manifests/hold/node.json"), QJsonDocument(manifest("fugue/hold", true)).toJson());
        write(path("hold.fugue"), flow("\"h\": {\"type\": \"fugue/hold\", \"version\": \"1.0.0\", \"inputs\": {}}"));
    }

    void cleanup() {
        QVERIFY2(QFile(gate()).open(QIODevice::WriteOnly), "gate");
        QTRY_VERIFY_WITH_TIMEOUT(allEntries(queueDir(), lockPath()).isEmpty() || !anyWorkerOf(runsRoot()), 60000);
        delete m_dir;
        m_dir = nullptr;
    }

    // A lane's run whose worker was killed has no lock holder: whoever looks ends it as failed, once, whichever command it is, and a
    // local run that goes meanwhile is left alone.
    void aLaneRunWhoseWorkerWasKilledIsEndedByAnyReaderWhileTheLocalRunGoesOn() {
        const Outcome started = fugue({"run", path("hold.fugue"), "--json"});
        QCOMPARE(started.exitCode, 0);
        const QString localRun = started.data().value("run").toString();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(localRun), QString("running"), 45000);
        const qint64 localWorker = qint64(RunFolder::open(runsRoot(), localRun)->state().value("pid").toDouble());

        const QList<std::pair<QString, std::function<void(const QString &)>>> readers = {
            {"list", [&](const QString &) { fugue({"runs", "list", "--json"}); }},
            {"status", [&](const QString &id) { fugue({"runs", "status", id, "--json"}); }},
            {"events --follow", [&](const QString &id) { fugue({"runs", "events", id, "--follow"}); }},
            {"cancel", [&](const QString &id) { fugue({"runs", "cancel", id, "--json"}); }},
        };
        for (const auto &reader : readers) {
            const QString id = fabricate(laneOf("pod"), "running", "0", deadPid());
            reader.second(id);
            QVERIFY2(statusOf(id) == "failed", qPrintable(reader.first + ": " + statusOf(id)));
            QVERIFY2(!findRun(queueDir(), lockPath(), id), qPrintable(reader.first));
            QCOMPARE(statusOf(localRun), QString("running"));
            QVERIFY(processAlive(localWorker));
        }
        // Once: the run has one end.
        const QString once = fabricate(laneOf("pod"), "running", "0", deadPid());
        fugue({"runs", "list", "--json"});
        const auto ends = RunFolder::open(runsRoot(), once)->events().size();
        fugue({"runs", "list", "--json"});
        QCOMPARE(RunFolder::open(runsRoot(), once)->events().size(), ends);
        QVERIFY(QFile(gate()).open(QIODevice::WriteOnly));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(localRun), QString("ok"), 45000);
    }

    // The reverse: the local worker died, a lane's worker lives (it holds its lane's lock): the local run is ended and the lane's is not.
    void aKilledLocalWorkersRunIsEndedWhileALiveLaneWorkersRunGoesOn() {
        const RunLane pod = laneOf("pod");
        Live running = fabricateLive(pod, "running", "0");
        Held podLock(pod.lockPath); // what the lane's worker holds for its run
        QVERIFY(podLock.fd >= 0);
        const QString localRun = fabricate(local(), "running", "0", deadPid()); // its worker died
        QCOMPARE(fugue({"runs", "list", "--json"}).exitCode, 0);
        QCOMPARE(statusOf(localRun), QString("failed"));
        QCOMPARE(statusOf(running.id), QString("running"));
        QVERIFY(findRun(queueDir(), lockPath(), running.id));
        fugue({"runs", "status", running.id, "--json"});
        QCOMPARE(statusOf(running.id), QString("running"));
        // A cancel reaches exactly that worker.
        const Outcome cancel = fugue({"runs", "cancel", running.id, "--json"});
        QCOMPARE(cancel.data().value("status").toString(), QString("cancelling"));
        QTRY_VERIFY_WITH_TIMEOUT(running.worker->process.state() == QProcess::NotRunning, 10000);
    }

    // The entry of an instance that was deleted (its lane.json names one providers.json no longer has, or is gone itself) is found
    // and ended: a dead one by any reader, a waiting one by a cancel.
    void anEntryOfAnInstanceThatIsGoneIsFoundAndEnded() {
        const RunLane gone = laneOf("deleted-pod");
        const QString dead = fabricate(gone, "queued", "5", deadPid());
        QVERIFY(QFile::remove(gone.queueDir + "/lane.json")); // even its name is gone
        fugue({"runs", "list", "--json"});
        QCOMPARE(statusOf(dead), QString("failed"));
        QVERIFY(!findRun(queueDir(), lockPath(), dead));

        Live waiting = fabricateLive(laneOf("renamed-pod"), "queued", "5");
        const Outcome cancel = fugue({"runs", "cancel", waiting.id, "--json"});
        QCOMPARE(cancel.data().value("cancelled").toBool(), true);
        QCOMPARE(statusOf(waiting.id), QString("cancelled"));
        QVERIFY(!findRun(queueDir(), lockPath(), waiting.id));
    }

    // A waiting entry is taken out of its own lane, by its exact file, and nothing else is.
    void cancelRemovesExactlyAWaitingLaneEntry() {
        const RunLane pod = laneOf("pod");
        Live first = fabricateLive(pod, "queued", "5"), second = fabricateLive(pod, "queued", "5");
        Live other = fabricateLive(laneOf("gx10"), "queued", "5");
        const Outcome cancel = fugue({"runs", "cancel", second.id, "--json"});
        QCOMPARE(cancel.exitCode, 0);
        QCOMPARE(cancel.data().value("cancelled").toBool(), true);
        QCOMPARE(statusOf(second.id), QString("cancelled"));
        QVERIFY(!findRun(queueDir(), lockPath(), second.id));
        QCOMPARE(statusOf(first.id), QString("queued"));
        QVERIFY(findRun(queueDir(), lockPath(), first.id));
        QCOMPARE(statusOf(other.id), QString("queued"));
        QVERIFY(findRun(queueDir(), lockPath(), other.id));
    }

    // `runs list --json` says each queued run's lane, and a position is that of the run's own queue: 0 the one going, then the waiting.
    void runsListNamesTheLaneAndCountsPositionsPerLane() {
        const RunLane pod = laneOf("pod");
        Held localLock(lockPath()), podLock(pod.lockPath); // the two lanes' workers
        QVERIFY(localLock.fd >= 0 && podLock.fd >= 0);
        Live localGoing = fabricateLive(local(), "running", "0"), localWaiting = fabricateLive(local(), "queued", "5");
        Live podGoing = fabricateLive(pod, "running", "0"), podWaiting = fabricateLive(pod, "queued", "5");
        Live gx10Waiting = fabricateLive(laneOf("gx10"), "queued", "5");
        const Outcome list = fugue({"runs", "list", "--json"});
        QCOMPARE(list.exitCode, 0);
        const QJsonArray runs = list.data().value("runs").toArray();
        const auto lanePosition = [&](const QString &id) { return listed(runs, id).value("lane").toString() + ":" + QString::number(listed(runs, id).value("position").toInt(-1)); };
        QCOMPARE(lanePosition(localGoing.id), QStringLiteral("local:0"));
        QCOMPARE(lanePosition(localWaiting.id), QStringLiteral("local:1"));
        QCOMPARE(lanePosition(podGoing.id), QStringLiteral("pod:0"));
        QCOMPARE(lanePosition(podWaiting.id), QStringLiteral("pod:1"));
        QCOMPARE(lanePosition(gx10Waiting.id), QStringLiteral("gx10:0"));
        QCOMPARE(listed(runs, podGoing.id).value("status").toString(), QString("running"));
    }

    // A run folder is kept while any lane has its entry (`cache clear --kind runs`), also one that looks abandoned (old, not ended).
    void cacheClearKeepsTheRunsOfEveryLane() {
        const RunLane pod = laneOf("pod");
        Live kept = fabricateLive(pod, "queued", "5", "2026-01-01T00:00:00.000");
        const QString abandoned = fabricate(local(), "running", "5", 0, {}, "2026-01-01T00:00:00.000"); // in the old state of the queue's local entry
        QVERIFY(QFile::remove(queueDir() + "/5-0000000000000" + QString::number(m_runs % 10) + "-" + abandoned));
        const Outcome cleared = fugue({"cache", "clear", "--kind", "runs", "--json"});
        QCOMPARE(cleared.exitCode, 0);
        QVERIFY(RunFolder::open(runsRoot(), kept.id).ok());
        QVERIFY(QDir(runsRoot() + "/" + kept.id).exists());
        QVERIFY(!QDir(runsRoot() + "/" + abandoned).exists());
        const Outcome status = fugue({"cache", "status", "--json"});
        int protectedRuns = -1;
        for (const QJsonValue &kind : status.data().value("kinds").toArray())
            if (kind.toObject().value("kind").toString() == "runs")
                protectedRuns = kind.toObject().value("protected").toInt();
        QCOMPARE(protectedRuns, 1);
    }

private:
    // Whether a worker of any run in `runsRoot` is still a process.
    static bool anyWorkerOf(const QString &runsRoot) {
        const QStringList runs = QDir(runsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &pid : QDir("/proc").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QFile file("/proc/" + pid + "/cmdline");
            if (!pid.at(0).isDigit() || !file.open(QIODevice::ReadOnly))
                continue;
            const QList<QByteArray> arguments = file.readAll().split('\0');
            const qsizetype at = arguments.indexOf("__worker");
            if (at >= 0 && at + 1 < arguments.size() && runs.contains(QString::fromUtf8(arguments.at(at + 1))))
                return true;
        }
        return false;
    }
};

QTEST_GUILESS_MAIN(TestCliLanes)
#include "test_cli_lanes.moc"
