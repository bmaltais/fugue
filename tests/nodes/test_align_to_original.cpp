// Align to Original (#809, spec 14.4): the drift measure (nodes/align_to_original.h) on a real picture moved by known
// amounts, and the registered kernel as the scheduler calls it. The moved pictures are made here with a Lanczos-3
// resampler, not the node's own bilinear warp, so the measure is checked against an independent picture.

#include <QtTest>

#include <algorithm>
#include <cmath>
#include <vector>

#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/align_to_original.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "test_paths.h"

using namespace fugue;
using nodes::AlignDrift;
using nodes::AlignLimits;
using nodes::Pixels;
using Outcome = nodes::AlignDrift::Outcome;

namespace {

double lanczos3(double t) {
    t = std::abs(t);
    if (t < 1e-9)
        return 1.0;
    if (t >= 3.0)
        return 0.0;
    const double pt = M_PI * t;
    return 3.0 * std::sin(pt) * std::sin(pt / 3.0) / (pt * pt);
}

// One axis of `in` resampled: out[i] reads in at (i + 0.5 - c - shift) / scale + c - 0.5, edges replicated.
struct Taps {
    std::vector<int> index;
    std::vector<double> weight;
};
std::vector<Taps> axisTaps(int n, double scale, double shift) {
    std::vector<Taps> taps(static_cast<size_t>(n));
    const double c = n / 2.0;
    for (int i = 0; i < n; ++i) {
        const double src = (i + 0.5 - c - shift) / scale + c - 0.5;
        const int base = int(std::floor(src));
        double sum = 0.0;
        for (int k = base - 2; k <= base + 3; ++k) {
            const double w = lanczos3(src - k);
            taps[size_t(i)].index.push_back(std::clamp(k, 0, n - 1));
            taps[size_t(i)].weight.push_back(w);
            sum += w;
        }
        for (double &w : taps[size_t(i)].weight)
            w /= sum;
    }
    return taps;
}

// The picture as an edit model that drifted would draw it: what is at (x, y) in `in` lands at
// (sx * (x - cx) + cx + dx, sy * (y - cy) + cy + dy). The axes are separate, so rows, then columns.
Pixels drifted(const Pixels &in, double sx, double sy, double dx, double dy) {
    const std::vector<Taps> tx = axisTaps(in.width, sx, dx), ty = axisTaps(in.height, sy, dy);
    Pixels rows(in.width, in.height, in.channels), out(in.width, in.height, in.channels);
    for (int y = 0; y < in.height; ++y)
        for (int x = 0; x < in.width; ++x)
            for (int c = 0; c < in.channels; ++c) {
                double v = 0.0;
                for (size_t k = 0; k < tx[size_t(x)].index.size(); ++k)
                    v += tx[size_t(x)].weight[k] * in.at(tx[size_t(x)].index[k], y, c);
                rows.at(x, y, c) = float(v);
            }
    for (int y = 0; y < in.height; ++y)
        for (int x = 0; x < in.width; ++x)
            for (int c = 0; c < in.channels; ++c) {
                double v = 0.0;
                for (size_t k = 0; k < ty[size_t(y)].index.size(); ++k)
                    v += ty[size_t(y)].weight[k] * rows.at(x, ty[size_t(y)].index[k], c);
                out.at(x, y, c) = std::clamp(float(v), 0.0f, 1.0f);
            }
    return out;
}

// The largest distance, anywhere in a w x h frame, between two drifts.
double frameError(const AlignDrift &found, double sx, double sy, double dx, double dy, int w, int h) {
    return std::hypot(std::abs(found.scaleX - sx) * w / 2.0 + std::abs(found.dx - dx), std::abs(found.scaleY - sy) * h / 2.0 + std::abs(found.dy - dy));
}

QString describe(const AlignDrift &d) {
    return QStringLiteral("%1, %2 px, %3 x %4").arg(d.dx).arg(d.dy).arg(d.scaleX, 0, 'f', 5).arg(d.scaleY, 0, 'f', 5);
}

Value valueOf(const Pixels &p) {
    const vips::VImage image = vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), p.width,
                                                                 p.height, p.channels, VIPS_FORMAT_FLOAT);
    return Value(MediaHandle::fromImage(image).value());
}

// One decoded image behind both values: passed through, not made again.
bool sameImage(const Value &a, const Value &b) {
    return a.media().image().value().get_image() == b.media().image().value().get_image();
}

// A painted block and a recoloured area that do not drift with the rest, as an edit's changed region would not.
void paintChanges(Pixels &p, const QRect &block, const QRect &recolor) {
    for (int y = block.top(); y <= block.bottom(); ++y)
        for (int x = block.left(); x <= block.right(); ++x) {
            p.at(x, y, 0) = 0.9f;
            p.at(x, y, 1) = 0.1f;
            p.at(x, y, 2) = 0.2f;
        }
    for (int y = recolor.top(); y <= recolor.bottom(); ++y)
        for (int x = recolor.left(); x <= recolor.right(); ++x) {
            const float r = p.at(x, y, 0);
            p.at(x, y, 0) = 1.0f - p.at(x, y, 2);
            p.at(x, y, 2) = 1.0f - r;
        }
}

} // namespace

