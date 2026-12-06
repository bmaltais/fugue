// One CPU run of ONNX Runtime through the code image.removeobject and image.depth use (helper/src/lama_run.h, onnx_image.h, lama.h, depth.h):
// the stand-in graphs of the LaMa Fill and Depth packs' tests (test/fixtures/tiny-lama.onnx: image [1, 3, 64, 64] and mask [1, 1, 64, 64] to the
// picture inverted, 0..255; test/fixtures/tiny-depth.onnx: pixel_values [1, 3, h, w] to predicted_depth [1, h, w], the mean of the channels)
// are read for their inputs and outputs, accepted by their checks, fed a picture, and their outputs made into the result. Built only where
// ONNX Runtime's headers and library are found; a library that does not start is a skip.
// Run: cmake --build build-helper-<backend> --target fugue-helper-onnx-lama-depth-test && ctest --test-dir build-helper-<backend> -R onnx-lama-depth

#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "depth.h"
#include "lama.h"
#include "lama_run.h"
#include "onnx_image.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

OnnxGraph readGraph(const std::filesystem::path &model) {
    std::ifstream in(model, std::ios::binary);
    return readOnnxGraph(in, std::filesystem::file_size(model));
}

std::unique_ptr<Ort::Session> open(const std::filesystem::path &model) {
    static Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "fugue-helper-test");
    Ort::SessionOptions options;
    return std::make_unique<Ort::Session>(env, model.c_str(), options);
}

// A 40 x 30 picture: a bright square on black.
std::vector<uint8_t> square() {
    std::vector<uint8_t> rgba(40 * 30 * 4, 255);
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            const bool inside = x >= 10 && x < 30 && y >= 8 && y < 22;
            uint8_t *p = &rgba[std::size_t(y * 40 + x) * 4];
            p[0] = p[1] = p[2] = inside ? 255 : 0;
        }
    return rgba;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: onnx-lama-depth-test tiny-lama.onnx tiny-depth.onnx\n");
        return 2;
    }
    const std::filesystem::path lamaModel = argv[1], depthModel = argv[2];
    const OnnxGraph lama = readGraph(lamaModel), depth = readGraph(depthModel);
    expect(lama.ok && lamaGraphError(lama).empty() && lamaSide(lama) == 64, "the stand-in LaMa graph is a LaMa-shaped graph at 64");
    expect(depth.ok && depthGraphError(depth).empty(), "the stand-in depth graph is a Depth Anything-shaped graph");
    if (failures)
        return 1;

    std::unique_ptr<Ort::Session> lamaSession, depthSession;
    try {
        lamaSession = open(lamaModel);
        depthSession = open(depthModel);
    } catch (const Ort::Exception &e) {
        std::printf("skip: ONNX Runtime does not start here: %s\n", e.what());
        return 0;
    }
    Ort::RunOptions run;
    const std::vector<uint8_t> rgba = square();

    // LaMa: the model gives the picture inverted, so a masked pixel comes out inverted and the others as they were.
    std::vector<uint8_t> hole(40 * 30, 0);
    for (int y = 12; y < 18; ++y)
        for (int x = 15; x < 25; ++x)
            hole[std::size_t(y * 40 + x)] = 255;
    LamaInput input = lamaInput(rgba.data(), hole, 40, 30, 64);
    const OnnxImageOutput filled = runLama(*lamaSession, lama, input, 64, run);
    expect(filled.shape == std::vector<int64_t>{1, 3, 64, 64}, "the LaMa output is [1, 3, 64, 64]");
    const std::vector<uint8_t> mixed = lamaComposite(rgba.data(), hole, 40, 30, filled.values.data(), 64, input);
    const auto at = [&](int x, int y) { return mixed[std::size_t(y * 40 + x) * 3]; };
    expect(at(20, 15) < 30 && at(2, 2) == 0 && at(20, 10) == 255 && at(35, 25) == 0, "only the masked part is the model's (the white square's middle comes out black)");

    // Depth: the mean of the channels, so the square is near (light) and the rest far (dark), at the picture's size.
    const auto [height, width] = depthModelSize(40, 30, 224);
    const std::vector<float> chw = birefnetInput(rgba.data(), 40, 30, height, width);
    const OnnxImageOutput out = runOnnxImage(*depthSession, depth.inputs.front().name, depth.inputs.front().elemType, chw, height, width,
                                             depth.outputs.front().name, run);
    expect(out.shape == std::vector<int64_t>{1, int64_t(height), int64_t(width)}, "the depth output is [1, h, w] at the size asked");
    const std::vector<uint8_t> picture = depthPicture(out.values.data(), width, height, 40, 30);
    expect(picture.size() == 40 * 30 * 3 && picture[std::size_t(15 * 40 + 20) * 3] > 200 && picture[0] < 60, "the depth picture is light in the square and dark outside");

    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
