// image.removeobject's pure parts (helper/src/lama.h): the model's inputs from a picture and a mask, and the result laid over the picture,
// against the LaMa Fill pack's Python (lama_fill.preprocess and composite, run with Pillow 13.0.0 and NumPy 2; the expected values are in
// lama_depth_reference.h, made by gen_lama_depth_reference.py, which runs the pack's own file), the mirrored margin, and the checks of the .onnx
// graph. No ONNX Runtime, no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-lama-test && ctest --test-dir build-helper-<backend> -R lama

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "lama.h"
#include "lama_depth_reference.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

constexpr int kSide = 16;

// The pictures and masks of gen_lama_depth_reference.py.
std::vector<uint8_t> picture(int width, int height, bool alpha) {
    std::vector<uint8_t> rgba(std::size_t(width) * height * 4, 255);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            uint8_t *p = &rgba[std::size_t(y * width + x) * 4];
            for (int c = 0; c < 3; ++c)
                p[c] = uint8_t((x * 37 + y * 11 + c * 80 + (x * y) % 11 * 9) % 256);
            if (alpha)
                p[3] = (x + y) % 5 ? 255 : 100;
        }
    return rgba;
}

std::vector<uint8_t> maskPlane(int width, int height) {
    std::vector<uint8_t> m(std::size_t(width) * height, 0);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            if (x >= width / 4 && x < width / 2 + 1 && y >= height / 3 && y < 2 * height / 3)
                m[std::size_t(y) * width + x] = 255;
            else if (x == width / 2 + 1)
                m[std::size_t(y) * width + x] = uint8_t(90 + y % 7 * 20);
        }
    return m;
}

std::vector<float> outputPlane(int side) {
    std::vector<float> o(std::size_t(3) * side * side);
    for (int c = 0; c < 3; ++c)
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x)
                o[(std::size_t(c) * side + y) * side + x] = float((x * 9 + y * 5 + c * 70) % 300 - 20);
    return o;
}

void againstThePack() {
    for (const lama_depth_reference::LamaCase &c : lama_depth_reference::kLama) {
        const std::string name = std::to_string(c.width) + " x " + std::to_string(c.height) + (c.alpha ? " with alpha" : "") + ", mask " +
                                 std::to_string(c.maskWidth) + " x " + std::to_string(c.maskHeight);
        const std::vector<uint8_t> rgba = picture(c.width, c.height, c.alpha);
        const std::vector<uint8_t> maskAtPicture = lamaMaskAtPicture(maskPlane(c.maskWidth, c.maskHeight), c.maskWidth, c.maskHeight, c.width, c.height);
        const LamaInput in = lamaInput(rgba.data(), maskAtPicture, c.width, c.height, kSide);
        bool image = in.image.size() == c.image.size();
        for (std::size_t i = 0; image && i < c.image.size(); ++i)
            image = std::nearbyint(in.image[i] * 255.0f) == float(c.image[i]) && in.image[i] == float(c.image[i]) / 255.0f;
        expect(image, "the image input, " + name);
        bool hole = in.hole.size() == c.hole.size();
        for (std::size_t i = 0; hole && i < c.hole.size(); ++i)
            hole = in.hole[i] == float(c.hole[i]);
        expect(hole, "the hole input, " + name);
        expect(in.left == c.box[0] && in.top == c.box[1] && in.right == c.box[2] && in.bottom == c.box[3], "the picture's box in the square, " + name);
        const std::vector<float> output = outputPlane(kSide);
        const std::vector<uint8_t> mixed = lamaComposite(rgba.data(), maskAtPicture, c.width, c.height, output.data(), kSide, in);
        bool same = mixed.size() == c.composite.size();
        std::size_t differs = 0;
        for (std::size_t i = 0; same && i < mixed.size(); ++i)
            differs += mixed[i] != c.composite[i];
        expect(same && differs == 0, "the picture with the fill laid over it, " + name + (differs ? " (" + std::to_string(differs) + " bytes differ)" : ""));
    }
}

void helpers() {
    // numpy's symmetric pad: the edge pixel is repeated, then the picture mirrors, over and over.
    const std::vector<int> want{1, 0, 0, 1, 2, 2, 1, 0, 0, 1};
    bool ok = true;
    for (int i = -2; i < 8; ++i)
        ok = ok && symmetricIndex(i, 3) == want[std::size_t(i + 2)];
    expect(ok, "the symmetric index of a side of 3, from -2 to 7");
    // Pillow's convert("L"): white and black stay, a colour is the weighted mix.
    const uint8_t px[] = {255, 255, 255, 255, 0, 0, 0, 255, 0, 255, 0, 255, 255, 0, 0, 255, 100, 150, 200, 255};
    const std::vector<uint8_t> gray = grayOf(px, 5);
    expect(gray == std::vector<uint8_t>{255, 0, 150, 76, 141}, "the gray of white, black, green, red and a colour (Pillow's values)");
    expect(!lamaMaskHasHole(std::vector<uint8_t>(9, 0)) && lamaMaskHasHole(std::vector<uint8_t>{0, 0, 1}), "an empty mask has no hole");
    expect(lamaImageError("mask", 8, 8).empty() && lamaImageError("mask", 0, 8) == "the mask is empty" &&
               lamaImageError("picture", 20000, 8).find("at most 16384") != std::string::npos,
           "a picture's size is judged from its header");
}

OnnxGraph graphOf(int imageElem = 1, std::vector<int64_t> imageDims = {1, 3, 512, 512}, std::vector<int64_t> maskDims = {1, 1, 512, 512}, int outElem = 1) {
    OnnxGraph g;
    g.ok = true;
    g.inputs = {OnnxValue{"image", imageElem, imageDims}, OnnxValue{"mask", 1, maskDims}};
    g.outputs = {OnnxValue{"output", outElem, {1, 3, 512, 512}}};
    return g;
}

void graphs() {
    expect(lamaGraphError(graphOf()).empty(), "a float image [1, 3, 512, 512] with its mask is accepted");
    expect(lamaGraphError(graphOf(1, {-1, 3, -1, -1}, {-1, 1, -1, -1})).empty(), "dynamic sides are accepted");
    expect(lamaGraphError(graphOf(1, {1, 4, 512, 512})).find("first input") != std::string::npos, "four image channels are refused");
    expect(lamaGraphError(graphOf(1, {1, 3, 512, 512}, {1, 3, 512, 512})).find("second input") != std::string::npos, "a three-channel mask is refused");
    expect(lamaGraphError(graphOf(10)).find("first input") != std::string::npos, "a float16 image is refused (the pack feeds float32)");
    expect(lamaGraphError(graphOf(1, {1, 3, 8, 8})).find("first input") != std::string::npos, "a side under 32 is refused");
    expect(lamaGraphError(graphOf(1, {1, 3, 512, 512}, {1, 1, 512, 512}, 7)).find("is not float") != std::string::npos, "an integer output is refused");
    OnnxGraph one = graphOf();
    one.inputs.pop_back();
    expect(lamaGraphError(one).find("takes 1 inputs") != std::string::npos, "one input is refused");
    expect(lamaGraphError(OnnxGraph{}).find("not an ONNX model") != std::string::npos, "a file with no graph is refused");
    expect(lamaSide(graphOf(1, {1, 3, 256, 256})) == 256 && lamaSide(graphOf(1, {1, 3, 256, 320})) == 512 && lamaSide(graphOf(1, {-1, 3, -1, -1})) == 512,
           "the side is the graph's square, else 512");
}

} // namespace

int main() {
    againstThePack();
    helpers();
    graphs();
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
