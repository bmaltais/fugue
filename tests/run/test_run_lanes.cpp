// The window's runs in lanes (spec 9.2, 9.8, #849, slice 3): a run whose nodes are all placed on one paired helper goes to a thread of its own,
// beside the run of this computer; the runs of one tab never go at once; a Cancel is not lost on its way; closing ends every lane.
//
// Seam: RunService on its threads, with a FakeProvider for each instance on each thread (providers live on the thread that made them, so the
// local thread and each lane's have their own, and the test moves a job where it lives). The remote instance is a paired helper at a private
// address that the code takes for another machine. Nothing is asked of a network; the tests wait on events and on the fakes' jobs.

#include <QBuffer>
#include <QImage>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "engine/fake_provider.h"
#include "engine/host_models.h"
#include "engine/queue.h"
#include "engine/run_folder.h"
#include "engine/run_lane.h"
#include "engine/run_lane_choice.h"
#include "nodes/builtin.h"
#include "run/run_service.h"

using namespace fugue;

namespace {

QByteArray png() {
    QImage image(32, 24, QImage::Format_RGB32);
    image.fill(Qt::darkCyan);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

Description imageDescription() {
    OfferedModel model;
    model.handle = QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux"}};
    model.status = ModelStatus::Ready;
    CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    offer.models.append(model);
    Description description;
    description.engine = QStringLiteral("fake");
    description.capabilities.append(offer);
    return description;
}

const QString kHere = QStringLiteral("This machine");
const QString kRemote = QStringLiteral("Remote");

} // namespace

class TestRunLanes : public QObject {
    Q_OBJECT

    struct Rig {
        QTemporaryDir dir;
        std::mutex mutex;
        // The fake of an instance on a thread: providers belong to the thread that made them.
        QHash<QString, std::shared_ptr<FakeProvider>> fakes;
        QHash<QString, int> fills; // how many times each thread's registries were filled with node types
        std::unique_ptr<HostModelCache> kept;
        std::atomic<bool> cancelAtHandOver{false};
        std::atomic<int> windDownMs{0};     // how long each thread takes at shutdown
        std::atomic<int> cancelsOfOthers{0}; // Cancels of runs that are gone, made after the one at hand-over
        std::unique_ptr<RunService> service;
        std::unique_ptr<QSignalSpy> events;

        Rig() {
            RunSetup setup;
            auto *self = this;
            setup.addNodeTypes = [self](Registry &registry) {
                nodes::addBuiltinNodeTypes(registry);
                std::lock_guard<std::mutex> lock(self->mutex);
                ++self->fills[QThread::currentThread()->objectName()];
            };
            setup.addKernels = [](Kernels &kernels) { nodes::addBuiltinKernels(kernels); };
            setup.registerProviders = [self](Registry &registry) {
                ProviderInstance here;
                here.name = kHere;
                here.type = QStringLiteral("fake");
                ProviderInstance remote;
                remote.name = kRemote;
                remote.type = QStringLiteral("fugue-helper");
                remote.address = QStringLiteral("http://192.168.1.77:8787");
                return registry.setProviders({ProviderEntry{here, self->fakeHere(kHere)}, ProviderEntry{remote, self->fakeHere(kRemote)}});
            };
            const QString root = dir.path();
            setup.runsRoot = root + "/runs";
            setup.queueDir = root + "/queue";
            setup.lockPath = root + "/engine.lock";
            setup.cacheRoot = root + "/results";
            setup.hashesPath = root + "/hashes.json";
            setup.consentPath = root + "/remote-consent.json";
            setup.thumbnailDir = root + "/thumbnails";
            setup.collectGarbage = false;
            kept = std::make_unique<HostModelCache>(root + "/host_models");
            kept->setResultsRoot(setup.cacheRoot);
            setup.hostModels = kept.get();
            setup.beforeHandOver = [self](const QString &run) {
                if (self->cancelAtHandOver.load()) {
                    self->service->cancel(run);
                    for (int i = 0; i < self->cancelsOfOthers.load(); ++i)
                        self->service->cancel(QStringLiteral("gone-%1").arg(i));
                }
            };
            setup.duringShutdown = [self] { QThread::msleep(self->windDownMs.load()); };
            service = std::make_unique<RunService>(setup);
            events = std::make_unique<QSignalSpy>(service.get(), &RunService::event);
        }
        ~Rig() { service.reset(); }

