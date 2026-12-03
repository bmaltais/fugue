#pragma once

// Canvas actions (#231, docs/canvas-actions-design.md 1): a workflow with Canvas Region, Canvas Write and the model nodes
// in it, plus a top-level `action` block naming the inputs the canvas fills in. Pure: a document and a registry in,
// a parsed block, its check against the graph and the bound copy of the workflow out; no Qt GUI, no store, no run.
//
// The block (design 1.2):
//   "action": {"format": 1, "name": "Generative fill", "description": "...", "glyph": "sparkles",
//              "selection": "required" | "optional" | "bounds" | "none", "region": "<Canvas Region id>",
//              "inputs": [{"role": "prompt", "targets": ["encode.prompt"], "label", "section", "default", "min", "max",
//                          "choices", "choice_values", "optional", "fallback", "fallback_targets", "fallback_text"}, {"name": "steps", "targets": ["sample.steps"]}, ...]}
// It is a top-level key the document keeps as `extra` on a round trip (spec 4.1) and it is outside sourceHash(), so it
// changes no cache key. A role is one of prompt, negative_prompt, strength, seed, model, layer; an input with no role
// is a plain one with a `name` (the list is the one an app block has, engine/input_binding.h). `fallback` (research G8) is the prompt a run uses when the person leaves it empty. `fallback_targets` (a prompt only, with the text as `fallback_text`, which an older
// Fugue does not read, so it still needs the prompt) says where it goes then, instead of the input's targets: Generative fill's typed words go to its Text Template's `a` and the fallback, a whole instruction, to the template's
// `template` (a template with no placeholder is its own text), so the wrapper that fits an object inside the selection does not touch it.
//
// The check (design 1.3): the Region that takes the selection is `region`, or the one Canvas Region; every Canvas Write
// takes its canvas from a Region of the shown canvas (the selection's, or one with a blank canvas); every target is a
// top-level node's input (or a group instance's exposed input) of the role's type, not linked, all targets of one input
// of one type. Fugue never guesses a binding when it runs an action. An action with `selection` none that makes new canvases
// (a Canvas New, no Canvas Write or Select) and reads nothing of the shown canvas (Create) may have no Region at all.
//
// The shown canvas is the run's, not the file's: no input of the block (and no --set, planAct) sets a Region's canvas, revision
// or selection, the selection Region's rectangle, or the canvas of a Write or Select (belongsToRun); a Region or sink is not frozen; a
// Write, New or Select is not inside a group; no group of the workflow takes a canvas node's id. bindAction puts the shown canvas in last, and
// ActOutcome checks what the run answered (canvas_act_outcome.h).
//
// A select action that takes a click or a drag (#238 slice 4) has two more roles, and the block is of `format` 2 (an older Fugue says "Needs a newer
// Fugue"; format 1 with one of them is refused). They go together: `include_points` (a click's points, in canvas pixels, one `x y` a line) goes
// to the `include` of ONE top-level Points in Region (`fugue/region-points`) whose `stitch` comes from the selection's Region, `include_box`
// (a drag's box, the edges `x1 y1 x2 y2`) to its `box`; neither takes a name, and neither goes beside a prompt role. They are the run's, like
// the canvas: no input of the block, no --set and no node of the file reaches any port of that node (belongsToRun). The points are mapped into
// the picture of THAT Region by Points in Region, so what feeds Segment is whatever the author's graph makes of that picture; the check only
// guarantees that the click is read against the selection's Region. ActionGraph::points names the node.
//
// A select action (#238) ends in one Canvas Select instead: its result is a stored selection and the canvas is not changed.
// It has exactly one, at the top level, under the rules of the Writes, and no Canvas Write or Canvas New; it does not grow the
// canvas (`selection` is not bounds).
//
// The binding (design 1.3, 5): the selection's Region gets the canvas, the full hash of the head that was shown, the
// rectangle (or a stored selection's hash and its bounds), and the router's padding and scale; a Region with a blank
// canvas gets the same canvas and revision; each bound input's value goes into its targets. The file is never changed.
//
// Errors: `action_invalid` for a block that is not well formed and for a graph it does not fit (the message says what
// to fix, in words); `unsupported_format_version` for a block of a later format ("Needs a newer Fugue").

