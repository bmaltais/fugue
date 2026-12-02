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

    SpendLedger ledger() { return SpendLedger(ledgerFile(), [this] { return world.clock.now(); }); }
    Spend spend() { return ledger().spend("cloud"); }

    // The person's yes: to going past the budget, and to sending what has no price (the flag says both; the window's question the kind it asked).
    RunOptions options(const QSet<QString> &over = {}) const { return options(over, over); }
    RunOptions options(const QSet<QString> &over, const QSet<QString> &unpriced) const {
        RunOptions run = allowed();
        run.overBudget = over;
        run.unpricedBudget = unpriced;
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

// A node of three items (a counted list of prompts), each a 1024 x 1024 picture of a cent and a half more than two: 7.5 cents in all.
QByteArray threePictures() {
    return "'m': {'type': 'fugue/captions-run'},"
           " 'g': {'type': 'fugue/paid-run', 'inputs': {'prompt': {'from': 'm.items'}, 'width': 1024, 'height': 1024, 'model': {'resource': 'fugue/image-model', 'name': 'fal-ai/flux/dev'}}},"
           " 'sg': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}},";
}

// A paid node whose result stays on the service (a remote data handle whose blob is the sha256 of the job's text), and one that reads it: a read that finds
// the blob gone makes the first run again (blob_missing), and the reader is prepared again to read the new one.
class KeptPaidKernel : public SizedKernel {
public:
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &result) override {
        QFile file(result.outputs.value("result").toObject().value("path").toString());
        if (!file.open(QIODevice::ReadOnly))
            return makeError(QStringLiteral("node_bad_output"), QStringLiteral("The job gave no result.txt."));
        const QString blob = QString::fromLatin1(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex());
        return Values{{"latent", QJsonObject{{"data", "fugue/latent"}, {"hash", "sha256:" + blob}, {"remote", QJsonObject{{"instance", "cloud"}, {"blob", blob}, {"size", 4}}}}}};
    }
};
class ReadPaidKernel : public SizedKernel {
public:
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> made = SizedKernel::request(context, selection);
        made.value().params.insert("read", context.input("latent").json().toObject().value("hash").toString());
        return made;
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
        QVERIFY2(BudgetBench::errorOf(done).hint.contains("Settings > Providers") && !BudgetBench::errorOf(done).hint.contains("--over-budget"),
                 qPrintable(BudgetBench::errorOf(done).hint)); // a node's refusal may be the window's or canvas act's: no flag there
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
        const QByteArray nodes = threePictures();
        const Finished done = bench.run(nodes, BudgetBench::asAsked, bench.options()); // three pictures: 7.5 cents
        QCOMPARE(BudgetBench::errorCode(done), QString("budget_exceeded"));
        QVERIFY(bench.cloud->jobs().isEmpty());
        QVERIFY2(BudgetBench::errorOf(done).message.contains("$0.075"), qPrintable(BudgetBench::errorOf(done).message));
        BudgetBench roomy(10 * kCent);
        QCOMPARE(roomy.run(nodes, BudgetBench::asAsked, roomy.options()).outcome.status, RunStatus::Ok);
        QCOMPARE(roomy.spend().spent, 3 * kJob);
    }

    // Each item of a mapped node is a job of its own: one that failed after it was sent keeps its own estimate (unknown), the one that came back
    // keeps its record, and the items never sent give theirs back. (The node's whole hold, 7.5 cents, was kept before: $0.075 of a $0.05 job.)
    void aMappedNodeThatFailsKeepsOnlyTheItemsItSent() {
        BudgetBench bench(10 * kCent);
        const Finished done = bench.run(threePictures(), [](FakeProvider &provider, const QString &job, int index) {
            if (index == 0)
                BudgetBench::asAsked(provider, job, index);
            else
                provider.fail(job, makeError(QStringLiteral("node_failed"), QStringLiteral("it broke")));
        }, bench.options());
        QCOMPARE(done.outcome.status, RunStatus::Failed);
        QCOMPARE(bench.cloud->jobs().size(), 2); // the third was never sent
        const Spend spend = bench.spend();
        QCOMPARE(spend.reserved, NanoUsd(0));
        QCOMPARE(spend.spent, 2 * kJob); // the first item's record and the second's hold
        QCOMPARE(spend.unknown, 1);
    }

    // The same when the run is cancelled with an item in flight: that item's hold stays, the two that waited give theirs back.
    void aCancelledMappedNodeKeepsTheItemInFlightOnly() {
        BudgetBench bench(10 * kCent);
        const CompiledGraph graph = bench.world.graph("{" + threePictures().chopped(1) + "}");
        const RunFolder folder = bench.world.folder();
        Run run(graph, folder, bench.world.environment(), bench.options());
        run.start();
        QTRY_COMPARE(bench.cloud->jobs().size(), 1);
        QCOMPARE(bench.spend().reserved, 3 * kJob);
        run.cancel();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
        QCOMPARE(bench.spend().spent, kJob);
        QCOMPARE(bench.spend().unknown, 1);
    }

    // A yes is for what was asked: past the budget is one answer and sending what has no price another, so a yes to one passes none of the other's
    // check (a "Run anyway" to a node nobody can price let a job past the budget too).
    void aYesToOneKindDoesNotPassTheOther() {
        BudgetBench small(2 * kCent); // a job costs two and a half cents
        QCOMPARE(BudgetBench::errorCode(small.run(picture("g", 1), BudgetBench::asAsked, small.options({}, {"cloud"}))), QString("budget_exceeded"));
        QVERIFY(small.cloud->jobs().isEmpty());
        QCOMPARE(small.run(picture("g", 1), BudgetBench::asAsked, small.options({"cloud"}, {})).outcome.status, RunStatus::Ok);
        const QByteArray unpriced = picture("g", 1, "my-org/my-model");
        BudgetBench big(5 * kCent);
        QCOMPARE(BudgetBench::errorCode(big.run(unpriced, BudgetBench::asAsked, big.options({"cloud"}, {}))), QString("budget_unpriced"));
        QVERIFY(big.cloud->jobs().isEmpty());
        QCOMPARE(big.run(unpriced, BudgetBench::asAsked, big.options({}, {"cloud"})).outcome.status, RunStatus::Ok);
        QCOMPARE(big.cloud->jobs().size(), 1);
    }

    // A job handed to the provider whose reply has not come when the run is closed was sent as far as anyone can say: its hold stays as one of unknown
    // cost (it was given back, as a job never sent, before).
    void aJobHandedOverWhenTheRunIsClosedIsKept() {
        BudgetBench bench(5 * kCent);
        bench.cloud->holdSubmitReplies(true);
        {
            const CompiledGraph graph = bench.world.graph("{" + picture("g", 1).chopped(1) + "}");
            const RunFolder folder = bench.world.folder();
            auto run = std::make_unique<Run>(graph, folder, bench.world.environment(), bench.options());
            run->start();
            QTRY_COMPARE(bench.cloud->jobs().size(), 1); // the provider has the request and has not answered
            QCOMPARE(bench.spend().reserved, kJob);
        } // closed here
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
        QCOMPARE(bench.spend().spent, kJob);
        QCOMPARE(bench.spend().unknown, 1);
    }

    // A settle the ledger did not take (its file does not read at that moment) is not dropped, which left the hold standing for the whole session: it
    // is tried again at the next transaction of the run, and at its end.
    void aSettleTheLedgerDidNotTakeIsTriedAgain() {
        BudgetBench bench(5 * kCent);
        const CompiledGraph graph = bench.world.graph("{" + (picture("g", 1) + picture("h", 2)).chopped(1) + "}");
        const RunFolder folder = bench.world.folder();
        auto run = std::make_unique<Run>(graph, folder, bench.world.environment(), bench.options());
        run->start();
        QTRY_COMPARE(bench.cloud->jobs().size(), 1); // g is out, h waits holding its estimate
        QFile file(bench.ledgerFile());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray good = file.readAll();
        file.close();
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write("not json") > 0);
        file.close();
        BudgetBench::asAsked(*bench.cloud, bench.cloud->jobs().at(0), 0); // g ends: its settle finds a file that does not read
        QTRY_COMPARE(bench.cloud->jobs().size(), 2); // h's turn
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(good) == good.size()); // the file reads again
        file.close();
        BudgetBench::asAsked(*bench.cloud, bench.cloud->jobs().at(1), 1);
        QTRY_VERIFY(run->isFinished());
        QCOMPARE(run->outcome().status, RunStatus::Ok);
        QCOMPARE(bench.spend().reserved, NanoUsd(0)); // g's hold did not stand
        QCOMPARE(bench.spend().spent, 2 * kJob);
        QCOMPARE(bench.spend().unknown, 0);
    }

    // ... and when nothing comes after it, at the run's end: the run is destroyed with a settle waiting.
    void aSettleStillWaitingIsTriedAtTheEndOfTheRun() {
        BudgetBench bench(5 * kCent);
        const CompiledGraph graph = bench.world.graph("{" + picture("g", 1).chopped(1) + "}");
        const RunFolder folder = bench.world.folder();
        auto run = std::make_unique<Run>(graph, folder, bench.world.environment(), bench.options());
        run->start();
        QTRY_COMPARE(bench.cloud->jobs().size(), 1);
        QFile file(bench.ledgerFile());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray good = file.readAll();
        file.close();
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write("not json") > 0);
        file.close();
        BudgetBench::asAsked(*bench.cloud, bench.cloud->jobs().at(0), 0);
        QTRY_VERIFY(run->isFinished());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(good) == good.size());
        file.close();
        QCOMPARE(bench.spend().reserved, kJob); // still held: the settle has not been taken
        run.reset();
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
        QCOMPARE(bench.spend().spent, kJob);
    }

    // The figures before a run: ok, then a warning at 80% of the month, then over; an unpriced node on its own; an allowed service passes.
    // A node prepared again (its reader lost the file it made, so it runs again and the reader reads the new one) held the month for the items of its first
    // mapping: preparing it cleared them, and its next hold took the place of the first, which nothing ever settled: a hold standing for as long as the
    // process lived, and then counted as spent. Seen failing without the settle in prepare(): the month ended with one job's estimate still held.
    void aNodePreparedAgainSettlesWhatItHeldFirst() {
        BudgetBench bench(20 * kCent);
        const auto params = QStringLiteral("'prompt': 'x', 'model': {'resource': 'fugue/image-model', 'name': 'fal-ai/flux/dev'}, 'width': 1024, 'height': 1024");
        bench.world.type("fugue/paid-kept",
                         "'capabilities': ['image.generate'], 'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'model', 'type': 'fugue/image-model', 'optional': true},"
                         " {'name': 'width', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'height', 'type': 'number', 'optional': true, 'integer': true}],"
                         "'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]",
                         nullptr);
        bench.world.kernels.add("fugue/paid-kept", std::make_shared<KeptPaidKernel>());
        bench.world.type("fugue/paid-read",
                         "'capabilities': ['image.generate'], 'inputs': [{'name': 'latent', 'type': 'fugue/latent'}, {'name': 'prompt', 'type': 'text'},"
                         " {'name': 'model', 'type': 'fugue/image-model', 'optional': true},"
                         " {'name': 'width', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'height', 'type': 'number', 'optional': true, 'integer': true}],"
                         "'outputs': [{'name': 'text', 'type': 'text'}]",
                         nullptr);
        bench.world.kernels.add("fugue/paid-read", std::make_shared<ReadPaidKernel>());
        const QByteArray nodes = QStringLiteral("'k': {'type': 'fugue/paid-kept', 'inputs': {%1}},"
                                                " 'r': {'type': 'fugue/paid-read', 'inputs': {'latent': {'from': 'k.latent'}, %1}},"
                                                " 'sr': {'type': 'fugue/save', 'inputs': {'value': {'from': 'r.text'}}},")
                                     .arg(params)
                                     .toUtf8();
        int reads = 0;
        const Finished done = bench.run(nodes, [&](FakeProvider &provider, const QString &job, int) {
            const JobRequest sent = provider.submitted(job);
            if (!sent.params.contains("read"))
                return provider.finish(job, {{"result.txt", "x"}}, asked(sent));
            if (++reads == 1) // the service no longer has the file the reader names
                return provider.fail(job, makeError("blob_missing", "No such blob."));
            provider.finish(job, {{"result.txt", "read"}}, asked(sent));
        }, bench.options());
        QVERIFY2(done.outcome.status == RunStatus::Ok, qPrintable(World::dump(done.outcome.errors)));
        QCOMPARE(bench.cloud->jobs().size(), 4); // k, r (lost), k again, r
        QCOMPARE(bench.spend().reserved, NanoUsd(0));
    }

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
        QVERIFY(budgetRefusals(figures, BudgetLeave::both({"cloud"}), estimate).isEmpty());
        // What the refusal says: the month's figure reads as a sentence, the flag is named only where there is one (the command line's run).
        QVERIFY2(refused.first().message.contains("$0.09 of the budget for November is already spent or held by runs going"), qPrintable(refused.first().message));
        QVERIFY2(!refused.first().hint.contains("--over-budget"), qPrintable(refused.first().hint)); // the window's and canvas act's: Settings only
        QVERIFY(refused.first().hint.contains("Settings > Providers"));
        const Errors flagged = budgetRefusals(figures, {}, estimate, BudgetWay::Flag);
        QVERIFY2(flagged.first().hint.contains("--over-budget cloud"), qPrintable(flagged.first().hint));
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
