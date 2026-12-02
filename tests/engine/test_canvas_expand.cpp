// How far Expand grows the canvas (#847): the margins of a side, of four margins and of every ratio preset in both orientations, rounding to
// multiples of 16, and a big growth split in rounds. Plain numbers, no window and no store.
//
// Seam: engine/canvas_expand.h.

#include <QtTest>

#include "engine/canvas_expand.h"
#include "engine/canvas_router.h"

using namespace fugue::canvas;

namespace {

QVariantMap ratio(const char *word, const char *orientation = "landscape") {
    return {{"ratio", word}, {"orientation", orientation}};
}

Margins sum(const QList<Margins> &rounds) {
    Margins total;
    for (const Margins &round : rounds) {
        total.left += round.left;
        total.top += round.top;
        total.right += round.right;
        total.bottom += round.bottom;
    }
    return total;
}

} // namespace

Q_DECLARE_METATYPE(Margins)

class TestCanvasExpand : public QObject {
    Q_OBJECT

private slots:
    void aSideKeepsTheBarsAmounts() {
        const auto grow = [](const QVariantMap &expand, int w, int h) { return expandMargins(expand, w, h); };
        QCOMPARE(grow({{"side", "right"}, {"percent", 25}}, 64, 64).value(), (Margins{0, 0, 16, 0}));
        QCOMPARE(grow({{"side", "left"}, {"percent", 50}}, 64, 64).value(), (Margins{32, 0, 0, 0}));
        QCOMPARE(grow({{"side", "top"}}, 832, 1216).value(), (Margins{0, 304, 0, 0})); // 25% of the height, the default
        QCOMPARE(grow({{"side", "bottom"}, {"pixels", 100}}, 832, 1216).value(), (Margins{0, 0, 0, 100})); // pixels are as given
        QCOMPARE(grow({{"side", "right"}, {"percent", 25}}, 100, 100).value(), (Margins{0, 0, 32, 0})); // 25 px, to the nearest 16
    }

    void aSideThatIsNotOneIsRefused() {
        QCOMPARE(expandMargins({{"side", "up"}}, 64, 64).error().code, QStringLiteral("act_refused"));
        QCOMPARE(expandMargins({}, 64, 64).error().code, QStringLiteral("act_refused"));
    }

    void everyPresetOfAPortraitPicture_data() {
        QTest::addColumn<QString>("ratio");
        QTest::addColumn<QString>("orientation");
        QTest::addColumn<Margins>("margins");
        // 832 x 1216. The axis that is too short grows, the same on both sides, in multiples of 16.
        QTest::newRow("original") << "original" << "landscape" << Margins{208, 304, 208, 304}; // 25% on every side
        QTest::newRow("1:1") << "1:1" << "landscape" << Margins{192, 0, 192, 0};                  // 1216 x 1216
        QTest::newRow("1:1 portrait is the same") << "1:1" << "portrait" << Margins{192, 0, 192, 0};
        QTest::newRow("5:4") << "5:4" << "landscape" << Margins{352, 0, 352, 0};                  // 1520 wanted: 1536
        QTest::newRow("4:3") << "4:3" << "landscape" << Margins{400, 0, 400, 0};                  // 1621.3 wanted: 1632
        QTest::newRow("3:2") << "3:2" << "landscape" << Margins{496, 0, 496, 0};                  // 1824
        QTest::newRow("16:9") << "16:9" << "landscape" << Margins{672, 0, 672, 0};                // 2161.8 wanted: 2176
        QTest::newRow("4:3 portrait") << "4:3" << "portrait" << Margins{48, 0, 48, 0};            // 3:4 is 912 wide: 928
        QTest::newRow("16:9 portrait") << "16:9" << "portrait" << Margins{0, 128, 0, 128};        // 9:16 is already narrower: the height grows
        QTest::newRow("3:2 portrait") << "3:2" << "portrait" << Margins{0, 16, 0, 16};            // 2:3 is 810.7 wide: 832 is over it, so the height grows
    }

    void everyPresetOfAPortraitPicture() {
        QFETCH(QString, ratio);
        QFETCH(QString, orientation);
        QFETCH(Margins, margins);
        const auto grown = expandMargins({{"ratio", ratio}, {"orientation", orientation}}, 832, 1216);
        QVERIFY(grown);
        QCOMPARE(grown.value(), margins);
    }