        // The fake of `instance` on the calling thread.
        std::shared_ptr<FakeProvider> fakeHere(const QString &instance) {
            std::lock_guard<std::mutex> lock(mutex);
            std::shared_ptr<FakeProvider> &fake = fakes[QThread::currentThread()->objectName() + QLatin1Char('/') + instance];
            if (!fake)
                fake = std::make_shared<FakeProvider>(imageDescription());
            return fake;
        }

        // A run of one Generate Image placed on `pin`, as a tab's Run makes it: it may go in a lane, and its tab is `tab`.
        RunRequest request(const QString &pin, const QString &prompt, const QString &tab, bool lanes = true) const {
            const QJsonObject node{{"type", "fugue/generate-image"}, {"version", "1.0.0"}, {"provider", pin}, {"inputs", QJsonObject{{"prompt", prompt}, {"seed", 1}}}};
            const QJsonObject show{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "gen.image"}}}}}};
            RunRequest made;
            made.document = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{{"gen", node}, {"show", show}}}}}}).value();
            made.lanes = lanes;
            made.serial = tab;
            return made;
        }

        // The jobs `instance` was given on the local thread, and on its own lane's thread.
        QStringList jobsHere(const QString &instance) {
            QStringList jobs;
            service->onRunThread([&] { jobs = fakeHere(instance)->jobs(); });
            return jobs;
        }
        QStringList jobsInLane(const QString &instance) {
            QStringList jobs;
            service->onLaneThread(instance, [&] { jobs = fakeHere(instance)->jobs(); });
            return jobs;
        }
        void finishHere(const QString &instance, int index) {
            service->onRunThread([&] { fakeHere(instance)->finish(fakeHere(instance)->jobs().at(index), {{"image.png", png()}}); });
        }
        void finishInLane(const QString &instance, int index) {
            service->onLaneThread(instance, [&] { fakeHere(instance)->finish(fakeHere(instance)->jobs().at(index), {{"image.png", png()}}); });
        }

        bool has(const QString &run, const QString &kind) const {
            for (const QList<QVariant> &each : std::as_const(*events))
                if (each.at(0).toString() == run && each.at(1).toJsonObject().value("event").toString() == kind)
                    return true;
            return false;
        }
        QString status(const QString &run) const {
            for (const QList<QVariant> &each : std::as_const(*events))
                if (each.at(0).toString() == run && each.at(1).toJsonObject().value("event").toString() == QLatin1String("run.done"))
                    return each.at(1).toJsonObject().value("status").toString();
            return {};
        }
        int ends(const QString &run) const {
            int count = 0;
            for (const QList<QVariant> &each : std::as_const(*events))
                count += each.at(0).toString() == run && each.at(1).toJsonObject().value("event").toString() == QLatin1String("run.done");
            return count;
        }
        QString folderStatus(const QString &run) const {
            const Result<RunFolder> folder = RunFolder::open(dir.path() + "/runs", run);
            return folder ? runStatusName(folder->status()) : QString();
        }
    };

