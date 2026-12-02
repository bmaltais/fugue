// Runs of two tabs at once in the window (spec 9.2, 9.8, 12.4, #849 slice 3): a tab whose nodes are all on one paired helper runs while
// another tab's run on this computer is held, and the window shows both as they are: each tab's own state, the pill and Cancel of the
// shown tab's run, a row for each in the Queue area with the lane it is in.
//
// Seam: the real window (Main.qml, offscreen) with CanvasRuns, RunService and the Queue area as main() makes them, keys and clicks on the
// window. Each thread of the service has its own FakeProvider for each instance (providers live where they were made), driven from the test; the
// remote instance is a paired helper at a private address that the code takes for another machine. Every folder is the test's.
//
// Pictures: FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>] [FUGUE_SHOT_RTL=1] saves the queue area and the pill with a
// run of this computer and a run on the helper going.

#include <QBuffer>
#include <QImage>
#include <QSignalSpy>
#include <QtTest>

#include <atomic>
#include <mutex>

#include "../test_shard.h"
#include "../window_grab.h"
#include "canvas_app.h"
#include "engine/fake_provider.h"
#include "engine/host_models.h"
#include "engine/queue.h"
#include "engine/run_folder.h"
#include "engine/run_lane_choice.h"
#include "run/canvas_runs.h"
#include "run/run_bar.h"
#include "run/run_queue.h"
#include "run/run_service.h"

using namespace canvas_test;
using fugue::CanvasRuns;
using fugue::FakeProvider;
using fugue::RunService;
using fugue::RunSetup;

namespace {

const QString kHere = QStringLiteral("This machine");
const QString kRemote = QStringLiteral("gx10");

QByteArray png() {
    QImage image(48, 36, QImage::Format_RGB32);
    image.fill(Qt::darkCyan);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

fugue::Description imageDescription() {
    fugue::OfferedModel model;
    model.handle = QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux"}};
    model.status = fugue::ModelStatus::Ready;
    fugue::CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    offer.models.append(model);
    fugue::Description description;
    description.engine = QStringLiteral("fake");
    description.capabilities.append(offer);
    return description;
}

// One Generate Image pinned to `pin`, shown by a Preview.
QByteArray chain(const QString &pin) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "provider": "%1", "inputs": {"prompt": "a cat", "seed": 5}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}}
  }},
  "layout": {"nodes": {"gen": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
})").arg(pin).toUtf8();
}

// Two chains, one on this computer and one on the helper, each with its own Preview: the whole graph is not on one host, and a run to
// one Preview is.
const QByteArray kBoth = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "here": {"type": "fugue/generate-image", "version": "1.0.0", "provider": "This machine", "inputs": {"prompt": "a cat", "seed": 5}},
    "showhere": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "here.image"}}},
    "there": {"type": "fugue/generate-image", "version": "1.0.0", "provider": "gx10", "inputs": {"prompt": "a dog", "seed": 6}},
    "showthere": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "there.image"}}}
  }},
  "layout": {"nodes": {"here": {"pos": [0, 0]}, "showhere": {"pos": [300, 0]}, "there": {"pos": [0, 300]}, "showthere": {"pos": [300, 300]}}}
})";

struct LaneApp {
    App app;
    std::mutex mutex;
    std::atomic<int> windDownMs{0}; // how long each run thread takes at shutdown
    QHash<QString, std::shared_ptr<FakeProvider>> fakes; // by thread and instance
    std::unique_ptr<fugue::HostModelCache> kept;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;
    std::unique_ptr<fugue::RunBar> bar;
    std::unique_ptr<fugue::RunQueue> queue;

