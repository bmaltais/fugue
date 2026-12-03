#pragma once

// The input list the `action` block (canvas actions, #231) and the `app` block (Fugue Apps, #384) share
// (docs/canvas-actions-design.md 1.2, docs/spec.md 4.9): `inputs[]`, each naming node inputs of the workflow (its targets)
// with a role, a label, a section, a default, a range and a subset of choices. An app is an action with no canvas Region,
// so the two blocks read, check and bind this list with the same code and differ only in the words their errors use
// (the BindingReader) and the roles they accept. The vocabulary is a group's exposed inputs (spec 5.4).
//
// Pure: a JSON value, a document and a registry in; parsed inputs, errors and a changed copy of the document out. The
// file is never changed. The order of the list is the order a form shows it in; there is no `order` field.
//
// Staleness (spec 5.4, "an exposed input whose inner node is deleted leaves the face"): pruneStaleTargets drops the
// targets whose node or input is gone, then the inputs left with no target, and says what it dropped. A node whose type
// is not installed is not stale (a pack is missing): its targets stay. checkInputTargets reports what is wrong with the
// targets that remain (linked, of the wrong type), as errors that name the fix.

#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <optional>

#include "engine/document.h"
#include "engine/error.h"
#include "engine/result.h"

namespace fugue {

class Registry;
struct InputSpec;

struct InputBinding {
    QString role;  // one of the reader's roles, or empty for a plain input
    QString name;  // a plain input's name; with a role, an optional key of its own (an app with two images)
    QList<PortRef> targets;
    QString label;
    QString section; // "Advanced" shows only in the advanced state
    QJsonValue defaultValue = QJsonValue::Undefined;
    std::optional<double> min;
    std::optional<double> max;
    // `choices`: the words offered. On a target that is a choice itself (a text input with `choices`) they must be a subset
    // of its own. With `choice_values` (slice 4) each word stands for a number, in the choices' order: a form shows the
    // words and a binding puts the number in the targets, which must take a number; `default` is then a word.
    std::optional<QStringList> choices;
    std::optional<QList<double>> choiceValues;
    bool optional = false; // a prompt may be empty; an app's picture or mask may be left out (its branch is then bypassed)
    // Apps (#484): the nodes bypassed when an optional picture or mask is left empty; none means the targets' own nodes.
    // On an input with no role it is a switch (isSwitch): the nodes bypassed while it is off.
    QStringList bypass;
    // A switch's own words for what passes through while it is off ("the picture goes on unscaled"); empty: the check composes them.
    QString off;
    // Set by the reader on an input that has a `bypass` list and no role in a block too old to hold a switch (an app of format 1, an action of
    // format 1 or 2): the list is ignored, as that Fugue's own older reading did, and checking says so. Never a switch (isSwitch).
    bool switchIgnored = false;
    // Set by the reader on a plain input (no `bypass` list, no role) that has an `off` key in a block too old to hold a switch: the key is ignored, as that
    // Fugue's own older reading did, and checking says so. A block that holds switches refuses the key on a plain input.
    bool offIgnored = false;
    QString fallback;      // the prompt used when it is left empty (G8): `fallback`, or `fallback_text` beside `fallback_targets`
    // Where the fallback goes instead of `targets` (a prompt only): Generative fill's typed words go to a Text Template's `a`, its fallback, a whole
    // instruction, to that template's `template`. Empty: the fallback goes to `targets`.
    QList<PortRef> fallbackTargets;

