// Which card is drawn on top at a point and who gets the pointer (card_stack.h), on plain rectangles: equal stack values, the
// error chip hanging below a card, the resize corner of the top card, a port under a covering card and a hidden port.

#include <QtTest>

#include "canvas/card_stack.h"

using namespace fugue::cardstack;

namespace {
Card card(QRectF body, int stack = 0, QRectF chip = {}) {
    Card c;
    c.body = body;
    c.frame = body;
    c.chip = chip;
    c.stack = stack;
    return c;
}
} // namespace

class TestCardStack : public QObject {
    Q_OBJECT

private slots:
    void theHigherStackValueIsOnTopAndTheLaterRowBetweenEquals() {
        Cards cards{card({0, 0, 100, 100}, 1), card({50, 0, 100, 100}, 2), card({60, 0, 100, 100}, 2)};
        QCOMPARE(topAt(cards, {70, 10}), 2); // equal stack values: the later row
        QCOMPARE(topAt(cards, {20, 10}), 0);
        QCOMPARE(topAt(cards, {500, 10}), -1);
        QVERIFY(above(cards, 1, 0));
        QVERIFY(above(cards, 2, 1));
        QVERIFY(!above(cards, 1, 2));
        cards[0].stack = 3;
        QCOMPARE(topAt(cards, {70, 10}), 0);
        QVERIFY(above(cards, 0, 2));
    }

    void theErrorChipIsPartOfItsCardsHitShape() {
        // Card 0's chip hangs under it, over card 1's body, which is drawn below card 0.
        Cards cards{card({0, 0, 100, 100}, 2, {0, 105, 100, 40}), card({0, 120, 100, 100}, 1)};
        const QPointF inChip(10, 130);
        QCOMPARE(topAt(cards, inChip), 1);   // the body test alone does not see the chip
        QCOMPARE(ownerAt(cards, inChip), 0); // the chip is drawn over the lower card
        QCOMPARE(countAt(cards, inChip), 2); // so the canvas covers there
        // Card 1 raised: its body is over the chip.
        cards[1].stack = 3;
        QCOMPARE(ownerAt(cards, inChip), 1);
        // A chip over empty canvas is its card's, with no other card to cover.
        const QPointF below(10, 110);
        QCOMPARE(ownerAt(cards, below), 0);
        QCOMPARE(countAt(cards, below), 1);
        QCOMPARE(topAt(cards, below), -1);
        // No chip: nothing there.
        cards[0].chip = {};
        QCOMPARE(ownerAt(cards, below), -1);
    }

    void theResizeCornerBelongsToTheTopCard() {
        Cards cards{card({0, 0, 100, 100}, 1), card({50, 50, 100, 100}, 2)};
        int row = -1;
        // (55, 55) is the top-left corner of card 1, though card 0 lies under it.
        QCOMPARE(cornerAt(cards, {55, 55}, 10, &row), QString("nw"));
        QCOMPARE(row, 1);
        // (95, 95) is card 0's bottom-right corner, but card 1 covers it: not a corner of the top card.
        QCOMPARE(cornerAt(cards, {95, 95}, 10, &row), QString());
        QCOMPARE(row, 1);
        QCOMPARE(cornerAt(cards, {95, 5}, 10, &row), QString("ne"));
        QCOMPARE(row, 0);
        cards[0].collapsed = true;
        QCOMPARE(cornerAt(cards, {95, 5}, 10), QString());
        // The corner is never more than half the card.
        QCOMPARE(cornerAt(cards, {120, 120}, 1000, &row), QString("se"));
    }

    void aPortUnderAHigherCardIsHiddenButNotOnItsEdge() {
        Cards cards{card({0, 0, 100, 100}, 1), card({50, 0, 100, 100}, 2)};
        // Card 0's output at its right edge, x = 100, lies inside card 1, which is over it.
        QVERIFY(portHidden(cards, 0, {100, 50}, false, -1));
        // Card 1's input at x = 50 is inside card 0, which is under it: found.
        QVERIFY(!portHidden(cards, 1, {50, 50}, false, -1));
        // On the covering card's edge: it only touches it.
        QVERIFY(!portHidden(cards, 0, {50, 50}, false, -1)); // x = 50 is card 1's left edge, not inside it
        // Raised the other way, the port is found again.
        cards[0].stack = 3;
        QVERIFY(!portHidden(cards, 0, {100, 50}, false, -1));
        QVERIFY(portHidden(cards, 1, {50, 50}, false, -1));
    }

    void aPortIsHiddenFromTheResizeCornerOfACardAboveIt() {
        Cards cards{card({0, 0, 100, 100}, 1), card({90, 90, 100, 100}, 2)};
        // The pointer is on card 1's corner (over 1): card 0's port near it is not offered, so the corner resizes.
        QVERIFY(portHidden(cards, 0, {100, 85}, true, 1));
        QVERIFY(!portHidden(cards, 0, {100, 85}, false, 1));
        // A port of the card itself, or of one above it, stays.
        QVERIFY(!portHidden(cards, 1, {90, 100}, true, 1));
    }

    void aChipCoversAPortOfALowerCard() {
        Cards cards{card({0, 0, 100, 100}, 2, {0, 105, 100, 40}), card({0, 120, 100, 100}, 1)};
        QVERIFY(portHidden(cards, 1, {0.5, 130}, false, -1));
        cards[1].stack = 3;
        QVERIFY(!portHidden(cards, 1, {0.5, 130}, false, -1));
    }
};

QTEST_GUILESS_MAIN(TestCardStack)
#include "test_card_stack.moc"
