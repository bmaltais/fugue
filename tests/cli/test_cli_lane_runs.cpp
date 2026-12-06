// Runs in lanes, with real processes (spec 9.2, 9.8, #849): a run whose nodes all run on one paired helper is queued in that helper's lane,
// so it starts and ends while a local run goes, runs of one lane keep their order, a killed worker's run is ended once by whoever looks
// while the other lane's run goes on, and a graph that is not wholly on one host stays in the local queue.
//
// Seam: the `fugue` command line as subprocesses (fugue_with_fakes: the real CLI, queue, locks, worker and RemoteHelperProvider, with fake
// node kernels) against a fake paired helper served by this test on a private address of this computer, whose job it holds until a gate
// file exists. The local run is the `hold` node, held by the other gate. Nothing sleeps for a fixed time but where a state must stay.

#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include <functional>
#include <memory>

#include <csignal>
#include <unistd.h>

#include "../engine/fake_http.h"
#include "../test_paths.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/host_models.h"
#include "engine/providers.h"
#include "engine/queue.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"
#include "engine/run_lane.h"
#include "engine/rw_lock.h"

using namespace fugue;

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QList<QJsonObject> lines() const {
        QList<QJsonObject> list;
        for (const QByteArray &line : out.trimmed().split('\n'))
            list.append(QJsonDocument::fromJson(line).object());
        return list;
    }
};

QJsonObject manifest(const QString &id, bool sink, const QJsonObject &needs = {}, bool textInput = false) {
    QJsonObject made{{"manifest", 1}, {"id", id}, {"version", "1.0.0"}, {"name", id}, {"runtime", QJsonObject{{"kind", "builtin"}}},
                     {"inputs", textInput ? QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}, {"optional", true}}} : QJsonArray()}, {"outputs", QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}}}, {"sink", sink}};
    if (!needs.isEmpty())
        made.insert("needs", needs);
    return made;
}

QByteArray node(const QString &id, const QString &type, const QString &pin = {}) {
    return "\"" + id.toUtf8() + "\": {\"type\": \"" + type.toUtf8() + "\", \"version\": \"1.0.0\", " + (pin.isEmpty() ? QByteArray() : "\"provider\": \"" + pin.toUtf8() + "\", ") + "\"inputs\": {}}";
}
QByteArray flow(const QList<QByteArray> &nodes) {
    QByteArray joined;
    for (const QByteArray &each : nodes)
        joined += (joined.isEmpty() ? "" : ", ") + each;
    return "{\"fugue\": 1, \"graph\": {\"nodes\": {" + joined + "}}}";
}

// A paired helper (`fugue-helper --serve-http`) as far as a stage node needs one: it describes itself as serving latent.sample, takes a job
// and holds it until `gate` exists, then answers done. Served on a private address of this computer, which the fake `fugue` takes for
// another machine (FUGUE_TEST_FAKE_HOSTS_ARE_OTHER_MACHINES), so the code that runs here is the code that runs against a real one.
struct FakeHost {
    static constexpr const char *key = "lane-test-key";
    fugue::test::FakeHttpServer server;
    QString gate;           // jobs end when this file exists
    QStringList nodes;      // the `text` input of the node of each job it was given, in order
    QSet<QString> cancelled; // the jobs it was told to cancel

