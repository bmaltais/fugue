#include "nodes/fit_silhouette.h"

// Ticket #1087: Fit to Silhouette (spec 14.4). The idea is the experiment scripts' (align_e.py): a scale and a shift of
// the repaint's alpha found by maximising the IoU with the render's, coarse to fine on reduced masks, then applied once
// to the full picture.

#include <QString>

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>

#include "nodes/align_to_original.h"
#include "nodes/kernels.h"
#include "nodes/mask_ops.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

constexpr int kCoarseSide = 64;  // px, the long side of the masks the grid runs on
constexpr int kFineSide = 256;   // px, the long side of the masks the descent runs on
constexpr int kGridScales = 7;   // grid points across the scale range
constexpr int kGridShifts = 9;   // grid points across the shift range, per axis
constexpr int kLevels = 7;       // halvings of the descent's step: 1/4 of the shift range down to 1/256
constexpr int kPassesPerLevel = 8;
constexpr double kPresent = 0.5; // alpha above this is part of a silhouette
constexpr double kFits = 0.98;   // an IoU from which a picture needs no fitting, so no warning that none was found

// One resolution of the two masks, each with a transparent pixel round it (so the warp's edge replication reads
// transparency, not the picture's own edge).
struct Level {
    Pixels alpha;
    Pixels reference;
    int side = 1; // the larger side, without the border: shifts are fractions of it
};

Pixels bordered(const Pixels &in) {
    Pixels out(in.width + 2, in.height + 2, in.channels);
    for (int y = 0; y < in.height; ++y)
        for (int x = 0; x < in.width; ++x)
            for (int c = 0; c < in.channels; ++c)
                out.at(x + 1, y + 1, c) = in.at(x, y, c);
    return out;
}

// `in` moved: scaled by `scale` about its centre and then by (dx, dy) px, in undoDrift's terms (it reads the source).
Pixels moved(const Pixels &in, double scale, double dx, double dy, const std::function<bool()> &cancelled) {
    return undoDrift(in, 1.0 / scale, 1.0 / scale, -dx / scale, -dy / scale, cancelled);
}

Level levelOf(const Pixels &alpha, const Pixels &reference, int side) {
    const int longSide = std::max(alpha.width, alpha.height);
    Level level;
    if (longSide <= side) {
        level.alpha = bordered(alpha);
        level.reference = bordered(reference);
        level.side = longSide;
        return level;
    }
    const double factor = double(side) / longSide;
    const int w = std::max(8, int(std::lround(alpha.width * factor))), h = std::max(8, int(std::lround(alpha.height * factor)));
    level.alpha = bordered(resample(alpha, w, h, ResizeMethod::Area));
    level.reference = bordered(resample(reference, w, h, ResizeMethod::Area));
    level.side = std::max(w, h);
    return level;
}

// IoU as sum of min over sum of max, so a soft edge counts for the part it covers. 0 when both are empty.
double iou(const Pixels &a, const Pixels &b) {
    double both = 0.0, either = 0.0;
    for (size_t i = 0; i < a.data.size(); ++i) {
        both += std::min(a.data[i], b.data[i]);
        either += std::max(a.data[i], b.data[i]);
    }
    return either > 0.0 ? both / either : 0.0;
}

struct Candidate {
    double scale = 1.0;
    double fx = 0.0; // shifts as fractions of the larger side
    double fy = 0.0;
};

double scoreOf(const Level &level, const Candidate &c, const std::function<bool()> &cancelled) {
    return iou(moved(level.alpha, c.scale, c.fx * level.side, c.fy * level.side, cancelled), level.reference);
}

bool present(const Pixels &mask) {
    return std::any_of(mask.data.begin(), mask.data.end(), [](float v) { return v > kPresent; });
}

} // namespace

