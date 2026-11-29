#include "nodes/align_to_original.h"

// Ticket #809: Align to Original (spec 14.4). The method is the measuring script of the issue (tile phase
// correlation, then a robust scale + shift fit), with a first whole-picture correlation, rounds on the warped edit and
// a scale per axis added (see the header). ComfyUI-PixelDriftFix (SIFT, RANSAC homography, OpenCV) was read for when it gives
// up: too few features or inliers pass the edit through; it has no limit on what it undoes.

#include <QString>

#include <algorithm>
#include <cmath>
#include <complex>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

// The vendored FFT, unchanged (src/nodes/third_party/README.md). GCC's optimizer reports the lane offsets of its
// multi_iter (p_i, p_o) as maybe used uninitialized; advance() sets each lane before it is read.
#define POCKETFFT_NO_MULTITHREADING // the tiles are small and the node runs on one thread of the CPU lane
#if defined(__GNUC__) && !defined(__clang__) // clang has no -Wmaybe-uninitialized and would warn of the name
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#include "nodes/third_party/pocketfft_hdronly.h"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "nodes/kernels.h"
#include "nodes/mask_ops.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

using Complex = std::complex<double>;

constexpr int kTile = 64;               // px on the reduced pictures
constexpr int kStep = 32;               // tiles overlap by half
constexpr double kFlat = 6.0 / 255.0;   // a tile of the original with less spread has nothing to match
constexpr double kMinPeak = 0.15;       // a correlation peak under this is no match
constexpr double kMaskTouch = 0.02;     // a tile whose window-weighted mask is above this is left out
constexpr double kInlier = 1.0;         // px on the reduced pictures
constexpr int kRounds = 4;
constexpr int kMinAgreeing = 6;
constexpr double kNegligible = 0.05;    // px anywhere in the frame

// One channel of doubles: a reduced gray picture or mask.
struct Plane {
    int width = 0;
    int height = 0;
    std::vector<double> v;
    double at(int x, int y) const { return v[size_t(y) * width + x]; }
    double &at(int x, int y) { return v[size_t(y) * width + x]; }
};

// The long side about 640 px: the fit is as good there (a few hundredths of a pixel) and much faster than at full size.
int reductionOf(int width, int height) { return std::max(1, int(std::lround(std::max(width, height) / 640.0))); }

// The box average of each factor x factor block (the remainder at the right and bottom edges is dropped): Rec. 601
// luma for a picture, channel 0 for a mask.
Plane reduce(const Pixels &p, int factor) {
    Plane out;
    out.width = p.width / factor;
    out.height = p.height / factor;
    out.v.assign(size_t(out.width) * out.height, 0.0);
    const bool luma = p.channels >= 3;
    const double norm = 1.0 / (double(factor) * factor);
    for (int y = 0; y < out.height * factor; ++y)
        for (int x = 0; x < out.width * factor; ++x) {
            const double v = luma ? 0.299 * p.at(x, y, 0) + 0.587 * p.at(x, y, 1) + 0.114 * p.at(x, y, 2) : p.at(x, y, 0);
            out.at(x / factor, y / factor) += v * norm;
        }
    return out;
}

