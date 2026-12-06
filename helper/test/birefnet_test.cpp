// image.removebg's pure parts (helper/src/birefnet.h): Pillow's bilinear resize on bytes and on a plane of floats, the model's input
// and the mask from its logits against the Remove Background pack's Python (onnx_node.image_tensor and remove_background.postprocess,
// run with Pillow 13.0.0 and NumPy 2.5.5; the expected values are copied here), and the checks of the .onnx graph. No ONNX Runtime,
// no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-birefnet-test && ctest --test-dir build-helper-<backend> -R birefnet

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "birefnet.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

bool nearAll(const std::vector<float> &got, const std::vector<float> &want, double tolerance) {
    if (got.size() != want.size())
        return false;
    for (std::size_t i = 0; i < got.size(); ++i)
        if (std::fabs(double(got[i]) - double(want[i])) > tolerance * std::max(1.0, std::fabs(double(want[i]))))
            return false;
    return true;
}

// The 7 x 5 RGB picture of the reference script.
std::vector<uint8_t> rgb75() {
    std::vector<uint8_t> rgb(7 * 5 * 3);
    for (int y = 0; y < 5; ++y)
        for (int x = 0; x < 7; ++x) {
            uint8_t *p = &rgb[std::size_t(y * 7 + x) * 3];
            p[0] = uint8_t((x * 37 + y * 11) % 256);
            p[1] = uint8_t((x * 5 + y * 51) % 256);
            p[2] = uint8_t((200 - x * 23 + y * 9) % 256);
        }
    return rgb;
}

// The 6 x 4 RGBA picture of the reference script: a transparent left column and a half-transparent one.
std::vector<uint8_t> rgba64() {
    std::vector<uint8_t> small(6 * 4 * 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 6; ++x) {
            uint8_t *p = &small[std::size_t(y * 6 + x) * 4];
            p[0] = uint8_t(x * 40 + y * 7);
            p[1] = uint8_t(x * 13 + y * 60);
            p[2] = uint8_t(200 - x * 20);
            p[3] = x == 0 ? 0 : x == 1 ? 90 : 255;
        }
    return small;
}

