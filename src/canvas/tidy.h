#pragma once

// Tidy (#839): where the selected nodes go so the graph reads left to right in the order data flows.
// A pure function of the nodes' real boxes, their links, the Frames and a gap: no model, no undo, no
// window. The canvas model applies the result as one edit (CanvasModel::tidySelection).
//
// - A node sits one column right of its latest input (longest path), with `gap` between columns.
// - A column's nodes are ordered and placed so each wire runs as level as the boxes allow: a wire's
//   ends are the real port rows (a list input's item row included), not the node's middle.
// - A pinned node, and a node with no link inside the selection, stay where they are; the others
//   flow around them and never overlap them.
// - Nodes of a Frame stay together in it: the Frame is laid out as one block and its rectangle is
//   rebuilt around its nodes with the padding it had.
// - A cycle has no first step: its back wires are left out of the layout, so it ends in some order
//   but never hangs.
// - Mirrored (right-to-left): the flow runs from the right.
// Running it again on its own result moves nothing.

#include <QHash>
#include <QList>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QStringList>

namespace fugue::tidy {

struct Node {
    QString id;
    QRectF rect;         // as drawn, in world units: its real size at the system font
    bool pinned = false; // never moved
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
    QString id;
    QRectF rect;
    QStringList nodes; // the ids it lists; a node whose middle lies inside belongs to it as well
};

struct Options {
    qreal gap = 24; // between columns and between the nodes of a column
    bool mirrored = false;
    qreal maxPadding = 64; // the room a Frame keeps around its nodes, at most: a Frame drawn wide is laid out as a snug one
};

struct Result {
    QHash<QString, QPointF> moves;  // the new top left of each node that has to move
    QHash<QString, QRectF> frames;  // the new rectangle of each Frame that has to change
};

Result tidy(const QList<Node> &nodes, const QList<Link> &links, const QList<Frame> &frames, const Options &options);

} // namespace fugue::tidy
