#pragma once

// The camera of a 3D view (spec 14.6): where a point cloud made from one photo is seen from, as the plain
// numbers a node keeps as its inputs, and the one implementation of what they mean. The viewport on the node's
// face (canvas/point_cloud_item.h, canvas/view_orbit.h) and the node's own render both call it, so the face shows
// what the render will draw. Plain numbers: no Qt, no GPU.
//
// Axes are the photo's camera's, OpenCV's: x right, y down, z forward, the photo's camera at the origin. The
// cloud's units are whatever its depth model gave (VGGT's are not metres), so every length here is in pivot
// depths: the depth of the middle of the picture, which the cloud's maker measures and stores with it.
//
// The view's numbers are relative to the photo: all of them at their neutral value (Camera{}) is the photo's own
// camera, so the view is the photo.

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace fugue::view3d {

// The photo's camera: a pinhole at the origin looking down +z, and the depth the orbit turns around.
// A pixel (u, v) is a pixel centre in OpenCV's convention: pixel i covers [i - 0.5, i + 0.5], the picture
// [-0.5, width - 0.5].
struct Source {
    int width = 0;
    int height = 0;
    double fx = 0; // focal lengths, in pixels of this size
    double fy = 0;
    double cx = 0; // principal point, in pixels
    double cy = 0;
    double pivot = 1; // the depth of the middle of the picture (> 0): the orbit's centre is (0, 0, pivot)
    // Photo pixels between neighbouring points: 1 for a point a pixel, more for a cloud made on a coarser grid (the
    // helper's VGGT cloud is 518 points on the longer side); points are drawn this much bigger. Not in the file:
    // points::read works it out from the count.
    double spacing = 1;
    // Degrees the photo's camera looked down at the pivot, in a world kept level (a Gaussian splat's, 14.7): every
    // Camera's elevation is counted from it, so Camera{} is the photo's camera. 0 for a cloud.
    double pitch = 0;
    bool valid() const { return width > 0 && height > 0 && fx > 0 && fy > 0 && pivot > 0; }
};

// The view, as the node's inputs keep it. Degrees and pivot depths.
struct Camera {
    double azimuth = 0;   // + moves the camera to its own right around the target (Camera Move's sign)
    double elevation = 0; // + raises the camera, looking down at the target
    double roll = 0;      // + turns the camera clockwise about its view axis (the picture turns the other way)
    double distance = 1;  // from the target; 1 is where the photo was taken
    double targetX = 0;   // the target's offset from the pivot: + right,
    double targetY = 0;   //   + up,
    double targetZ = 0;   //   + away from the photo's camera
    double lens = 1;      // the focal length over the photo's: 2 is twice as long (a narrower view)
    bool operator==(const Camera &o) const {
        return azimuth == o.azimuth && elevation == o.elevation && roll == o.roll && distance == o.distance
               && targetX == o.targetX && targetY == o.targetY && targetZ == o.targetZ && lens == o.lens;
    }
    bool operator!=(const Camera &o) const { return !(*this == o); }
};

// How the view is drawn, the same on the face and in the render: a point's square is pointSize() times this (it
// closes the cracks a moved view opens between neighbours), and only points nearer than kFar and further than kNear
// pivot depths in front of the camera are drawn (a point at the camera's own place says nothing; further is the sky).
constexpr double kPointScale = 1.15;
constexpr double kNear = 0.02;
constexpr double kFar = 200;

// The range each number may take (the node's input limits); azimuth and roll also wrap into (-180, 180].
struct Limits {
    double minAzimuth = -180, maxAzimuth = 180;
    double minElevation = -90, maxElevation = 90;
    double minRoll = -180, maxRoll = 180;
    double minDistance = 0.05, maxDistance = 20;
    double minTarget = -10, maxTarget = 10;
    double minLens = 0.2, maxLens = 5;
};

// The one rule that turns the node's declared ranges (the manifest's `min` and `max` of each camera input) into Limits, for the face and the
// kernels alike, so a number stored outside them is held to the same view on the face and in a run. `range(name)` is the range of the
// input `name` ("azimuth", "elevation", "roll", "distance", "target_x" for all three targets, "lens"), none when the node has no such
// input, or a range that is not two ordered finite numbers: that one keeps its default. The distance and the lens never reach 0.
Limits limitsFrom(const std::function<std::optional<std::pair<double, double>>(const std::string &name)> &range);

using Vec3 = std::array<double, 3>;
using Mat3 = std::array<std::array<double, 3>, 3>; // [row][column]

// Where the camera is: its rotation camera-to-world (the columns are its right, down and forward axes in the
// photo's axes) and its centre.
struct Pose {
    Mat3 rotation{};
    Vec3 centre{};
};

// The pinhole the view renders with: the photo's size and principal point, its focal lengths times lens.
struct Intrinsics {
    int width = 0;
    int height = 0;
    double fx = 0, fy = 0, cx = 0, cy = 0;
};

// The shape of the view (the node's `aspect`): "photo", "<w>:<h>" or "custom" (width x height pixels as given).
// A view has about as many pixels as the photo, at most kMaxViewPixels (an edit model works near a megapixel):
// "photo" is the photo's size scaled down to that; a ratio has its sides rounded to the nearest multiple of
// kViewMultiple (the longer one first, the shorter one from it), what the image models' latents step in, so no
// model resizes it again; custom is the size asked for, each side held in kMinViewSide..kMaxViewSide.
constexpr double kMaxViewPixels = 1e6;
constexpr int kViewMultiple = 16;
constexpr int kMinViewSide = 64;
constexpr int kMaxViewSide = 4096;
struct FrameShape {
    std::string aspect = "photo";
    int width = 0; // custom only
    int height = 0;
};
struct FrameSize {
    int width = 0;
    int height = 0;
    bool operator==(const FrameSize &o) const { return width == o.width && height == o.height; }
};
// Nothing for a shape that is none of these, or a photo with no size.
std::optional<FrameSize> frameSize(int photoWidth, int photoHeight, const FrameShape &shape);
// The photo's camera seen through a frame of `size`: the whole photo, centred, as large as fits in it (it fills the
// frame's width or height; the rest of the frame shows more of the scene). The pivot and the axes stay, so a Camera means the
// same in every frame. What comes back is a Source in the frame's pixels: every function here takes it as it takes the
// photo's (only unproject, of the photo's own pixels, must not). A frame of the photo's own shape is the photo's camera as it is.
Source framed(const Source &photo, const FrameShape &shape);

// A part of the frame, as fractions of its width and height from its top left corner (the whole frame is {0, 0, 1, 1}).
struct Window {
    double x = 0, y = 0, width = 1, height = 1;
    bool whole() const { return x == 0 && y == 0 && width == 1 && height == 1; }
};
// The frame's pinhole moved so that `window` of the frame fills a frame of the same size: the focal lengths over the
// window's fractions, the principal point shifted to the window's corner. A render of it at any size draws the window at
// that size, each pixel its own, where a crop of the whole frame's render has the window's few pixels. The whole frame is
// returned as it is. `frame` is a Source of the frame (its size is the frame's); the window's fractions must be above 0.
Source windowed(const Source &frame, const Window &window);

// R = Ry(-azimuth) Rx(elevation) Rz(roll), with Ry(a) = [[cos a, 0, sin a], [0, 1, 0], [-sin a, 0, cos a]],
// Rx(e) = [[1, 0, 0], [0, cos e, sin e], [0, -sin e, cos e]], Rz(r) = [[cos r, -sin r, 0], [sin r, cos r, 0], [0, 0, 1]].
// target T = (targetX, -targetY, 1 + targetZ) * pivot; centre C = T - R (0, 0, distance * pivot).
Pose pose(const Camera &camera, const Source &source);
Intrinsics intrinsics(const Camera &camera, const Source &source);
Vec3 target(const Camera &camera, const Source &source);

// A point of the photo's axes in the view: (u, v) its pixel and z its depth in front of the camera
// (Xc = R^T (X - C); u = fx Xc.x / Xc.z + cx; v = fy Xc.y / Xc.z + cy). Nothing when it is not in front (z <= 0).
struct Projected {
    double u = 0, v = 0, z = 0;
};
std::optional<Projected> project(const Pose &pose, const Intrinsics &view, const Vec3 &point);
// The point of the photo at pixel (u, v) and depth z: what a cloud's maker computes per pixel.
Vec3 unproject(const Source &source, double u, double v, double z);

// The 4 x 4 clip matrix (row-major, column vectors: clip = M (X, 1)) that draws the view's whole frame in a
// target of any size, in OpenGL's conventions (y up, depth -1 at `near` and 1 at `far`); a GPU API's own
// correction (QRhi::clipSpaceCorrMatrix) goes on top. x_ndc = 2 (u + 0.5) / width - 1, y_ndc = 1 - 2 (v + 0.5) / height.
std::array<double, 16> clipMatrix(const Camera &camera, const Source &source, double near, double far);

// What a point drawn as a square must measure on screen to cover the photo's pixels it came from (Source::spacing of
// them a side), for a point at source depth `sourceZ` seen at view depth `viewZ`, in pixels of a frame `frameWidth`
// pixels wide.
double pointSize(const Camera &camera, const Source &source, double sourceZ, double viewZ, double frameWidth);

// `limits` with the elevation narrowed to what `source` can show: its pitch counts into the elevation, which stops at
// straight up and down, so numbers beyond that would all draw the same picture. The viewport's drags and keys stop there.
Limits reachable(Limits limits, const Source &source);

// Azimuth and roll wrapped into (-180, 180], then every number held inside the limits.
Camera clamped(const Camera &camera, const Limits &limits);

// Navigation (spec 14.6, the viewport's bindings). Each takes the camera a gesture started from and the whole
// offset of the gesture, never a step, so going past a limit and back returns where the pointer is. Pixels are
// the viewport's, `frameWidth` the width the view's frame takes on screen; the results are clamped.
// Orbit: the scene turns with the pointer (Blender's turntable): right moves the camera to its left, down raises it.
Camera orbited(const Camera &from, double dx, double dy, double degreesPerPixel, const Limits &limits);
// Pan: the target moves in the view's plane so the scene at the target's depth follows the pointer exactly.
Camera panned(const Camera &from, const Source &source, double dx, double dy, double frameWidth, const Limits &limits);
// Zoom: the distance scaled by `factor` (below 1 comes closer); the target stays.
Camera zoomed(const Camera &from, double factor, const Limits &limits);
// Dolly: the target and the camera move together along the view's forward axis by `amount` times the distance
// (the old viewer's W and S, Blender's Shift+Ctrl+drag). Strafe: the same along the right and up axes.
Camera dollied(const Camera &from, const Source &source, double amount, const Limits &limits);
Camera strafed(const Camera &from, const Source &source, double right, double up, const Limits &limits);
// Turns: degrees added to azimuth, elevation and roll.
Camera turned(const Camera &from, double azimuth, double elevation, double roll, const Limits &limits);

// The six views of Blender's numpad, around the same target and distance, roll level: front is the photo's side. The
// side views are level and Top and Bottom straight down and up in the world, whatever the photo's pitch.
enum class Side { Front, Back, Right, Left, Top, Bottom };
Camera facing(const Camera &from, const Source &source, Side side, const Limits &limits);

// One step of a smooth move from `from` toward `to` (the old viewer's damping, Blender's Smooth View): `t` of the
// way, azimuth and roll the short way round. True in `done` when it is close enough to stop on `to`.
Camera smoothed(const Camera &from, const Camera &to, double t, bool *done = nullptr);

} // namespace fugue::view3d
