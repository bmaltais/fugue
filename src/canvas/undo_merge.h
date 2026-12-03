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

// Whether the canvas's step at `canvas` came after the workflow's at `document`. A tie is the workflow's step, the later one (two edits
// in one millisecond are not a person's); Undo and Redo both read this one order, so a step undone is always the step Redo brings back.
inline bool canvasLater(qint64 canvas, qint64 document) { return canvas > document; }

inline Side undoSide(const Line &canvas, const Line &document) {
    if (document.undo == 0 && canvas.undo == 0)
        return Side::None;
    return canvasLater(canvas.undo, document.undo) ? Side::Canvas : Side::Document;
}

inline Side redoSide(const Line &canvas, const Line &document) {
    const bool canvasOn = canvas.redo != 0 && canvasLater(canvas.redo, document.undo);
    const bool documentOn = document.redo != 0 && !canvasLater(canvas.undo, document.redo);
    if (canvasOn && documentOn)
        return canvasLater(canvas.redo, document.redo) ? Side::Document : Side::Canvas;
    return canvasOn ? Side::Canvas : documentOn ? Side::Document : Side::None;
}

// An edit made after an undo ends what the other line had undone, and for good: a new step on one stack ends its redo, and undoing that
// step does not bring it back. Fed both lines after every change, it notes a step newer than any its line had and the other line's
// redo step then, by its time; `live` drops an ended redo step from a line. `restart` (another canvas, node or stack) sees the lines
// again without taking what they have for new; a step ended stays ended.
struct Endings {
    qint64 canvasSeen = 0, documentSeen = 0, canvasEnded = 0, documentEnded = 0;

    void restart(const Line &canvas, const Line &document) {
        canvasSeen = canvas.undo;
        documentSeen = document.undo;
    }
    void note(const Line &canvas, const Line &document) {
        if (canvas.undo > canvasSeen) {
            canvasSeen = canvas.undo;
            if (document.redo != 0)
                documentEnded = document.redo;
        }
        if (document.undo > documentSeen) {
            documentSeen = document.undo;
            if (canvas.redo != 0)
                canvasEnded = canvas.redo;
        }
    }
    Line liveCanvas(Line canvas) const {
        if (canvas.redo == canvasEnded)
            canvas.redo = 0;
        return canvas;
    }
    Line liveDocument(Line document) const {
        if (document.redo == documentEnded)
            document.redo = 0;
        return document;
    }
};

} // namespace fugue::undomerge
