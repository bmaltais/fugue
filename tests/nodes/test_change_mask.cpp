// Change Mask (#621, spec 14.4): the measure (nodes/change_mask.h) on small synthetic edits, as an edit model makes
// them: an object added with a faint shadow, a drift of the whole picture's colour, fine grain; and the registered
// kernel as the scheduler calls it.

#include <QtTest>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/change_mask.h"
#include "nodes/kernels.h"
#include "nodes/mask_ops.h"
#include "nodes/pixel_io.h"

using namespace fugue;
using nodes::ChangeOptions;
using nodes::Pixels;

namespace {

constexpr int W = 256;
constexpr int H = 192;
// The added object, and its shadow to the right of it.
constexpr int OX = 80, OY = 60, OW = 40, OH = 50;
constexpr int SX = OX + OW, SW = 30;

Pixels picture() {
    Pixels p(W, H, 3);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            for (int c = 0; c < 3; ++c)
                p.at(x, y, c) = 0.4f + 0.2f * float(x) / W + 0.05f * float(c) + 0.03f * std::sin(x * 0.11f + c) * std::cos(y * 0.07f);
    return p;
}

bool inObject(int x, int y) { return x >= OX && x < OX + OW && y >= OY && y < OY + OH; }
bool inShadow(int x, int y) { return x >= SX && x < SX + SW && y >= OY + 10 && y < OY + OH; }

// The edit: a red object, its shadow (darker by about delta E 7, under the threshold of 10 and above half of it), a
// drift of the whole picture (brighter and warmer, about delta E 7), and grain.
Pixels edit(const Pixels &original, bool drift = true, bool shadow = true) {
    Pixels e = original;
    unsigned s = 12345u;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            for (int c = 0; c < 3; ++c) {
                float v = original.at(x, y, c);
                if (inObject(x, y))
                    v = c == 0 ? 0.85f : 0.15f;
                else if (shadow && inShadow(x, y))
                    v *= 0.88f;
                if (drift)
                    v += c == 0 ? 0.04f : c == 1 ? 0.03f : -0.015f;
                s = s * 1664525u + 1013904223u;
                v += 0.04f * (float((s >> 24) & 0xFF) / 255.0f - 0.5f);
                e.at(x, y, c) = std::clamp(v, 0.0f, 1.0f);
            }
    return e;
}

double share(const Pixels &mask, float above = 0.0f) {
    return double(std::count_if(mask.data.begin(), mask.data.end(), [&](float v) { return v > above; })) / double(mask.data.size());
}

Pixels maskOf(const Pixels &original, const Pixels &edited, const ChangeOptions &options = {}) {
    return nodes::changeMaskOf(nodes::measureChanges(original, edited, options), original.width, original.height, options);
}

Value valueOf(const Pixels &p) {
    initVips();
    std::vector<unsigned char> bytes(p.data.size());
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = (unsigned char)std::lround(std::clamp(p.data[i], 0.0f, 1.0f) * 255.0f);
    const vips::VImage image =
        vips::VImage::new_from_memory_copy(bytes.data(), bytes.size(), p.width, p.height, p.channels, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
    return Value(MediaHandle::fromImage(image).value());
}

} // namespace

class TestChangeMask : public QObject {
    Q_OBJECT

    Kernels m_kernels;

    Result<Values> run(const Values &extra, const Pixels &original, const Pixels &edited) {
        NodeContext context;
        context.node = "n";
        context.inputs = Values{{"original", valueOf(original)}, {"edited", valueOf(edited)}};
        for (auto it = extra.begin(); it != extra.end(); ++it)
            context.inputs.insert(it.key(), it.value());
        context.progress = [](double, const QString &, const QString &) {};
        context.cancelled = [] { return false; };
        return m_kernels.node("fugue/change-mask")->run(context);
    }

private slots:
    void initTestCase() { nodes::addBuiltinKernels(m_kernels); }

    void coversTheObjectAndItsShadowAndNothingFar() {
        const Pixels original = picture();
        const ChangeOptions options;
        const Pixels mask = maskOf(original, edit(original), options);
        QCOMPARE(QSize(mask.width, mask.height), QSize(W, H));
        int object = 0, shadow = 0, shadowCovered = 0, far = 0;
        const int reach = options.grow + 2 * options.feather + 4; // the feather's three boxes reach past its radius
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float m = mask.at(x, y, 0);
                if (inObject(x, y) && m < 1.0f)
                    ++object;
                if (inShadow(x, y) && x >= SX + 4) { // the shadow's own pixels, not the object's grown edge
                    ++shadow;
                    shadowCovered += m == 1.0f;
                }
                const bool near = x >= OX - reach && x < SX + SW + reach && y >= OY - reach && y < OY + OH + reach;
                if (!near && m != 0.0f)
                    ++far;
            }
        QCOMPARE(object, 0);
        QVERIFY2(shadowCovered * 10 >= shadow * 9, qPrintable(QStringLiteral("%1 of %2 shadow pixels").arg(shadowCovered).arg(shadow)));
        QCOMPARE(far, 0);
    }

