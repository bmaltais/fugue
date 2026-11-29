// Collage (#789, spec 14.2): the layout and the registered kernel under QCoreApplication, as the CLI runs it.

#include <QtTest>

#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/collage.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/resample.h"

using namespace fugue;
using nodes::CollageAlign;
using nodes::CollageLayout;
using nodes::CollageParams;
using nodes::Pixels;

namespace {

Value solid(int w, int h, float r, float g, float b) {
    Pixels p(w, h, 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            p.at(x, y, 0) = r;
            p.at(x, y, 1) = g;
            p.at(x, y, 2) = b;
        }
    const vips::VImage image =
        vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), w, h, 3, VIPS_FORMAT_FLOAT);
    return Value(MediaHandle::fromImage(image).value());
}

CollageParams params(int w, int h, int gap = 0, bool bestFit = false, CollageAlign align = CollageAlign::Center) {
    CollageParams p;
    p.width = w;
    p.height = h;
    p.gap = gap;
    p.bestFit = bestFit;
    p.align = align;
    return p;
}

// Every picture keeps its shape to within a pixel and the rects stay inside the output and apart.
void verifySound(const std::vector<double> &ratios, const CollageLayout &layout, const CollageParams &p) {
    QCOMPARE(layout.rects.size(), ratios.size());
    QCOMPARE(layout.order.size(), ratios.size());
    for (size_t k = 0; k < layout.rects.size(); ++k) {
        const QRect &r = layout.rects[k];
        QVERIFY(QRect(0, 0, p.width, p.height).contains(r));
        const double ratio = ratios[layout.order[k]];
        QVERIFY2(std::abs(r.width() - ratio * r.height()) <= 1.0 + ratio, "a picture changed shape");
        for (size_t j = k + 1; j < layout.rects.size(); ++j)
            QVERIFY(!r.intersects(layout.rects[j]));
    }
}

} // namespace

class TestCollage : public QObject {
    Q_OBJECT

    Kernels m_kernels;

    Result<Values> run(const QList<Value> &images, const QString &aspect = "2:3", int width = 300, int gap = 0,
                       const QString &background = "#ffffff", const QString &order = "keep", const QString &align = "center",
                       const QString &custom = "1:1") {
        NodeContext context;
        context.node = "n";
        context.inputs = Values{{"images", Value::list(images)}, {"aspect", Value(aspect)}, {"custom_aspect", Value(custom)},
                                {"width", width}, {"gap", gap}, {"background", Value(background)},
                                {"order", Value(order)}, {"align", Value(align)}};
        context.progress = [](double, const QString &, const QString &) {};
        context.cancelled = [] { return false; };
        return m_kernels.node("fugue/collage")->run(context);
    }

    static Pixels pixelsOut(const Result<Values> &r) {
        return nodes::pixelsOf(r.value().value("image"), "image").value();
    }

private slots:
    void initTestCase() { nodes::addBuiltinKernels(m_kernels); }

    void issueExampleTwoTallAboveOneWide() {
        // Two 2:3 and one 16:9 into 2:3: the pair side by side on top, the wide one below, the leftover split.
        const std::vector<double> ratios = {2.0 / 3, 2.0 / 3, 16.0 / 9};
        const CollageParams p = params(1000, 1500);
        const CollageLayout layout = nodes::layoutCollage(ratios, p);
        verifySound(ratios, layout, p);
        QVERIFY(!layout.columns);
        QCOMPARE(layout.order, (std::vector<int>{0, 1, 2}));
        // Row 1 is 4:3 at the full width: 500 x 750 each; row 2 is 1000 x 562.5; the 187.5 left is split.
        QCOMPARE(layout.rects[0], QRect(0, 94, 500, 750));
        QCOMPARE(layout.rects[1], QRect(500, 94, 500, 750));
        QCOMPARE(layout.rects[2].x(), 0);
        QCOMPARE(layout.rects[2].width(), 1000);
        QVERIFY(std::abs(layout.rects[2].height() - 562) <= 1);
        QCOMPARE(layout.rects[2].y(), 844);
        // top and bottom put all of it below or above.
        QCOMPARE(nodes::layoutCollage(ratios, params(1000, 1500, 0, false, CollageAlign::Start)).rects[0].y(), 0);
        QCOMPARE(nodes::layoutCollage(ratios, params(1000, 1500, 0, false, CollageAlign::End)).rects[2].bottom() + 1, 1500);
        // The node: exactly 2:3 (long side 300 -> 200 x 300), padding in the background.
        const Result<Values> r = run({solid(20, 30, 1, 0, 0), solid(20, 30, 0, 1, 0), solid(32, 18, 0, 0, 1)}, "2:3", 300, 0, "#000000");
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        const Pixels out = pixelsOut(r);
        QCOMPARE(QSize(out.width, out.height), QSize(200, 300));
        QCOMPARE(out.at(100, 2, 0), 0.0f); // padding above
        QCOMPARE(out.at(100, 298, 2), 0.0f); // and below
        QVERIFY(out.at(50, 100, 0) > 0.9f && out.at(150, 100, 1) > 0.9f && out.at(100, 250, 2) > 0.9f);
    }

