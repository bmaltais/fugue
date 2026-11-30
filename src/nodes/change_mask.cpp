#include "nodes/change_mask.h"

// Ticket #621: Change Mask (spec 14.4). Written from the issue and the group it replaces the inside of
// (fugue/keep-unchanged: blur, colour match outside a rough change map, threshold, open, close, grow, feather). What a
// node adds over that group: CIELAB delta E instead of a summed RGB difference, round morphology (a distance
// transform, not Grow Mask's diamond passes), areas dropped and holes filled by their size, a hysteresis threshold
// that keeps a faint shadow attached to a changed object, and the compare at the smaller picture's size.

#include <QString>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <tuple>
#include <utility>

#include "nodes/color_match.h"
#include "nodes/kernels.h"
#include "nodes/mask_ops.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

constexpr float kFar = 1e20f;          // squared distance where nothing is set
constexpr double kLow = 0.5;           // the hysteresis: an area spreads into pixels above threshold x kLow
constexpr double kMinMeasured = 0.05;  // the colour match needs at least this share of the picture outside the changes
constexpr float kZero = 1e-4f;         // a mask value under this is 0
constexpr double kFramingTolerance = 0.03;
constexpr double kSpreadFloor = 3.0;   // delta E: a spread under this is not scaled to, nor from
constexpr double kMinScale = 0.5, kMaxScale = 2.0;
constexpr float kOpaque = 0.5f / 255.0f; // alpha above this is a pixel to compare

using Planes = std::array<std::vector<float>, 3>;

// One axis of the distance transform: d[q] = min over p of (q - p)^2 + f[p], over the p where f is finite (the lower
// envelope of parabolas). Points with f = kFar take no part; none finite leaves kFar.
void envelope(const float *f, int n, size_t stride, float *d, std::vector<int> &v, std::vector<double> &z) {
    int k = -1;
    for (int q = 0; q < n; ++q) {
        const double fq = f[size_t(q) * stride];
        if (fq >= kFar)
            continue;
        double s = -std::numeric_limits<double>::infinity();
        while (k >= 0) {
            const int p = v[size_t(k)];
            s = ((fq + double(q) * q) - (double(f[size_t(p) * stride]) + double(p) * p)) / (2.0 * (q - p));
            if (s > z[size_t(k)])
                break;
            --k;
        }
        if (k < 0)
            s = -std::numeric_limits<double>::infinity();
        ++k;
        v[size_t(k)] = q;
        z[size_t(k)] = s;
    }
    if (k < 0) {
        for (int q = 0; q < n; ++q)
            d[size_t(q) * stride] = kFar;
        return;
    }
    int j = 0;
    std::vector<float> out(static_cast<size_t>(n));
    for (int q = 0; q < n; ++q) {
        while (j < k && z[size_t(j) + 1] <= q)
            ++j;
        const int p = v[size_t(j)];
        out[size_t(q)] = float(double(q - p) * (q - p) + f[size_t(p) * stride]);
    }
    for (int q = 0; q < n; ++q)
        d[size_t(q) * stride] = out[size_t(q)];
}

// 1 where the squared distance to `set` is at most radius^2: a round grow.
std::vector<uint8_t> grown(const std::vector<uint8_t> &set, int width, int height, int radius) {
    if (radius <= 0)
        return set;
    const std::vector<float> d = squaredDistanceTo(set, width, height);
    const float limit = float(radius) * float(radius);
    std::vector<uint8_t> out(set.size());
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = d[i] <= limit ? 1 : 0;
    return out;
}

// A round shrink: the set less what lies within `radius` of a pixel outside it. Beyond the picture's edge counts as
// set, so an area touching the edge is not eaten from there (as Grow Mask ignores neighbours outside the picture).
std::vector<uint8_t> shrunk(const std::vector<uint8_t> &set, int width, int height, int radius) {
    if (radius <= 0)
        return set;
    std::vector<uint8_t> outside(set.size());
    for (size_t i = 0; i < set.size(); ++i)
        outside[i] = set[i] ? 0 : 1;
    const std::vector<uint8_t> reach = grown(outside, width, height, radius);
    std::vector<uint8_t> out(set.size());
    for (size_t i = 0; i < set.size(); ++i)
        out[i] = set[i] && !reach[i] ? 1 : 0;
    return out;
}

