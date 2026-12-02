#include "engine/run_cost.h"

#include <cmath>
#include <limits>

#include "engine/cost_estimate.h"

namespace fugue {

CostRecord CostRecord::ofJob(const JobCost &cost, const QJsonObject &usage) {
    CostRecord record;
    if (cost.nano) {
        record.nano = *cost.nano;
        record.priced = 1;
        record.floor = cost.inputsUnpriced;
        record.approximate = cost.approximate;
    } else {
        record.unpriced = 1;
    }
    record.tokens = usage;
    return record;
}

CostRecord CostRecord::free() {
    CostRecord record;
    record.priced = 1;
    return record;
}

CostRecord CostRecord::unknownJob() {
    CostRecord record;
    record.unpriced = 1;
    return record;
}

void CostRecord::add(const CostRecord &other) {
    nano = nano > std::numeric_limits<NanoUsd>::max() - other.nano ? std::numeric_limits<NanoUsd>::max() : nano + other.nano;
    priced += other.priced;
    unpriced += other.unpriced;
    approximate = approximate || other.approximate;
    floor = floor || other.floor;
    for (auto it = other.tokens.begin(); it != other.tokens.end(); ++it)
        tokens.insert(it.key(), tokens.value(it.key()).toDouble() + it.value().toDouble());
}

QJsonObject CostRecord::toJson() const {
    QJsonObject json{{"usd", double(nano) / double(kNanoPerUsd)},
                     {"estimated", true},
                     {"approximate", approximate},
                     {"at_least", atLeast()},
                     {"unknown", unknown()}};
    if (!tokens.isEmpty())
        json.insert("tokens", tokens);
    return json;
}

QString CostRecord::kind() const {
    return unknown() ? QStringLiteral("unknown") : atLeast() ? QStringLiteral("at_least") : approximate ? QStringLiteral("about") : QStringLiteral("exact");
}

QString CostRecord::amount() const { return unknown() ? QString() : roughAmount(nano, !atLeast()); }

QString CostRecord::line() const {
    const QString kind = this->kind();
    if (kind == QLatin1String("unknown"))
        return QStringLiteral("unknown");
    return (kind == QLatin1String("at_least") ? QStringLiteral("at least ") : kind == QLatin1String("about") ? QStringLiteral("about ") : QString()) + amount();
}

std::optional<CostRecord> costFromJson(const QJsonValue &value) {
    const QJsonObject json = value.toObject();
    if (!json.value("usd").isDouble())
        return std::nullopt;
    CostRecord record;
    const double usd = json.value("usd").toDouble();
    if (!std::isfinite(usd) || usd < 0 || usd > 9e9)
        return std::nullopt;
    record.nano = NanoUsd(std::llround(usd * double(kNanoPerUsd)));
    record.approximate = json.value("approximate").toBool();
    if (json.value("unknown").toBool())
        record.unpriced = 1;
    else
        record.priced = 1;
    if (json.value("at_least").toBool() && !json.value("unknown").toBool())
        record.floor = true; // the counts are gone: a floor is a floor
    record.tokens = json.value("tokens").toObject();
    return record;
}

} // namespace fugue
