// `fugue run` and what surrounds it (spec 9.8, 13.1): the queue folder and engine lock,
// the detached worker, --wait, cancel, --set and the garbage collection a worker does.
//
// Seam: the `fugue` command line as a subprocess, with no display. The binary is
// fugue_with_fakes: the same CLI, queue, lock and worker code as `fugue`, with fake node
// kernels and node types registered through cli::Hooks (the node types from the
// node.json files under $FUGUE_NODE_MANIFESTS, read by that binary's own main()). That
// is the more honest choice here. The production binary has no node types or kernels
// until M1, so through it nothing compiles; fake tables behind an env var would ship
// test code in the app.
// Nothing sleeps for a fixed time: the `hold` kernel waits on a gate file, and tests wait
// for observable states in the run folder.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QtTest>

#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../test_paths.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/queue.h"
#include "engine/result_cache.h"
#include "engine/rw_lock.h"
#include "cli/process.h"
#include "engine/registry.h"
#include "../engine/omarchy_fixture.h"
#include "cli/runs.h"
#include "engine/run_folder.h"

using namespace fugue;

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QString firstCode() const { return json().value("errors").toArray().at(0).toObject().value("code").toString(); }
    QList<QJsonObject> lines() const {
        QList<QJsonObject> list;
        for (const QByteArray &line : out.trimmed().split('\n'))
            list.append(QJsonDocument::fromJson(line).object());
        return list;
    }
};

QJsonObject manifest(const QString &id, bool sink, bool textInput) {
    return QJsonObject{
        {"manifest", 1},
        {"id", id},
        {"version", "1.0.0"},
        {"name", id},
        {"runtime", QJsonObject{{"kind", "builtin"}}},
        {"inputs", textInput ? QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}} : QJsonArray()},
        {"outputs", QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}}},
        {"sink", sink},
    };
}

QByteArray flow(const QByteArray &nodes) {
    return "{\"fugue\": 1, \"graph\": {\"nodes\": {" + nodes + "}}}";
}

const QByteArray node(const char *id, const char *type, const char *inputs = "{}") {
    return QByteArray("\"") + id + "\": {\"type\": \"" + type + "\", \"version\": \"1.0.0\", \"inputs\": " + inputs + "}";
}

// Holds the lock file the way another Fugue does (flock), from this process, until destroyed.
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

} // namespace

class TestCliRun : public QObject {
    Q_OBJECT

    QTemporaryDir *m_dir = nullptr;
    QString m_dataHome; // set by a test that installs a provider module

    QString path(const QString &name) const { return m_dir->filePath(name); }
    QString runsRoot() const { return path("cache/fugue/runs"); }
    QString queueDir() const { return path("state/fugue/queue"); }
    QString gate() const { return path("gate"); }

    void write(const QString &file, const QByteArray &bytes) const {
        QDir().mkpath(QFileInfo(file).path());
        QFile handle(file);
        QVERIFY2(handle.open(QIODevice::WriteOnly), qPrintable(file));
        handle.write(bytes);
    }

    Outcome fugue(const QStringList &args, const QString &binary = fugueFakeBinary()) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.remove("DISPLAY");
        env.remove("WAYLAND_DISPLAY");
        env.insert("XDG_CACHE_HOME", path("cache"));
        env.insert("XDG_STATE_HOME", path("state"));
        env.insert("XDG_CONFIG_HOME", path("config"));
        // The GPU lock (spec 1.4.2) is in the runtime folder: the test's own, never the session's.
        QDir().mkpath(path("runtime"));
        env.insert("XDG_RUNTIME_DIR", path("runtime"));
        env.remove("FUGUE_BASE_XDG_RUNTIME_DIR");
        // Not the developer's Omarchy state: its paired hosts would be instances (8.2).
        env.insert("HOME", path("home"));
        if (!m_dataHome.isEmpty())
            env.insert("XDG_DATA_HOME", m_dataHome);
        env.insert("FUGUE_NODE_MANIFESTS", path("manifests"));
        env.insert("FUGUE_TEST_GATE", gate());
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(binary, args);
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

    QString start(const QString &file, const QStringList &more = {}) const {
        const Outcome o = fugue(QStringList{"run", path(file), "--json"} + more);
        if (o.exitCode != 0)
            qWarning("run failed: %s", o.out.constData());
        return o.data().value("run").toString();
    }

    QString statusOf(const QString &id) const {
        const auto folder = RunFolder::open(runsRoot(), id);
        return folder.ok() ? folder->state().value("status").toString() : QString();
    }

