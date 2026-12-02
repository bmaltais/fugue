// A paid service's monthly budget at a run (#403 part 4, spec 8.12): the last line at the node (Scheduler::missed holds the job's estimate against
// the month under the ledger's lock and settles it with the record), and the figures the window and the command line say before a run.
//
// Seam: the scheduler's Run with the fake provider instance of a paid type (cost_support.h), whose jobs the test holds and answers, and a ledger
// file of its own; the world's fake clock is the month. Prices are fal.ai's FLUX.1 [dev], $0.025 for the megapixel at 1024 x 1024.

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include "cost_support.h"
#include "engine/budget_check.h"

using namespace fugue;
using namespace fugue::test;

namespace {

constexpr NanoUsd kCent = kNanoPerUsd / 100;
constexpr NanoUsd kJob = 25 * kNanoPerUsd / 1000; // a 1024 x 1024 FLUX.1 [dev] picture

// One paid node; `steps` makes its inputs (and so its cache key) its own, as a size or a prompt would.
QByteArray picture(const QString &id, int steps, const QString &model = QString::fromLatin1(kFlux)) {
    return paid(id, model, QStringLiteral("'width': 1024, 'height': 1024, 'steps': %1").arg(steps));
}

class BudgetBench : public Bench2 {
public:
    explicit BudgetBench(std::optional<NanoUsd> budget) {
        if (budget)
            world.providers.last().instance.settings.insert("monthly_budget_usd", double(*budget) / double(kNanoPerUsd));
    }

    QString ledgerFile() const { return world.dir.filePath("spend.json"); }
    SpendLedger ledger() { return SpendLedger(ledgerFile(), [this] { return world.clock.now(); }); }
    Spend spend() { return ledger().spend("cloud"); }

    RunOptions options(const QSet<QString> &over = {}) const {
        RunOptions run = allowed();
        run.spendPath = ledgerFile();
        run.overBudget = over;
        return run;
    }

    // What a job used when it came back as asked.
    static void asAsked(FakeProvider &provider, const QString &job, int) { provider.finish(job, {{"result.txt", "x"}}, QJsonObject{{"width", 1024}, {"height", 1024}}); }

    Finished runOne(int steps, const QSet<QString> &over = {}) { return run(picture("g", steps), asAsked, options(over)); }

    static QString errorCode(const Finished &done) {
        for (const Error &error : done.outcome.errors)
            if (error.code.startsWith("budget_"))
                return error.code;
        return {};
    }
    static Error errorOf(const Finished &done) {
        for (const Error &error : done.outcome.errors)
            if (error.code.startsWith("budget_"))
                return error;
        return {};
    }
};

} // namespace

class TestRunBudget : public QObject {
    Q_OBJECT

private slots:
    // A run that fits goes, and the ledger keeps what its record says it cost: the hold is gone.
    void aRunWithinTheBudgetGoesAndTheMonthKeepsWhatItCost() {
        BudgetBench bench(5 * kCent);
        const Finished done = bench.runOne(1);
        QCOMPARE(done.outcome.status, RunStatus::Ok);
        QCOMPARE(bench.cloud->jobs().size(), 1);
        const Spend spend = bench.spend();
        QCOMPARE(spend.spent, kJob);
        QCOMPARE(spend.reserved, NanoUsd(0));
        QCOMPARE(spend.month, QString("2026-11"));
        QCOMPARE(spend.unknown, 0);
    }

    // One that would pass the budget is refused at its node with a code, before any job is sent, and holds nothing.
    void aRunPastTheBudgetIsRefusedBeforeAnyJobIsSent() {
        BudgetBench bench(2 * kCent); // a job costs two and a half cents
        const Finished done = bench.runOne(1);
        QCOMPARE(done.outcome.status, RunStatus::Failed);
        QCOMPARE(BudgetBench::errorCode(done), QString("budget_exceeded"));
        QCOMPARE(BudgetBench::errorOf(done).node, QString("g"));
        QVERIFY2(BudgetBench::errorOf(done).hint.contains("--over-budget cloud"), "the hint says how to go past it");
        QVERIFY(bench.cloud->jobs().isEmpty());
        QCOMPARE(bench.spend().spent, NanoUsd(0));
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
        // The person said yes for this run: it goes, and the month then holds the cost.
        const Finished allowedPast = bench.runOne(1, {"cloud"});
        QCOMPARE(allowedPast.outcome.status, RunStatus::Ok);
        QCOMPARE(bench.cloud->jobs().size(), 1);
        QCOMPARE(bench.spend().spent, kJob);
    }