    static QJsonObject read(const fugue::test::HttpRequest &request) { return QJsonDocument::fromJson(request.body).object(); }
    static QByteArray text(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

    void keyed(const QByteArray &op, std::function<QByteArray(const QJsonObject &)> answer) {
        server.on("POST", "/fugue/v1/" + op, [answer](const fugue::test::HttpRequest &request) {
            if (request.headers.value("authorization") != QByteArray("Bearer ") + key)
                return fugue::test::HttpResponse{401, R"({"error":{"code":"unauthorized","message":"no"}})"};
            return fugue::test::HttpResponse{200, answer(read(request))};
        });
    }

    explicit FakeHost(const QHostAddress &address) {
        listening = server.listenOn(address);
        keyed("describe", [](const QJsonObject &) {
            return text({{"protocol", 1}, {"engine", "fake"}, {"host", "lane-host"}, {"shares_filesystem", false},
                         {"capabilities", QJsonArray{"latent.sample"}}, {"operations", QJsonArray{"models", "upload", "blob"}}});
        });
        keyed("submit", [this](const QJsonObject &body) {
            nodes.append(body.value("params").toObject().value("text").toString());
            return text({{"job", QString::number(nodes.size())}});
        });
        keyed("status", [this](const QJsonObject &body) {
            const QString job = body.value("job").toString();
            if (cancelled.contains(job))
                return text({{"state", "cancelled"}});
            return QFile::exists(gate) ? text({{"state", "done"}, {"progress", 1}}) : text({{"state", "running"}, {"progress", 0.5}});
        });
        keyed("result", [](const QJsonObject &) { return text({{"outputs", QJsonObject()}, {"used", QJsonObject()}}); });
        keyed("cancel", [this](const QJsonObject &body) {
            cancelled.insert(body.value("job").toString());
            return text({{"state", "cancelled"}});
        });
    }
    QString address() const { return QStringLiteral("http://%1:%2").arg(host, QString::number(server.port())); }
    bool listening = false;
    QString host;
};

// The first private address of this computer that is not the loopback, for the fake host: none (a machine with no network) skips the tests.
QHostAddress privateAddress() {
    for (const QHostAddress &address : QNetworkInterface::allAddresses())
        if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback() && address.isPrivateUse())
            return address;
    return {};
}


} // namespace

class TestCliLaneRuns : public QObject {
    Q_OBJECT

    QTemporaryDir *m_dir = nullptr;
    std::unique_ptr<FakeHost> m_host;
    QHostAddress m_address;
    QList<QProcess *> m_followers;

    QString path(const QString &name) const { return m_dir->filePath(name); }
    QString runsRoot() const { return path("cache/fugue/runs"); }
    QString queueDir() const { return path("state/fugue/queue"); }
    QString lockPath() const { return path("state/fugue/engine.lock"); }
    QString localGate() const { return path("local-gate"); }   // the `hold` node of a local run waits for it
    QString hostGate() const { return path("host-gate"); }     // the fake host's jobs wait for it

    void write(const QString &file, const QByteArray &bytes) const {
        QDir().mkpath(QFileInfo(file).path());
        QFile handle(file);
        QVERIFY2(handle.open(QIODevice::WriteOnly), qPrintable(file));
        handle.write(bytes);
    }

    QProcessEnvironment environment() const {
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
        env.insert("FUGUE_TEST_GATE", localGate());
        env.insert("FUGUE_TEST_FAKE_HOSTS_ARE_OTHER_MACHINES", "1");
        env.insert("FUGUE_TEST_HOST_POLL_MS", "50");
        env.insert("FUGUE_TEST_WAIT_ANNOUNCE_MS", "100");
        env.insert("FUGUE_SSH", QFINDTESTDATA("../engine/fake_ssh.sh")); // the ssh provider's program: it logs each start in $FAKE_SSH_DIR
        env.insert("FAKE_SSH_DIR", path("ssh"));
        return env;
    }

    // Runs `fugue` to its end, with this process's event loop going: the fake host is served from it.
    Outcome fugue(const QStringList &args) const {
        QProcess process;
        process.setProcessEnvironment(environment());
        process.start(fugueFakeBinary(), args);
        Outcome outcome;
        QElapsedTimer timer;
        timer.start();
        while (process.state() != QProcess::NotRunning && timer.elapsed() < 120000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished();
            qWarning("fugue timed out: %s", qPrintable(args.join(' ')));
            return outcome;
        }
        outcome.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        outcome.out = process.readAllStandardOutput();
        return outcome;
    }

    // A `fugue` that goes on (a follower, a `run --wait`): its output so far is read as it comes.
    QProcess *spawn(const QStringList &args) {
        auto *process = new QProcess(this);
        process->setProcessEnvironment(environment());
        process->start(fugueFakeBinary(), args);
        m_followers.append(process);
        return process;
    }

    struct Started {
        QString id;
        QString lane;
    };
    Started start(const QString &file, const QStringList &more = {}) const {
        const Outcome o = fugue(QStringList{"run", path(file), "--json"} + more);
        if (o.exitCode != 0)
            qWarning("run failed: %s", o.out.constData());
        return {o.data().value("run").toString(), o.data().value("lane").toString()};
    }

