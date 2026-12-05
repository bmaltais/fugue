#pragma once

// The compiler (spec 4.8, 9.1): turns a workflow Document into the flat
// CompiledGraph the engine runs and `fugue compile` prints.
//
// compile() checks meaning, which Document::load leaves out, and reports
// every problem at once as structured errors (13.3):
//   - every node type exists (unknown_node_type) and its major version
//     matches the installed one (node_version_mismatch, 3.6);
//   - every link names an existing node (unknown_link_source) and output
//     (unknown_output), and the types are compatible (type_mismatch, 2.3);
//   - every input is known (unknown_input), required inputs are set
//     (missing_input), literals fit their constraints and choices
//     (checkLiteral), list inputs their item counts (value_out_of_range);
//   - no cycles (cycle) and no group recursion (group_recursion);
//   - a node of a pack the user has not trusted at its installed version (pack_untrusted),
//     when the caller passes `trusted`;
//   - pinned providers exist (unknown_provider), when the caller passes the
//     configured names.
// Warnings: nodes not part of any output (not_part_of_output), and inputs a
// node's installed type lacks because it is an older minor version (3.6).
//
// Where errors point: an error about a node sets `node` to its path id
// ("g7/shrink" for node shrink inside group instance g7). Values are checked
// where they are used, so a bad value given to a group's exposed input is
// reported on the inner node and input it drives (13.3's example). Problems
// with the group's face (an unknown exposed input name on the instance, a
// target or output that does not resolve) are reported on the instance's
// path id with `input` or `output` set to the exposed name. A broken node
// does not cause follow-on errors: links from a node of unknown type are not
// checked further.
//
// compile() is pure: it reads no files and asks no provider anything.
// Provider selection, missing models (model_missing, a warning under
// validate, 8.5) and frozen results that are gone belong to the scheduler.

#include "engine/document.h"
#include "engine/error.h"
#include "engine/registry.h"
#include "engine/version.h"

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

namespace fugue {

// One link into a compiled node: its input, the list item it fills (-1 for
// a link that is the whole value), and its source by path id.
struct CompiledLink {
    QString input;
    int item = -1;
    PortRef from; // from.node is a path id

    bool operator==(const CompiledLink &o) const { return input == o.input && item == o.item && from == o.from; }
};

// A node of the compiled graph: always a node type, never a group.
struct CompiledNode {
    QString type;    // the installed type's id (an alias is resolved to it)
    Version version; // the installed version, which the cache key uses (3.6)
    // Input values by name: literals, `auto` values, resource handles, lists,
    // and links whose node part is a path id. An input left out takes the
    // node type's default when the node runs; compile does not fill it in.
    QMap<QString, InputValue> inputs;
    bool sink = false;
    QString provider; // the pinned provider instance, or empty for auto (8.3)
    // The Run on that applies (`fugue run --on`, else Graph::runOn, else this computer's setting: effectiveRunOn): empty for auto, "local", or an instance name. The scheduler
    // applies it to the stage nodes a helper can run, after the node's own pin (#405).
    QString runOn;
    bool runOnByDefault = false; // `runOn` is this computer's setting, not --on or the workflow's: what a refusal says
    QString frozen;   // a result-cache key, or empty (10.4)
    // Lazy inputs (3.2) that lost their value because what feeds them is muted or came out empty, by name, with the
    // reason: upstream_muted or upstream_empty. They are left out of `inputs`. The node is skipped with that reason when
    // it asks for one (9.9), and runs as usual when it does not.
    QMap<QString, QString> lazyDropped;
    // The inputs that took their value from a CompileOptions override (here or through an exposed input of a group around the
    // node). The run records each as the value this node used, in `auto` of run.json (the value a document cannot hold per
    // instance). The scheduler records any such input, whatever its type (only seeds are given today). Not in toJson.
    QStringList overridden;

    // Every link of inputs, list items included, in input name order.
    QList<CompiledLink> links() const;
};

// The flat form of 4.8.
struct CompiledGraph {
    static constexpr int format = 1; // `fugue-compiled`

    QString source;                   // Document::sourceHash()
    QMap<QString, CompiledNode> nodes; // by path id
    // Path ids left out, with the reason: muted, upstream_muted,
    // upstream_empty or not_part_of_output. Bypassed nodes and sinks inside
    // groups are removed without an entry.
    QMap<QString, QString> skipped;
    // The nodes no sink needs (not_part_of_output), kept only so checkGraph can ask their kernels' check() about
    // their own values (#600). Never run and not in toJson.
    QMap<QString, CompiledNode> unused;
    QString target; // for "run to here": the path id the run stops at, or empty
    // For "run from here" (3.4): the path id the run starts at, or empty. The graph keeps it, the sinks downstream of it and what
    // they need; with no sink downstream it is the end point, as a target would be.
    QString from;

    // --- dependencies, for the scheduler ---

