#pragma once

// What a run will cost, before it (#403, spec 8.12): the prices of the paid services (engine/price.h) applied to what the check
// (checkGraph) already knows, as estimateRunTime does for the time: which nodes would run (the stale ones; a cached or frozen node
// costs nothing), where each is routed and by which model, the size of the pictures, the items of a mapped node.
//
// A node is counted when it is routed to a service that bills per job: a provider on the internet (fal.ai, Replicate, Gemini,
// Cloudflare) or a provider module. This computer's own models (omarchy and the hosts paired with it), a model server at an address,
// the Fugue helper, an ssh host and RunPod cost nothing here (RunPod's own cost row stays). A node of a billed service whose model has no
// price, or whose service says none, is "unknown", never free. The total is not a promise: it is
//   - "at least" when a node's cost is not known (no price, a size or a step count it needs is not written, a model that is no
//     table's), when the items of a mapped node are not known (counted as one), when some of its items cannot be priced or which of
//     them run (the others are cached) is not known and they differ (the cheapest count), when a picture goes in that the price does
//     not cover (the vendor bills input pictures and the terms do not say how much, or an input's size is not known), or when the
//     vendor bills the prompt's tokens beside the picture (Gemini: `prompt_unpriced`);
//   - "about" when a price used is not confirmed on the vendor's page (`approximate`);
//   - exact otherwise, to the nano-dollar.
// A figure shown rounds up when it is exact or "about" and down when it is "at least", so it is never on the wrong side of the bill.
//
// The size a node asks for is worked out here, from the route, the model and the node's own inputs, reading no file (the check's sizes
// are not used: the service may make another size than the one asked for, and a node does not know which service serves it): for an Edit
// Image the first reference's own size, for a Generate Image with a start image that picture fitted to the sides written, else the sides
// written (both numbers), the model's default for a side not written, and, when no size is sent, the vendor's own (the price's
// `unset_size`); not known otherwise. A size that a file or a run settles is not known. The service then makes of it what the provider
// sends (the price's `output_sides`, `output_megapixels`, a Gemini tier). Input pictures are counted at the size they are sent at
// (engine/picture_fit.h, the price's `input_max_side`). A mapped node is priced item by item where its inputs are listed on the node;
// what a link brings that changes from item to item is not known.

#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>

#include "engine/price.h"