// The connected areas of the pixels where `in(i)` holds: a label per pixel (-1 outside them) and their count.
template <typename In>
int labelled(int width, int height, bool eight, In in, std::vector<int> &label) {
    const size_t total = size_t(width) * size_t(height);
    label.assign(total, -1);
    std::vector<size_t> stack;
    int count = 0;
    for (size_t start = 0; start < total; ++start) {
        if (label[start] >= 0 || !in(start))
            continue;
        label[start] = count;
        stack.push_back(start);
        while (!stack.empty()) {
            const size_t i = stack.back();
            stack.pop_back();
            const int x = int(i % size_t(width)), y = int(i / size_t(width));
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    if ((dx == 0 && dy == 0) || (!eight && dx != 0 && dy != 0))
                        continue;
                    const int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= width || ny >= height)
                        continue;
                    const size_t n = size_t(ny) * size_t(width) + size_t(nx);
                    if (label[n] >= 0 || !in(n))
                        continue;
                    label[n] = count;
                    stack.push_back(n);
                }
        }
        ++count;
    }
    return count;
}

// The three colour channels of `p` as planes, blurred by `radius` (Feather Mask's blur), then in CIELAB.
Planes labOf(const Pixels &p, int radius) {
    const size_t n = size_t(p.width) * p.height;
    Planes rgb;
    for (int c = 0; c < 3; ++c) {
        Pixels plane(p.width, p.height, 1);
        for (size_t i = 0; i < n; ++i)
            plane.data[i] = p.data[i * p.channels + size_t(c)];
        rgb[size_t(c)] = featherMask(plane, radius, FeatherDirection::Centered).data;
    }
    Planes lab;
    for (auto &plane : lab)
        plane.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const std::array<double, 3> v = cielabOf(rgb[0][i], rgb[1][i], rgb[2][i]);
        for (size_t c = 0; c < 3; ++c)
            lab[c][i] = float(v[c]);
    }
    return lab;
}

std::vector<float> deltaE(const Planes &a, const Planes &b) {
    std::vector<float> d(a[0].size());
    for (size_t i = 0; i < d.size(); ++i)
        d[i] = std::sqrt((a[0][i] - b[0][i]) * (a[0][i] - b[0][i]) + (a[1][i] - b[1][i]) * (a[1][i] - b[1][i]) +
                         (a[2][i] - b[2][i]) * (a[2][i] - b[2][i]));
    return d;
}

struct Spread {
    std::array<double, 3> mean{};
    double l = 0.0;      // the spread of L
    double chroma = 0.0; // sqrt(var a + var b)
};

Spread spreadOf(const Planes &lab, const std::vector<uint8_t> &use) {
    std::array<double, 3> sum{}, square{};
    double count = 0.0;
    for (size_t i = 0; i < use.size(); ++i) {
        if (!use[i])
            continue;
        count += 1.0;
        for (size_t c = 0; c < 3; ++c) {
            sum[c] += lab[c][i];
            square[c] += double(lab[c][i]) * lab[c][i];
        }
    }
    Spread s;
    std::array<double, 3> variance{};
    for (size_t c = 0; c < 3; ++c) {
        s.mean[c] = sum[c] / count;
        variance[c] = std::max(0.0, square[c] / count - s.mean[c] * s.mean[c]);
    }
    s.l = std::sqrt(variance[0]);
    s.chroma = std::sqrt(variance[1] + variance[2]);
    return s;
}

// A channel value held to 0..1, a non-finite one as 0 (an infinity to its end).
float sane(float v) {
    if (std::isnan(v))
        return 0.0f;
    return std::clamp(v, 0.0f, 1.0f);
}

// `in` at width x height: box-averaged when it shrinks, bilinear when it grows.
Pixels at(Pixels p, int width, int height) {
    if (p.width == width && p.height == height)
        return p;
    const bool shrinks = double(width) * height < double(p.width) * p.height;
    return resample(p, width, height, shrinks ? ResizeMethod::Area : ResizeMethod::Bilinear);
}

// `in`'s colour channels at width x height, made sane.
Pixels colorAt(const Pixels &in, int width, int height) {
    Pixels rgb(in.width, in.height, 3);
    const size_t n = size_t(in.width) * in.height;
    for (size_t i = 0; i < n; ++i)
        for (size_t c = 0; c < 3; ++c)
            rgb.data[i * 3 + c] = sane(in.data[i * in.channels + c]);
    return at(std::move(rgb), width, height);
}

