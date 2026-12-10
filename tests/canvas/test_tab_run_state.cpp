// The run state of the workflow tabs (#841): CanvasRuns::tabStates says which open workflow is running, waiting for a pick, done or
// failed, from the run events of any tab, shown or not. Done and failed clear when the tab is viewed; a closed tab keeps nothing.
// Offscreen, real runs of fast graphs; the one that must still be going is held by a node of the test's own.

#include <QGuiApplication>
#include <QAccessible>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QtTest>

#include <atomic>
#include <memory>

#include "canvas_app.h"
#include "../test_paths.h"
#include "../test_shard.h"
#include "engine/fake_provider.h"
#include "engine/node_kernel.h"
#include "engine/pack_loader.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

using namespace canvas_test;
using fugue::CanvasRuns;
using fugue::RunService;
using fugue::RunSetup;

namespace {

std::atomic<bool> g_release{false};

// A node that makes no answer until the test lets it go (or ten seconds pass): the run that is going on.
class Hold : public fugue::NodeKernel {
public:
    fugue::Result<fugue::Values> run(const fugue::NodeContext &) override {
        for (int i = 0; i < 1000 && !g_release.load(); ++i)
            QThread::msleep(10);
        return fugue::Values{{"out", fugue::Value(QStringLiteral("held"))}};
    }
};

void addHoldType(fugue::Registry &registry) {
    const fugue::Errors errors = registry.addManifest(QJsonDocument::fromJson(
        R"({"manifest": 1, "id": "fugue/test-hold", "version": "1.0.0", "name": "Hold", "runtime": {"kind": "builtin"},
            "inputs": [], "outputs": [{"name": "out", "type": "text"}]})").object());
    Q_ASSERT(errors.isEmpty());
}

struct RunApp {
    App app;
    std::shared_ptr<fugue::FakeProvider> fake;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;

    explicit RunApp(const QByteArray &graph) : app(load(graph)) {
        RunSetup setup;
        addHoldType(app.registry);
        setup.addNodeTypes = [](fugue::Registry &registry) {
            fugue::nodes::addBuiltinNodeTypes(registry);
            fugue::loadInstalledPacks(registry);
            addHoldType(registry);
        };
        setup.addKernels = [](fugue::Kernels &kernels) {
            fugue::nodes::addBuiltinKernels(kernels);
            kernels.add("fugue/test-hold", std::make_shared<Hold>());
        };
        auto *self = this;
        setup.registerProviders = [self](fugue::Registry &registry) {
            if (!self->fake)
                self->fake = std::make_shared<fugue::FakeProvider>(fugue::Description{});
            fugue::ProviderInstance instance;
            instance.name = QStringLiteral("This machine");
            instance.type = QStringLiteral("fake");
            return registry.setProviders({fugue::ProviderEntry{instance, self->fake}});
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
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        app.runs = runs.get();
    }
    ~RunApp() {
        g_release.store(true);
        qDeleteAll(app.engine.rootObjects());
        runs.reset();
        service.reset();
    }
    QString idOf(int tab) const { return app.workflows.tabs().value(tab).toMap().value("id").toString(); }
    QString stateOf(int tab) const { return runs->tabStates().value(idOf(tab)).toString(); }
    // Opens `graph` in a new tab, which is shown.
    void openTab(const QByteArray &graph) { QVERIFY(app.workflows.openText(QString::fromUtf8(graph))); }
};

const QByteArray kDone = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
})";

// A formula that does not parse: the run fails at it.
const QByteArray kFailed = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "loose": {"type": "fugue/expression", "version": "1.0.0", "inputs": {"formula": "1 +"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "loose.number"}}}
  }},
  "layout": {"nodes": {"loose": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
})";

// Ends at the Pause and waits for a pick.
const QByteArray kWaiting = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "wait": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "wait.value"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "wait": {"pos": [300, 0]}, "show": {"pos": [600, 0]}}}
})";

const QByteArray kHeld = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "hold": {"type": "fugue/test-hold", "version": "1.0.0"},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "hold.out"}}}
  }},
  "layout": {"nodes": {"hold": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
})";

// Two Pause nodes side by side, the right one first in the file: the run waits at both.
const QByteArray kTwoWaiting = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "late": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}},
    "early": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "late": {"pos": [900, 0], "title": "Second look"}, "early": {"pos": [400, 0], "title": "First look"}}}
})";

} // namespace

class TestTabRunState : public QObject {
    Q_OBJECT

