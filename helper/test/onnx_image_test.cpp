// One CPU run of ONNX Runtime through the code image.removebg uses (helper/src/onnx_image.h, birefnet.h): the stand-in graph of the
// Remove Background pack's tests (test/fixtures/tiny-birefnet.onnx: input_image [1, 3, 64, 64], output_image [1, 1, 64, 64] the mean of
// the three channels) is read for its inputs and outputs, accepted by birefnetGraphError, fed a picture made into the model's input, and its
// output made a mask. Built only where ONNX Runtime's headers and library are found; a library that does not start is a skip.
// Run: cmake --build build-helper-<backend> --target fugue-helper-onnx-image-test && ctest --test-dir build-helper-<backend> -R onnx-image

#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <filesystem>
#include <string>
#include <vector>

#include "birefnet.h"
#include "onnx_image.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::printf("usage: onnx-image-test MODEL.onnx\n");
        return 2;
    }
    const std::filesystem::path model = argv[1];
    OnnxGraph graph;
    {
        std::ifstream in(model, std::ios::binary);
        graph = readOnnxGraph(in, std::filesystem::file_size(model));
    }
    expect(graph.ok && birefnetGraphError(graph).empty(), "the stand-in graph is a BiRefNet-shaped graph");
    const auto [height, width] = birefnetSize(graph);
    expect(height == 64 && width == 64, "its size is 64 x 64");
    if (failures)
        return 1;

    // A 40 x 30 picture: a bright square on black, so the model's mean of the channels makes the square the subject.
    std::vector<uint8_t> rgba(40 * 30 * 4, 255);
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            const bool inside = x >= 10 && x < 30 && y >= 8 && y < 22;
            uint8_t *p = &rgba[std::size_t(y * 40 + x) * 4];
            p[0] = p[1] = p[2] = inside ? 255 : 0;
        }
    const std::vector<float> chw = birefnetInput(rgba.data(), 40, 30, height, width);

    std::unique_ptr<Ort::Session> session;
    try {
        static Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "fugue-helper-test");
        Ort::SessionOptions options;
        session = std::make_unique<Ort::Session>(env, model.c_str(), options);
    } catch (const Ort::Exception &e) {
        std::printf("skip: ONNX Runtime does not start here: %s\n", e.what());
        return 0;
    }
    Ort::RunOptions run;
    const OnnxImageOutput out = runOnnxImage(*session, graph.inputs.front().name, graph.inputs.front().elemType, chw, height, width,
                                             graph.outputs.front().name, run);
    expect(out.shape == std::vector<int64_t>{1, 1, 64, 64} && out.values.size() == 64 * 64, "the output is [1, 1, 64, 64]");
    bool mean = out.values.size() == chw.size() / 3;
    for (std::size_t i = 0; mean && i < out.values.size(); ++i)
        mean = std::fabs(out.values[i] - (chw[i] + chw[4096 + i] + chw[8192 + i]) / 3.0f) < 1e-5f;
    expect(mean, "each value is the mean of the three channels of the input, as the graph says");

    const std::vector<uint8_t> mask = birefnetMask(out.values.data(), 64, 64, 40, 30, false, 0.0);
    expect(mask.size() == 40 * 30 && mask[15 * 40 + 20] > 200 && mask[0] < 60, "the mask is light in the square and dark outside (the sigmoid of about +-2), at the picture's size");
    const std::vector<uint8_t> inverted = birefnetMask(out.values.data(), 64, 64, 40, 30, true, 0.0);
    expect(inverted[15 * 40 + 20] < 60 && inverted[0] > 200 && int(inverted[0]) + int(mask[0]) == 255, "inverted gives the background");

    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
