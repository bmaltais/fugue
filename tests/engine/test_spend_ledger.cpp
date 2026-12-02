// The month's spend of a paid service and what runs hold of it (engine/spend_ledger.h, #403 part 4, spec 8.12).
//
// Seam: SpendLedger on a file in a temporary folder with a clock the test sets. Every process that matters is a forked one (a holder that is
// killed, runs that reserve at the same moment), as test_rw_lock does: the ledger's lock and its idea of a live holder are the system's.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QtTest>

#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include "engine/rw_lock.h"
#include "engine/spend_ledger.h"

using namespace fugue;

namespace {

constexpr NanoUsd kCent = kNanoPerUsd / 100;

QDateTime utc(int year, int month, int day) { return QDateTime(QDate(year, month, day), QTime(12, 0), QTimeZone::UTC); }

// Kills and reaps its children when the test ends, passed or not.
struct Children {
    QList<pid_t> pids;
    ~Children() {
        for (const pid_t pid : pids) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
        }
    }
};

} // namespace

class TestSpendLedger : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path() const { return m_dir.filePath("spend.json"); }
    SpendLedger ledger(const QDateTime &now = utc(2026, 12, 15)) const { return SpendLedger(path(), [now] { return now; }); }

    // A process of its own that reserves `estimate` for `instance` once `go` is closed by the parent, says what became of it (one byte: 1 granted,
    // 0 refused, e an error) and waits to be killed.
    static pid_t reserveInChild(const QString &file, const QString &instance, NanoUsd estimate, NanoUsd budget, int go[2], int said[2]) {
        const pid_t child = ::fork();
        if (child != 0)
            return child;
        ::close(go[1]);
        ::close(said[0]);
        char byte;
        while (::read(go[0], &byte, 1) > 0) {
        }
        SpendLedger own(file, [] { return utc(2026, 12, 15); });
        const Result<SpendLedger::Reserved> reserved = own.reserve(instance, estimate, budget, false);
        const char answer = !reserved ? 'e' : reserved->granted ? '1' : '0';
        if (::write(said[1], &answer, 1) != 1)
            ::_exit(3);
        for (;;)
            ::pause();
    }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QFile::remove(path());
        QFile::remove(path() + ".corrupt");
    }

    // A job is held against the budget before it is sent, and a job that does not fit is refused with the month's figures.
    void aJobIsHeldAgainstTheBudgetAndOneThatDoesNotFitIsRefused() {
        SpendLedger l = ledger();
        const NanoUsd budget = 5 * kCent;
        const Result<SpendLedger::Reserved> first = l.reserve("fal", 2 * kCent, budget, false);
        QVERIFY(first && first->granted);
        QCOMPARE(first->now.reserved, 2 * kCent);
        QVERIFY(l.reserve("fal", 2 * kCent, budget, false)->granted);
        const Result<SpendLedger::Reserved> refused = l.reserve("fal", 2 * kCent, budget, false);
        QVERIFY(refused);
        QVERIFY(!refused->granted);
        QVERIFY(refused->token.isEmpty());
        QCOMPARE(refused->now.reserved, 4 * kCent); // the figures the refusal says
        QCOMPARE(l.spend("fal").reserved, 4 * kCent); // and the refusal held nothing
        // What fits still goes, to the cent; another instance has a month of its own.
        QVERIFY(l.reserve("fal", kCent, budget, false)->granted);
        QVERIFY(l.reserve("replicate", 4 * kCent, budget, false)->granted);
        QCOMPARE(l.spend("replicate").reserved, 4 * kCent);
    }

    // A job that ends settles to what it cost: the rest of the reservation is free again, and what a failed one may have cost stays.
    void aSettledJobKeepsWhatItCostAndFreesTheRest() {
        SpendLedger l = ledger();
        const NanoUsd budget = 5 * kCent;
        const QString held = l.reserve("fal", 4 * kCent, budget, false)->token;
        QVERIFY(!l.reserve("fal", 2 * kCent, budget, false)->granted);
        QVERIFY(*l.settle(held, 3 * kCent, false));
        const Spend now = l.spend("fal");
        QCOMPARE(now.spent, 3 * kCent);
        QCOMPARE(now.reserved, NanoUsd(0));
        QCOMPARE(now.unknown, 0);
        QVERIFY(!*l.settle(held, 3 * kCent, false)); // once only
        QCOMPARE(l.spend("fal").spent, 3 * kCent);
        QVERIFY(l.reserve("fal", 2 * kCent, budget, false)->granted); // 3 + 2 is the budget
        QVERIFY(!l.reserve("fal", 1, budget, false)->granted);
        // A job of unknown cost is counted, so Settings can say "and N jobs nobody could price".
        const QString lost = l.reserve("replicate", 2 * kCent, budget, false)->token;
        QVERIFY(*l.settle(lost, 2 * kCent, true));
        QCOMPARE(l.spend("replicate").unknown, 1);
        QCOMPARE(l.spend("replicate").spent, 2 * kCent);
    }

    // No budget: everything is held and kept, so a budget set later counts what was spent. `allowOver` goes past one.
    void withNoBudgetEverythingIsKeptAndAllowOverGoesPast() {
        SpendLedger l = ledger();
        QVERIFY(l.reserve("fal", 7 * kCent, std::nullopt, false)->granted);
        QCOMPARE(l.spend("fal").reserved, 7 * kCent);
        QVERIFY(!l.reserve("fal", kCent, 5 * kCent, false)->granted); // a budget set now sees the 7 cents
        QVERIFY(l.reserve("fal", kCent, 5 * kCent, true)->granted);
        QCOMPARE(l.spend("fal").reserved, 8 * kCent);
        // A budget of nothing lets no job go.
        QVERIFY(!l.reserve("gemini", 1, NanoUsd(0), false)->granted);
    }

    // The local calendar month: the first read or write of another month starts it at nothing, and a run still going keeps its hold.
    void theMonthRollsOverButAHeldJobStays() {
        const NanoUsd budget = 5 * kCent;
        SpendLedger december = ledger(utc(2026, 12, 15));
        const QString done = december.reserve("fal", 3 * kCent, budget, false)->token;
        december.settle(done, 3 * kCent, false);
        QVERIFY(december.reserve("fal", kCent, budget, false)->granted); // still held when the month ends
        QCOMPARE(december.spend("fal").month, QString("2026-12"));
        QCOMPARE(december.spend("fal").spent, 3 * kCent);
        QVERIFY(!december.reserve("fal", 2 * kCent, budget, false)->granted); // 3 + 1 + 2 is over
        SpendLedger january = ledger(utc(2027, 1, 15));
        const Spend now = january.spend("fal");
        QCOMPARE(now.month, QString("2027-01"));
        QCOMPARE(now.spent, NanoUsd(0)); // read before anything is written
        QCOMPARE(now.reserved, kCent);    // the hold of a job still going is not forgotten
        const QString spentInJanuary = january.reserve("fal", 4 * kCent, budget, false)->token; // the month has its whole budget less that hold
        QVERIFY(!spentInJanuary.isEmpty());
        QVERIFY(!january.reserve("fal", 1, budget, false)->granted);
        QCOMPARE(january.spend("fal").spent, NanoUsd(0));
        january.settle(spentInJanuary, 4 * kCent, false);
        // And back (a clock stepped back, a process with another time zone): the month rolls forward only. January's figures stay, they are not
        // wiped for a month that has not come, and a job is refused for them.
        SpendLedger back = ledger(utc(2026, 12, 20));
        const Spend again = back.spend("fal");
        QCOMPARE(again.month, QString("2027-01"));
        QCOMPARE(again.spent, 4 * kCent);
        QCOMPARE(again.reserved, kCent);
        QVERIFY(!back.reserve("fal", kCent, budget, false)->granted); // 4 + 1 + 1 is over
        QCOMPARE(january.spend("fal").spent, 4 * kCent);
    }

    // A process that dies with a job held may have sent it: its hold stays as spent, counted as a job of unknown cost, and nobody waits for it.
    void aHoldOfAKilledProcessStaysAsSpendOfUnknownCost() {
        int go[2], said[2];
        QVERIFY(::pipe(go) == 0 && ::pipe(said) == 0);
        Children children;
        const NanoUsd budget = 5 * kCent;
        children.pids << reserveInChild(path(), "fal", 3 * kCent, budget, go, said);
        ::close(go[1]);
        ::close(go[0]);
        char answer = 0;
        QCOMPARE(::read(said[0], &answer, 1), ssize_t(1));
        QCOMPARE(answer, '1');
        SpendLedger l = ledger();
        QCOMPARE(l.spend("fal").reserved, 3 * kCent); // alive: held
        QVERIFY(!l.reserve("fal", 3 * kCent, budget, false)->granted);
        ::kill(children.pids.first(), SIGKILL);
        ::waitpid(children.pids.takeFirst(), nullptr, 0);
        const Spend gone = l.spend("fal");
        QCOMPARE(gone.reserved, NanoUsd(0));
        QCOMPARE(gone.spent, 3 * kCent);
        QCOMPARE(gone.unknown, 1);
        QVERIFY(!l.reserve("fal", 3 * kCent, budget, false)->granted); // still counted against the budget
        QVERIFY(l.reserve("fal", 2 * kCent, budget, false)->granted);
        QCOMPARE(l.spend("fal").spent, 3 * kCent); // written back
        ::close(said[0]);
        ::close(said[1]);
    }

    // A process killed while it is in the middle of a change, holding the ledger's lock, blocks nobody: the lock is the system's, which lets it go
    // with the process. (A lock left behind would make every later reserve wait its five seconds and fail.) The child is stopped inside its
    // own change: the ledger asks whether a holder is alive while it has the lock, and this one's answer never comes.
    void aKilledHolderOfTheLockBlocksNobody() {
        QVERIFY(ledger().reserve("fal", kCent, 5 * kCent, false)->granted); // a hold for the child's change to ask about
        int ready[2];
        QVERIFY(::pipe(ready) == 0);
        const pid_t child = ::fork();
        if (child == 0) {
            SpendLedger own(path(), [] { return utc(2026, 12, 15); }, [&](qint64, qint64) {
                const char byte = 'x';
                if (::write(ready[1], &byte, 1) != 1)
                    ::_exit(3);
                for (;;)
                    ::pause();
                return true;
            });
            own.reserve("fal", kCent, 5 * kCent, false);
            ::_exit(0);
        }
        Children children;
        children.pids << child;
        char byte = 0;
        QCOMPARE(::read(ready[0], &byte, 1), ssize_t(1));
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
        children.pids.clear();
        const Result<SpendLedger::Reserved> reserved = ledger().reserve("fal", kCent, 5 * kCent, false);
        QVERIFY2(reserved, reserved ? "" : qPrintable(reserved.errors().first().message));
        QVERIFY(reserved->granted);
        QCOMPARE(ledger().spend("fal").reserved, 2 * kCent); // the killed change wrote nothing
        ::close(ready[0]);
        ::close(ready[1]);
    }

    // Two runs of two processes at the same moment cannot both take the last room: six processes ask at once for two cents each of a five cent
    // budget, and exactly two are granted.
    void processesThatAskAtTheSameMomentCannotPassTheBudget() {
        int go[2], said[2];
        QVERIFY(::pipe(go) == 0 && ::pipe(said) == 0);
        Children children;
        for (int i = 0; i < 6; ++i)
            children.pids << reserveInChild(path(), "fal", 2 * kCent, 5 * kCent, go, said);
        ::close(go[1]); // the children go together
        ::close(go[0]);
        int granted = 0, refused = 0, failed = 0;
        for (int i = 0; i < 6; ++i) {
            char answer = 0;
            QCOMPARE(::read(said[0], &answer, 1), ssize_t(1));
            (answer == '1' ? granted : answer == '0' ? refused : failed)++;
        }
        QCOMPARE(failed, 0);
        QCOMPARE(granted, 2);
        QCOMPARE(refused, 4);
        QCOMPARE(ledger().spend("fal").reserved, 4 * kCent);
        ::close(said[0]);
        ::close(said[1]);
    }

    // A ledger that does not read is refused and copied aside, never overwritten: a budget is not kept past what cannot be read.
    void aLedgerThatDoesNotReadIsRefusedAndCopiedAside() {
        QFile file(path());
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{not json");
        file.close();
        SpendLedger l = ledger();
        QVERIFY(!l.problem().isEmpty());
        const Result<SpendLedger::Reserved> reserved = l.reserve("fal", kCent, 5 * kCent, false);
        QVERIFY(!reserved);
        QCOMPARE(reserved.errors().first().code, QString("invalid_json"));
        QVERIFY(QFile::exists(path() + ".corrupt"));
        QFile again(path());
        QVERIFY(again.open(QIODevice::ReadOnly));
        QCOMPARE(again.readAll(), QByteArray("{not json")); // not replaced
    }

    // What a person types as a budget, and what providers.json may hold.
    void budgetsAreReadFromNumbersAndText() {
        QString problem;
        QCOMPARE(budgetFromText("5"), std::optional<NanoUsd>(5 * kNanoPerUsd));
        QCOMPARE(budgetFromText(" $5.50 "), std::optional<NanoUsd>(5500000000));
        QCOMPARE(budgetFromText("0.000000001"), std::optional<NanoUsd>(1));
        QCOMPARE(budgetFromText("0"), std::optional<NanoUsd>(0)); // a budget of nothing: no paid job goes
        QVERIFY(!budgetFromText("", &problem) && problem.isEmpty()); // empty is none, not a mistake
        for (const char *bad : {"abc", "-1", "1e3", "5,5", "99999999999", "1.0000000001"}) {
            problem.clear();
            QVERIFY2(!budgetFromText(bad, &problem) && !problem.isEmpty(), bad);
        }
        ProviderInstance instance;
        QVERIFY(!monthlyBudget(instance));
        instance.settings.insert("monthly_budget_usd", 5);
        QCOMPARE(monthlyBudget(instance), std::optional<NanoUsd>(5 * kNanoPerUsd));
        instance.settings.insert("monthly_budget_usd", "2.50");
        QCOMPARE(monthlyBudget(instance), std::optional<NanoUsd>(2500000000));
        instance.settings.insert("monthly_budget_usd", -3);
        QVERIFY(!monthlyBudget(instance));
        instance.settings.insert("monthly_budget_usd", "");
        QVERIFY(!monthlyBudget(instance));
    }

    // A value that is set and cannot be a budget ("five", -5, five billion dollars) is no budget, which the person who wrote it did not mean: it has
    // a problem that says so, where an absent or empty one, and every good one, has none.
    void aBudgetThatCannotBeOneHasAProblemToSay() {
        ProviderInstance instance;
        instance.name = "fal.ai";
        QVERIFY(monthlyBudgetProblem(instance).isEmpty()); // none set
        for (const QJsonValue &good : {QJsonValue(5), QJsonValue(0), QJsonValue("5.50"), QJsonValue(""), QJsonValue("$2"), QJsonValue(QJsonValue::Null)}) {
            instance.settings.insert("monthly_budget_usd", good);
            QVERIFY2(monthlyBudgetProblem(instance).isEmpty(), qPrintable(QJsonDocument(QJsonArray{good}).toJson()));
        }
        for (const QJsonValue &bad : {QJsonValue("five"), QJsonValue(-5), QJsonValue(5e10), QJsonValue(true), QJsonValue("1e3")}) {
            instance.settings.insert("monthly_budget_usd", bad);
            const QString problem = monthlyBudgetProblem(instance);
            QVERIFY2(!monthlyBudget(instance) && problem.contains("fal.ai") && problem.contains("monthly_budget_usd") && problem.contains("no monthly budget"),
                     qPrintable(QJsonDocument(QJsonArray{bad}).toJson() + problem));
        }
    }
};

QTEST_GUILESS_MAIN(TestSpendLedger)
#include "test_spend_ledger.moc"
