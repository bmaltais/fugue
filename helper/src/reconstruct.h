// image.reconstruct (VGGT, spec 8.1): what needs neither ONNX Runtime nor the engine, so it is tested on its own
// (helper/test/reconstruct_test.cpp): the model's input from a picture, the camera from its pose encoding, the
// point cloud at the picture's pixel grid, the PLY file it is written as, and the check of an .onnx file's
// inputs and outputs before anything loads.
//
// The preprocessing is VGGT's `load_and_preprocess_images(mode="pad")` as akretz/vggt-onnx ships it, byte for byte:
// a transparent part is white (Pillow's alpha_composite), the longer side is resized to 518 with Pillow's bicubic
// filter (its 8-bit fixed-point resampler, pil_resize.h), the other side to the nearest multiple of 14, and the
// rest of the 518 x 518 square is white. The camera follows vggt/utils/pose_enc.py: fy = (H / 2) / tan(fov_h / 2),
// fx = (W / 2) / tan(fov_w / 2), the principal point at (W / 2, H / 2) in the pixel indices of the 518 grid, and
// the points are the depth unprojected with it (vggt/utils/geometry.py), which VGGT's authors find more accurate
// than its point head.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <istream>
#include <limits>
#include <string>
#include <vector>

#include "json.hpp"
#include "onnx_file.h"
#include "pil_resize.h"

