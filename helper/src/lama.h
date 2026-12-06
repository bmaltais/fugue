// image.lama (LaMa, spec 8.1): what needs neither ONNX Runtime nor the engine, so it is tested on its own (helper/test/lama_test.cpp): the
// check of the .onnx file's inputs, the model's two inputs from a picture and its mask, and the result laid over the picture.
//
// It follows the LaMa Fill pack's Python (examples/packs/io.github.bmaltais.fugue-remove-object, lama_fill.fit_square, preprocess and
// composite) to the byte where the pack works on bytes (Pillow's resize, pil_resize.h) and to the float where it works on floats:
//   input   the picture's RGB (alpha dropped), the mask as Pillow's "L" resized to the picture's size with the bilinear filter and cut at 128
//           (the hole), both mirrored out to a square (numpy's "symmetric" pad: the mirrored margin is known ground, never a hole), then
//           resized to the model's side, the picture with the bicubic filter and /255, the hole (as 0 or 255) with the bilinear filter and
//           kept where it is above 127;
//   output  RGB 0..255 clipped and rounded, resized back to the square with the bicubic filter, cut to the picture's box, and mixed with the
//           picture by the mask's own (soft) value: base * (1 - w) + filled * w in float32, rounded.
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

namespace fugue_helper {

constexpr int kLamaSide = 512;          // the export's fixed input, used when the graph does not name one
constexpr int kLamaMaxSide = 16384;     // a picture's or a mask's side at most (a bigger one is refused before the model loads)
constexpr double kLamaChecked = 0.05, kLamaLoaded = 0.4, kLamaRan = 0.9; // the bar's steps; it never goes back

// A picture's size, refused before the model loads (empty: fine). `what` is "picture" or "mask".
inline std::string lamaImageError(const char *what, int width, int height) {
    if (width < 1 || height < 1)
        return std::string("the ") + what + " is empty";
    if (width > kLamaMaxSide || height > kLamaMaxSide)
        return std::string("the ") + what + " is " + std::to_string(width) + " x " + std::to_string(height) + "; at most " +
               std::to_string(kLamaMaxSide) + " pixels on a side";
    return {};
}

// Why the graph is not a LaMa export this helper can run (empty: it is): two float inputs, the image [N, 3, H, W] first and the mask
// [N, 1, H, W] second (the pack feeds them by position), and a float or float16 first output.
inline std::string lamaGraphError(const OnnxGraph &graph) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    if (graph.inputs.size() != 2)
        return "not a LaMa model: it takes " + std::to_string(graph.inputs.size()) + " inputs, LaMa takes two (the image and the mask)";
    const OnnxValue &image = graph.inputs[0], &mask = graph.inputs[1];
    const auto shaped = [](const OnnxValue &input, int64_t channels) {
        return input.elemType == 1 && input.dims.size() == 4 && (input.dims[1] == -1 || input.dims[1] == channels) &&
               (input.dims[2] == -1 || input.dims[2] >= 32) && (input.dims[3] == -1 || input.dims[3] >= 32);
    };
    if (!shaped(image, 3))
        return "not a LaMa model: its first input \"" + image.name + "\" is not float images [N, 3, H, W]";
    if (!shaped(mask, 1))
        return "not a LaMa model: its second input \"" + mask.name + "\" is not a float mask [N, 1, H, W]";
    if (graph.outputs.empty())
        return "not a LaMa model: it has no output";
    if (graph.outputs.front().elemType != 1 && graph.outputs.front().elemType != 10)
        return "not a LaMa model: its output \"" + graph.outputs.front().name + "\" is not float";
    return {};
}

// The side the model takes: the graph's, when its first input names a square, else 512.
inline int lamaSide(const OnnxGraph &graph) {
    if (graph.inputs.empty() || graph.inputs.front().dims.size() != 4)
        return kLamaSide;
    const OnnxValue &input = graph.inputs.front();
    return input.dims[2] > 0 && input.dims[2] == input.dims[3] ? int(input.dims[2]) : kLamaSide;
}

// Pillow's convert("L") of RGBA bytes (ITU-R 601-2, 16 bits of precision; the alpha plays no part).
inline std::vector<uint8_t> grayOf(const uint8_t *rgba, std::size_t pixels) {
    std::vector<uint8_t> gray(pixels);
    for (std::size_t i = 0; i < pixels; ++i)
        gray[i] = uint8_t((uint32_t(rgba[i * 4]) * 19595u + uint32_t(rgba[i * 4 + 1]) * 38470u + uint32_t(rgba[i * 4 + 2]) * 7471u + 0x8000u) >> 16);
    return gray;
}

// Whether any pixel of the mask is not black (the pack's "empty mask").
inline bool lamaMaskHasHole(const std::vector<uint8_t> &mask) {
    return std::any_of(mask.begin(), mask.end(), [](uint8_t v) { return v != 0; });
}