// The 5 x 4 logits of the reference script, two of them far outside the clip.
std::vector<float> logits54() {
    std::vector<float> lg(5 * 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            lg[std::size_t(y * 5 + x)] = float((x * 7 + y * 13) % 11 - 5) * 1.3f;
    lg[0] = 80.0f;
    lg[3 * 5 + 4] = -90.0f;
    return lg;
}

void bilinearBytes() {
    const std::vector<uint8_t> rgb = rgb75();
    expect(resizeBilinear(rgb.data(), 7, 5, 4, 3) ==
               std::vector<uint8_t>{24, 25, 192, 82, 32, 156, 150, 42, 114, 208, 49, 78, 41, 105, 206, 99, 112, 170, 167, 122, 128, 225, 129, 92, 58, 185, 220, 116, 192, 184, 184, 202, 142, 166, 209, 106},
           "bilinear 7 x 5 down to 4 x 3 gives Pillow's bytes");
    expect(resizeBilinear(rgb.data(), 7, 5, 7, 3) ==
               std::vector<uint8_t>{5, 22, 204, 42, 27, 181, 79, 32, 158, 116, 37, 135, 153, 42, 112, 190, 47, 89, 227, 52, 66, 22, 102, 218, 59, 107, 195, 96, 112, 172, 133, 117, 149, 170, 122, 126, 207, 127, 103, 244, 132, 80, 39, 182, 232, 76, 187, 209, 113, 192, 186, 150, 197, 163, 187, 202, 140, 224, 207, 117, 115, 212, 94},
           "one side only (7 x 3) gives Pillow's bytes");
    const std::vector<uint8_t> up = resizeBilinear(rgb.data(), 7, 5, 11, 9);
    expect(up.size() == 11 * 9 * 3 && std::vector<uint8_t>(up.begin(), up.begin() + 12) == std::vector<uint8_t>{0, 0, 200, 17, 2, 190, 40, 5, 175, 64, 9, 160} &&
               std::vector<uint8_t>(up.end() - 12, up.end()) == std::vector<uint8_t>{202, 225, 138, 226, 229, 123, 110, 232, 108, 10, 234, 98},
           "up to 11 x 9 gives Pillow's first and last bytes");
}

void input() {
    const std::vector<uint8_t> rgba = rgba64();
    expect(nearAll(birefnetInput(rgba.data(), 6, 4, 3, 4),
                   {1.76941514f, -0.0800582767f, 0.125438884f, 1.08442509f, 1.78653991f, 0.03981499f, 0.279561669f, 1.2385478f, 1.80366468f, 0.142563641f,
                    0.416559666f, 1.37554586f, 1.90336132f, -0.477590978f, -0.985294104f, -0.670167983f, 2.07843137f, 0.520308197f, 0.275210202f, 0.590336204f,
                    2.25350142f, 1.50070024f, 1.53571427f, 1.85084033f, 2.46570802f, 1.35023987f, 0.565926135f, 0.0779085681f, 2.46570802f, 1.35023987f,
                    0.565926135f, 0.0779085681f, 2.46570802f, 1.35023987f, 0.565926135f, 0.0779085681f},
                   1e-6),
           "the input over white, resized, normalised: the pack's tensor");
    const std::vector<float> big = birefnetInput(rgba.data(), 6, 4, 5, 9);
    double sum = 0;
    for (const float v : big)
        sum += v;
    expect(big.size() == 3 * 5 * 9 && nearAll(std::vector<float>(big.begin(), big.begin() + 6),
                                              {2.24890828f, 1.59816766f, 0.656306207f, -0.456802845f, -0.405428588f, 0.0569397435f}, 1e-6) &&
               std::fabs(sum - 128.003089) < 1e-3,
           "an enlargement (5 x 9) matches the pack's first values and sum");
    // A fully transparent picture is white: (1 - mean) / deviation in each channel.
    const std::vector<uint8_t> clear(4 * 4 * 4, 0);
    const std::vector<float> white = birefnetInput(clear.data(), 4, 4, 8, 8);
    expect(std::fabs(white[0] - (1.0f - 0.485f) / 0.229f) < 1e-6 && std::fabs(white[64] - (1.0f - 0.456f) / 0.224f) < 1e-6 &&
               std::fabs(white[128] - (1.0f - 0.406f) / 0.225f) < 1e-6,
           "a transparent picture is white");
}

void mask() {
    const std::vector<float> lg = logits54();
    expect(birefnetMask(lg.data(), 5, 4, 9, 7, false, 0.0) ==
               std::vector<uint8_t>{255, 249, 239, 140, 18, 149, 249, 218, 200, 166, 192, 235, 160, 57, 116, 170, 200, 218, 23, 99, 227, 193, 120, 64, 45, 171, 246, 30, 62, 116, 152, 182, 86, 36, 171, 252, 65, 44, 8, 106, 239, 120, 49, 166, 236, 148, 100, 19, 112, 248, 159, 89, 90, 91, 200, 135, 27, 116, 254, 184, 113, 42, 0},
           "a soft mask enlarged to 9 x 7 is the pack's, byte for byte");
    expect(birefnetMask(lg.data(), 5, 4, 9, 7, true, 0.0) ==
               std::vector<uint8_t>{0, 6, 16, 115, 237, 106, 6, 37, 55, 89, 63, 20, 95, 198, 139, 85, 55, 37, 232, 156, 28, 62, 135, 191, 210, 84, 9, 225, 193, 139, 103, 73, 169, 219, 84, 3, 190, 211, 247, 149, 16, 135, 206, 89, 19, 107, 155, 236, 143, 7, 96, 166, 165, 164, 55, 120, 228, 139, 1, 71, 142, 212, 255},
           "inverted is the pack's");
    expect(birefnetMask(lg.data(), 5, 4, 9, 7, false, 0.5) ==
               std::vector<uint8_t>{255, 255, 255, 255, 0, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 255, 255, 255, 0, 0, 255, 255, 0, 0, 0, 255, 255, 0, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 0, 0, 255, 0, 0, 255, 255, 255, 0, 0, 0, 255, 255, 0, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 0},
           "a threshold of 0.5 gives 0 and 255 as the pack's");
    expect(birefnetMask(lg.data(), 5, 4, 9, 7, true, 0.5) ==
               std::vector<uint8_t>{0, 0, 0, 0, 255, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255, 0, 0, 0, 255, 255, 0, 0, 255, 255, 255, 0, 0, 255, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 255, 255, 0, 255, 255, 0, 0, 0, 255, 255, 255, 0, 0, 255, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 255},
           "inverted and thresholded is the pack's");
    expect(birefnetMask(lg.data(), 5, 4, 3, 2, false, 0.0) == std::vector<uint8_t>{158, 125, 179, 79, 149, 110}, "a reduction to 3 x 2 is the pack's");
    expect(birefnetMask(lg.data(), 5, 4, 5, 4, false, 0.0) ==
               std::vector<uint8_t>{255, 237, 18, 255, 200, 5, 254, 128, 1, 250, 55, 0, 237, 18, 255, 200, 5, 254, 128, 0},
           "the same size is the sigmoid alone");
    // A logit at zero is one half: rint(127.5) is 128 (half to even), as NumPy's rint.
    const float zero[4] = {0, 0, 0, 0};
    expect(birefnetMask(zero, 2, 2, 2, 2, false, 0.0) == std::vector<uint8_t>(4, 128), "a half rounds to 128");
}

OnnxGraph graphOf(int elem, std::vector<int64_t> dims, int outElem = 1) {
    OnnxGraph g;
    g.ok = true;
    g.inputs.push_back({"input_image", elem, std::move(dims)});
    g.outputs.push_back({"output_image", outElem, {1, 1, 64, 64}});
    return g;
}

void graphs() {
    expect(birefnetGraphError(graphOf(1, {1, 3, 1024, 1024})).empty(), "a float [1, 3, 1024, 1024] graph is accepted");
    expect(birefnetGraphError(graphOf(10, {-1, 3, -1, -1})).empty(), "a float16 graph with dynamic sides is accepted");
    expect(birefnetGraphError(graphOf(1, {1, 4, 1024, 1024})).find("not float images") != std::string::npos, "four channels are refused");
    expect(birefnetGraphError(graphOf(1, {1, 3, 8, 8})).find("not float images") != std::string::npos, "a side under 32 is refused");
    expect(birefnetGraphError(graphOf(7, {1, 3, 64, 64})).find("not float images") != std::string::npos, "an integer input is refused");
    expect(birefnetGraphError(graphOf(1, {1, 3, 64, 64}, 7)).find("is not float") != std::string::npos, "an integer output is refused");
    OnnxGraph two = graphOf(1, {1, 3, 64, 64});
    two.inputs.push_back({"second", 1, {1}});
    expect(birefnetGraphError(two).find("takes 2 inputs") != std::string::npos, "two inputs are refused");
    expect(birefnetGraphError(OnnxGraph{}).find("not an ONNX model") != std::string::npos, "a file with no graph is refused");
    expect(birefnetSize(graphOf(1, {1, 3, 512, 768})) == std::make_pair(512, 768), "the graph's own size is the model's (height, width)");
    expect(birefnetSize(graphOf(1, {-1, 3, -1, 768})) == std::make_pair(1024, 1024), "a dynamic side is 1024 x 1024");
    expect(birefnetImageError(0, 5).find("empty") != std::string::npos && birefnetImageError(16385, 5).find("at most 16384") != std::string::npos &&
               birefnetImageError(16384, 16384).empty(),
           "a picture's size is checked");
}

} // namespace

int main() {
    bilinearBytes();
    input();
    mask();
    graphs();
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