    void aWidePictureGrowsTallWhenTheRatioIsNarrower() {
        QCOMPARE(expandMargins(ratio("4:3"), 1216, 832).value(), (Margins{0, 48, 0, 48})); // 1216 wide is 912 tall: 80 more
        QCOMPARE(expandMargins(ratio("16:9"), 1216, 832).value(), (Margins{128, 0, 128, 0})); // 832 tall is 1479 wide: 256 more
        QCOMPARE(expandMargins(ratio("16:9", "portrait"), 1216, 832).value(), (Margins{0, 672, 0, 672})); // 9:16 of 1216 is 2162 tall
    }

    void everyResultHoldsThePictureAndHasTheRatio() {
        const int widths[] = {640, 832, 1024, 1216, 1600, 3000};
        const int heights[] = {480, 832, 900, 1216, 2000};
        for (const QString &word : expandRatios())
            for (const QString &orientation : expandOrientations())
                for (int w : widths)
                    for (int h : heights) {
                        const fugue::Result<Margins> grown = expandMargins(ratio(word.toLatin1().constData(), orientation.toLatin1().constData()), w, h);
                        QVERIFY2(grown, qPrintable(QStringLiteral("%1 %2 %3x%4").arg(word, orientation).arg(w).arg(h)));
                        const Margins m = grown.value();
                        QVERIFY(m.left >= 0 && m.top >= 0 && m.right >= 0 && m.bottom >= 0 && m.any());
                        QVERIFY2(m.left % 16 == 0 && m.top % 16 == 0 && m.right % 16 == 0 && m.bottom % 16 == 0, "multiples of 16");
                        if (word == QLatin1String("original"))
                            continue;
                        const QStringList parts = word.split(':');
                        const double want = orientation == QLatin1String("portrait") ? parts[1].toDouble() / parts[0].toDouble() : parts[0].toDouble() / parts[1].toDouble();
                        const double got = double(w + m.left + m.right) / double(h + m.top + m.bottom);
                        // Within the 16 px rounding (both sides the same) of the axis that grew, or a picture that already had the ratio: 25% on every side keeps it.
                        const bool kept = m.sides() == 4;
                        QVERIFY2(kept || std::abs(got - want) < 0.04 * want, qPrintable(QStringLiteral("%1 %2 %3x%4: %5 not %6").arg(word, orientation).arg(w).arg(h).arg(got).arg(want)));
                    }
    }

    void aPictureThatAlreadyHasTheRatioGrowsOnEverySide() {
        QCOMPARE(expandMargins(ratio("16:9"), 1600, 900).value(), (Margins{400, 224, 400, 224}));
        QCOMPARE(expandMargins(ratio("1:1"), 1000, 1000).value(), (Margins{256, 256, 256, 256}));
        // 1604 x 900 is 2 px off 16:9: less than a step of 16, so the same.
        QCOMPARE(expandMargins(ratio("16:9"), 1604, 900).value().sides(), 4);
    }

    void fourMarginsArePixelsOrPercent() {
        const auto grow = [](const QVariantMap &margins) { return expandMargins({{"margins", margins}}, 832, 1216); };
        QCOMPARE(grow({{"left", 100}, {"top", "0"}, {"right", "25%"}, {"bottom", "50%"}}).value(), (Margins{100, 0, 208, 608}));
        QCOMPARE(grow({{"left", "0"}, {"top", "0"}, {"right", "0"}, {"bottom", "10"}}).value(), (Margins{0, 0, 0, 10}));
        QCOMPARE(grow({{"right", 64}}).value(), (Margins{0, 0, 64, 0})); // a side left out grows nothing
    }

