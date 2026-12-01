// The checkerboard behind a transparent canvas (CheckerItem): squares of a constant size from the canvas's corner, light and
// dark alternating, drawn only inside the item (so zooming far in never makes a big texture), following the origin.

#include <QImage>
#include <QPainter>
#include <QtTest>

#include "canvas/checker_item.h"

using namespace fugue;

class TestCheckerItem : public QObject {
    Q_OBJECT

    static QImage drawn(CheckerItem &item) {
        QImage image(int(item.width()), int(item.height()), QImage::Format_ARGB32_Premultiplied);
        QPainter painter(&image);
        item.paint(&painter);
        painter.end();
        return image;
    }

private slots:
    void squaresAlternateFromTheOrigin() {
        CheckerItem item;
        item.setSize(QSizeF(40, 24));
        item.setCell(8);
        item.setLight(Qt::white);
        item.setDark(Qt::black);
        const QImage image = drawn(item);
        QCOMPARE(image.pixelColor(0, 0), QColor(Qt::white));
        QCOMPARE(image.pixelColor(7, 7), QColor(Qt::white));
        QCOMPARE(image.pixelColor(8, 0), QColor(Qt::black));
        QCOMPARE(image.pixelColor(0, 8), QColor(Qt::black));
        QCOMPARE(image.pixelColor(8, 8), QColor(Qt::white));
        QCOMPARE(image.pixelColor(39, 23), QColor(Qt::white)); // column 4, row 2: even, light
    }

    void thePatternFollowsTheOrigin() {
        CheckerItem item;
        item.setSize(QSizeF(32, 16));
        item.setCell(8);
        item.setLight(Qt::white);
        item.setDark(Qt::black);
        item.setOriginX(-3); // panned 3 px left: the light square at the corner ends at 5
        QVERIFY(!item.darkAt(0, 0));
        QVERIFY(!item.darkAt(4, 0));
        QVERIFY(item.darkAt(5, 0));
        QVERIFY(!item.darkAt(13, 0));
        const QImage image = drawn(item);
        QCOMPARE(image.pixelColor(4, 0), QColor(Qt::white));
        QCOMPARE(image.pixelColor(5, 0), QColor(Qt::black));
        QCOMPARE(image.pixelColor(13, 0), QColor(Qt::white));
    }

    // Squares that are not whole pixels (a layer's thumbnail) keep to the same pattern.
    void squaresOfHalfPixelsAlternateToo() {
        CheckerItem item;
        item.setSize(QSizeF(22, 22));
        item.setCell(5.5);
        item.setLight(Qt::white);
        item.setDark(Qt::black);
        const QImage image = drawn(item);
        QCOMPARE(image.pixelColor(2, 2), QColor(Qt::white));
        QCOMPARE(image.pixelColor(8, 2), QColor(Qt::black));
        QCOMPARE(image.pixelColor(8, 8), QColor(Qt::white));
    }

    void aHugeCanvasNeverMakesABigItem() {
        // The view cuts the canvas's rectangle to the screen, so the item's size is the view's, not the canvas's at this zoom.
        CheckerItem item;
        item.setSize(QSizeF(1920, 1080));
        item.setOriginX(-5.0e6);
        item.setOriginY(-3.0e6);
        const QImage image = drawn(item);
        QCOMPARE(image.size(), QSize(1920, 1080));
        QVERIFY(image.pixelColor(0, 0) != image.pixelColor(int(item.cell()), 0));
    }
};

QTEST_MAIN(TestCheckerItem)
#include "test_checker_item.moc"
