#pragma once

// Which card is drawn on top at a point, and so who gets the pointer: the one place that knows the stacking order and each
// card's hit shape. Plain rectangles and numbers (no model, no QML), so CanvasModel's hit tests (nodeAt, portAt,
// resizeCornerAt, cardUnderAt, drawnAbove) and the window's pointer rule (FugueCanvas.isTopAt) all ask the same code, and a
// test pins it down apart from the window.
//
// Order: the higher `stack` value is drawn over; between equal values the later row is. That is how the cards are drawn
// (CanvasNode.qml `z: stack`, siblings in row order).
//
// A card's hit shape is its body (the shown width by the height), the error chip that hangs below it (reported by the
// window; empty when none) and, inside the open body's full frame, its four resize corners. A card's body or chip takes the
// pointer where no card above it has a body or chip.

#include <QPointF>
#include <QRectF>
#include <QString>
#include <vector>

namespace fugue::cardstack {

struct Card {
    QRectF body;   // what is drawn and hit: the shown width (the collapsed header's when collapsed) by the height
    QRectF frame;  // the open card's full width by the height: where the resize corners are
    QRectF chip;   // the error chip under the card, empty without one
    int stack = 0; // raised when selected or moved
    bool collapsed = false;
};

using Cards = std::vector<Card>;

// Whether card `a` is drawn over card `b` (rows into `cards`).
bool above(const Cards &cards, int a, int b);

// The row drawn on top by its body at a point (-1: none): what a click selects, what hover and the resize corners follow.
int topAt(const Cards &cards, const QPointF &at);

// The row that takes the pointer at a point (-1: none): the top by body or error chip.
int ownerAt(const Cards &cards, const QPointF &at);

// How many cards have their body or error chip at a point: above 1, a card lies over another there.
int countAt(const Cards &cards, const QPointF &at);

// The resize corner of the card on top by body at a point ("nw", "ne", "sw", "se"; empty: none, the card collapsed, or not in a
// corner), a square of `size` (never more than half the card). `row` is that card's row.
QString cornerAt(const Cards &cards, const QPointF &at, qreal size, int *row = nullptr);

// Whether a port of row `row` at `port` is covered by a card above that row (an edge that only touches it does not), or, when
// `onCorner`, the pointer is on the resize corner of the card `overPointer` that lies above the row, which must still resize.
bool portHidden(const Cards &cards, int row, const QPointF &port, bool onCorner, int overPointer);

} // namespace fugue::cardstack