// 1 where `in` is opaque enough to compare, at width x height; all 1 without an alpha channel.
std::vector<uint8_t> opaqueAt(const Pixels &in, int width, int height) {
    const size_t n = size_t(width) * height;
    if (in.channels < 4)
        return std::vector<uint8_t>(n, 1);
    Pixels alpha(in.width, in.height, 1);
    for (size_t i = 0; i < alpha.data.size(); ++i)
        alpha.data[i] = sane(in.data[i * in.channels + 3]);
    alpha = at(std::move(alpha), width, height);
    std::vector<uint8_t> out(n);
    for (size_t i = 0; i < n; ++i)
        out[i] = alpha.data[i] > kOpaque ? 1 : 0;
    return out;
}

// The median of b - a over the pixels `use` marks, per channel (0 when none).
std::array<double, 3> medianShift(const Planes &a, const Planes &b, const std::vector<uint8_t> &use) {
    std::array<double, 3> out{};
    std::vector<float> d;
    d.reserve(use.size());
    for (size_t c = 0; c < 3; ++c) {
        d.clear();
        for (size_t i = 0; i < use.size(); ++i)
            if (use[i])
                d.push_back(b[c][i] - a[c][i]);
        if (d.empty())
            continue;
        const auto mid = d.begin() + std::ptrdiff_t(d.size() / 2);
        std::nth_element(d.begin(), mid, d.end());
        out[c] = *mid;
    }
    return out;
}

// The scale that takes a spread `from` to `to`: held to kMinScale..kMaxScale, and 1 when either is under the floor.
double scaleOf(double to, double from) {
    if (to < kSpreadFloor || from < kSpreadFloor)
        return 1.0;
    return std::clamp(to / from, kMinScale, kMaxScale);
}

} // namespace

std::vector<float> squaredDistanceTo(const std::vector<uint8_t> &set, int width, int height) {
    std::vector<float> d(size_t(width) * height);
    for (size_t i = 0; i < d.size(); ++i)
        d[i] = set[i] ? 0.0f : kFar;
    const int longest = std::max(width, height);
    std::vector<int> v(static_cast<size_t>(longest));
    std::vector<double> z(size_t(longest) + 1);
    for (int x = 0; x < width; ++x)
        envelope(d.data() + x, height, size_t(width), d.data() + x, v, z);
    for (int y = 0; y < height; ++y)
        envelope(d.data() + size_t(y) * width, width, 1, d.data() + size_t(y) * width, v, z);
    return d;
}

