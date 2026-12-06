#pragma once

// Helpers for the tests that save the README's pictures (#94, docs/recording-screenshots.md).

#include <QImage>
#include <QQuickItem>
#include <QQuickWindow>

#include "window_grab.h"

namespace readme_shot {

// The part of the window the canvas shows its nodes in, trimmed to what is drawn on it plus
// `margin` pixels: no menu bar, no zoom badge, no empty canvas around the graph. `skipTop` leaves out
// that many pixels at the top of the canvas (the breadcrumb of an entered group).
inline QImage graphOnly(QQuickWindow *window, QQuickItem *canvas, int margin = 28, int skipTop = 0) {
    const QImage shot = test_support::grab(window).convertToFormat(QImage::Format_ARGB32);
    const QRect area = QRectF(canvas->mapToScene(QPointF(0, 0)), QSizeF(canvas->width(), canvas->height())).toRect()
                           .intersected(shot.rect());
    // The canvas has a soft vignette: its corners are a few levels darker than its middle, so the corner
    // pixel is no reference for "empty". The background is the median of the pixels along the canvas's
    // top and bottom edges (the graph is rarely there, and a median ignores what is).
    QList<int> reds, greens, blues;
    for (int x = area.left() + 4; x <= area.right() - 4; x += 4)
        for (const int y : {area.top() + 4, area.bottom() - 4}) {
            const QRgb pixel = shot.pixel(x, y);
            reds << qRed(pixel);
            greens << qGreen(pixel);
            blues << qBlue(pixel);
        }
    const auto median = [](QList<int> &values) {
        std::sort(values.begin(), values.end());
        return values.at(values.size() / 2);
    };
    const QRgb background = qRgb(median(reds), median(greens), median(blues));
    const auto differs = [&](QRgb pixel) {
        return qAbs(qRed(pixel) - qRed(background)) > 6 || qAbs(qGreen(pixel) - qGreen(background)) > 6
               || qAbs(qBlue(pixel) - qBlue(background)) > 6;
    };
    QRect box;
    for (int y = area.top(); y <= area.bottom(); ++y)
        for (int x = area.left(); x <= area.right(); ++x) {
            if (x < area.left() + 110 && y > area.bottom() - 90) // the zoom badge
                continue;
            // The neighbours' shadow and edge: a divider line and a few stray pixels along each side of the canvas,
            // and a dark smudge in its top-left corner (the menu bar's and sidebar's shadow, dark or light, up to about 150 x 40 px),
            // none of it a node: the outer 8 px and a 160 x 64 px corner are not measured.
            if (x < area.left() + 8 || x > area.right() - 8 || y < area.top() + 8 || y > area.bottom() - 8
                || (x < area.left() + 160 && y < area.top() + 64))
                continue;
            if (y < area.top() + skipTop) // the breadcrumb inside a group
                continue;
            if (differs(shot.pixel(x, y)))
                box = box.isNull() ? QRect(x, y, 1, 1) : box.united(QRect(x, y, 1, 1));
        }
    return shot.copy(box.adjusted(-margin, -margin, margin, margin).intersected(area));
}

} // namespace readme_shot