namespace fugue_helper {

constexpr int kVggtSide = 518;   // the model's input square
constexpr int kVggtPatch = 14;   // the shorter side is a multiple of this
constexpr int kVggtMaxSide = 16384; // a picture's side at most (a bigger one is refused before the model loads)

// RGBA (8-bit, straight alpha) over opaque white, to RGB: Pillow's alpha_composite (AlphaComposite.c, 7 bits of
// precision) then convert("RGB").
inline std::vector<uint8_t> overWhite(const uint8_t *rgba, size_t pixels) {
    std::vector<uint8_t> rgb(pixels * 3);
    for (size_t i = 0; i < pixels; ++i) {
        const uint32_t a = rgba[i * 4 + 3];
        for (int ch = 0; ch < 3; ++ch) {
            const uint32_t s = rgba[i * 4 + ch];
            if (a == 255) {
                rgb[i * 3 + ch] = uint8_t(s);
                continue;
            }
            if (a == 0) {
                rgb[i * 3 + ch] = 255;
                continue;
            }
            const uint32_t outa255 = a * 255 + 255 * (255 - a);
            const uint32_t coef1 = a * 255 * 255 * (1u << 7) / outa255;
            const uint32_t coef2 = 255 * (1u << 7) - coef1;
            const uint32_t t = s * coef1 + 255 * coef2 + (0x80u << 7);
            rgb[i * 3 + ch] = uint8_t(((((t >> 8) + t) >> 8)) >> 7);
        }
    }
    return rgb;
}

// ---- the model's input ----

// Where the picture lies in the 518 x 518 square: its resized size and the white margins before it.
struct VggtGrid {
    int width = 0, height = 0; // the resized picture: the point grid
    int left = 0, top = 0;
};

// The longer side 518, the other the nearest multiple of 14 (at least 14), centred (load_fn.py, mode "pad").
inline VggtGrid vggtGrid(int width, int height) {
    VggtGrid g;
    const auto multiple = [](double side) { return std::max(kVggtPatch, int(std::nearbyint(side / kVggtPatch)) * kVggtPatch); };
    if (width >= height) {
        g.width = kVggtSide;
        g.height = multiple(height * (double(kVggtSide) / width));
    } else {
        g.height = kVggtSide;
        g.width = multiple(width * (double(kVggtSide) / height));
    }
    g.height = std::min(g.height, kVggtSide);
    g.width = std::min(g.width, kVggtSide);
    g.top = (kVggtSide - g.height) / 2;
    g.left = (kVggtSide - g.width) / 2;
    return g;
}

struct VggtInput {
    VggtGrid grid;
    std::vector<float> chw;    // [3][518][518], 0..1, white margins
    std::vector<uint8_t> rgb;  // the resized picture, grid.width x grid.height x 3: the points' colours
};

// The model's input from an RGB picture (already over white).
inline VggtInput vggtInput(const uint8_t *rgb, int width, int height) {
    VggtInput in;
    in.grid = vggtGrid(width, height);
    in.rgb = resizeBicubic(rgb, width, height, in.grid.width, in.grid.height);
    const size_t plane = size_t(kVggtSide) * kVggtSide;
    in.chw.assign(plane * 3, 1.0f);
    for (int y = 0; y < in.grid.height; ++y)
        for (int x = 0; x < in.grid.width; ++x)
            for (int ch = 0; ch < 3; ++ch)
                in.chw[ch * plane + size_t(y + in.grid.top) * kVggtSide + (x + in.grid.left)] =
                    float(in.rgb[(size_t(y) * in.grid.width + x) * 3 + ch]) / 255.0f;
    return in;
}

// ---- the camera and the points ----

// fx, fy in pixels of the 518 grid from the pose encoding [T(3), quaternion(4), fov_h, fov_w].
inline void vggtFocal(const float pose[9], double &fx, double &fy) {
    fy = (kVggtSide / 2.0) / std::tan(double(pose[7]) / 2.0);
    fx = (kVggtSide / 2.0) / std::tan(double(pose[8]) / 2.0);
}

struct PointCloud {
    int width = 0, height = 0;         // the source picture
    int gridWidth = 0, gridHeight = 0; // the points, row-major, one per pixel of the resized picture
    double fx = 0, fy = 0, cx = 0, cy = 0; // in source pixels, the centre of the top-left pixel at (0, 0)
    double depthMin = 0, depthMax = 0, depthMedian = 0;
    double pivot = 1;                  // the median depth of the middle of the picture (rows and columns 40 % to 60 %)
    size_t invalid = 0;                // points whose depth was not a finite positive number (confidence 0)
    std::vector<float> xyz;            // 3 per point
    std::vector<uint8_t> rgb;          // 3 per point
    std::vector<float> confidence;     // 1 per point
    float pose[9] = {};
};

// The points of the picture's grid, in the source camera's space (x right, y down, z forward, the model's own
// scale), from the depth and its confidence over the 518 square (row-major), and the camera of the pose encoding.
// The intrinsics are given in the source picture's pixels: a point projects with them onto the source pixel its
// grid pixel was resampled at ((j + 0.5) * width / gridWidth - 0.5).
inline PointCloud vggtPoints(const VggtInput &in, const float *depth, const float *confidence, const float pose[9], int width, int height) {
    PointCloud cloud;
    const VggtGrid &g = in.grid;
    cloud.width = width;
    cloud.height = height;
    cloud.gridWidth = g.width;
    cloud.gridHeight = g.height;
    std::copy(pose, pose + 9, cloud.pose);
    double fx = 0, fy = 0;
    vggtFocal(pose, fx, fy);
    const double cx = kVggtSide / 2.0, cy = kVggtSide / 2.0; // pixel indices of the square
    const double sx = double(width) / g.width, sy = double(height) / g.height;
    cloud.fx = fx * sx;
    cloud.fy = fy * sy;
    cloud.cx = (cx - g.left + 0.5) * sx - 0.5;
    cloud.cy = (cy - g.top + 0.5) * sy - 0.5;
    const size_t n = size_t(g.width) * g.height;
    cloud.xyz.resize(n * 3);
    cloud.rgb = in.rgb;
    cloud.confidence.resize(n);
    std::vector<float> depths;
    depths.reserve(n);
    std::vector<uint8_t> valid(n, 0);
    for (int i = 0; i < g.height; ++i)
        for (int j = 0; j < g.width; ++j) {
            const size_t p = size_t(i) * g.width + j;
            const size_t q = size_t(i + g.top) * kVggtSide + (j + g.left);
            float z = depth[q];
            float c = confidence[q];
            if (!std::isfinite(z) || z <= 0.0f) { // kept on the grid, so the points stay one per pixel
                z = 1.0f;
                c = 0.0f;
                ++cloud.invalid;
            } else {
                depths.push_back(z);
                valid[p] = 1;
            }
            if (!std::isfinite(c))
                c = 0.0f;
            const double u = j + g.left, v = i + g.top;
            cloud.xyz[p * 3] = float((u - cx) / fx * z);
            cloud.xyz[p * 3 + 1] = float((v - cy) / fy * z);
            cloud.xyz[p * 3 + 2] = z;
            cloud.confidence[p] = c;
        }
    if (!depths.empty()) {
        const auto [lo, hi] = std::minmax_element(depths.begin(), depths.end());
        cloud.depthMin = *lo;
        cloud.depthMax = *hi;
        auto mid = depths.begin() + std::ptrdiff_t(depths.size() / 2);
        std::nth_element(depths.begin(), mid, depths.end());
        cloud.depthMedian = *mid;
    }
    // The pivot the 3D view orbits around (spec 14.6): the median valid depth of the middle fifth of the grid on each axis, as the
    // 3D View pack's render took it; the whole picture's median when the middle has no valid depth.
    std::vector<float> middle;
    for (int i = int(g.height * 0.4); i < int(g.height * 0.6); ++i)
        for (int j = int(g.width * 0.4); j < int(g.width * 0.6); ++j) {
            const size_t p = size_t(i) * g.width + j;
            if (valid[p])
                middle.push_back(cloud.xyz[p * 3 + 2]);
        }
    if (!middle.empty()) {
        auto mid = middle.begin() + std::ptrdiff_t(middle.size() / 2);
        std::nth_element(middle.begin(), mid, middle.end());
        cloud.pivot = *mid;
    } else if (cloud.depthMedian > 0) {
        cloud.pivot = cloud.depthMedian;
    }
    return cloud;
}

// ---- the file ----

// The header the PLY carries on its `comment fugue ` line (one line of JSON).
inline nlohmann::json pointCloudHeader(const PointCloud &cloud, const std::string &device) {
    return {{"fugue_points", 1},
            {"model", "vggt"},
            {"width", cloud.width},
            {"height", cloud.height},
            {"grid_width", cloud.gridWidth},
            {"grid_height", cloud.gridHeight},
            {"points", cloud.confidence.size()},
            {"fx", cloud.fx},
            {"fy", cloud.fy},
            {"cx", cloud.cx},
            {"cy", cloud.cy},
            {"depth_min", cloud.depthMin},
            {"depth_max", cloud.depthMax},
            {"depth_median", cloud.depthMedian},
            {"pivot", cloud.pivot},
            {"invalid", cloud.invalid},
            {"pose_encoding", std::vector<float>(cloud.pose, cloud.pose + 9)},
            {"device", device}};
}

// A binary little-endian PLY: x, y, z (float32), red, green, blue (uint8), confidence (float32) per vertex, 19 bytes,
// in the grid's row-major order. The header starts as the `fugue/points` file of the 3D view does (spec 14.6, branch
// 3d-viewport's engine/points_file.h: `comment fugue points 1`, `comment fugue source W H fx fy cx cy`, `comment fugue
// pivot p`), then one `comment fugue reconstruct {json}` line holds pointCloudHeader; confidence is a fourth property.
inline std::string pointCloudPly(const PointCloud &cloud, const std::string &device) {
    static_assert(sizeof(float) == 4, "float32");
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the PLY is written little-endian by copying floats"
#endif
    const size_t n = cloud.confidence.size();
    char source[256];
    std::snprintf(source, sizeof source, "comment fugue source %d %d %.17g %.17g %.17g %.17g\ncomment fugue pivot %.9g\n", cloud.width,
                  cloud.height, cloud.fx, cloud.fy, cloud.cx, cloud.cy, cloud.pivot);
    std::string out = std::string("ply\nformat binary_little_endian 1.0\ncomment fugue points 1\n") + source + "comment fugue reconstruct " +
                      pointCloudHeader(cloud, device).dump() + "\nelement vertex " + std::to_string(n) +
                      "\nproperty float x\nproperty float y\nproperty float z\nproperty uchar red\nproperty uchar green\nproperty uchar blue\n"
                      "property float confidence\nend_header\n";
    const size_t start = out.size();
    out.resize(start + n * 19);
    char *p = out.data() + start;
    for (size_t i = 0; i < n; ++i, p += 19) {
        std::memcpy(p, &cloud.xyz[i * 3], 12);
        std::memcpy(p + 12, &cloud.rgb[i * 3], 3);
        std::memcpy(p + 15, &cloud.confidence[i], 4);
    }
    return out;
}

// Why the graph is not a VGGT export this helper can run (empty: it is): one input of float or float16 images
// [N, 3, 518, 518] (N, and the sides when named, may be dynamic), and the outputs pose_enc, depth and depth_conf in
// float or float16.
inline std::string vggtGraphError(const OnnxGraph &graph) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    if (graph.inputs.size() != 1)
        return "not a VGGT model: it takes " + std::to_string(graph.inputs.size()) + " inputs, VGGT takes one (the images)";
    const OnnxValue &input = graph.inputs.front();
    const auto side = [](int64_t d) { return d == -1 || d == kVggtSide; };
    if ((input.elemType != 1 && input.elemType != 10) || input.dims.size() != 4 || !(input.dims[1] == -1 || input.dims[1] == 3) ||
        !side(input.dims[2]) || !side(input.dims[3]))
        return "not a VGGT model: its input \"" + input.name + "\" is not float images [N, 3, 518, 518]";
    std::vector<std::string> missing;
    for (const char *name : {"pose_enc", "depth", "depth_conf"}) {
        const auto found = std::find_if(graph.outputs.begin(), graph.outputs.end(), [&](const OnnxValue &v) { return v.name == name; });
        if (found == graph.outputs.end())
            missing.push_back(name);
        else if (found->elemType != 1 && found->elemType != 10)
            return std::string("not a VGGT model: its output \"") + name + "\" is not float";
    }
    if (!missing.empty()) {
        std::string list;
        for (const std::string &m : missing)
            list += (list.empty() ? "" : ", ") + m;
        return "not a VGGT model: it has no output " + list;
    }
    return {};
}

// The picture's size, refused before the model loads (empty: fine).
inline std::string reconstructImageError(int width, int height) {
    if (width < 1 || height < 1)
        return "the picture is empty";
    if (width > kVggtMaxSide || height > kVggtMaxSide)
        return "the picture is " + std::to_string(width) + " x " + std::to_string(height) + "; at most " + std::to_string(kVggtMaxSide) +
               " pixels on a side";
    return {};
}

// One bar that never goes back: checks 0 to 0.05, the session (reading the weights onto the device) to 0.7, the run to
// 0.95, writing the points to 1. ONNX Runtime reports nothing inside a load or a run.
constexpr double kReconstructChecked = 0.05, kReconstructLoaded = 0.7, kReconstructRan = 0.95;

} // namespace fugue_helper