    // Each run is held to what the earlier ones left: two fit in five cents, the third does not.
    void runsOneAfterTheOtherAreHeldToWhatIsLeft() {
        BudgetBench bench(5 * kCent);
        QCOMPARE(bench.runOne(1).outcome.status, RunStatus::Ok);
        QCOMPARE(bench.runOne(2).outcome.status, RunStatus::Ok);
        const Finished third = bench.runOne(3);
        QCOMPARE(BudgetBench::errorCode(third), QString("budget_exceeded"));
        QCOMPARE(bench.cloud->jobs().size(), 2);
        QCOMPARE(bench.spend().spent, 2 * kJob);
    }

    // Runs at the same time: each holds its estimate while its job is out, so the third cannot start while two jobs are held, though nothing has
    // been spent yet. (Two processes: tests/cli/test_cli_budget.cpp.)
    void runsAtTheSameTimeCannotPassItWhileJobsAreHeld() {
        BudgetBench bench(5 * kCent);
        QList<std::shared_ptr<Run>> runs;
        QList<RunFolder> folders;
        for (int steps = 1; steps <= 3; ++steps) {
            const CompiledGraph graph = bench.world.graph("{" + picture("g", steps).chopped(1) + "}");
            folders << bench.world.folder();
            runs << std::make_shared<Run>(graph, folders.last(), bench.world.environment(), bench.options());
        }
        for (const auto &run : runs)
            run->start();
        QTRY_VERIFY(runs.at(2)->isFinished()); // the third was refused at its node, with two jobs out and nothing spent
        QTRY_COMPARE(bench.cloud->jobs().size(), 2); // the two that fit
        QCOMPARE(runs.at(2)->outcome().status, RunStatus::Failed);
        QCOMPARE(bench.spend().reserved, 2 * kJob);
        QCOMPARE(bench.spend().spent, NanoUsd(0));
        for (const QString &job : bench.cloud->jobs())
            BudgetBench::asAsked(*bench.cloud, job, 0);
        QTRY_VERIFY(runs.at(0)->isFinished() && runs.at(1)->isFinished());
        QCOMPARE(runs.at(0)->outcome().status, RunStatus::Ok);
        QCOMPARE(runs.at(1)->outcome().status, RunStatus::Ok);
        QCOMPARE(bench.spend().spent, 2 * kJob);
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
    }

    // The month rolls over on the calendar: a budget that was spent is whole again.
    void aNewMonthStartsTheBudgetAgain() {
        BudgetBench bench(5 * kCent);
        QCOMPARE(bench.runOne(1).outcome.status, RunStatus::Ok);
        QCOMPARE(bench.runOne(2).outcome.status, RunStatus::Ok);
        QCOMPARE(BudgetBench::errorCode(bench.runOne(3)), QString("budget_exceeded"));
        bench.world.clock.advance(60 * 24 * 3600); // 19 November + 60 days: January
        const Finished january = bench.runOne(3);
        QCOMPARE(january.outcome.status, RunStatus::Ok);
        QCOMPARE(bench.spend().month, QString("2027-01"));
        QCOMPARE(bench.spend().spent, kJob);
    }

    // A job whose price nobody knows cannot be kept to a budget: refused when one is set, allowed by the person's yes (then its cost stays
    // unknown), and no business of the ledger when none is set.
    void aJobWithNoPriceIsRefusedUnderABudgetUnlessAllowed() {
        const QByteArray nodes = picture("g", 1, "my-org/my-model");
        BudgetBench bench(5 * kCent);
        const Finished refused = bench.run(nodes, BudgetBench::asAsked, bench.options());
        QCOMPARE(BudgetBench::errorCode(refused), QString("budget_unpriced"));
        QVERIFY(bench.cloud->jobs().isEmpty());
        const Finished allowed = bench.run(nodes, BudgetBench::asAsked, bench.options({"cloud"}));
        QCOMPARE(allowed.outcome.status, RunStatus::Ok);
        QCOMPARE(bench.cloud->jobs().size(), 1);
        QCOMPARE(bench.spend().unknown, 1); // the record says "unknown": the month says so too
        QCOMPARE(bench.spend().spent, NanoUsd(0));
        BudgetBench free(std::nullopt);
        QCOMPARE(free.run(nodes, BudgetBench::asAsked, free.options()).outcome.status, RunStatus::Ok);
    }

