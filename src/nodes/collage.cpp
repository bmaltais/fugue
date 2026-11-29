// Collage (#789, spec 14.2): justified rows by linear partition into an output of a fixed ratio.

#include "nodes/collage.h"

#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numeric>

#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/resample.h"

namespace fugue::nodes {

namespace {

constexpr int kMaxImages = 64;
constexpr int kMaxSide = 16384;
constexpr int kExhaustiveLimit = 7;  // best fit tries every order up to this many pictures
constexpr int kHillClimbBudget = 600; // and this many swaps beyond it
constexpr double kEpsilon = 1e-9;

// One way to break an ordered list of pictures into rows of a block `w` x `h` (floating point, gap included).
struct Plan {
    bool valid = false;
    double area = 0.0;   // what the pictures cover
    double rowWidth = 0; // the fitted width of every row
    std::vector<int> counts; // pictures per row
};

// `ratios` in `order`, broken into `rows` rows by the linear partition of equal row aspect sums, fitted into
// width x height with `gap` between pictures and rows.
Plan planFor(const std::vector<double> &ratios, int rows, double width, double height, double gap) {
    const int n = int(ratios.size());
    std::vector<double> prefix(n + 1, 0.0);
    for (int i = 0; i < n; ++i)
        prefix[i + 1] = prefix[i] + ratios[i];
    const double ideal = prefix[n] / rows;
    const double inf = std::numeric_limits<double>::infinity();
    std::vector<std::vector<double>> cost(rows + 1, std::vector<double>(n + 1, inf));
    std::vector<std::vector<int>> cut(rows + 1, std::vector<int>(n + 1, 0));
    cost[0][0] = 0.0;
    for (int r = 1; r <= rows; ++r)
        for (int j = r; j <= n - (rows - r); ++j)
            for (int i = r - 1; i < j; ++i) {
                if (cost[r - 1][i] == inf)
                    continue;
                const double d = prefix[j] - prefix[i] - ideal;
                const double c = cost[r - 1][i] + d * d;
                if (c < cost[r][j]) {
                    cost[r][j] = c;
                    cut[r][j] = i;
                }
            }
    Plan plan;
    std::vector<int> ends(rows);
    for (int r = rows, j = n; r >= 1; --r) {
        ends[r - 1] = j;
        j = cut[r][j];
    }
    double sumInverse = 0.0, sumSpacing = 0.0;
    int start = 0;
    for (int r = 0; r < rows; ++r) {
        const double s = prefix[ends[r]] - prefix[start];
        const int k = ends[r] - start;
        plan.counts.push_back(k);
        sumInverse += 1.0 / s;
        sumSpacing += (k - 1) / s;
        start = ends[r];
    }
    // The block's height is linear in the row width: T = w * sumInverse - gap * sumSpacing + gap * (rows - 1).
    double w = width;
    if (w * sumInverse - gap * sumSpacing + gap * (rows - 1) > height)
        w = (height - gap * (rows - 1) + gap * sumSpacing) / sumInverse;
    start = 0;
    double area = 0.0;
    for (int r = 0; r < rows; ++r) {
        const double s = prefix[ends[r]] - prefix[start];
        const double h = (w - gap * (plan.counts[r] - 1)) / s;
        // Every picture needs a whole pixel each way, so the rounded rects tile without overlap or sliver.
        double thinnest = ratios[start];
        for (int i = start; i < ends[r]; ++i)
            thinnest = std::min(thinnest, ratios[i]);
        if (h < 1.0 || thinnest * h < 1.0)
            return plan; // not valid
        area += s * h * h;
        start = ends[r];
    }
    plan.valid = true;
    plan.area = area;
    plan.rowWidth = w;
    return plan;
}

// The best plan over the row counts lo..hi (all of them when hi < 0).
Plan bestPlan(const std::vector<double> &ratios, double width, double height, double gap, int lo, int hi) {
    const int n = int(ratios.size());
    if (hi < 0) {
        lo = 1;
        hi = n;
    }
    lo = std::max(1, lo);
    hi = std::min(n, hi);
    Plan best;
    for (int rows = lo; rows <= hi; ++rows) {
        Plan p = planFor(ratios, rows, width, height, gap);
        if (p.valid && (!best.valid || p.area > best.area + kEpsilon * std::max(1.0, best.area))) {
            best = std::move(p);
        }
    }
    return best;
}

// An ordering scored by its best plan, rows or columns.
struct Scored {
    std::vector<int> order;
    Plan rows, columns;
    double area() const { return std::max(rows.valid ? rows.area : 0.0, columns.valid ? columns.area : 0.0); }
};

std::vector<double> ratiosIn(const std::vector<double> &ratios, const std::vector<int> &order, bool invert) {
    std::vector<double> out;
    out.reserve(order.size());
    for (int i : order)
        out.push_back(invert ? 1.0 / ratios[i] : ratios[i]);
    return out;
}

// `hintRows` / `hintColumns` are row counts of an earlier plan: the search stays within one of them (-1 = all).
Scored score(const std::vector<double> &ratios, const std::vector<int> &order, double width, double height, double gap,
             int hintRows = -1, int hintColumns = -1) {
    Scored s;
    s.order = order;
    s.rows = bestPlan(ratiosIn(ratios, order, false), width, height, gap, hintRows - 1, hintRows < 0 ? -1 : hintRows + 1);
    s.columns = bestPlan(ratiosIn(ratios, order, true), height, width, gap, hintColumns - 1, hintColumns < 0 ? -1 : hintColumns + 1);
    return s;
}

// The pictures of `order` in justified rows of `plan` inside a block of width x height at (left, top); rects in
// the row frame (the caller transposes for columns).
std::vector<QRect> placeRows(const std::vector<double> &ratios, const std::vector<int> &order, const Plan &plan, double width,
                             double height, double gap, double left, double top, CollageAlign align) {
    std::vector<QRect> rects;
    // Height of each row.
    std::vector<double> heights;
    int at = 0;
    double total = gap * (plan.counts.size() - 1);
    for (int k : plan.counts) {
        double s = 0.0;
        for (int i = 0; i < k; ++i)
            s += ratios[order[at + i]];
        heights.push_back((plan.rowWidth - gap * (k - 1)) / s);
        total += heights.back();
        at += k;
    }
    const double free = std::max(0.0, height - total);
    double y = top + (align == CollageAlign::Center ? free / 2 : align == CollageAlign::End ? free : 0.0);
    const double x0 = left + (width - plan.rowWidth) / 2;
    at = 0;
    for (size_t r = 0; r < plan.counts.size(); ++r) {
        double x = x0;
        const int y1 = int(std::lround(y)), y2 = int(std::lround(y + heights[r])); // at least 1 px: the plan is valid
        for (int i = 0; i < plan.counts[r]; ++i) {
            const double w = ratios[order[at + i]] * heights[r];
            const int xi = int(std::lround(x));
            rects.emplace_back(xi, y1, int(std::lround(x + w)) - xi, y2 - y1);
            x += w + gap;
        }
        at += plan.counts[r];
        y += heights[r] + gap;
    }
    return rects;
}

} // namespace

CollageLayout layoutCollage(const std::vector<double> &ratios, const CollageParams &params) {
    CollageLayout layout;
    const int n = int(ratios.size());
    const double width = double(params.width) - 2.0 * params.gap, height = double(params.height) - 2.0 * params.gap;
    if (n == 0 || width < 1.0 || height < 1.0)
        return layout;
    const double gap = params.gap;
    std::vector<int> keep(n);
    std::iota(keep.begin(), keep.end(), 0);
    Scored best = score(ratios, keep, width, height, gap);
    if (params.bestFit && n > 1) {
        const auto better = [](const Scored &a, const Scored &b) { return a.area() > b.area() * (1.0 + 1e-9); };
        if (n <= kExhaustiveLimit) {
            std::vector<int> order = keep;
            while (std::next_permutation(order.begin(), order.end())) {
                Scored s = score(ratios, order, width, height, gap);
                if (better(s, best))
                    best = std::move(s);
            }
        } else {
            std::vector<int> ascending = keep;
            std::stable_sort(ascending.begin(), ascending.end(), [&](int a, int b) { return ratios[a] < ratios[b]; });
            std::vector<int> descending(ascending.rbegin(), ascending.rend());
            for (const std::vector<int> &order : {ascending, descending}) {
                Scored s = score(ratios, order, width, height, gap);
                if (better(s, best))
                    best = std::move(s);
            }
            // Swap pairs while it helps, within a fixed budget so the work stays small (64 pictures).
            int budget = kHillClimbBudget;
            bool improved = true;
            while (improved && budget > 0) {
                improved = false;
                for (int i = 0; i < n && budget > 0; ++i)
                    for (int j = i + 1; j < n && budget > 0; ++j) {
                        std::vector<int> order = best.order;
                        std::swap(order[i], order[j]);
                        --budget;
                        Scored s = score(ratios, order, width, height, gap, int(best.rows.counts.size()), int(best.columns.counts.size()));
                        if (better(s, best)) {
                            best = std::move(s);
                            improved = true;
                        }
                    }
            }
        }
    }
    // Rows win a tie: columns must cover more.
    const bool columns = best.columns.valid && (!best.rows.valid || best.columns.area > best.rows.area * (1.0 + 1e-9));
    if (!columns && !best.rows.valid)
        return layout; // not even one picture fits inside the gap
    layout.columns = columns;
    layout.order = best.order;
    const Plan &plan = columns ? best.columns : best.rows;
    layout.coverage = plan.area / (width * height);
    if (!columns) {
        layout.rects = placeRows(ratios, best.order, plan, width, height, gap, params.gap, params.gap, params.align);
    } else {
        // The transposed problem: ratios inverted, width and height swapped, then x and y swapped back.
        std::vector<double> inverse(n);
        for (int i = 0; i < n; ++i)
            inverse[i] = 1.0 / ratios[i];
        for (const QRect &r : placeRows(inverse, best.order, plan, height, width, gap, params.gap, params.gap, params.align))
            layout.rects.emplace_back(r.y(), r.x(), r.height(), r.width());
    }
    return layout;
}

namespace {

// The picture on the background: over it where it has alpha (clamped to 0..1: Lanczos overshoots). Clipped to `out`.
void place(Pixels &out, const Pixels &image, int left, int top) {
    for (int y = 0; y < image.height; ++y) {
        const int py = top + y;
        if (py < 0 || py >= out.height)
            continue;
        for (int x = 0; x < image.width; ++x) {
            const int px = left + x;
            if (px < 0 || px >= out.width)
                continue;
            const float a = image.channels == 4 ? std::clamp(image.at(x, y, 3), 0.0f, 1.0f) : 1.0f;
            for (int k = 0; k < 3; ++k)
                out.at(px, py, k) = image.at(x, y, k) * a + out.at(px, py, k) * (1.0f - a);
        }
    }
}

class CollageKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const QList<Value> items = context.input(QStringLiteral("images")).items();
        if (items.isEmpty())
            return makeInputError(QStringLiteral("missing_input"), QStringLiteral("images"), QStringLiteral("There are no images to lay out."),
                                  QStringLiteral("Link at least one picture to Images."));
        if (items.size() > kMaxImages)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("images"),
                                  QStringLiteral("%1 images is over the limit of %2.").arg(items.size()).arg(kMaxImages));
        const int longSide = toInt(context.input(QStringLiteral("width")));
        if (longSide < 1 || longSide > kMaxSide)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("width"),
                                  QStringLiteral("A width of %1 is outside 1 to %2.").arg(longSide).arg(kMaxSide));
        const int gap = toInt(context.input(QStringLiteral("gap")));
        if (gap < 0 || gap > 1000)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("gap"),
                                  QStringLiteral("A gap of %1 is outside 0 to 1000.").arg(gap));
        const Result<std::array<float, 4>> bg = colorOf(QStringLiteral("background"), context.input(QStringLiteral("background")).text());
        if (!bg)
            return bg.errors();

        // The aspect: a preset, or "custom" with the W:H of `custom_aspect`.
        QString aspectText = context.input(QStringLiteral("aspect")).text();
        QString aspectInput = QStringLiteral("aspect");
        if (aspectText == QLatin1String("custom")) {
            aspectText = context.input(QStringLiteral("custom_aspect")).text();
            aspectInput = QStringLiteral("custom_aspect");
        }
        const QStringList sides = aspectText.split(QLatin1Char(':'));
        const double across = sides.value(0).trimmed().toDouble(), down = sides.value(1).trimmed().toDouble();
        if (sides.size() != 2 || !(across > 0) || !(down > 0) || !std::isfinite(across) || !std::isfinite(down))
            return makeInputError(QStringLiteral("value_out_of_range"), aspectInput,
                                  QStringLiteral("The aspect must be two numbers above 0 such as 16:9."));
        const int outW = across >= down ? longSide : int(std::lround(longSide * across / down));
        const int outH = across >= down ? int(std::lround(longSide * down / across)) : longSide;
        if (outW < 1 || outH < 1)
            return makeInputError(QStringLiteral("value_out_of_range"), aspectInput,
                                  QStringLiteral("An aspect of %1 is too narrow for a width of %2.").arg(aspectText).arg(longSide));
        if (outW <= 2 * gap || outH <= 2 * gap)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("gap"),
                                  QStringLiteral("A gap of %1 leaves no room in a picture of %2 x %3.").arg(gap).arg(outW).arg(outH),
                                  QStringLiteral("Use a smaller gap or a larger width."));

        // The layout needs only the sizes: read them first, decode one picture at a time while placing.
        std::vector<double> ratios;
        for (const Value &item : items) {
            if (!item.isMedia())
                return makeInputError(QStringLiteral("missing_input"), QStringLiteral("images"), QStringLiteral("An input image is missing."));
            const MediaHandle media = item.media();
            if (media.width() < 1 || media.height() < 1)
                return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("images"), QStringLiteral("A picture has no size."));
            ratios.push_back(double(media.width()) / media.height());
        }
        CollageParams params;
        params.width = outW;
        params.height = outH;
        params.gap = gap;
        params.bestFit = context.input(QStringLiteral("order")).text() == QLatin1String("best fit");
        const QString align = context.input(QStringLiteral("align")).text();
        params.align = align == QLatin1String("top") ? CollageAlign::Start : align == QLatin1String("bottom") ? CollageAlign::End : CollageAlign::Center;
        const CollageLayout layout = layoutCollage(ratios, params);
        if (layout.rects.empty())
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("images"),
                                  QStringLiteral("The %1 pictures cannot each get a whole pixel in %2 x %3 with a gap of %4: some are too thin or there are too many for this size.")
                                      .arg(ratios.size()).arg(outW).arg(outH).arg(gap),
                                  QStringLiteral("Use a larger width, fewer pictures, a smaller gap or another aspect."));

        Pixels out(outW, outH, 3);
        for (int y = 0; y < outH; ++y)
            for (int x = 0; x < outW; ++x)
                for (int k = 0; k < 3; ++k)
                    out.at(x, y, k) = bg.value()[k];
        for (size_t k = 0; k < layout.rects.size(); ++k) {
            if (context.cancelled && context.cancelled())
                return makeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled."));
            if (context.progress)
                context.progress(double(k) / layout.rects.size(), QStringLiteral("collage"), QString());
            const QRect &r = layout.rects[k];
            const Result<Pixels> image = pixelsOf(items.at(layout.order[k]), QStringLiteral("images"));
            if (!image)
                return image.errors();
            if (image.value().width == r.width() && image.value().height == r.height())
                place(out, image.value(), r.x(), r.y());
            else
                place(out, resample(image.value(), r.width(), r.height(), ResizeMethod::Lanczos), r.x(), r.y());
        }
        return imageOutput(std::move(out));
    }
};

} // namespace

void addCollageKernels(Kernels &kernels) {
    kernels.add("fugue/collage", std::make_shared<CollageKernel>());
}

} // namespace fugue::nodes
