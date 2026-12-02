#pragma once

// A monthly budget against what a run would cost (#403 part 4, spec 8.12): the figures the window and the command line say before a run
// (`budgetFigures`, from the estimate and the ledger) and the refusals they make, which are the scheduler's too at the last line
// (`budgetExceededError`, `budgetUnpricedError`). A budget belongs to a provider instance (`monthly_budget_usd` in its settings,
// engine/spend_ledger.h); an instance with none has no figure here. RunPod has its own budget per session (8.12) and is not in this: it
// bills by the hour of a pod, never per job (billsPerJob), so its nodes are no node of any estimate.
//
// A figure's `state`:
//   - over:     what is spent this month, what runs going hold, and this run's estimate together pass the budget.
//   - unpriced: a node of this service has no price (or one the estimate cannot work out), so what it adds cannot be kept to a budget.
//   - near:     the run would take the month to kWarnPercent of the budget, or past it: a warning, not a stop.
//   - ok.
// A figure can be over and unpriced at once (its state says over). A person's yes is for what was asked: going past the budget, and sending what
// cannot be priced, are two answers (`BudgetLeave`), and a yes to one passes the other's check no more than a yes to the consent does.
// An "at least" estimate counts as the figure it says (a floor): a job that costs more than that settles for what it cost, and the next job
// is refused if the month has gone past the budget by then. Only the estimate is a promise; the budget keeps to it as far as the estimate does.

#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>

#include "engine/cost_estimate.h"
#include "engine/spend_ledger.h"

namespace fugue {

// The month's share of a budget at which a run is warned about.
constexpr int kBudgetWarnPercent = 80;

struct BudgetFigure {
    enum class State { Ok, Near, Unpriced, Over };

    QString instance;
    NanoUsd budget = 0;
    Spend spend;              // this month's, as the ledger holds it now
    NanoUsd estimate = 0;     // what the run would add on this service (a floor when `atLeast`)
    int nodes = 0;            // the nodes of this service that would run
    bool atLeast = false;
    bool approximate = false;
    bool unpriced = false;    // a node of the service could not be priced
    int runs = 1;             // the runs of a batch the estimate is the sum of (`budgetFigures`): alike, so one question covers them
    // For the window's question: which of the two a person's yes is asked for (a figure that is over and unpriced may have been answered for one).
    bool asksOver = false;
    bool asksUnpriced = false;

    bool over() const; // the month's taken and this run's estimate pass the budget
    State state() const;
    QString stateName() const; // "ok", "near", "unpriced", "over"
    NanoUsd remaining() const; // budget less what is spent and held, never below nothing
    NanoUsd after() const { return spend.taken() + estimate; }
    // Whole percent of the budget that `after()` is, rounded down; 0 for a budget of nothing.
    int percentAfter() const;
    // {"instance", "budget_usd", "spent_usd", "reserved_usd", "remaining_usd", "unknown_jobs", "estimate_usd", "at_least", "approximate",
    //  "unpriced", "nodes", "runs", "state", "percent", "month"}; usd as the integer sum divided once, `percent` the rounded-down share after this run.
    // (The window's question adds "asks_over" and "asks_unpriced".)
    QJsonObject toJson() const;
    // The figure back from what `toJson` said (the window's worker thread says it as JSON): the dollars of each sum are whole nano-dollars again,
    // rounded once, here.
    static BudgetFigure fromJson(const QJsonObject &json);
};

// The budgets this estimate touches: one figure for each service of `estimate` whose instance has `monthly_budget_usd`, in the estimate's order.
// `runs`: the estimate is of this many runs alike (a batch), each taken to cost the same; the figure's estimate is their sum.
QList<BudgetFigure> budgetFigures(const CostEstimate &estimate, const QList<ProviderInstance> &instances, const SpendLedger &ledger, int runs = 1);

// What the person said yes to for one run, by instance name: going past the month's budget, and sending a node nobody can price. `fugue run
// --over-budget <instance>` is both; the window's "Run anyway" is the kinds its question named.
struct BudgetLeave {
    QSet<QString> over;
    QSet<QString> unpriced;
    static BudgetLeave both(const QStringList &names) {
        const QSet<QString> set(names.cbegin(), names.cend());
        return {set, set};
    }
};

// How a refusal says to go past a budget: the command line of `fugue run`, `app run` and a sweep takes `--over-budget <instance>`; anywhere else
// (the window, which asks, and `canvas act` and `canvas batch`, which cannot) it says Settings > Providers alone.
enum class BudgetWay { Flag, Settings };

// `budget_exceeded` (the estimate does not fit what is left of the month) and `budget_unpriced` (a node has no price, so it cannot be kept to
// a budget), each naming the instance and, for `BudgetWay::Flag`, the flag. `budgetLedgerError` is the refusal when the file that keeps the month does not read.
Error budgetExceededError(const BudgetFigure &figure, const QString &node = {}, BudgetWay way = BudgetWay::Settings);
Error budgetUnpricedError(const QString &instance, NanoUsd budget, const QStringList &nodes, BudgetWay way = BudgetWay::Settings);
Error budgetLedgerError(const QString &instance, const QString &problem);
// The refusals for the figures `leave` does not cover: an over one is exceeded, an unpriced one unpriced (an over one that is also unpriced says
// both). With a `ledgerProblem` (the ledger's own words, naming its file) no figure is kept to anything: each instance not allowed past its
// budget (`leave.over`) is refused, never run untracked. Empty when every figure is ok or near, or covered.
Errors budgetRefusals(const QList<BudgetFigure> &figures, const BudgetLeave &leave, const CostEstimate &estimate, BudgetWay way = BudgetWay::Settings,
                      const QString &ledgerProblem = {});

} // namespace fugue