    // Whether a worker of any run of this test is still a process (it exits just after it
    // removes its queue entry).
    bool anyWorkerAlive() const {
        const QStringList runs = QDir(runsRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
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

    // A process id that is certainly free: a child that has exited and been reaped.
    static qint64 deadPid() {
        const pid_t child = ::fork();
        if (child == 0)
            ::_exit(0);
        int status = 0;
        ::waitpid(child, &status, 0);
        return child;
    }

    void fabricateRun(const QString &id, const QString &status, const QString &entryClass, qint64 pid) const {
        auto folder = RunFolder::create(runsRoot(), id);
        QVERIFY(folder.ok());
        folder->writeState(QJsonObject{{"status", status}});
        write(queueDir() + "/" + entryClass + "-00000000000001-" + id,
              QJsonDocument(QJsonObject{{"run", id}, {"pid", double(pid)}}).toJson());
    }

    // For the parts of the CLI a test calls in-process.
    cli::Context context() const {
        cli::Context context;
        context.runsRoot = runsRoot();
        context.queueDir = queueDir();
        context.lockPath = path("state/fugue/engine.lock");
        return context;
    }

    QStringList queued() const { return QDir(queueDir()).entryList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name); }

    // The worker of a run is gone: its entry is out of the queue and it let go of the engine lock, which it holds to its last act (its eviction
    // comes after the run.done that `run --wait` returns at).
    void workerHasEnded() const {
        QTRY_VERIFY_WITH_TIMEOUT(Queue(queueDir()).entries().isEmpty() && Lock(path("state/fugue/engine.lock")).tryAcquire(), 30000);
    }

    // A result with a blob of its own in the worker's result store, for a run to evict (or not).
    void seedResult() const {
        const QByteArray bytes(64, 's');
        const QString dir = path("seed");
        QDir().mkpath(dir);
        QFile file(dir + "/latent.bin");
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(bytes);
        file.close();
        FileHashes hashes(path("seed-hashes.json"));
        ResultCache cache(path("cache/fugue/results"));
        QVERIFY(cache.store(sha256(bytes), "fugue/fake",
                            {{"latent", QJsonObject{{"data", "fugue/latent"}, {"path", dir + "/latent.bin"}, {"hash", sha256(bytes)}}}}, dir,
                            UsedBy{"/w/seed.fugue", "s"}, hashes).ok());
    }

    // The toy provider module (priced $0.02 an image, tests/provider_module_support) installed as the instance "Cloud", at `address`: one
    // out there, or, empty, one that runs on this computer.
    void installToyModule(const QString &address) {
        m_dataHome = path("data");
        const QString module = m_dataHome + "/fugue/providers/io.example.toy";
        QDir().mkpath(module);
        QVERIFY(QFile::copy(fugueFakeModuleProvider(), module + "/toy"));
        QFile(module + "/toy").setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        write(module + "/provider.json", "{\"manifest\": 1, \"id\": \"io.example.toy\", \"version\": \"0.1.0\", \"name\": \"Toy\", \"transport\": \"stdio\", \"start\": {\"command\": [\"./toy\", \"--stdio\"]}, \"capabilities\": [\"image.generate\"]}");
        write(path("config/fugue/providers.json"),
              QStringLiteral("{\"providers\": [{\"name\": \"Cloud\", \"type\": \"io.example.toy\"%1}]}").arg(address.isEmpty() ? QString() : QStringLiteral(", \"address\": \"%1\"").arg(address)).toUtf8());
    }

private slots:
    void init() {
        delete m_dir;
        m_dir = new QTemporaryDir;
        QVERIFY(m_dir->isValid());
        write(path("manifests/note/node.json"), QJsonDocument(manifest("fugue/note", false, false)).toJson());
        write(path("manifests/echo/node.json"), QJsonDocument(manifest("fugue/echo", true, true)).toJson());
        write(path("manifests/hold/node.json"), QJsonDocument(manifest("fugue/hold", true, false)).toJson());
        write(path("manifests/boom/node.json"), QJsonDocument(manifest("fugue/boom", true, false)).toJson());
        write(path("manifests/gen/node.json"), QJsonDocument(manifest("fugue/gen", true, false)).toJson());
        write(path("flow.fugue"), flow(node("a", "fugue/note") + "," + node("b", "fugue/echo", "{\"text\": {\"from\": \"a.text\"}}")));
        write(path("lit.fugue"), flow(node("b", "fugue/echo", "{\"text\": \"original\"}")));
        write(path("hold.fugue"), flow(node("h", "fugue/hold")));
        write(path("boom.fugue"), flow(node("x", "fugue/boom")));
        write(path("gen.fugue"), flow(node("g", "fugue/gen")));
    }

    void cleanup() {
        // Let any worker finish before its folders go away.
        // The real condition, not a pause: the queue is empty and every worker has exited.
        QVERIFY2(QFile(gate()).open(QIODevice::WriteOnly), "gate");
        QTRY_VERIFY_WITH_TIMEOUT(queued().isEmpty() && !anyWorkerAlive(), 60000);
        delete m_dir;
        m_dir = nullptr;
    }

    void runPrintsARunIdAndReturnsWhileAWorkerFinishesTheRun() {
        const Outcome o = fugue({"run", path("flow.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("ok").toBool(), true);
        QCOMPARE(o.data().value("status").toString(), QString("queued"));
        const QString id = o.data().value("run").toString();
        QVERIFY(!id.isEmpty());

        const Outcome events = fugue({"runs", "events", id, "--follow"});
        QCOMPARE(events.exitCode, 0);
        QCOMPARE(events.lines().last().value("event").toString(), QString("run.done"));
        QCOMPARE(events.lines().first().value("event").toString(), QString("run.queued"));

        const Outcome result = fugue({"runs", "result", id, "--json"});
        QCOMPARE(result.data().value("status").toString(), QString("ok"));
        QCOMPARE(result.data().value("outputs").toObject().value("b").toObject().value("text").toString(),
                 QString("hello"));
        QVERIFY(queued().isEmpty()); // --follow ends with the worker: its entry is gone
    }

    void runWaitStreamsEventsAndExitsZero() {
        const Outcome o = fugue({"run", path("flow.fugue"), "--wait", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QList<QJsonObject> lines = o.lines();
        QCOMPARE(lines.first().value("event").toString(), QString("run.queued"));
        QCOMPARE(lines.last().value("event").toString(), QString("run.done"));
        QCOMPARE(lines.last().value("status").toString(), QString("ok"));
        QVERIFY(queued().isEmpty()); // --wait ends with the worker, whose last writes come after run.done: its entry is gone
    }

    void runWaitExitsOneWhenARunFails() {
        const Outcome o = fugue({"run", path("boom.fugue"), "--wait"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.lines().last().value("status").toString(), QString("failed"));
    }

    void runWithAnyCompileErrorStartsNothing() {
        write(path("bad.fugue"), flow(node("b", "fugue/echo")));
        const Outcome o = fugue({"run", path("bad.fugue"), "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("missing_input"));
        QVERIFY(!QDir(runsRoot()).exists() || QDir(runsRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        QVERIFY(queued().isEmpty());
    }

    void setOverridesALiteralBeforeCompiling() {
        const Outcome o = fugue({"run", path("lit.fugue"), "--wait", "--set", "b.text=changed"});
        QCOMPARE(o.exitCode, 0);
        QJsonObject done;
        for (const QJsonObject &event : o.lines())
            if (event.value("event").toString() == "node.done")
                done = event;
        QCOMPARE(done.value("outputs").toObject().value("text").toString(), QString("changed"));
        // The overridden value is data, so a number stays a number for compile to check.
        const Outcome bad = fugue({"run", path("lit.fugue"), "--set", "nope.text=1", "--json"});
        QCOMPARE(bad.firstCode(), QString("usage"));
        const Outcome wrong = fugue({"run", path("lit.fugue"), "--set", "b.text=3", "--json"});
        QCOMPARE(wrong.exitCode, 1); // 3 is a number, not text
        QCOMPARE(wrong.firstCode(), QString("type_mismatch"));
    }

    // #714: a row of a repeating input is an input of its own name, so --set reaches it and the error names it.
    void setReachesARowOfARepeatingInput() {
        write(path("rows.fugue"),
              flow(node("load", "fugue/load-models") + ","
                   + node("apply", "fugue/apply-loras",
                          "{\"model\": {\"from\": \"load.model\"}, \"lora_1\": {\"resource\": \"fugue/lora\", \"name\": \"a.safetensors\"}}")));
        const Outcome o = fugue({"run", path("rows.fugue"), "--set", "apply.strength_1=9", "--json"}, fugueBinary());
        QCOMPARE(o.exitCode, 1);
        QStringList found;
        for (const QJsonValue error : o.json().value("errors").toArray())
            found << error.toObject().value("code").toString() + " " + error.toObject().value("input").toString();
        QVERIFY2(found.contains("value_out_of_range strength_1"), qPrintable(found.join(", ")));
    }

    void queueRunsOneAtATimeAndFirstGoesAheadOfWaitingRuns() {
        const QString a = start("hold.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(a), QString("running"), 45000);
        const QString b = start("hold.fugue");
        const QString c = start("hold.fugue", {"--first"});
        QVERIFY(!b.isEmpty() && !c.isEmpty());

        // The queue folder holds one entry per run, in the order they will go.
        const QStringList names = queued();
        QCOMPARE(names.size(), 3);
        QVERIFY(names.at(0).endsWith(a) && names.at(1).endsWith(c) && names.at(2).endsWith(b));
        QCOMPARE(statusOf(b), QString("queued"));

        const Outcome list = fugue({"runs", "list", "--json"});
        QMap<QString, int> positions;
        QMap<QString, QString> statuses;
        for (const QJsonValue &run : list.data().value("runs").toArray()) {
            positions.insert(run.toObject().value("id").toString(), run.toObject().value("position").toInt(-1));
            statuses.insert(run.toObject().value("id").toString(), run.toObject().value("status").toString());
        }
        QCOMPARE(positions.value(a), 0);
        QCOMPARE(positions.value(c), 1);
        QCOMPARE(positions.value(b), 2);
        QCOMPARE(statuses.value(b), QString("queued"));

        QVERIFY(QFile(gate()).open(QIODevice::WriteOnly));
        for (const QString &id : {a, b, c})
            QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("ok"), 60000);
        const auto started = [&](const QString &id) {
            return RunFolder::open(runsRoot(), id)->state().value("started").toString();
        };
        QVERIFY(started(a) < started(c));
        QVERIFY(started(c) < started(b));
        QTRY_VERIFY_WITH_TIMEOUT(queued().isEmpty(), 10000);
    }

    // #625: `fugue run --wait` behind another Fugue says so after about a second (stderr; with --json an event on
    // stdout), names the holder's pid, and goes on when the lock is let go.
    void runWaitSaysItWaitsForTheEngineLockAndGoesOnWhenItIsFree_data() {
        QTest::addColumn<QString>("lockFile");
        QTest::newRow("engine lock") << "state/fugue/engine.lock";
        QTest::newRow("gpu lock") << QString("runtime/fugue-gpu-%1.lock").arg(::getuid());
    }

    void runWaitSaysItWaitsForTheEngineLockAndGoesOnWhenItIsFree() {
        QFETCH(QString, lockFile);
        for (const bool json : {false, true}) {
            Held held(path(lockFile));
            QVERIFY(held.fd >= 0);
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.remove("QT_QPA_PLATFORM");
            env.insert("XDG_CACHE_HOME", path("cache"));
            env.insert("XDG_STATE_HOME", path("state"));
            env.insert("XDG_CONFIG_HOME", path("config"));
            env.insert("XDG_RUNTIME_DIR", path("runtime"));
            env.remove("FUGUE_BASE_XDG_RUNTIME_DIR"); // else the real session's GPU lock
            env.insert("HOME", path("home"));
            env.insert("FUGUE_NODE_MANIFESTS", path("manifests"));
            env.insert("FUGUE_TEST_GATE", gate());
            env.insert("FUGUE_TEST_WAIT_ANNOUNCE_MS", "100"); // the wait says so after 100 ms, not a second
            QProcess process;
            process.setProcessEnvironment(env);
            process.start(fugueFakeBinary(), QStringList{"run", path("flow.fugue"), "--wait"} + (json ? QStringList{"--json"} : QStringList{}));
            QVERIFY(process.waitForStarted());
            const QByteArray expected = json ? QByteArray("\"waiting\"") : QByteArray("Waiting for another Fugue run to finish");
            QByteArray seen;
            QTRY_VERIFY_WITH_TIMEOUT((seen += json ? process.readAllStandardOutput() : process.readAllStandardError(), seen.contains(expected)), 30000);
            QVERIFY2(seen.contains(QByteArray::number(qint64(::getpid()))), seen.constData()); // the holder is this process
            QCOMPARE(process.state(), QProcess::Running); // still waiting
            held.release();
            QVERIFY(process.waitForFinished(60000));
            QCOMPARE(process.exitCode(), 0);
            seen += json ? process.readAllStandardOutput() : process.readAllStandardError(); // what came after the release too
            // Said once, and a run that did not wait says nothing: the same run again, lock free.
            QCOMPARE(seen.count(json ? "\"waiting\"" : "Waiting for"), 1);
            const Outcome again = fugue({"run", path("flow.fugue"), "--wait"});
            QCOMPARE(again.exitCode, 0);
            QVERIFY(!again.err.contains("Waiting for"));
        }
    }

    // The holder is found on any file system (btrfs subvolumes and /proc/locks name different devices): a file under the
    // build folder, not the tmpfs the other tests use.
    void theHolderOfALockFileIsFoundOutsideTmpfs() {
        QTemporaryDir here((fugueBuildDir() + QStringLiteral("/holder-XXXXXX")));
        QVERIFY(here.isValid());
        const QString file = here.filePath("some.lock");
        QCOMPARE(Lock::holderPid(file), qint64(0));
        Held held(file);
        QVERIFY(held.fd >= 0);
        QCOMPARE(Lock::holderPid(file), qint64(::getpid()));
        QCOMPARE(Lock::holderPid(file, qint64(::getpid())), qint64(0)); // asked to leave this one out
    }

    // #636: the lock is held by a child that inherited the fd; the pid /proc/locks names (this process) has let go of the
    // file. Nobody is named, and a run that waits says so after about 5 s without a pid.
    void aWaitWithAnUnnamedHolderSaysSoWithoutAPid() {
        const QString file = path("state/fugue/engine.lock");
        Held held(file);
        QVERIFY(held.fd >= 0);
        const pid_t child = ::fork();
        QVERIFY(child >= 0);
        if (child == 0) {
            ::alarm(120);
            ::pause();
            ::_exit(0);
        }
        held.release(); // the child's copy keeps the lock
        QCOMPARE(Lock::holderPid(file), qint64(0));
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.insert("XDG_CACHE_HOME", path("cache"));
        env.insert("XDG_STATE_HOME", path("state"));
        env.insert("XDG_CONFIG_HOME", path("config"));
        env.insert("XDG_RUNTIME_DIR", path("runtime"));
        env.remove("FUGUE_BASE_XDG_RUNTIME_DIR");
        env.insert("HOME", path("home"));
        env.insert("FUGUE_NODE_MANIFESTS", path("manifests"));
        env.insert("FUGUE_TEST_GATE", gate());
        env.insert("FUGUE_TEST_WAIT_ANNOUNCE_MS", "100"); // with nobody to name it says so after 500 ms, not 5 s
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(fugueFakeBinary(), QStringList{"run", path("flow.fugue"), "--wait"});
        QVERIFY(process.waitForStarted());
        QByteArray seen;
        QTRY_VERIFY_WITH_TIMEOUT((seen += process.readAllStandardError(), seen.contains("Waiting for another Fugue run to finish")), 30000);
        QVERIFY2(!seen.contains("(pid"), seen.constData());
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
        QVERIFY(process.waitForFinished(60000));
    }

    void cancelStopsARunningRun() {
        const QString id = start("hold.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("running"), 45000);
        const Outcome o = fugue({"runs", "cancel", id, "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.data().value("status").toString(), QString("cancelling"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("cancelled"), 45000);
        QCOMPARE(fugue({"runs", "events", id, "--follow"}).exitCode, 1);
        QTRY_VERIFY_WITH_TIMEOUT(queued().isEmpty(), 10000);
        // Cancelling a run that has ended changes nothing.
        QCOMPARE(fugue({"runs", "cancel", id, "--json"}).data().value("cancelled").toBool(true), false);
    }

    void cancelRemovesAQueuedRunsEntry() {
        const QString a = start("hold.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(a), QString("running"), 45000);
        const QString b = start("hold.fugue");
        QCOMPARE(queued().size(), 2);
        // While a run waits, `fugue run` wrote its run.json once and nobody writes it again:
        // the worker's pid is in the queue entry, not patched into run.json.
        QVERIFY(!RunFolder::open(runsRoot(), b)->state().contains("pid"));
        QueueEntry entry;
        QVERIFY(Queue(queueDir()).find(b, &entry));
        QTRY_VERIFY_WITH_TIMEOUT(Queue(queueDir()).find(b, &entry) && isRunWorker(entry.pid, b), 10000);
        const Outcome o = fugue({"runs", "cancel", b, "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(statusOf(b), QString("cancelled"));
        QCOMPARE(queued().size(), 1);
        QVERIFY(queued().first().endsWith(a));
        QVERIFY(QFile(gate()).open(QIODevice::WriteOnly));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(a), QString("ok"), 60000);
        QCOMPARE(statusOf(b), QString("cancelled")); // its worker did not run it
    }

    // 9.8: `runs cancel` reads the queue, then acts. The worker may activate the entry in
    // between; the cancel must then reach the worker, not delete the entry of a live run.
    void aCancelThatSawTheRunWaitingStillStopsItOnceItHasStarted() {
        const QString id = start("hold.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("running"), 45000);
        const Queue queue(queueDir());
        QueueEntry seen;
        QVERIFY(queue.find(id, &seen));
        QVERIFY(seen.active);
        // The entry as it was just before the worker renamed it to the active class.
        seen.active = false;
        seen.file = "5" + seen.file.mid(1);

        const cli::Reply reply = cli::cancelRun(*RunFolder::open(runsRoot(), id), seen, context());
        QVERIFY(!reply.failed());
        QCOMPARE(reply.data.toObject().value("status").toString(), QString("cancelling"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("cancelled"), 45000);
        QTRY_VERIFY_WITH_TIMEOUT(queued().isEmpty(), 10000); // the worker removed its own entry
        // The worker ended the run, once: it skipped the node and wrote the one run.done.
        int done = 0;
        bool nodeEnded = false;
        for (const QJsonObject &event : RunFolder::open(runsRoot(), id)->events()) {
            done += event.value("event").toString() == "run.done";
            nodeEnded = nodeEnded || (event.value("node").toString() == "h"
                                      && event.value("event").toString() == "node.skipped");
        }
        QCOMPARE(done, 1);
        QVERIFY(nodeEnded);
    }

    // A window that closed (or crashed) mid-run is not asked to cancel through its folder: no
    // one would read the request. Its run is ended as its worker's would be.
    void cancellingADeadWindowsRunSaysTheWorkerIsGone() {
        const QString id = "20260101-000000-000-wind";
        auto folder = RunFolder::create(runsRoot(), id);
        QVERIFY(folder.ok());
        folder->writeState(QJsonObject{{"status", "running"}});
        write(queueDir() + "/0-00000000000001-" + id,
              QJsonDocument(QJsonObject{{"run", id}, {"pid", double(deadPid())}, {"owner", "window"},
                                        {"process_start", 1}})
                  .toJson());
        const Outcome o = fugue({"runs", "cancel", id, "--json"});
        QVERIFY(o.exitCode != 0);
        QVERIFY(o.data().value("status").toString() != QLatin1String("cancelling"));
        QCOMPARE(statusOf(id), QString("failed"));
        QVERIFY(!QFile::exists(RunFolder::open(runsRoot(), id)->path() + "/cancel"));
        QVERIFY(queued().isEmpty());
    }

    void anEntryWhoseProcessIsGoneIsDiscarded() {
        // A crashed worker left itself first in the queue, and its run unfinished.
        const QString dead = "20260101-000000-000-dead";
        fabricateRun(dead, "running", "0", deadPid());
        const Outcome o = fugue({"run", path("flow.fugue"), "--wait"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(statusOf(dead), QString("failed"));
        // It has an end, so the run folder can be collected 7 days later (10.5).
        QVERIFY(!RunFolder::open(runsRoot(), dead)->state().value("ended").toString().isEmpty());
        QVERIFY(queued().isEmpty());
    }

    // A worker that starts long after its run was queued (a machine asleep, or busy) is the run's worker all the same: it says so
    // before it ends the runs whose worker never came.
    void aWorkerThatStartsLateDoesNotEndItsOwnRun() {
        const QString id = newRunId();
        fabricateRun(id, "queued", "5", 0); // no pid yet
        QFile entry(queueDir() + "/5-00000000000001-" + id);
        QVERIFY(entry.open(QIODevice::ReadWrite));
        QVERIFY(entry.setFileTime(QDateTime::currentDateTime().addSecs(-120), QFileDevice::FileModificationTime));
        entry.close();
        fugue({"__worker", id});
        // It ends for what it is (there is no graph in the folder), not as gone.
        const auto folder = RunFolder::open(runsRoot(), id);
        const QJsonObject done = folder->events().isEmpty() ? QJsonObject() : folder->events().last();
        QCOMPARE(done.value("event").toString(), QStringLiteral("run.done"));
        const QByteArray errors = QJsonDocument(done.value("errors").toArray()).toJson();
        QVERIFY2(!errors.contains("worker is gone"), errors.constData());
    }

    // A process id proves nothing: the dead worker's may belong to someone else by now.
    void aWaitingEntryWhoseWorkersPidWasReusedDoesNotBlockTheQueue() {
        const QString dead = "20260101-000000-000-gone";
        fabricateRun(dead, "queued", "3", QCoreApplication::applicationPid()); // alive, but not that worker
        const Outcome o = fugue({"run", path("flow.fugue"), "--wait"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(statusOf(dead), QString("failed"));
        QTRY_VERIFY(queued().isEmpty()); // the worker drops its own entry just after run.done (a CI run caught it first)
    }

    void followingARunWhoseWorkerWasKilledEndsInsteadOfHanging() {
        const QString id = start("hold.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("running"), 45000);
        const qint64 worker = qint64(RunFolder::open(runsRoot(), id)->state().value("pid").toDouble());
        QVERIFY(worker > 0);
        QCOMPARE(::kill(pid_t(worker), SIGKILL), 0);

        const Outcome o = fugue({"runs", "events", id, "--follow"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.lines().last().value("event").toString(), QString("run.done"));
        QCOMPARE(o.lines().last().value("status").toString(), QString("failed"));
        QCOMPARE(statusOf(id), QString("failed"));
        QVERIFY(!RunFolder::open(runsRoot(), id)->state().value("ended").toString().isEmpty());
        QVERIFY(queued().isEmpty());
        QCOMPARE(fugue({"runs", "status", id, "--json"}).data().value("status").toString(), QString("failed"));
    }

    void cancelNeverSignalsAProcessThatIsNotTheRunsWorker() {
        // The active entry's pid now belongs to a bystander: `cat`, which runs until its
        // input closes.
        QProcess bystander;
        bystander.start("cat", QStringList());
        QVERIFY(bystander.waitForStarted());
        const QString id = "20260101-000000-000-reused";
        fabricateRun(id, "running", "0", bystander.processId());

        const Outcome o = fugue({"runs", "cancel", id, "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("internal"));
        QCOMPARE(statusOf(id), QString("failed"));
        QVERIFY(queued().isEmpty());

        // A signal sent by the cancel would be delivered before the end of input is read.
        bystander.closeWriteChannel();
        QVERIFY(bystander.waitForFinished());
        QCOMPARE(bystander.exitStatus(), QProcess::NormalExit);
        QCOMPARE(bystander.exitCode(), 0);
    }

    // 4.8: "A compiled graph can be run directly."
    void aCompiledGraphRunsDirectly() {
        const Outcome compiled = fugue({"compile", path("flow.fugue"), "--json"});
        QCOMPARE(compiled.exitCode, 0);
        write(path("compiled.json"), QJsonDocument(compiled.data()).toJson());
        const Outcome o = fugue({"run", path("compiled.json"), "--wait"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.lines().last().value("status").toString(), QString("ok"));
        QJsonObject done;
        for (const QJsonObject &event : o.lines())
            if (event.value("event").toString() == "node.done" && event.value("node").toString() == "b")
                done = event;
        QCOMPARE(done.value("outputs").toObject().value("text").toString(), QString("hello"));

        // What changes a compile cannot be applied to a graph that is already compiled.
        const Outcome set = fugue({"run", path("compiled.json"), "--set", "b.text=x", "--json"});
        QCOMPARE(set.exitCode, 1);
        QCOMPARE(set.firstCode(), QString("usage"));
        // A compiled graph that is not one is refused with what is wrong.
        write(path("bad-compiled.json"), "{\"fugue-compiled\": 1, \"nodes\": 3}");
        const Outcome bad = fugue({"run", path("bad-compiled.json"), "--json"});
        QCOMPARE(bad.exitCode, 1);
        QCOMPARE(bad.firstCode(), QString("invalid_document"));
        QTRY_VERIFY_WITH_TIMEOUT(queued().isEmpty(), 10000);
    }

    // 1.4: XDG variables are honored.
    void providersJsonIsReadFromXdgConfigHome() {
        write(path("config/fugue/providers.json"),
              "{\"providers\": [{\"name\": \"Elsewhere\", \"type\": \"omarchy\", \"enabled\": false}]}");
        write(path("pinned.fugue"), flow("\"a\": {\"type\": \"fugue/note\", \"version\": \"1.0.0\", \"provider\": \"Elsewhere\"},"
                                         + node("b", "fugue/echo", "{\"text\": {\"from\": \"a.text\"}}")));
        const Outcome o = fugue({"compile", path("pinned.fugue"), "--json"});
        QVERIFY2(o.exitCode == 0, o.out.constData()); // not unknown_provider: the pin names a configured instance
    }

    // A provider instance that cannot be made is said, not dropped in silence.
    void validateWarnsAboutAProviderInstanceThatCannotBeMade() {
        write(path("config/fugue/providers.json"), "{\"providers\": [{\"name\": \"Cloud\", \"type\": \"no-such-module\"}]}");
        const Outcome o = fugue({"validate", path("flow.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonArray warnings = o.json().value("warnings").toArray();
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(warnings.at(0).toObject().value("code").toString(), QString("unknown_provider"));
        QCOMPARE(warnings.at(0).toObject().value("severity").toString(), QString("warning"));
    }

    // The worker reads providers.json when its turn comes, which may be long after
    // `fugue run` compiled; a file broken in between fails the run with the reason.
    void aWorkerThatCannotReadProvidersJsonFailsTheRunWithTheReason() {
        const QString a = start("hold.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(a), QString("running"), 45000);
        const QString b = start("flow.fugue");
        QVERIFY(!b.isEmpty());
        write(path("config/fugue/providers.json"), "{ this is not JSON");
        QVERIFY(QFile(gate()).open(QIODevice::WriteOnly));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(a), QString("ok"), 60000); // it had its providers already
        QTRY_VERIFY_WITH_TIMEOUT(statusOf(b) == "failed" || statusOf(b) == "ok", 60000);
        QCOMPARE(statusOf(b), QString("failed"));
        const QJsonObject done = RunFolder::open(runsRoot(), b)->events().last();
        QCOMPARE(done.value("event").toString(), QString("run.done"));
        QCOMPARE(done.value("errors").toArray().at(0).toObject().value("code").toString(), QString("invalid_json"));
    }

    // 8.2, #404: a run that would send data to a service off this machine is refused with consent_needed, before a worker is
    // started, unless the person allowed it earlier or `--allow-remote <instance>` says so for this run.
    void aRunToAnOffMachineServiceNeedsTheYes() {
        installToyModule("https://cloud.example.com/v1");

        const Outcome refused = fugue({"run", path("gen.fugue"), "--json"});
        QCOMPARE(refused.exitCode, 1);
        QCOMPARE(refused.firstCode(), QString("consent_needed"));
        QVERIFY(refused.json().value("errors").toArray().at(0).toObject().value("message").toString().contains("Cloud (cloud.example.com)"));
        QVERIFY(queued().isEmpty()); // no run was made

        const Outcome unknown = fugue({"run", path("gen.fugue"), "--allow-remote", "Nowhere", "--json"});
        QCOMPARE(unknown.firstCode(), QString("unknown_provider"));

        const Outcome allowed = fugue({"run", path("gen.fugue"), "--allow-remote", "Cloud", "--json"});
        QCOMPARE(allowed.exitCode, 0);
        QVERIFY(!allowed.data().value("run").toString().isEmpty());

        // An answer the window kept (remote-consent.json beside trust.json) allows it as well, until the instance changes.
        QVERIFY(QFile::exists(path("state/fugue")) || QDir().mkpath(path("state/fugue")));
        write(path("state/fugue/remote-consent.json"), "{\"instances\": {\"Cloud\": \"io.example.toy|https://cloud.example.com/v1\"}}");
        QCOMPARE(fugue({"run", path("gen.fugue"), "--json"}).exitCode, 0);
        write(path("config/fugue/providers.json"),
              "{\"providers\": [{\"name\": \"Cloud\", \"type\": \"io.example.toy\", \"address\": \"https://other.example.com/v1\"}]}");
        QCOMPARE(fugue({"run", path("gen.fugue"), "--json"}).firstCode(), QString("consent_needed"));
    }

    // #403, spec 8.12: `run --json` says what the run will cost, and the run records what it did cost: in run.json, run.done and `runs result`.
    // The toy provider module is priced $0.02 an image; nothing here reaches a network.
    void aRunSaysWhatItWillCostAndThenRecordsWhatItCost() {
        installToyModule("https://cloud.example.com/v1");
        write(path("paid.fugue"),
              "{\"fugue\": 1, \"graph\": {\"nodes\": {\"g\": {\"type\": \"fugue/generate-image\", \"version\": \"1.1.0\", \"inputs\": {\"prompt\": \"a dot\", \"width\": 64, \"height\": 64,"
              " \"model\": {\"resource\": \"fugue/image-model\", \"name\": \"toy\"}}}, \"out\": {\"type\": \"fugue/preview\", \"version\": \"1.0.0\", \"inputs\": {\"value\": {\"from\": \"g.image\"}}}}}}");

        const Outcome started = fugue({"run", path("paid.fugue"), "--allow-remote", "Cloud", "--json"}, fugueBinary());
        QVERIFY2(started.exitCode == 0, started.out.constData());
        const QString id = started.data().value("run").toString();
        QVERIFY(!id.isEmpty());
        const QJsonObject before = started.data().value("cost").toObject(); // beside the run id: the figure before the run
        QCOMPARE(before.value("usd").toDouble(), 0.02);
        QVERIFY(!before.value("at_least").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("ok"), 90000);

        const QJsonObject recorded = RunFolder::open(runsRoot(), id)->state().value("cost").toObject();
        QCOMPARE(recorded.value("usd").toDouble(), before.value("usd").toDouble()); // nothing changed in between: the same figure
        QVERIFY(recorded.value("estimated").toBool());
        const QJsonObject result = fugue({"runs", "result", id, "--json"}, fugueBinary()).data();
        QCOMPARE(result.value("cost").toObject(), recorded);
        QCOMPARE(result.value("node_cost").toObject().value("g").toObject(), recorded);
        const QJsonObject status = fugue({"runs", "status", id, "--json"}, fugueBinary()).data();
        QCOMPARE(status.value("nodes").toObject().value("g").toObject().value("cost").toObject(), recorded);
        QCOMPARE(status.value("cost").toObject(), recorded);
        // The same run again is served from the cache: nothing to pay, nothing recorded.
        const QString again = fugue({"run", path("paid.fugue"), "--allow-remote", "Cloud", "--json"}, fugueBinary()).data().value("run").toString();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(again), QString("ok"), 90000);
        QVERIFY(!RunFolder::open(runsRoot(), again)->state().contains("cost"));
        QVERIFY(!fugue({"runs", "result", again, "--json"}, fugueBinary()).data().contains("cost"));
    }

    // #403 part 3: a priced module that runs on this computer (no address) has no consent to ask, and was never estimated before the run: the check is
    // made for the figure alone, so `run --json` says what it will cost. Its figure is the recorded one's.
    void aPricedModuleOnThisComputerIsEstimatedToo() {
        installToyModule(QString());
        write(path("paid.fugue"),
              "{\"fugue\": 1, \"graph\": {\"nodes\": {\"g\": {\"type\": \"fugue/generate-image\", \"version\": \"1.1.0\", \"inputs\": {\"prompt\": \"a dot\", \"width\": 64, \"height\": 64,"
              " \"model\": {\"resource\": \"fugue/image-model\", \"name\": \"toy\"}}}, \"out\": {\"type\": \"fugue/preview\", \"version\": \"1.0.0\", \"inputs\": {\"value\": {\"from\": \"g.image\"}}}}}}");
        const Outcome started = fugue({"run", path("paid.fugue"), "--json"}, fugueBinary()); // no --allow-remote: nothing leaves this computer
        QVERIFY2(started.exitCode == 0, started.out.constData());
        const QJsonObject before = started.data().value("cost").toObject();
        QVERIFY2(started.data().contains("cost"), started.out.constData());
        QCOMPARE(before.value("usd").toDouble(), 0.02);
        QCOMPARE(before.value("kind").toString(), QString("exact"));
        QCOMPARE(before.value("amount").toString(), QString("$0.02"));
        QCOMPARE(before.value("services").toArray().at(0).toObject().value("name").toString(), QString("Cloud"));
        const QString id = started.data().value("run").toString();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("ok"), 90000);
        QCOMPARE(RunFolder::open(runsRoot(), id)->state().value("cost").toObject().value("usd").toDouble(), before.value("usd").toDouble());
    }

    // The check made only for the figure asks only the instances that may bill and are on: an ssh host on the local network is never opened for it
    // (a session starts a second helper on its GPU). The ssh here is a stand-in that logs whoever starts a session and refuses it: the run's own worker
    // may ask the host (a run does), the `fugue run` that works the figure out never does.
    void theFigureNeverOpensASessionOnAnotherComputer() {
        installToyModule(QString());
        write(path("config/fugue/providers.json"),
              "{\"providers\": [{\"name\": \"Cloud\", \"type\": \"io.example.toy\"}, {\"name\": \"spark\", \"type\": \"ssh\", \"address\": \"ssh://spark\"}]}");
        write(path("fake-ssh.sh"),
              "#!/bin/sh\n"
              "if [ \"$1\" = \"-G\" ]; then printf 'user nobody\\nhostname 192.168.1.20\\n'; exit 0; fi\n"
              "tr '\\0' ' ' < /proc/$PPID/cmdline >> \"$FAKE_SSH_LOG\"; echo >> \"$FAKE_SSH_LOG\"\n"
              "echo 'ssh: no route to host' >&2; exit 255\n");
        QFile(path("fake-ssh.sh")).setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        write(path("paid.fugue"),
              "{\"fugue\": 1, \"graph\": {\"nodes\": {\"g\": {\"type\": \"fugue/generate-image\", \"version\": \"1.1.0\", \"inputs\": {\"prompt\": \"a dot\", \"width\": 64, \"height\": 64,"
              " \"model\": {\"resource\": \"fugue/image-model\", \"name\": \"toy\"}}}, \"out\": {\"type\": \"fugue/preview\", \"version\": \"1.0.0\", \"inputs\": {\"value\": {\"from\": \"g.image\"}}}}}}");
        qputenv("FUGUE_SSH", path("fake-ssh.sh").toUtf8());
        qputenv("FAKE_SSH_LOG", path("ssh-sessions.log").toUtf8());
        const auto restore = qScopeGuard([] {
            qunsetenv("FUGUE_SSH");
            qunsetenv("FAKE_SSH_LOG");
        });
        const Outcome started = fugue({"run", path("paid.fugue"), "--json"}, fugueBinary());
        QVERIFY2(started.exitCode == 0, started.out.constData());
        QCOMPARE(started.data().value("cost").toObject().value("usd").toDouble(), 0.02); // the figure is still made
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(started.data().value("run").toString()), QString("ok"), 90000);
        workerHasEnded();
        QFile log(path("ssh-sessions.log"));
        const QList<QByteArray> callers = log.open(QIODevice::ReadOnly) ? log.readAll().split('\n') : QList<QByteArray>();
        for (const QByteArray &caller : callers)
            QVERIFY2(caller.isEmpty() || caller.contains("__worker"), ("a session was opened by " + caller).constData());
    }

    void validateWarnsWhenNoProviderCanServeANode() {
        write(path("config/fugue/providers.json"), "{\"providers\": [{\"name\": \"off\", \"type\": \"omarchy\", \"enabled\": false}]}");
        const Outcome o = fugue({"validate", path("gen.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0); // a warning, not an error (8.5)
        const QJsonArray warnings = o.json().value("warnings").toArray();
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(warnings.at(0).toObject().value("code").toString(), QString("capability_unavailable"));
        QCOMPARE(warnings.at(0).toObject().value("severity").toString(), QString("warning"));
        QCOMPARE(warnings.at(0).toObject().value("node").toString(), QString("g"));
    }

    void withoutProvidersJsonValidateAsksThePairedHosts() {
        // The spec 8.2 default, from the Omarchy state in $HOME: this machine (text models
        // only), lab (offline) and studio, whose servers refuse here (port 1). The warning
        // names what each of them lacks.
        test::writeOmarchyState(path("home"), "http://127.0.0.1:1");
        const Outcome o = fugue({"validate", path("gen.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonArray warnings = o.json().value("warnings").toArray();
        QCOMPARE(warnings.size(), 1);
        const QJsonObject warning = warnings.at(0).toObject();
        QCOMPARE(warning.value("code").toString(), QString("capability_unavailable"));
        QVERIFY2(warning.value("message").toString().contains("lab is offline."), qPrintable(warning.value("message").toString()));
        QVERIFY(warning.value("message").toString().contains("flux2-klein-4b-sdcpp-cuda is not answering"));
        QVERIFY(warning.value("hint").toString().contains("Turn on lab"));
    }

    void aWindowRunRegistersTheSameDefaultInstances() {
        // RunService's default (run_service.h) is cli::registerProviders, as for a worker.
        test::PairedHome home;
        Registry registry;
        const Errors problems = cli::registerProviders(registry);
        QVERIFY(!hasErrors(problems));
        QStringList names;
        for (const ProviderEntry &entry : registry.providers()) {
            names << entry.instance.name;
            QVERIFY(entry.provider);
        }
        QCOMPARE(names, (QStringList{"This machine", "lab", "studio"}));
    }

    void aSecondRegistrationKeepsAnUnchangedInstancesProvider() {
        // The window registers at each run's turn; a new provider would end the helper the old
        // one started, and the models it holds (#382).
        test::PairedHome home;
        Registry registry;
        QVERIFY(!hasErrors(cli::registerProviders(registry)));
        QList<std::shared_ptr<Provider>> first;
        for (const ProviderEntry &entry : registry.providers())
            first << entry.provider;
        QVERIFY(!hasErrors(cli::registerProviders(registry)));
        for (int i = 0; i < registry.providers().size(); ++i)
            QCOMPARE(registry.providers().at(i).provider.get(), first.at(i).get());
        // A changed instance gets a new provider.
        QDir().mkpath(home.dir.filePath("config/fugue")); // PairedHome's XDG_CONFIG_HOME
        QFile file(home.dir.filePath("config/fugue/providers.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"providers": [{"name": "This machine", "type": "omarchy", "timeout_s": 7}]})");
        file.close();
        QVERIFY(!hasErrors(cli::registerProviders(registry)));
        QCOMPARE(registry.providers().size(), 1);
        QVERIFY(registry.providers().at(0).provider);
        QVERIFY(registry.providers().at(0).provider.get() != first.at(0).get());
    }

    void aWorkerCollectsGarbageAtMostOncePerHour() {
        const auto oldRun = [&](const QString &id) {
            auto folder = RunFolder::create(runsRoot(), id);
            QVERIFY(folder.ok());
            folder->writeState(QJsonObject{{"status", "ok"}, {"ended", "2026-01-01T00:00:00.000"}});
        };
        // The newest runs_kept ended runs stay whatever their age (10.6): none, so age decides.
        QDir().mkpath(path("config/fugue"));
        QFile settings(path("config/fugue/settings.json"));
        QVERIFY(settings.open(QIODevice::WriteOnly));
        settings.write(R"({"runs_kept": 0})");
        settings.close();
        oldRun("20260101-000000-000-old1");
        QCOMPARE(fugue({"run", path("flow.fugue"), "--wait"}).exitCode, 0);
        QVERIFY(!QDir(runsRoot() + "/20260101-000000-000-old1").exists());
        QVERIFY(QFile::exists(path("state/fugue/gc.stamp")));
        oldRun("20260101-000000-000-old2");
        QCOMPARE(fugue({"run", path("flow.fugue"), "--wait"}).exitCode, 0);
        QVERIFY(QDir(runsRoot() + "/20260101-000000-000-old2").exists()); // too soon to collect again
    }

    // 10.5: the result limit applies when the last run ends. A worker that ends while another run holds the store (a run on another
    // lane) leaves the eviction to that one, and, being far over the limit, says so in `evict.due`. The same holder keeps the
    // collection of garbage of its start out (it needs the store alone).
    void aWorkerEvictsAtItsEndOnlyWhenNoOtherRunHoldsTheStore() {
        write(path("config/fugue/settings.json"), R"({"cache_results_gb": 0.000000001})"); // 1 byte
        seedResult();
        const QString results = path("cache/fugue/results");
        const QString due = path("cache/fugue/evict.due");
        RwLock other(RwLock::storePathFor(results));
        QVERIFY(other.tryShared());
        QCOMPARE(fugue({"run", path("flow.fugue"), "--wait"}).exitCode, 0);
        workerHasEnded(); // `run --wait` returns at run.done: the worker evicts (or does not) after it
        QVERIFY(ResultCache(results).contains(sha256(QByteArray(64, 's'))));
        QVERIFY(QFile::exists(due));
        QVERIFY(!QFile::exists(path("state/fugue/gc.stamp"))); // refused for the same reason: tried again at the next run
        other.release();

        write(path("state/fugue/gc.stamp"), "2026-12-01T00:00:00Z"); // too soon to collect: only the run's own end can evict
        QCOMPARE(fugue({"run", path("flow.fugue"), "--wait"}).exitCode, 0);
        workerHasEnded();
        QVERIFY(!ResultCache(results).contains(sha256(QByteArray(64, 's'))));
        QVERIFY(!QFile::exists(due));
    }

    // A clear (or a cleaning) holds the store alone: a run that has its turn waits, holding nothing of the engine, and starts when it ends.
    void aRunWaitsForAClearGoingOnAndThenStarts() {
        Held clearing(path("cache/fugue/store.lock"));
        QVERIFY(clearing.fd >= 0);
        const QString id = start("flow.fugue");
        QVERIFY(!id.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(Queue(queueDir()).find(id) && Queue(queueDir()).entries().first().pid > 0, 30000); // its worker is there
        QTest::qWait(400); // a few of its tries
        QCOMPARE(statusOf(id), QString("queued"));
        QVERIFY(!Queue(queueDir()).entries().first().active);
        // The engine lock is held only for a moment between its tries (the next worker, or a clear, is not kept out for good).
        QTRY_VERIFY_WITH_TIMEOUT(Lock(path("state/fugue/engine.lock")).tryAcquire(), 5000);

        clearing.release();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(id), QString("ok"), 30000);
    }
};

QTEST_GUILESS_MAIN(TestCliRun)
#include "test_cli_run.moc"
