#include "canvas/checker_item.h"

#include <QBrush>
#include <QImage>
#include <QPainter>

#include <algorithm>
#include <cmath>

namespace fugue {

CheckerItem::CheckerItem(QQuickItem *parent) : QQuickPaintedItem(parent) {
    setAcceptedMouseButtons(Qt::NoButton);
    setAntialiasing(false);
    setOpaquePainting(true);
}

void CheckerItem::setCell(qreal v) {
    v = std::max<qreal>(1, v);
    if (v == m_cell)
        return;
    m_cell = v;
    update();
    emit changed();
}

void CheckerItem::setLight(const QColor &c) {
    if (c == m_light)
        return;
    m_light = c;
    update();
    emit changed();
}

void CheckerItem::setDark(const QColor &c) {
    if (c == m_dark)
        return;
    m_dark = c;
    update();
    emit changed();
}

void CheckerItem::setOriginX(qreal v) {
    if (v == m_originX)
        return;
    m_originX = v;
    update();
    emit changed();
}

void CheckerItem::setOriginY(qreal v) {
    if (v == m_originY)
        return;
    m_originY = v;
    update();
    emit changed();
}

bool CheckerItem::darkAt(qreal x, qreal y) const {
    const long long col = static_cast<long long>(std::floor((x - m_originX) / m_cell));
    const long long row = static_cast<long long>(std::floor((y - m_originY) / m_cell));
    return ((col + row) & 1) != 0;
}

void CheckerItem::paint(QPainter *painter) {
    const QRectF area(0, 0, width(), height());
    if (m_cell == std::floor(m_cell)) {
        // Whole squares: one fill with a tile of two by two (a pan draws this each step; square by square it costs 15 times as much).
        const int side = static_cast<int>(m_cell);
        QImage tile(2 * side, 2 * side, QImage::Format_ARGB32_Premultiplied);
        tile.fill(m_light);
        QPainter squares(&tile);
        squares.fillRect(side, 0, side, side, m_dark);
        squares.fillRect(0, side, side, side, m_dark);
        squares.end();
        painter->setBrushOrigin(QPointF(std::round(std::fmod(m_originX, 2 * m_cell)), std::round(std::fmod(m_originY, 2 * m_cell))));
        painter->fillRect(area, QBrush(tile));
        return;
    }
    painter->fillRect(area, m_light);
    // Only the squares in the item: its size is what is on screen, so the count is bounded by the window.
    const long long col0 = static_cast<long long>(std::floor((0 - m_originX) / m_cell));
    const long long row0 = static_cast<long long>(std::floor((0 - m_originY) / m_cell));
    const long long col1 = static_cast<long long>(std::floor((width() - m_originX) / m_cell));
    const long long row1 = static_cast<long long>(std::floor((height() - m_originY) / m_cell));
    for (long long row = row0; row <= row1; ++row)
        for (long long col = col0; col <= col1; ++col) {
            if (((col + row) & 1) == 0)
                continue;
            const qreal x = std::round(m_originX + col * m_cell);
            const qreal y = std::round(m_originY + row * m_cell);
            const qreal r = std::round(m_originX + (col + 1) * m_cell);
            const qreal b = std::round(m_originY + (row + 1) * m_cell);
            painter->fillRect(QRectF(QPointF(x, y), QPointF(r, b)).intersected(area), m_dark);
        }
}

} // namespace fugue