    // How a form and a binding name it: the name when it has one, else the role.
    QString key() const { return name.isEmpty() ? role : name; }
};

// A switch (spec 4.9): an input with no role and a `bypass` list, in a block new enough to hold one (not `switchIgnored`). Its value is on or off; off takes the nodes of `bypass` out of the
// run's copy (Bypass, spec 3.5), on puts them back to normal whatever the file says. It may also have `targets` (boolean inputs, such
// as a Switch's `condition`), which then take the same value. The file is never changed. The one reader, binding and check of it are
// here and in engine/stage_check.h, so an app, an action, the CLI and the window all mean the same.
bool isSwitch(const InputBinding &input);
// An app's optional picture or mask (role image or mask, `optional`): left empty, its branch is bypassed in the run's copy (#484).
bool isOptionalPicture(const InputBinding &input);
// The nodes an optional picture bypasses when it is left empty: its `bypass` list, else the nodes of its targets (a group instance stands for its branch).
QStringList switchedNodes(const InputBinding &input);
// "on" or "true" is true, "off" or "false" is false (any case); nothing else.
std::optional<bool> onOffOf(const QString &word);
// Whether the switch is on given `given` (a form's value: a bool, or the word on/off; Undefined for none): else the block's `default`,
// else what its first target holds when that is a boolean, else on (a stage the file has is on).
bool switchIsOn(const InputBinding &input, const Document &document, const QJsonValue &given);
// The nodes a run's copy takes out of the run (`off`) and puts back (`on`).
struct BypassModes {
    QStringList on;
    QStringList off;
};
// Adds the nodes of every switch of `inputs` to `modes`, by the value in `values` (by key) or the default.
void addSwitches(BypassModes &modes, const QList<InputBinding> &inputs, const Document &document, const QMap<QString, QJsonValue> &values);
// Bypasses `modes.off` and puts `modes.on` back to normal in the run's copy; a node in both stays bypassed. A node the document lacks is skipped.
void setBypass(Document &document, const BypassModes &modes);
// The modes of every node a block's inputs decide, set in the run's copy `document` from `values` (by key; the block's default for a key not in
// it): the one function bindApp, bindAction and the stage check (engine/stage_check.h) share, so the check sees the copy a run gets.
//   - An optional picture or mask (`isOptionalPicture`) left empty (blank given or default) bypasses its nodes, filled puts them back to Normal,
//     in the list's order: a node two of them list takes the mode of the later one, as it always did (#484).
//   - A switch off bypasses its nodes, on puts them back to Normal whatever the file says, after the pictures. Where a switch is involved off
//     wins: a node a switch bypasses stays bypassed whatever a picture says, and a node a picture left empty stays bypassed with its switch on.
// A node the document lacks is skipped. `values` is read as a run reads it: a switch's bool or word, a picture's file (blank is empty).
void bindModes(Document &document, const QList<InputBinding> &inputs, const QMap<QString, QJsonValue> &values);

// The roles both blocks know: prompt, negative_prompt, strength, seed, model, layer. An app adds image and mask (a file
// input and a paint-mask input of a Load Image) with appRoles().
const QStringList &sharedRoles();
const QStringList &appRoles();

// How a block reads its list: which words its errors use and which roles it takes.
struct BindingReader {
    QString noun;       // "action", "app"
    QString code;       // the error code of a block that is not well formed: "action_invalid", "app_invalid"
    QStringList roles;  // the roles it accepts
    QString fix;        // the default hint: what to edit
    int switchFormat = 0; // the format of the block that first holds a switch: an input with a `bypass` list and no role in an older block is ignored

    Error invalid(const QString &message, const QString &hint = {}) const;
    // A text field of `object`: empty when absent, an error (and empty) when not text. `what` names the owner in the message.
    QString text(const QJsonObject &object, const char *key, Errors &errors, const QString &what) const;
    std::optional<double> number(const QJsonObject &object, const char *key, Errors &errors, const QString &what) const;
    // The `inputs` value of a block of `format`: nothing is an empty list; errors for what is not well formed (twice-named keys included).
    QList<InputBinding> inputs(const QJsonValue &json, Errors &errors, int format) const;
};

// The warnings for what a block of `format` too old to hold a switch ignores, as that Fugue's own older reading did: a `bypass` list on a plain input and an
// `off` key on one (InputBinding::switchIgnored, offIgnored). Said with the format that would make a switch of it; an `off` alone has no such fix.
Errors ignoredWarnings(const BindingReader &reader, const QList<InputBinding> &inputs, int format);

// The input as the block writes it: only the fields that are set, in the order the schema lists them.
QJsonObject toJson(const InputBinding &input);
QJsonArray toJson(const QList<InputBinding> &inputs);

// The spec (type, default, min/max, choices) of the input a target names: a node's own input, or, for a group instance, the
// inner input its exposed input stands for (spec 5.4), however deep the groups nest. Null when the node or input is gone
// or the node's type is not installed. The one resolver the checks, the CLI and the App form share.
const InputSpec *targetInputSpec(const Document &document, const Registry &registry, const PortRef &target);

// `input` with what it leaves unsaid taken from its target's spec: min, max and, with no choice_values, the choices. A form
// and `fugue app info` show these; the block's own words win. A null spec changes nothing.
InputBinding completedBy(InputBinding input, const InputSpec *spec);

// Drops the targets that name a node or an input the document no longer has, then the inputs left with none; returns a
// sentence per drop, in words ("The prompt's target encode.prompt is gone: the workflow has no node encode.").
QStringList pruneStaleTargets(QList<InputBinding> &inputs, const Document &document, const Registry &registry);

// What is wrong with the targets: missing, linked to another node, of different types, of the wrong type for the role,
// choice_values onto a non-number, choices that are not a subset of the target's. One error per fault.
Errors checkInputTargets(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document,
                         const Registry &registry);

// The value an input takes from `given` (a form's value, Undefined for none): its default when none, a choice word turned
// into its number, a number held in min..max. Undefined: the workflow's own value stays. `invalid` for a word that is
// none of the choices.
Result<QJsonValue> resolveInputValue(const BindingReader &reader, const InputBinding &input, QJsonValue given);

// Puts `value` in the fallback targets of `input`. A target whose node is gone is skipped.
void setFallbackValue(Document &document, const InputBinding &input, const QJsonValue &value);

// One input of a node given a value from outside the graph (an app form, --set, a sweep). A value that is bound to a picture (a Crop's
// frame, a 3D View's camera) is meant for the picture of this run, whichever it is, so the picture it was set for (`source`) goes.
void setNodeInput(Node &node, const QString &input, const QJsonValue &value);

// Puts `value` in every target of `input`. Nothing for Undefined; a target whose node is gone is skipped.
void setInputValue(Document &document, const InputBinding &input, const QJsonValue &value);

// "prompt role" or "input \"steps\"": how errors name an input.
QString describe(const InputBinding &input);

} // namespace fugue
