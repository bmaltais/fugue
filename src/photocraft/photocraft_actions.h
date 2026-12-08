#pragma once

// The actions the companion offers, and the words Fugue has for them (#847, docs/photocraft-panel.md).
//
// `fugue-photocraft actions --json` lists what the companion can do: Fill, Remove, Expand, Upscale, Remove background, Create, Select by words,
// Select subject. Each row says what the action asks
// of a selection and of a prompt, whether it takes a seed, which choices it has (a side, an amount, a scale) and how it answers (a layer, a
// grown canvas, another picture). The window is built from that table and holds no branch per action: the prompt shows when `prompt` is not
// None, the seed when `seed`, a chooser for each input.
//
// The companion names things; Fugue words them. The panel never shows the companion's own text for an action, an input or a choice: each known
// name has Fugue's words here (translated, the Canvas task bar's own labels where it has them), and a name Fugue has no words for is hidden, so a
// newer companion may offer more without a half-worded form. Pure: no process, no window.

#include <optional>
#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include "photocraft/photocraft_state.h"

namespace fugue {
class Registry;
}
namespace fugue::canvas {
struct ActionEntry;
}

namespace fugue::photocraft {

// One input of an action as the companion lists it: a choice among `choices`, `def` the one it takes when none is sent (empty: not said).
//
// Two optional keys of the companion's input (the upscale row's `method` and `scale`):
//  - `fugueActions`: the Fugue action each choice runs, for an input that picks the method. The row's `fugue_action` is the default choice's.
//  - `follows` and `choicesBy`: the choices depend on another input's value (Best detail offers 2× and 3×, Fast 2× and 4×); `choices` is what
//    the default value offers, so an older panel that reads neither still sends a valid choice.
//  - `numeric`, `low` and `high` (the companion's `range`): a whole number from `low` to `high` instead of a choice (Repaint margin, 0 to 50 percent);
//    `choices` is then empty, so an older panel that does not know `range` finds an input it has no words for and leaves it out.
//  - `advanced`: the companion says a program should show it apart from the everyday inputs (the panel's Advanced fold).
//  - `model` (the companion's `model`): the input is a model file's name, not a choice (Fill's, Expand's and Create's Model); `choices` is then empty,
//    its default `""` is the action's own model, and which files can be named is Fugue's to say (the panel lists them: `PhotoCraftPanel::modelChoices`).
//    A panel that does not know `model` finds an input with no choices and leaves it out.
//  - `onlyWhen` and `onlyWhenChoices` (the companion's `only_when`): the input matters only while another input has one of these values (Expand's side and
//    amount while its ratio is none, its orientation for a shape with two ways round); the form shows no row for it otherwise.
//  - `results`: how each choice answers (`layer`, `grow`, `document` or `selection`), for an input that picks the result (Create's Result as). The row's `result`
//    is the default choice's; a panel that does not know `results` words the run by the row's.
struct ActionInput {
    QString name;
    QStringList choices;
    QString def;
    bool numeric = false;
    int low = 0;
    int high = 0;
    bool advanced = false;
    bool model = false;
    QMap<QString, QString> fugueActions;
    QMap<QString, ResultKind> results;
    QString follows;
    QMap<QString, QStringList> choicesBy;
    QString onlyWhen;
    QStringList onlyWhenChoices;
};

// One row of `actions --json`.
struct ActionRow {
    QString name;        // the companion's name for it: fill, remove, expand, upscale, cutout
    QString fugueAction; // the Fugue action that does the work (generative-fill, remove, ...): its models are the ones to have
    Need selection = Need::Required;
    Need prompt = Need::None;
    bool seed = false;
    QList<ActionInput> inputs;
    ResultKind result = ResultKind::Layer;
    int countMax = 1; // how many variations one run can make (the row's `count: {max}`); 1: the row takes none and the window shows no count
};

// The list, or nothing with `*why` set when it is not a list of rows. A row with a value this version does not know (a `selection` or a
// `result` it has no meaning for) is left out like an action it has no words for: a newer companion may say more.
std::optional<QList<ActionRow>> parseActions(const QByteArray &text, QString *why);

// One choice of an input, as the form shows it: `value` is what is sent, `text` Fugue's word for it.
struct ShownChoice {
    QString value;
    QString text;
};

struct ShownInput {
    QString name;
    QString label;
    QList<ShownChoice> choices; // only the choices Fugue has words for; never empty, except for a numeric input, which has none
    QString def;                // one of `choices`' values: the companion's default, else the first; for a numeric input a number in its range
    bool numeric = false;       // a whole number from `low` to `high`, not a choice
    bool percent = false;       // a numeric input in percent (shown "80%"): the companion's are; an own workflow's strength is sent as the number over 100
    bool file = false;          // an own workflow's picture file (a target whose widget is `file`): a path, "" for none, chosen in a file dialog
    bool fileNeeded = false;    // and the workflow holds none of its own: a run needs one (unless `fileSwitch` is off)
    QString fileSwitch;         // the switch whose `bypass` takes this file's node out of the run: off, no file is needed
    int low = 0;
    int high = 0;
    bool advanced = false;      // shown under the Advanced fold
    bool model = false;         // a model file's name, "" (the action's own) or one Fugue lists: no choices here
    QMap<QString, QString> fugueActions;               // choice -> the Fugue action it runs (a method); empty for any other input
    QMap<QString, ResultKind> results;                 // choice -> how the run answers (Result as); empty for any other input
    QString follows;                                   // the input whose value picks the choices below; empty: always `choices`
    QMap<QString, QList<ShownChoice>> choicesBy;       // that input's value -> the choices to show (only those Fugue has words for)
    QString onlyWhen;                                  // the input whose value must be one of `onlyWhenChoices` for this one to be shown and sent; empty: always
    QStringList onlyWhenChoices;
};

// Where an action sits in the panel's action bar (spec 4.3): one of its own segments (Fill, Remove, Expand), or in its More menu under a heading
// (Own: "Your workflows", the person's own templates, after Whole picture).
enum class ActionPlace { Bar, Make, Select, Picture, Own };

// An action Fugue has words for: the row, the labels, and its inputs reduced to the ones Fugue can word.
struct ShownAction {
    ActionRow row;
    QString label; // "Generative fill", "Remove background": the More menu's text and the models' sentence
    QString shortLabel;    // the action bar's segment ("Fill"): fits a quarter of the 290 px panel; an action in More says its label
    QString verb;          // the primary button ("Generate", "Remove background"): what pressing it does
    QString glyph;         // the More menu's icon (a Lucide name); empty for an action of the bar
    QString description;   // one line under the bar for an action whose form is otherwise empty ("Removes what is selected…"); empty: none
    ActionPlace place = ActionPlace::Bar;
    QString promptLabel;   // what the prompt field says it is for, when this action has words of its own; empty: the generic ones
    QString promptBlocker; // and the sentence that says the prompt is missing
    QList<ShownInput> inputs;
};

// The rows Fugue has words for, in the order of Fugue's table (the action bar's, then the More menu's), each with its words. An action with no words, an input with no words and a choice
// with no words are left out (an input with none left is left out whole: the companion then uses its own default).
QList<ShownAction> shownActions(const QList<ActionRow> &rows);

// The person's own workflows (slice 5, workbench fugue-photocraft/slice5-own-workflows.md D2, D4, D5), for a companion that lists the `workflow`
// route (`kWorkflowRoute`): the entries of `entries` that are `own`, less those a row of `companionRows` already runs (an own generative-fill is
// Fill), each as a row of its own named `workflow:<id>` (the panel's choice and drafts are kept under it) that runs Fugue action `<id>`.
//  - What it makes comes from the graph: a Canvas Select is a selection, a Canvas New and no Write a new document, Writes and no New a layer.
//  - Left out: `selection: bounds` (Expand's own), a click (`needs_points`), a `layer` role (it writes onto the person's layer, and PhotoCraft
//    hands over a merged copy), New and Write together, and a graph with none of them.
//  - Variations (up to 4) only with a seed role, a result that is not a selection and at most one Write.
//  - A broken entry stays listed under its name (else its id), with no prompt, seed or selection: the models line says Fugue's reason and the
//    primary waits (the panel's readiness, as for a missing pack or missing models).
//  - Words: the block's name, its description when it takes no prompt (Remove's line), its prompt input's label, the verb Run, the block's glyph
//    when Fugue's icon font has it, else `workflow`. Its `model` role is the Model chooser (sent as `--set <key>=<file>`).
//  - Under Options (slice C, D6 and D8), each sent as `--set <key>=<value>`, read with `registry` from the input's target (app::describeInput, the
//    App form's reading): a choice (the block's words), a toggle or switch (On and Off, sent as true or false), a whole number with a range, the
//    `strength` role as a percent (sent as the number over 100), and a plain input whose target's widget is `file` (a picture's path). A number
//    that is not whole keeps its default, as does every input without a registry.
inline constexpr char kWorkflowRoute[] = "workflow";
inline constexpr char kWorkflowPrefix[] = "workflow:";
QList<ShownAction> ownActions(const QList<canvas::ActionEntry> &entries, const QList<ActionRow> &companionRows, const Registry *registry = nullptr);

// The words, by the companion's names; empty when Fugue has none. `inSentence` is the choice as it reads inside a sentence (“right”).
bool hasWordsForAction(const QString &name);
QString wordsOfChoice(const QString &input, const QString &choice, bool inSentence = false);

} // namespace fugue::photocraft