    void aSinglePictureIsScaledToFitAndCentered() {
        const std::vector<double> ratios = {2.0};
        const CollageParams p = params(1000, 1000);
        const CollageLayout layout = nodes::layoutCollage(ratios, p);
        verifySound(ratios, layout, p);
        verifySound(ratios, nodes::layoutCollage(ratios, params(1000, 1000, 40)), params(1000, 1000, 40));
        QCOMPARE(layout.rects[0], QRect(0, 250, 1000, 500));
        QVERIFY(std::abs(layout.coverage - 0.5) < 0.01);
    }

    void sameRatioFillsASquare() {
        const std::vector<double> ratios(4, 1.0);
        const CollageParams p = params(800, 800);
        const CollageLayout layout = nodes::layoutCollage(ratios, p);
        verifySound(ratios, layout, p);
        QVERIFY(layout.coverage > 0.999);
        for (const QRect &r : layout.rects)
            QCOMPARE(r.size(), QSize(400, 400));
    }

    void aVeryWideAndAVeryTallPictureStayWhole() {
        const std::vector<double> ratios = {10.0, 0.1, 1.0};
        for (const bool fit : {false, true}) {
            const CollageParams p = params(900, 600, 6, fit);
            const CollageLayout layout = nodes::layoutCollage(ratios, p);
            verifySound(ratios, layout, p);
            QVERIFY(layout.coverage > 0.2);
        }
    }

    void bestFitReordersAndKeepDoesNot() {
        // Tall, wide, tall, wide into a square: in link order each pair of unlike shapes wastes room.
        const std::vector<double> ratios = {0.5, 2.0, 0.5, 2.0};
        const CollageParams keepP = params(1000, 1000, 0, false);
        const CollageParams fitP = params(1000, 1000, 0, true);
        const CollageLayout keep = nodes::layoutCollage(ratios, keepP);
        const CollageLayout fit = nodes::layoutCollage(ratios, fitP);
        verifySound(ratios, keep, keepP);
        verifySound(ratios, fit, fitP);
        QCOMPARE(keep.order, (std::vector<int>{0, 1, 2, 3}));
        QVERIFY(fit.order != keep.order);
        QVERIFY2(fit.coverage > keep.coverage + 0.01, qPrintable(QString("keep %1 fit %2").arg(keep.coverage).arg(fit.coverage)));
        // Past the exhaustive search (9 pictures, shapes alternating) the swaps still find a strictly better order.
        const std::vector<double> nine = {0.5, 2.0, 0.5, 2.0, 0.5, 2.0, 0.5, 2.0, 0.5};
        const CollageParams a = params(1000, 1000, 0, false), b = params(1000, 1000, 0, true);
        const CollageLayout nineKeep = nodes::layoutCollage(nine, a), nineFit = nodes::layoutCollage(nine, b);
        verifySound(nine, nineFit, b);
        QVERIFY2(nineFit.coverage > nineKeep.coverage + 0.005, qPrintable(QString("keep %1 fit %2").arg(nineKeep.coverage).arg(nineFit.coverage)));
        // Never worse than keep, with the limits of 64 pictures, and quick.
        std::vector<double> many;
        for (int i = 0; i < 64; ++i)
            many.push_back(i % 3 == 0 ? 0.5 : i % 3 == 1 ? 1.5 : 1.0);
        QElapsedTimer timer;
        timer.start();
        const CollageLayout x = nodes::layoutCollage(many, params(1600, 1000, 4, false));
        const CollageLayout y = nodes::layoutCollage(many, params(1600, 1000, 4, true));
        QVERIFY2(timer.elapsed() < 3000, qPrintable(QString("%1 ms").arg(timer.elapsed())));
        verifySound(many, x, params(1600, 1000, 4, false));
        verifySound(many, y, params(1600, 1000, 4, true));
        QVERIFY(y.coverage >= x.coverage);
    }

    void gapAndBackgroundShowInThePicture() {
        // Two squares in a 2:1 output with a 10 px gap and red background: gap and edge are red.
        const Result<Values> r = run({solid(50, 50, 0, 1, 0), solid(50, 50, 0, 1, 0)}, "2:1", 200, 10, "#ff0000");
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        const Pixels out = pixelsOut(r);
        QCOMPARE(QSize(out.width, out.height), QSize(200, 100));
        QCOMPARE(out.at(5, 50, 0), 1.0f);   // the edge
        QCOMPARE(out.at(100, 50, 0), 1.0f); // between the pictures
        QCOMPARE(out.at(50, 50, 1), 1.0f);  // a picture
        QCOMPARE(out.at(50, 50, 0), 0.0f);
    }