class TestAlignToOriginal : public QObject {
    Q_OBJECT

    Kernels m_kernels;
    Pixels m_street; // 1152 x 896, a real photo (the Qwen and Krea edit templates' input)

    Result<Values> run(const Value &image, const Value &original, const Value &mask = Value(), double maxShift = 24,
                       double maxScale = 0.03) {
        NodeContext context;
        context.node = "n";
        context.inputs = Values{{"image", image}, {"original", original}, {"mask", mask}, {"max_shift", maxShift}, {"max_scale", maxScale}};
        context.progress = [](double, const QString &, const QString &) {};
        context.cancelled = [] { return false; };
        return m_kernels.node("fugue/align-to-original")->run(context);
    }

    static QString warningCode(const Result<Values> &r) { return r.warnings().isEmpty() ? QString() : r.warnings().first().code; }

private slots:
    void initTestCase() {
        nodes::addBuiltinKernels(m_kernels);
        initVips();
        const QString path = fugueSourceDir() + QStringLiteral("/templates/qwen-image-2-1-turbo-edit/inputs/street.jpg");
        const Result<Pixels> street = nodes::pixelsFromImage(vips::VImage::new_from_file(path.toUtf8().constData()), "image");
        QVERIFY2(street.ok(), qPrintable(path));
        m_street = street.value();
    }

    void recoversKnownShiftsAndScales() {
        // The issue's worst Qwen seed and an uneven Qwen zoom, the worst Krea seed's push right (wider, not taller), a
        // large one, and two fractional shifts (where the parabola's pull to a whole pixel is largest). All as measured
        // on real outputs (affine fit, #809), but the last three.
        const struct {
            double sx, sy, dx, dy;
        } cases[] = {{0.9920, 0.9906, -5.75, -4.74}, {0.9960, 0.9925, -2.58, -4.34}, {1.0055, 0.9994, 14.95, 0.40},
                     {0.985, 0.985, -12.4, 6.6}, {1.0, 1.0, 3.3, -1.7}, {1.0, 1.0, 0.25, 0.4}};
        for (const auto &c : cases) {
            const AlignDrift found = nodes::measureDrift(drifted(m_street, c.sx, c.sy, c.dx, c.dy), m_street, nullptr, AlignLimits());
            QCOMPARE(int(found.outcome), int(Outcome::Aligned));
            const double error = frameError(found, c.sx, c.sy, c.dx, c.dy, m_street.width, m_street.height);
            QVERIFY2(error <= 0.2, qPrintable(QStringLiteral("drift %1, %2 px, %3 x %4: found %5, off by %6 px")
                                                  .arg(c.dx).arg(c.dy).arg(c.sx).arg(c.sy).arg(describe(found)).arg(error)));
            QVERIFY(found.agreeing * 10 >= found.measured * 9);
        }
    }

    void theKernelUndoesTheDrift() {
        const Pixels edit = drifted(m_street, 0.9920, 0.9906, -5.75, -4.74);
        const Result<Values> r = run(valueOf(edit), valueOf(m_street));
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QVERIFY(r.warnings().isEmpty());
        QVERIFY(std::abs(r.value().value("dx").number() + 5.75) <= 0.2);
        QVERIFY(std::abs(r.value().value("dy").number() + 4.74) <= 0.2);
        QVERIFY(std::abs(r.value().value("scale_x").number() - 0.9920) <= 0.0003);
        QVERIFY(std::abs(r.value().value("scale_y").number() - 0.9906) <= 0.0003);
        const Pixels aligned = nodes::pixelsOf(r.value().value("image"), "image").value();
        QCOMPARE(QSize(aligned.width, aligned.height), QSize(m_street.width, m_street.height));
        // Measured again, the result sits on the original.
        const AlignDrift left = nodes::measureDrift(aligned, m_street, nullptr, AlignLimits());
        QVERIFY2(frameError(left, 1.0, 1.0, 0.0, 0.0, aligned.width, aligned.height) <= 0.2, qPrintable(describe(left)));
    }

    void identicalPicturesGiveZeroAndPassThrough() {
        const Value street = valueOf(m_street);
        const Result<Values> r = run(street, street);
        QVERIFY(r.ok());
        QVERIFY(r.warnings().isEmpty());
        QCOMPARE(r.value().value("dx").number(), 0.0);
        QCOMPARE(r.value().value("dy").number(), 0.0);
        QCOMPARE(r.value().value("scale_x").number(), 1.0);
        QCOMPARE(r.value().value("scale_y").number(), 1.0);
        QVERIFY(sameImage(r.value().value("image"), street)); // untouched, not resampled
    }

