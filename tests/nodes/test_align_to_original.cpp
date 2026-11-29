// Align to Original (#809, spec 14.4): the drift measure (nodes/align_to_original.h) on a real picture moved by known
// amounts, and the registered kernel as the scheduler calls it. The moved pictures are made here with a Lanczos-3
// resampler, not the node's own bilinear warp, so the measure is checked against an independent picture.

#include <QtTest>

#include <algorithm>
#include <array>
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

// A part of a picture.
Pixels crop(const Pixels &in, int x0, int y0, int w, int h) {
    Pixels out(w, h, in.channels);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < in.channels; ++c)
                out.at(x, y, c) = in.at(x0 + x, y0 + y, c);
    return out;
}

// An RGB picture in 0..1 in another form: 8-bit gray, RGB or RGBA, 16-bit RGB, or float RGB in 0..4 (as HDR).
vips::VImage formatted(const Pixels &p, const QString &kind) {
    const vips::VImage f = vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), p.width, p.height, 3,
                                                              VIPS_FORMAT_FLOAT);
    const auto as = [](const vips::VImage &image, VipsInterpretation interpretation) {
        return image.copy(vips::VImage::option()->set("interpretation", interpretation));
    };
    const auto bytes = [](const vips::VImage &image) { return (image * 255.0).round(VIPS_OPERATION_ROUND_RINT).cast(VIPS_FORMAT_UCHAR); };
    if (kind == "gray")
        return as(bytes(f.extract_band(1)), VIPS_INTERPRETATION_B_W);
    if (kind == "rgb")
        return as(bytes(f), VIPS_INTERPRETATION_sRGB);
    if (kind == "rgba")
        return as(bytes(f).bandjoin_const(std::vector<double>{255.0}), VIPS_INTERPRETATION_sRGB);
    if (kind == "rgb16")
        return as((f * 65535.0).round(VIPS_OPERATION_ROUND_RINT).cast(VIPS_FORMAT_USHORT), VIPS_INTERPRETATION_RGB16);
    return as(f * 4.0, VIPS_INTERPRETATION_scRGB); // "hdr"
}