    QJsonObject stateOf(const QString &id) const {
        const auto folder = RunFolder::open(runsRoot(), id);
        return folder.ok() ? folder->state() : QJsonObject();
    }
    QString statusOf(const QString &id) const { return stateOf(id).value("status").toString(); }
    qint64 workerOf(const QString &id) const { return qint64(stateOf(id).value("pid").toDouble()); }
    QList<QJsonObject> eventsOf(const QString &id) const {
        const auto folder = RunFolder::open(runsRoot(), id);
        return folder.ok() ? folder->events() : QList<QJsonObject>();
    }
    int endsOf(const QString &id) const {
        int count = 0;
        for (const QJsonObject &event : eventsOf(id))
            count += event.value("event").toString() == "run.done";
        return count;
    }

    // The instance `name` is the fake host.
    void useHost(const QString &name) {
        write(path("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", name}, {"type", "fugue-helper"}, {"address", m_host->address()}, {"key", FakeHost::key}}}}}).toJson());
    }

    // How many sessions the fake ssh was started for (a start with a -L; the `-G` that asks where a host is is no session).
    int sshSessions() const {
        int count = 0;
        for (const QString &name : QDir(path("ssh")).entryList({"ssh.*.log"}, QDir::Files))
            count += contents(path("ssh/" + name)).contains("arg:-L\n");
        return count;
    }
    static QByteArray contents(const QString &file) {
        QFile handle(file);
        return handle.open(QIODevice::ReadOnly) ? handle.readAll() : QByteArray();
    }

    void holdLocal() { write(localGate(), {}); QFile::remove(localGate()); }
    void openLocalGate() { write(localGate(), {}); }
    void openHostGate() { write(hostGate(), {}); }

    // Every worker of this test is gone (their folders are about to be).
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