std::optional<SilhouetteFit> fitSilhouette(const Pixels &alpha, const Pixels &reference, const FitLimits &limits,
                                           const std::function<bool()> &cancelled) {
    if (!present(alpha) || !present(reference))
        return std::nullopt;
    const auto stop = [&] { return cancelled && cancelled(); };

    // The basin: a grid of scales and shifts on small masks.
    const Level coarse = levelOf(alpha, reference, kCoarseSide);
    Candidate best;
    double bestScore = -1.0;
    for (int si = 0; si < kGridScales; ++si)
        for (int xi = 0; xi < kGridShifts; ++xi)
            for (int yi = 0; yi < kGridShifts; ++yi) {
                const auto at = [](int i, int n) { return 2.0 * i / (n - 1) - 1.0; }; // -1..1
                const Candidate c{1.0 + limits.scaleRange * at(si, kGridScales), limits.maxShift * at(xi, kGridShifts),
                                  limits.maxShift * at(yi, kGridShifts)};
                const double s = scoreOf(coarse, c, cancelled);
                if (stop())
                    return std::nullopt;
                if (s > bestScore) {
                    best = c;
                    bestScore = s;
                }
            }

    // The fit: a descent on larger masks, a step in each direction of each of the three freedoms, the steps halving.
    const Level fine = levelOf(alpha, reference, kFineSide);
    const double identity = scoreOf(fine, Candidate(), cancelled);
    bestScore = scoreOf(fine, best, cancelled);
    if (bestScore < identity) { // the grid's best was coarse: the picture as it is is the better start
        best = Candidate();
        bestScore = identity;
    }
    for (int level = 0; level < kLevels; ++level) {
        const double scaleStep = limits.scaleRange / 3.0 / (1 << level), shiftStep = limits.maxShift / 4.0 / (1 << level);
        for (int pass = 0; pass < kPassesPerLevel; ++pass) {
            bool improved = false;
            for (const double sign : {1.0, -1.0})
                for (int freedom = 0; freedom < 3; ++freedom) {
                    Candidate c = best;
                    (freedom == 0 ? c.scale : freedom == 1 ? c.fx : c.fy) += sign * (freedom == 0 ? scaleStep : shiftStep);
                    c.scale = std::clamp(c.scale, 1.0 - limits.scaleRange, 1.0 + limits.scaleRange);
                    c.fx = std::clamp(c.fx, -limits.maxShift, limits.maxShift);
                    c.fy = std::clamp(c.fy, -limits.maxShift, limits.maxShift);
                    const double s = scoreOf(fine, c, cancelled);
                    if (stop())
                        return std::nullopt;
                    if (s > bestScore + 1e-6) {
                        best = c;
                        bestScore = s;
                        improved = true;
                    }
                }
            if (!improved)
                break;
        }
    }

    const int side = std::max(alpha.width, alpha.height);
    return SilhouetteFit{best.scale, best.fx * side, best.fy * side, identity, bestScore};
}

Pixels fitted(const Pixels &rgba, const SilhouetteFit &fit, const std::function<bool()> &cancelled) {
    Pixels padded = bordered(rgba);
    for (int y = 0; y < padded.height; ++y)
        for (int x = 0; x < padded.width; ++x)
            for (int c = 0; c < 3; ++c)
                padded.at(x, y, c) *= padded.at(x, y, 3);
    Pixels out = moved(padded, fit.scale, fit.dx, fit.dy, cancelled);
    if (out.data.empty())
        return out;
    for (int y = 0; y < out.height; ++y)
        for (int x = 0; x < out.width; ++x) {
            const float a = out.at(x, y, 3);
            for (int c = 0; c < 3; ++c)
                out.at(x, y, c) = a > 1e-4f ? out.at(x, y, c) / a : 0.0f;
        }
    return region(out, 1, 1, rgba.width, rgba.height);
}

