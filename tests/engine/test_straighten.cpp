// Straighten's maths (#953, engine/straighten.h): the level angle of a drawn line, the largest rectangle that stays inside a turned
// picture, the box that holds it whole, and where an output pixel reads. Pure numbers: no picture, no window.

#include <QtTest>

#include <cmath>

#include "engine/straighten.h"

using namespace fugue;

class StraightenTest : public QObject {
    Q_OBJECT

private slots:
    void aLevelLineNeedsNoTurn() {
        QCOMPARE(straighten::levelAngle(0, 5, 100, 5), 0.0);
        QCOMPARE(straighten::levelAngle(10, 0, 10, 80), 0.0); // upright
        QCOMPARE(straighten::levelAngle(3, 3, 3, 3), 0.0);    // no length
    }

    void aLineSlopingDownToTheRightTurnsCounterclockwise() {
        // 5 degrees below level at the right: the picture turns 5 degrees counterclockwise (negative) to level it.
        const double rad = 5.0 * M_PI / 180.0;
        QVERIFY(std::abs(straighten::levelAngle(0, 0, std::cos(rad), std::sin(rad)) + 5.0) < 1e-9);
        QVERIFY(std::abs(straighten::levelAngle(0, 0, std::cos(rad), -std::sin(rad)) - 5.0) < 1e-9);
    }

    void theDirectionOfTheDragDoesNotMatter() {
        const double rad = 12.0 * M_PI / 180.0;
        const double forward = straighten::levelAngle(0, 0, 100 * std::cos(rad), 100 * std::sin(rad));
        const double backward = straighten::levelAngle(100 * std::cos(rad), 100 * std::sin(rad), 0, 0);
        QVERIFY(std::abs(forward - backward) < 1e-9);
    }

    void aLineNearTheVerticalIsMadeUpright() {
        // Leaning 4 degrees clockwise from upright (top to the right): turn 4 degrees counterclockwise.
        const double rad = 4.0 * M_PI / 180.0;
        QVERIFY(std::abs(straighten::levelAngle(0, 100, 100 * std::sin(rad), 100 - 100 * std::cos(rad)) + 4.0) < 1e-9);
        // And the opposite lean.
        QVERIFY(std::abs(straighten::levelAngle(0, 100, -100 * std::sin(rad), 100 - 100 * std::cos(rad)) - 4.0) < 1e-9);
    }

    void theAngleIsNeverPast45() {
        for (int degrees = -180; degrees <= 180; degrees += 7) {
            const double rad = degrees * M_PI / 180.0;
            const double turn = straighten::levelAngle(0, 0, std::cos(rad), std::sin(rad));
            QVERIFY2(std::abs(turn) <= 45.0 + 1e-9, qPrintable(QString::number(degrees)));
        }
    }

    void anAngleFoldsIntoHalfATurn() {
        QCOMPARE(straighten::wrapped(190.0), -170.0);
        QCOMPARE(straighten::wrapped(-180.0), 180.0);
        QCOMPARE(straighten::wrapped(360.0), 0.0);
        QCOMPARE(straighten::wrapped(30.0), 30.0);
    }

    void noTurnKeepsEverything() {
        QCOMPARE(straighten::keepScale(QSize(300, 200), 0.0), 1.0);
        QCOMPARE(straighten::keptSize(QSize(300, 200), 0.0), QSize(300, 200));
        QCOMPARE(straighten::keptSize(QSize(300, 200), 360.0), QSize(300, 200));
        QCOMPARE(straighten::expandedSize(QSize(300, 200), 0.0), QSize(300, 200));
    }

    void aHalfTurnKeepsEverythingToo() {
        QCOMPARE(straighten::keptSize(QSize(300, 200), 180.0), QSize(300, 200));
    }

    void aSquareTurnedBy45KeepsTheInnerSquare() {
        // The largest square in a unit square turned 45 degrees has side 1 / sqrt(2) * ... : 1 / (cos + sin) = 1 / sqrt(2).
        QVERIFY(std::abs(straighten::keepScale(QSize(1000, 1000), 45.0) - 1.0 / std::sqrt(2.0)) < 1e-9);
        QCOMPARE(straighten::keptSize(QSize(1000, 1000), 45.0), QSize(707, 707));
    }

