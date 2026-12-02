#pragma once

// What a run will cost, before it (#403, spec 8.12): the prices of the paid services (engine/price.h) applied to what the check
// (checkGraph) already knows, as estimateRunTime does for the time: which nodes would run (the stale ones; a cached or frozen node
// costs nothing), where each is routed and by which model, the size of the pictures, the items of a mapped node.
//
// Only a node routed to a service that states prices is counted (an instance whose models have a price, or a refused one): this
// computer's own helper, a paired host and RunPod cost nothing here (RunPod's own cost row stays). A node of such a service whose
// model has no price is "unknown", never free. The total is not a promise: it is
//   - "at least" when a node's cost is not known (no price, a size or a step count it needs is not written, a model that is no
//     table's), when the items of a mapped node are not known (counted as one), or when a picture goes in that the price does not
//     cover (the vendor bills input pictures and the terms do not say how much, or an input's size is not known);
//   - "about" when a price used is not confirmed on the vendor's page (`approximate`);
//   - exact otherwise, to the nano-dollar.
// A prompt's text tokens (Gemini bills them beside the picture) are not counted: a fraction of a cent.
//
// The output size of a node is the check's (`sizes`, port "image": Generate Image and Edit Image predict what they send), else, for an
// Edit Image, the first reference's own size, else the written width and height (both numbers; with a start image only those), else
// the model's default for a side not written, else, when no size is sent, the vendor's own (the price's `unset_size`); else not known.
// Input pictures are counted at the size they are sent at (engine/picture_fit.h, the price's `input_max_side`).

#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>

#include "engine/price.h"

namespace fugue {

struct CompiledGraph;
struct Description;
struct GraphCheck;
class Registry;

struct CostEstimate {
    NanoUsd nano = 0;             // the nodes that would run and could be priced, added (each times its items)
    int nodes = 0;                // the nodes of a paid service that would run
    int known = 0;                // of those, the ones whose cost could be worked out
    int cached = 0;               // the nodes of a paid service served from the cache
    bool approximate = false;     // a price that went into `nano` is not confirmed on the vendor's page
    QStringList unknown;          // path ids: no price, or a size or steps the price needs is not known
    QStringList uncounted;        // path ids: the number of items is not known before the run (counted as one)
    QStringList inputsUnpriced;   // path ids: a picture goes in that the price does not cover, or whose size is not known
    QMap<QString, QString> refused; // path id -> the words for a price that was given and refused (parsePrice)
    QMap<QString, NanoUsd> perNode; // each priced node that would run, its cost times its items

    // Something to say: a node of a paid service would run, or only cached ones of it exist (nothing to pay).
    bool hasEstimate() const { return nodes > 0 || cached > 0; }
    // `nano` is at least what it says.
    bool atLeast() const { return known < nodes || !uncounted.isEmpty() || !inputsUnpriced.isEmpty(); }

    // {"usd", "nodes", "known", "cached", "at_least", "approximate", "unknown", "uncounted", "inputs_unpriced", "refused": {path id:
    // words}, "node_usd": {path id: usd}}. `usd` is the integer sum divided once, so the figures do not drift.
    QJsonObject toJson() const;
    // "$0.042", "about $0.042", "at least $0.042", "unknown: 2 nodes cannot be priced", "nothing to pay: every paid node is cached".
    QString line() const;
};

// The estimate of a check. `described` is what each provider instance said of itself (GraphCheck::described), where the prices are.
CostEstimate estimateCost(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry,
                          const QMap<QString, Description> &described);

} // namespace fugue
