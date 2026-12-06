#include "canvas/card_stack.h"

#include <algorithm>

namespace fugue::cardstack {

namespace {
bool holds(const Card &card, const QPointF &at) {
    return card.body.contains(at) || (!card.chip.isEmpty() && card.chip.contains(at));
}
// The row on top among those `hit` accepts.
template <class Hit> int topWhere(const Cards &cards, Hit hit) {
    int top = -1;
    for (int i = 0; i < int(cards.size()); ++i)
        if (hit(cards[size_t(i)]) && (top < 0 || cards[size_t(i)].stack >= cards[size_t(top)].stack))
            top = i;
    return top;
}
} // namespace

bool above(const Cards &cards, int a, int b) {
    const int upper = cards[size_t(a)].stack, lower = cards[size_t(b)].stack;
    return upper > lower || (upper == lower && a > b);
}

int topAt(const Cards &cards, const QPointF &at) {
    return topWhere(cards, [&](const Card &card) { return card.body.contains(at); });
}

int ownerAt(const Cards &cards, const QPointF &at) {
    return topWhere(cards, [&](const Card &card) { return holds(card, at); });
}

int countAt(const Cards &cards, const QPointF &at) {
    return int(std::count_if(cards.begin(), cards.end(), [&](const Card &card) { return holds(card, at); }));
}

QString cornerAt(const Cards &cards, const QPointF &at, qreal size, int *row) {
    const int top = topAt(cards, at);
    if (row)
        *row = top;
    if (top < 0 || cards[size_t(top)].collapsed)
        return {};
    const QRectF &frame = cards[size_t(top)].frame;
    const qreal reach = std::min({size, frame.width() / 2, frame.height() / 2});
    const bool west = at.x() < frame.left() + reach, east = at.x() >= frame.right() - reach;
    const bool north = at.y() < frame.top() + reach, south = at.y() >= frame.bottom() - reach;
    if (!(west || east) || !(north || south))
        return {};
    return QString(north ? "n" : "s") + (west ? "w" : "e");
}

bool portHidden(const Cards &cards, int row, const QPointF &port, bool onCorner, int overPointer) {
    if (onCorner && overPointer >= 0 && above(cards, overPointer, row))
        return true;
    for (int k = 0; k < int(cards.size()); ++k) {
        const Card &other = cards[size_t(k)];
        const auto strictlyIn = [&](const QRectF &r) {
            return port.x() > r.left() && port.x() < r.right() && port.y() > r.top() && port.y() < r.bottom();
        };
        if (k != row && (strictlyIn(other.body) || (!other.chip.isEmpty() && strictlyIn(other.chip))) && above(cards, k, row))
            return true;
    }
    return false;
}

} // namespace fugue::cardstack
