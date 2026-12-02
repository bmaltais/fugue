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

    State state() const;
    QString stateName() const; // "ok", "near", "unpriced", "over"
    NanoUsd remaining() const; // budget less what is spent and held, never below nothing
    NanoUsd after() const { return spend.taken() + estimate; }
    // Whole percent of the budget that `after()` is, rounded down; 0 for a budget of nothing.
    int percentAfter() const;
    // {"instance", "budget_usd", "spent_usd", "reserved_usd", "remaining_usd", "unknown_jobs", "estimate_usd", "at_least", "approximate",
    //  "unpriced", "state", "percent", "month"}; usd as the integer sum divided once, `percent` the rounded-down share after this run.
    QJsonObject toJson() const;
};

// The budgets this estimate touches: one figure for each service of `estimate` whose instance has `monthly_budget_usd`, in the estimate's order.
QList<BudgetFigure> budgetFigures(const CostEstimate &estimate, const QList<ProviderInstance> &instances, const SpendLedger &ledger);

// Text for a figure, as the refusals and the log say them: "$0.025" (up for an estimate and what is spent, down for what is left).
QString budgetAmount(NanoUsd nano, bool up = true);

// `budget_exceeded` (the estimate does not fit what is left of the month) and `budget_unpriced` (a node has no price, so it cannot be kept to
// a budget), each naming the instance and how to go past it (`--over-budget <instance>`, or "Run anyway" in the window).
Error budgetExceededError(const BudgetFigure &figure, const QString &node = {});
Error budgetUnpricedError(const QString &instance, NanoUsd budget, const QStringList &nodes);
// The refusals for the figures whose instance is not in `allowed`: an over one is exceeded, an unpriced one unpriced (an over one that is
// also unpriced says both). Empty when every figure is ok or near, or allowed.
Errors budgetRefusals(const QList<BudgetFigure> &figures, const QSet<QString> &allowed, const CostEstimate &estimate);

} // namespace fugue
