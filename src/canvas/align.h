#pragma once

// The math of Align and Distribute (#58, ComfyUI's Align Selected To and Distribute Nodes):
// where each selected node goes, from the boxes it has now. No model, no undo; the canvas
// model applies the result as one edit (CanvasModel::alignSelection).

#include <QHash>
#include <QList>
#include <QPointF>
#include <QRectF>
#include <QString>

namespace fugue::align {

// The room Distribute and Tidy leave between two nodes unless the workflow sets another, and the range it may be set in.
constexpr qreal kDefaultGap = 24;
constexpr qreal kMinGap = 8;
constexpr qreal kMaxGap = 400;

struct Box {
    QString id;
    QRectF rect;         // as drawn, in world units
    bool pinned = false; // pinned in place (#55): never moved, but still counts for the edge
};

enum class Edge { Left, Right, Top, Bottom };
enum class Axis { Horizontal, Vertical };

// The new top left of each node that has to move, to share the selection's outermost `edge`.
QHash<QString, QPointF> alignTo(const QList<Box> &boxes, Edge edge);

// The new top left of each node that has to move, so the gaps between neighbours along `axis`
// are equal. The span from the first start to the furthest end stays; the nodes keep their order. When
// the nodes do not fit the span with a gap of 24 units (or already overlap), the gap is 24 and the
// run grows past the span. A pinned node stays where it is, and no other passes it or comes to lie over it: the
// gaps are even on each side of it, and between two pinned nodes as much as their room allows (what does not
// fit there stays). Fewer than three boxes: nothing moves.
// With a `gap` above 0 (the workflow's setting, #839) the gap is that one: the run starts where the
// first node starts and ends wherever the gaps put it.
QHash<QString, QPointF> distribute(const QList<Box> &boxes, Axis axis, qreal gap = 0);

// The editor's mode names: "left", "right", "top", "bottom", "horizontal", "vertical".
// Moves for the selection, empty for a name it does not know.
QHash<QString, QPointF> arrange(const QList<Box> &boxes, const QString &mode, qreal gap = 0);

} // namespace fugue::align
