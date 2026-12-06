// One CPU run of ONNX Runtime through the code image.removeobject uses (helper/src/lama_run.h, onnx_image.h, lama.h): the stand-in graph of the
// LaMa Fill pack's tests (test/fixtures/tiny-lama.onnx: image [1, 3, 64, 64] and mask [1, 1, 64, 64] to the picture inverted, 0..255) is read for
// its inputs and outputs, accepted by lamaGraphError, fed a picture and a hole, and its output laid over the picture. Built only where
// ONNX Runtime's headers and library are found; a library that does not start is a skip.
// Run: cmake --build build-helper-<backend> --target fugue-helper-onnx-lama-test && ctest --test-dir build-helper-<backend> -R onnx-lama

#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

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
    if (argc < 2) {
        std::printf("usage: onnx-lama-test tiny-lama.onnx\n");
        return 2;
    }
    const std::filesystem::path lamaModel = argv[1];
    const OnnxGraph lama = readGraph(lamaModel);
    expect(lama.ok && lamaGraphError(lama).empty() && lamaSide(lama) == 64, "the stand-in LaMa graph is a LaMa-shaped graph at 64");
    if (failures)
        return 1;

    std::unique_ptr<Ort::Session> lamaSession;
    try {
        lamaSession = open(lamaModel);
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

    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