    // With no budget set a run is never refused, but what it spends is kept, so a budget set afterwards counts it.
    void withNoBudgetNothingIsRefusedButTheSpendIsKept() {
        BudgetBench bench(std::nullopt);
        QCOMPARE(bench.runOne(1).outcome.status, RunStatus::Ok);
        QCOMPARE(bench.runOne(2).outcome.status, RunStatus::Ok);
        QCOMPARE(bench.spend().spent, 2 * kJob);
        BudgetBench later(3 * kCent);
        QFile::copy(bench.ledgerFile(), later.ledgerFile());
        QCOMPARE(BudgetBench::errorCode(later.runOne(3)), QString("budget_exceeded")); // 5 spent of 3
    }

    // A job that failed after it was sent may have been billed: it keeps its hold as spent, unknown. One the vendor does not bill gives it back.
    void aFailedJobKeepsItsHoldUnlessTheVendorDoesNotBillIt() {
        BudgetBench bench(5 * kCent);
        const Finished failed = bench.run(picture("g", 1), [](FakeProvider &provider, const QString &job, int) {
            provider.fail(job, makeError(QStringLiteral("node_failed"), QStringLiteral("it broke")));
        }, bench.options());
        QCOMPARE(failed.outcome.status, RunStatus::Failed);
        QCOMPARE(bench.spend().spent, kJob);
        QCOMPARE(bench.spend().unknown, 1);
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
        BudgetBench free(5 * kCent);
        const Finished notBilled = free.run(picture("g", 1), [](FakeProvider &provider, const QString &job, int) {
            provider.fail(job, makeError(QStringLiteral("node_failed"), QStringLiteral("a 5xx")), true);
        }, free.options());
        QCOMPARE(notBilled.outcome.status, RunStatus::Failed);
        QCOMPARE(free.spend().spent, NanoUsd(0));
        QCOMPARE(free.spend().unknown, 0);
    }