    // Starts the held graph as a batch of `batch` runs and returns their ids (run.queued is said at the start), with tab 1 then shown:
    // the test ends each run itself with a run.done of its own, before the real ones, which are held, can.
    static QStringList startBatch(RunApp &r, int batch, const QByteArray &) {
        auto ids = std::make_shared<QStringList>();
        const auto link = QObject::connect(r.service.get(), &RunService::event, r.service.get(), [ids](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                ids->append(run);
        });
        r.runs->setBatch(batch);
        r.runs->start();
        r.app.workflows.newWorkflow();
        QElapsedTimer waited;
        waited.start();
        while (ids->size() < batch && waited.elapsed() < 5000)
            QTest::qWait(10);
        QObject::disconnect(link);
        return *ids;
    }
    static void finish(RunApp &r, const QString &run, const QString &status, const QJsonArray &errors = {}) {
        emit r.service->event(run, QJsonObject{{"event", "run.started"}});
        emit r.service->event(run, QJsonObject{{"event", "run.done"}, {"status", status}, {"errors", errors}});
    }

private slots:
    void init() { g_release.store(false); }

    // The run starts in tab 0 and tab 1 is shown at once, before any event is handled: every event is a background tab's.
    void aBackgroundRunShowsRunningThenDoneAndViewingClearsDone() {
        RunApp r(kDone);
        QVERIFY(!r.runs->start().isEmpty());
        QCOMPARE(r.stateOf(0), QStringLiteral("running"));
        r.app.workflows.newWorkflow();
        QCOMPARE(r.app.workflows.current(), 1);
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("done"));
        QVERIFY(r.runs->tabStates().value(r.idOf(1)).toString().isEmpty());
        QCOMPARE(r.runs->tabTip(r.idOf(0)), QStringLiteral("Done"));
        QSignalSpy changed(r.runs.get(), &CanvasRuns::tabStatesChanged);
        r.app.workflows.setCurrent(0); // viewed
        QVERIFY(r.stateOf(0).isEmpty());
        QCOMPARE(changed.size(), 1);
        r.app.workflows.setCurrent(1);
        QVERIFY(r.stateOf(0).isEmpty()); // and it does not come back
    }

    void aRunThatEndsInTheShownTabLeavesNoMark() {
        RunApp r(kDone);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(r.runs->tabStates().isEmpty());
    }

    void aFailedRunShowsFailedWithItsFirstErrorAndOpensOnIt() {
        RunApp r(kFailed);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("failed"));
        QVERIFY(r.runs->tabTip(r.idOf(0)).startsWith(QStringLiteral("Failed: ")));
        r.app.workflows.setCurrent(0);
        r.runs->revealFailure();
        QCOMPARE(r.app.model.selectedIds(), QStringList{"loose"});
        QVERIFY(r.runs->tabStates().isEmpty());
    }

    void aRunPausedForAPickShowsWaitingUntilItContinues() {
        RunApp r(kWaiting);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("waiting"));
        QCOMPARE(r.runs->tabTip(r.idOf(0)), QStringLiteral("Waiting for your pick"));
        // Waiting is not a thing to be viewed away: the pick is still wanted.
        r.app.workflows.setCurrent(0);
        QCOMPARE(r.stateOf(0), QStringLiteral("waiting"));
    }

    // A document replaced in the shown tab takes its waiting nodes with it: the mark must not come back when the tab goes to the background.
    void aReplacedDocumentLeavesNoWaitingMark() {
        RunApp r(kWaiting);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("waiting"));
        r.app.workflows.setCurrent(0);
        r.app.model.setDocument(load(kDone));
        r.app.workflows.setCurrent(1);
        QVERIFY(r.stateOf(0).isEmpty());
    }

    // A batch queues its runs at once and each one ends here: a failure stays, whatever the later runs do.
    void aBatchsFailedRunStaysFailedWhateverTheLaterOnesDo() {
        RunApp r(kHeld);
        const QStringList ids = startBatch(r, 3, kHeld);
        QVERIFY(ids.size() == 3);
        QCOMPARE(r.stateOf(0), QStringLiteral("running"));
        finish(r, ids[0], "failed");
        QCOMPARE(r.stateOf(0), QStringLiteral("running")); // two are still queued
        finish(r, ids[1], "ok");
        finish(r, ids[2], "cancelled");
        QCOMPARE(r.stateOf(0), QStringLiteral("failed"));
    }

    void aBatchThatAllSucceedsIsDoneAndACancelledLastRunLeavesTheMark() {
        RunApp r(kHeld);
        QStringList ids = startBatch(r, 2, kHeld);
        QVERIFY(ids.size() == 2);
        finish(r, ids[0], "ok");
        finish(r, ids[1], "cancelled");
        QCOMPARE(r.stateOf(0), QStringLiteral("done"));
    }

    // A Continue that fails before its node leaves the node waiting: the unseen failure shows first, then the wait.
    void aFailureNotYetSeenShowsBeforeAPauseThatStillWaits() {
        RunApp r(kWaiting);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("waiting"));
        r.app.workflows.setCurrent(0);
        const QString id = r.runs->continueNode("wait");
        QVERIFY(!id.isEmpty());
        r.app.workflows.setCurrent(1);
        finish(r, id, "failed");
        QCOMPARE(r.stateOf(0), QStringLiteral("failed"));
        r.app.workflows.setCurrent(0); // seen
        QCOMPARE(r.stateOf(0), QStringLiteral("waiting"));
    }

    void deletingThePauseTakesTheWaitingMarkAway() {
        RunApp r(kWaiting);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.stateOf(0), QStringLiteral("waiting")); // the shown tab's too
        r.app.model.select({"wait"});
        r.app.model.deleteSelection();
        QSignalSpy applied(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_VERIFY(applied.size() > 0);
        QVERIFY(r.stateOf(0).isEmpty());
    }

    // An error's text is not ours: the tooltip's words are one line, and bounded.
    void aFailureTooltipIsOneBoundedLineOfTheErrorsText() {
        RunApp r(kHeld);
        const QStringList ids = startBatch(r, 1, kHeld);
        QVERIFY(ids.size() == 1);
        const QString nasty = QStringLiteral("<img src=\"http://x/\">\n") + QString(400, QLatin1Char('a'));
        finish(r, ids[0], "failed", QJsonArray{QJsonObject{{"node", "hold"}, {"code", "x"}, {"message", nasty}}});
        const QString tip = r.runs->tabTip(r.idOf(0));
        QVERIFY(tip.startsWith(QStringLiteral("Failed: ")));
        QVERIFY(!tip.contains(QLatin1Char('\n')));
        QVERIFY(tip.size() <= 8 + 160);
    }

    // A run not begun (queued behind another) has the running mark, and its words say it waits.
    void aQueuedRunIsRunningWithTheWordsWaitingInTheQueue() {
        RunApp r(kHeld);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QCOMPARE(r.stateOf(0), QStringLiteral("running"));
        QCOMPARE(r.runs->tabTip(r.idOf(0)), QStringLiteral("Waiting in the queue"));
        QTRY_VERIFY(r.runs->tabTip(r.idOf(0)).startsWith(QStringLiteral("Running")));
    }

    // A person's click on a failed tab opens it on the failing node.
    void aClickOnAFailedTabShowsItAndSelectsTheFailedNode() {
        RunApp r(kFailed);
        QVERIFY(r.app.open());
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("failed"));
        QQuickItem *tab = nullptr;
        QTRY_VERIFY((tab = item(r.app.window->contentItem(), "tab-0")));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, tab->mapToScene(QPointF(tab->width() / 2, tab->height() / 2)).toPoint());
        QTRY_COMPARE(r.app.workflows.current(), 0);
        QCOMPARE(r.app.model.selectedIds(), QStringList{"loose"});
        QVERIFY(r.stateOf(0).isEmpty());
    }

    void aTabClosedMidRunKeepsNoStateAfterTheRunEnds() {
        RunApp r(kHeld);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("running"));
        r.app.workflows.closeTab(0);
        QCOMPARE(r.app.workflows.count(), 1);
        QVERIFY(r.runs->tabStates().isEmpty());
        g_release.store(true);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(r.runs->tabStates().isEmpty());
    }

    // Two tabs' runs do not mix: each tab has its own state.
    void eachTabHasItsOwnState() {
        RunApp r(kWaiting);
        QVERIFY(!r.runs->start().isEmpty());
        r.openTab(kDone);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("waiting"));
        QTRY_COMPARE(r.stateOf(1), QStringLiteral("done"));
    }

    // The strip says it in the tab's accessible name and shows the mark; the title reads "Untitled, running".
    void theTabsNameCarriesTheStateAndTheMarkShows() {
        RunApp r(kHeld);
        QVERIFY(r.app.open());
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow();
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("running"));
        QQuickItem *tab = nullptr;
        QTRY_VERIFY((tab = item(r.app.window->contentItem(), "tab-0")));
        const auto nameOf = [&](QQuickItem *from) {
            QQuickItem *title = item(from, "tabTitle");
            QAccessibleInterface *face = title ? QAccessible::queryAccessibleInterface(title) : nullptr;
            return face ? face->text(QAccessible::Name) : QString();
        };
        QCOMPARE(nameOf(tab), QStringLiteral("Untitled, running"));
        QQuickItem *mark = item(tab, "tabRunMark");
        QVERIFY(mark && mark->isVisible());
        g_release.store(true);
        QTRY_COMPARE(r.stateOf(0), QStringLiteral("done"));
        // Done is exactly opaque, wherever the running mark's breath stopped; the tooltip's words follow the state.
        QTRY_COMPARE(mark->opacity(), 1.0);
        QCOMPARE(tab->property("runTip").toString(), QStringLiteral("Done"));
        QTRY_COMPARE(nameOf(tab), QStringLiteral("Untitled, done"));
        r.app.workflows.setCurrent(0);
        QTRY_COMPARE(nameOf(item(r.app.window->contentItem(), "tab-0")), QStringLiteral("Untitled"));
        QVERIFY(!item(item(r.app.window->contentItem(), "tab-0"), "tabRunMark")->isVisible());
    }

    // The run pill's list and order (#1129): every waiting node of the shown tab, left to right, and a click walks them, round again.
    void theWaitingNodesAreListedLeftToRightAndGoToWalksThem() {
        RunApp r(kTwoWaiting);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(r.runs->waitingNodes().isEmpty());
        QVERIFY(!r.runs->goToWaiting());
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_COMPARE(finished.size(), 1);
        const QVariantList nodes = r.runs->waitingNodes();
        QCOMPARE(nodes.size(), 2);
        QCOMPARE(r.runs->waitingCount(), 2);
        QCOMPARE(nodes.at(0).toMap().value("node").toString(), QStringLiteral("early"));
        QCOMPARE(nodes.at(0).toMap().value("title").toString(), QStringLiteral("First look"));
        QCOMPARE(nodes.at(1).toMap().value("node").toString(), QStringLiteral("late"));
        QVERIFY(r.runs->goToWaiting());
        QCOMPARE(r.app.model.selectedIds(), QStringList{"early"});
        QVERIFY(r.runs->goToWaiting());
        QCOMPARE(r.app.model.selectedIds(), QStringList{"late"});
        QVERIFY(r.runs->goToWaiting());
        QCOMPARE(r.app.model.selectedIds(), QStringList{"early"});
        // Answering one takes it from the list.
        QVERIFY(!r.runs->continueNode("early").isEmpty());
        QTRY_COMPARE(r.runs->waitingNodes().size(), 1);
        QCOMPARE(r.runs->waitingNodes().at(0).toMap().value("node").toString(), QStringLiteral("late"));
    }

    // The window's alert (#1129) is asked for when a node starts to wait, on any tab, once per node; a run that waits for nothing asks for none.
    void aNodeStartingToWaitSaysSoOncePerNodeAndAPlainRunDoesNot() {
        {
            RunApp r(kDone);
            QSignalSpy started(r.runs.get(), &CanvasRuns::waitingStarted);
            QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
            QVERIFY(!r.runs->start().isEmpty());
            QTRY_COMPARE(finished.size(), 1);
            QCOMPARE(started.size(), 0);
        }
        RunApp r(kTwoWaiting);
        QSignalSpy started(r.runs.get(), &CanvasRuns::waitingStarted);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        r.app.workflows.newWorkflow(); // the run's tab is in the background
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(started.size(), 2);
        QStringList nodes;
        for (const QList<QVariant> &each : started) {
            QCOMPARE(each.at(0).toString(), r.idOf(0));
            nodes << each.at(1).toString();
        }
        nodes.sort();
        QCOMPARE(nodes, (QStringList{"early", "late"}));
    }

    // The window (#1129): the pill names the node, the node has its halo while it waits, a click on the pill puts the node in the middle, and
    // the halo and the pill's words go once the run goes on.
    void theWindowShowsTheHaloThePillNamesTheNodeAndAClickGoesThere() {
        RunApp r(kWaiting);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_COMPARE(finished.size(), 1);
        QQuickItem *text = nullptr;
        QTRY_VERIFY((text = item(r.app.window->contentItem(), "runPillText")));
        QTRY_COMPARE(text->property("text").toString(), QStringLiteral("Waiting for you: Pause"));
        QTRY_VERIFY(item(r.app.window->contentItem(), "waitingHalo"));
        QVERIFY(r.app.model.selectedIds().isEmpty());
        QQuickItem *box = item(r.app.window->contentItem(), "runPillBox");
        QVERIFY(box);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, box->mapToScene(QPointF(box->width() / 2, box->height() / 2)).toPoint());
        QTRY_COMPARE(r.app.model.selectedIds(), QStringList{"wait"});
        QVERIFY(!r.runs->continueNode("wait").isEmpty());
        QTRY_VERIFY(!item(r.app.window->contentItem(), "waitingHalo"));
    }
};

FUGUE_TEST_MAIN(TestTabRunState, QGuiApplication)
#include "test_tab_run_state.moc"
