#include "engine/list_map.h"

#include <algorithm>
#include <cmath>

namespace fugue {

namespace {

QString countNoun(int n, const QString &plural) {
    return QStringLiteral("%1 %2").arg(n).arg(plural);
}

} // namespace

qint64 wrapSeed(qint64 base, int i, qint64 min, qint64 max) {
    if (i == 0 || max <= min)
        return base;
    // Unsigned arithmetic: max - min + 1 may not fit a signed 64-bit range for extreme bounds.
    const quint64 span = quint64(max) - quint64(min) + 1; // 0 means the whole 64-bit range
    const quint64 offset = quint64(base) - quint64(min);
    const quint64 moved = span == 0 ? offset + quint64(i) : (offset % span + quint64(i)) % span;
    return qint64(quint64(min) + moved);
}

SeedRange seedRange(std::optional<double> min, std::optional<double> max) {
    SeedRange range;
    if (min)
        range.low = std::clamp(qint64(std::ceil(std::clamp(*min, 0.0, double(kMaxSeed)))), qint64(0), kMaxSeed);
    if (max)
        range.high = std::clamp(qint64(std::floor(std::clamp(*max, 0.0, double(kMaxSeed)))), qint64(0), kMaxSeed);
    range.high = std::max(range.high, range.low);
    return range;
}

qint64 steppedSeed(qint64 seed, qint64 steps, SeedRange range) {
    // Both are inside 0 to 2^53 - 1 and `steps` is small, so the sum cannot overflow; a huge step is held first.
    const qint64 held = std::clamp(steps, -kMaxSeed, kMaxSeed);
    return std::clamp(std::clamp(seed, range.low, range.high) + held, range.low, range.high);
}

Result<MapPlan> planMapping(const MapRequest &request) {
    struct Mapping {
        MapInput input;
        QList<Value> items;
    };
    QList<Mapping> mapping; // inputs that got a list of two or more items
    Values common = request.values;
    bool emptyList = false;
    for (const MapInput &input : request.inputs) {
        const Value value = request.values.value(input.name);
        if (!value.isList())
            continue;
        const QList<Value> items = value.items();
        if (items.isEmpty()) {
            emptyList = true;
            continue;
        }
        if (items.size() == 1) { // a list of one item is that item
            common.insert(input.name, input.keepList ? value : items.first());
            continue;
        }
        mapping.append({input, items});
    }
    MapPlan plan;
    if (emptyList) {
        plan.skipEmpty = true;
        return plan;
    }

    if (!mapping.isEmpty() && request.hasLazyInput) {
        Error error = makeError(
            QStringLiteral("list_not_mapped"),
            QStringLiteral("%1 chooses one side for the whole run and cannot run once per item.").arg(request.title),
            QStringLiteral("Link one value into %1, or pick the item you want first.").arg(mapping.first().input.label));
        error.input = mapping.first().input.name;
        return error;
    }

    int runs = 1;
    if (!mapping.isEmpty()) {
        runs = int(mapping.first().items.size());
        for (const Mapping &other : mapping) {
            if (other.items.size() == runs)
                continue;
            const Mapping &first = mapping.first();
            Error error = makeError(
                QStringLiteral("list_length_mismatch"),
                QStringLiteral("%1 gets %2 on %3 and %4 on %5. Lists linked into one node must have the same number of items, or one.")
                    .arg(request.title, countNoun(runs, first.input.noun), first.input.label,
                         countNoun(int(other.items.size()), other.input.noun), other.input.label),
                QStringLiteral("Make the lists the same length, or link a single value into one of them."));
            error.input = other.input.name;
            return error;
        }
    }

    int count = 1;
    if (request.count) {
        count = request.values.value(request.count->countInput).number() >= 1
                    ? int(request.values.value(request.count->countInput).number())
                    : 0;
        if (count < 1) {
            Error error = makeError(QStringLiteral("value_out_of_range"),
                                    QStringLiteral("%1's count must be at least 1.").arg(request.title));
            error.input = request.count->countInput;
            return error;
        }
        common.remove(request.count->countInput);
    }
    const qint64 total = qint64(runs) * count;
    if (total > kMaxMappedItems) {
        Error error = makeError(QStringLiteral("value_out_of_range"),
                                QStringLiteral("%1 would make %2 items; a node makes at most %3.")
                                    .arg(request.title).arg(total).arg(kMaxMappedItems),
                                QStringLiteral("Shorten the lists or lower the count."));
        if (request.count)
            error.input = request.count->countInput;
        else if (!mapping.isEmpty())
            error.input = mapping.first().input.name;
        return error;
    }

    for (const Mapping &m : mapping)
        plan.over << m.input.name;
    plan.count = count;
    plan.runs = runs;
    for (int run = 0; run < runs; ++run) {
        for (int i = 0; i < count; ++i) {
            MapCall call;
            call.values = common;
            call.run = run;
            call.index = run * count + i;
            for (const Mapping &m : mapping) {
                const Value item = m.items.at(run);
                call.values.insert(m.input.name, m.input.keepList ? Value::list({item}) : item);
                call.from.insert(m.input.name, run);
            }
            if (request.count) {
                // The run's own seed: a list of seeds maps like any other, so each run counts up from its item's.
                const qint64 base = qint64(call.values.value(request.count->seedInput).number());
                call.seed = wrapSeed(base, i, request.count->seedMin, request.count->seedMax);
                call.values.insert(request.count->seedInput, Value(*call.seed));
            }
            plan.calls.append(call);
        }
    }
    return plan;
}

Result<Values> mergeOutputs(const QString &title, const QList<Values> &calls, const QStringList &outputs) {
    Values merged;
    Errors warnings;
    for (const QString &name : outputs) {
        QList<Value> items;
        QStringList dropped;
        for (int k = 0; k < calls.size(); ++k) {
            const Value value = calls.at(k).value(name);
            if (value.isEmpty())
                dropped << QString::number(k + 1);
            else if (value.isList())
                items += value.items();
            else
                items.append(value);
        }
        if (!dropped.isEmpty() && dropped.size() < calls.size()) {
            Error warning = makeError(
                QStringLiteral("list_items_dropped"),
                QStringLiteral("%1 gave no %2 for item %3 of %4, so the list leaves %5 out.")
                    .arg(title, name, dropped.join(QStringLiteral(", ")))
                    .arg(calls.size())
                    .arg(dropped.size() == 1 ? QStringLiteral("it") : QStringLiteral("them")));
            warning.severity = Error::Severity::Warning;
            warning.output = name;
            warnings << warning;
        }
        if (items.isEmpty())
            continue; // empty in every run: empty
        merged.insert(name, items.size() == 1 ? items.first() : Value::list(items));
    }
    return Result<Values>(merged, warnings);
}

} // namespace fugue