    // A cancelled run gives back what it held for nodes it never sent; the job in flight keeps its hold as one of unknown cost.
    void aCancelledRunGivesBackTheHoldOfWhatWasNeverSent() {
        BudgetBench bench(5 * kCent);
        const CompiledGraph graph = bench.world.graph("{" + (picture("g", 1) + picture("h", 2)).chopped(1) + "}");
        const RunFolder folder = bench.world.folder();
        Run run(graph, folder, bench.world.environment(), bench.options());
        run.start();
        QTRY_COMPARE(bench.cloud->jobs().size(), 1); // one job at a time on one service: the other node waits, holding its estimate
        QCOMPARE(bench.spend().reserved, 2 * kJob);
        run.cancel();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Cancelled);
        QCOMPARE(bench.cloud->jobs().size(), 1);
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
        QCOMPARE(bench.spend().spent, kJob); // the cancelled job may have been billed: its hold stays
        QCOMPARE(bench.spend().unknown, 1);
    }

    // A node of several items holds every item that would run, all at once.
    void aMappedNodeHoldsAllItsItemsAtOnce() {
        BudgetBench bench(5 * kCent);
        const QByteArray nodes = "'m': {'type': 'fugue/captions-run'},"
                                 " 'g': {'type': 'fugue/paid-run', 'inputs': {'prompt': {'from': 'm.items'}, 'width': 1024, 'height': 1024, 'model': {'resource': 'fugue/image-model', 'name': 'fal-ai/flux/dev'}}},"
                                 " 'sg': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}},";
        const Finished done = bench.run(nodes, BudgetBench::asAsked, bench.options()); // three pictures: 7.5 cents
        QCOMPARE(BudgetBench::errorCode(done), QString("budget_exceeded"));
        QVERIFY(bench.cloud->jobs().isEmpty());
        QVERIFY2(BudgetBench::errorOf(done).message.contains("$0.075"), qPrintable(BudgetBench::errorOf(done).message));
        BudgetBench roomy(10 * kCent);
        QCOMPARE(roomy.run(nodes, BudgetBench::asAsked, roomy.options()).outcome.status, RunStatus::Ok);
        QCOMPARE(roomy.spend().spent, 3 * kJob);
    }

    // The figures before a run: ok, then a warning at 80% of the month, then over; an unpriced node on its own; an allowed service passes.
    void theFiguresWarnAtEightyPercentAndRefuseWhatWouldPassTheBudget() {
        BudgetBench bench(10 * kCent);
        const CostEstimate estimate = bench.cost(Bench::node("g", kFlux, "'width': 1024, 'height': 1024"));
        QList<ProviderInstance> instances{bench.world.providers.last().instance};
        const auto state = [&](NanoUsd already) {
            SpendLedger ledger(bench.ledgerFile(), [&bench] { return bench.world.clock.now(); });
            QFile::remove(bench.ledgerFile());
            if (already > 0) {
                const QString token = ledger.reserve("cloud", already, std::nullopt, false)->token;
                ledger.settle(token, already, false);
            }
            const QList<BudgetFigure> figures = budgetFigures(estimate, instances, ledger);
            return figures.isEmpty() ? QString("none") : figures.first().stateName();
        };
        QCOMPARE(state(0), QString("ok"));           // 2.5 of 10
        QCOMPARE(state(5 * kCent), QString("ok"));   // 7.5 of 10
        QCOMPARE(state(55 * kCent / 10), QString("near")); // 8 of 10: the warning is at 80% itself
        QCOMPARE(state(7 * kCent), QString("near")); // 9.5
        QCOMPARE(state(75 * kCent / 10), QString("near")); // exactly 10
        QCOMPARE(state(76 * kCent / 10), QString("over"));
        // The figure says what a person reads, and the refusal names the way past it.
        QFile::remove(bench.ledgerFile());
        SpendLedger ledger(bench.ledgerFile(), [&bench] { return bench.world.clock.now(); });
        const QString token = ledger.reserve("cloud", 9 * kCent, std::nullopt, false)->token;
        ledger.settle(token, 9 * kCent, false);
        const QList<BudgetFigure> figures = budgetFigures(estimate, instances, ledger);
        QCOMPARE(figures.size(), 1);
        QCOMPARE(figures.first().percentAfter(), 115);
        QCOMPARE(figures.first().remaining(), kCent);
        const QJsonObject json = figures.first().toJson();
        QCOMPARE(json.value("state").toString(), QString("over"));
        QCOMPARE(json.value("remaining_usd").toDouble(), 0.01);
        QCOMPARE(json.value("estimate_usd").toDouble(), 0.025);
        const Errors refused = budgetRefusals(figures, {}, estimate);
        QCOMPARE(refused.size(), 1);
        QCOMPARE(refused.first().code, QString("budget_exceeded"));
        QVERIFY(budgetRefusals(figures, {"cloud"}, estimate).isEmpty());
        // A model with no price cannot be kept to a budget, though nothing is spent.
        QFile::remove(bench.ledgerFile());
        const CostEstimate unknown = bench.cost(Bench::node("g", "my-org/my-model", "'width': 1024, 'height': 1024"));
        const Errors unpriced = budgetRefusals(budgetFigures(unknown, instances, ledger), {}, unknown);
        QCOMPARE(unpriced.size(), 1);
        QCOMPARE(unpriced.first().code, QString("budget_unpriced"));
        QVERIFY(unpriced.first().message.contains("g"));
        // A service with no budget has no figure at all.
        BudgetBench none(std::nullopt);
        const CostEstimate plain = none.cost(Bench::node("g", kFlux, "'width': 1024, 'height': 1024"));
        QVERIFY(budgetFigures(plain, {none.world.providers.last().instance}, ledger).isEmpty());
    }
};

QTEST_MAIN(TestRunBudget)
#include "test_run_budget.moc"
