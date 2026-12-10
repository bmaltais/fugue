// Select Splat Region (spec 14.7): a mask painted on a view of a Gaussian splat becomes a weight 0..1 for each Gaussian, how much
// of it belongs to the painted area, written as the PLY's `region` property (engine/splat_file.h). The view is Render Splat's
// (the camera numbers and the window) drawn at the mask's size; the renderer adds up, for each Gaussian, the weight it was
// composited with (its alpha times the transparency in front of it) over the frame and over the frame under the mask, and the
// weight is the second over the first. A Gaussian the view hides (little of it shows through what is in front) or does not
// see gets 0, so a mask on a face does not take the head behind it. An earlier selection of the same splat is kept by max.
// The mask is a linked or given `mask`, else the one painted on the node's own face (`painted`, a file in the inputs folder, at the frame's size
// for the photo: view3d::frameSize), else an empty one, which selects nothing.

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <string>

#include "engine/node_kernel.h"
#include "engine/splat_file.h"
#include "engine/splat_pose.h"
#include "engine/splat_render.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/mask_input.h"
#include "nodes/mask_ops.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

constexpr float kSeenEpsilon = 1e-4f;    // a Gaussian that gave the frame less than this (in pixels of full weight) is not in the view
constexpr float kMinShown = 0.1f;        // a Gaussian showing less of itself than this share of what it would with nothing in front is hidden
constexpr int kMaxFeather = 256;
constexpr double kPaintedAspectSlack = 0.02; // a painted mask's shape may differ from the frame's by this much (rounding to whole pixels)

// The weight of each Gaussian from what the render says it gave the frame and the mask.
std::vector<float> weightsOf(const splats::Contribution &given, std::size_t count) {
    std::vector<float> weights(count, 0.0f);
    if (given.seen.size() != count)
        return weights; // nothing was drawn
    for (std::size_t i = 0; i < count; ++i)
        if (given.seen[i] > kSeenEpsilon && given.seen[i] >= kMinShown * given.full[i])
            weights[i] = std::clamp(given.inside[i] / given.seen[i], 0.0f, 1.0f);
    return weights;
}

// The error of a mask painted at another view than the one this run draws: a mask is a picture of one view, on any other it selects a
// different part of the splat. The numbers it was painted at are `painted_view` (written with it); an older document has none, and is believed.
std::optional<Error> paintedFromAnotherView(const NodeContext &context) {
    const QByteArray recorded = context.input(QStringLiteral("painted_view")).text().toUtf8();
    if (recorded.isEmpty())
        return std::nullopt;
    const QJsonObject was = QJsonDocument::fromJson(recorded).object();
    const QJsonObject now = viewNumbers(context);
    const QStringList differing = viewDifference(was, now);
    if (differing.isEmpty())
        return std::nullopt;
    QStringList said;
    for (const QString &name : differing.mid(0, 3))
        said << QStringLiteral("%1 was %2, now %3").arg(name).arg(was.value(name).toDouble(), 0, 'g', 6).arg(now.value(name).toDouble(), 0, 'g', 6);
    return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("painted"),
                          QStringLiteral("The painted mask was painted from another view (%1%2).").arg(said.join(QStringLiteral("; ")),
                                                                                                     differing.size() > 3 ? QStringLiteral(", and more") : QString()),
                          QStringLiteral("Unlink what moved the view or undo the change, or clear the painted mask and paint it again."));
}

// Whether the `mask` input has a picture, as maskFor reads it: a linked mask that is no picture (not run yet, or none) leaves the painted one in force.
bool maskGiven(const NodeContext &context) { return context.input(QStringLiteral("mask")).isMedia(); }

// The mask the node selects by: the `mask` input when it has a picture, else the painted one, else an empty one of the frame's size.
Result<Pixels> maskFor(const NodeContext &context, const SplatPhoto &viewed) {
    if (maskGiven(context))
        return maskOf(context.input(QStringLiteral("mask")), QStringLiteral("mask"));
    const QString painted = QStringLiteral("painted");
    Result<Pixels> read = readPaintedMask(context, painted);
    if (!read)
        return read;
    Pixels &mask = read.value();
    if (mask.width == 0)
        return Pixels(viewed.frame.width, viewed.frame.height, 1, 0.0f);
    if (const std::optional<Error> other = paintedFromAnotherView(context))
        return Errors{*other};
    const double drawn = double(mask.width) / mask.height, frame = double(viewed.frame.width) / viewed.frame.height;
    if (std::abs(drawn / frame - 1) > kPaintedAspectSlack)
        return makeInputError(QStringLiteral("value_not_accepted"), painted,
                              QStringLiteral("The painted mask is %1 x %2 and the view is %3 x %4: not the same shape.")
                                  .arg(mask.width).arg(mask.height).arg(viewed.frame.width).arg(viewed.frame.height),
                              QStringLiteral("Paint the mask again on this splat."));
    return read;
}