std::vector<double> hann(int n) {
    std::vector<double> w(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        w[size_t(i)] = n > 1 ? 0.5 - 0.5 * std::cos(2.0 * M_PI * i / (n - 1)) : 1.0;
    return w;
}

// Phase correlation of real rows x cols blocks, with the Hann window: the shift of b against a (b's content moved by
// +dx, +dy) to a fraction of a pixel, and the height of the peak (1 for a perfect match).
class Correlator {
public:
    Correlator(int rows, int cols) : m_rows(rows), m_cols(cols), m_half(cols / 2 + 1) {
        const std::vector<double> wy = hann(rows), wx = hann(cols);
        m_window.resize(size_t(rows) * cols);
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x)
                m_window[size_t(y) * cols + x] = wy[size_t(y)] * wx[size_t(x)];
        m_real.resize(size_t(rows) * cols);
        m_spectrum.resize(size_t(rows) * m_half);
    }

    // The spectrum of the block at (x0, y0) of `plane`, its mean taken off and windowed.
    std::vector<Complex> spectrum(const Plane &plane, int x0, int y0) {
        double mean = 0.0;
        for (int y = 0; y < m_rows; ++y)
            for (int x = 0; x < m_cols; ++x)
                mean += plane.at(x0 + x, y0 + y);
        mean /= double(m_rows) * m_cols;
        for (int y = 0; y < m_rows; ++y)
            for (int x = 0; x < m_cols; ++x)
                m_real[size_t(y) * m_cols + x] = (plane.at(x0 + x, y0 + y) - mean) * m_window[size_t(y) * m_cols + x];
        std::vector<Complex> out(size_t(m_rows) * m_half);
        pocketfft::r2c<double>({size_t(m_rows), size_t(m_cols)}, realStrides(), complexStrides(), {0, 1}, pocketfft::FORWARD,
                               m_real.data(), out.data(), 1.0);
        return out;
    }

    struct Peak {
        double dx = 0.0;
        double dy = 0.0;
        double height = 0.0;
    };

    Peak correlate(const std::vector<Complex> &a, const std::vector<Complex> &b) {
        for (size_t i = 0; i < m_spectrum.size(); ++i) {
            const Complex r = b[i] * std::conj(a[i]);
            const double magnitude = std::abs(r);
            m_spectrum[i] = magnitude > 1e-30 ? r / magnitude : Complex();
        }
        pocketfft::c2r<double>({size_t(m_rows), size_t(m_cols)}, complexStrides(), realStrides(), {0, 1}, pocketfft::BACKWARD,
                               m_spectrum.data(), m_real.data(), 1.0 / (double(m_rows) * m_cols));
        size_t best = 0;
        for (size_t i = 1; i < m_real.size(); ++i)
            if (m_real[i] > m_real[best])
                best = i;
        const int py = int(best / size_t(m_cols)), px = int(best % size_t(m_cols));
        const auto r = [&](int x, int y) { return m_real[size_t((y + m_rows) % m_rows) * m_cols + size_t((x + m_cols) % m_cols)]; };
        // A parabola through the peak and its two neighbours on each axis.
        const auto vertex = [](double left, double middle, double right) {
            const double curve = left - 2.0 * middle + right;
            const double d = curve < 0.0 ? (left - right) / (2.0 * curve) : 0.0;
            return std::abs(d) <= 1.0 ? d : 0.0;
        };
        Peak peak;
        peak.height = r(px, py);
        peak.dx = (px > m_cols / 2 ? px - m_cols : px) + vertex(r(px - 1, py), peak.height, r(px + 1, py));
        peak.dy = (py > m_rows / 2 ? py - m_rows : py) + vertex(r(px, py - 1), peak.height, r(px, py + 1));
        return peak;
    }

private:
    pocketfft::stride_t realStrides() const { return {ptrdiff_t(sizeof(double)) * m_cols, ptrdiff_t(sizeof(double))}; }
    pocketfft::stride_t complexStrides() const { return {ptrdiff_t(sizeof(Complex)) * m_half, ptrdiff_t(sizeof(Complex))}; }

    int m_rows, m_cols, m_half;
    std::vector<double> m_window, m_real;
    std::vector<Complex> m_spectrum;
};

// The model on the reduced pictures, about their centre c = (width / 2, height / 2): the original's (x, y) sits at
// (sx * (x - cx) + cx + tx, sy * (y - cy) + cy + ty) in the edit.
struct Model {
    double sx = 1.0;
    double sy = 1.0;
    double tx = 0.0;
    double ty = 0.0;
};

