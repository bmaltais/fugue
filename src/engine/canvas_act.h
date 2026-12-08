#pragma once

// Running a canvas action (#231, docs/canvas-actions-design.md): what the window's task bar (canvas/canvas_actions.h) and
// `fugue canvas act` (cli/canvas_act.cpp) share, so a script runs an action the way the bar's Generate does. No Qt GUI, no
// queue, no run: a request in, the bound copies of the workflow out.
//   - collectActions(): the listing. Workflows from sources (templates of the library, files of the roots) that carry a valid
//     `action` block are actions; the first source of an id wins; a block or graph that does not fit lists the action as
//     broken, a pack its nodes need that is not installed is listed with the offer, not as broken;
//   - notRunnable(): why an entry cannot run now (broken, pack not installed);
//   - a select action (#238, ActionGraph::makesSelection) makes one selection: Count above 1 is refused (`act_refused`), as is a
//     preview (Live), and a folder of pictures (engine/canvas_batch.h); makesSelectionSo() has the words;
//   - planAct(): everything Generate does before it queues: the rectangle held in the canvas, Expand's growth of the canvas
//     (one revision, with the new area pre-filled), the router's padding and scale, the layer role's layer, the prompt, the
//     seeds of Count N (variations 2 to N hidden, "(n of N)" after the layer's name), and the bound copy of the workflow of
//     each run. An action that is `optional` takes the rectangle and the stored selection it is given and looks only there, and the whole
//     picture without them; `ActPlan::inArea` says which, so "Nothing matched" can name the area (canvas_act_outcome.h). The router decides the
//     Region's padding and scale only for an action that reads the picture under the selection (Region's image: a fill, Harmonize); a select
//     action, a layer role's and one that only takes the box (Create layer) keep the workflow's own.
//   - a select action that takes a click (ActionGraph::points, #238) is given `ActRequest::include`, whole pixels of the shown canvas, and/or `box`,
//     two corners that are edges of a rectangle, checked once into a PointPrompt (`act_refused` with the words "Click an object on the picture
//     first.", "The point 5000,20 is outside the canvas (4096 x 2160)."); one that takes no click refuses both, and a click role's key in `values`
//     is not read (bindAction leaves it);
//   - Expand (#847): `expand` says how far to grow, as one side, as margins or as a ratio (canvas_expand.h). A growth is one or more
//     ROUNDS (no side grows by more than about half the picture's side in one). planAct() plans the first, grown as one revision and
//     redrawn as one run (a ring of several sides is a mask selection of the new border and a little of the old picture); when it has
//     more rounds, ActPlan::later has the rest and planNextRound() plans the next once the round's Write has landed.
// An Expand that ends cancelled or failed has its WHOLE growth taken back (takeBackGrowth), every round of it.
// Errors are coded: `mask_empty`, `canvas_head_moved`, `action_invalid`, `pack_missing`, `model_missing` (from the caller's
// check) and `act_refused` for the rest (a word the person fixes: select an area, type a prompt, pick a side).

#include <QJsonObject>
#include <QList>
#include <QPoint>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <optional>

#include "engine/canvas_action.h"
#include "engine/canvas_expand.h"
#include "engine/document.h"
#include "engine/model_use.h"
#include "engine/result.h"
#include "engine/templates.h"

namespace fugue {
class Registry;
}

