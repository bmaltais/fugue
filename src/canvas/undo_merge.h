#pragma once

// One Undo for a Canvas area that follows a Region node (spec 12.11): the canvas's own history (revisions) and the workflow's
// stack are two lines of steps, each with a time (a revision's, a step's from when it was pushed). Undo takes back the one that
// came last; Redo brings back the one that came first of what was undone, each only while it is newer than the other line's top
// step (an edit made after an undo ends what the other line had undone, as one stack's new step does). No model, no store: the
// callers read the times.

#include <QtGlobal>

namespace fugue::undomerge {

enum class Side { None, Canvas, Document };

// The times (ms since the epoch) of what a line would take back (`undo`) and bring back (`redo`); 0 for none.
struct Line {
    qint64 undo = 0;
    qint64 redo = 0;
};

// A tie goes to the workflow's step: two edits in one millisecond are not a person's.
inline Side undoSide(const Line &canvas, const Line &document) {
    if (document.undo == 0 && canvas.undo == 0)
        return Side::None;
    return canvas.undo > document.undo ? Side::Canvas : Side::Document;
}

inline Side redoSide(const Line &canvas, const Line &document) {
    const bool canvasOn = canvas.redo != 0 && canvas.redo > document.undo;
    const bool documentOn = document.redo != 0 && document.redo > canvas.undo;
    if (canvasOn && documentOn)
        return canvas.redo < document.redo ? Side::Canvas : Side::Document;
    return canvasOn ? Side::Canvas : documentOn ? Side::Document : Side::None;
}

} // namespace fugue::undomerge