// Keys' cubic (a = -0.5), for the rounds' warp: bilinear would bend the phase at high frequencies, which the whitened
// correlation weighs as much as the low ones, and pull the result.
double cubic(double t) {
    t = std::abs(t);
    if (t < 1.0)
        return (1.5 * t - 2.5) * t * t + 1.0;
    if (t < 2.0)
        return ((-0.5 * t + 2.5) * t - 4.0) * t + 2.0;
    return 0.0;
}

// Where output pixel i of an axis of n reads under a scale and shift: the input's position, as an index.
double sourceOf(int i, int n, double scale, double shift) { return scale * (i + 0.5 - n / 2.0) + n / 2.0 + shift - 0.5; }

// The edit moved back by the model (each axis on its own, so the taps are worked out once per row and column), edges
// replicated.
Plane warpCubic(const Plane &in, const Model &m) {
    struct Taps {
        int index[4];
        double weight[4];
    };
    const auto taps = [](int n, double scale, double shift) {
        std::vector<Taps> out(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            const double s = sourceOf(i, n, scale, shift);
            const int base = int(std::floor(s)) - 1;
            for (int k = 0; k < 4; ++k) {
                out[size_t(i)].index[k] = std::clamp(base + k, 0, n - 1);
                out[size_t(i)].weight[k] = cubic(s - (base + k));
            }
        }
        return out;
    };
    const std::vector<Taps> columns = taps(in.width, m.sx, m.tx), rows = taps(in.height, m.sy, m.ty);
    Plane across = in, out = in;
    for (int y = 0; y < in.height; ++y)
        for (int x = 0; x < in.width; ++x) {
            const Taps &t = columns[size_t(x)];
            double sum = 0.0;
            for (int k = 0; k < 4; ++k)
                sum += t.weight[k] * in.at(t.index[k], y);
            across.at(x, y) = sum;
        }
    for (int y = 0; y < in.height; ++y) {
        const Taps &t = rows[size_t(y)];
        for (int x = 0; x < in.width; ++x) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k)
                sum += t.weight[k] * across.at(x, t.index[k]);
            out.at(x, y) = sum;
        }
    }
    return out;
}

struct Tile {
    int x0 = 0;
    int y0 = 0;
    double x = 0.0; // the centre, from the picture's centre
    double y = 0.0;
    std::vector<Complex> original; // the original's spectrum
};

struct Point {
    double x, y, dx, dy;
};

// One round's fit of the tiles' shifts: dx = ax * x + tx, dy = ay * y + ty (a = scale - 1 on that axis).
struct Fit {
    double ax = 0.0;
    double ay = 0.0;
    double tx = 0.0;
    double ty = 0.0;
    int agreeing = 0;
    double residual = 0.0;
};

double distance(const Point &p, const Fit &f) { return std::hypot(p.dx - (f.ax * p.x + f.tx), p.dy - (f.ay * p.y + f.ty)); }

// Least squares over the kept points: the two axes are separate lines.
void leastSquares(const std::vector<Point> &points, const std::vector<char> &keep, Fit &fit) {
    double n = 0, sx = 0, sy = 0, sdx = 0, sdy = 0, sxx = 0, syy = 0, sxd = 0, syd = 0;
    for (size_t i = 0; i < points.size(); ++i) {
        if (!keep[i])
            continue;
        const Point &p = points[i];
        n += 1;
        sx += p.x;
        sy += p.y;
        sdx += p.dx;
        sdy += p.dy;
        sxx += p.x * p.x;
        syy += p.y * p.y;
        sxd += p.x * p.dx;
        syd += p.y * p.dy;
    }
    if (n == 0)
        return;
    const double spreadX = sxx - sx * sx / n, spreadY = syy - sy * sy / n;
    fit.ax = spreadX > 1e-9 ? (sxd - sx * sdx / n) / spreadX : 0.0;
    fit.ay = spreadY > 1e-9 ? (syd - sy * sdy / n) / spreadY : 0.0;
    fit.tx = (sdx - fit.ax * sx) / n;
    fit.ty = (sdy - fit.ay * sy) / n;
}

