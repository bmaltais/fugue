#pragma once

// What a paid service has cost this month, and what runs have claimed of it before their jobs end (#403 part 4, spec 8.12): the ledger a
// monthly budget is kept against. One file, `spend.json` in the state folder, per instance:
//
//   {"format": 1, "instances": {"fal": {"month": "2026-12", "spent": "123000000", "unknown": 1,
//                                      "reservations": {"<token>": {"nano": "40000000", "pid": 4242, "started": 99120, "at": "2026-12-02T10:00:00.000Z"}}}}}
//
// Money is whole nano-dollars (engine/price.h), written as text so no double ever holds it. `month` is the local calendar month the
// figures are for; the first read or write of another month starts the new one at nothing (the reservations of runs still going stay: a
// job sent just before midnight settles into the month it ends in).
//
// A job is reserved before it is sent (`reserve`: the estimate, held against the budget under one lock that every Fugue process takes, the
// file read again after the lock as RunPod::update does, so two runs in two processes cannot both pass a budget with room for one), and
// settled when its node ends (`settle`: what it cost). A reservation names the process that made it (its pid and start time). A process
// that dies leaves its reservations behind; the next reader finds the process gone and keeps each as spent, counted as a job whose cost
// is not known (`unknown`): it may well have been billed, and a budget is never held back by guessing the other way.
//
// The lock is RwLock's (flock), which the system lets go when its process dies: a killed holder blocks nobody. Nothing waits for good: a
// lock not had in five seconds is an error, and a file that does not read is copied aside (`.corrupt`) and refused, never overwritten. An
// instance that has a budget is never run past a ledger that cannot be used; one that has none is run untracked.

#include <QDateTime>
#include <QString>

#include <functional>
#include <optional>

#include "engine/clock.h"
#include "engine/price.h"
#include "engine/providers.h"
#include "engine/result.h"

namespace fugue {

// The instance's `monthly_budget_usd` as whole nano-dollars; nothing when none is set (absent, empty, not a number, below zero). 0 is a
// budget of nothing: no paid job goes (the opposite of RunPod's session budget, where 0 is none). A JSON number or a text ("5", "$5.50").
std::optional<NanoUsd> monthlyBudget(const ProviderInstance &instance);
// Why `monthly_budget_usd` is no budget when it is set but cannot be one ("five", a negative number, more than a billion dollars), else empty:
// the instance then runs with no budget, which a person who wrote one did not mean, so it is said where providers are registered.
QString monthlyBudgetProblem(const ProviderInstance &instance);
// A budget a person typed: "5", "$5.50", "0.5". Nothing for empty text, an error text for what is not a sum of money.
std::optional<NanoUsd> budgetFromText(const QString &text, QString *problem = nullptr);
// "2026-12": the local calendar month of a time.
QString monthOf(const QDateTime &time);

// One instance's month, as on file.
struct Spend {
    QString month;
    NanoUsd spent = 0;    // jobs that ended (their record's figure), and jobs of a process that died
    NanoUsd reserved = 0; // held by runs that are going: jobs about to go or in flight
    int unknown = 0;      // jobs counted in `spent` whose cost nobody knows (a record with no figure, a holder that died): their reservation stayed
    NanoUsd taken() const { return spent + reserved; }
};

class SpendLedger {
public:
    // Whether the process with this pid and start time still runs. Tests replace it.
    using Alive = std::function<bool(qint64 pid, qint64 started)>;

    // <state folder>/spend.json
    static QString defaultPath();
    explicit SpendLedger(QString path = defaultPath(), Clock clock = {}, Alive alive = {});

    // The month of `instance` as it stands: the month rolled and the reservations of dead processes folded in, nothing written and no lock
    // taken (a read of an atomically replaced file). An unusable file reads as nothing spent; `problem()` says why.
    Spend spend(const QString &instance) const;
    // Why the file cannot be used (it is there and does not read), else empty.
    QString problem() const;

    struct Reserved {
        bool granted = false;
        QString token; // for settle(); empty when not granted
        Spend now;     // the instance's month after the reservation, or at the refusal
    };
    // Holds `estimate` for a job on `instance`. With a `budget` it is granted only while spent + reserved + estimate stays within it,
    // unless `allowOver` (the person said to run past it, or an unpriced job may go). Without one it is always granted (the spend is
    // kept so a budget set later counts it). The one error is the ledger's own: the lock not had, or the file does not read.
    Result<Reserved> reserve(const QString &instance, NanoUsd estimate, std::optional<NanoUsd> budget, bool allowOver, const QString &run = {});
    // The job's end. `spent` is what to keep of the reservation: nothing for a job never sent, the record's figure for one that was priced,
    // the larger of that and the reservation for one whose cost is not known (`unknown` of them, counted). Unknown token (settled already, or
    // folded in as dead): nothing changes and the answer is false. An error (the lock not had, a file that does not read) settles nothing: the
    // caller keeps the settle and tries it again.
    Result<bool> settle(const QString &token, NanoUsd spent, int unknown);

    // The process that makes reservations here: its pid and the start time of that pid (clock ticks since boot, /proc/<pid>/stat).
    struct Holder {
        qint64 pid = 0;
        qint64 started = 0;
    };
    static Holder thisProcess();
    static bool processAlive(qint64 pid, qint64 started);

private:
    QString m_path;
    Clock m_clock;
    Alive m_alive;
};

} // namespace fugue