private slots:
    void initTestCase() {
        // The remote instance's address is a private one that stands for another machine.
        setThisComputerForTest([](const QString &) { return false; });
    }
    void cleanupTestCase() { setThisComputerForTest({}); }

    // A run whose node is on the remote helper starts and ends while a run of this computer is held: the lane has a thread of its own, its
    // own queue, and the local run does not wait for it nor end for it.
    void aLaneRunStartsAndEndsWhileALocalRunIsHeld() {
        Rig r;
        const QString local = r.service->start(r.request(kHere, "here", "A"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 1);
        QVERIFY(r.service->laneThreads().isEmpty()); // nothing needs a lane yet
        const QString lane = r.service->start(r.request(kRemote, "there", "B"));
        QTRY_COMPARE(r.service->laneThreads(), QStringList{kRemote});
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1); // the lane's job is on its own thread's fake, the local run still holds the GPU
        QTRY_VERIFY(r.has(lane, "run.started")); // its event comes from the lane's thread: it can be behind the job
        QVERIFY(QFile::exists(r.dir.filePath("queue/lanes/" + instanceLane(kRemote, r.dir.filePath("queue"), r.dir.filePath("engine.lock")).id + "/lane.json")));
        r.finishInLane(kRemote, 0);
        QTRY_COMPARE(r.status(lane), QString("ok"));
        QCOMPARE(r.status(local), QString()); // the local run goes on
        QCOMPARE(r.jobsHere(kRemote).size(), 0); // and nothing of the lane's went through the local thread
        QVERIFY(Queue(r.dir.filePath("queue")).find(local));
        r.finishHere(kHere, 0);
        QTRY_COMPARE(r.status(local), QString("ok"));
    }

    // A run that does not ask for a lane (a canvas action's, a live preview's) goes where it always did: this computer's thread.
    void aRunThatDoesNotAskForALaneStaysLocal() {
        Rig r;
        const QString run = r.service->start(r.request(kRemote, "there", "A", false));
        QTRY_COMPARE(r.jobsHere(kRemote).size(), 1);
        QVERIFY(r.service->laneThreads().isEmpty());
        RunRequest live = r.request(kRemote, "live", "A");
        live.live = true;
        r.finishHere(kRemote, 0);
        QTRY_COMPARE(r.status(run), QString("ok"));
        const QString preview = r.service->start(live);
        QTRY_COMPARE(r.jobsHere(kRemote).size(), 2);
        QVERIFY(r.service->laneThreads().isEmpty());
        r.finishHere(kRemote, 1);
        QTRY_COMPARE(r.status(preview), QString("ok"));
    }

    // Two runs of one tab never go at once, whatever their lanes: the second is held back unqueued until the first ends, and a run of
    // the first's own lane is queued behind it at once.
    void twoRunsOfOneTabNeverOverlap() {
        Rig r;
        const QString first = r.service->start(r.request(kHere, "one", "T"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 1);
        const QString second = r.service->start(r.request(kRemote, "two", "T"));
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        QVERIFY(r.service->laneThreads().isEmpty());
        QVERIFY(!r.has(second, "run.queued"));
        const QString third = r.service->start(r.request(kHere, "three", "T")); // the first's lane, but the second is before it
        QTRY_COMPARE(r.service->deferredRuns(), 2);
        r.finishHere(kHere, 0);
        QTRY_COMPARE(r.status(first), QString("ok"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1); // the second goes now, in its lane
        QTRY_VERIFY(r.has(second, "run.started")); // its event comes from the lane's thread: it can be behind the job (it failed once under load, and passed alone)
        QCOMPARE(r.jobsHere(kHere).size(), 1);          // and the third still waits for it
        QCOMPARE(r.service->deferredRuns(), 1);
        QVERIFY(!r.has(third, "run.queued"));
        r.finishInLane(kRemote, 0);
        QTRY_COMPARE(r.status(second), QString("ok"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 2); // the third goes after it
        r.finishHere(kHere, 1);
        QTRY_COMPARE(r.status(third), QString("ok"));
        // The runs of another tab were never held for these.
        const QString other = r.service->start(r.request(kRemote, "other", "U"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 2);
        r.finishInLane(kRemote, 1);
        QTRY_COMPARE(r.status(other), QString("ok"));
    }

    // Runs of one tab in one lane are queued at once, in order: the lane's queue keeps them.
    void runsOfOneTabInOneLaneAreQueuedAtOnce() {
        Rig r;
        const QString first = r.service->start(r.request(kRemote, "one", "T"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1);
        const QString second = r.service->start(r.request(kRemote, "two", "T"));
        QTRY_VERIFY(r.has(second, "run.queued"));
        QCOMPARE(r.service->deferredRuns(), 0);
        QCOMPARE(r.jobsInLane(kRemote).size(), 1); // one at a time in a lane
        r.finishInLane(kRemote, 0);
        QTRY_COMPARE(r.status(first), QString("ok"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 2);
        r.finishInLane(kRemote, 1);
        QTRY_COMPARE(r.status(second), QString("ok"));
    }

    // "Run first" of a run that was held back: when it is let go it is queued ahead of the runs waiting in its lane (behind the one going), as
    // a run first of the lane would have been.
    void aHeldBackRunFirstGoesAheadOfTheWaitingRunsOfItsLane() {
        Rig r;
        const QString held = r.service->start(r.request(kHere, "held", "T"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 1);
        const QString going = r.service->start(r.request(kRemote, "going", "U"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1);
        const QString waiting = r.service->start(r.request(kRemote, "waiting", "V")); // queued behind it, at once
        QTRY_VERIFY(r.has(waiting, "run.queued"));
        RunRequest first = r.request(kRemote, "first", "T");
        first.first = true;
        const QString ahead = r.service->start(first); // its tab's run is going here: it waits, unqueued
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        r.finishHere(kHere, 0);
        QTRY_COMPARE(r.status(held), QString("ok"));
        QTRY_VERIFY(r.has(ahead, "run.queued")); // now queued in the lane, ahead of `waiting`
        r.finishInLane(kRemote, 0);
        QTRY_COMPARE(r.status(going), QString("ok"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 2);
        QString prompt;
        r.service->onLaneThread(kRemote, [&] { prompt = r.fakeHere(kRemote)->submitted(r.fakeHere(kRemote)->jobs().at(1)).params.value("prompt").toString(); });
        QCOMPARE(prompt, QString("first"));
        r.finishInLane(kRemote, 1);
        QTRY_COMPARE(r.status(ahead), QString("ok"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 3);
        r.finishInLane(kRemote, 2);
        QTRY_COMPARE(r.status(waiting), QString("ok"));
    }

    // "Run first" asked of a run that is already held back (the Queue area's button) does what the request's own flag does.
    void runFirstOfAHeldRunPutsItAheadOfTheWaitingRunsOfItsLane() {
        Rig r;
        const QString held = r.service->start(r.request(kHere, "held", "T"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 1);
        const QString going = r.service->start(r.request(kRemote, "going", "U"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1);
        const QString waiting = r.service->start(r.request(kRemote, "waiting", "V"));
        QTRY_VERIFY(r.has(waiting, "run.queued"));
        const QString ahead = r.service->start(r.request(kRemote, "first", "T")); // held: its tab's run goes here
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        QTRY_VERIFY(r.service->isHeld(ahead));
        QCOMPARE(r.service->heldRuns().size(), 1);
        QCOMPARE(r.service->heldRuns().first().lane, kRemote);
        r.service->runFirst(ahead);
        r.finishHere(kHere, 0);
        QTRY_COMPARE(r.status(held), QString("ok"));
        QTRY_VERIFY(r.has(ahead, "run.queued"));
        QVERIFY(!r.service->isHeld(ahead)); // listed no more once it has its entry
        r.finishInLane(kRemote, 0);
        QTRY_COMPARE(r.status(going), QString("ok"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 2);
        QString prompt;
        r.service->onLaneThread(kRemote, [&] { prompt = r.fakeHere(kRemote)->submitted(r.fakeHere(kRemote)->jobs().at(1)).params.value("prompt").toString(); });
        QCOMPARE(prompt, QString("first"));
        r.finishInLane(kRemote, 1);
        QTRY_COMPARE(r.status(ahead), QString("ok"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 3);
        r.finishInLane(kRemote, 2);
        QTRY_COMPARE(r.status(waiting), QString("ok"));
    }

    // A Cancel on its way when the run is handed to its lane is applied behind it, not lost: the run ends cancelled and sends nothing.
    void aCancelThatComesBeforeTheHandOverIsNotLost() {
        Rig r;
        r.cancelAtHandOver = true; // the Cancel is made as the run is on its way: the local thread let it go, its lane has not got it
        const QString run = r.service->start(r.request(kRemote, "there", "A"));
        QTRY_COMPARE(r.status(run), QString("cancelled"));
        QCOMPARE(r.ends(run), 1);
        QCOMPARE(r.jobsInLane(kRemote).size(), 0);
        QCOMPARE(r.jobsHere(kRemote).size(), 0);
        QCOMPARE(r.folderStatus(run), QString("cancelled"));
    }

    // The window keeps a Cancel only for the runs that have not ended: Cancels of runs that are gone, however many, never push out the
    // Cancel of one that is on its way to its lane.
    void aCancelOnItsWayIsNotPushedOutByCancelsOfRunsThatAreGone() {
        Rig r;
        r.cancelAtHandOver = true;
        r.cancelsOfOthers = 400;
        const QString run = r.service->start(r.request(kRemote, "there", "A"));
        QTRY_COMPARE(r.status(run), QString("cancelled"));
        QCOMPARE(r.jobsInLane(kRemote).size(), 0);
    }

    // Two threads that make the thumbnail of one picture at once (each lane's thread makes its runs' thumbnails) each write their own file and
    // rename it: every answer is a picture that reads whole, and no half-written file is left in the folder.
    void twoThreadsMakingOneThumbnailNeverTearIt() {
        QTemporaryDir dir;
        const QString source = dir.filePath("big.png");
        QImage big(2400, 1800, QImage::Format_RGB32);
        for (int y = 0; y < big.height(); ++y)
            for (int x = 0; x < big.width(); ++x)
                big.setPixel(x, y, qRgb((x * 7 + y) & 255, (x ^ y) & 255, (x * y) & 255));
        QVERIFY(big.save(source, "PNG"));
        const QJsonObject handle{{"type", "image"}, {"path", source}, {"width", 2400}, {"height", 1800}};
        std::atomic<int> bad{0};
        for (int round = 0; round < 6; ++round) {
            const QString out = dir.filePath(QStringLiteral("thumbs-%1").arg(round));
            std::atomic<int> arrived{0};
            std::vector<std::thread> threads;
            for (int i = 0; i < 6; ++i)
                threads.emplace_back([&] {
                    ++arrived;
                    while (arrived.load() < 6) {
                    }
                    const QJsonObject thumbnail = runThumbnailOf(handle, out);
                    const QImage read(QUrl(thumbnail.value("url").toString()).toLocalFile());
                    if (thumbnail.isEmpty() || read.isNull() || read.width() != 512)
                        ++bad;
                });
            for (std::thread &thread : threads)
                thread.join();
            QCOMPARE(QDir(out).entryList(QDir::Files).size(), 1); // the thumbnail, and no temporary file of any thread
        }
        QCOMPARE(bad.load(), 0);
    }

    // Cancel reaches the run wherever it is: going in a lane, deferred, and each leaves the others as they are.
    void cancelEndsEachRunWhereverItIs() {
        Rig r;
        const QString local = r.service->start(r.request(kHere, "here", "A"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 1);
        const QString lane = r.service->start(r.request(kRemote, "there", "B"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1);
        const QString held = r.service->start(r.request(kRemote, "again", "A")); // tab A has a run going: this one waits for it
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        r.service->cancel(held);
        QTRY_COMPARE(r.status(held), QString("cancelled"));
        QVERIFY(!r.has(held, "run.queued"));
        r.service->cancel(lane);
        QTRY_COMPARE(r.status(lane), QString("cancelled"));
        QCOMPARE(r.status(local), QString()); // the local run is not the lane's cancel
        QCOMPARE(r.folderStatus(local), QString("running"));
        r.service->cancel(local);
        QTRY_COMPARE(r.status(local), QString("cancelled"));
        QCOMPARE(r.ends(held) + r.ends(lane) + r.ends(local), 3);
    }

    // Closing the window with a run in each lane ends both, without waiting for one after the other.
    void closingWithBothRunningEndsBoth() {
        Rig r;
        const QString local = r.service->start(r.request(kHere, "here", "A"));
        QTRY_COMPARE(r.jobsHere(kHere).size(), 1);
        const QString lane = r.service->start(r.request(kRemote, "there", "B"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1);
        const QString held = r.service->start(r.request(kRemote, "again", "A"));
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        // Each thread takes 1.5 s to wind down: closed side by side the service is gone in about that, one after the other in 3 s.
        r.windDownMs = 1500;
        QElapsedTimer timer;
        timer.start();
        r.service.reset();
        QVERIFY2(timer.elapsed() >= 1400, qPrintable(QString::number(timer.elapsed()))); // the cancels did take their time
        QVERIFY2(timer.elapsed() < 2800, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(r.folderStatus(local), QString("cancelled"));
        QCOMPARE(r.folderStatus(lane), QString("cancelled"));
        QCOMPARE(r.folderStatus(held), QString()); // never queued, so it never had a folder
        QVERIFY(Queue(r.dir.filePath("queue")).entries().isEmpty());
        const RunLane remote = instanceLane(kRemote, r.dir.filePath("queue"), r.dir.filePath("engine.lock"));
        QVERIFY(remote.queue().entries().isEmpty());
    }

    // A reload of the node types reaches the threads of the lanes, as well as the local one: each fills its registries again before its next run.
    void aReloadOfNodeTypesReachesEveryThread() {
        Rig r;
        const QString lane = r.service->start(r.request(kRemote, "there", "B"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 1);
        r.finishInLane(kRemote, 0);
        QTRY_COMPARE(r.status(lane), QString("ok"));
        QStringList threads;
        int before = 0, beforeLocal = 0;
        {
            std::lock_guard<std::mutex> lock(r.mutex);
            threads = r.fills.keys();
            before = r.fills.value(QStringLiteral("fugue-lane-1"));
            beforeLocal = r.fills.value(QStringLiteral("fugue-run"));
        }
        QVERIFY2(threads.contains("fugue-lane-1") && threads.contains("fugue-run"), qPrintable(threads.join(',')));
        r.service->reloadNodeTypes();
        const QString again = r.service->start(r.request(kRemote, "again", "B"));
        QTRY_COMPARE(r.jobsInLane(kRemote).size(), 2);
        r.finishInLane(kRemote, 1);
        QTRY_COMPARE(r.status(again), QString("ok"));
        std::lock_guard<std::mutex> lock(r.mutex);
        QVERIFY(r.fills.value(QStringLiteral("fugue-lane-1")) > before); // the lane's thread filled its registry again
        QVERIFY(r.fills.value(QStringLiteral("fugue-run")) > beforeLocal); // and the local one, which compiled the run
    }
};

QTEST_GUILESS_MAIN(TestRunLanes)
#include "test_run_lanes.moc"