Fit robustFit(const std::vector<Point> &points) {
    Fit fit;
    const size_t n = points.size();
    if (n < size_t(kMinAgreeing))
        return fit;
    // RANSAC on pairs a tile apart on both axes (so each gives both scales): every pair when there are few, else 500
    // drawn with a fixed seed.
    const auto apart = [&](size_t i, size_t j) {
        return std::abs(points[i].x - points[j].x) >= kTile && std::abs(points[i].y - points[j].y) >= kTile;
    };
    std::vector<std::pair<size_t, size_t>> pairs;
    if (n * (n - 1) / 2 <= 500) {
        for (size_t i = 0; i < n; ++i)
            for (size_t j = i + 1; j < n; ++j)
                if (apart(i, j))
                    pairs.emplace_back(i, j);
    } else {
        std::mt19937 random(809);
        std::uniform_int_distribution<size_t> pick(0, n - 1);
        for (int tries = 0; pairs.size() < 500 && tries < 5000; ++tries) {
            const size_t i = pick(random), j = pick(random);
            if (apart(i, j))
                pairs.emplace_back(i, j);
        }
    }
    int bestCount = -1;
    double bestSum = 0.0;
    for (const auto &[i, j] : pairs) {
        const Point &p = points[i], &q = points[j];
        Fit candidate;
        candidate.ax = (p.dx - q.dx) / (p.x - q.x);
        candidate.ay = (p.dy - q.dy) / (p.y - q.y);
        candidate.tx = p.dx - candidate.ax * p.x;
        candidate.ty = p.dy - candidate.ay * p.y;
        int count = 0;
        double sum = 0.0;
        for (const Point &r : points) {
            const double d = distance(r, candidate);
            if (d < kInlier) {
                ++count;
                sum += d;
            }
        }
        if (count > bestCount || (count == bestCount && sum < bestSum)) {
            bestCount = count;
            bestSum = sum;
            fit = candidate;
        }
    }
    std::vector<char> keep(n);
    double threshold = kInlier;
    std::vector<double> kept;
    for (int round = 0; round < 3; ++round) {
        for (size_t i = 0; i < n; ++i)
            keep[i] = distance(points[i], fit) < threshold;
        leastSquares(points, keep, fit);
        kept.clear();
        for (size_t i = 0; i < n; ++i)
            if (keep[i])
                kept.push_back(distance(points[i], fit));
        if (kept.empty())
            break;
        std::nth_element(kept.begin(), kept.begin() + kept.size() / 2, kept.end());
        threshold = std::max(kInlier, 3.0 * kept[kept.size() / 2]);
    }
    fit.agreeing = int(kept.size());
    fit.residual = kept.empty() ? 0.0 : kept[kept.size() / 2];
    return fit;
}

} // namespace

