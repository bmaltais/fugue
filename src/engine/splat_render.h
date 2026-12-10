#pragma once

// Gaussian splats seen through the 3D View's camera (view_camera.h), drawn on the processor (spec 14.7). The GPU
// viewport must match this picture, so what a splat looks like on screen is here once: project() and the constants
// below. Plain C++17 and std::thread, no Qt.
//
// A splat of centre X (camera space Xc = R^T (X - C)), rotation Q and deviations s has the covariance
// S = Q diag(s^2) Q^T. On screen it is the 2D Gaussian of centre (fx x/z + cx, fy y/z + cy) and covariance
// J R^T S R J^T + kFilterVariance I, J = [[fx/z, 0, -fx x/z^2], [0, fy/z, -fy y/z^2]] the projection's Jacobian at the
// centre. The added variance is Mip-Splatting's 2D filter, a pixel's own footprint; the opacity is scaled by
// sqrt(det before / det after) so a splat thinner than a pixel fades instead of growing. At a pixel centre d from
// the splat's, its alpha is min(opacity exp(-d^T V^-1 d / 2), kMaxAlpha), dropped below kMinAlpha. Splats are
// composited front to back in the order of their centres' depth (equal depths: the order in the cloud), colours as
// stored (no gamma), the background behind what is left.

#include "engine/splat_file.h"
#include "engine/view_camera.h"

#include <array>
#include <atomic>
#include <optional>
#include <string>
#include <vector>

namespace fugue::splats {

constexpr double kFilterVariance = 0.1;   // pixels^2 added to a splat's covariance on screen (Mip-Splatting)
constexpr double kMinAlpha = 1.0 / 255.0; // a splat's pixel fainter than this is not drawn (3DGS)
constexpr double kMaxAlpha = 0.99;        // nor does one pixel of one splat hide everything behind it (3DGS)
// The Jacobian is taken no further off the axis than this times the frame's half width (3DGS): the linear
// approximation of a splat far outside the picture and near the camera would smear it across the picture.
constexpr double kJacobianLimit = 1.3;
// A pixel whose remaining transparency is below this takes no more splats: under an eighth of an 8-bit step.
constexpr double kOpaque = 1.0 / 2048.0;
// The most pixel visits a render makes for each pixel of the frame (a frame under 256 wide counts as 256), so that no
// cloud renders for ever. A pixel takes under 2000 splats before it is opaque; the trial's teacup and house, however close, stay under 400.
constexpr int kWorkPerPixel = 4096;

// A splat on screen: centre in pixels (pixel centres at whole numbers, as view_camera.h), covariance in pixels^2
// with the filter in it, opacity with the filter's factor, depth of its centre.
struct Projected {
    double u = 0, v = 0;
    double xx = 0, xy = 0, yy = 0;
    double opacity = 0;
    double depth = 0;
};
// Splat `i` of `cloud` (its centres in the view's world, see upright()) through `pose` and `view`. Nothing when its
// centre is nearer than `nearest` or beyond `furthest`, when no pixel of it reaches kMinAlpha, or its numbers are
// not finite. It does not look at the frame's edges.
std::optional<Projected> project(const Cloud &cloud, std::size_t i, const view3d::Pose &pose, const view3d::Intrinsics &view,
                                 double nearest, double furthest);

// The pinhole render() draws with: view3d::intrinsics of `camera` and `source`, scaled to a frame of `width` x
// `height`, pixel centres on whole numbers in both. The GPU viewport takes it for its target.
view3d::Intrinsics frameIntrinsics(const view3d::Camera &camera, const view3d::Source &source, int width, int height);

// What each splat gave to a render, for a mask over the frame (Options::mask): per splat of the cloud, in its order. A
// splat's weight at a pixel is alpha T, its alpha there and the transparency left in front of it (the weight its colour
// is added with), so the weights over the frame and the splats add up to the frame's alpha. A splat the render does not
// draw has 0 in all three.
struct Contribution {
    std::vector<float> seen;   // the sum of its weights over the pixels: what it shows of itself
    std::vector<float> inside; // the same weights each times the mask at the pixel: what of it shows inside the mask
    // What `seen` would be with nothing in front of the splat: the integral of its alpha over the plane, opacity * 2 pi
    // sqrt(det V) of its Projected, whatever is hidden behind others in the picture. It ignores the frame's edges (a splat
    // mostly outside the frame has a `seen` far under it) and the clamp at kMaxAlpha (it is a little over where the splat
    // is nearly opaque), so a ratio of seen to full says how much of a splat is shown, to within those.
    std::vector<float> full;
};

struct Frame {
    int width = 0;
    int height = 0;
    std::vector<float> rgb;   // 3 per pixel, 0..1, row-major: the splats over the background
    std::vector<float> alpha; // 1 per pixel, 0..1: how much of the pixel the splats cover (the mask)
    Contribution contribution; // filled when Options::mask is set; else empty
    std::string error;        // empty when drawn; else a sentence for a person, and rgb, alpha and contribution are empty
};

struct Options {
    std::array<float, 3> background{0, 0, 0};
    int threads = 0; // 0: one per hardware thread; the picture is the same for any number
    const std::atomic<bool> *cancelled = nullptr; // set it from another thread to stop the render (an error)
    int workPerPixel = kWorkPerPixel;
    // A value 0..1 per pixel of the frame (row-major, `width` x `height`): asks for Frame::contribution. The picture is
    // the same with or without it, and what is added up does not depend on the number of threads. A mask of another size is an error.
    const std::vector<float> *mask = nullptr;
};

// The view of `cloud` through `camera` of `source` in a frame of `width` x `height` (source pixels scaled to it, as
// view3d::render does for points). Splats between view3d::kNear and view3d::kFar pivot depths are drawn. A side over
// view3d::kMaxViewSide, too little memory, too much work and a cancel are errors (Frame::error); nothing is thrown.
Frame render(const Cloud &cloud, const view3d::Source &source, const view3d::Camera &camera, int width, int height,
             const Options &options = {});

// TripoSplat's saved frame to the view's world. TripoSplat's model has Z up; its PLY is saved through
// [[1,0,0],[0,0,-1],[0,1,0]], so in the file -y is up and (x, y, z) = (X, -Z, Y) of the model's. Its camera looks at
// the origin from distance r, yaw and pitch, at r (sin yaw cos pitch, cos yaw cos pitch, sin pitch) in the model's
// frame. The view's world is that camera's with the pitch left out (level): x right, y down, z forward, the object's
// origin at (0, 0, r). It is the file's frame turned about its y axis by 180 - yaw degrees and moved r along z, so
// the splats stay upright and azimuth is a turntable about the object's own vertical. In it, with a Source of pivot r
// and Source::pitch = pitch (degrees), which view3d::pose adds to every Camera's elevation:
//   the photo's camera is Camera{};
//   TripoSplat-Training's yaw + a, pitch + e is azimuth = -a, elevation = e.
Cloud upright(const Cloud &saved, double yawDegrees, double distance);
// The colours of the Gaussians a selection holds (`cloud.region`, 0..1) moved towards a highlight by their weight, so a person sees what was taken: what
// the Select Splat Region preview and the viewport's splat (canvas/splat_data.h) both draw. No selection: nothing changes.
void tintRegion(Cloud &cloud);
// The turn about y that upright() makes, in radians: the file's frame to the view's. The same for any distance.
double uprightTurn(double yawDegrees);

} // namespace fugue::splats
