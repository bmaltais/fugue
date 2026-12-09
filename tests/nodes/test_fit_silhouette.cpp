// Fit to Silhouette (#1087, spec 14.4): a cut-out drawn bigger and off to one side of its reference is put back on it
// (IoU), a picture that already fits is left alone to the pixel, and what it cannot trust is passed through with a
// warning. The drifted picture is drawn here from the shape's own formula (4 x 4 samples a pixel), not by the node's warp.

#include <QtTest>

#include <cmath>

#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/fit_silhouette.h"
#include "nodes/pixel_io.h"

using namespace fugue;
using nodes::Pixels;

namespace {

constexpr int kSize = 768; // over the search's 256 px, so the reduced masks are the ones searched

// A body with an ear and a tail, so no scale and shift but the right one lines it up (it has no symmetry). Drawn on a
// 256 px grid and stretched to the picture.
bool inside(double x, double y) {
    x *= 256.0 / kSize;
    y *= 256.0 / kSize;
    const double u = (x - 120.0) / 70.0, v = (y - 140.0) / 50.0;
    if (u * u + v * v <= 1.0)
        return true;
    const double ex = (x - 80.0) / 14.0, ey = (y - 80.0) / 30.0; // ear
    if (ex * ex + ey * ey <= 1.0)
        return true;
    return x >= 180.0 && x <= 226.0 && y >= 150.0 && y <= 162.0; // tail
}

// The shape's alpha as seen after the content was scaled by `scale` about the centre and moved by (dx, dy).
float coverage(int px, int py, double scale, double dx, double dy) {
    int hits = 0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) {
            const double x = px + (i + 0.5) / 4.0, y = py + (j + 0.5) / 4.0;
            hits += inside((x - kSize / 2.0 - dx) / scale + kSize / 2.0, (y - kSize / 2.0 - dy) / scale + kSize / 2.0);
        }
    return hits / 16.0f;
}

// RGBA: a color that changes across the picture, so premultiplying and back is seen to keep it.
Pixels cutout(double scale, double dx, double dy, bool alpha = true) {
    Pixels out(kSize, kSize, alpha ? 4 : 3);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            out.at(x, y, 0) = 0.2f + 0.6f * float(x) / kSize;
            out.at(x, y, 1) = 0.7f - 0.4f * float(y) / kSize;
            out.at(x, y, 2) = 0.5f;
            if (alpha)
                out.at(x, y, 3) = coverage(x, y, scale, dx, dy);
        }
    return out;
}

Pixels alphaOf(const Pixels &p) {
    Pixels out(p.width, p.height, 1);
    for (int y = 0; y < p.height; ++y)
        for (int x = 0; x < p.width; ++x)
            out.at(x, y, 0) = p.at(x, y, p.channels == 4 ? 3 : 0);
    return out;
}

Value valueOf(const Pixels &p) {
    const vips::VImage image = vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), p.width,
                                                                 p.height, p.channels, VIPS_FORMAT_FLOAT);
    return Value(MediaHandle::fromImage(image).value());
}

bool sameImage(const Value &a, const Value &b) {
    return a.media().image().value().get_image() == b.media().image().value().get_image();
}

// The IoU of two masks, each cut at 0.5.
double hardIou(const Pixels &a, const Pixels &b) {
    int both = 0, either = 0;
    for (size_t i = 0; i < a.data.size(); ++i) {
        both += a.data[i] > 0.5f && b.data[i] > 0.5f;
        either += a.data[i] > 0.5f || b.data[i] > 0.5f;
    }
    return either ? double(both) / either : 0.0;
}

} // namespace

class TestFitSilhouette : public QObject {
    Q_OBJECT

    Kernels m_kernels;

    Result<Values> run(const Value &image, const Value &reference, double minGain = 0.02) {
        NodeContext context;
        context.node = "n";
        context.inputs = Values{{"image", image}, {"reference", reference}, {"min_gain", minGain}};
        context.progress = [](double, const QString &, const QString &) {};
        return m_kernels.node("fugue/fit-silhouette")->run(context);
    }

    static QString warningCode(const Result<Values> &r) { return r.warnings().isEmpty() ? QString() : r.warnings().first().code; }

private slots:
    void initTestCase() {
        nodes::addBuiltinKernels(m_kernels);
        initVips();
    }

