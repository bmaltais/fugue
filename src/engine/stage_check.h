#pragma once

// What turning a switch off does to the rest of the workflow (spec 4.9, "Switches"; docs/canvas-actions-design.md 1.2).
//
// A switch is an input of an `app` or `action` block with no role and a `bypass` list (engine/input_binding.h). Off, the run's copy has
// every listed node Bypassed (spec 3.5): each output of such a node takes the value of its first input of the same type, and an
// output with none comes back empty. So a stage that ends in the type it started with (a picture upscaled, a picture sharpened) is
// simply skipped, and a stage that changes type in the middle (encode, sample, decode) leaves its readers with nothing.
//
// The check compiles the workflow twice: with every switch on, and with this one off (its targets, a Switch's condition, take false
// too). A node outside the list that the second compile skips, and the first did not, because what it reads is now empty
// (`upstream_empty`) or muted (`upstream_muted`) through a strict input, refuses the switch, in words that name the reader and its input.
// A lazy input (spec 3.2) is not strict: a Switch whose chosen side the stage no longer feeds refuses it, one that chooses the other
// side accepts it, which is how a stage that changes type ends: in a lazy Switch at its exit, chosen by the same switch (as its target).
// A Switch whose condition is not written in the document (linked to a node) cannot be judged here, and is accepted.
//
// Pure: a document and a registry in; reports out. Nothing is run, and the file is never changed. The same call serves `app_invalid` and
// `action_invalid` (checkApp, checkAction), and so `fugue app info`, the App view, the canvas check and the template check.

#include <QList>
#include <QString>

#include "engine/document.h"
#include "engine/error.h"
#include "engine/input_binding.h"

namespace fugue {

class Registry;

struct SwitchReport {
    QString key;       // the switch's key
    Errors errors;     // why it cannot be turned off, in words; empty when it can
    QString off;       // what goes on in place of the stage while it is off, "Off: the picture goes on unscaled": the block's `off`, else composed
};

// One report per switch of `inputs`, in order. Switches the workflow does not compile with (a graph with its own errors) get no errors
// from here: the compile says so elsewhere.
QList<SwitchReport> checkSwitches(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry);

// The errors of every report, in order (what checkApp and checkAction add).
Errors switchErrors(const QList<SwitchReport> &reports);

} // namespace fugue