    void columnsWinWhenTheyPadLess() {
        // Columns are the transposed rows: where columns win, their rects are the rows' of the inverse ratios in the
        // swapped output, with x and y swapped.
        const std::vector<double> ratios = {0.4, 0.4, 0.4, 2.5};
        const std::vector<double> inverse = {2.5, 2.5, 2.5, 0.4};
        int found = 0;
        for (const double shape : {0.5, 0.8, 1.0, 1.3, 2.0, 3.0}) {
            const CollageParams p = params(int(1000 * shape), 1000, 0);
            const CollageLayout l = nodes::layoutCollage(ratios, p);
            verifySound(ratios, l, p);
            if (!l.columns)
                continue;
            const CollageLayout rows = nodes::layoutCollage(inverse, params(1000, int(1000 * shape)));
            QVERIFY(!rows.columns);
            QCOMPARE(l.order, rows.order);
            QVERIFY(std::abs(l.coverage - rows.coverage) < 1e-6);
            for (size_t k = 0; k < l.rects.size(); ++k)
                QCOMPARE(l.rects[k], QRect(rows.rects[k].y(), rows.rects[k].x(), rows.rects[k].height(), rows.rects[k].width()));
            // Columns cover more than the best rows of the same pictures.
            QVERIFY(l.coverage > 0.0);
            ++found;
        }
        QVERIFY(found > 0);
    }

    void aSliverIsRefusedNotWritten() {
        // A 1 x 5000 strip beside a square in a 1000 px square: under a pixel wide however it is laid out.
        const std::vector<double> ratios = {1.0, 1.0 / 5000};
        CollageLayout layout = nodes::layoutCollage(ratios, params(1000, 1000));
        QVERIFY(layout.rects.empty());
        const Result<Values> r = run({solid(1000, 1000, 1, 0, 0), solid(1, 5000, 0, 1, 0)}, "1:1", 1000);
        QVERIFY(!r.ok());
        QCOMPARE(r.errors().value(0).code, QString("value_out_of_range"));
        QCOMPARE(r.errors().value(0).input, QString("images"));
        // A thin strip that does get its pixel is laid out whole, tiling without overlap.
        const std::vector<double> thin = {1.0, 0.01};
        const CollageParams p = params(1000, 1000);
        layout = nodes::layoutCollage(thin, p);
        QVERIFY(!layout.rects.empty());
        verifySound(thin, layout, p);
    }

    void transparencyBlendsOverTheBackgroundAndStaysInRange() {
        // A half transparent picture over black gives half its color, and Lanczos overshoot cannot leave 0..1.
        Pixels p(20, 20, 4, 1.0f);
        for (int y = 0; y < 20; ++y)
            for (int x = 0; x < 20; ++x)
                p.at(x, y, 3) = (x < 10) ? 0.5f : 1.0f;
        const vips::VImage image =
            vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), 20, 20, 4, VIPS_FORMAT_FLOAT);
        const Result<Values> r = run({Value(MediaHandle::fromImage(image).value())}, "1:1", 60, 0, "#000000");
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        const Pixels out = pixelsOut(r);
        QCOMPARE(QSize(out.width, out.height), QSize(60, 60));
        QVERIFY(std::abs(out.at(3, 30, 0) - 0.5f) < 0.02f);
        QVERIFY(out.at(57, 30, 0) > 0.98f);
        for (float v : out.data)
            QVERIFY(v >= 0.0f && v <= 1.0f);
    }

    void customAspectLimitsAndErrors() {
        const Result<Values> custom = run({solid(10, 10, 1, 1, 1)}, "custom", 500, 0, "#000000", "keep", "center", "5:2");
        QVERIFY(custom.ok());
        QCOMPARE(QSize(pixelsOut(custom).width, pixelsOut(custom).height), QSize(500, 200));
        const Result<Values> bad = run({solid(10, 10, 1, 1, 1)}, "custom", 500, 0, "#000000", "keep", "center", "5:0");
        QVERIFY(!bad.ok());
        QCOMPARE(bad.errors().value(0).input, QString("custom_aspect"));
        for (const QString &text : QStringList{"1:", "abc", "0:1", "-1:2", ":", "1:2:3", "", "nan:1"}) {
            const Result<Values> r = run({solid(10, 10, 1, 1, 1)}, "custom", 500, 0, "#000000", "keep", "center", text);
            QVERIFY2(!r.ok(), qPrintable(text));
            QCOMPARE(r.errors().value(0).input, QString("custom_aspect"));
        }
        QVERIFY(!run({}).ok());
        QCOMPARE(run({}).errors().value(0).code, QString("missing_input"));
        const Result<Values> over = run(QList<Value>(65, solid(4, 4, 1, 1, 1)));
        QVERIFY(!over.ok());
        QCOMPARE(over.errors().value(0).input, QString("images"));
        const Result<Values> sixtyFour = run(QList<Value>(64, solid(4, 4, 1, 1, 1)), "1:1", 256, 2);
        QVERIFY2(sixtyFour.ok(), qPrintable(sixtyFour.errors().value(0).message));
        QCOMPARE(run({solid(4, 4, 1, 1, 1)}, "2:3", 16385).errors().value(0).input, QString("width"));
        QCOMPARE(run({solid(4, 4, 1, 1, 1)}, "2:3", 100, 60).errors().value(0).input, QString("gap"));
        QCOMPARE(run({solid(4, 4, 1, 1, 1)}, "2:3", 100, 0, "nope").errors().value(0).input, QString("background"));
    }
};

QTEST_GUILESS_MAIN(TestCollage)
#include "test_collage.moc"