#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QPoint>
#include <QRect>
#include <QSet>
#include <QSize>
#include <QString>
#include <QStringList>

#include <optional>

#include "engine/canvas_router.h"
#include "engine/document.h"
#include "engine/input_binding.h"
#include "engine/result.h"
#include "engine/stage_check.h"

namespace fugue {
class Registry;
}

namespace fugue::canvas {

inline constexpr int actionFormat = 3; // the newest block this Fugue reads; a block that says nothing is 1. 2 has the click roles, 3 the switches
inline constexpr char regionType[] = "fugue/canvas-region";
inline constexpr char writeType[] = "fugue/canvas-write";
inline constexpr char newType[] = "fugue/canvas-new"; // a sink that makes a canvas of its own (Upscale, slice 8)
inline constexpr char selectType[] = "fugue/canvas-select"; // a sink that stores a selection (#238)
inline constexpr char pointsType[] = "fugue/region-points"; // the click's points in the Region's picture (#238)

// The inputs are the list an app shares (engine/input_binding.h).
using ActionInput = InputBinding;

struct Action {
    int format = 1;
    QString name;
    QString description;
    QString glyph;
    QString selection = QStringLiteral("required");
    QString region; // as written: empty means the workflow's one Canvas Region
    QList<ActionInput> inputs;

    const ActionInput *input(const QString &key) const;
    // An empty prompt cannot be sent: the action has a prompt role that is not optional and has no fallback.
    bool needsPrompt() const;
};

// prompt, negative_prompt, strength, seed, model, layer, and the click's two (format 2).
const QStringList &actionRoles();
// include_points, include_box: what a click or a drag gives.
bool isClickRole(const QString &role);

// The block alone.
Result<Action> parseAction(const QJsonValue &block);
// The document's block: nothing when it has none.
Result<std::optional<Action>> actionOf(const Document &document);

// What the check found in the graph.
struct ActionGraph {
    QString region;      // the Canvas Region that takes the selection
    QStringList regions; // every top-level Canvas Region
    QStringList writes;  // every top-level Canvas Write
    QStringList news;    // every top-level Canvas New: the action's result is a new canvas, not a layer
    QStringList sources; // the Regions that read the shown canvas: the selection's, and those with a blank canvas
    QStringList selects; // the one top-level Canvas Select of a select action, else empty
    QString points;      // the Points in Region node the click's roles go to (#238), else empty: the action takes no click
    // Of a select action: the nodes the prompt goes to, and every top-level node that reads them, however far down. What says that
    // nothing was found for the words (a Segment that got no box) comes from one of these (canvas_act_outcome.h).
    QStringList words;
    QSet<QString> afterWords;
    // What each of the action's switches leaves running when it is off, by key: "Off: ..." (engine/stage_check.h). Worked out once, here, with the
    // check, so the Advanced popover and `canvas act` ask no compile of their own.
    QMap<QString, QString> switchOff;