AlignDrift measureDrift(const Pixels &image, const Pixels &original, const Pixels *mask, const AlignLimits &limits,
                        const std::function<bool()> &cancelled) {
    AlignDrift drift;
    if (image.width != original.width || image.height != original.height || image.width == 0 || image.height == 0)
        return drift;
    const int factor = reductionOf(image.width, image.height);
    const Plane a = reduce(original, factor), b = reduce(image, factor);
    const Plane m = mask ? reduce(*mask, factor) : Plane();
    if (a.width < kTile || a.height < kTile)
        return drift;

    // The tiles: the original's spectra, once.
    Correlator tiles(kTile, kTile);
    const std::vector<double> window = hann(kTile);
    double windowSum = 0.0;
    for (int y = 0; y < kTile; ++y)
        for (int x = 0; x < kTile; ++x)
            windowSum += window[size_t(y)] * window[size_t(x)];
    std::vector<Tile> grid;
    for (int y0 = 0; y0 + kTile <= a.height; y0 += kStep)
        for (int x0 = 0; x0 + kTile <= a.width; x0 += kStep) {
            if (mask) {
                double touch = 0.0;
                for (int y = 0; y < kTile; ++y)
                    for (int x = 0; x < kTile; ++x)
                        touch += window[size_t(y)] * window[size_t(x)] * std::clamp(m.at(x0 + x, y0 + y), 0.0, 1.0);
                if (touch / windowSum > kMaskTouch)
                    continue;
            }
            double sum = 0.0, square = 0.0;
            for (int y = 0; y < kTile; ++y)
                for (int x = 0; x < kTile; ++x) {
                    const double v = a.at(x0 + x, y0 + y);
                    sum += v;
                    square += v * v;
                }
            const double count = double(kTile) * kTile, mean = sum / count;
            if (std::sqrt(std::max(0.0, square / count - mean * mean)) < kFlat)
                continue;
            grid.push_back({x0, y0, x0 + kTile / 2.0 - a.width / 2.0, y0 + kTile / 2.0 - a.height / 2.0, tiles.spectrum(a, x0, y0)});
        }
    drift.measured = int(grid.size());
    if (grid.size() < size_t(kMinAgreeing))
        return drift;

    // Rounds from a start: each measures what is left after the model so far and adds it.
    const auto refine = [&](Model model, Fit &last) {
        for (int round = 0; round < kRounds; ++round) {
            if (cancelled && cancelled())
                return model;
            const bool identity = model.sx == 1.0 && model.sy == 1.0 && model.tx == 0.0 && model.ty == 0.0;
            const Plane warped = identity ? b : warpCubic(b, model);
            std::vector<Point> points;
            for (const Tile &tile : grid) {
                const Correlator::Peak peak = tiles.correlate(tile.original, tiles.spectrum(warped, tile.x0, tile.y0));
                if (peak.height >= kMinPeak && std::abs(peak.dx) <= kTile / 3.0 && std::abs(peak.dy) <= kTile / 3.0)
                    points.push_back({tile.x, tile.y, peak.dx, peak.dy});
            }
            last = robustFit(points);
            if (last.agreeing < kMinAgreeing)
                return model;
            // The edit's position of the original's p: model(fit(p)), per axis.
            model.tx += model.sx * last.tx;
            model.ty += model.sy * last.ty;
            model.sx *= 1.0 + last.ax;
            model.sy *= 1.0 + last.ay;
            const double change = std::hypot(std::abs(last.ax) * a.width / 2.0 + std::abs(last.tx), std::abs(last.ay) * a.height / 2.0 + std::abs(last.ty));
            if (change < 0.01)
                break;
        }
        return model;
    };

    // A first shift from the whole pictures, so a drift larger than a tile's reach is still found.
    Model start;
    {
        Correlator whole(a.height, a.width);
        const Correlator::Peak peak = whole.correlate(whole.spectrum(a, 0, 0), whole.spectrum(b, 0, 0));
        if (std::abs(peak.dx) < a.width / 4.0 && std::abs(peak.dy) < a.height / 4.0) {
            start.tx = peak.dx;
            start.ty = peak.dy;
        }
    }
    Fit last;
    Model model = refine(start, last);
    if (last.agreeing < kMinAgreeing && (start.tx != 0.0 || start.ty != 0.0)) {
        // The whole-picture peak can be a wrong one (a large change, a repeating texture): try from no shift.
        model = refine(Model(), last);
    }
    drift.agreeing = last.agreeing;
    drift.residual = last.residual * factor;
    if (last.agreeing < kMinAgreeing || last.agreeing * 4 < drift.measured)
        return drift;

    // To full size, about the full picture's centre (the reduced one drops a remainder of under `factor` px).
    drift.scaleX = model.sx;
    drift.scaleY = model.sy;
    drift.dx = factor * model.tx + (model.sx - 1.0) * (image.width / 2.0 - factor * a.width / 2.0);
    drift.dy = factor * model.ty + (model.sy - 1.0) * (image.height / 2.0 - factor * a.height / 2.0);
    const double shift = std::hypot(drift.dx, drift.dy);
    const double reach = std::hypot(std::abs(drift.scaleX - 1.0) * image.width / 2.0 + std::abs(drift.dx),
                                    std::abs(drift.scaleY - 1.0) * image.height / 2.0 + std::abs(drift.dy));
    if (shift > limits.maxShift + 1e-9 || std::max(std::abs(drift.scaleX - 1.0), std::abs(drift.scaleY - 1.0)) > limits.maxScale + 1e-9)
        drift.outcome = AlignDrift::Outcome::BeyondLimits;
    else if (reach < kNegligible)
        drift.outcome = AlignDrift::Outcome::Negligible;
    else
        drift.outcome = AlignDrift::Outcome::Aligned;
    return drift;
}

