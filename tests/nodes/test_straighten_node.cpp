// Rotate's Straighten (#953): any angle, cut to the largest rectangle or kept whole.
//
// Seam: the pixel function nodes/straighten_pixels.h on small pictures built in memory (what the Rotate kernel calls), and the
// kernel's own check for a picture that would pass the largest side. The maths is tests/engine/test_straighten.cpp's.

#include <QtTest>

#include <cmath>

#include "engine/straighten.h"
#include "nodes/kernels.h"
#include "nodes/straighten_pixels.h"

using namespace fugue;
using nodes::Pixels;

namespace {

// A level horizon at row `top` (white above, black below), `slope` degrees of tilt about the middle column when not 0.
Pixels horizon(int width, int height, double tiltDegrees) {
    Pixels image(width, height, 3);
    const double slope = std::tan(tiltDegrees * M_PI / 180.0);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const double edge = height / 2.0 + (x + 0.5 - width / 2.0) * slope;
            const float value = y + 0.5 < edge ? 1.0f : 0.0f;
            for (int ch = 0; ch < 3; ++ch)
                image.at(x, y, ch) = value;
        }
    return image;
}

// The row where the column goes from white to black, to a fraction of a pixel.
double edgeRow(const Pixels &image, int x) {
    double row = 0;
    for (int y = 0; y < image.height; ++y)
        row += image.at(x, y, 0);
    return row; // the white pixels in the column, which is where the edge sits
}

} // namespace

class TestStraightenNode : public QObject {
    Q_OBJECT

private slots:
    void noAngleGivesThePictureBack() {
        const Pixels image = horizon(40, 30, 0.0);
        const Pixels out = nodes::straightened(image, 0.0, false);
        QCOMPARE(out.width, 40);
        QCOMPARE(out.data, image.data);
        QCOMPARE(nodes::straightened(image, 360.0, true).data, image.data);
    }

    void turningATiltedHorizonBackLevelsIt() {
        const Pixels tilted = horizon(240, 160, 6.0);
        const Pixels out = nodes::straightened(tilted, -6.0, false);
        QCOMPARE(QSize(out.width, out.height), straighten::keptSize(QSize(240, 160), -6.0));
        double lowest = 1e9, highest = -1e9;
        for (int x = 2; x < out.width - 2; ++x) {
            const double row = edgeRow(out, x);
            lowest = std::min(lowest, row);
            highest = std::max(highest, row);
        }
        QVERIFY2(highest - lowest < 1.6, qPrintable(QString("the edge moves %1 rows across the picture").arg(highest - lowest)));
        // Left alone, the same picture's edge moves by the tilt: 240 * tan 6 degrees = 25 rows.
        QVERIFY(std::abs(edgeRow(tilted, 235) - edgeRow(tilted, 4)) > 20);
    }

    void aCutPictureHasNoEmptyCorner() {
        Pixels solid(160, 100, 4, 0.5f);
        for (int y = 0; y < solid.height; ++y)
            for (int x = 0; x < solid.width; ++x)
                solid.at(x, y, 3) = 1.0f;
        for (double angle : {3.0, -17.0, 38.0, 100.0}) {
            const Pixels out = nodes::straightened(solid, angle, false);
            QCOMPARE(out.channels, 4);
            QCOMPARE(QSize(out.width, out.height), straighten::keptSize(QSize(160, 100), angle));
            for (int y = 0; y < out.height; ++y)
                for (int x = 0; x < out.width; ++x) {
                    QVERIFY2(out.at(x, y, 3) > 0.999f, qPrintable(QString("alpha %1 at %2,%3, %4 degrees").arg(out.at(x, y, 3)).arg(x).arg(y).arg(angle)));
                    QVERIFY(std::abs(out.at(x, y, 0) - 0.5f) < 1e-4f);
                }
        }
    }

    void aWholePictureHasTransparentCornersAndGainsAnAlpha() {
        const Pixels solid(160, 100, 3, 0.25f);
        const Pixels out = nodes::straightened(solid, 20.0, true);
        QCOMPARE(out.channels, 4);
        QCOMPARE(QSize(out.width, out.height), straighten::expandedSize(QSize(160, 100), 20.0));
        QCOMPARE(out.at(0, 0, 3), 0.0f);
        QCOMPARE(out.at(out.width - 1, out.height - 1, 3), 0.0f);
        QCOMPARE(out.at(out.width / 2, out.height / 2, 3), 1.0f);
        QVERIFY(std::abs(out.at(out.width / 2, out.height / 2, 0) - 0.25f) < 1e-5f);
    }

    void aPicturesOwnTransparencyIsKept() {
        Pixels half(100, 100, 4, 0.8f);
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                half.at(x, y, 3) = x < 50 ? 0.0f : 1.0f;
        const Pixels out = nodes::straightened(half, 10.0, false);
        QVERIFY(out.at(2, out.height / 2, 3) < 0.01f);
        QVERIFY(out.at(out.width - 3, out.height / 2, 3) > 0.99f);
        QVERIFY(std::abs(out.at(out.width - 3, out.height / 2, 0) - 0.8f) < 1e-4f); // no colour from the clear half leaks in
    }

    void aPictureKeptWholeThatWouldPassTheLargestSideIsRefused() {
        Kernels kernels;
        nodes::addPixelKernels(kernels);
        NodeContext context;
        context.node = "n";
        context.inputs = {{"rotation", QString("none")}, {"angle", 45.0}, {"fit", QString("keep everything")}};
        context.inputSizes.insert("image", QSize(16000, 16000));
        QCOMPARE(kernels.node("fugue/rotate")->check(context).size(), 1);
        context.inputs.insert("fit", QString("crop to fit"));
        QVERIFY(kernels.node("fugue/rotate")->check(context).isEmpty());
        context.inputs.insert("angle", 0.0);
        context.inputs.insert("fit", QString("keep everything"));
        QVERIFY(kernels.node("fugue/rotate")->check(context).isEmpty());
    }
};

QTEST_APPLESS_MAIN(TestStraightenNode)
#include "test_straighten_node.moc"