    explicit LaneApp(const QByteArray &graph, const Look &look = {}) : app(load(graph), {}, look) {
        RunSetup setup;
        setup.addNodeTypes = [](fugue::Registry &registry) { fugue::nodes::addBuiltinNodeTypes(registry); };
        setup.addKernels = [](fugue::Kernels &kernels) { fugue::nodes::addBuiltinKernels(kernels); };
        auto *self = this;
        setup.registerProviders = [self](fugue::Registry &registry) {
            fugue::ProviderInstance here;
            here.name = kHere;
            here.type = QStringLiteral("fake");
            fugue::ProviderInstance remote;
            remote.name = kRemote;
            remote.type = QStringLiteral("fugue-helper");
            remote.address = QStringLiteral("http://192.168.1.77:8787");
            return registry.setProviders({fugue::ProviderEntry{here, self->fakeHere(kHere)}, fugue::ProviderEntry{remote, self->fakeHere(kRemote)}});
        };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.consentPath = root + "/remote-consent.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        setup.duringShutdown = [self] { QThread::msleep(self->windDownMs.load()); };
        kept = std::make_unique<fugue::HostModelCache>(root + "/host_models");
        kept->setResultsRoot(setup.cacheRoot);
        setup.hostModels = kept.get();
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        app.runs = runs.get();
        bar = std::make_unique<fugue::RunBar>(runs.get(), root + "/run-bar.json", &app.chrome);
        queue = std::make_unique<fugue::RunQueue>(fugue::RunQueuePaths{root + "/runs", root + "/queue", root + "/engine.lock"}, service.get());
        app.runBar = bar.get();
        app.runQueue = queue.get();
    }
    ~LaneApp() { close(); }
    void close() {
        if (!service)
            return;
        qDeleteAll(app.engine.rootObjects());
        queue.reset();
        bar.reset();
        runs.reset();
        service.reset();
    }

    std::shared_ptr<FakeProvider> fakeHere(const QString &instance) {
        std::lock_guard<std::mutex> lock(mutex);
        std::shared_ptr<FakeProvider> &fake = fakes[QThread::currentThread()->objectName() + QLatin1Char('/') + instance];
        if (!fake)
            fake = std::make_shared<FakeProvider>(imageDescription());
        return fake;
    }
    // The jobs of `instance` where its run goes: the local thread, or its lane's.
    QStringList jobs(const QString &instance, bool inLane) {
        QStringList list;
        const auto read = [&] { list = fakeHere(instance)->jobs(); };
        if (inLane)
            service->onLaneThread(instance, read);
        else
            service->onRunThread(read);
        return list;
    }
    void onFake(const QString &instance, bool inLane, const std::function<void(FakeProvider &)> &call) {
        const auto work = [&] { call(*fakeHere(instance)); };
        if (inLane)
            service->onLaneThread(instance, work);
        else
            service->onRunThread(work);
    }

    QString idOf(int tab) const { return app.workflows.tabs().value(tab).toMap().value("id").toString(); }
    QString stateOf(int tab) const { return runs->tabStates().value(idOf(tab)).toString(); }
    void openTab(const QByteArray &graph) { QVERIFY(app.workflows.openText(QString::fromUtf8(graph))); }
    QQuickItem *named(const QString &name) const {
        QQuickItem *root = app.window->contentItem();
        while (root->parentItem())
            root = root->parentItem();
        return item(root, name);
    }
    QString pill() const {
        QQuickItem *text = named("runPillText");
        return text ? text->property("text").toString() : QString();
    }
    QString pillCount() const {
        QQuickItem *text = named("runPillCount");
        return text && text->isVisible() ? text->property("text").toString() : QString();
    }
    QVariantMap rowOf(const QString &run) const {
        for (const QVariant &row : queue->entries())
            if (row.toMap().value("run") == run)
                return row.toMap();
        return {};
    }
    void click(QQuickItem *target) const {
        QVERIFY(target);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, target->mapToScene(QPointF(target->width() / 2, target->height() / 2)).toPoint());
    }
};

} // namespace