namespace {

// The silhouette of a picture: its alpha, or its first channel when it has none (a mask is read as it is).
Pixels silhouetteOf(const Pixels &in) {
    Pixels out(in.width, in.height, 1);
    const int channel = in.channels == 4 ? 3 : 0;
    for (int y = 0; y < in.height; ++y)
        for (int x = 0; x < in.width; ++x)
            out.at(x, y, 0) = in.at(x, y, channel);
    return out;
}

Error warning(Error error) {
    error.severity = Error::Severity::Warning;
    return error;
}

class FitSilhouetteKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<Pixels> image = pixelsOf(context.input("image"), "image");
        if (!image.ok())
            return Result<Values>(image.errors());
        const Result<Pixels> reference = pixelsOf(context.input("reference"), "reference");
        if (!reference.ok())
            return Result<Values>(reference.errors());
        FitLimits limits;
        for (const auto &[name, target, high] : {std::tuple{"max_shift", &limits.maxShift, 0.5}, std::tuple{"scale_range", &limits.scaleRange, 0.5},
                                                 std::tuple{"min_gain", &limits.minGain, 1.0}}) {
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
        Pixels target = silhouetteOf(reference.value());
        if (target.width != image->width || target.height != image->height) {
            warnings << warning(makeInputError(QStringLiteral("reference_resized"), QStringLiteral("reference"),
                                               QStringLiteral("The reference is %1 x %2 and the picture %3 x %4; the reference was scaled to the picture.")
                                                   .arg(target.width).arg(target.height).arg(image->width).arg(image->height)));
            target = maskResized(target, image->width, image->height);
        }

        // Passed through: the image as it is, its mask the alpha it has.
        const auto passedThrough = [&](const Pixels &alpha, const QString &code, const QString &message, const QString &hint = QString()) {
            Result<Values> mask = namedOutput(alpha, "mask");
            if (!mask.ok())
                return mask;
            Values out = mask.value();
            out.insert(QStringLiteral("image"), context.input("image"));
            if (!code.isEmpty())
                warnings << warning(makeInputError(code, QStringLiteral("image"), message, hint));
            return Result<Values>(out, warnings);
        };
        const Pixels alpha = silhouetteOf(image.value());
        if (image->channels != 4)
            return passedThrough(Pixels(image->width, image->height, 1, 1.0f), QStringLiteral("fit_unsure"),
                                 QStringLiteral("The picture has no alpha, so it has no silhouette to fit; it is passed through unchanged."),
                                 QStringLiteral("Cut the subject out first (Remove Background, or Mask to Alpha)."));

        const std::optional<SilhouetteFit> fit = fitSilhouette(alpha, target, limits, context.cancelled);
        if (context.cancelled && context.cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled."));
        if (!fit)
            return passedThrough(alpha, QStringLiteral("fit_unsure"),
                                 QStringLiteral("The picture's silhouette or the reference's is empty, so there is nothing to fit; the picture is passed through unchanged."));
        if (fit->gain() <= 0.0 || fit->gain() < limits.minGain) {
            if (fit->before >= kFits) // it fits already: nothing to do, nothing to say
                return passedThrough(alpha, QString(), QString());
            return passedThrough(alpha, QStringLiteral("fit_unsure"),
                                 QStringLiteral("The best scale and shift raise the IoU from %1 to %2, under Min gain (%3); the picture is passed through unchanged.")
                                     .arg(fit->before, 0, 'f', 3).arg(fit->after, 0, 'f', 3).arg(limits.minGain),
                                 QStringLiteral("Raise Max shift or Scale range if the picture is further off than that."));
        }

        const Pixels moved = fitted(image.value(), fit.value(), context.cancelled);
        if (moved.data.empty())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled."));
        Result<Values> out = namedOutput(moved, "image");
        Result<Values> mask = namedOutput(silhouetteOf(moved), "mask");
        if (!out.ok() || !mask.ok())
            return Result<Values>(out.ok() ? mask.errors() : out.errors());
        Values values = out.value();
        values.insert(QStringLiteral("mask"), mask.value().value("mask"));
        return Result<Values>(values, warnings);
    }
};

} // namespace

void addFitSilhouetteKernels(Kernels &kernels) {
    kernels.add("fugue/fit-silhouette", std::make_shared<FitSilhouetteKernel>());
}

} // namespace fugue::nodes
