// Render Splat (spec 14.7): a Gaussian splat (`fugue/splat`, with the photo's fitted camera in its meta's `pose`) drawn from
// the camera the node's numbers say, through a window of the frame. The window is drawn by moving the pinhole (view3d::windowed:
// the focal lengths over the window's fractions, the principal point at its corner) and not by cutting a crop out of the whole
// frame's render, so a small window, a head, has all the output's pixels to itself. The drawing is engine/splat_render.h's,
// as Object to 3D's; with the camera at its numbers' defaults and the whole window the picture is that node's view.

#include <QFile>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

#include "engine/node_kernel.h"
#include "engine/splat_file.h"
#include "engine/splat_render.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

// The output's size: what `width` and `height` say, with 0 for the one the window decides. The window's own proportions
// are kept: both 0 is the window at the full frame's pixel density, scaled up until its larger side spans the frame (the
// whole frame is the frame's own size, so is Object to 3D's view), and one of them alone gives the other.
view3d::FrameSize outputSize(const NodeContext &context, const view3d::Window &window, const view3d::FrameSize &frame) {
    const int asked[2] = {toInt(context.input(QStringLiteral("width"))), toInt(context.input(QStringLiteral("height")))};
    const double ratio = (window.height * frame.height) / (window.width * frame.width); // the window's height over its width
    const double scale = 1 / std::max(window.width, window.height);
    const auto side = [](double pixels) { return std::clamp(int(std::lround(pixels)), 1, view3d::kMaxViewSide); };
    if (asked[0] > 0 && asked[1] > 0)
        return {asked[0], asked[1]};
    if (asked[0] > 0)
        return {asked[0], side(asked[0] * ratio)};
    if (asked[1] > 0)
        return {side(asked[1] / ratio), asked[1]};
    return {side(window.width * frame.width * scale), side(window.height * frame.height * scale)};
}

class RenderSplatKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<SplatPhoto> viewed = splatPhoto(context);
        if (!viewed)
            return viewed.errors();

        std::string problem;
        const splats::Cloud saved = splats::read(QFile::encodeName(viewed->path).toStdString(), &problem);
        if (!problem.empty())
            return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("splat"), QString::fromStdString(problem));

        const view3d::FrameSize size = outputSize(context, viewed->window, viewed->frame);
        const view3d::Camera camera = cameraOf(context);
        const splats::Frame drawn = renderCancellable(splats::upright(saved, viewed->pose.yaw, viewed->pose.distance),
                                                      view3d::windowed(viewed->photo, viewed->window), camera,
                                                      size.width, size.height, context.cancelled);
        if (context.cancelled && context.cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("Render Splat was cancelled."));
        if (!drawn.error.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(drawn.error));
        Result<Values> values = splatViewOutputs(drawn);
        if (!values)
            return values;
        const Result<Value> numbers = writeCameraValue(context.workDir, camera, viewed->window);
        if (!numbers)
            return numbers.errors();
        // The splat goes on as it came (its face is the viewport the camera is moved in), and the camera it was drawn with beside it.
        values->insert(QStringLiteral("splat"), context.input(QStringLiteral("splat")));
        values->insert(QStringLiteral("camera"), numbers.value());
        return values;
    }

    PictureSizes outputSizes(const NodeContext &context) const override {
        // Known before a run only when both sides are asked for: the photo's size is in the splat's pose, which a run makes.
        const int width = toInt(context.input(QStringLiteral("width"))), height = toInt(context.input(QStringLiteral("height")));
        if (!(width > 0 && height > 0))
            return {};
        const QSize made(width, height);
        return {{QStringLiteral("view"), made}, {QStringLiteral("mask"), made}};
    }
};

} // namespace

void addRenderSplatKernels(Kernels &kernels) { kernels.add("fugue/render-splat", std::make_shared<RenderSplatKernel>()); }

} // namespace fugue::nodes
