// The reader-writer file lock of the result store (rw_lock.h, spec 10.6).
//
// Seam: RwLock objects on a temporary file. Each opens the file itself, so two of them in this process
// exclude each other as two processes do; a holder whose death matters is a forked process.

#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include <csignal>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

#include "engine/rw_lock.h"

using namespace fugue;

class TestRwLock : public QObject {
    Q_OBJECT

    // A process of its own that holds `path` shared until it is killed.
    static pid_t holderOf(const QString &path) {
        int ready[2];
        if (::pipe(ready) != 0)
            return -1;
        const pid_t child = ::fork();
        if (child == 0) {
            RwLock held(path);
            if (!held.tryShared())
                ::_exit(3);
            const char byte = 'x';
            if (::write(ready[1], &byte, 1) != 1)
                ::_exit(4);
            for (;;)
                ::pause();
        }
        char byte = 0;
        const bool up = child > 0 && ::read(ready[0], &byte, 1) == 1;
        ::close(ready[0]);
        ::close(ready[1]);
        return up ? child : -1;
    }

    // Kills and reaps the holder when the test ends, passed or not (a failed check must not leave it paused).
    struct Reaper {
        pid_t child;
        ~Reaper() {
            if (child > 0) {
                ::kill(child, SIGKILL);
                ::waitpid(child, nullptr, 0);
            }
        }
    };

private slots:
    void anyNumberOfRunsShareTheStoreAndKeepASweeperOut() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock one(path), two(path), sweeper(path);
        QVERIFY(one.tryShared());
        QVERIFY(two.tryShared());
        QVERIFY(!sweeper.tryExclusive());
        one.release();
        QVERIFY(!sweeper.tryExclusive()); // the other run still holds it
        two.release();
        QVERIFY(sweeper.tryExclusive());
    }

    void aHolderAloneKeepsEveryRunOut() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock sweeper(path), run(path);
        QVERIFY(sweeper.tryExclusive());
        QVERIFY(!run.tryShared());
        QVERIFY(run.state() == RwLock::State::None);
        sweeper.release();
        QVERIFY(run.tryShared());
    }

    // flock converts by letting the old hold go first, so a held shared lock is never converted: the call refuses and
    // touches nothing.
    void aSharedHolderDoesNotConvertToAlone() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock run(path), other(path);
        QVERIFY(run.tryShared());
        QVERIFY(!run.tryExclusive());
        QVERIFY(run.sharedHeld()); // still shared: another holder alone is kept out by it
        QVERIFY(!other.tryExclusive());
        run.release();
        QVERIFY(other.tryExclusive());
    }

    void aHolderThatDiesLetsGo() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        Reaper holder{holderOf(path)};
        QVERIFY(holder.child > 0);
        RwLock sweeper(path);
        QVERIFY(!sweeper.tryExclusive());
        ::kill(holder.child, SIGKILL);
        ::waitpid(holder.child, nullptr, 0);
        holder.child = 0;
        QVERIFY(QFile::exists(path)); // the file stays and holds nothing
        QVERIFY(sweeper.tryExclusive());
    }

    void aWaitIsBounded() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock sweeper(path), run(path);
        QVERIFY(run.tryShared());
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!sweeper.tryExclusive(150));
        QVERIFY(timer.elapsed() >= 150);
        QVERIFY(timer.elapsed() < 3000);
    }

    void aWaitEndsWhenTheHolderLetsGo() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock sweeper(path), run(path);
        QVERIFY(run.tryShared());
        std::thread later([&run] { // the run's end, 100 ms on (the run's lock is its own thread's from here)
            QThread::msleep(100);
            run.release();
        });
        const bool got = sweeper.tryExclusive(3000);
        later.join();
        QVERIFY(got);
    }

    // The lock file cannot be made (its folder is a file here, which fails for any user, root included): a run is not held back
    // for ever by a store that cannot be locked. Shared counts as held and guards nothing; what removes from the store is refused.
    void aFileThatCannotBeOpenedHoldsNoRunBack() {
        QTemporaryDir dir;
        QFile notAFolder(dir.filePath("state"));
        QVERIFY(notAFolder.open(QIODevice::WriteOnly));
        notAFolder.close();
        const QString path = dir.filePath("state/store.lock");
        RwLock run(path), other(path), sweeper(path);
        QVERIFY(run.tryShared());
        QVERIFY(run.sharedHeld());
        QVERIFY(other.tryShared()); // as many as ask
        QVERIFY(!sweeper.tryExclusive());
        QVERIFY(!sweeper.tryExclusive(50));
        QVERIFY(!run.tryExclusive()); // from shared, as ever
        run.release();
        QVERIFY(run.state() == RwLock::State::None);
        QVERIFY(!sweeper.tryExclusive()); // nothing to hold it alone with, so it is never granted
        QVERIFY(sweeper.tryAlone() == RwLock::Alone::Cannot); // and it says so: a later try changes nothing
    }

    // Held by another is a reason to try again; a lock that cannot be had is not. What waits for the store alone tells them apart.
    void aRefusalSaysWhetherAnotherHoldsTheStore() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock run(path), sweeper(path);
        QVERIFY(sweeper.tryAlone() == RwLock::Alone::Taken);
        QVERIFY(run.tryShared() == false);
        sweeper.release();
        QVERIFY(run.tryShared());
        QVERIFY(sweeper.tryAlone() == RwLock::Alone::Held);
        QVERIFY(run.tryAlone() == RwLock::Alone::Held); // from its own share, as ever
    }

    // A holder opens its file once, so a folder removed between its holds (a person's rm -rf of the cache) leaves it with a file
    // nobody else will open: its next hold is taken on the file now at the path, and keeps a sweeper out.
    void aHolderThatFindsItsFolderRemovedLocksTheNewFile() {
        QTemporaryDir dir;
        const QString folder = dir.filePath("cache");
        const QString path = folder + "/store.lock";
        RwLock run(path);
        QVERIFY(run.tryShared());
        run.release();
        QVERIFY(QDir(folder).removeRecursively());
        QVERIFY(run.tryShared()); // the file it holds is gone: it opens the path again
        RwLock sweeper(path);     // a process that came after the removal
        QVERIFY(!sweeper.tryExclusive());
        QVERIFY(QFile::exists(path));
        run.release();
        QVERIFY(sweeper.tryExclusive());
        // The same for what takes the store alone.
        sweeper.release();
        QVERIFY(QDir(folder).removeRecursively());
        QVERIFY(sweeper.tryExclusive());
        RwLock another(path);
        QVERIFY(!another.tryShared());
    }

    // The other end: only a holder that has the lock makes a try refuse (EWOULDBLOCK), and the refusal holds nothing.
    void aHolderThatHasItRefusesAShare() {
        QTemporaryDir dir;
        const QString path = dir.filePath("store.lock");
        RwLock sweeper(path), run(path);
        QVERIFY(sweeper.tryExclusive());
        QVERIFY(!run.tryShared());
        QVERIFY(!run.tryShared(30));
        QVERIFY(run.state() == RwLock::State::None);
    }

    void noPathIsNoLock() {
        RwLock none{QString()};
        RwLock other{QString()};
        QVERIFY(none.tryShared());
        QVERIFY(other.tryShared());
        QVERIFY(RwLock::storePathFor(QString()).isEmpty());
    }

    void theStoreLockIsBesideTheResults() {
        QCOMPARE(RwLock::storePathFor("/home/a/.cache/fugue/results"), QStringLiteral("/home/a/.cache/fugue/store.lock"));
    }
};

QTEST_GUILESS_MAIN(TestRwLock)
#include "test_rw_lock.moc"