Pixels undoDrift(const Pixels &image, double scaleX, double scaleY, double dx, double dy) {
    Pixels out(image.width, image.height, image.channels);
    const int c = image.channels;
    std::vector<int> x0s(static_cast<size_t>(image.width)), x1s(static_cast<size_t>(image.width));
    std::vector<float> fxs(static_cast<size_t>(image.width));
    for (int x = 0; x < image.width; ++x) {
        const double sx = std::clamp(sourceOf(x, image.width, scaleX, dx), 0.0, double(image.width - 1));
        x0s[size_t(x)] = int(sx);
        x1s[size_t(x)] = std::min(x0s[size_t(x)] + 1, image.width - 1);
        fxs[size_t(x)] = float(sx - x0s[size_t(x)]);
    }
    for (int y = 0; y < image.height; ++y) {
        const double sy = std::clamp(sourceOf(y, image.height, scaleY, dy), 0.0, double(image.height - 1));
        const int y0 = int(sy), y1 = std::min(y0 + 1, image.height - 1);
        const float fy = float(sy - y0);
        const float *row0 = &image.data[size_t(y0) * image.width * c], *row1 = &image.data[size_t(y1) * image.width * c];
        for (int x = 0; x < image.width; ++x) {
            const float fx = fxs[size_t(x)];
            const float *p00 = row0 + size_t(x0s[size_t(x)]) * c, *p01 = row0 + size_t(x1s[size_t(x)]) * c;
            const float *p10 = row1 + size_t(x0s[size_t(x)]) * c, *p11 = row1 + size_t(x1s[size_t(x)]) * c;
            float *o = &out.data[(size_t(y) * image.width + x) * c];
            for (int k = 0; k < c; ++k)
                o[k] = (p00[k] * (1.0f - fx) + p01[k] * fx) * (1.0f - fy) + (p10[k] * (1.0f - fx) + p11[k] * fx) * fy;
        }
    }
    return out;
}

namespace {

Error warning(Error error) {
    error.severity = Error::Severity::Warning;
    return error;
}

// `v` to `places` decimals, with no negative zero.
double rounded(double v, int places) {
    const double step = std::pow(10.0, places);
    const double r = std::round(v * step) / step;
    return r == 0.0 ? 0.0 : r;
}

class AlignToOriginalKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<Pixels> image = pixelsOf(context.input("image"), "image");
        if (!image.ok())
            return Result<Values>(image.errors());
        const Result<Pixels> original = pixelsOf(context.input("original"), "original");
        if (!original.ok())
            return Result<Values>(original.errors());
        if (original->width != image->width || original->height != image->height)
            return makeInputError(QStringLiteral("size_mismatch"), QStringLiteral("original"),
                                  QStringLiteral("The original is %1 x %2 and the picture %3 x %4: they must be one size to be aligned.")
                                      .arg(original->width).arg(original->height).arg(image->width).arg(image->height),
                                  QStringLiteral("Give it the picture the edit was made from, at the size the edit model was given (after its Resize)."));
        AlignLimits limits;
        for (const auto &[name, target, high] : {std::tuple{"max_shift", &limits.maxShift, 512.0}, std::tuple{"max_scale", &limits.maxScale, 0.5}}) {
            const Value &value = context.input(name);
            if (value.isEmpty())
                continue;
            const double v = value.number();
            if (!(v >= 0.0 && v <= high))
                return makeInputError(QStringLiteral("value_out_of_range"), QString::fromLatin1(name),
                                      QStringLiteral("%1 is outside 0 to %2.").arg(v).arg(high));
            *target = v;
        }