ChangeMap measureChanges(const Pixels &original, const Pixels &edited, const ChangeOptions &options,
                         const std::function<bool()> &cancelled) {
    const auto stop = [&] { return cancelled && cancelled(); };
    ChangeMap map;
    if (original.width == 0 || original.height == 0 || edited.width == 0 || edited.height == 0)
        return map;
    // The smaller picture's size, the original's shape: an edit made at 1 MP of a 12 MP photo is compared at 1 MP.
    const bool editSmaller = double(edited.width) * edited.height < double(original.width) * original.height;
    map.width = editSmaller ? edited.width : original.width;
    map.height = editSmaller ? edited.height : original.height;
    map.scale = 0.5 * (double(map.width) / original.width + double(map.height) / original.height);
    const double s = map.scale;
    const int blur = int(std::lround(options.blur * s));
    const int close = int(std::lround(options.close * s));
    const double minArea = std::max(1.0, options.minArea * s * s);
    const int w = map.width, h = map.height;
    const size_t n = size_t(w) * h;

    const Planes a = labOf(colorAt(original, w, h), blur);
    if (stop())
        return ChangeMap();
    Planes b = labOf(colorAt(edited, w, h), blur);
    if (stop())
        return ChangeMap();
    // Transparent in either picture: nothing to compare there.
    std::vector<uint8_t> opaque = opaqueAt(original, w, h);
    const std::vector<uint8_t> editOpaque = opaqueAt(edited, w, h);
    size_t opaqueCount = 0;
    for (size_t i = 0; i < n; ++i)
        opaqueCount += (opaque[i] = opaque[i] && editOpaque[i] ? 1 : 0);
    const auto distanceOf = [&](const Planes &edit) {
        std::vector<float> d = deltaE(a, edit);
        for (size_t i = 0; i < n; ++i)
            if (!opaque[i])
                d[i] = 0.0f;
        return d;
    };

    if (options.matchColors && opaqueCount > 0) {
        // a. The whole picture's median drift, so a strong one does not hide every pixel from the statistics.
        const std::array<double, 3> shift = medianShift(a, b, opaque);
        for (size_t c = 0; c < 3; ++c)
            for (float &v : b[c])
                v = float(v - shift[c]);
        // b. The rough changes, grown so their soft edges and shadows stay out of the statistics too.
        const std::vector<float> first = distanceOf(b);
        std::vector<uint8_t> rough(n);
        for (size_t i = 0; i < n; ++i)
            rough[i] = first[i] >= options.threshold ? 1 : 0;
        rough = grown(rough, w, h, 2 * close + blur + 2);
        std::vector<uint8_t> outside(n);
        size_t count = 0;
        for (size_t i = 0; i < n; ++i)
            count += (outside[i] = !rough[i] && opaque[i] ? 1 : 0);
        if (double(count) >= kMinMeasured * double(opaqueCount)) {
            const Spread from = spreadOf(b, outside), to = spreadOf(a, outside);
            const double lScale = scaleOf(to.l, from.l), abScale = scaleOf(to.chroma, from.chroma);
            for (size_t i = 0; i < n; ++i) {
                b[0][i] = float((b[0][i] - from.mean[0]) * lScale + to.mean[0]);
                b[1][i] = float((b[1][i] - from.mean[1]) * abScale + to.mean[1]);
                b[2][i] = float((b[2][i] - from.mean[2]) * abScale + to.mean[2]);
            }
            map.colorsMatched = true;
        }
        if (stop())
            return ChangeMap();
    }
    map.distance = distanceOf(b);

    // Hysteresis: an area of pixels above threshold x kLow is kept when at least minArea of its pixels are above the
    // threshold.
    const float high = float(options.threshold), low = float(options.threshold * kLow);
    std::vector<int> label;
    const int areas = labelled(w, h, true, [&](size_t i) { return map.distance[i] >= low; }, label);
    std::vector<double> strong(static_cast<size_t>(areas), 0.0);
    for (size_t i = 0; i < n; ++i)
        if (label[i] >= 0 && map.distance[i] >= high)
            strong[size_t(label[i])] += 1.0;
    map.changed.assign(n, 0);
    for (size_t i = 0; i < n; ++i)
        map.changed[i] = label[i] >= 0 && strong[size_t(label[i])] >= minArea && strong[size_t(label[i])] > 0 ? 1 : 0;
    if (stop())
        return ChangeMap();

    // A round close, then the small enclosed holes filled.
    if (close > 0)
        map.changed = shrunk(grown(map.changed, w, h, close), w, h, close);
    const int holes = labelled(w, h, false, [&](size_t i) { return map.changed[i] == 0; }, label);
    std::vector<double> holeArea(static_cast<size_t>(holes), 0.0);
    std::vector<uint8_t> open(static_cast<size_t>(holes), 0); // touches the picture's edge
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int l = label[size_t(y) * w + x];
            if (l < 0)
                continue;
            holeArea[size_t(l)] += 1.0;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
                open[size_t(l)] = 1;
        }
    for (size_t i = 0; i < n; ++i)
        if (label[i] >= 0 && !open[size_t(label[i])] && holeArea[size_t(label[i])] < minArea)
            map.changed[i] = 1;
    if (stop())
        return ChangeMap();
    return map;
}

Pixels changeMaskOf(const ChangeMap &map, int width, int height, const ChangeOptions &options,
                    const std::function<bool()> &cancelled) {
    const auto stop = [&] { return cancelled && cancelled(); };
    if (map.changed.empty() || width <= 0 || height <= 0 || map.width <= 0 || map.height <= 0 ||
        map.changed.size() != size_t(map.width) * size_t(map.height))
        return Pixels();
    Pixels hard(map.width, map.height, 1);
    for (size_t i = 0; i < map.changed.size(); ++i)
        hard.data[i] = map.changed[i] ? 1.0f : 0.0f;
    std::vector<uint8_t> set(size_t(width) * height);
    if (map.width == width && map.height == height) {
        set = map.changed;
    } else {
        const Pixels stretched = resample(hard, width, height, ResizeMethod::Bilinear);
        for (size_t i = 0; i < set.size(); ++i)
            set[i] = stretched.data[i] >= 0.5f ? 1 : 0;
    }
    if (stop())
        return Pixels();
    set = grown(set, width, height, options.grow);
    if (stop())
        return Pixels();
    Pixels mask(width, height, 1);
    for (size_t i = 0; i < set.size(); ++i)
        mask.data[i] = set[i] ? 1.0f : 0.0f;
    mask = featherMask(mask, options.feather, FeatherDirection::Outward);
    if (stop())
        return Pixels();
    for (float &v : mask.data)
        v = v < kZero ? 0.0f : std::min(v, 1.0f);
    return mask;
}

