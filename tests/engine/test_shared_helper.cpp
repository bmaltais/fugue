// The helper of the command line that stays after the call (spec 8.10, engine/shared_helper.h): the next call finds it by its socket
// and its models are still loaded; two calls at once start one; a socket nobody listens on is replaced; a scratch home or another build
// never reaches it (nor does a call with another GPU); a cancel leaves it up; it ends itself after the idle timeout, and after a job its
// client left that does not stop; a socket a live helper owns is never removed; a call that meets a helper in the instant it ends is
// sent again; a process that does not share (the window) ends the shared helpers before it starts its own.
//
// Seam: HelperProvider, as a command-line process has it (setSharedWithNextCommand), against the fake helper in its socket mode
// (tests/helper_support/fake_fugue_helper.cpp). A provider that is destroyed is the process that ends: the shared helper outlives it.
// The real helper's own socket mode is exercised by the GPU check of the change; the real two-process path by test_cli_shared_helper.

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QLocalServer>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <csignal>
#include <memory>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../test_paths.h"
#include "../test_shard.h"
#include "engine/gpu_memory.h"
#include "engine/helper_provider.h"
#include "engine/shared_helper.h"
#include "provider_support.h"

using namespace fugue;
using fugue::test::await;

namespace {

constexpr int kGraceMs = 300;

QStringList lines(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts);
}

} // namespace

class TestSharedHelper : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_runtime; // the session's runtime folder, short: a socket's path has about 100 bytes
    QString m_log;
    QByteArray m_oldRuntime, m_oldBase, m_oldHome, m_oldPerProcess;

    std::unique_ptr<HelperProvider> provider(const QJsonValue &idleSeconds = 30, const QString &program = fugueFakeHelper()) {
        ProviderInstance instance;
        instance.name = QStringLiteral("Fugue helper");
        instance.type = QStringLiteral("fugue-helper");
        instance.settings.insert("idle_timeout_s", idleSeconds);
        return std::make_unique<HelperProvider>(instance, program, kGraceMs);
    }

    JobRequest job(const QJsonObject &fake = {}) {
        JobRequest request;
        request.capability = QStringLiteral("latent.sample");
        request.params = QJsonObject{{"prompt", "a lighthouse"}, {"fake", fake}};
        request.outputDir = m_dir.path();
        return request;
    }

    // Submits a job and waits for its end.
    JobStatus run(HelperProvider &helper, const JobRequest &request, QString *jobId = nullptr) {
        QString id;
        JobStatus last;
        bool over = false;
        const auto connection = connect(&helper, &Provider::statusChanged, this, [&](const QString &job, const JobStatus &status) {
            if (job != id)
                return;
            last = status;
            over = status.isTerminal();
        });
        const Result<QString> submitted = await<QString>([&](Reply<QString> reply) { helper.submit(request, std::move(reply)); });
        if (!submitted) {
            disconnect(connection);
            last.state = QStringLiteral("error");
            last.error = submitted.error();
            return last;
        }
        id = submitted.value();
        if (jobId)
            *jobId = id;
        if (!QTest::qWaitFor([&] { return over; }, 5000))
            last.state = QStringLiteral("timed out");
        disconnect(connection);
        return last;
    }

    static JobStatus statusOf(HelperProvider &helper, const QString &job) {
        const Result<JobStatus> status = await<JobStatus>([&](Reply<JobStatus> reply) { helper.status(job, std::move(reply)); });
        return status.ok() ? status.value() : JobStatus();
    }

    QStringList starts() const { return lines(m_log).filter(QRegularExpression("^start ")); }
    QList<qint64> startedPids() const {
        QList<qint64> pids;
        for (const QString &line : starts())
            pids << line.mid(6).toLongLong();
        return pids;
    }
    int count(const QString &what) const { return int(lines(m_log).filter(QRegularExpression("^" + what)).size()); }