namespace fugue::canvas {

// One action found: its workflow, its block and what the check found in the graph.
struct ActionEntry {
    QString id;
    QString file;
    bool library = false; // from the template library, else compiled into Fugue
    Document document;
    std::optional<Action> action;
    ActionGraph graph;
    QString broken; // the reason it cannot run, in words
    QStringList warned; // what the check could not settle, in words (a switch not checked, a `bypass` list a block's format ignores): the action runs, and says so
    QList<CarriedPack> carried; // the packs its template folder holds
    // The packs its nodes need that are not installed: {id, name, source, ref}. The action is not broken for that: the bar
    // offers to install them, and the inputs of the block that point into their nodes wait for them.
    QVariantList needPacks;
    bool own = false; // one of the person's own templates (Template::own): the PhotoCraft panel lists these as "Your workflows"
};

struct ActionSource {
    QString id;
    QString file;
    bool library = false;
    QList<CarriedPack> carried;
    bool own = false;
};

// The actions of `sources`, in order, the first of an id winning (a plain workflow with no block is not an action and never
// hides one of the same id).
QList<ActionEntry> collectActions(const QList<ActionSource> &sources, const Registry &registry);

// The packs `document` needs that this Fugue lacks, each with where to get it. {id, name, source, ref}.
QVariantList packNeeds(const Document &document, const QList<CarriedPack> &carried, const Registry &registry);

// Why `entry` cannot run now: `action_invalid` (broken), `pack_missing` (the message names the pack). Nothing when it can.
std::optional<Error> notRunnable(const ActionEntry &entry);

// Why a select action cannot do what only a picture can: "Select mug makes a selection, so it makes one at a time." `Count`, `Live`,
// `Batch`. Nothing for an action that makes a picture.
enum class PictureOnly { Count, Live, Batch };
std::optional<Error> makesSelectionSo(const ActionGraph &graph, const QString &actionName, PictureOnly what);

// What the bar has a field for stays on the bar (the prompt, the seed, the layer); every other input is Advanced.
bool inPopover(const ActionInput &input);

// The action's workflow with `values` (by input key) put in the targets of each Advanced input, else the block's default (else
// the file's own value stays), and the stages its switches turn off bypassed (bindAction's modes): the workflow as a run would have it, for
// checking which models and services it needs (a bypassed node needs none: engine/lazy_reach.h modelsThatRun, and canvas places skip it). A choice input's word is
// left alone (its number is bound at the run).
Document withValues(const ActionEntry &entry, const QJsonObject &values);

// The errors of 8.5: nothing can serve the node now (no model that can run it, not here, not running).
bool cannotRunNow(const QString &code);
// A run's error in plain words, for the action named `actionName` (design 4). `host`: the place off this computer the failing node ran on
// (a paired or SSH host, a pod, a service), named instead of "this computer"; empty when it ran here.
QString plainWords(const Error &error, const QString &actionName, const QString &host = {});

// A fully cached Canvas Write lands nothing (design decision 5): its revision placed on the head again. `moved`: it was placed;
// else it is still on the head (`layer` is its newest layer's name: same prompt, seed and selection, nothing new can come).
struct PlacedAgain {
    bool moved = false;
    QString layer;
};
Result<PlacedAgain> placeWriteAgain(const QString &canvas, const QString &revision);

// The size of a canvas at a revision, and that revision in full ("" or "head": the head).
struct Shown {
    QString revision;
    int width = 0, height = 0;
};
Result<Shown> shownOf(const QString &canvasId, const QString &ref);

struct NodeSet {
    QString node, input;
    QJsonValue value;
};

struct ActRequest {
    QString canvas;
    QString revision;                     // the head that was shown, in full; empty: the canvas's head
    QString prompt;
    std::optional<RouteRect> rect;        // the selection's rectangle, in canvas pixels
    QString selection;                    // a stored selection's hash
    QString layer;                        // the one layer Canvas Region reads instead of the whole picture
    QString currentLayer;                 // the layer a layer-role action works on
    QVariantMap expand;                   // for an action on the canvas bounds: {side, percent | pixels}, {margins: {left, top, right, bottom}} or {ratio, orientation} (canvas_expand.h)
    // The rest of a growth in rounds, carried from one round's plan to the next (planNextRound): the rounds still to do (this one first),
    // the revision before the first round grew the canvas and every revision the rounds made (what takeBackGrowth undoes through).
    struct ExpandCarry {
        QList<Margins> rounds;
        QString base;
        QStringList chain;
        Uses uses;
        int round = 1, of = 1;
    };
    std::optional<ExpandCarry> carry;
    QJsonObject values;                   // by input key: the Advanced values the person set (a choice input's word)
    QList<NodeSet> nodeSets;              // literals put straight into the copy's nodes after the binding
    QList<QPoint> include;                // the click's points, raw, in canvas pixels (#238): checked by planAct, for an action that takes a click
    std::optional<BoxCorners> box;        // the drag's two corners, raw, as edges in canvas pixels (#238): normalised and cut to the canvas by planAct
    std::optional<qint64> seed;           // fixed (s, s+1, ...); none: random each
    int count = 1;                        // 1 to maxVariations; 1 for an action with no seed role
    // Called after every check that needs no change and before the canvas is grown: the caller's own refusal (the models are not
    // on this machine), or the files on disk that stand in for the missing ones (engine/model_use.h, "Use my file"), which every run
    // gets in place of them.
    std::function<Result<Uses>()> models;
};

// What a select action was told to look for: its words, a click's points, or a drag's box (a box with points is a box).
enum class Aim { Words, Points, Box };

struct ActPlan {
    QString canvas;
    QString revision;                     // the head the runs read (an Expand's grown canvas)
    int width = 0, height = 0;            // that canvas's size
    std::optional<RouteRect> rect;        // the selection the Region got
    bool inArea = false;                  // an `optional` action that got a rectangle or a stored selection: it looks only there, and could look in the whole picture
    Aim aim = Aim::Words;                 // what a select action looks for: "Nothing found there" is the words of a click, "in that box" of a drag (canvas_act_outcome.h)
    bool grew = false;                    // Expand made a revision first
    QString growRevision;                 // the one this round made
    QList<Margins> later;                 // Expand: the rounds after this one
    int round = 1, rounds = 1;            // Expand: this round's number and how many there are
    QString base;                         // Expand: the head before the first round grew the canvas
    QStringList chain;                    // Expand: every revision the growth made so far: the rounds' growth, the Writes that landed on it, this round's growth
    Uses uses;                            // the files that stand in for missing models, for the next round
    QList<Document> runs;                 // one bound copy per run, in order
    QString words;                        // what a select action looks for, as its run has it (the prompt or its fallback)
};

inline constexpr int maxActVariations = 4;

Result<ActPlan> planAct(const ActionEntry &entry, const ActRequest &request);

// The next round of a growth in rounds: `done` is the plan of the round whose run just ended ok, `request` the one it was planned from.
// `written` is the revision the round's Write reported landing (ActOutcome::landed()): it must be the head, on the round's own growth
// (else the canvas changed meanwhile, `canvas_head_moved`, or the round landed nothing, `action_invalid`: the growth is taken back, as
// for any failure). The new plan carries the same chain, base and models.
Result<ActPlan> planNextRound(const ActionEntry &entry, const ActRequest &request, const ActPlan &done, const QString &written);

// Expand grew the canvas before its runs; a run that was cancelled or failed leaves the empty strip (#310, design: Expand). Takes
// the growth back when nothing else has changed the canvas since: every revision from the head back to `plan.base` is one the growth
// made (`plan.chain`), so the head moves back, revision by revision, to the one before the first round, as the bar's Undo does (the
// growth's revisions stay in the history, and Redo can bring them back). Nothing when the plan did not grow, or any revision on the way
// is not the growth's (a Count N variation landed on the last round, a person edited, even under a round's Write): that canvas is left
// alone. True when the head was moved back to the start.
bool takeBackGrowth(const ActPlan &plan);
// The line that says so: "The canvas is back to its size: Expand was cancelled." / "... did not finish."
QString growthTakenBack(const QString &actionName, bool cancelled);

} // namespace fugue::canvas