    void aMarginThatCropsOrIsNothingIsRefused() {
        QCOMPARE(expandMargins({{"margins", QVariantMap{{"left", -10}}}}, 832, 1216).error().code, QStringLiteral("act_refused"));
        QVERIFY(expandMargins({{"margins", QVariantMap{{"left", -10}}}}, 832, 1216).error().message.contains("crop"));
        QCOMPARE(expandMargins({{"margins", QVariantMap{{"left", "x"}}}}, 832, 1216).error().code, QStringLiteral("act_refused"));
        QCOMPARE(expandMargins({{"margins", QVariantMap{{"left", 0}}}}, 832, 1216).error().code, QStringLiteral("act_refused"));
        QCOMPARE(expandMargins(ratio("7:5"), 832, 1216).error().code, QStringLiteral("act_refused"));
        QCOMPARE(expandMargins(ratio("16:9", "sideways"), 832, 1216).error().code, QStringLiteral("act_refused"));
        // one way to say it
        QCOMPARE(expandMargins({{"side", "left"}, {"ratio", "16:9"}}, 832, 1216).error().code, QStringLiteral("act_refused"));
    }

    void whatTheBarOffersIsOneRound() {
        QCOMPARE(expandRounds({0, 0, 208, 0}, 832, 1216).size(), 1);
        QCOMPARE(expandRounds({416, 0, 0, 0}, 832, 1216).size(), 1); // 50% of the width
        QCOMPARE(expandRounds({208, 304, 208, 304}, 832, 1216).size(), 1);
        QCOMPARE(expandRounds({0, 0, 528, 0}, 1050, 1050).size(), 1); // 50% rounded up to 16 is still one
        QCOMPARE(expandRounds({}, 832, 1216).size(), 0);
    }

    void aBigJumpIsSplitIntoRoundsThatAddUp() {
        const QList<Margins> rounds = expandRounds({672, 0, 672, 0}, 832, 1216); // 16:9 from a portrait picture
        QCOMPARE(rounds.size(), 2);
        QCOMPARE(sum(rounds), (Margins{672, 0, 672, 0}));
        QCOMPARE(rounds.first(), (Margins{336, 0, 336, 0})); // the larger parts first
        QCOMPARE(rounds.last(), (Margins{336, 0, 336, 0}));
        // No round grows a side by more than about half of the picture's side it grows from.
        int width = 832;
        for (const Margins &round : rounds) {
            QVERIFY(std::max(round.left, round.right) <= width / 2 + 16);
            width += round.left + round.right;
        }
        // Every part is a multiple of 16 when the margin is.
        for (const Margins &round : rounds)
            QVERIFY(round.left % 16 == 0 && round.right % 16 == 0);
    }

    void aVeryBigJumpStopsAtEightRoundsAndStillAddsUp() {
        const QList<Margins> rounds = expandRounds({0, 0, 4096, 0}, 64, 64);
        QCOMPARE(rounds.size(), 8);
        QCOMPARE(sum(rounds), (Margins{0, 0, 4096, 0}));
    }

    void amountsThatAreNotMultiplesOf16AreSplitWhole() {
        const QList<Margins> rounds = expandRounds({0, 0, 1001, 0}, 400, 400);
        QCOMPARE(sum(rounds).right, 1001);
        QVERIFY(rounds.size() > 1);
    }

    void theGrownBoundsAreInTheOldPixels() {
        QCOMPARE(grownBounds({10, 20, 30, 40}, 100, 200), (RouteRect{-10, -20, 140, 260}));
    }

    // The router hands the ring to the action: one strip for a side, a strip for each of several, each reaching 32 px into the old picture.
    void theRouterNamesTheStripsOfARing() {
        RouteInput in;
        in.canvasWidth = 832;
        in.canvasHeight = 1216;
        in.resize = grownBounds({0, 0, 208, 0}, 832, 1216);
        QCOMPARE(routeAction(in).strips.size(), size_t(1));
        in.resize = grownBounds({336, 0, 336, 0}, 832, 1216);
        const Route ring = routeAction(in);
        QCOMPARE(ring.strips.size(), size_t(2));
        QCOMPARE(ring.strips.front(), (RouteRect{0, 0, 368, 1216}));
        QCOMPARE(ring.strips.back(), (RouteRect{1504 - 368, 0, 368, 1216}));
        QCOMPARE(ring.fill, (RouteRect{0, 0, 1504, 1216})); // the rectangle that holds them is the whole canvas
    }
};

QTEST_GUILESS_MAIN(TestCanvasExpand)
#include "test_canvas_expand.moc"