namespace {

Error warning(Error error) {
    error.severity = Error::Severity::Warning;
    return error;
}

class ChangeMaskKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<Pixels> original = pixelsOf(context.input("original"), "original");
        if (!original.ok())
            return Result<Values>(original.errors());
        const Result<Pixels> edited = pixelsOf(context.input("edited"), "edited");
        if (!edited.ok())
            return Result<Values>(edited.errors());

        ChangeOptions options;
        for (const auto &[name, target, high] : {std::tuple{"blur", &options.blur, 64}, std::tuple{"min_area", &options.minArea, 1000000},
                                                 std::tuple{"close", &options.close, 256}, std::tuple{"grow", &options.grow, 256},
                                                 std::tuple{"feather", &options.feather, 512}}) {
            const Value &value = context.input(name);
            if (value.isEmpty())
                continue;
            const int v = toInt(value);
            if (v < 0 || v > high)
                return makeInputError(QStringLiteral("value_out_of_range"), QString::fromLatin1(name),
                                      QStringLiteral("%1 is outside 0 to %2.").arg(v).arg(high));
            *target = v;
        }
        if (const Value &value = context.input("threshold"); !value.isEmpty()) {
            const double v = value.number();
            if (!(v >= 0.1 && v <= 100.0))
                return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("threshold"),
                                      QStringLiteral("A threshold of %1 is outside 0.1 to 100.").arg(v));
            options.threshold = v;
        }
        if (const Value &value = context.input("match_colors"); !value.isEmpty())
            options.matchColors = value.json().toBool(true);

        Errors warnings;
        const double aspect = (double(edited->width) / edited->height) / (double(original->width) / original->height);
        if (std::abs(aspect - 1.0) > kFramingTolerance)
            warnings << warning(makeInputError(
                QStringLiteral("framing_mismatch"), QStringLiteral("edited"),
                QStringLiteral("The edit is %1 x %2 and the original %3 x %4: their shapes differ by %5%, so the edit is stretched to the "
                               "original and may not line up (a crop or a pad shows as a change everywhere).")
                    .arg(edited->width).arg(edited->height).arg(original->width).arg(original->height)
                    .arg(std::abs(aspect - 1.0) * 100.0, 0, 'f', 1),
                QStringLiteral("Give it the edit of this very picture, resized but not cropped.")));

        const auto cancelled = [&] { return context.cancelled && context.cancelled(); };
        const auto cancelledError = [] { return makeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled.")); };
        const ChangeMap map = measureChanges(original.value(), edited.value(), options, context.cancelled);
        if (cancelled())
            return cancelledError();
        if (options.matchColors && !map.colorsMatched)
            warnings << warning(makeInputError(
                QStringLiteral("color_match_unsure"), QStringLiteral("match_colors"),
                QStringLiteral("Most of the picture changed, so the edit's colour drift could only be estimated from the whole picture; "
                               "the mask may take in areas whose colour only drifted."),
                QStringLiteral("If the whole picture was meant to change, the mask is right as it is; otherwise raise Threshold.")));
        const Pixels mask = changeMaskOf(map, original->width, original->height, options, context.cancelled);
        if (cancelled())
            return cancelledError();

        Values out;
        const Result<Values> maskOut = namedOutput(mask, "mask");
        if (!maskOut.ok())
            return maskOut;
        out.insert(QStringLiteral("mask"), maskOut.value().value("mask"));
        // The edit, at the original's size, with what is kept of it tinted: what Composite Masked will take from it.
        Pixels fitted = edited.value();
        if (fitted.width != original->width || fitted.height != original->height)
            fitted = resample(fitted, original->width, original->height, ResizeMethod::Bilinear);
        if (cancelled())
            return cancelledError();
        const Result<Values> preview = imageOutput(overlayMask(fitted, mask, {1.0f, 0.231f, 0.188f}, 0.45f));
        if (!preview.ok())
            return preview;
        out.insert(QStringLiteral("preview"), preview.value().value("image"));
        return Result<Values>(out, warnings);
    }
};

} // namespace

void addChangeMaskKernels(Kernels &kernels) { kernels.add("fugue/change-mask", std::make_shared<ChangeMaskKernel>()); }

} // namespace fugue::nodes
