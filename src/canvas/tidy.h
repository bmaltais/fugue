#pragma once

// Tidy (#839): where the selected nodes go so the graph reads left to right in the order data flows.
// A pure function of every node of the level (its real box, pinned or not, selected or not), the
// links, the Frames and a gap: no model, no undo, no window. The canvas model applies the result as
// one edit (CanvasModel::tidySelection).
//
// - A node sits one column right of its latest input (longest path).
// - A column's nodes are ordered and placed so each wire runs as level as the boxes allow: a wire's
//   ends are the real port rows (a list input's item row included), not the node's middle.
// - The fixed nodes, those not selected, pinned, or with no link inside the selection, stay where they are. The
//   others keep to the right side of the fixed ones they are wired to, and never overlap one.
// - A Frame's nodes are the ones whose middle lies in it, decided once from the boxes given, and it
//   holds exactly those afterwards. A Frame with no fixed node in it is one block, laid out inside and
//   rebuilt with the room it had. A Frame with a fixed node stays as it is, and its other nodes are
//   laid out inside it, or stay when they do not fit. Two Frames that each hold a node of the other and
//   one of their own stay as they are with all they hold.
// - A cycle has no first step: its back wires are left out of the layout.
// - Mirrored (right-to-left): the flow runs from the right.
//
// One pass, the same on its own result: everything comes from the graph, the ids, the sizes and the
// fixed boxes, except where one node of each connected set is (the one with the most wires), and that
// node keeps its place whenever the place is free. Nothing is run until it settles.

#include <QHash>
#include <QList>
#include <QPointF>
#include <QRectF>
#include <QString>

namespace fugue::tidy {

// The room a Frame keeps around its nodes at least; CanvasModel's layout check wants the same.
constexpr qreal kMinPad = 8;

// The room between two columns at least, whatever the gap: wires need it to be read.
constexpr qreal kColumnGap = 96;

struct Node {
    QString id;
    QRectF rect;         // as drawn, in world units: its real size at the system font; which Frame holds it follows its middle
    bool pinned = false; // never moved
    bool selected = true; // an unselected node is never moved either; it is in the way
    QRectF reserved = {}; // the room it may need: its largest picture or live preview too (CanvasModel::reservedRect); null: rect.
                         // Spacing, Frame fit and the wires' room use this, so a result never covers a neighbour or leaves its Frame
};

// A wire from node `from` to node `to`. The offsets are the port rows' heights below each node's top;
// a negative offset is the node's middle.
struct Link {
    QString from;
    QString to;
    qreal fromDy = -1;
    qreal toDy = -1;
};

struct Frame {
    QString id; // each its own
    QRectF rect;
};

struct Options {
    qreal gap = 24; // between the nodes of a column; between columns it is this, and kColumnGap at least
    bool mirrored = false;
    qreal maxPadding = 64; // the room a Frame keeps around its nodes, at most, and its title's room inside one that stays
};

struct Result {
    QHash<QString, QPointF> moves; // the new top left of each node that has to move
    QHash<QString, QRectF> frames; // the new rectangle of each Frame that has to change
    qint64 steps = 0;              // the elementary steps taken, for the test that bounds the work
};

Result tidy(const QList<Node> &nodes, const QList<Link> &links, const QList<Frame> &frames, const Options &options);

} // namespace fugue::tidy
