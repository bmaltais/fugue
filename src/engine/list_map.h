#pragma once

// Lists and mapping (spec 2.7, #785), as pure functions: which runs a node makes from the values that reached
// its inputs, and how the runs' outputs join into the node's. The scheduler resolves the values and calls the
// kernel once per call of the plan; nothing here reads a file or runs a kernel.
//
//   - An input that takes one value (the caller lists these in MapRequest::inputs) and gets a list of two or
//     more items maps. Every such list has the same number of items N, and run k takes item k of each (zip);
//     every other input gives its one value to each run. A list of one item is that item.
//   - Lists of different lengths are `list_length_mismatch` (a deviation from ComfyUI, which repeats the last
//     item of the shorter ones in silence).
//   - An empty list on an input that maps skips the node (`upstream_empty`).
//   - A node with a lazy input is never mapped (`list_not_mapped`).
//   - Count (an integer input declared `count_of: <seed input>`) makes each run call the kernel c times, at
//     the seed plus i wrapping past the seed input's max to its min. Order is run-major: all of the first
//     run's calls, then the next run's. Count itself reaches no call.
//   - At most 256 calls (`value_out_of_range`), before any runs.
//
// Messages say "item" counting from 1; every index in a struct counts from 0.

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <optional>

#include "engine/result.h"
#include "engine/value.h"

namespace fugue {

// The most calls one node makes (2.7).
constexpr int kMaxMappedItems = 256;

// An input that takes one value, so that a list on it maps.
struct MapInput {
    QString name;  // the input's name, the key in the values
    QString label; // what a message calls it: "Latent"
    QString noun;  // what its items are, plural: "latents"
    // The input takes a list (`list: true`) and maps only because Each item marks its link (2.7): a run gets its item as a list of one,
    // as every run of a node with that input does, not as a bare value.
    bool keepList = false;
};

// The Count of 2.7: the input that holds the count, and the seed input it steps.
struct MapCount {
    QString countInput; // left out of every call's values
    QString seedInput;
    qint64 seedMin = 0;
    qint64 seedMax = 0;
};

struct MapRequest {
    QString title;    // the node's name for messages: "Sampler"
    Values values;    // every input as it reached the node: lists are List values
    QList<MapInput> inputs;  // the inputs that take one value, whether or not they got a list
    bool hasLazyInput = false;
    std::optional<MapCount> count;
};

// One call of the kernel.
struct MapCall {
    Values values;                  // the call's inputs: the item of each list, the seed of the call; no Count
    int run = 0;                    // which run of the node, 0-based (the item of the mapped lists)
    int index = 0;                  // 0-based over all the node's calls
    QMap<QString, int> from;        // each input that mapped: the index of the item of its list this call took
    std::optional<qint64> seed;     // the call's own seed, when the node has a Count
};

struct MapPlan {
    bool skipEmpty = false; // an input that maps got an empty list: the node is skipped as upstream_empty
    QList<MapCall> calls;   // one call, unchanged, when nothing maps and there is no Count
    // More than one call. A node whose lists have one item each, or Count 1, is not mapped.
    bool mapped() const { return calls.size() > 1; }
    QStringList over;       // the inputs whose lists mapped (two or more items)
    int count = 1;          // the Count that was applied, 1 when the node has none
    int runs = 1;           // how many runs the lists make (N), before Count
};

// The calls of a node. Errors: list_length_mismatch (names both inputs and both counts), list_not_mapped,
// value_out_of_range (more than kMaxMappedItems calls, or a Count below 1); the error's `input` is set where it
// names one, and `node` is the scheduler's to fill.
Result<MapPlan> planMapping(const MapRequest &request);

// The seed of call i of a Count that starts at `base`: base + i, wrapping past `max` to `min`.
qint64 wrapSeed(qint64 base, int i, qint64 min, qint64 max);

// The largest seed: 2^53 - 1, what a number holds exactly (spec 2.1).
constexpr qint64 kMaxSeed = (qint64(1) << 53) - 1;
// A seed input's range: its min and max, held inside 0 to kMaxSeed (a manifest that gives none, or gives more, still gets the
// seeds a number holds exactly).
struct SeedRange {
    qint64 low = 0;
    qint64 high = kMaxSeed;
};
SeedRange seedRange(std::optional<double> min, std::optional<double> max);
// The seed moved by `steps` and held inside `range`: a step at an end stays there (no wrap, unlike wrapSeed), and a seed outside
// the range comes to its nearest end. Whole numbers all the way, so a seed beyond 2^31 or up to 2^53 - 1 is exact.
qint64 steppedSeed(qint64 seed, qint64 steps, SeedRange range);

// A node's outputs from the outputs of its calls, in call order (2.7). For each name in `outputs`, a value that is
// a list adds its items, any other value is one item, and an empty value leaves its call out and is warned
// (`list_items_dropped`, naming the calls, counted from 1). The list is the output; one item is that value; none is
// empty. Names not in `outputs` are not kept.
Result<Values> mergeOutputs(const QString &title, const QList<Values> &calls, const QStringList &outputs);

} // namespace fugue