    void aChangedRegionDoesNotBiasTheFit() {
        // A painted block and a recoloured area, together about a sixth of the picture, that stay put while the
        // rest drifts: left out by the fit on its own, and by the mask.
        const double sx = 0.9920, sy = 0.9906, dx = -5.75, dy = -4.74;
        Pixels edit = drifted(m_street, sx, sy, dx, dy);
        const QRect block(620, 380, 300, 220), recolor(100, 520, 260, 240);
        paintChanges(edit, block, recolor);
        const AlignDrift unmasked = nodes::measureDrift(edit, m_street, nullptr, AlignLimits());
        QCOMPARE(int(unmasked.outcome), int(Outcome::Aligned));
        QVERIFY2(frameError(unmasked, sx, sy, dx, dy, edit.width, edit.height) <= 0.2, qPrintable(describe(unmasked)));
        Pixels mask(edit.width, edit.height, 1);
        for (const QRect &r : {block, recolor})
            for (int y = r.top(); y <= r.bottom(); ++y)
                for (int x = r.left(); x <= r.right(); ++x)
                    mask.at(x, y, 0) = 1.0f;
        const AlignDrift masked = nodes::measureDrift(edit, m_street, &mask, AlignLimits());
        QCOMPARE(int(masked.outcome), int(Outcome::Aligned));
        QVERIFY(masked.measured < unmasked.measured); // the masked tiles are not measured at all
        QVERIFY2(frameError(masked, sx, sy, dx, dy, edit.width, edit.height) <= 0.2, qPrintable(describe(masked)));
        // Through the kernel with the mask: no warning.
        const Result<Values> r = run(valueOf(edit), valueOf(m_street), valueOf(mask));
        QVERIFY(r.ok());
        QVERIFY2(r.warnings().isEmpty(), qPrintable(r.warnings().value(0).message));
    }

    void beyondTheLimitsPassesThroughWithAWarning() {
        const Value original = valueOf(m_street);
        // A 40 px move: a reframing, over Max shift 24.
        const Value moved = valueOf(drifted(m_street, 1.0, 1.0, 40.0, 0.0));
        const Result<Values> shifted = run(moved, original);
        QVERIFY(shifted.ok());
        QCOMPARE(warningCode(shifted), QStringLiteral("alignment_beyond_limits"));
        QCOMPARE(shifted.warnings().first().input, QStringLiteral("max_shift"));
        QVERIFY(sameImage(shifted.value().value("image"), moved));
        QVERIFY(std::abs(shifted.value().value("dx").number() - 40.0) <= 0.2); // what was found is still reported
        // Raised to 48, the same move is undone.
        const Result<Values> allowed = run(moved, original, Value(), 48);
        QVERIFY(allowed.ok());
        QVERIFY(allowed.warnings().isEmpty());
        QVERIFY(!sameImage(allowed.value().value("image"), moved));
        // A 5% zoom down only, over Max scale 0.03.
        const Result<Values> zoomed = run(valueOf(drifted(m_street, 1.0, 1.05, 0.0, 0.0)), original);
        QCOMPARE(warningCode(zoomed), QStringLiteral("alignment_beyond_limits"));
        QCOMPARE(zoomed.warnings().first().input, QStringLiteral("max_scale"));
    }

    void tooFewAgreeingTilesPassThrough() {
        // Another picture altogether (the original upside down): no shift and zoom fits most tiles.
        Pixels other(m_street.width, m_street.height, 3);
        for (int y = 0; y < other.height; ++y)
            for (int x = 0; x < other.width; ++x)
                for (int c = 0; c < 3; ++c)
                    other.at(x, y, c) = m_street.at(x, other.height - 1 - y, c);
        const Value edit = valueOf(other);
        const Result<Values> r = run(edit, valueOf(m_street));
        QVERIFY(r.ok());
        QCOMPARE(warningCode(r), QStringLiteral("alignment_unsure"));
        QVERIFY(sameImage(r.value().value("image"), edit));
        QCOMPARE(r.value().value("dx").number(), 0.0);
        QCOMPARE(r.value().value("scale_y").number(), 1.0);
        // A flat picture has nothing to measure.
        const Result<Values> flat = run(valueOf(Pixels(256, 256, 3, 0.5f)), valueOf(Pixels(256, 256, 3, 0.5f)));
        QCOMPARE(warningCode(flat), QStringLiteral("alignment_unsure"));
    }

    void differentSizesAreRefused() {
        // The node cannot tell a stretch from a crop or a pad, so it does not guess (spec 14.4).
        const Result<Values> r = run(valueOf(Pixels(300, 200, 3, 0.5f)), valueOf(Pixels(320, 200, 3, 0.5f)));
        QVERIFY(!r.ok());
        QCOMPARE(r.errors().first().code, QStringLiteral("size_mismatch"));
        QCOMPARE(r.errors().first().input, QStringLiteral("original"));
        QCOMPARE(run(valueOf(Pixels(8, 8, 3)), valueOf(Pixels(8, 8, 3)), Value(), -1).errors().first().input, QStringLiteral("max_shift"));
    }
};

QTEST_GUILESS_MAIN(TestAlignToOriginal)
#include "test_align_to_original.moc"
