#pragma once

// What a run's paid jobs cost, as it is recorded (#403, spec 8.12 and 9.4): for each job, the price (engine/price.h) applied to what the job
// used (costOfJob, the sum the estimate before a run makes too), added up for a node (a mapped node's items, a node of several jobs) and for the run.
// No vendor answers with a dollar amount, so a recorded cost is always an estimate (`estimated`), and it is never lower than the bill without
// saying so:
//   - `at_least` when a job's cost is not known (a job that failed or was cancelled after it was sent, unless the vendor says it is free; a price
//     with no figure for what was used), or the vendor bills what the price does not count (an input picture, Gemini's prompt tokens);
//   - `unknown` when nothing priced is above zero and a job could not be priced: `usd` is then no figure;
//   - `approximate` when a price used is not confirmed on the vendor's page ("about").
// A job that is cached costs nothing and is not recorded at all: a node that did not run has no cost.

#include <QJsonObject>
#include <QString>

#include <optional>

#include "engine/price.h"

namespace fugue {

struct JobCost;

struct CostRecord {
    NanoUsd nano = 0;          // the jobs that could be priced, added
    int priced = 0;            // the jobs whose cost is worked out (one the vendor does not bill is priced: zero)
    int unpriced = 0;          // the jobs whose cost nobody knows
    bool approximate = false;
    bool floor = false;        // a job's figure is a floor: the vendor bills what the price does not count
    QJsonObject tokens;        // Gemini's usageMetadata tokens, added over the jobs, kept beside the figure and not priced

    // A job priced from what it used; `usage` is the result's `stats.usage`.
    static CostRecord ofJob(const JobCost &cost, const QJsonObject &usage = {});
    // A job the vendor does not bill (spec 8.7: fal's 5xx, Replicate's failed, Gemini's refused): exactly nothing.
    static CostRecord free();
    // A job that failed or was cancelled after it was sent, or whose cost cannot be worked out.
    static CostRecord unknownJob();

    // Something to say: a paid job went out.
    bool any() const { return priced + unpriced > 0; }
    bool atLeast() const { return unpriced > 0 || floor; }
    // Nothing priced is above zero and something is unknown: a free job (the vendor does not bill it) beside one nobody can price is still "cost unknown", never "at least $0".
    bool unknown() const { return nano == 0 && unpriced > 0; }

    void add(const CostRecord &other);

    // {"usd", "estimated": true, "approximate", "at_least", "unknown", "tokens"?}: `usd` is the integer sum divided once.
    QJsonObject toJson() const;
    // The words a person reads: "$0.042", "about $0.042", "at least $0.042", "unknown".
    QString line() const;
    // Which of the four it is, for a caller that makes its own words (the window): "exact", "about", "at_least" or "unknown".
    QString kind() const;
    QString amount() const; // the figure as `line` shows it, without the kind: "$0.042" (rounded as `line` has it)
};

// What run.json or an event holds, back as a record of its own; its counts are not kept, so only what `toJson` says is read: nothing when it
// holds no `usd`.
std::optional<CostRecord> costFromJson(const QJsonValue &value);

} // namespace fugue
