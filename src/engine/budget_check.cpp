#include "engine/budget_check.h"

#include <QDate>
#include <QLocale>

#include <algorithm>
#include <cmath>
#include <limits>

namespace fugue {

namespace {

QString monthName(const QString &month) {
    const QDate date = QDate::fromString(month + QStringLiteral("-01"), Qt::ISODate);
    return date.isValid() ? QLocale::c().monthName(date.month(), QLocale::LongFormat) : month;
}

} // namespace

bool BudgetFigure::over() const {
    using Wide = __int128;
    return Wide(spend.taken()) + Wide(estimate) > Wide(budget);
}

BudgetFigure::State BudgetFigure::state() const {
    using Wide = __int128;
    if (over())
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
    QJsonObject json{{"instance", instance},
                     {"month", spend.month},
                     {"budget_usd", usdOf(budget)},
                     {"spent_usd", usdOf(spend.spent)},
                     {"reserved_usd", usdOf(spend.reserved)},
                     {"remaining_usd", usdOf(remaining())},
                     {"unknown_jobs", spend.unknown},
                     {"estimate_usd", usdOf(estimate)},
                     {"at_least", atLeast},
                     {"approximate", approximate},
                     {"unpriced", unpriced},
                     {"nodes", nodes},
                     {"runs", runs},
                     {"state", stateName()},
                     {"percent", percentAfter()}};
    if (asksOver || asksUnpriced) { // the window's question only
        json.insert("asks_over", asksOver);
        json.insert("asks_unpriced", asksUnpriced);
    }
    return json;
}

BudgetFigure BudgetFigure::fromJson(const QJsonObject &json) {
    const auto nano = [&](const char *key) { return NanoUsd(std::llround(json.value(QLatin1String(key)).toDouble() * double(kNanoPerUsd))); };
    BudgetFigure figure;
    figure.instance = json.value("instance").toString();
    figure.budget = nano("budget_usd");
    figure.spend.month = json.value("month").toString();
    figure.spend.spent = nano("spent_usd");
    figure.spend.reserved = nano("reserved_usd");
    figure.spend.unknown = json.value("unknown_jobs").toInt();
    figure.estimate = nano("estimate_usd");
    figure.nodes = json.value("nodes").toInt();
    figure.atLeast = json.value("at_least").toBool();
    figure.approximate = json.value("approximate").toBool();
    figure.unpriced = json.value("unpriced").toBool();
    figure.runs = std::max(1, json.value("runs").toInt(1));
    figure.asksOver = json.value("asks_over").toBool();
    figure.asksUnpriced = json.value("asks_unpriced").toBool();
    return figure;
}

QList<BudgetFigure> budgetFigures(const CostEstimate &estimate, const QList<ProviderInstance> &instances, const SpendLedger &ledger, int runs) {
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
        figure.estimate = own.nano > std::numeric_limits<NanoUsd>::max() / std::max(1, runs) ? std::numeric_limits<NanoUsd>::max() : own.nano * std::max(1, runs);
        figure.runs = std::max(1, runs);
        figure.nodes = own.nodes;
        figure.atLeast = own.atLeast();
        figure.approximate = own.approximate;
        figure.unpriced = !own.unknown.isEmpty();
        figures.append(figure);
    }
    return figures;
}

Error budgetExceededError(const BudgetFigure &figure, const QString &node, BudgetWay way) {
    const QString month = monthName(figure.spend.month);
    QString message = QStringLiteral("%1 would go past its monthly budget of %2: %3 costs %4%5, and %6 of the budget for %7 is already spent or held by runs going.")
                          .arg(figure.instance, roughAmount(figure.budget, false), node.isEmpty() ? QStringLiteral("this run") : QStringLiteral("node %1").arg(node),
                               figure.atLeast ? QStringLiteral("at least ") : QString(), roughAmount(figure.estimate, !figure.atLeast),
                               roughAmount(figure.spend.taken(), true), month);
    if (figure.unpriced)
        message += QStringLiteral(" Some of its nodes have no price either, so it may cost more.");
    return makeError(QStringLiteral("budget_exceeded"), message,
                     way == BudgetWay::Flag ? QStringLiteral("Run it with --over-budget %1 to go past the budget, or raise it in Settings > Providers.").arg(figure.instance)
                                            : QStringLiteral("Raise the budget in Settings > Providers."));
}

Error budgetUnpricedError(const QString &instance, NanoUsd budget, const QStringList &nodes, BudgetWay way) {
    return makeError(QStringLiteral("budget_unpriced"),
                     QStringLiteral("%1 has a monthly budget of %2, and %3 of this run (%4) cannot be priced, so it cannot be kept to the budget.")
                         .arg(instance, roughAmount(budget, false), nodes.size() == 1 ? QStringLiteral("a node") : QStringLiteral("%1 nodes").arg(nodes.size()),
                              nodes.join(QStringLiteral(", "))),
                     way == BudgetWay::Flag ? QStringLiteral("Run it with --over-budget %1 to send it anyway, or give the model a price.").arg(instance)
                                            : QStringLiteral("Give the model a price, or take the budget off in Settings > Providers."));
}

Error budgetLedgerError(const QString &instance, const QString &problem) {
    return makeError(QStringLiteral("invalid_json"), QStringLiteral("%1 has a monthly budget, and the ledger that keeps it cannot be used: %2").arg(instance, problem),
                     QStringLiteral("Fix or remove the file: until then no monthly budget can be kept."));
}

Errors budgetRefusals(const QList<BudgetFigure> &figures, const BudgetLeave &leave, const CostEstimate &estimate, BudgetWay way, const QString &ledgerProblem) {
    Errors refusals;
    for (const BudgetFigure &figure : figures) {
        if (!ledgerProblem.isEmpty()) {
            if (!leave.over.contains(figure.instance))
                refusals.append(budgetLedgerError(figure.instance, ledgerProblem));
        } else if (figure.over() && !leave.over.contains(figure.instance)) {
            refusals.append(budgetExceededError(figure, {}, way));
        } else if (figure.unpriced && !leave.unpriced.contains(figure.instance)) {
            QStringList nodes;
            for (const QString &path : estimate.unknown)
                if (estimate.instanceOf.value(path) == figure.instance)
                    nodes << path;
            refusals.append(budgetUnpricedError(figure.instance, figure.budget, nodes, way));
        }
    }
    return refusals;
}

} // namespace fugue
