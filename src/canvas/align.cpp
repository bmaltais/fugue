#include "canvas/align.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace fugue::align {

namespace {

// Positions are saved as whole numbers; a move smaller than that is no move.
QPointF whole(QPointF p) { return QPointF(std::round(p.x()), std::round(p.y())); }

void put(QHash<QString, QPointF> &moves, const Box &box, QPointF to) {
    to = whole(to);
    if (!box.pinned && to != whole(box.rect.topLeft()))
        moves.insert(box.id, to);
}

} // namespace

QHash<QString, QPointF> alignTo(const QList<Box> &boxes, Edge edge) {
    QHash<QString, QPointF> moves;
    if (boxes.size() < 2)
        return moves;
    qreal target = edge == Edge::Left || edge == Edge::Top ? std::numeric_limits<qreal>::max()
                                                           : std::numeric_limits<qreal>::lowest();
    for (const Box &box : boxes) {
        switch (edge) {
        case Edge::Left: target = std::min(target, box.rect.left()); break;
        case Edge::Right: target = std::max(target, box.rect.right()); break;
        case Edge::Top: target = std::min(target, box.rect.top()); break;
        case Edge::Bottom: target = std::max(target, box.rect.bottom()); break;
        }
    }
    for (const Box &box : boxes) {
        QPointF at = box.rect.topLeft();
        switch (edge) {
        case Edge::Left: at.setX(target); break;
        case Edge::Right: at.setX(target - box.rect.width()); break;
        case Edge::Top: at.setY(target); break;
        case Edge::Bottom: at.setY(target - box.rect.height()); break;
        }
        put(moves, box, at);
    }
    return moves;
}

QHash<QString, QPointF> distribute(const QList<Box> &boxes, Axis axis, qreal setGap) {
    QHash<QString, QPointF> moves;
    if (boxes.size() < 3)
        return moves;
    const bool across = axis == Axis::Horizontal;
    const auto start = [across](const Box &box) { return across ? box.rect.left() : box.rect.top(); };
    const auto length = [across](const Box &box) { return across ? box.rect.width() : box.rect.height(); };

    std::vector<const Box *> order;
    for (const Box &box : boxes)
        order.push_back(&box);
    // The sort is stable, so nodes that start at the same place keep the order they were given in.
    std::stable_sort(order.begin(), order.end(), [&](const Box *a, const Box *b) { return start(*a) < start(*b); });

    qreal first = start(*order.front());
    qreal last = first;
    qreal total = 0;
    for (const Box *box : order) {
        last = std::max(last, start(*box) + length(*box));
        total += length(*box);
    }
    const auto run = [&](size_t from, size_t to, qreal at, qreal gap) {
        for (size_t i = from; i < to; ++i) {
            put(moves, *order[i], across ? QPointF(at, order[i]->rect.top()) : QPointF(order[i]->rect.left(), at));
            at += length(*order[i]) + gap;
        }
    };
    // Nodes that already overlap, or fill the span, would get a negative gap and stay on top of one
    // another: keep a minimum gap and let the run grow past the last node's end instead.
    const size_t count = order.size();
    const auto firstPinned = size_t(std::find_if(order.begin(), order.end(), [](const Box *box) { return box->pinned; }) - order.begin());
    if (firstPinned == count) {
        run(0, count, first, setGap > 0 ? setGap : std::max(kDefaultGap, (last - first - total) / qreal(count - 1)));
        return moves;
    }
    // A pinned node is a wall: the nodes before it end in front of it, those after it start behind it, and those between two
    // share the room there is, or stay where they are when it is too little.
    size_t from = 0; // the first node of the stretch
    qreal wall = std::numeric_limits<qreal>::lowest(); // where what stays so far ends
    for (size_t i = firstPinned; i <= count; ++i) {
        if (i < count && !order[i]->pinned)
            continue;
        const size_t n = i - from;
        qreal need = 0;
        for (size_t k = from; k < i; ++k)
            need += length(*order[k]);
        if (n > 0 && from == 0) { // in front of the first wall
            const qreal room = start(*order[i]) - first - need;
            const qreal gap = setGap > 0 ? setGap : std::max(kDefaultGap, room / qreal(n));
            run(from, i, start(*order[i]) - need - gap * qreal(n), gap);
        } else if (n > 0 && i == count) { // behind the last
            const qreal gap = setGap > 0 ? setGap : std::max(kDefaultGap, (last - wall - need) / qreal(n));
            run(from, i, wall + gap, gap);
        } else if (n > 0) {
            const qreal even = std::floor((start(*order[i]) - wall - need) / qreal(n + 1));
            if (even >= 0) {
                const qreal gap = setGap > 0 ? std::min(setGap, even) : even;
                run(from, i, wall + gap, gap);
            } else {
                for (size_t k = from; k < i; ++k)
                    wall = std::max(wall, start(*order[k]) + length(*order[k]));
            }
        }
        if (i < count)
            wall = std::max(wall, start(*order[i]) + length(*order[i]));
        from = i + 1;
    }
    return moves;
}

QHash<QString, QPointF> arrange(const QList<Box> &boxes, const QString &mode, qreal gap) {
    if (mode == QLatin1String("left"))
        return alignTo(boxes, Edge::Left);
    if (mode == QLatin1String("right"))
        return alignTo(boxes, Edge::Right);
    if (mode == QLatin1String("top"))
        return alignTo(boxes, Edge::Top);
    if (mode == QLatin1String("bottom"))
        return alignTo(boxes, Edge::Bottom);
    if (mode == QLatin1String("horizontal"))
        return distribute(boxes, Axis::Horizontal, gap);
    if (mode == QLatin1String("vertical"))
        return distribute(boxes, Axis::Vertical, gap);
    return {};
}

} // namespace fugue::align
