#include "canvas/link_tags.h"

#include <algorithm>
#include <cmath>

namespace linktags {

qreal fontSize(qreal base, qreal zoom) {
    return zoom > 0 ? std::round(std::max(base, floorScreen / zoom)) : base; // whole pixels: a Text takes no other
}

bool legible(const QString &title, const QString &shown) {
    if (shown == title)
        return !shown.isEmpty();
    if (title.size() <= shortTitle) // a short title is whole or nothing
        return false;
    const int kept = shown.size() - (shown.contains(QChar(0x2026)) ? 1 : 0); // its own characters, not the ellipsis
    return kept >= labelMinChars;
}

QList<Mark> place(const QList<End> &ends, const QList<QRectF> &nodes, qreal baseFont, qreal zoom, const Text &text) {
    const qreal font = fontSize(baseFont, zoom);
    const qreal scale = font / baseFont; // the title's room grows with its size
    const qreal hitHalf = zoom > 0 ? hitHalfScreen / zoom : hitHalfScreen;
    // Top to bottom, then left to right: the first mark keeps its room, and the order does not depend on the links'.
    QList<End> order = ends;
    std::stable_sort(order.begin(), order.end(), [](const End &a, const End &b) {
        return a.port.y() != b.port.y() ? a.port.y() < b.port.y() : a.port.x() < b.port.x();
    });
    QList<Mark> marks;
    QList<QRectF> taken; // the titles placed so far
    for (const End &end : std::as_const(order)) {
        Mark mark;
        mark.end = end;
        mark.dir = end.source ? 1 : -1;
        mark.fontPx = font;
        const qreal start = end.port.x() + mark.dir * (stubLength + labelGap);
        mark.labelX = start;
        const qreal natural = text.width(end.title, font) + 1;
        qreal room = std::min(natural, labelMax * scale);
        // The title's band across the line, and the nearest thing in its way along the line.
        const QRectF band(QPointF(std::min(start, start + mark.dir * 4096), end.port.y() - font * 0.65),
                          QSizeF(4096, font * 1.3));
        qreal free = room;
        auto block = [&](const QRectF &r) {
            if (r.bottom() < band.top() || r.top() > band.bottom() || !r.intersects(band)) // most nodes are off the band's rows
                return;
            const qreal edge = mark.dir > 0 ? r.left() - labelMargin : r.right() + labelMargin;
            const qreal behind = mark.dir > 0 ? r.right() : r.left();
            if (mark.dir > 0 ? behind <= start : behind >= start)
                return; // wholly behind the start
            free = std::min(free, std::max<qreal>(0, mark.dir * (edge - start)));
        };
        for (const QRectF &node : nodes)
            block(node);
        for (const QRectF &other : std::as_const(taken))
            block(other);
        room = free;
        // The whole title where it fits; else its elision in the middle, if enough of it is left to read.
        QString shown = room >= natural ? end.title : text.elide(end.title, font, room);
        if (!legible(end.title, shown))
            shown.clear();
        mark.elided = shown != end.title;
        mark.text = shown;
        if (!shown.isEmpty()) {
            mark.labelWidth = std::min(room, text.width(shown, font) + 1);
            const qreal from = mark.dir > 0 ? start : start - mark.labelWidth;
            taken.append(QRectF(from, end.port.y() - font * 0.65, mark.labelWidth, font * 1.3));
        }
        const qreal reach = stubLength + (mark.labelWidth > 0 ? labelGap + mark.labelWidth : 0);
        const qreal left = mark.dir > 0 ? end.port.x() : end.port.x() - reach;
        mark.hit = QRectF(left, end.port.y() - hitHalf, reach, 2 * hitHalf);
        marks.append(mark);
    }
    return marks;
}

} // namespace linktags