        Errors warnings;
        Pixels mask;
        const bool masked = context.input("mask").isMedia();
        if (masked) {
            Result<Pixels> loaded = maskOf(context.input("mask"), "mask");
            if (!loaded.ok())
                return Result<Values>(loaded.errors());
            mask = std::move(loaded.value());
            if (mask.width != image->width || mask.height != image->height) {
                warnings << warning(makeInputError(QStringLiteral("mask_resized"), QStringLiteral("mask"),
                                                   QStringLiteral("The mask is %1 x %2 and the picture %3 x %4; the mask was scaled to the picture.")
                                                       .arg(mask.width).arg(mask.height).arg(image->width).arg(image->height)));
                mask = maskResized(mask, image->width, image->height);
            }
        }

        const AlignDrift drift = measureDrift(image.value(), original.value(), masked ? &mask : nullptr, limits, context.cancelled);
        if (context.cancelled && context.cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled."));
        using Outcome = AlignDrift::Outcome;
        Values out;
        if (drift.outcome == Outcome::Aligned) {
            Result<Values> made = imageOutput(undoDrift(image.value(), drift.scaleX, drift.scaleY, drift.dx, drift.dy));
            if (!made.ok())
                return made;
            out = made.value();
        } else {
            out.insert(QStringLiteral("image"), context.input("image")); // passed through untouched
        }
        if (drift.outcome == Outcome::TooFewTiles)
            warnings << warning(makeInputError(
                QStringLiteral("alignment_unsure"), QStringLiteral("image"),
                QStringLiteral("Only %1 of the %2 parts of the picture with detail agree on one shift and zoom, too few to trust; the picture is passed through unchanged.")
                    .arg(drift.agreeing).arg(drift.measured),
                QStringLiteral("If much of the picture changed, link a mask of the changed area.")));
        if (drift.outcome == Outcome::BeyondLimits) {
            const bool shift = std::hypot(drift.dx, drift.dy) > limits.maxShift;
            warnings << warning(makeInputError(
                QStringLiteral("alignment_beyond_limits"), shift ? QStringLiteral("max_shift") : QStringLiteral("max_scale"),
                QStringLiteral("The picture is shifted by %1, %2 px and scaled by %3 x %4 against the original, beyond Max shift (%5 px) or Max scale (%6): "
                               "a reframing, not drift, so it is passed through unchanged.")
                    .arg(drift.dx, 0, 'f', 1).arg(drift.dy, 0, 'f', 1).arg(drift.scaleX, 0, 'f', 4).arg(drift.scaleY, 0, 'f', 4)
                    .arg(limits.maxShift).arg(limits.maxScale)));
        }
        // What was found, rounded to what the fit can tell (nothing found: no shift).
        const bool found = drift.outcome != Outcome::TooFewTiles;
        out.insert(QStringLiteral("dx"), Value(found ? rounded(drift.dx, 2) : 0.0));
        out.insert(QStringLiteral("dy"), Value(found ? rounded(drift.dy, 2) : 0.0));
        out.insert(QStringLiteral("scale_x"), Value(found ? rounded(drift.scaleX, 4) : 1.0));
        out.insert(QStringLiteral("scale_y"), Value(found ? rounded(drift.scaleY, 4) : 1.0));
        return Result<Values>(out, warnings);
    }
};

} // namespace

void addAlignToOriginalKernels(Kernels &kernels) {
    kernels.add("fugue/align-to-original", std::make_shared<AlignToOriginalKernel>());
}

} // namespace fugue::nodes