    bool makesSelection() const { return !selects.isEmpty(); }
    bool takesClick() const { return !points.isEmpty(); } // points or a box, as the click or the drag gives: the run needs a PointPrompt
};

// Whether `target` (a node's input, or a group instance's exposed one, however deep) is one the run puts the shown canvas and
// the selection in.
bool belongsToRun(const ActionGraph &graph, const Document &document, const PortRef &target);

// What turning each of the action's switches off does (engine/stage_check.h), as checkAction reports it: the words of what passes through, and why
// it cannot be turned off. A switch that lists one of the run's own nodes (Region, Write, New, Select, Points in Region) is refused, and a stage
// may not leave one of them without an input it had. Compiles the workflow for each combination: checkAction asks once, with the check.
QList<SwitchReport> switchReports(const Action &action, const Document &document, const Registry &registry);

Result<ActionGraph> checkAction(const Action &action, const Document &document, const Registry &registry);

// Two opposite corners of a box as they were dragged, in any order: the EDGES of a rectangle in canvas pixels (0 to the canvas's width), so a drag
// from pixel 100 to pixel 199 is 100 to 200.
struct BoxCorners {
    QPoint first, second;
};

// What a click or a drag gave, checked once: whole canvas pixels, 1 to 32 of them, every one in the canvas, none twice; or a box (normalised, cut
// to the canvas, with an area), with points optional beside it. Never nothing: `make` is the only way in, and it refuses a prompt with neither an
// include point nor a box. Nothing below planAct sees a point or a corner that is not in the canvas.
class PointPrompt {
public:
    static constexpr int most = 32;
    // `act_refused` with the words the person sees: "The point 5000,20 is outside the canvas (4096 x 2160)."
    static Result<PointPrompt> make(const QList<QPoint> &include, const std::optional<BoxCorners> &box, QSize canvas);
    const QList<QPoint> &include() const { return m_include; }
    // The box, x and y its top left edge, width and height more than 0, inside the canvas.
    const std::optional<QRect> &box() const { return m_box; }
    // One `x y` a line, in the order given: what Points in Region's include holds. Empty for no point.
    QString includeText() const;
    // `x1 y1 x2 y2`: Points in Region's box. Empty for no box.
    QString boxText() const;

private:
    PointPrompt() = default;
    QList<QPoint> m_include;
    std::optional<QRect> m_box;
};

struct ActionBinding {
    QString canvas;   // the shown canvas
    QString revision; // the full hash of the head that was shown
    // The rectangle selection; with `selection` set, the stored selection's bounds.
    std::optional<RouteRect> rect;
    QString selection; // a stored selection's hash (sha256:...), or empty for a rectangle
    std::optional<int> padding;  // the router's, when it gave one
    std::optional<double> scale;
    QMap<QString, QJsonValue> values; // by ActionInput::key(): the bar's values (prompt, seed, ...)
    QString layer; // the layer Canvas Region reads by name (#226), or empty: the canvas as it looks (the workflow's own Layer stays)
    // A variation of a Generate with Count N (slice 4): each Canvas Write puts `suffix` after its layer's name ("(2 of 3)") and
    // lands hidden when `hidden` (variations 2 to N).
    QString suffix = {};
    bool hidden = false;
    // The click's points and the drag's box (#238), for an action that takes a click: the include, the box and the exclude of its Points in Region
    // are set, last, all three, the exclude always empty, so nothing the file held there stays. An action that takes a click and gets none is refused.
    std::optional<PointPrompt> points = std::nullopt;
};

// Whether a node reads the picture (`image`) of `region`. The router's room round the selection and its scale are for an action that
// redraws what is there (Generative fill, Harmonize); one that only takes the box (Create layer: a new picture fitted to it) keeps the
// Region's own padding and scale, and bindAction gives its Region room only for the blend its Writes use (#882).
bool readsTheArea(const Document &document, const QString &region);

// A Region whose picture nothing reads (Create layer: a new picture fitted to its box) keeps room only for the Blend its Writes really
// use (#882): with none, the box is the selection's own, as PhotoCraft hands it over, and the picture is not cut at its edges. bindAction
// calls it; call it again after changing a Write's Blend in the bound copy.
void fitRegionRoom(Document &document, const ActionGraph &graph);

// The run's copy of the workflow: `document` with the binding put in. An input with no value keeps its block default,
// else the workflow's own value. An empty prompt takes its fallback.
Result<Document> bindAction(const Document &document, const Action &action, const ActionGraph &graph, const ActionBinding &binding);

} // namespace fugue::canvas
