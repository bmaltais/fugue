// image.removebg (BiRefNet, spec 8.1): what needs neither ONNX Runtime nor the engine, so it is tested on its own
// (helper/test/birefnet_test.cpp): the model's input from a picture, the mask from the model's logits, and the check of
// the .onnx file's inputs and outputs before anything loads.
//
// It follows the Remove Background pack's Python (examples/packs/io.github.bmaltais.fugue-remove-background,
// onnx_node.image_tensor and remove_background.postprocess) to the byte where the pack works on bytes, and to the float
// where it works on floats:
//   input   a transparent part is white (Pillow's alpha_composite), the picture is resized to the model's (height, width)
//           with Pillow's bilinear filter (8-bit, pil_resize.h), divided by 255, and ImageNet's mean and deviation are
//           applied in float32; a float16 model gets the float16 of that;
//   output  p = 1 / (1 + exp(-clip(logit, -50, 50))) in float32, resized to the picture's size with Pillow's bilinear
//           filter on a plane of float32 (mode "F"), then `threshold` (at least the threshold: 1, else 0; 0 keeps it soft)
//           and `invert` (1 - p), then rint(clip(p, 0, 1) * 255) as 8 bits.
// The pattern of an ONNX image op in the helper (one that later ops follow): this file is the pure part, no Ort types;
// onnx_image.h runs the session; main.cpp checks the request, picks the device and writes the PNG.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "onnx_file.h"
#include "pil_resize.h"
#include "reconstruct.h" // overWhite

namespace fugue_helper {

constexpr int kBirefnetSide = 1024;      // BiRefNet's training size, used when the model's input is dynamic
constexpr int kBirefnetMaxSide = 16384;  // a picture's side at most (a bigger one is refused before the model loads)
constexpr double kBirefnetChecked = 0.05, kBirefnetLoaded = 0.5, kBirefnetRan = 0.9; // the bar's steps; it never goes back

// The picture's size, refused before the model loads (empty: fine).
inline std::string birefnetImageError(int width, int height) {
    if (width < 1 || height < 1)
        return "the picture is empty";
    if (width > kBirefnetMaxSide || height > kBirefnetMaxSide)
        return "the picture is " + std::to_string(width) + " x " + std::to_string(height) + "; at most " + std::to_string(kBirefnetMaxSide) +
               " pixels on a side";
    return {};
}

// Why the graph is not a BiRefNet export this helper can run (empty: it is): one input of float or float16 images
// [N, 3, H, W] and its first output float or float16, one value a pixel ([N, 1, H, W] or [N, H, W]). H and W, when
// the graph names them, are whole numbers of at least 32.
inline std::string birefnetGraphError(const OnnxGraph &graph) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    if (graph.inputs.size() != 1)
        return "not a BiRefNet model: it takes " + std::to_string(graph.inputs.size()) + " inputs, BiRefNet takes one (the image)";
    const OnnxValue &input = graph.inputs.front();
    if ((input.elemType != 1 && input.elemType != 10) || input.dims.size() != 4 || !(input.dims[1] == -1 || input.dims[1] == 3) ||
        (input.dims[2] != -1 && input.dims[2] < 32) || (input.dims[3] != -1 && input.dims[3] < 32))
        return "not a BiRefNet model: its input \"" + input.name + "\" is not float images [N, 3, H, W]";
    if (graph.outputs.empty())
        return "not a BiRefNet model: it has no output";
    if (graph.outputs.front().elemType != 1 && graph.outputs.front().elemType != 10)
        return "not a BiRefNet model: its output \"" + graph.outputs.front().name + "\" is not float";
    return {};
}

// The (height, width) the model takes: the graph's, when both are whole numbers, else 1024 x 1024.
inline std::pair<int, int> birefnetSize(const OnnxGraph &graph) {
    if (graph.inputs.empty() || graph.inputs.front().dims.size() != 4)
        return {kBirefnetSide, kBirefnetSide};
    const OnnxValue &input = graph.inputs.front();
    if (input.dims[2] > 0 && input.dims[3] > 0)
        return {int(input.dims[2]), int(input.dims[3])};
    return {kBirefnetSide, kBirefnetSide};
}

// The model's input: [3][height][width] floats of an RGBA picture (8-bit, straight alpha), its transparent part white,
// resized to `height` x `width`, ImageNet's mean and deviation applied.
inline std::vector<float> birefnetInput(const uint8_t *rgba, int width, int height, int outHeight, int outWidth) {
    const std::vector<uint8_t> rgb = overWhite(rgba, std::size_t(width) * height);
    const std::vector<uint8_t> small = resizeBilinear(rgb.data(), width, height, outWidth, outHeight);
    static const float mean[3] = {0.485f, 0.456f, 0.406f};
    static const float deviation[3] = {0.229f, 0.224f, 0.225f};
    const std::size_t plane = std::size_t(outWidth) * outHeight;
    std::vector<float> chw(plane * 3);
    for (std::size_t i = 0; i < plane; ++i)
        for (int ch = 0; ch < 3; ++ch)
            chw[std::size_t(ch) * plane + i] = (float(small[i * 3 + std::size_t(ch)]) / 255.0f - mean[ch]) / deviation[ch];
    return chw;
}

// The model's output as an 8-bit mask of `width` x `height` (255 is the subject): `logits` is one plane of
// `logitsHeight` x `logitsWidth`. A threshold above 0 makes it 0 or 1; `invert` gives the background.
inline std::vector<uint8_t> birefnetMask(const float *logits, int logitsWidth, int logitsHeight, int width, int height, bool invert,
                                         double threshold) {
    const std::size_t n = std::size_t(logitsWidth) * logitsHeight;
    std::vector<float> probability(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float x = std::min(50.0f, std::max(-50.0f, logits[i]));
        probability[i] = 1.0f / (1.0f + std::exp(-x));
    }
    std::vector<float> plane = resizeBilinearPlane(probability.data(), logitsWidth, logitsHeight, width, height);
    const float limit = float(threshold);
    std::vector<uint8_t> mask(plane.size());
    for (std::size_t i = 0; i < plane.size(); ++i) {
        float p = plane[i];
        if (threshold > 0)
            p = p >= limit ? 1.0f : 0.0f;
        if (invert)
            p = 1.0f - p;
        p = std::min(1.0f, std::max(0.0f, p));
        mask[i] = uint8_t(std::nearbyint(p * 255.0f));
    }
    return mask;
}

} // namespace fugue_helper
