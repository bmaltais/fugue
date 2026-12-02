#include "engine/budget_check.h"

#include <QDate>
#include <QLocale>

#include <algorithm>

namespace fugue {

namespace {

QString monthName(const QString &month) {
    const QDate date = QDate::fromString(month + QStringLiteral("-01"), Qt::ISODate);
    return date.isValid() ? QLocale::c().monthName(date.month(), QLocale::LongFormat) : month;
}

double usd(NanoUsd nano) { return double(nano) / double(kNanoPerUsd); }

} // namespace

BudgetFigure::State BudgetFigure::state() const {
    using Wide = __int128;
    if (Wide(spend.taken()) + Wide(estimate) > Wide(budget))
        return State::Over;
    if (unpriced)
        return State::Unpriced;
    if (budget > 0 && Wide(spend.taken()) + Wide(estimate) >= Wide(budget) * kBudgetWarnPercent / 100)
        return State::Near;
    return State::Ok;
}

QString BudgetFigure::stateName() const {
    switch (state()) {
    case State::Over:
        return QStringLiteral("over");
    case State::Unpriced:
        return QStringLiteral("unpriced");
    case State::Near:
        return QStringLiteral("near");
    case State::Ok:
        break;
    }
    return QStringLiteral("ok");
}

NanoUsd BudgetFigure::remaining() const { return spend.taken() >= budget ? 0 : budget - spend.taken(); }

int BudgetFigure::percentAfter() const {
    if (budget <= 0)
        return 0;
    using Wide = __int128;
    const Wide percent = (Wide(spend.taken()) + Wide(estimate)) * 100 / Wide(budget);
    return int(std::min<Wide>(percent, 100000));
}

QJsonObject BudgetFigure::toJson() const {
    return QJsonObject{{"instance", instance},
                       {"month", spend.month},
                       {"budget_usd", usd(budget)},
                       {"spent_usd", usd(spend.spent)},
                       {"reserved_usd", usd(spend.reserved)},
                       {"remaining_usd", usd(remaining())},
                       {"unknown_jobs", spend.unknown},
                       {"estimate_usd", usd(estimate)},
                       {"at_least", atLeast},
                       {"approximate", approximate},
                       {"unpriced", unpriced},
                       {"nodes", nodes},
                       {"state", stateName()},
                       {"percent", percentAfter()}};
}

QList<BudgetFigure> budgetFigures(const CostEstimate &estimate, const QList<ProviderInstance> &instances, const SpendLedger &ledger) {
    QList<BudgetFigure> figures;
    for (const QString &name : estimate.services) {
        const auto instance = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &each) { return each.name == name; });
        if (instance == instances.cend())
            continue;
        const std::optional<NanoUsd> budget = monthlyBudget(*instance);
        if (!budget)
            continue;
        const CostEstimate own = estimate.ofService(name);
        BudgetFigure figure;
        figure.instance = name;
        figure.budget = *budget;
        figure.spend = ledger.spend(name);
        figure.estimate = own.nano;
        figure.nodes = own.nodes;
        figure.atLeast = own.atLeast();
        figure.approximate = own.approximate;
        figure.unpriced = !own.unknown.isEmpty();
        figures.append(figure);
    }
    return figures;
}

QString budgetAmount(NanoUsd nano, bool up) { return roughAmount(nano, up); }

Error budgetExceededError(const BudgetFigure &figure, const QString &node) {
    const QString month = monthName(figure.spend.month);
    QString message = QStringLiteral("%1 would go past its monthly budget of %2: %3 costs %4%5, and %6 of %7 is spent or held by runs going.")
                          .arg(figure.instance, budgetAmount(figure.budget), node.isEmpty() ? QStringLiteral("this run") : QStringLiteral("node %1").arg(node),
                               figure.atLeast ? QStringLiteral("at least ") : QString(), budgetAmount(figure.estimate, !figure.atLeast),
                               budgetAmount(figure.spend.taken()), month);
    if (figure.unpriced)
        message += QStringLiteral(" Some of its nodes have no price either, so it may cost more.");
    return makeError(QStringLiteral("budget_exceeded"), message,
                     QStringLiteral("Run it with --over-budget %1 to go past the budget, or raise it in Settings > Providers.").arg(figure.instance));
}

Error budgetUnpricedError(const QString &instance, NanoUsd budget, const QStringList &nodes) {
    return makeError(QStringLiteral("budget_unpriced"),
                     QStringLiteral("%1 has a monthly budget of %2, and %3 of this run (%4) cannot be priced, so it cannot be kept to the budget.")
                         .arg(instance, budgetAmount(budget), nodes.size() == 1 ? QStringLiteral("a node") : QStringLiteral("%1 nodes").arg(nodes.size()),
                              nodes.join(QStringLiteral(", "))),
                     QStringLiteral("Run it with --over-budget %1 to send it anyway, or give the model a price.").arg(instance));
}

Errors budgetRefusals(const QList<BudgetFigure> &figures, const QSet<QString> &allowed, const CostEstimate &estimate) {
    Errors refusals;
    for (const BudgetFigure &figure : figures) {
        if (allowed.contains(figure.instance))
            continue;
        switch (figure.state()) {
        case BudgetFigure::State::Over:
            refusals.append(budgetExceededError(figure));
            break;
        case BudgetFigure::State::Unpriced: {
            QStringList nodes;
            for (const QString &path : estimate.unknown)
                if (estimate.instanceOf.value(path) == figure.instance)
                    nodes << path;
            refusals.append(budgetUnpricedError(figure.instance, figure.budget, nodes));
            break;
        }
        case BudgetFigure::State::Near:
        case BudgetFigure::State::Ok:
            break;
        }
    }
    return refusals;
}

} // namespace fugue
