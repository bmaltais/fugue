#pragma once

// What the nodes with a camera on a photo share (3D View, Object to 3D; spec 14.6): the camera numbers and the frame's
// shape, the reset of a camera set for another photo, and the photo and the model files as their helper job takes them.

#include <QJsonObject>
#include <QString>

#include <functional>
#include <optional>

#include "engine/node_kernel.h"
#include "engine/splat_pose.h"
#include "engine/splat_render.h"
#include "engine/view_camera.h"

namespace fugue::nodes {

// The photo's fitted camera as a `fugue/splat` value carries it in its meta's `pose`: what the viewport takes
// (canvas/splat_data.h's SplatSpec) and the nodes that draw the splat read back (Object to 3D, Render Splat; spec 14.7).
QJsonObject photoPoseJson(const splats::PhotoPose &pose, int width, int height);
splats::PhotoPose photoPoseFrom(const QJsonObject &pose);
// A splat's render as the nodes put it out: `view` (RGB) and `mask` (the splats' alpha). The frame must be drawn (no error).
Result<Values> splatViewOutputs(const splats::Frame &frame);

// What the nodes that draw a splat through a window (Render Splat, Select Splat Region; spec 14.7) read from their inputs: the
// `splat` file, the photo's pinhole from its meta's `pose`, the `x`, `y`, `w`, `h` window and the whole view's size.
// `missing_input` on `splat` without a path, `value_not_accepted` on it with no pose, `value_out_of_range` on `w` or `h` for a
// window of no area.
struct SplatPhoto {
    QString path;
    splats::PhotoPose pose;
    view3d::Source photo;
    view3d::Window window;
    view3d::FrameSize frame;
};
Result<SplatPhoto> splatPhoto(const NodeContext &context);
// The `fugue/camera` value (spec 14.7): the camera and the window of a view as one data value, so one camera reaches Select Splat Region and
// Add View (also from Render Splat's viewport) in one link. The numbers are one JSON object, written as the file camera.json (a data value
// is file-backed, and its hash is the numbers') and carried in the handle's `meta`, which is what withCamera reads: azimuth, elevation,
// roll, distance, target_x, target_y, target_z, lens, x, y, w, h (`cameraNumberNames()`; each one's neutral value is `neutralCamera()`, the window's whole view).
inline const QString kCameraType = QStringLiteral("fugue/camera");
QStringList cameraNumberNames();
// The numbers of the window among them (x, y, w, h): the one list of them.
const QStringList &windowInputs();
// The camera's limits: the ranges the node's manifest declares for its camera inputs (view3d::limitsFrom), the numbers the face holds the camera in.
// The one clamp of a camera number stored outside them (a hand-edited document, the CLI): cameraOf() and viewNumbers() hold it here, as the face does.
view3d::Limits cameraLimits(const NodeContext &context);
// The numbers of a view as one JSON object (cameraNumberNames()), each as `held` gives it (none: its neutral value), the camera's held in `limits`.
// What a mask painted on a view remembers it was painted at (Select Splat Region's `painted_view`, #1110), and what it is compared with.
QJsonObject viewNumbers(const std::function<std::optional<double>(const QString &)> &held, const view3d::Limits &limits);
// The same for the numbers a node runs with: call it on the context withCamera() returns, so a linked camera's numbers are the ones read.
QJsonObject viewNumbers(const NodeContext &context);
// The numbers (by name) in which two views differ by more than a hair; none when they are the same view.
QStringList viewDifference(const QJsonObject &was, const QJsonObject &now);
Result<Value> writeCameraValue(const QString &workDir, const view3d::Camera &camera, const view3d::Window &window);
// The context with a linked `camera` input laid over the node's own camera and window numbers (a number the camera lacks is its
// neutral one, not the node's own); the context itself without one. `input_invalid` on a value that is not a camera. The one place
// that says a camera input wins, for every node that has one: its kernel reads cameraOf() and splatPhoto() from what this returns.
Result<NodeContext> withCamera(const NodeContext &context);
// The camera and window numbers while a `camera` is linked (they do nothing then, so they are no part of the node's cache key); none otherwise.
QStringList unkeyedByCamera(const NodeContext &context);
// True while the `camera` input is linked and its value not known yet (under validate): the node's own numbers are not the ones used.
bool cameraPending(const NodeContext &context);

// splats::render() on a thread of its own while this one asks `cancelled` and tells the render (`options.cancelled` is set here).
splats::Frame renderCancellable(const splats::Cloud &cloud, const view3d::Source &source, const view3d::Camera &camera, int width, int height,
                                const std::function<bool()> &cancelled, splats::Options options = {});

// A camera set for another photo (`source`) does not apply: the photo is seen from its own view (the canvas resets the
// numbers to match). Nothing changes with a camera number linked, with no `source`, or with a photo of no identity.
// `source` itself never decides the picture, so it is left out of the key.
Values photoViewInputs(const NodeContext &context, const QString &type, Errors *warnings);
view3d::Camera cameraOf(const NodeContext &context);
view3d::FrameShape shapeOf(const NodeContext &context); // `aspect`, `width`, `height`
// The `view` and `mask` outputs have the frame's size, which the photo's size and the shape decide.
PictureSizes viewSizes(const NodeContext &context);
Error aspectError(const NodeContext &context);
QString photoIdentity(const NodeContext &context);
// The photo (the input `input`, "image" unless said) as a file the helper reads (stb_image): a PNG as it is, anything else written as an
// 8-bit PNG named `fileName` in the node's work folder.
Result<QString> pictureFile(const NodeContext &context, const QString &input = QStringLiteral("image"),
                            const QString &fileName = QStringLiteral("photo.png"));
// The files a catalog model needs (its companions) that are not here: model_missing on `model`.
std::optional<Error> companionMissing(const NodeContext &context, const QJsonObject &model, const QString &modelPath);
// `from` copied to `to` whole or not at all (a .part file renamed over it).
bool copyWhole(const QString &from, const QString &to);

} // namespace fugue::nodes
