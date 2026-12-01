#pragma once

// A checkerboard (#238 follow-up): the squares behind a picture that has transparency, as Photoshop shows it. One
// QQuickPaintedItem, drawn only for the part of it that is in the item (the owner sizes it to what is on screen, so zooming
// far in never makes a big texture); the squares have a constant size on screen (`cell`, in view pixels, whatever the
// zoom, Photoshop's and GIMP's convention) and start at `originX`, `originY` (the canvas's corner), so they follow pan.
// It never takes the pointer. The same squares serve the Canvas view's canvas, and are what the other previews draw.

#include <QColor>
#include <QQuickPaintedItem>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue {

class CheckerItem : public QQuickPaintedItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(qreal cell READ cell WRITE setCell NOTIFY changed FINAL)
    Q_PROPERTY(QColor light READ light WRITE setLight NOTIFY changed FINAL)
    Q_PROPERTY(QColor dark READ dark WRITE setDark NOTIFY changed FINAL)
    Q_PROPERTY(qreal originX READ originX WRITE setOriginX NOTIFY changed FINAL)
    Q_PROPERTY(qreal originY READ originY WRITE setOriginY NOTIFY changed FINAL)

public:
    explicit CheckerItem(QQuickItem *parent = nullptr);

    qreal cell() const { return m_cell; }
    void setCell(qreal v);
    QColor light() const { return m_light; }
    void setLight(const QColor &c);
    QColor dark() const { return m_dark; }
    void setDark(const QColor &c);
    qreal originX() const { return m_originX; }
    void setOriginX(qreal v);
    qreal originY() const { return m_originY; }
    void setOriginY(qreal v);

    // True when the square at item point (x, y) is a dark one.
    bool darkAt(qreal x, qreal y) const;

    void paint(QPainter *painter) override;

signals:
    void changed();

private:
    qreal m_cell = 8;
    QColor m_light = QColor(0xf2, 0xf2, 0xf2);
    QColor m_dark = QColor(0xd2, 0xd2, 0xd2);
    qreal m_originX = 0, m_originY = 0;
};

} // namespace fugue
