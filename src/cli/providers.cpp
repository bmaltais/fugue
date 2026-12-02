// `fugue provider list` (spec 13.1, 8.2, 8.12): the provider instances of providers.json, each with where it runs and, for a service that
// may bill per job, its monthly budget (#403 part 4) with what this month's runs have spent and hold. It asks no provider anything: nothing is
// started and no network is reached, so it answers at once; the capabilities and status of an instance are `fugue model list`'s and the window's.

#include <QJsonArray>
#include <QJsonObject>

#include "cli/commands.h"
#include "engine/budget_check.h"
#include "engine/cost_estimate.h"
#include "engine/providers.h"
#include "engine/remote_consent.h"
#include "engine/spend_ledger.h"

namespace fugue::cli {

namespace {

QString placementName(Placement placement) {
    switch (placement) {
    case Placement::ThisMachine:
        return QStringLiteral("this machine");
    case Placement::OwnHost:
        return QStringLiteral("your network");
    case Placement::OffMachine:
        break;
    }
    return QStringLiteral("cloud");
}

double usd(NanoUsd nano) { return double(nano) / double(kNanoPerUsd); }

} // namespace

Reply providerList(const Command &, Context &) {
    const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath());
    if (!loaded)
        return Reply::failure(loaded.errors());
    const SpendLedger ledger;
    QJsonArray listed;
    QStringList lines;
    for (const ProviderInstance &instance : loaded.value()) {
        const Placement placement = placementOf(instance);
        QJsonObject entry{{"name", instance.name},
                          {"type", instance.type},
                          {"enabled", instance.enabled},
                          {"address", instance.address},
                          {"placement", placementName(placement)},
                          {"bills_per_job", mayBillPerJob(instance)}};
        QString text = QStringLiteral("%1  %2  %3%4").arg(instance.name, instance.type, placementName(placement), instance.enabled ? QString() : QStringLiteral("  (off)"));
        if (mayBillPerJob(instance)) {
            const Spend spend = ledger.spend(instance.name);
            const std::optional<NanoUsd> budget = monthlyBudget(instance);
            QJsonObject month{{"month", spend.month},
                              {"spent_usd", usd(spend.spent)},
                              {"reserved_usd", usd(spend.reserved)},
                              {"unknown_jobs", spend.unknown}};
            text += QStringLiteral("  %1 spent").arg(budgetAmount(spend.spent));
            if (spend.reserved > 0)
                text += QStringLiteral(", %1 held").arg(budgetAmount(spend.reserved));
            if (budget) {
                month.insert("budget_usd", usd(*budget));
                month.insert("remaining_usd", usd(spend.taken() >= *budget ? 0 : *budget - spend.taken()));
                text += QStringLiteral(" of a budget of %1 (%2 left) in %3").arg(budgetAmount(*budget), budgetAmount(spend.taken() >= *budget ? 0 : *budget - spend.taken(), false), spend.month);
            } else {
                text += QStringLiteral(" in %1, no budget").arg(spend.month);
            }
            entry.insert("spend", month);
        }
        listed.append(entry);
        lines << text;
    }
    Reply reply = Reply::success(QJsonObject{{"providers", listed}, {"path", providersPath()}}, lines.join(QLatin1Char('\n')));
    if (const QString problem = ledger.problem(); !problem.isEmpty()) {
        Error warning = makeError(QStringLiteral("invalid_json"), problem, QStringLiteral("No monthly budget is kept until the file is fixed or removed."));
        warning.severity = Error::Severity::Warning;
        reply.errors << warning;
    }
    return reply;
}

} // namespace fugue::cli