    void theKeptRectangleHasThePicturesShapeAndItsCornersAreInside() {
        const QSize in(1200, 800);
        for (double angle : {0.5, 1.0, 3.3, -7.0, 15.0, -29.5, 44.0, 91.0, -135.0}) {
            const double k = straighten::keepScale(in, angle);
            QVERIFY2(k > 0.0 && k <= 1.0, qPrintable(QString::number(angle)));
            const double rad = angle * M_PI / 180.0;
            const double c = std::abs(std::cos(rad));
            const double s = std::abs(std::sin(rad));
            const double a = k * in.width() / 2;
            const double b = k * in.height() / 2;
            // Its corner turned back into the picture stays inside it, and one of the two limits is met (it is the largest).
            const double needW = a * c + b * s;
            const double needH = a * s + b * c;
            QVERIFY2(needW <= in.width() / 2.0 + 1e-6, qPrintable(QString::number(angle)));
            QVERIFY2(needH <= in.height() / 2.0 + 1e-6, qPrintable(QString::number(angle)));
            QVERIFY2(std::abs(needW - in.width() / 2.0) < 1e-6 || std::abs(needH - in.height() / 2.0) < 1e-6, qPrintable(QString::number(angle)));
            const QSize kept = straighten::keptSize(in, angle);
            QVERIFY(std::abs(double(kept.width()) / kept.height() - 1.5) < 0.01);
        }
    }

    void aWorkedExample() {
        // 4:3 picture, 10 degrees: k = min(w / (w c + h s), h / (w s + h c)) with w = 400, h = 300.
        const double c = std::cos(10.0 * M_PI / 180.0);
        const double s = std::sin(10.0 * M_PI / 180.0);
        const double k = std::min(400.0 / (400 * c + 300 * s), 300.0 / (400 * s + 300 * c));
        QVERIFY(std::abs(straighten::keepScale(QSize(400, 300), 10.0) - k) < 1e-12);
        QVERIFY(std::abs(straighten::keepScale(QSize(400, 300), -10.0) - k) < 1e-12); // the sign does not matter
    }

    void theWholeTurnedPictureBoxIsAtLeastThePicture() {
        QCOMPARE(straighten::expandedSize(QSize(400, 300), 90.0), QSize(300, 400));
        const QSize box = straighten::expandedSize(QSize(400, 300), 30.0);
        QCOMPARE(box, QSize(int(std::ceil(400 * std::cos(M_PI / 6) + 300 * std::sin(M_PI / 6) - 1e-6)),
                            int(std::ceil(400 * std::sin(M_PI / 6) + 300 * std::cos(M_PI / 6) - 1e-6))));
        QVERIFY(box.width() >= 400 && box.height() >= 300);
    }

    void anEmptyPictureGivesNoScale() {
        QCOMPARE(straighten::keepScale(QSize(0, 10), 5.0), 0.0);
        QCOMPARE(straighten::keptSize(QSize(0, 10), 5.0), QSize(1, 1));
    }

    void theCentreOfTheOutputReadsTheCentreOfThePicture() {
        const QPointF at = straighten::sourcePoint(QSize(100, 60), QSize(50, 30), 23.0, 25, 15); // the output pixel just past its centre
        QVERIFY(std::abs(at.x() - 50.0) < 1.0 && std::abs(at.y() - 30.0) < 1.0);
        const QPointF same = straighten::sourcePoint(QSize(100, 60), QSize(100, 60), 0.0, 10, 20);
        QCOMPARE(same, QPointF(10.5, 20.5));
    }

    void aClockwiseTurnReadsFromWhereThePictureCameFrom() {
        // A turn of 90 degrees clockwise puts the picture's right on the output's bottom: the output pixel at the bottom centre
        // reads from the picture's right edge.
        const QPointF at = straighten::sourcePoint(QSize(40, 40), QSize(40, 40), 90.0, 20, 39);
        QVERIFY(std::abs(at.x() - 39.5) < 1e-9);
        QVERIFY(std::abs(at.y() - 19.5) < 1e-9);
    }
};

QTEST_APPLESS_MAIN(StraightenTest)
#include "test_straighten.moc"