class SelectSplatRegionKernel : public NodeKernel {
public:
    Errors check(const NodeContext &context) const override {
        const bool pending = context.linkedInputs.contains(QStringLiteral("mask")) && context.input(QStringLiteral("mask")).isEmpty();
        if (maskGiven(context) || pending)
            return {}; // the painted mask is not used (or not known to be: a linked mask not made yet)
        const std::optional<Error> missing = missingPaintedMask(context, QStringLiteral("painted"));
        return missing ? Errors{*missing} : Errors{};
    }

    Result<Values> run(const NodeContext &asked) override {
        const Result<NodeContext> laid = withCamera(asked); // a linked camera replaces the camera and window numbers
        if (!laid)
            return laid.errors();
        const NodeContext &context = *laid;
        const Result<SplatPhoto> viewed = splatPhoto(context);
        if (!viewed)
            return viewed.errors();
        const Result<Pixels> painted = maskFor(context, *viewed);
        if (!painted)
            return painted.errors();
        const int feather = std::clamp(toInt(context.input(QStringLiteral("feather"))), 0, kMaxFeather);
        Pixels mask = feather > 0 ? featherMask(*painted, feather, FeatherDirection::Centered) : *painted;
        for (float &value : mask.data)
            value = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;

        std::string problem;
        const std::string file = QFile::encodeName(viewed->path).toStdString();
        splats::Cloud saved = splats::read(file, &problem);
        if (!problem.empty())
            return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("splat"), QString::fromStdString(problem));
        std::vector<float> earlier; // an earlier selection of this splat
        if (const QString path = context.input(QStringLiteral("region")).json().toObject().value(QStringLiteral("path")).toString(); !path.isEmpty()) {
            const splats::Cloud before = splats::read(QFile::encodeName(path).toStdString(), &problem);
            if (!problem.empty())
                return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("region"), QString::fromStdString(problem));
            if (before.region.empty())
                return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("region"),
                                      QStringLiteral("The region input is a splat with no selection in it."),
                                      QStringLiteral("Use the region output of a Select Splat Region node."));
            if (before.count() != saved.count())
                return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("region"),
                                      QStringLiteral("The region is a selection of a splat of %1 Gaussians, and this splat has %2.")
                                          .arg(before.count())
                                          .arg(saved.count()),
                                      QStringLiteral("Use the region output made from this same splat."));
            earlier = before.region;
        }

        // The view of the splat at the mask's size, and what each Gaussian gave to it.
        splats::Cloud seen = splats::upright(saved, viewed->pose.yaw, viewed->pose.distance);
        const view3d::Source source = view3d::windowed(viewed->photo, viewed->window);
        const view3d::Camera camera = cameraOf(context);
        splats::Options options;
        options.mask = &mask.data;
        const auto cancelled = [&] { return context.cancelled && context.cancelled(); };
        const splats::Frame frame = renderCancellable(seen, source, camera, mask.width, mask.height, context.cancelled, options);
        if (cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("Select Splat Region was cancelled."));
        if (!frame.error.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(frame.error));

        std::vector<float> weights = weightsOf(frame.contribution, saved.count());
        if (!earlier.empty())
            for (std::size_t i = 0; i < weights.size(); ++i)
                weights[i] = std::max(weights[i], earlier[i]);

        // The view again with the selected Gaussians tinted (in place: `seen` is not needed again), for a person to see what was taken.
        seen.region = weights;
        splats::tintRegion(seen);
        const splats::Frame preview = renderCancellable(seen, source, camera, mask.width, mask.height, context.cancelled);
        if (cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("Select Splat Region was cancelled."));
        if (!preview.error.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(preview.error));
        Pixels picture(preview.width, preview.height, 3);
        std::copy(preview.rgb.begin(), preview.rgb.end(), picture.data.begin());
        Result<Values> shown = namedOutput(std::move(picture), "preview");
        if (!shown)
            return shown;

        saved.region = std::move(weights);
        const QString out = QDir(context.workDir).filePath(QStringLiteral("splat.ply"));
        if (!splats::write(QFile::encodeName(out).toStdString(), saved, &problem, splats::headerComments(file)))
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(problem));
        Values values = shown.value();
        const QJsonObject meta = context.input(QStringLiteral("splat")).json().toObject().value(QStringLiteral("meta")).toObject();
        values.insert(QStringLiteral("region"), Value(QJsonObject{{"data", QStringLiteral("fugue/splat")}, {"path", out}, {"meta", meta}}));
        return values;
    }

    // A linked camera's replaces the numbers, and a mask with a picture the painted one: what they replace does not decide the answer.
    QStringList unkeyedInputs(const NodeContext &context) const override {
        QStringList unkeyed = unkeyedByCamera(context);
        if (maskGiven(context))
            unkeyed << QStringLiteral("painted") << QStringLiteral("painted_view");
        return unkeyed;
    }

    PictureSizes outputSizes(const NodeContext &context) const override {
        const auto mask = context.inputSizes.constFind(QStringLiteral("mask"));
        if (mask == context.inputSizes.constEnd())
            return {};
        return {{QStringLiteral("preview"), mask.value()}};
    }
};

} // namespace

void addSelectSplatRegionKernels(Kernels &kernels) { kernels.add("fugue/select-splat-region", std::make_shared<SelectSplatRegionKernel>()); }

} // namespace fugue::nodes