private slots:
    void initTestCase() {
        // A session's runtime folder of its own, the base one every root meets in; no home, so the key is the program's.
        m_runtime = m_dir.filePath("run");
        QVERIFY(QDir().mkpath(m_runtime));
        m_oldRuntime = qgetenv("XDG_RUNTIME_DIR");
        m_oldBase = qgetenv("FUGUE_BASE_XDG_RUNTIME_DIR");
        m_oldHome = qgetenv("FUGUE_HOME");
        m_oldPerProcess = qgetenv("FUGUE_HELPER_PER_PROCESS");
        qputenv("XDG_RUNTIME_DIR", m_runtime.toLocal8Bit());
        qputenv("FUGUE_BASE_XDG_RUNTIME_DIR", m_runtime.toLocal8Bit());
        qunsetenv("FUGUE_HOME");
        qunsetenv("FUGUE_HELPER_PER_PROCESS"); // the tests' environment sets it: these tests are of what it turns off
        HelperProvider::setSharedWithNextCommand(true);
    }

    void cleanupTestCase() {
        HelperProvider::setSharedWithNextCommand(false);
        qputenv("XDG_RUNTIME_DIR", m_oldRuntime);
        qputenv("FUGUE_BASE_XDG_RUNTIME_DIR", m_oldBase);
        qputenv("FUGUE_HOME", m_oldHome);
        qputenv("FUGUE_HELPER_PER_PROCESS", m_oldPerProcess);
    }

    void init() {
        m_log = m_dir.filePath(QStringLiteral("helper-%1.log").arg(QTest::currentTestFunction()));
        qputenv("FAKE_HELPER_LOG", m_log.toLocal8Bit());
    }

    // No helper of a test outlives it, whatever the test did, and none of its sockets (nor a dying one's) is found by the next.
    void cleanup() {
        qunsetenv("FUGUE_HOME");
        qunsetenv("CUDA_VISIBLE_DEVICES");
        qunsetenv("FAKE_HELPER_VANISH_ONCE");
        qunsetenv("FAKE_HELPER_STUCK_MS");
        HelperProvider::setSharedWithNextCommand(true);
        for (const qint64 pid : startedPids())
            if (processRuns(pid))
                ::kill(pid_t(pid), SIGKILL);
        for (const qint64 pid : startedPids())
            QTRY_VERIFY_WITH_TIMEOUT(!processRuns(pid), 3000);
        for (const QString &name : QDir(m_runtime + "/fugue-helper").entryList({"*.sock"}, QDir::Files | QDir::System))
            QFile::remove(m_runtime + "/fugue-helper/" + name);
    }

    // The point of it: a call's helper is not its child, so the next call reaches it, warm.
    void theNextCallFindsTheHelperTheLastOneLeft() {
        {
            auto first = provider();
            QString held;
            const Result<QString> submitted = await<QString>([&](Reply<QString> reply) { first->submit(job({{"hold", true}}), std::move(reply)); });
            QVERIFY(submitted.ok());
            QVERIFY(QTest::qWaitFor([&] { return first->pid() != 0; }));
            QCOMPARE(first->pid(), startedPids().value(0)); // it is the helper of the socket, found by the process id at its end
            await<QString>([&](Reply<QString> reply) { first->cancel(submitted.value(), std::move(reply)); });
            QTRY_COMPARE_WITH_TIMEOUT(statusOf(*first, submitted.value()).state, QStringLiteral("cancelled"), 3000);
            QCOMPARE(run(*first, job({{"held_vram_mb", 3000}})).state, QStringLiteral("done"));
            // Between jobs it lets go of the helper, which keeps its models: what it holds still counts as this process's.
            QCOMPARE(HelperProvider::heldOnThisMachineMb(), qint64(3000));
        } // the process ends
        QCOMPARE(starts().size(), 1);
        QVERIFY(processRuns(startedPids().value(0)));
        auto second = provider();
        QCOMPARE(run(*second, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 1); // not started again
        QCOMPARE(count("client"), 3); // the first call's two busy stretches, and the second call
    }

    // A call that has no job leaves the helper to the next one at once: it is not held until the process ends.
    void aProviderLetsGoBetweenJobsSoAnotherCallIsNotHeldUp() {
        auto first = provider();
        QCOMPARE(run(*first, job()).state, QStringLiteral("done"));
        QCOMPARE(first->pid(), qint64(0)); // not connected now
        auto second = provider();
        QCOMPARE(run(*second, job()).state, QStringLiteral("done")); // while `first` still exists
        QCOMPARE(run(*first, job()).state, QStringLiteral("done"));  // and the first reaches it again
        QCOMPARE(starts().size(), 1);
        QCOMPARE(count("client"), 3);
    }

    // A socket file with nobody behind it (the helper was killed, or the machine went down) is removed and a helper started.
    void aSocketNobodyListensOnIsReplaced() {
        const SharedHelperPlace place = sharedHelperPlace(fugueFakeHelper());
        QVERIFY2(place.problem.isEmpty(), qPrintable(place.problem));
        const auto leaveStaleSocket = [&] {
            const int stale = ::socket(AF_UNIX, SOCK_STREAM, 0);
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            std::strncpy(address.sun_path, QFile::encodeName(place.socket).constData(), sizeof address.sun_path - 1);
            QCOMPARE(::bind(stale, reinterpret_cast<sockaddr *>(&address), sizeof address), 0);
            ::close(stale);
        };
        leaveStaleSocket();
        QVERIFY(QFileInfo::exists(place.socket));
        {
            auto helper = provider();
            QCOMPARE(run(*helper, job()).state, QStringLiteral("done"));
        }
        QCOMPARE(starts().size(), 1);
        QLocalSocket probe; // the file is a socket somebody listens on now
        QVERIFY(connectRunningSharedHelper(probe, fugueFakeHelper()));
        probe.abort();
        // Killed with nobody connected: its file stays, as the first one's did.
        ::kill(pid_t(startedPids().value(0)), SIGKILL);
        QTRY_VERIFY_WITH_TIMEOUT(!processRuns(startedPids().value(0)), 3000);
        QVERIFY(QFileInfo::exists(place.socket));
        QVERIFY(!connectRunningSharedHelper(probe, fugueFakeHelper()));
        auto next = provider();
        QCOMPARE(run(*next, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 2);
        QVERIFY(connectRunningSharedHelper(probe, fugueFakeHelper()));
    }

    void twoCallsAtOnceStartOneHelper() {
        constexpr int kCalls = 4;
        std::atomic<int> connected{0};
        std::atomic<int> failed{0};
        std::vector<std::thread> calls;
        for (int i = 0; i < kCalls; ++i)
            calls.emplace_back([&] {
                QLocalSocket socket;
                const QString why = connectSharedHelper(socket, fugueFakeHelper(), 30);
                (why.isEmpty() ? connected : failed)++;
            });
        for (std::thread &call : calls)
            call.join();
        QCOMPARE(failed.load(), 0);
        QCOMPARE(connected.load(), kCalls);
        QCOMPARE(starts().size(), 1);
    }

    // The home and the program are the key: a scratch home never reaches the real one's helper, nor a rebuilt helper an old one's.
    void aScratchHomeAndAnotherBuildHaveHelpersOfTheirOwn() {
        const QString program = fugueFakeHelper();
        const QString plain = sharedHelperPlace(program).socket;
        QCOMPARE(sharedHelperPlace(program).socket, plain); // the same call, the same place
        QVERIFY2(sharedHelperPlace(program).problem.isEmpty(), qPrintable(sharedHelperPlace(program).problem));
        QCOMPARE(QFileInfo(plain).dir().path(), m_runtime + "/fugue-helper");
        QCOMPARE(QFileInfo(m_runtime + "/fugue-helper").permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther | QFileDevice::ExeGroup | QFileDevice::ExeOther), QFileDevice::Permissions());

        qputenv("FUGUE_HOME", m_dir.filePath("scratch").toLocal8Bit());
        const QString scratch = sharedHelperPlace(program).socket;
        qputenv("FUGUE_HOME", m_dir.filePath("other").toLocal8Bit());
        const QString other = sharedHelperPlace(program).socket;
        qunsetenv("FUGUE_HOME");
        QVERIFY(scratch != plain);
        QVERIFY(other != plain && other != scratch);

        // A copy of the helper is another program; the same file written again is another build.
        const QString copy = m_dir.filePath("fake_fugue_helper_copy");
        QVERIFY(QFile::copy(program, copy));
        QVERIFY(sharedHelperPlace(copy).socket != plain);
        const QString before = sharedHelperPlace(copy).socket;
        QFile rewritten(copy);
        QVERIFY(rewritten.open(QIODevice::Append));
        rewritten.write("\n");
        rewritten.close();
        QVERIFY(sharedHelperPlace(copy).socket != before);
        // The backend is in the name, so a person can tell the sockets apart.
        QVERIFY(QFileInfo(plain).fileName().startsWith("helper-")); // the stand-in is no fugue-helper-<backend>

        // And live: two homes, two helpers.
        auto here = provider();
        QCOMPARE(run(*here, job()).state, QStringLiteral("done"));
        qputenv("FUGUE_HOME", m_dir.filePath("scratch").toLocal8Bit());
        auto there = provider();
        QCOMPARE(run(*there, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 2);
        QVERIFY(startedPids().at(0) != startedPids().at(1));
        there.reset();
        here.reset();
        for (const qint64 pid : startedPids())
            QVERIFY(processRuns(pid)); // both outlive their calls, each for its own home
    }

    // Cancel is the job's: the helper that was asked to stop it stays up for the next call.
    void aCancelLeavesTheHelperUp() {
        qint64 helperPid = 0;
        {
            auto helper = provider();
            const Result<QString> submitted = await<QString>([&](Reply<QString> reply) { helper->submit(job({{"hold", true}}), std::move(reply)); });
            QVERIFY2(submitted.ok(), qPrintable(submitted.ok() ? QString() : submitted.error().message));
            QVERIFY(QTest::qWaitFor([&] { return helper->pid() != 0; }));
            helperPid = helper->pid();
            QVERIFY(await<QString>([&](Reply<QString> reply) { helper->cancel(submitted.value(), std::move(reply)); }).ok());
            QTRY_COMPARE_WITH_TIMEOUT(statusOf(*helper, submitted.value()).state, QStringLiteral("cancelled"), 3000);
        }
        QVERIFY(processRuns(helperPid)); // up although its call has ended
        auto next = provider();
        QCOMPARE(run(*next, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 1);
        QCOMPARE(startedPids().value(0), helperPid);
    }

    // A call that ends with a job still running (killed, or SIGINT): the helper stops that job and goes on with the next call's.
    void aCallThatEndsMidJobDoesNotHoldUpTheNext() {
        {
            auto helper = provider();
            const Result<QString> submitted = await<QString>([&](Reply<QString> reply) { helper->submit(job({{"hold", true}}), std::move(reply)); });
            QVERIFY(submitted.ok());
            QTest::qWait(100);
        } // gone, its job held
        auto next = provider();
        QCOMPARE(run(*next, job()).state, QStringLiteral("done")); // would wait for ever behind the held job
        QCOMPARE(starts().size(), 1);
        QCOMPARE(count("cancelled"), 1);
    }

    void theHelperEndsItselfAfterTheIdleTimeout() {
        const QString socket = sharedHelperPlace(fugueFakeHelper()).socket;
        {
            auto helper = provider(1);
            QCOMPARE(run(*helper, job()).state, QStringLiteral("done"));
        }
        const qint64 pid = startedPids().value(0);
        QVERIFY(processRuns(pid));
        QVERIFY(QFileInfo::exists(socket));
        QTRY_VERIFY_WITH_TIMEOUT(!processRuns(pid), 5000); // 1 s after its client left
        QVERIFY(!QFileInfo::exists(socket));
        QCOMPARE(count("idle exit"), 1);
        // The next call starts another.
        auto again = provider(30);
        QCOMPARE(run(*again, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 2);
    }

    // An idle timeout of 0 never stops a helper: after a one-off call that would be a process for ever, so the call keeps its own.
    void aTimeoutOfNeverKeepsTheHelperTheCallsChild() {
        qint64 pid = 0;
        {
            auto helper = provider(0);
            QCOMPARE(run(*helper, job()).state, QStringLiteral("done"));
            pid = helper->pid();
            QVERIFY(pid > 0);
        }
        QVERIFY(!processRuns(pid)); // it ended with its provider
        QVERIFY(!QFileInfo::exists(sharedHelperPlace(fugueFakeHelper()).socket));
    }

    // The window's helpers (and anything that is not the command line) are children as before.
    void aProcessThatDoesNotShareKeepsItsHelperItsChild() {
        HelperProvider::setSharedWithNextCommand(false);
        qint64 pid = 0;
        {
            auto helper = provider();
            QCOMPARE(run(*helper, job()).state, QStringLiteral("done"));
            pid = helper->pid();
            QVERIFY(pid > 0);
        }
        HelperProvider::setSharedWithNextCommand(true);
        QVERIFY(!processRuns(pid));
        QVERIFY(!QFileInfo::exists(sharedHelperPlace(fugueFakeHelper()).socket));
    }

    // The scheduler making room (9.3) asks for the helper's memory back, also when this provider has let go of the helper between jobs:
    // the helper ends, with its socket, and the call returns once it is gone.
    void aShutdownReachesTheHelperThisProviderLetGoOf() {
        auto helper = provider();
        QCOMPARE(run(*helper, job()).state, QStringLiteral("done"));
        QCOMPARE(helper->pid(), qint64(0)); // let go of
        const qint64 pid = startedPids().value(0);
        QVERIFY(processRuns(pid));
        QVERIFY(await<Nothing>([&](Reply<Nothing> reply) { helper->shutdown(std::move(reply)); }).ok());
        QVERIFY(!processRuns(pid));
        QVERIFY(!QFileInfo::exists(sharedHelperPlace(fugueFakeHelper()).socket));
        QCOMPARE(count("shutdown"), 1);
        QCOMPARE(run(*helper, job()).state, QStringLiteral("done")); // the next job starts another
        QCOMPARE(starts().size(), 2);
        // With no helper running, there is nothing to end and nothing is started to be ended.
        QVERIFY(await<Nothing>([&](Reply<Nothing> reply) { helper->shutdown(std::move(reply)); }).ok());
        QVERIFY(await<Nothing>([&](Reply<Nothing> reply) { helper->shutdown(std::move(reply)); }).ok());
        QCOMPARE(starts().size(), 2);
    }

    // Another GPU is another helper: what chooses the device or the backend is part of the key (a call with CUDA_VISIBLE_DEVICES=1
    // never reaches the helper the first call started on GPU 0), and the helper starts in the socket's folder, not in the call's.
    void anotherGpuIsAnotherHelperAndItStartsInTheSocketsFolder() {
        const QString program = fugueFakeHelper();
        const QString plain = sharedHelperPlace(program).socket;
        QSet<QString> seen{plain};
        for (const char *const *name = kBackendVariables; *name; ++name) {
            qputenv(*name, "1");
            const QString place = sharedHelperPlace(program).socket;
            QVERIFY2(!seen.contains(place), *name);
            seen.insert(place);
            qputenv(*name, ""); // set but empty ("no device") is another helper than none, and than "1"
            const QString empty = sharedHelperPlace(program).socket;
            QVERIFY2(!seen.contains(empty), *name);
            seen.insert(empty);
            qunsetenv(*name);
            QCOMPARE(sharedHelperPlace(program).socket, plain);
        }
        // Live: two GPUs, two helpers, each started in the folder of the sockets.
        auto first = provider();
        QCOMPARE(run(*first, job()).state, QStringLiteral("done"));
        qputenv("CUDA_VISIBLE_DEVICES", "1");
        auto second = provider();
        QCOMPARE(run(*second, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 2);
        QVERIFY(startedPids().at(0) != startedPids().at(1));
        QCOMPARE(lines(m_log).filter(QRegularExpression("^cwd ")),
                 (QStringList{"cwd " + QFileInfo(m_runtime).canonicalFilePath() + "/fugue-helper", "cwd " + QFileInfo(m_runtime).canonicalFilePath() + "/fugue-helper"}));
    }

    // A socket nobody answers is not removed while a helper holds its lifetime lock: that helper is slow to listen (or the machine was
    // busy for the one second the connect waits), and removing its socket would leave it running where no call can find it, and a second
    // helper loading the models beside it. It is waited for; and the file goes as soon as no helper holds the lock.
    void aSlowLiveHelperKeepsItsSocket() {
        const SharedHelperPlace place = sharedHelperPlace(fugueFakeHelper());
        QVERIFY2(place.problem.isEmpty(), qPrintable(place.problem));
        const int life = ::open(QFile::encodeName(place.live).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        QVERIFY(life >= 0);
        QCOMPARE(::flock(life, LOCK_EX | LOCK_NB), 0); // a helper that serves
        const int bound = ::socket(AF_UNIX, SOCK_STREAM, 0); // its socket, not listening yet: a connect is refused
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, QFile::encodeName(place.socket).constData(), sizeof address.sun_path - 1);
        QCOMPARE(::bind(bound, reinterpret_cast<sockaddr *>(&address), sizeof address), 0);
        struct stat before {};
        QCOMPARE(::stat(QFile::encodeName(place.socket).constData(), &before), 0);

        QLocalSocket socket;
        const QString why = connectSharedHelper(socket, fugueFakeHelper(), 30, 250);
        QVERIFY2(why.contains("a helper serves it"), qPrintable(why));
        QCOMPARE(starts().size(), 0); // none was started beside it
        struct stat after {};
        QCOMPARE(::stat(QFile::encodeName(place.socket).constData(), &after), 0); // and its socket is the one it bound
        QCOMPARE(after.st_ino, before.st_ino);

        ::close(bound); // it is gone: its lock goes with it
        ::close(life);
        QVERIFY2(connectSharedHelper(socket, fugueFakeHelper(), 30).isEmpty(), "the stale socket is replaced");
        QCOMPARE(starts().size(), 1);
    }

    // The window (a process that does not share) starts its helper as a child, and the shared helper an earlier command-line call left
    // would still hold its models on the card while that one loads: it is ended first, and the call returns once its process is gone.
    // Every home's shared helper of the backend goes (the card is one). Without this a big run fails out_of_memory for the minutes a
    // helper idles.
    void aProcessThatDoesNotShareEndsTheSharedHelpersBeforeItsOwn() {
        HelperProvider::setSharedWithNextCommand(true);
        {
            auto here = provider();
            QCOMPARE(run(*here, job()).state, QStringLiteral("done"));
            qputenv("FUGUE_HOME", m_dir.filePath("scratch").toLocal8Bit());
            auto there = provider();
            QCOMPARE(run(*there, job()).state, QStringLiteral("done"));
            qunsetenv("FUGUE_HOME");
        } // the command-line calls have ended; their helpers stay, warm
        const QList<qint64> shared = startedPids();
        QCOMPARE(shared.size(), 2);
        for (const qint64 pid : shared)
            QVERIFY(processRuns(pid));
        HelperProvider::setSharedWithNextCommand(false); // the window
        auto window = provider();
        QCOMPARE(run(*window, job()).state, QStringLiteral("done"));
        for (const qint64 pid : shared)
            QVERIFY(!processRuns(pid)); // gone, memory and all
        QCOMPARE(count("shutdown"), 2);
        const QStringList all = lines(m_log);
        qsizetype lastShutdown = -1, lastStart = -1;
        for (qsizetype i = 0; i < all.size(); ++i) {
            if (all.at(i) == QLatin1String("shutdown"))
                lastShutdown = i;
            if (all.at(i).startsWith(QLatin1String("start ")))
                lastStart = i;
        }
        QCOMPARE(starts().size(), 3);
        QVERIFY(lastShutdown >= 0 && lastShutdown < lastStart); // before its own helper was started
        QVERIFY(window->pid() > 0 && !shared.contains(window->pid())); // and its helper is its child
        QVERIFY(QDir(m_runtime + "/fugue-helper").entryList({"*.sock"}, QDir::Files | QDir::System).isEmpty());
    }

    // The same for a command-line call told not to share (FUGUE_HELPER_PER_PROCESS), and nothing is started for the check when no
    // helper was ever shared.
    void aCallThatIsToldNotToShareEndsTheSharedHelperToo() {
        {
            auto shared = provider();
            QCOMPARE(run(*shared, job()).state, QStringLiteral("done"));
        }
        const qint64 sharedPid = startedPids().value(0);
        QVERIFY(processRuns(sharedPid));
        qputenv("FUGUE_HELPER_PER_PROCESS", "1");
        auto own = provider();
        QCOMPARE(run(*own, job()).state, QStringLiteral("done"));
        qunsetenv("FUGUE_HELPER_PER_PROCESS");
        QVERIFY(!processRuns(sharedPid));
        QCOMPARE(starts().size(), 2);
    }

    // It never ends a helper a call is using, whatever the locks say: the helper serves one client at a time, and the answer to the
    // ask is what says nobody's job is there. A busy helper is left running, its job untouched, and the process goes on with its own.
    void aSharedHelperServingAClientIsLeftAlone() {
        HelperProvider::setSharedWithNextCommand(true);
        auto call = provider();
        const Result<QString> submitted = await<QString>([&](Reply<QString> reply) { call->submit(job({{"hold", true}}), std::move(reply)); });
        QVERIFY(submitted.ok());
        QVERIFY(QTest::qWaitFor([&] { return call->pid() != 0; }));
        const qint64 sharedPid = call->pid();
        HelperProvider::setSharedWithNextCommand(false);
        auto window = provider();
        QCOMPARE(run(*window, job()).state, QStringLiteral("done")); // waits kGraceMs for the answer, then starts its own
        QVERIFY(processRuns(sharedPid));
        QCOMPARE(count("shutdown"), 0);
        QCOMPARE(count("cancelled"), 0);
        QCOMPARE(statusOf(*call, submitted.value()).state, QStringLiteral("running")); // its job was never touched
        QVERIFY(await<QString>([&](Reply<QString> reply) { call->cancel(submitted.value(), std::move(reply)); }).ok());
        QTRY_COMPARE_WITH_TIMEOUT(statusOf(*call, submitted.value()).state, QStringLiteral("cancelled"), 3000);
    }

    // A call that connects in the instant the helper ends (its idle exit) gets a closed connection with nothing said: the job is sent
    // once more to a helper that is started again, and is not lost.
    void aCallThatMeetsTheHelperAsItEndsIsSentAgain() {
        qputenv("FAKE_HELPER_VANISH_ONCE", m_dir.filePath("vanished").toLocal8Bit());
        auto call = provider();
        const JobStatus status = run(*call, job());
        QVERIFY2(status.state == QLatin1String("done"), qPrintable(status.state + " " + status.error.message));
        QCOMPARE(count("vanished"), 1);
        QCOMPARE(starts().size(), 2); // the second helper served it
        QCOMPARE(count("job latent.sample"), 1);
    }

    // A job its client left that does not stop would hold every later call behind it, and keep the helper from its idle exit for good: the
    // helper ends itself, and the next call starts another.
    void aJobItsClientLeftThatNeverEndsEndsTheHelper() {
        qputenv("FAKE_HELPER_STUCK_MS", "200");
        {
            auto left = provider();
            const Result<QString> submitted =
                await<QString>([&](Reply<QString> reply) { left->submit(job({{"hold", true}, {"ignore_cancel", true}}), std::move(reply)); });
            QVERIFY(submitted.ok());
            QTest::qWait(50);
        } // its call ends with the job running
        const qint64 pid = startedPids().value(0);
        QTRY_VERIFY_WITH_TIMEOUT(!processRuns(pid), 3000);
        QCOMPARE(count("stuck exit"), 1);
        QVERIFY(!QFileInfo::exists(sharedHelperPlace(fugueFakeHelper()).socket));
        auto next = provider();
        QCOMPARE(run(*next, job()).state, QStringLiteral("done"));
        QCOMPARE(starts().size(), 2);
    }

    // What a failed call quotes of the helper's log is what was said during that call, not the lines of the calls before it.
    void aFailedCallQuotesOnlyItsOwnLines() {
        auto call = provider();
        QCOMPARE(run(*call, job({{"stderr", "noise from an earlier call"}})).state, QStringLiteral("done"));
        const JobStatus failed = run(*call, job({{"crash", true}}));
        QCOMPARE(failed.state, QStringLiteral("error"));
        QVERIFY2(failed.error.message.contains("crashing as asked"), qPrintable(failed.error.message));
        QVERIFY2(!failed.error.message.contains("noise from an earlier call"), qPrintable(failed.error.message));
    }

    // A helper that cannot be shared (an older one, which does not take --socket) is a child, with a note: never a failed call.
    void aHelperThatCannotBeSharedFallsBackToAChild() {
        const QString older = m_dir.filePath("older-helper");
        {
            QFile script(older);
            QVERIFY(script.open(QIODevice::WriteOnly));
            script.write(QByteArray("#!/bin/sh\n[ $# -eq 1 ] || { echo 'usage: older-helper --serve' >&2; exit 2; }\nexec ") + fugueFakeHelper().toUtf8() + " \"$@\"\n");
            script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }
        qint64 pid = 0;
        {
            auto helper = provider(30, older);
            QCOMPARE(run(*helper, job()).state, QStringLiteral("done"));
            pid = helper->pid();
            QVERIFY(pid > 0);
            QVERIFY(!QFileInfo::exists(sharedHelperPlace(older).socket));
        }
        QVERIFY(!processRuns(pid));
    }

    // What the run's memory check counts of the helpers (compile_step): the driver's figure for every fugue-helper process, the shared
    // one of an earlier call among them, or what this process's providers heard where the driver tells nothing per process.
    void theSharedHelpersMemoryIsTheRunsToTake() {
        QList<GpuProcess> listed{{101, "fugue-helper-cuda", 12000}, {102, "sd-server", 4000}, {103, "fugue-helper-vulkan", 500}};
        QCOMPARE(HelperProvider::heldByHelpersMb(listed), qint64(12500)); // the other program's is nobody's to take
        auto helper = provider();
        QCOMPARE(run(*helper, job({{"held_vram_mb", 3000}})).state, QStringLiteral("done"));
        QCOMPARE(HelperProvider::heldByHelpersMb({{101, "fugue-helper-cuda", std::nullopt}}), qint64(3000)); // no per-process figure (the GB10)
        QCOMPARE(HelperProvider::heldByHelpersMb(listed), qint64(12500));
    }
};

FUGUE_TEST_MAIN(TestSharedHelper, QCoreApplication)
#include "test_shared_helper.moc"