    // The path ids of the nodes with `sink` set, sorted. A "run to here"
    // graph has none unless its target is a sink; its end point is target.
    QStringList sinks() const;
    // The path ids a node reads from, sorted, each once.
    QStringList dependencies(const QString &path) const;
    // Who reads a node's outputs: each consuming node and the link it reads.
    struct Consumer {
        QString node; // path id
        CompiledLink link;
    };
    QList<Consumer> consumers(const QString &path) const;
    // Every node once, each after all of its dependencies; ties in path id
    // order, so the order is the same on every run.
    QStringList order() const;

    // --- JSON (4.8) ---

    // {"fugue-compiled": 1, "source", "nodes", "skipped", "target"?, "from"?}. Each
    // node has `type`, `version`, `inputs`, and `sink`, `provider` and
    // `frozen` only when set. Write it with writeJson (RunFolder::writeCompiled).
    QJsonObject toJson() const;
    // Reads what toJson wrote (`fugue run compiled.json`). Checks the shape
    // only: invalid_document for a malformed graph, unsupported_format_version
    // for a `fugue-compiled` newer than 1. The registry is not consulted.
    static Result<CompiledGraph> fromJson(const QJsonObject &json);
};

// One input of one node, given a value for this compile only (the document is not changed): `path` is the node's path id in the
// flattened graph ("g7/first", so one instance of a group and not the others), `input` the name of one of its inputs. The value
// replaces what is written there and what an exposed input of the group around it gives, and is read as if it were written on
// the node. Run from here uses it to hold a seed written in a group definition that runs more than once (3.4).
struct InputOverride {
    QString path;
    QString input;
    InputValue value;
};

// This computer's "Run AI nodes on" (settings.json's run_on, #941) as it can be used (computerRunOn, run_targets.h).
struct ComputerRunOn {
    QString target;  // "local" or an instance's name; empty: Automatic
    QString missing; // the name the setting holds that is no configured instance: `target` is then empty
};

struct CompileOptions {
    // "Run to here" (3.4): the path id to stop at. Only it and what it needs
    // are kept, and no sink is added. A group instance's path id stands for every live node inside it (a group card); any other path id that is not a node of the
    // flattened graph is the error `usage`.
    QString target;
    // "Run from here" (3.4): a path id. Kept are it, every sink that is a descendant of it, and what those need; no other
    // sink. Demanded itself, so it runs even when no sink follows. A path id that is not a node that runs is the error
    // `usage`, as for `target`. Both set is not meaningful: target wins.
    QString from;
    // The canvas's entered group instance (5.5), as a path id ("g7", "g7/inner3"): while the
    // user is inside it, its own sinks work (not those of groups nested in it).
    QString entered;
    // `fugue run --provider <name>`: replaces the workflow's pin (graph.provider)
    // for this compile.
    QString provider;
    // `fugue run --on <name|local|auto>`: replaces the workflow's `graph.run_on` for this compile ("auto" clears it).
    QString runOn;
    // This computer's setting as the caller read it, so a run compiled again (after a consent) goes where it was when Run was pressed. Unset:
    // read now.
    std::optional<ComputerRunOn> computer;
    // The configured provider instance names (providers.json). When set,
    // every pin must be one of them (unknown_provider); when not, pins are
    // not checked.
    std::optional<QStringList> providers;
    // Whether the user trusts a pack at a version (6.7). When set, a node of a pack that is
    // not built in (`fugue`, `local`) fails with pack_untrusted unless this says yes for the
    // pack's INSTALLED version (Registry::packVersion). Every run path sets it; only a pure
    // check of meaning (tests) leaves it out.
    std::function<bool(const QString &pack, const QString &version)> trusted;
    // Do not report a required input that holds nothing (`missing_input`): for a reading of the nodes before a run, such as where an app
    // goes (engine/paired_placement), when an app's inputs are filled by the run's own values. A run never sets it.
    bool allowUnsetInputs = false;
    // Values given to single inputs of single nodes for this compile (InputOverride). A path that is not a node of the flattened graph
    // is the error `usage`, and an input the node does not have (nor a group instance exposes) `unknown_input`, as in the
    // document.
    QList<InputOverride> overrides;
    // What a Pause or Choose Images that has no stored answer does (spec 14.1, #784): "" waits for a person (the run ends at the node,
    // `waiting_for_you`), "fail" fails it with `needs_person` (the command line), "continue" passes everything on. It is the value of the
    // node's internal `resume` input for this compile only; the document is not changed.
    QString pauses;
};

// What compiling gives: the compiled graph with the warnings found, or, when
// anything of severity error was found, every error and warning together.
// problems() is all that was reported either way, in a stable order.
using Compilation = Result<CompiledGraph>;

// An exposed input of a group (spec 4.4) as the group's face shows it: `inner`, the spec of
// the input it leads to, narrowed by the group's min, max and choices, under the exposed
// name, with the group's default when it has one. The compiler checks a group instance's
// values against this; the canvas's widgets offer and check the same.
InputSpec exposedInputSpec(const InputSpec &inner, const GroupInput &exposed);

// The one entry point for `fugue validate`, `fugue compile` and every run.
Compilation compile(const Document &document, const Registry &registry, const CompileOptions &options = {});

} // namespace fugue
