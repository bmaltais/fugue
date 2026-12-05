#pragma once

// Where a photo's camera was, for the splat made of it (spec 14.7). TripoSplat predicts a direction that can be used
// and a framing that cannot: its focal length belongs to the uncropped renders it was trained on, and the model sees a
// square crop. So the framing is refitted to the photo's matte (the box of the render's silhouette on the box of the
// matte's) and the pose searched a little around the prediction, scored by the silhouettes' overlap and the colours.
// Renders on the processor (splat_render.h); plain C++17, no Qt.

#include "engine/splat_file.h"
#include "engine/view_camera.h"

#include <array>
#include <functional>
#include <string>
#include <vector>

namespace fugue::splats {

// The camera the model predicted, from the splat file's `comment fugue splat {json}` line.
struct PredictedCamera {
    double yaw = 0, pitch = 0; // degrees, TripoSplat's (upright())
    double distance = 0;       // from the object's origin (> 0)
    double fov = 0;            // degrees, of a square render of the crop (> 0)
    std::array<double, 4> crop{}; // x0, y0, x1, y1: the square the model saw, in the photo's pixels
};

// The photo with its matte, row-major: `rgb` 3 per pixel and `alpha` 1 per pixel, 0..1 (alpha over 0.5 is the object).
struct Matte {
    int width = 0, height = 0;
    std::vector<float> rgb, alpha;
};

// The camera that lays the splat over the photo: upright(cloud, yaw, distance) seen through a Source of the photo's
// size with this focal length and principal point (pixels), `distance` as its pivot and `pitch` as its pitch.
struct PhotoPose {
    double yaw = 0, pitch = 0, distance = 0;
    double fx = 0, cx = 0, cy = 0;
    double iou = 0; // of the render's silhouette and the matte, at the search's size
    view3d::Source source(int width, int height) const {
        view3d::Source s{width, height, fx, fx, cx, cy, distance};
        s.pitch = pitch;
        return s;
    }
};

// The side in pixels of the square the search renders: the object and an eighth of its size around it.
constexpr int kPoseSearchSide = 256;

// The pose of `saved` (the file's own frame) that fits `matte`. With no object in the matte, or a render that shows
// nothing, or after a cancel: the prediction as it is, its framing the crop's, and iou 0. `cancelled` (may be empty)
// is asked on this thread before each of the search's renders; once true the search ends.
PhotoPose fitPhotoPose(const Cloud &saved, const PredictedCamera &predicted, const Matte &matte,
                       const std::function<bool()> &cancelled = {});

// The comment lines of a splat file's header (without "comment "); empty when it cannot be read.
std::vector<std::string> headerComments(const std::string &path);

} // namespace fugue::splats