namespace fugue {

struct CompiledGraph;
struct Description;
struct GraphCheck;
struct NodeType;
struct OfferedModel;
struct ProviderInstance;
class Registry;
class Value;

// A service that bills for its models (the one test of the estimate and of the record): an instance that runs off this machine (placementOf: a
// provider on the internet, a module at an address out there), or one whose describe states a price (a module that runs here and charges, or
// gave a price that was refused: it bills, and its node is unknown). A module that runs here and states no price is free. This computer's own
// models (omarchy, and a host paired with it), a model server at an address, the Fugue helper, an ssh host and RunPod (its own cost row stays)
// are never in it. `description` is what the instance said of itself; null when it did not answer.
bool billsPerJob(const ProviderInstance &instance, const Description *description);
// Whether an instance could be one that bills, before it has said anything of itself: not this computer's own (omarchy, a helper, an ssh host, a
// model server at an address, RunPod). A cheap precondition for asking describe at all, as a run does that has no service off this machine.
bool mayBillPerJob(const ProviderInstance &instance);

// What one job cost, once it came back (#403, the record; the estimate before a run is the same sum made from what the check knows): the price
// applied to what the provider says it used, `used` of the job's result (spec 8.1): the size of the picture it made (`width`, `height`; none: the
// vendor's own size, the price's `unset_size`), `steps` (none: the model's default in `defaults`), the megapixels it sent (`megapixels`, Replicate), and
// the pictures that went in at the size they were sent at (`input_pictures`, as inputPicturesOf says). One function with the estimate's: a figure
// before and after a run differ only where the run did.
struct JobCost {
    std::optional<NanoUsd> nano; // nothing: a size or a step count the price needs is not in `used`, and the model has no default
    bool inputsUnpriced = false; // the figure is a floor: an input picture the price does not cover, or the prompt's tokens
    bool approximate = false;    // the price is not confirmed on the vendor's page
};
JobCost costOfJob(const Price &price, const QJsonObject &defaults, const QJsonObject &used);

// What one item of a node costs when the run is about to send it (#403 part 4, the monthly budget's last line): the estimate's own sums for the
// values the node has now, `inputs` as the run resolved them (a number a link brought is a number, a picture has its size), where the check
// before the run only had what was written. A model with no price, or a size or step count its price needs that is not there (no default of
// the model's, no size the vendor names), has no figure. The node's own `request()` is the rule for what is sent (engine/picture_fit.h).
JobCost costOfNodeItem(const OfferedModel &model, const NodeType &type, const QMap<QString, Value> &inputs);

// "$0.042" from nano-dollars: four decimals (the prices have that many), cents from ten dollars up. Up for a figure that is exact or about, down for
// an "at least" one, so it is never on the wrong side of the bill.
QString roughAmount(NanoUsd nano, bool up);

struct CostEstimate {
    NanoUsd nano = 0;             // the nodes that would run and could be priced, added (each times its items)
    int nodes = 0;                // the nodes of a paid service that would run
    int known = 0;                // of those, the ones whose cost could be worked out
    int cached = 0;               // the nodes of a paid service served from the cache
    bool approximate = false;     // a price that went into `nano` is not confirmed on the vendor's page
    QStringList approximateIn;    // path ids: a node whose price is not confirmed on the vendor's page
    QMap<QString, QString> instanceOf; // path id -> the instance it is routed to, for each node counted in `nodes`
    QStringList services;         // those instances, each once, in the order of the graph
    QStringList unknown;          // path ids: no price, or a size or steps the price needs is not known
    QStringList uncounted;        // path ids: the number of items is not known before the run (counted as one)
    QStringList partial;          // path ids: an item of a mapped node could not be priced, or which of its items run is not known and they differ
    QStringList inputsUnpriced;   // path ids: a picture goes in that the price does not cover, or whose size is not known; or the prompt is billed
    QMap<QString, QString> refused; // path id -> the words for a price that was given and refused (parsePrice)
    QMap<QString, NanoUsd> perNode; // each priced node that would run, its cost times its items

    // Something to say: a node of a paid service would run, or only cached ones of it exist (nothing to pay).
    bool hasEstimate() const { return nodes > 0 || cached > 0; }
    // `nano` is at least what it says.
    bool atLeast() const { return known < nodes || !uncounted.isEmpty() || !partial.isEmpty() || !inputsUnpriced.isEmpty(); }

    // The same estimate for the nodes routed to one instance (`services` names them): what that service alone would charge for this
    // workflow. Its `cached` is not kept.
    CostEstimate ofService(const QString &instance) const;
    // Which words say it (the window makes its own, in the person's language): "none" (no paid node would run: nothing to pay), "unknown"
    // (no node could be priced), "at_least", "about" (a price used is not confirmed) or "exact".
    QString kind() const;
    // The figure as `line` shows it, "$0.042": up for "exact" and "about", down for "at_least"; empty for "none" and "unknown".
    QString amount() const;

    // {"usd", "kind", "amount", "nodes", "known", "cached", "at_least", "approximate", "unknown", "uncounted", "partial", "inputs_unpriced", "refused":
    // {path id: words}, "node_usd": {path id: usd}, "services": [{"name", "usd", "kind", "amount", "nodes", "known", "at_least", "approximate"}]}.
    // `usd` is the integer sum divided once, so the figures do not drift.
    QJsonObject toJson() const;
    // "$0.042", "about $0.042", "at least $0.042", "unknown: 2 nodes cannot be priced", "nothing to pay: every paid node is cached".
    QString line() const;
};

// The estimate of a check. `described` is what each provider instance said of itself (GraphCheck::described), where the prices are.
CostEstimate estimateCost(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry,
                          const QMap<QString, Description> &described);

} // namespace fugue
