// image.depth's pure parts (helper/src/depth.h): the size the picture is looked at and the depth picture from the model's output, against the
// Depth pack's Python (depth_estimate.model_size and postprocess, run with Pillow 13.0.0 and NumPy 2; the expected values are in
// lama_depth_reference.h, made by gen_lama_depth_reference.py, which runs the pack's own file), and the checks of the .onnx graph. The model's
// input is birefnet.h's (the pack's onnx_node.image_tensor is the same function), tested in birefnet_test.cpp. No ONNX Runtime, no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-depth-test && ctest --test-dir build-helper-<backend> -R depth

#include <cstdio>
#include <string>
#include <vector>

#include "depth.h"
#include "lama_depth_reference.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

void sizes() {
    for (const lama_depth_reference::SizeCase &c : lama_depth_reference::kDepthSizes) {
        const auto [h, w] = depthModelSize(c.width, c.height, c.resolution);
        expect(h == c.outHeight && w == c.outWidth && h % 14 == 0 && w % 14 == 0,
               "the size of " + std::to_string(c.width) + " x " + std::to_string(c.height) + " at " + std::to_string(c.resolution) + " is " +
                   std::to_string(c.outHeight) + " x " + std::to_string(c.outWidth) + " (height x width)");
    }
}

void pictures() {
    for (const lama_depth_reference::DepthCase &c : lama_depth_reference::kDepth) {
        const std::vector<uint8_t> rgb = depthPicture(c.depth.data(), c.depthWidth, c.depthHeight, c.width, c.height);
        bool same = rgb.size() == c.gray.size() * 3;
        std::size_t differs = 0;
        for (std::size_t i = 0; same && i < c.gray.size(); ++i)
            for (int ch = 0; ch < 3; ++ch)
                differs += rgb[i * 3 + std::size_t(ch)] != c.gray[i];
        expect(same && differs == 0, "the depth picture of a " + std::to_string(c.depthWidth) + " x " + std::to_string(c.depthHeight) + " plane at " +
                                         std::to_string(c.width) + " x " + std::to_string(c.height) + (differs ? " (" + std::to_string(differs) + " bytes differ)" : ""));
    }
}

OnnxGraph graphOf(int elem, std::vector<int64_t> dims, int outElem = 1) {
    OnnxGraph g;
    g.ok = true;
    g.inputs = {OnnxValue{"pixel_values", elem, dims}};
    g.outputs = {OnnxValue{"predicted_depth", outElem, {-1, -1, -1}}};
    return g;
}

void graphs() {
    expect(depthGraphError(graphOf(1, {-1, 3, -1, -1})).empty(), "a float graph with dynamic sides is accepted");
    expect(depthGraphError(graphOf(10, {1, 3, 518, 518})).empty(), "a float16 graph is accepted");
    expect(depthGraphError(graphOf(1, {1, 4, -1, -1})).find("not float images") != std::string::npos, "four channels are refused");
    expect(depthGraphError(graphOf(7, {1, 3, -1, -1})).find("not float images") != std::string::npos, "an integer input is refused");
    expect(depthGraphError(graphOf(1, {1, 3, -1, -1}, 7)).find("is not float") != std::string::npos, "an integer output is refused");
    OnnxGraph two = graphOf(1, {1, 3, -1, -1});
    two.inputs.push_back(two.inputs.front());
    expect(depthGraphError(two).find("takes 2 inputs") != std::string::npos, "two inputs are refused");
    expect(depthGraphError(OnnxGraph{}).find("not an ONNX model") != std::string::npos, "a file with no graph is refused");
}

} // namespace

int main() {
    sizes();
    pictures();
    graphs();
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