class TestCanvasRunLanes : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { fugue::setThisComputerForTest([](const QString &) { return false; }); }
    void cleanupTestCase() { fugue::setThisComputerForTest({}); }

    // The criterion of the slice: the run of tab B, on the helper, starts and ends while tab A's run on this computer is held; the window
    // shows each as it is (the tab strip's state, the pill of the tab shown, a row of each in the queue, the lane of each).
    void aLaneRunOfOneTabStartsAndEndsWhileTheOtherTabsLocalRunIsHeld() {
        LaneApp r(chain(kHere));
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        const QString local = r.runs->runs().first();
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1); // in its lane, while the local job is held
        const QString lane = r.runs->runs().last();
        QTRY_COMPARE(r.stateOf(1), QString("running"));
        QCOMPARE(r.stateOf(0), QString("running"));
        QCOMPARE(r.runs->count(), 2);
        QCOMPARE(r.runs->otherRuns(), 1);
        QTRY_VERIFY(r.runs->running()); // run.started comes from the lane's thread, queued: it can be behind the job

        // Each run's progress is its own: the same node path in both tabs, and the pill is of the tab shown.
        r.onFake(kRemote, true, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.25, "sampling"); });
        r.onFake(kHere, false, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.75, "sampling"); });
        QTRY_COMPARE(r.runs->progress(), 0.25); // tab B is shown: its lane run's
        QTRY_VERIFY(r.pill().contains("25%"));
        QCOMPARE(r.pillCount(), QString("2 runs"));
        r.app.workflows.setCurrent(0);
        QTRY_COMPARE(r.runs->progress(), 0.75); // tab A: its own, never the other's
        QTRY_VERIFY(r.pill().contains("75%"));
        QCOMPARE(r.runs->pillRunId(), local);

        // The queue lists both, each at the head of its own lane.
        r.queue->refresh();
        QCOMPARE(r.queue->count(), 2);
        QCOMPARE(r.queue->laneCount(), 2);
        QCOMPARE(r.rowOf(local).value("lane").toString(), QString("local"));
        QCOMPARE(r.rowOf(lane).value("lane").toString(), kRemote);
        QCOMPARE(r.rowOf(local).value("position").toInt(), 0);
        QCOMPARE(r.rowOf(lane).value("position").toInt(), 0);

        // The lane run ends while the local one goes on.
        r.onFake(kRemote, true, [&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png()}}); });
        QTRY_COMPARE(r.stateOf(1), QString("done"));
        QCOMPARE(r.stateOf(0), QString("running"));
        QCOMPARE(r.runs->count(), 1);
        QTRY_COMPARE(r.queue->count(), 1);
        QCOMPARE(r.queue->laneCount(), 1);
        QVERIFY(r.pill().contains("75%")); // still tab A's
        r.onFake(kHere, false, [&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png()}}); });
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Two runs of one tab never go at once, whatever their lanes: a run to the helper's Preview waits, unqueued, for the run of this
    // computer to end, and goes after it. Cancel takes the tab's going run first, then the one that waits.
    void twoRunsOfOneTabNeverOverlapAndCancelTakesThemInOrder() {
        LaneApp r(kBoth);
        QVERIFY(r.app.open());
        QVERIFY(r.app.canvas);
        r.app.model.select({"showhere"}); // Run to here on the Preview of the local chain
        QVERIFY(!r.runs->runToSelected().isEmpty());
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.model.select({"showthere"});
        QVERIFY(!r.runs->runToSelected().isEmpty()); // all on the helper: a lane run, but its tab has a run going
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        QVERIFY(r.service->laneThreads().isEmpty());
        QCOMPARE(r.runs->count(), 2);
        QCOMPARE(r.stateOf(0), QString("running"));
        QCOMPARE(r.pillCount(), QString("1 of 2"));
        const QString held = r.runs->runs().last();
        QTRY_COMPARE(r.queue->count(), 2); // the one that waits has no queue entry, and the Queue area lists it all the same

        r.runs->cancel(); // the tab's run going
        QTRY_COMPARE(r.service->deferredRuns(), 0); // and the one that waited goes now, in its lane
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        QCOMPARE(r.runs->count(), 1);
        QCOMPARE(r.runs->runs().first(), held);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        QCOMPARE(r.jobs(kHere, false).size(), 1);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Cancel on each tab ends that tab's own run: the toolbar's button is of the tab shown.
    void cancelOnEachTabCancelsItsOwnRun() {
        LaneApp r(chain(kHere));
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        const QString local = r.runs->runs().first(), lane = r.runs->runs().last();
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QTRY_VERIFY(r.named("runCancelButton")->isEnabled());
        r.app.commands.setHandler("run.cancel", [] {}); // the toolbar's own button, not the command (another surface's)
        r.click(r.named("runCancelButton")); // tab B is shown
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toString(), lane);
        QCOMPARE(finished.first().at(1).toString(), QString("cancelled"));
        QCOMPARE(r.stateOf(0), QString("running")); // the local run was not it
        QCOMPARE(r.runs->count(), 1);
        r.app.workflows.setCurrent(0);
        QTRY_VERIFY(r.named("runCancelButton")->isEnabled());
        r.click(r.named("runCancelButton"));
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(0).toString(), local);
        QCOMPARE(finished.last().at(1).toString(), QString("cancelled"));
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The pill is of the shown tab's run, so a tab switch changes what it says: running, the other runs, the node and the progress each tell
    // their bindings (the pill, the progress bar in the title bar) that they are another's now.
    void aTabSwitchTellsWhatThePillReads() {
        LaneApp r(chain(kHere));
        r.openTab(chain(kHere));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.onFake(kHere, false, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.75, "sampling"); });
        QTRY_COMPARE(r.runs->progress(), 0.75);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start")); // behind the first, in the same lane: it waits
        QTRY_COMPARE(r.runs->count(), 2);
        QTRY_VERIFY(r.pill().contains("Waiting")); // tab B: its run waits, and the other tab's progress is not its own
        QVERIFY(!r.runs->running());
        QCOMPARE(r.runs->progress(), -1.0);
        QCOMPARE(r.runs->otherRuns(), 1);

        QSignalSpy changed(r.runs.get(), &CanvasRuns::changed);
        QSignalSpy progressChanged(r.runs.get(), &CanvasRuns::progressChanged);
        r.app.workflows.setCurrent(0); // to the tab whose run goes
        QVERIFY(changed.count() >= 1);
        QVERIFY(progressChanged.count() >= 1);
        QVERIFY(r.runs->running());
        QCOMPARE(r.runs->progress(), 0.75);
        QCOMPARE(r.runs->otherRuns(), 1);
        QTRY_VERIFY(r.pill().contains("75%")); // the pill's binding read it again
        QVERIFY(!r.pill().contains("Waiting"));

        changed.clear();
        progressChanged.clear();
        r.app.workflows.setCurrent(1); // and back
        QVERIFY(changed.count() >= 1);
        QVERIFY(progressChanged.count() >= 1);
        QTRY_VERIFY(r.pill().contains("Waiting"));
        QVERIFY(!r.pill().contains("75%"));
        r.runs->cancel();
        r.app.workflows.setCurrent(0);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A run held back for the tab's earlier run has no queue entry, but it is waiting: the Queue area lists it behind its lane's rows and says
    // why, Run first and Cancel work on it, and it counts for what asks whether a run is queued (RunQueue.count).
    void aHeldRunIsInTheQueueAreaAndCancelAndRunFirstWorkOnIt() {
        LaneApp r(kBoth);
        QVERIFY(r.app.open());
        QVERIFY(r.app.canvas);
        r.app.model.select({"showhere"});
        QVERIFY(!r.runs->runToSelected().isEmpty());
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.model.select({"showthere"});
        QVERIFY(!r.runs->runToSelected().isEmpty()); // held: the tab's run goes on this computer
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        const QString held = r.runs->runs().last();
        QTRY_COMPARE(r.queue->count(), 2); // the going run and the held one
        QCOMPARE(r.queue->laneCount(), 2);
        const QVariantMap row = r.rowOf(held);
        QVERIFY(row.value("held").toBool());
        QCOMPARE(row.value("status").toString(), QString("waiting"));
        QCOMPARE(row.value("lane").toString(), kRemote);
        QCOMPARE(row.value("position").toInt(), 1);
        QVERIFY(!r.rowOf(r.runs->runs().first()).value("held").toBool());

        r.app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(r.named("queueArea") && r.named("queueArea")->isVisible());
        QQuickItem *entry = nullptr;
        QTRY_VERIFY(entry = r.named("queueEntry-" + held));
        QQuickItem *detail = entry->findChild<QQuickItem *>("queueDetail");
        QVERIFY(detail);
        QVERIFY2(detail->property("text").toString().startsWith("gx10 · After this tab's run"), qPrintable(detail->property("text").toString()));

        QVERIFY(r.queue->moveToFront(held)); // a held run is asked to go first
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.click(r.named("queueCancel-" + held)); // the row's own button
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toString(), held);
        QCOMPARE(finished.first().at(1).toString(), QString("cancelled"));
        QCOMPARE(r.service->deferredRuns(), 0);
        QTRY_COMPARE(r.queue->count(), 1);
        QVERIFY(!r.rowOf(held).value("held").toBool()); // gone from the rows
        QVERIFY(r.rowOf(held).isEmpty());
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The tab with no run of its own shows the first run going in the window, and a tab whose run only waits shows that it waits.
    void aTabWithoutARunShowsTheFirstGoingRunAndATabThatWaitsSaysSo() {
        LaneApp r(chain(kHere));
        r.openTab(chain(kRemote));
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.onFake(kHere, false, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.5, "sampling"); });
        r.app.workflows.setCurrent(2); // a tab that has no run: the window's going run is what the pill shows
        QTRY_VERIFY(r.pill().contains("50%"));
        QCOMPARE(r.runs->pillRunId(), r.runs->runs().first());
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start")); // a lane run: goes at once, beside the other
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        QTRY_VERIFY(r.pill().contains("Running")); // run.started comes from the lane's thread, queued: it can be behind the job
        QVERIFY(!r.pill().contains("50%")); // tab B's, not tab A's
        QVERIFY(r.runs->running());
        r.runs->cancel();
        r.app.workflows.setCurrent(0);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // The Queue area names a row's lane once more than one lane has a row, and never when only one has: positions are each lane's own.
    void theQueueAreaNamesTheLaneOfEachRowOnlyWhenTwoLanesHaveRows() {
        LaneApp r(chain(kHere));
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        const QString local = r.runs->runs().first(), lane = r.runs->runs().last();
        QVERIFY(r.app.commands.run("run.start")); // tab B again: waits in its own lane, at position 1 of it
        QTRY_COMPARE(r.runs->count(), 3);
        const QString behind = r.runs->runs().last();
        r.app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(r.named("queueArea") && r.named("queueArea")->isVisible());
        const auto detail = [&](const QString &run) {
            QQuickItem *row = r.named("queueEntry-" + run);
            QQuickItem *text = row ? row->findChild<QQuickItem *>("queueDetail") : nullptr;
            return text ? text->property("text").toString() : QString();
        };
        QTRY_VERIFY(detail(behind).startsWith("gx10 · Waiting"));
        QVERIFY2(detail(local).startsWith("This computer · "), qPrintable(detail(local)));
        QVERIFY2(detail(lane).startsWith("gx10 · "), qPrintable(detail(lane)));
        QCOMPARE(r.rowOf(behind).value("position").toInt(), 1); // the lane's first waiting run, though the local lane has none waiting
        QCOMPARE(r.rowOf(behind).value("lane").toString(), kRemote);
        // The lane has gone: one lane has rows, and the rows do not name it.
        r.app.workflows.setCurrent(1);
        r.runs->cancel(); // the lane's going run; the one behind it goes
        QTRY_COMPARE(r.runs->pillRunId(), behind);
        r.runs->cancel();
        QTRY_COMPARE(r.runs->count(), 1);
        QTRY_COMPARE(r.queue->laneCount(), 1);
        QTRY_VERIFY(!detail(local).contains("This computer"));
        QVERIFY(!detail(local).isEmpty());
        r.app.workflows.setCurrent(0);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Closing the window with a run in each lane ends both, and the folders say so.
    void closingTheWindowWithBothRunningEndsBoth() {
        LaneApp r(chain(kHere));
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        const QString local = r.runs->runs().first(), lane = r.runs->runs().last();
        const QString runs = r.app.dir.path() + "/runs";
        QCOMPARE(fugue::RunFolder::open(runs, local)->status(), fugue::RunStatus::Running);
        QCOMPARE(fugue::RunFolder::open(runs, lane)->status(), fugue::RunStatus::Running);
        // Each thread takes 1.5 s to wind down: closed side by side the window is closed in about that, one after the other in 3 s.
        r.windDownMs = 1500;
        QElapsedTimer timer;
        timer.start();
        r.close();
        QVERIFY2(timer.elapsed() >= 1400, qPrintable(QString::number(timer.elapsed()))); // the cancels did take their time
        QVERIFY2(timer.elapsed() < 2800, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(fugue::RunFolder::open(runs, local)->status(), fugue::RunStatus::Cancelled);
        QCOMPARE(fugue::RunFolder::open(runs, lane)->status(), fugue::RunStatus::Cancelled);
    }

    // The pictures: the queue area and the pill with a run of this computer and a run on the helper going (FUGUE_SHOT_DIR).
    void thePictureOfTheQueueAndThePillWithTwoLanes() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("FUGUE_SHOT_DIR names the folder for the pictures");
        const QString themeName = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG");
        LaneApp r(chain(kHere), Look{themeName, 12});
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        r.onFake(kRemote, true, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.4, "sampling"); });
        r.onFake(kHere, false, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.7, "sampling"); });
        r.app.key(Qt::Key_Q, Qt::AltModifier); // the queue area
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = r.named("queueArea")) && area->isVisible());
        QTRY_COMPARE(r.queue->laneCount(), 2);
        QTRY_VERIFY(r.pill().contains("40%"));
        QTRY_VERIFY(r.named("queueEntry-" + r.runs->runs().first()));
        QTest::qWait(1200); // the rows read the going runs' nodes and progress once a second
        QDir().mkpath(out);
        QVERIFY(test_support::grab(r.app.window).save(out + "/queue-two-lanes-" + themeName + (tag.isEmpty() ? QString() : "-" + tag) + ".png"));
        r.runs->cancel();
        r.app.workflows.setCurrent(0);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // The pictures: the same, with a run held for its tab's earlier run as well (FUGUE_SHOT_DIR, #849).
    void thePictureOfTheQueueAreaWithAHeldRun() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("FUGUE_SHOT_DIR names the folder for the pictures");
        const QString themeName = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG");
        LaneApp r(kBoth, Look{themeName, 12});
        r.openTab(chain(kRemote));
        QVERIFY(r.app.open());
        r.app.workflows.setCurrent(0);
        r.app.model.select({"showhere"});
        QVERIFY(!r.runs->runToSelected().isEmpty());
        QTRY_COMPARE(r.jobs(kHere, false).size(), 1);
        r.app.model.select({"showthere"});
        QVERIFY(!r.runs->runToSelected().isEmpty()); // held for the tab's earlier run
        QTRY_COMPARE(r.service->deferredRuns(), 1);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.app.commands.run("run.start")); // the other tab's run in the lane
        QTRY_COMPARE(r.jobs(kRemote, true).size(), 1);
        r.onFake(kRemote, true, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.4, "sampling"); });
        r.onFake(kHere, false, [&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.7, "sampling"); });
        r.app.key(Qt::Key_Q, Qt::AltModifier);
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = r.named("queueArea")) && area->isVisible());
        QTRY_COMPARE(r.queue->count(), 3);
        QTRY_VERIFY(r.named("queueEntry-" + r.runs->runs().first()));
        QTest::qWait(1200);
        QDir().mkpath(out);
        QVERIFY(test_support::grab(r.app.window).save(out + "/queue-held-" + themeName + (tag.isEmpty() ? QString() : "-" + tag) + ".png"));
        r.runs->cancel();
        r.app.workflows.setCurrent(0);
        for (int i = 0; i < 20 && r.runs->busy(); ++i) { // the tab's going run, then the held one
            r.runs->cancel();
            QTest::qWait(250);
        }
        QTRY_VERIFY(!r.runs->busy());
    }
};

FUGUE_TEST_MAIN(TestCanvasRunLanes, QGuiApplication)
#include "test_canvas_run_lanes.moc"