// The mask (`maskWidth` x `maskHeight`, "L") as Pillow's bilinear resize to the picture's size gives it (a copy when the size is the same).
inline std::vector<uint8_t> lamaMaskAtPicture(const std::vector<uint8_t> &mask, int maskWidth, int maskHeight, int width, int height) {
    return resizeBilinearGray(mask.data(), maskWidth, maskHeight, width, height);
}

// numpy.pad(mode="symmetric") of one index along a side of `size`: the edge pixel is repeated, then the picture mirrors, with a period of 2 * size.
inline int symmetricIndex(int index, int size) {
    const int period = 2 * size;
    int j = index % period;
    if (j < 0)
        j += period;
    return j >= size ? period - 1 - j : j;
}

struct LamaInput {
    std::vector<float> image; // [3][side][side], 0..1
    std::vector<float> hole;  // [side][side], 1 is the hole
    int left = 0, top = 0, right = 0, bottom = 0; // the picture's box in the square it was mirrored out to
};

// The model's inputs from an RGBA picture (8-bit) and its hole (`mask`, the picture's size, already resized): see the top.
inline LamaInput lamaInput(const uint8_t *rgba, const std::vector<uint8_t> &mask, int width, int height, int side) {
    const int big = std::max(width, height);
    const int top = (big - height) / 2, left = (big - width) / 2;
    std::vector<uint8_t> square(std::size_t(big) * big * 3), holeSquare(std::size_t(big) * big, 0);
    for (int y = 0; y < big; ++y) {
        const int sy = big > std::min(width, height) ? symmetricIndex(y - top, height) : y;
        for (int x = 0; x < big; ++x) {
            const int sx = big > std::min(width, height) ? symmetricIndex(x - left, width) : x;
            const uint8_t *from = rgba + (std::size_t(sy) * width + sx) * 4;
            uint8_t *to = square.data() + (std::size_t(y) * big + x) * 3;
            to[0] = from[0];
            to[1] = from[1];
            to[2] = from[2];
        }
    }
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            holeSquare[std::size_t(y + top) * big + std::size_t(x + left)] = mask[std::size_t(y) * width + x] >= 128 ? 255 : 0;
    const std::vector<uint8_t> small = resizeBicubic(square.data(), big, big, side, side);
    const std::vector<uint8_t> smallHole = resizeBilinearGray(holeSquare.data(), big, big, side, side);
    LamaInput out;
    out.left = left;
    out.top = top;
    out.right = left + width;
    out.bottom = top + height;
    const std::size_t plane = std::size_t(side) * side;
    out.image.resize(plane * 3);
    for (std::size_t i = 0; i < plane; ++i)
        for (int ch = 0; ch < 3; ++ch)
            out.image[std::size_t(ch) * plane + i] = float(small[i * 3 + std::size_t(ch)]) / 255.0f;
    out.hole.resize(plane);
    for (std::size_t i = 0; i < plane; ++i)
        out.hole[i] = float(smallHole[i]) > 127.0f ? 1.0f : 0.0f;
    return out;
}

// The model's output ([3][side][side] floats, 0..255) laid over the picture where the mask is: RGB bytes of `width` x `height`.
// `mask` is the picture's size, as lamaMaskAtPicture gives it.
inline std::vector<uint8_t> lamaComposite(const uint8_t *rgba, const std::vector<uint8_t> &mask, int width, int height, const float *output,
                                          int side, const LamaInput &input) {
    const std::size_t plane = std::size_t(side) * side;
    std::vector<uint8_t> result(plane * 3);
    for (std::size_t i = 0; i < plane; ++i)
        for (int ch = 0; ch < 3; ++ch) {
            const float v = std::min(255.0f, std::max(0.0f, output[std::size_t(ch) * plane + i]));
            result[i * 3 + std::size_t(ch)] = uint8_t(std::nearbyint(v));
        }
    const int big = std::max(width, height);
    const std::vector<uint8_t> square = resizeBicubic(result.data(), side, side, big, big);
    std::vector<uint8_t> mixed(std::size_t(width) * height * 3);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const float weight = float(mask[std::size_t(y) * width + x]) / 255.0f;
            const uint8_t *filled = square.data() + (std::size_t(y + input.top) * big + std::size_t(x + input.left)) * 3;
            const uint8_t *base = rgba + (std::size_t(y) * width + x) * 4;
            for (int ch = 0; ch < 3; ++ch) {
                const float a = float(base[ch]) * (1.0f - weight);
                const float b = float(filled[ch]) * weight;
                mixed[(std::size_t(y) * width + x) * 3 + std::size_t(ch)] = uint8_t(std::nearbyint(a + b));
            }
        }
    return mixed;
}

} // namespace fugue_helper
