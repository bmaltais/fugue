// The window a start with nothing open shows (apps/app_window.h): which, by the setting; and when (StartWindow): once, over a pristine tab, after the start's other modal
// questions (the recovery copies, the first-run model folder setup) have ended. No window: the rule over Workflows and ModelSetup.

#include <QTemporaryDir>
#include <QtTest>

#include "apps/app_window.h"
#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "settings/model_setup.h"
#include "settings/settings_model.h"
#include "workflow/workflows.h"

using namespace fugue;

namespace {

struct Fixture {
    QTemporaryDir dir;
    Registry registry;
    CanvasModel canvas;
    CommandRegistry commands;
    WorkflowLocations locations;
    std::unique_ptr<Workflows> workflows;
    SettingsModel settings{dir.filePath("settings.json"), dir.filePath("providers.json")};
    int opened = 0;

    Fixture() : canvas((nodes::addBuiltinNodeTypes(registry), &registry)) {
        locations.recoveryDir = dir.filePath("state/recovery");
        locations.trustPath = dir.filePath("state/trust.json");
        locations.tabColorsPath = dir.filePath("state/tab-colors.json");
        locations.recoveryIntervalMs = 3600 * 1000;
        workflows = std::make_unique<Workflows>(&canvas, &registry, &commands, locations);
    }
    // The next start finds one recovery copy of unsaved work.
    void leaveACopy() {
        canvas.addNode("fugue/number", 0, 0);
        workflows->writeRecoveryCopies();
        workflows.reset();
        workflows = std::make_unique<Workflows>(&canvas, &registry, &commands, locations);
    }
    std::unique_ptr<StartWindow> gate() {
        return std::make_unique<StartWindow>(*workflows, settings.modelSetup(), [this] { ++opened; });
    }
};

void settle() { QTest::qWait(30); }

} // namespace

class TestStartWindow : public QObject {
    Q_OBJECT

private slots:
    void theGraphAloneUnlessTheSettingSaysAWindow() {
        Fixture f;
        QCOMPARE(f.settings.startWith(), QString("graph"));
        QCOMPARE(startWindowCommand(f.settings.startWith()), QString());
        QCOMPARE(f.settings.set("start_with", "apps"), QString());
        QCOMPARE(startWindowCommand(f.settings.startWith()), QString("app.show-all"));
        QCOMPARE(f.settings.set("start_with", "templates"), QString());
        QCOMPARE(startWindowCommand(f.settings.startWith()), QString("file.templates"));
        QVERIFY(!f.settings.set("start_with", "library").isEmpty());
    }
    void aPristineTabOpensItOnceAndNeverForALaterTab() {
        Fixture f;
        const auto gate = f.gate();
        settle();
        QCOMPARE(f.opened, 0); // nothing before start(): the first frame comes first
        gate->start();
        QCOMPARE(f.opened, 1);
        f.workflows->newWorkflow();
        settle();
        QCOMPARE(f.opened, 1);
    }
    void aTabThatIsNotPristineAtTheStartNeverOpensIt() {
        Fixture f;
        f.canvas.addNode("fugue/number", 0, 0); // a file, a restored tab
        const auto gate = f.gate();
        gate->start();
        settle();
        QCOMPARE(f.opened, 0);
    }
    void recoveryCopiesAreAnsweredFirstDiscardOpensIt() {
        Fixture f;
        f.leaveACopy();
        QVERIFY(!f.workflows->recoverable().isEmpty());
        const auto gate = f.gate();
        gate->start();
        settle();
        QCOMPARE(f.opened, 0);
        f.workflows->discardRecovery();
        QTRY_COMPARE(f.opened, 1);
    }
    void recoveringBringsTheTabsSoItNeverOpens() {
        Fixture f;
        f.leaveACopy();
        const auto gate = f.gate();
        gate->start();
        f.workflows->recover();
        settle();
        QVERIFY(!f.workflows->currentIsPristine());
        QCOMPARE(f.opened, 0);
    }
    void theFirstRunModelSetupIsAnsweredFirst() {
        Fixture f;
        f.settings.modelSetup()->show(true);
        QVERIFY(f.settings.modelSetup()->isOpen());
        const auto gate = f.gate();
        gate->start();
        settle();
        QCOMPARE(f.opened, 0);
        f.settings.modelSetup()->skip();
        QVERIFY(!f.settings.modelSetup()->isOpen());
        QTRY_COMPARE(f.opened, 1);
    }
};

QTEST_MAIN(TestStartWindow)
#include "test_start_window.moc"