Value valueOf(const vips::VImage &image) { return Value(MediaHandle::fromImage(image).value()); }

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
                       double maxScale = 0.03, bool cancel = false) {
        NodeContext context;
        context.node = "n";
        context.inputs = Values{{"image", image}, {"original", original}, {"mask", mask}, {"max_shift", maxShift}, {"max_scale", maxScale}};
        context.progress = [](double, const QString &, const QString &) {};
        context.cancelled = [cancel] { return cancel; };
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
            QVERIFY(!found.retried && found.scaleXMeasured && found.scaleYMeasured);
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
        // A mask of another size is scaled to the picture, as Color Match's (spec 14.4): the same drift, one warning.
        Pixels half(edit.width / 2, edit.height / 2, 1);
        for (int y = 0; y < half.height; ++y)
            for (int x = 0; x < half.width; ++x)
                half.at(x, y, 0) = mask.at(2 * x, 2 * y, 0);
        const Result<Values> scaled = run(valueOf(edit), valueOf(m_street), valueOf(half));
        QVERIFY(scaled.ok());
        QCOMPARE(scaled.warnings().size(), qsizetype(1));
        QCOMPARE(warningCode(scaled), QStringLiteral("mask_resized"));
        QVERIFY(std::abs(scaled.value().value("dx").number() - dx) <= 0.2);
        // A mask over everything leaves nothing to measure, and says so.
        const Result<Values> all = run(valueOf(edit), valueOf(m_street), valueOf(Pixels(edit.width, edit.height, 1, 1.0f)));
        QCOMPARE(warningCode(all), QStringLiteral("alignment_unsure"));
        QVERIFY2(all.warnings().first().message.contains(QStringLiteral("covers the whole picture")), qPrintable(all.warnings().first().message));
        QVERIFY(all.warnings().first().hint.isEmpty());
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
        // Raised to 48, the same move is undone: the result sits on the original.
        const Result<Values> allowed = run(moved, original, Value(), 48);
        QVERIFY(allowed.ok());
        QVERIFY(allowed.warnings().isEmpty());
        QVERIFY(std::abs(allowed.value().value("dx").number() - 40.0) <= 0.2);
        const AlignDrift left = nodes::measureDrift(nodes::pixelsOf(allowed.value().value("image"), "image").value(), m_street, nullptr, AlignLimits());
        QVERIFY2(frameError(left, 1.0, 1.0, 0.0, 0.0, m_street.width, m_street.height) <= 0.2, qPrintable(describe(left)));
        // A 5% zoom down only, over Max scale 0.03: passed through as it is.
        const Value zoomedEdit = valueOf(drifted(m_street, 1.0, 1.05, 0.0, 0.0));
        const Result<Values> zoomed = run(zoomedEdit, original);
        QCOMPARE(warningCode(zoomed), QStringLiteral("alignment_beyond_limits"));
        QCOMPARE(zoomed.warnings().first().input, QStringLiteral("max_scale"));
        QVERIFY(sameImage(zoomed.value().value("image"), zoomedEdit));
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

    void aNarrowStripMeasuresOnlyItsLongAxis() {
        // 1280 x 200: two rows of tiles on the reduced strip, so no baseline for a zoom down; it stays 1 and the warning
        // says so, while the zoom across and the shift are found.
        const Pixels strip = crop(nodes::resample(m_street, 1280, 996, nodes::ResizeMethod::Lanczos), 0, 420, 1280, 200);
        const Value original = valueOf(strip);
        const Result<Values> r = run(valueOf(drifted(strip, 0.995, 1.0, 3.4, -1.2)), original);
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QCOMPARE(warningCode(r), QStringLiteral("alignment_scale_unmeasured"));
        QVERIFY(r.warnings().first().message.contains(QStringLiteral("down")));
        QCOMPARE(r.value().value("scale_y").number(), 1.0);
        QVERIFY(std::abs(r.value().value("scale_x").number() - 0.995) <= 0.0004);
        QVERIFY(std::abs(r.value().value("dx").number() - 3.4) <= 0.2);
        QVERIFY(std::abs(r.value().value("dy").number() + 1.2) <= 0.2);
    }

    void sixTilesAreEnoughAndFourAreNot() {
        // At this size the pictures are not reduced: 128 x 96 holds 3 x 2 tiles of 64 px at a 32 px step, 96 x 96 holds 2 x 2.
        const Pixels six = crop(m_street, 560, 380, 128, 96);
        const Result<Values> enough = run(valueOf(drifted(six, 1.0, 1.0, 1.5, -0.8)), valueOf(six));
        QVERIFY(enough.ok());
        QCOMPARE(warningCode(enough), QStringLiteral("alignment_scale_unmeasured")); // two rows: no zoom down
        QVERIFY2(std::abs(enough.value().value("dx").number() - 1.5) <= 0.2, qPrintable(QString::number(enough.value().value("dx").number())));
        QVERIFY(std::abs(enough.value().value("dy").number() + 0.8) <= 0.2);
        const Pixels four = crop(m_street, 560, 380, 96, 96);
        const Result<Values> tooFew = run(valueOf(drifted(four, 1.0, 1.0, 1.5, -0.8)), valueOf(four));
        QCOMPARE(warningCode(tooFew), QStringLiteral("alignment_unsure"));
        QVERIFY(tooFew.warnings().first().message.startsWith(QStringLiteral("Only 4 parts")));
    }

    void aWrongFirstShiftIsRetriedFromNoShift() {
        // A whole-picture peak 25, -20 px off (on the reduced picture): every tile is out of reach, so the rounds start
        // again from no shift and find the drift.
        const Pixels edit = drifted(m_street, 0.9920, 0.9906, -5.75, -4.74);
        const AlignDrift found = nodes::measureDrift(edit, m_street, nullptr, AlignLimits(), {}, std::array<double, 2>{25.0, -20.0});
        QVERIFY(found.retried);
        QCOMPARE(int(found.outcome), int(Outcome::Aligned));
        QVERIFY2(frameError(found, 0.9920, 0.9906, -5.75, -4.74, edit.width, edit.height) <= 0.2, qPrintable(describe(found)));
    }

    void keepsTheEditsForm() {
        // Gray stays gray, alpha stays, 16 bits stay 16 bits, float values above 1 are not clamped.
        const Pixels original = crop(m_street, 200, 150, 640, 480);
        const Pixels edit = drifted(original, 0.996, 0.993, -2.6, 1.7);
        for (const char *kind : {"gray", "rgb", "rgba", "rgb16", "hdr"}) {
            const vips::VImage in = formatted(edit, kind);
            const Result<Values> r = run(valueOf(in), valueOf(formatted(original, kind)));
            QVERIFY2(r.ok() && r.warnings().isEmpty(), kind);
            const vips::VImage out = r.value().value("image").media().image().value();
            QCOMPARE(out.bands(), in.bands());
            QCOMPARE(int(out.format()), int(in.format()));
            QCOMPARE(int(out.interpretation()), int(in.interpretation()));
            if (QLatin1String(kind) == QLatin1String("hdr"))
                QVERIFY(out.max() > 3.0);
            const AlignDrift left = nodes::measureDrift(nodes::pixelsOf(r.value().value("image"), "image").value(),
                                                        nodes::pixelsFromImage(formatted(original, kind), "o").value(), nullptr, AlignLimits());
            QVERIFY2(frameError(left, 1.0, 1.0, 0.0, 0.0, original.width, original.height) <= 0.25,
                     qPrintable(QLatin1String(kind) + QStringLiteral(": ") + describe(left)));
        }
    }

    void cancellingStopsTheNode() {
        const Pixels edit = drifted(m_street, 0.9920, 0.9906, -5.75, -4.74);
        const Result<Values> r = run(valueOf(edit), valueOf(m_street), Value(), 24, 0.03, true);
        QVERIFY(!r.ok());
        QCOMPARE(r.errors().first().code, QStringLiteral("cancelled"));
        const auto yes = [] { return true; };
        QCOMPARE(int(nodes::measureDrift(edit, m_street, nullptr, AlignLimits(), yes).outcome), int(Outcome::TooFewTiles));
        QVERIFY(nodes::undoDrift(edit, 1.0, 1.0, 1.0, 1.0, yes).data.empty());
        QCOMPARE(nodes::undoDrift(Pixels(0, 5, 3), 1.0, 1.0, 1.0, 1.0).width, 0); // an empty picture is guarded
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