private slots:
    void init() {
        m_address = privateAddress();
        if (m_address.isNull())
            QSKIP("this computer has no private network address to serve a fake host on");
        m_dir = new QTemporaryDir;
        QVERIFY(m_dir->isValid());
        m_host = std::make_unique<FakeHost>(m_address);
        QVERIFY(m_host->listening);
        m_host->gate = hostGate();
        m_host->host = m_address.toString();
        write(path("manifests/hold/node.json"), QJsonDocument(manifest("fugue/hold", true)).toJson());
        write(path("manifests/stage/node.json"), QJsonDocument(manifest("fugue/stage", true, {}, true)).toJson());
        write(path("manifests/gpu-note/node.json"), QJsonDocument(manifest("fugue/gpu-note", true, QJsonObject{{"gpu", QJsonObject{{"api", "any"}}}})).toJson());
        write(path("hold.fugue"), flow({node("h", "fugue/hold")}));
        write(path("stage.fugue"), flow({node("s", "fugue/stage", "gx10")}));
        write(path("auto.fugue"), flow({node("s", "fugue/stage")}));
        write(path("gpu.fugue"), flow({node("s", "fugue/stage", "gx10"), node("g", "fugue/gpu-note")}));
        useHost("gx10");
    }

    void cleanup() {
        if (!m_dir)
            return;
        for (QProcess *process : std::as_const(m_followers)) {
            process->kill();
            process->waitForFinished();
            delete process;
        }
        m_followers.clear();
        openLocalGate();
        openHostGate();
        QTRY_VERIFY_WITH_TIMEOUT(!anyWorkerOf(runsRoot()), 60000);
        m_host.reset();
        delete m_dir;
        m_dir = nullptr;
    }

    // A lane's run starts and ends while a local run is held: they use different machines, so neither waits for the other.
    void aLaneRunStartsAndEndsWhileALocalRunIsHeld() {
        const Started local = start("hold.fugue");
        QCOMPARE(local.lane, QString("local"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("running"), 45000);
        openHostGate();
        const Started lane = start("stage.fugue");
        QCOMPARE(lane.lane, QString("gx10"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("ok"), 45000);
        QCOMPARE(statusOf(local.id), QString("running")); // the local run did not end for it, nor wait
        QCOMPARE(m_host->nodes.size(), 1);
        QVERIFY(findRun(queueDir(), lockPath(), local.id));
        openLocalGate();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("ok"), 45000);
    }

    // Runs of one lane keep their order, and `--first` is within the lane: it goes ahead of the waiting runs there, behind the one going.
    void twoRunsOfOneLaneKeepTheirOrderAndFirstIsWithinTheLane() {
        const Started a = start("stage.fugue", {"--set", "s.text=a"}); // each run has its own text, so none is a cache hit of another
        QTRY_COMPARE_WITH_TIMEOUT(m_host->nodes.size(), 1, 45000); // its job is on the host, held
        const Started b = start("stage.fugue", {"--set", "s.text=b"});
        const Started c = start("stage.fugue", {"--set", "s.text=c", "--first"});
        const RunLane lane = instanceLane("gx10", queueDir(), lockPath());
        QCOMPARE(b.lane + c.lane, QString("gx10gx10"));
        const auto order = [&] {
            QStringList ids;
            for (const QueueEntry &entry : lane.queue().entries())
                ids << entry.run;
            return ids;
        };
        QTRY_COMPARE_WITH_TIMEOUT(order(), (QStringList{a.id, c.id, b.id}), 20000);
        QTest::qWait(300); // a few polls of the waiting workers
        QCOMPARE(statusOf(b.id), QString("queued"));
        QCOMPARE(statusOf(c.id), QString("queued"));
        QCOMPARE(m_host->nodes.size(), 1);
        QVERIFY(Queue(queueDir()).entries().isEmpty()); // nothing of it is in the local queue
        openHostGate();
        for (const Started &run : {a, c, b})
            QTRY_COMPARE_WITH_TIMEOUT(statusOf(run.id), QString("ok"), 45000);
        const QString first = stateOf(a.id).value("started").toString(), second = stateOf(c.id).value("started").toString(), third = stateOf(b.id).value("started").toString();
        QVERIFY2(first <= second && second <= third, qPrintable(first + " " + second + " " + third));
        QCOMPARE(m_host->nodes, (QStringList{"a", "c", "b"})); // the host was given the jobs in the lane's order
    }

    // A lane's worker that was killed leaves a run that whoever looks ends, once, while the local run goes on; and the reverse.
    void aKilledLaneWorkersRunIsEndedOnceWhileTheLocalRunGoesOnAndTheReverse() {
        const Started local = start("hold.fugue");
        const Started lane = start("stage.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("running"), 45000);
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("running"), 45000);
        QCOMPARE(::kill(pid_t(workerOf(lane.id)), SIGKILL), 0);

        const Outcome followed = fugue({"runs", "events", lane.id, "--follow"});
        QCOMPARE(followed.exitCode, 1);
        QCOMPARE(followed.lines().last().value("status").toString(), QString("failed"));
        QCOMPARE(statusOf(lane.id), QString("failed"));
        QCOMPARE(endsOf(lane.id), 1);
        fugue({"runs", "list", "--json"}); // another reader: nothing more to end
        fugue({"runs", "status", lane.id, "--json"});
        QCOMPARE(endsOf(lane.id), 1);
        QVERIFY(!findRun(queueDir(), lockPath(), lane.id));
        QCOMPARE(statusOf(local.id), QString("running"));

        // The reverse: a lane's run goes, the local worker dies.
        const Started again = start("stage.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(again.id), QString("running"), 45000);
        QCOMPARE(::kill(pid_t(workerOf(local.id)), SIGKILL), 0);
        const Outcome list = fugue({"runs", "list", "--json"});
        QCOMPARE(list.exitCode, 0);
        QCOMPARE(statusOf(local.id), QString("failed"));
        QCOMPARE(endsOf(local.id), 1);
        QCOMPARE(statusOf(again.id), QString("running"));
        QVERIFY(findRun(queueDir(), lockPath(), again.id));
    }

    // Following, listing and cancelling a live lane run leave it alive, or cancel exactly it.
    void readingALiveLaneRunLeavesItAliveAndCancelCancelsExactlyIt() {
        const Started local = start("hold.fugue");
        const Started lane = start("stage.fugue");
        const Started next = start("stage.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("running"), 45000);
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("running"), 45000);
        QProcess *follower = spawn({"runs", "events", lane.id, "--follow"});
        for (const QStringList &args : {QStringList{"runs", "list", "--json"}, QStringList{"runs", "status", lane.id, "--json"}, QStringList{"runs", "events", lane.id}})
            QCOMPARE(fugue(args).exitCode, 0);
        QTest::qWait(1200); // the follower has looked for dead runs twice a second meanwhile
        QCOMPARE(follower->state(), QProcess::Running);
        QCOMPARE(statusOf(lane.id), QString("running"));
        QCOMPARE(endsOf(lane.id), 0);

        const Outcome cancel = fugue({"runs", "cancel", lane.id, "--json"});
        QCOMPARE(cancel.exitCode, 0);
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("cancelled"), 45000);
        QTRY_VERIFY_WITH_TIMEOUT(follower->state() == QProcess::NotRunning, 20000);
        QVERIFY(m_host->cancelled.size() >= 1); // the host was told to drop its job
        QCOMPARE(statusOf(local.id), QString("running")); // not the local run
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(next.id), QString("running"), 45000); // nor the lane's next, which has its turn now
    }

    // A clear during a run that holds no engine lock (a lane-only one) is refused, as during a local run; the run's end frees it.
    void aClearDuringALaneOnlyRunIsRefused() {
        const Started lane = start("stage.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("running"), 45000);
        QVERIFY(Lock(lockPath()).tryAcquire()); // no local run: the engine lock is free
        const Outcome refused = fugue({"cache", "clear", "--json"});
        QCOMPARE(refused.exitCode, 0);
        QCOMPARE(refused.data().value("kinds").toArray().at(0).toObject().value("skipped").toString(), QString("a run is going"));
        openHostGate();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("ok"), 45000);
        QTRY_VERIFY_WITH_TIMEOUT(!anyWorkerOf(runsRoot()), 30000);
        const Outcome cleared = fugue({"cache", "clear", "--json"});
        QVERIFY(cleared.data().value("kinds").toArray().at(0).toObject().value("skipped").toString().isEmpty());
    }

    // What is not wholly on one host stays in the local queue: an Automatic node, and a node that needs this computer's GPU.
    void aGraphThatIsNotWhollyOnOneHostIsLocal() {
        openHostGate();
        QCOMPARE(start("auto.fugue").lane, QString("local"));
        QCOMPARE(start("gpu.fugue").lane, QString("local"));
        QCOMPARE(start("stage.fugue").lane, QString("gx10")); // the control: pinned, nothing else
        QCOMPARE(start("hold.fugue").lane, QString("local"));
    }

    // An instance named `..` is a safe lane: its folder and lock are a hash's, its run goes and ends, and nothing is written outside.
    void anInstanceNamedLikeAFolderRunsInASafeLane() {
        useHost("..");
        write(path("stage.fugue"), flow({node("s", "fugue/stage", "..")}));
        openHostGate();
        const Started run = start("stage.fugue");
        QCOMPARE(run.lane, QString(".."));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(run.id), QString("ok"), 45000);
        const QStringList lanes = QDir(queueDir() + "/lanes").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(lanes.size(), 1);
        QVERIFY(QRegularExpression("^[0-9a-f]{24}$").match(lanes.first()).hasMatch());
        QVERIFY(QFile::exists(path("state/fugue/lane-" + lanes.first() + ".lock")));
        QVERIFY(!QFile::exists(path("state/fugue/lane.json")) && !QFile::exists(queueDir() + "/lane.json"));
        QCOMPARE(QDir(path("state/fugue")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1); // queue/ only
    }

    // A store far over its limit that a run left for later (evict.due) is evicted by the lane run that meets it, once and alone: it waits
    // while another run holds the store, goes after, and a local run is not held back by the marker.
    void aLaneRunWaitsForADueEvictionAndGoesAfterIt() {
        write(path("config/fugue/settings.json"), R"({"cache_results_gb": 0.000000001})"); // 1 byte
        const QByteArray bytes(64, 's');
        write(path("seed/latent.bin"), bytes);
        FileHashes hashes(path("seed-hashes.json"));
        ResultCache cache(path("cache/fugue/results"));
        QVERIFY(cache.store(sha256(bytes), "fugue/fake", {{"latent", QJsonObject{{"data", "fugue/latent"}, {"path", path("seed/latent.bin")}, {"hash", sha256(bytes)}}}},
                            path("seed"), UsedBy{"/w/seed.fugue", "s"}, hashes).ok());
        write(path("cache/fugue/evict.due"), "2026-12-01T00:00:00Z");
        openHostGate();
        RwLock other(RwLock::storePathFor(path("cache/fugue/results")));
        QVERIFY(other.tryShared()); // a run of another lane is going

        openLocalGate();
        QCOMPARE(fugue({"run", path("hold.fugue"), "--wait"}).exitCode, 0); // a local run goes on at once
        const Started lane = start("stage.fugue");
        QTest::qWait(700); // many tries of its worker
        QCOMPARE(statusOf(lane.id), QString("queued"));
        QCOMPARE(m_host->nodes.size(), 0);
        QVERIFY(QFile::exists(path("cache/fugue/evict.due")));
        QVERIFY(cache.contains(sha256(bytes)));

        other.release();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("ok"), 45000);
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(path("cache/fugue/evict.due")), 20000);
        QVERIFY(!cache.contains(sha256(bytes)));
    }

    // The store's lock cannot be had at all (a folder where its file belongs): nobody can hold it against anyone, so a marker that nobody
    // could settle must not hold a lane's run back (spec 10.6). It goes, and the run goes on.
    void aLaneRunDoesNotWaitForAMarkerOnAStoreThatCannotBeLocked() {
        QVERIFY(QDir().mkpath(path("cache/fugue/store.lock"))); // a folder: open() of it for writing fails
        write(path("cache/fugue/evict.due"), "2026-12-01T00:00:00Z");
        openHostGate();
        const Started lane = start("stage.fugue");
        QCOMPARE(lane.lane, QString("gx10"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(lane.id), QString("ok"), 45000);
        QVERIFY(!QFile::exists(path("cache/fugue/evict.due")));
    }

    // The providers are read again at the run's turn: a lane run that waited while its name became an address of this computer ends
    // before it runs (it would use this GPU with no engine lock), and nothing is sent to anyone.
    void aLaneRunWhoseInstanceBecameThisComputerWhileItWaitedEndsBeforeItRuns() {
        const Started first = start("stage.fugue", {"--set", "s.text=a"});
        QTRY_COMPARE_WITH_TIMEOUT(m_host->nodes.size(), 1, 45000); // its job is on the host, held
        const Started second = start("stage.fugue", {"--set", "s.text=b"});
        QCOMPARE(second.lane, QString("gx10"));
        QTRY_VERIFY_WITH_TIMEOUT(findRun(queueDir(), lockPath(), second.id).has_value(), 20000);
        write(path("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "gx10"}, {"type", "fugue-helper"},
                                                                              {"address", QString("http://127.0.0.1:%1").arg(m_host->server.port())}, {"key", FakeHost::key}}}}}).toJson());
        openHostGate();
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(first.id), QString("ok"), 45000);
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(second.id), QString("failed"), 45000);
        QStringList codes;
        for (const QJsonObject &event : eventsOf(second.id))
            for (const QJsonValue &error : event.value("errors").toArray())
                codes << error.toObject().value("code").toString();
        QVERIFY2(codes.contains("placed_elsewhere"), qPrintable(codes.join(',')));
        QCOMPARE(m_host->nodes.size(), 1); // only the first run's job was ever sent
    }

    // A lane's run never uses an ssh host, so it does not start a session on one to have the files it kept hashed: that would put a second
    // helper on a host nobody asked for. A local run does ask (the control: without it the test could not tell a session from none).
    void aLaneRunStartsNoSshSessionForTheKeptUnverifiedFiles() {
        const QJsonObject spark{{"name", "spark"}, {"type", "ssh"}, {"address", "ssh://spark"}};
        write(path("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "gx10"}, {"type", "fugue-helper"}, {"address", m_host->address()}, {"key", FakeHost::key}}, spark}}}).toJson());
        write(path("ssh/spark/home/.keep"), {});
        ProviderInstance instance;
        instance.name = "spark";
        instance.type = "ssh";
        instance.address = "ssh://spark";
        UnverifiedUse use;
        use.name = "model.safetensors";
        use.size = 1234;
        use.expects = "sha256:" + QString(64, 'a');
        HostModelCache(path("state/fugue/host_models")).addUnverified(instance, use);
        QVERIFY(!HostModelCache(path("state/fugue/host_models")).unverified(instance).isEmpty());

        const Started lane = start("stage.fugue");
        QCOMPARE(lane.lane, QString("gx10"));
        QTRY_COMPARE_WITH_TIMEOUT(m_host->nodes.size(), 1, 45000); // past the place where a local worker would have asked
        QTest::qWait(500);
        // Nothing of this run may go to an ssh host (its node is pinned to gx10), so neither `fugue run` nor the lane's worker starts a session.
        QCOMPARE(sshSessions(), 0);
        // The control, which shows that a session is told from none here: a local run with a node that is placed by itself (so its
        // scheduler asks every provider, the ssh host too) starts one.
        const Started local = start("auto.fugue");
        QCOMPARE(local.lane, QString("local"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("running"), 45000);
        QTRY_VERIFY_WITH_TIMEOUT(sshSessions() >= 1, 20000);
    }

    // The same for a RunPod pod that is ready: it is reached by an ssh session, so a lane's run never starts one either.
    void aLaneRunStartsNoSshSessionOnAReadyPod() {
        const QJsonObject pod{{"name", "pod"}, {"type", "runpod"}};
        write(path("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "gx10"}, {"type", "fugue-helper"}, {"address", m_host->address()}, {"key", FakeHost::key}}, pod}}}).toJson());
        write(path("state/fugue/runpod.json"),
              QJsonDocument(QJsonObject{{"pod", QJsonObject{{"state", "ready"}, {"pod_id", "pod123"}, {"transport", "ssh"}, {"ssh_host", "10.0.0.9"}, {"ssh_port", 2222},
                                                            {"ssh_user", "root"}, {"layout", "disk"}}}}).toJson());
        write(path("config/fugue/runpod-pods/pod123/id_ed25519"), "PRIVATE\n");
        write(path("ssh/root@10.0.0.9/home/.keep"), {});
        ProviderInstance instance;
        instance.name = "pod";
        instance.type = "runpod";
        instance.address = "ssh://root@10.0.0.9:2222";
        UnverifiedUse use;
        use.name = "model.safetensors";
        use.size = 1234;
        use.expects = "sha256:" + QString(64, 'a');
        HostModelCache(path("state/fugue/host_models")).addUnverified(instance, use);

        const Started lane = start("stage.fugue");
        QCOMPARE(lane.lane, QString("gx10"));
        QTRY_COMPARE_WITH_TIMEOUT(m_host->nodes.size(), 1, 45000);
        QTest::qWait(500);
        QCOMPARE(sshSessions(), 0);
        const Started local = start("auto.fugue");
        QCOMPARE(local.lane, QString("local"));
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("running"), 45000);
        QTRY_VERIFY_WITH_TIMEOUT(sshSessions() >= 1, 20000);
    }

    // A run that waits says which run it waits for, and that is the run of its own lane (not a local run that has nothing to do with it).
    void theWaitingMessageNamesTheRunOfItsOwnLane() {
        const Started local = start("hold.fugue");
        const Started going = start("stage.fugue");
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(local.id), QString("running"), 45000);
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(going.id), QString("running"), 45000);
        QProcess *waiting = spawn({"run", path("stage.fugue"), "--wait", "--json"});
        qint64 named = -1;
        QByteArray seen;
        QElapsedTimer timer;
        timer.start();
        while (named < 0 && timer.elapsed() < 30000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            seen += waiting->readAllStandardOutput();
            for (const QByteArray &line : seen.split('\n')) {
                const QJsonObject event = QJsonDocument::fromJson(line).object();
                if (event.value("event").toString() == "waiting")
                    named = qint64(event.value("pid").toDouble());
            }
        }
        QVERIFY2(named > 0, seen.constData());
        QCOMPARE(named, workerOf(going.id));
        QVERIFY(named != workerOf(local.id));
    }
};

QTEST_GUILESS_MAIN(TestCliLaneRuns)
#include "test_cli_lane_runs.moc"
