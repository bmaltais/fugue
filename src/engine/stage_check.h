#pragma once

// What turning a switch off does to the rest of the workflow (spec 4.9, "Switches"; docs/canvas-actions-design.md 1.2).
//
// A switch is an input of an `app` or `action` block with no role and a `bypass` list (engine/input_binding.h). Off, the run's copy has
// every listed node Bypassed (spec 3.5): each output of such a node takes the value of its first input of the same type, and an
// output with none comes back empty. So a stage that ends in the type it started with (a picture upscaled, a picture sharpened) is
// simply skipped, and a stage that changes type in the middle (encode, sample, decode) leaves its readers with nothing.
//
// The check compiles the workflow as a run would have it with every switch on and every optional picture filled (the reference; the modes are
// bindModes', engine/input_binding.h, so the file's own mode of a picture's node never hides anything), then with a combination of them off (its targets,
// a Switch's condition, take false too). A node outside the list that the second compile skips, and the first did not, because what it reads is now
// empty (`upstream_empty`) or muted (`upstream_muted`) through a strict input, refuses the switch, in words that name the reader and its input.
// A lazy input (spec 3.2) is not strict: a Switch whose chosen side the stage no longer feeds refuses it, one that chooses the other side
// accepts it, which is how a stage that changes type ends: in a lazy Switch at its exit, chosen by the same switch (as its target). A
// Switch whose condition is linked to another node cannot be judged, so either side counts as asked. A reader's mask input (an input of role
// `mask`) that the stage's removal now feeds from a core node's picture (a bypassed node passes a picture on) refuses it too; fed from a pack node's output
// that declares no `role` it only warns, as the check cannot tell a picture from a mask there.
// The combinations: each switch alone, then every set of up to four switches off together (more: all of them), each also with every optional
// picture of the block left empty, smallest first; a problem a smaller combination found is not said again. An optional prompt left empty
// changes no node of the graph, so it adds no combination.
// A workflow that does not compile with the switches on is not checked at all, and says so in a warning on each switch.
//
// Pure: a document and a registry in; reports out. Nothing is run, and the file is never changed. The same call serves `app_invalid` and
// `action_invalid` (checkApp, checkAction), and so `fugue app info`, the App view, the canvas check and the template check.

#include <QList>
#include <QString>
#include <QStringList>

#include "engine/document.h"
#include "engine/error.h"
#include "engine/input_binding.h"

namespace fugue {

class Registry;

struct SwitchReport {
    QString key;       // the switch's key
    // Why it cannot be turned off, in words; empty when it can. A warning (severity Warning) says it could not be checked, and why: the workflow does not
    // compile here (a pack missing, a graph with its own errors), and a switch that was not looked at must not read as one that is fine.
    Errors errors;
    QString off;       // what goes on in place of the stage while it is off, "Off: the picture goes on unscaled": the block's `off`, else composed
};

// One report per switch of `inputs`, in order; none when there is no switch. A problem of a combination is on the report of its first switch.
// `required` are nodes the run itself needs (an action's Canvas Region, Write, New, Select, Points in Region): a stage that leaves one of them
// without an input it had (a link that goes empty, even to an optional input) refuses the switch.
QList<SwitchReport> checkSwitches(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry,
                                  const QStringList &required = {});

// The answer is remembered for the process, by what it read (the document's graph and groups, the block's inputs, `required`, the reader and the node
// types the registry has for the nodes used): the same template is checked once per content, however often the window lists it, a download finishes or
// a command asks. A check costs one compile for the reference and one for each combination (16 for an app of four switches, twice that with an optional
// picture), so what a repeated call must not do is compile again.
// The number of checks that really compiled (not answered from memory), and the memory forgotten: for the tests and the measurement of that claim.
int switchChecksRun();
void forgetSwitchChecks();

// The errors and warnings of every report, in order (what checkApp and checkAction add).
Errors switchErrors(const QList<SwitchReport> &reports);

} // namespace fugue