    void aScaledAndShiftedCutOutIsPutBackOnItsReference() {
        const Pixels reference = cutout(1.0, 0.0, 0.0), repaint = cutout(1.07, 12.0, -5.0);
        QVERIFY(hardIou(alphaOf(repaint), alphaOf(reference)) < 0.9); // it is off, to begin with
        // The reference as a picture with alpha, then as a plain mask: the same silhouette.
        for (const bool asMask : {false, true}) {
            Pixels target = reference;
            if (asMask) {
                target = Pixels(kSize, kSize, 3);
                for (int y = 0; y < kSize; ++y)
                    for (int x = 0; x < kSize; ++x)
                        for (int c = 0; c < 3; ++c)
                            target.at(x, y, c) = reference.at(x, y, 3);
            }
            const Result<Values> r = run(valueOf(repaint), valueOf(target));
            QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
            QVERIFY(r.warnings().isEmpty());
            const Pixels moved = nodes::pixelsOf(r.value().value("image"), "image").value();
            const Pixels mask = nodes::pixelsOf(r.value().value("mask"), "mask").value();
            QCOMPARE(QSize(moved.width, moved.height), QSize(kSize, kSize));
            const double iou = hardIou(alphaOf(moved), alphaOf(reference));
            QVERIFY2(iou >= 0.97, qPrintable(QStringLiteral("IoU %1").arg(iou)));
            QCOMPARE(hardIou(alphaOf(mask), alphaOf(moved)), 1.0); // the mask output is the picture's alpha
            // Straight alpha comes back straight: the blue is 0.5 wherever anything is drawn, edges included (no dark fringe).
            for (int y = 0; y < kSize; ++y)
                for (int x = 0; x < kSize; ++x)
                    if (moved.at(x, y, 3) > 0.05f)
                        QVERIFY2(std::abs(moved.at(x, y, 2) - 0.5f) < 0.01f, qPrintable(QStringLiteral("blue at %1, %2").arg(x).arg(y)));
        }
    }

    void aPairThatFitsIsUnchangedToThePixel() {
        const Pixels same = cutout(1.0, 0.0, 0.0);
        const Value image = valueOf(same);
        const Result<Values> r = run(image, valueOf(same));
        QVERIFY(r.ok());
        QVERIFY(r.warnings().isEmpty());
        QVERIFY(sameImage(r.value().value("image"), image));
        QCOMPARE(nodes::pixelsOf(r.value().value("image"), "image").value().data, same.data);
        QCOMPARE(hardIou(alphaOf(nodes::pixelsOf(r.value().value("mask"), "mask").value()), alphaOf(same)), 1.0);
    }

    void whatItCannotTrustIsPassedThroughWithAWarning() {
        const Pixels reference = cutout(1.0, 0.0, 0.0);
        const Value drifted = valueOf(cutout(1.07, 12.0, -5.0));
        // A gain the fit cannot reach.
        Result<Values> r = run(drifted, valueOf(reference), 0.9);
        QVERIFY(r.ok());
        QCOMPARE(warningCode(r), QStringLiteral("fit_unsure"));
        QVERIFY(sameImage(r.value().value("image"), drifted));
        // Nothing to fit: an empty silhouette, and a picture with no alpha.
        r = run(drifted, valueOf(Pixels(kSize, kSize, 4)));
        QVERIFY(r.ok());
        QCOMPARE(warningCode(r), QStringLiteral("fit_unsure"));
        const Value opaque = valueOf(cutout(1.0, 0.0, 0.0, false));
        r = run(opaque, valueOf(reference));
        QVERIFY(r.ok());
        QCOMPARE(warningCode(r), QStringLiteral("fit_unsure"));
        QVERIFY(sameImage(r.value().value("image"), opaque));
    }

    void aReferenceOfAnotherSizeIsScaledAndAnOutOfRangeLimitIsAnError() {
        const Pixels reference = cutout(1.0, 0.0, 0.0);
        const Value half = valueOf(nodes::resample(reference, kSize / 2, kSize / 2, nodes::ResizeMethod::Area));
        const Result<Values> r = run(valueOf(cutout(1.07, 12.0, -5.0)), half);
        QVERIFY(r.ok());
        QCOMPARE(warningCode(r), QStringLiteral("reference_resized"));
        const Result<Values> bad = run(valueOf(reference), valueOf(reference), 2.0);
        QVERIFY(!bad.ok());
        QCOMPARE(bad.errors().first().code, QStringLiteral("value_out_of_range"));
    }
};

QTEST_MAIN(TestFitSilhouette)
#include "test_fit_silhouette.moc"