    void theColourMatchTakesTheDriftAway() {
        // Without the match, the drift (about delta E 7) is above half the threshold everywhere, so the object's area
        // spreads over the picture; the colour match brings it under.
        const Pixels original = picture(), edited = edit(original);
        ChangeOptions off;
        off.matchColors = false;
        const nodes::ChangeMap unmatched = nodes::measureChanges(original, edited, off);
        QVERIFY(!unmatched.colorsMatched);
        QVERIFY(share(nodes::changeMaskOf(unmatched, W, H, off), 0.5f) > 0.9);
        const nodes::ChangeMap matched = nodes::measureChanges(original, edited, ChangeOptions());
        QVERIFY(matched.colorsMatched);
        QVERIFY(share(nodes::changeMaskOf(matched, W, H, ChangeOptions()), 0.5f) < 0.2);
    }

    void aFaintChangeAwayFromAnyChangeIsLeftOut() {
        // The same faint darkening, alone: under the threshold everywhere, so it starts no area (the hysteresis only
        // extends an area that has a strong part).
        const Pixels original = picture();
        Pixels edited = original;
        for (int y = 20; y < 80; ++y)
            for (int x = 150; x < 220; ++x)
                for (int c = 0; c < 3; ++c)
                    edited.at(x, y, c) *= 0.88f;
        QCOMPARE(share(maskOf(original, edited)), 0.0);
    }

    void aFlatWhiteBackgroundKeepsAnAddedObject() {
        // A product shot: the original is pure white, so outside the change it has no spread at all. Scaling the edit
        // to that spread would collapse it to one colour and erase the object.
        const Pixels white(W, H, 3, 1.0f);
        Pixels edited = white;
        unsigned s = 7u;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                for (int c = 0; c < 3; ++c) {
                    s = s * 1664525u + 1013904223u;
                    edited.at(x, y, c) = inObject(x, y) ? 0.75f : 1.0f - 0.01f * float((s >> 24) & 0xFF) / 255.0f;
                }
        const nodes::ChangeMap map = nodes::measureChanges(white, edited, ChangeOptions());
        QVERIFY(map.colorsMatched);
        const Pixels mask = nodes::changeMaskOf(map, W, H, ChangeOptions());
        QCOMPARE(mask.at(OX + OW / 2, OY + OH / 2, 0), 1.0f);
        QCOMPARE(mask.at(OX + 2, OY + 2, 0), 1.0f);
        QVERIFY(share(mask, 0.5f) < 0.15);
    }

    void aSmoothedBackgroundDoesNotFlood() {
        // The original's background has a fine pattern the blur leaves at a spread under 3; the edit drew it smooth
        // (as an edit model loses fine detail) with a little grain. The ratio of those spreads (about 80) would blow
        // the grain up to the pattern's size: the background would no longer stay under half the threshold.
        Pixels original(W, H, 3), edited(W, H, 3);
        unsigned s = 99u;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                for (int c = 0; c < 3; ++c) {
                    s = s * 1664525u + 1013904223u;
                    original.at(x, y, c) = 0.5f + 0.07f * std::sin(x * 0.6f) * std::sin(y * 0.6f);
                    edited.at(x, y, c) = inObject(x, y) ? (c == 0 ? 0.85f : 0.15f) : 0.5f + 0.004f * (float((s >> 24) & 0xFF) / 255.0f - 0.5f);
                }
        const nodes::ChangeMap map = nodes::measureChanges(original, edited, ChangeOptions());
        float background = 0.0f;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                if (x < OX - 30 || x >= OX + OW + 30 || y < OY - 30 || y >= OY + OH + 30)
                    background = std::max(background, map.distance[size_t(y) * W + x]);
        QVERIFY2(background < 5.0f, qPrintable(QString::number(background)));
        const Pixels mask = nodes::changeMaskOf(map, W, H, ChangeOptions());
        QCOMPARE(mask.at(OX + OW / 2, OY + OH / 2, 0), 1.0f);
        QVERIFY(share(mask, 0.5f) < 0.15);
    }

