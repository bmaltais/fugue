// Render Splat (spec 14.7): a Gaussian splat (`fugue/splat`, with the photo's fitted camera in its meta's `pose`) drawn from
// the camera the node's numbers say, through a window of the frame. The window is drawn by moving the pinhole (view3d::windowed:
// the focal lengths over the window's fractions, the principal point at its corner) and not by cutting a crop out of the whole
// frame's render, so a small window, a head, has all the output's pixels to itself. The drawing is engine/splat_render.h's,
// as Object to 3D's; with the camera at its numbers' defaults and the whole window the picture is that node's view.

#include <QFile>
#include <QJsonObject>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>

#include "engine/node_kernel.h"
#include "engine/splat_file.h"
#include "engine/splat_render.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

// The splat's pose is what the node that made it put in its meta; a splat with none has no photo to be seen from.
Error noPose() {
    return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("splat"),
                          QStringLiteral("The splat carries no camera to draw it from."),
                          QStringLiteral("Use the splat output of Object to 3D."));
}

Error badWindow() {
    return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("w"),
                          QStringLiteral("The window must have a width and a height above 0."));
}

double fraction(const NodeContext &context, const char *name, double neutral) {
    const Value value = context.input(QLatin1String(name));
    return value.isEmpty() ? neutral : value.number();
}

// The window as the inputs say it; nothing when it has no area or is not a number.
std::optional<view3d::Window> windowOf(const NodeContext &context) {
    view3d::Window window;
    window.x = fraction(context, "x", 0);
    window.y = fraction(context, "y", 0);
    window.width = fraction(context, "w", 1);
    window.height = fraction(context, "h", 1);
    if (!std::isfinite(window.x) || !std::isfinite(window.y) || !(window.width > 0 && window.width < 1e6)
        || !(window.height > 0 && window.height < 1e6))
        return std::nullopt;
    return window;
}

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

// splats::render() on a thread of its own while this one asks `cancelled` (a std::function) and tells the render, which takes a flag.
splats::Frame renderCancellable(const splats::Cloud &cloud, const view3d::Source &source, const view3d::Camera &camera, int width, int height,
                                const std::function<bool()> &cancelled) {
    std::atomic<bool> stop{false};
    splats::Options options;
    options.cancelled = &stop;
    std::future<splats::Frame> drawing = std::async(std::launch::async, [&] { return splats::render(cloud, source, camera, width, height, options); });
    while (drawing.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready)
        if (cancelled && cancelled())
            stop = true;
    return drawing.get();
}

class RenderSplatKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const QJsonObject splat = context.input(QStringLiteral("splat")).json().toObject();
        const QString path = splat.value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            return makeInputError(QStringLiteral("missing_input"), QStringLiteral("splat"), QStringLiteral("No splat is given."));
        const QJsonObject poseJson = splat.value(QStringLiteral("meta")).toObject().value(QStringLiteral("pose")).toObject();
        const splats::PhotoPose pose = photoPoseFrom(poseJson);
        const view3d::Source photo = pose.source(poseJson.value(QStringLiteral("width")).toInt(), poseJson.value(QStringLiteral("height")).toInt());
        if (!photo.valid())
            return noPose();
        const std::optional<view3d::Window> window = windowOf(context);
        if (!window)
            return badWindow();
        const std::optional<view3d::FrameSize> frame = view3d::frameSize(photo.width, photo.height, view3d::FrameShape{});
        if (!frame)
            return noPose();

        std::string problem;
        const splats::Cloud saved = splats::read(QFile::encodeName(path).toStdString(), &problem);
        if (!problem.empty())
            return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("splat"), QString::fromStdString(problem));

        const view3d::FrameSize size = outputSize(context, *window, *frame);
        const splats::Frame drawn = renderCancellable(splats::upright(saved, pose.yaw, pose.distance), view3d::windowed(photo, *window), cameraOf(context),
                                                      size.width, size.height, context.cancelled);
        if (context.cancelled && context.cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("Render Splat was cancelled."));
        if (!drawn.error.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(drawn.error));
        return splatViewOutputs(drawn);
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
