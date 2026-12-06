// image.depth (Depth Anything V2, spec 8.1): what needs neither ONNX Runtime nor the engine, so it is tested on its own
// (helper/test/depth_test.cpp): the check of the .onnx file's graph, the size the picture is looked at, and the depth picture from the model's output.
//
// It follows the Depth pack's Python (examples/packs/io.github.bmaltais.fugue-depth, depth_estimate.model_size and postprocess, and
// onnx_node.image_tensor, which is birefnetInput) to the byte where the pack works on bytes and to the float where it works on floats:
//   input   the shorter side `resolution`, the aspect ratio kept, both sides a multiple of 14 (Python's round: halves to even);
//   output  the last two dimensions are the plane, resized to the picture's size with Pillow's bilinear filter on a plane of float32,
//           stretched to 0..1 from its own minimum and maximum (a flat scene is black) and rounded to 8 bits, three equal channels.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "birefnet.h" // birefnetInput: the same input (a transparent part white, bilinear, ImageNet's mean and deviation)
#include "onnx_file.h"
#include "pil_resize.h"

namespace fugue_helper {

constexpr int kDepthMultiple = 14;   // the ViT's patch size: the model takes sizes that are a multiple of it
constexpr int kDepthMinResolution = 224, kDepthMaxResolution = 2048, kDepthDefaultResolution = 832;
constexpr int kDepthMaxSide = 16384; // a picture's side at most
constexpr double kDepthChecked = 0.05, kDepthLoaded = 0.4, kDepthRan = 0.9;

inline std::string depthImageError(int width, int height) { return birefnetImageError(width, height); }

// Why the graph is not a Depth Anything export this helper can run (empty: it is): one input of float or float16 images [N, 3, H, W]
// and a float or float16 first output.
inline std::string depthGraphError(const OnnxGraph &graph) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    if (graph.inputs.size() != 1)
        return "not a Depth Anything model: it takes " + std::to_string(graph.inputs.size()) + " inputs, it takes one (the image)";
    const OnnxValue &input = graph.inputs.front();
    if ((input.elemType != 1 && input.elemType != 10) || input.dims.size() != 4 || !(input.dims[1] == -1 || input.dims[1] == 3))
        return "not a Depth Anything model: its input \"" + input.name + "\" is not float images [N, 3, H, W]";
    if (graph.outputs.empty())
        return "not a Depth Anything model: it has no output";
    if (graph.outputs.front().elemType != 1 && graph.outputs.front().elemType != 10)
        return "not a Depth Anything model: its output \"" + graph.outputs.front().name + "\" is not float";
    return {};
}

// The (height, width) the picture is given to the model at (Depth Anything V2's `lower_bound` resize).
inline std::pair<int, int> depthModelSize(int width, int height, int resolution) {
    const double scale = std::max(double(resolution) / width, double(resolution) / height);
    const auto snap = [&](double side) {
        const double snapped = std::nearbyint(side / kDepthMultiple) * kDepthMultiple;
        return snapped < resolution ? int(std::ceil(side / kDepthMultiple) * kDepthMultiple) : int(snapped);
    };
    return {snap(height * scale), snap(width * scale)};
}

// The depth picture: RGB bytes of `width` x `height`, near light. `depth` is one plane of `depthWidth` x `depthHeight`.
inline std::vector<uint8_t> depthPicture(const float *depth, int depthWidth, int depthHeight, int width, int height) {
    const std::vector<float> plane = resizeBilinearPlane(depth, depthWidth, depthHeight, width, height);
    float low = plane.empty() ? 0.0f : plane[0], high = low;
    for (const float v : plane) {
        low = std::min(low, v);
        high = std::max(high, v);
    }
    // numpy: (depth - low) / (high - low), a float32 array against Python floats (the difference taken in double).
    const float range = float(double(high) - double(low));
    std::vector<uint8_t> rgb(plane.size() * 3);
    for (std::size_t i = 0; i < plane.size(); ++i) {
        float scaled = high > low ? (plane[i] - low) / range : 0.0f;
        scaled = std::min(1.0f, std::max(0.0f, scaled));
        const uint8_t gray = uint8_t(std::nearbyint(scaled * 255.0f));
        rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = gray;
    }
    return rgb;
}

} // namespace fugue_helper