    void aStrongWhiteBalanceShiftIsStillMatched() {
        // A drift above the threshold everywhere: the rough map alone would cover the whole picture and leave nothing to
        // measure; the whole picture's median finds it first.
        const Pixels original = picture();
        Pixels edited = edit(original, false); // the object, its shadow and grain, no drift yet
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                edited.at(x, y, 0) = std::clamp(edited.at(x, y, 0) + 0.10f, 0.0f, 1.0f);
                edited.at(x, y, 2) = std::clamp(edited.at(x, y, 2) - 0.10f, 0.0f, 1.0f);
            }
        const nodes::ChangeMap map = nodes::measureChanges(original, edited, ChangeOptions());
        QVERIFY(*std::min_element(map.distance.begin(), map.distance.end()) >= 0.0f);
        QVERIFY(map.colorsMatched);
        const Pixels mask = nodes::changeMaskOf(map, W, H, ChangeOptions());
        QCOMPARE(mask.at(OX + OW / 2, OY + OH / 2, 0), 1.0f);
        QVERIFY(share(mask, 0.5f) < 0.2);
    }

    void transparentAndNonFinitePixelsAreSafe() {
        // Left of x = 60 the original is transparent and the edit there is anything: unchanged. A NaN and an infinity
        // in the edit come out as finite distances.
        Pixels original(W, H, 4);
        const Pixels base = picture();
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                for (int c = 0; c < 3; ++c)
                    original.at(x, y, c) = base.at(x, y, c);
                original.at(x, y, 3) = x < 60 ? 0.0f : 1.0f;
            }
        Pixels edited = base;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < 60; ++x)
                edited.at(x, y, 1) = 0.0f;
        edited.at(200, 150, 0) = std::numeric_limits<float>::quiet_NaN();
        edited.at(201, 150, 1) = std::numeric_limits<float>::infinity();
        ChangeOptions options;
        options.grow = 0;
        options.feather = 0;
        const nodes::ChangeMap map = nodes::measureChanges(original, edited, options);
        QVERIFY(std::all_of(map.distance.begin(), map.distance.end(), [](float v) { return std::isfinite(v); }));
        QCOMPARE(share(nodes::changeMaskOf(map, W, H, options)), 0.0);
    }

    void aMismatchedMapOrACancelGivesNoMask() {
        nodes::ChangeMap map;
        map.width = 10;
        map.height = 10;
        map.changed.assign(99, 1);
        QVERIFY(nodes::changeMaskOf(map, 10, 10, ChangeOptions()).data.empty());
        map.changed.assign(100, 1);
        QCOMPARE(nodes::changeMaskOf(map, 10, 10, ChangeOptions()).data.size(), size_t(100));
        QVERIFY(nodes::changeMaskOf(map, 10, 10, ChangeOptions(), [] { return true; }).data.empty());
    }

    void specksAreDroppedAndHolesFilled() {
        const Pixels original = picture();
        Pixels edited = original;
        const auto paint = [&](int x0, int y0, int w, int h, float v) {
            for (int y = y0; y < y0 + h; ++y)
                for (int x = x0; x < x0 + w; ++x)
                    for (int c = 0; c < 3; ++c)
                        edited.at(x, y, c) = v;
        };
        paint(20, 20, 6, 6, 0.95f);     // a speck of 36 px: under Smallest change
        paint(120, 40, 60, 60, 0.05f);  // a dark square
        paint(145, 65, 10, 10, 0.0f);   // with a hole of the original's own pixels in it
        for (int y = 65; y < 75; ++y)
            for (int x = 145; x < 155; ++x)
                for (int c = 0; c < 3; ++c)
                    edited.at(x, y, c) = original.at(x, y, c);
        ChangeOptions options;
        options.close = 0;
        options.grow = 0;
        options.feather = 0;
        options.blur = 0;
        options.matchColors = false;
        options.minArea = 200;
        const Pixels mask = maskOf(original, edited, options);
        QCOMPARE(mask.at(22, 22, 0), 0.0f); // the speck is gone
        QCOMPARE(mask.at(150, 70, 0), 1.0f); // the hole is filled
        QCOMPARE(mask.at(125, 45, 0), 1.0f);
        options.minArea = 50; // now the hole (100 px) is kept, the speck (36 px) still dropped
        const Pixels smaller = maskOf(original, edited, options);
        QCOMPARE(smaller.at(150, 70, 0), 0.0f);
        QCOMPARE(smaller.at(22, 22, 0), 0.0f);
    }

    void theMarginIsRound() {
        // One changed pixel grown by 10: the diagonal reaches as far as the axes (a diamond would stop at 5, 5).
        nodes::ChangeMap map;
        map.width = 41;
        map.height = 41;
        map.changed.assign(41 * 41, 0);
        map.changed[20 * 41 + 20] = 1;
        ChangeOptions options;
        options.grow = 10;
        options.feather = 0;
        const Pixels mask = nodes::changeMaskOf(map, 41, 41, options);
        QCOMPARE(mask.at(30, 20, 0), 1.0f);
        QCOMPARE(mask.at(27, 27, 0), 1.0f); // 9.9 px away
        QCOMPARE(mask.at(28, 28, 0), 0.0f); // 11.3 px away
        QCOMPARE(mask.at(31, 20, 0), 0.0f);
    }

    void squaredDistancesAreExact() {
        std::vector<uint8_t> set(7 * 5, 0);
        set[1 * 7 + 1] = 1;
        set[3 * 7 + 6] = 1;
        const std::vector<float> d = nodes::squaredDistanceTo(set, 7, 5);
        for (int y = 0; y < 5; ++y)
            for (int x = 0; x < 7; ++x)
                QCOMPARE(d[size_t(y) * 7 + x], float(std::min((x - 1) * (x - 1) + (y - 1) * (y - 1), (x - 6) * (x - 6) + (y - 3) * (y - 3))));
        QCOMPARE(nodes::squaredDistanceTo(std::vector<uint8_t>(6, 0), 3, 2).front(), 1e20f);
    }

    void aSmallerEditIsComparedAtItsSize() {
        // The edit at half size (as a 1 MP edit of a larger photo): found at the original's size, nothing far.
        const Pixels original = picture();
        const Pixels half = nodes::resample(edit(original), W / 2, H / 2, nodes::ResizeMethod::Area);
        const nodes::ChangeMap map = nodes::measureChanges(original, half, ChangeOptions());
        QCOMPARE(QSize(map.width, map.height), QSize(W / 2, H / 2));
        const Pixels mask = nodes::changeMaskOf(map, W, H, ChangeOptions());
        QCOMPARE(mask.at(OX + OW / 2, OY + OH / 2, 0), 1.0f);
        QCOMPARE(mask.at(10, H - 10, 0), 0.0f);
        QCOMPARE(mask.at(W - 10, 10, 0), 0.0f);
    }

    void theKernelKeepsTheOriginalWhereTheMaskIsZero() {
        const Pixels original = picture(), edited = edit(original);
        const Result<Values> r = run({}, original, edited);
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QVERIFY(r.warnings().isEmpty());
        const Pixels mask = nodes::maskOf(r.value().value("mask"), "mask").value();
        const Pixels preview = nodes::pixelsOf(r.value().value("preview"), "preview").value();
        QCOMPARE(QSize(mask.width, mask.height), QSize(W, H));
        QCOMPARE(QSize(preview.width, preview.height), QSize(W, H));
        const Pixels read = nodes::pixelsOf(valueOf(original), "o").value(); // the original as its 8-bit file reads
        const Pixels composite = nodes::compositeMasked(read, nodes::pixelsOf(valueOf(edited), "e").value(), &mask, 0, 0);
        int zero = 0;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                if (mask.at(x, y, 0) != 0.0f)
                    continue;
                ++zero;
                for (int c = 0; c < 3; ++c)
                    QCOMPARE(composite.at(x, y, c), read.at(x, y, c));
            }
        QVERIFY(zero > W * H / 2);
    }

    void aDifferentShapeIsWarnedAboutAndBadValuesRefused() {
        const Pixels original = picture();
        const Pixels wide = nodes::resample(edit(original), W, H * 9 / 10, nodes::ResizeMethod::Bilinear);
        const Result<Values> r = run({}, original, wide);
        QVERIFY(r.ok());
        QCOMPARE(r.warnings().value(0).code, QStringLiteral("framing_mismatch"));
        const Result<Values> bad = run({{"threshold", 0.0}}, original, original);
        QVERIFY(!bad.ok());
        QCOMPARE(bad.errors().value(0).code, QStringLiteral("value_out_of_range"));
        QCOMPARE(bad.errors().value(0).input, QStringLiteral("threshold"));
        QCOMPARE(run({{"grow", -1}}, original, original).errors().value(0).input, QStringLiteral("grow"));
    }

    void cancellingStopsTheMeasure() {
        const Pixels original = picture();
        const nodes::ChangeMap map = nodes::measureChanges(original, edit(original), ChangeOptions(), [] { return true; });
        QVERIFY(map.changed.empty());
        QVERIFY(nodes::changeMaskOf(map, W, H, ChangeOptions()).data.empty());
    }
};

QTEST_MAIN(TestChangeMask)
#include "test_change_mask.moc"
