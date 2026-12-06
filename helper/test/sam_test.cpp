// image.segment's pure parts (helper/src/sam.h and sam_zip.h): the prompts from the node's text, the decoder's point tensors, the choice
// among the decoder's masks (weights, fill_unsure, look) and the mask from the logits against the Segment by Points or Box pack's Python
// (templates/*/packs/io.github.bmaltais/fugue-segment/segment/segment.py, run with Pillow 13.0.0 and NumPy 2.5.5; the expected values are
// copied here), the checks of the two graphs, the embeddings' cache, and the unpacking of a bundle, archives made here with the library
// the helper reads them with. No ONNX Runtime, no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-sam-test && ctest --test-dir build-helper-<backend> -R sam

#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "sam.h"
#include "sam_zip.h"

using namespace fugue_helper;
namespace fs = std::filesystem;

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

// ---- the prompts ----

std::string parse(const std::string &positive, const std::string &negative, const std::string &box, int w, int h, SamPrompts *into = nullptr) {
    SamPrompts prompts;
    const std::string why = samParsePrompts(positive, negative, box, w, h, prompts);
    if (into)
        *into = prompts;
    return why;
}

void prompts() {
    SamPrompts p;
    expect(parse("10 20\n# c\n\n 30.5,40;", "5 5", "", 100, 50, &p).empty() && p.include.size() == 2 && p.include[1][0] == 30.5 && p.include[1][1] == 40.0 &&
               p.exclude.size() == 1 && p.boxes.empty(),
           "points, with comments, blanks, commas and semicolons");
    expect(parse("", "", "60 40 10 5", 100, 50, &p).empty() && p.boxes.size() == 1 && p.boxes[0] == std::array<double, 4>{10, 5, 60, 40},
           "a box is put in order (left, top, right, bottom)");
    expect(parse("", "", "1 1 20 20\n30 30 40 40", 100, 50, &p).empty() && p.boxes.size() == 2, "several boxes are several objects");
    expect(parse("1e1 .5", "", "", 100, 50, &p).empty() && p.include[0][0] == 10.0 && p.include[0][1] == 0.5, "an exponent and a leading dot are numbers");
    expect(parse("1.5.5 1", "", "", 100, 50) == "Include points, line 1: expected 2 numbers, got 3.", "1.5.5 is two numbers, as the pack's pattern reads it");
    expect(parse("1 2 3", "", "", 100, 50) == "Include points, line 1: expected 2 numbers, got 3.", "three numbers for a point");
    expect(parse("10 x", "", "", 100, 50) == "Include points, line 1: \"10 x\" is not numbers.", "a word is not numbers");
    expect(parse("", "", "", 100, 50) == "Nothing to segment. Give at least one Include point, or a Box.", "no prompt at all");
    expect(parse("101 5", "", "", 100, 50) ==
               "A point (101, 5) is outside the picture, which is 100 x 50 pixels (x goes right, y goes down from the top left).",
           "a point outside the picture");
    expect(parse("1 -1", "", "", 100, 50).find("A point (1, -1) is outside") == 0, "a negative y is outside");
    expect(parse("1e999 1", "", "", 100, 50).find("A point (inf, 1) is outside") == 0, "an overflow is outside");
    expect(parse("5 5", "", "10 10 10 40", 100, 50) == "The box has no area: its two corners share an x or a y.", "a flat box");
    expect(parse("5 5", "", "1 1 20 20\n30 30 40 40", 100, 50) ==
               "Points go with one box: with several boxes (one object each, as Find by Text gives) leave Include points and Exclude points empty.",
           "points with several boxes");
    expect(parse("", "5 5", "1 1 2", 100, 50) == "Box, line 1: expected 4 numbers, got 3.", "three numbers for a box");
    expect(parse("\n\n1 2 3", "", "", 100, 50) == "Include points, line 3: expected 2 numbers, got 3.", "the line number counts blank lines");
    expect(parse("1 1\r\n 2 2\r\n3 x", "", "", 100, 50) == "Include points, line 3: \"3 x\" is not numbers.", "CRLF is one line break");
    expect(parse("", "5 5", "", 100, 50) == "Nothing to segment. Give at least one Include point, or a Box.", "an exclude point alone is nothing to segment");

    // The decoder's tensors: the box corners first (labels 2, 3), then the includes (1), then the excludes (0), in the 1024 space.
    SamObject object;
    object.include = {{10.0, 20.0}, {30.5, 40.0}};
    object.exclude = {{5.0, 5.0}};
    object.hasBox = true;
    object.box = {12.0, 8.0, 77.5, 33.25};
    std::vector<float> coords, labels;
    samDecoderPrompts(object, 100, 50, coords, labels);
    expect(nearAll(coords, {122.879997f, 163.839996f, 793.599976f, 680.959961f, 102.399994f, 409.599976f, 312.320007f, 819.199951f, 51.1999969f, 102.399994f},
                   1e-7) &&
               labels == std::vector<float>{2, 3, 1, 1, 0},
           "the decoder's coordinates and labels are the pack's (float32)");
    SamObject point;
    point.include = {{10.1, 20.2}};
    samDecoderPrompts(point, 333, 777, coords, labels);
    expect(nearAll(coords, {31.05826f, 26.6213646f}, 1e-7) && labels == std::vector<float>{1}, "a point alone on another picture size");
    SamPrompts several;
    parse("", "", "1 1 20 20\n30 30 40 40", 100, 50, &several);
    expect(samObjects(several).size() == 2 && samObjects(several)[1].hasBox && samObjects(several)[1].box[0] == 30, "each box is an object");
    parse("5 5", "6 6", "", 100, 50, &several);
    expect(samObjects(several).size() == 1 && !samObjects(several)[0].hasBox && samObjects(several)[0].exclude.size() == 1, "points without a box are one object");
}

// ---- the masks ----

// The decoder's fake answers of the reference script: three 24 x 20 logit maps.
SamDecoded maskset(int variant) {
    SamDecoded d;
    d.count = 3;
    d.height = 20;
    d.width = 24;
    d.masks.resize(std::size_t(3) * 20 * 24);
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 24; ++x) {
            float a, b, c;
            if (variant == 0) {
                a = (x >= 6 && x < 18 && y >= 5 && y < 15) ? -2.0f : 2.0f;
                b = (x >= 8 && x < 16) ? -2.0f : 2.0f;
                c = float((x * 3 + y * 5) % 7 - 3) * 0.5f;
            } else {
                a = (x >= 6 && x < 18 && y >= 5 && y < 15) ? 2.0f : -2.0f;
                if (x >= 10 && x < 12 && y >= 8 && y < 10)
                    a = -0.5f; // the unsure hole
                if (x == 14 && y == 11)
                    a = -3.0f; // the sure one
                b = (x >= 2 && x < 22 && y >= 1 && y < 19) ? 1.0f : -1.0f;
                c = float((x * 5 + y * 3) % 11 - 5) * 0.5f;
            }
            const std::size_t i = std::size_t(y) * 24 + std::size_t(x);
            d.masks[i] = a;
            d.masks[480 + i] = b;
            d.masks[960 + i] = c;
        }
    return d;
}

bool nearD(const std::vector<double> &got, const std::vector<double> &want) {
    if (got.size() != want.size())
        return false;
    for (std::size_t i = 0; i < got.size(); ++i)
        if (std::fabs(got[i] - want[i]) > 1e-12)
            return false;
    return true;
}

double sum(const SamPlane &p) {
    double s = 0;
    for (const float v : p.logits)
        s += double(v);
    return s;
}

std::vector<float> samples(const SamPlane &p) {
    std::vector<float> out;
    for (const auto &[y, x] : {std::pair<int, int>{5, 6}, {10, 10}, {9, 11}, {11, 14}, {0, 0}, {14, 17}, {8, 10}})
        out.push_back(p.logits[std::size_t(y) * std::size_t(p.width) + std::size_t(x)]);
    return out;
}

void choosing() {
    const std::array<double, 4> box{9.0, 7.5, 40.0, 33.0};
    expect(nearD(samWeights(maskset(0), box, 48, 40), {0.047619047619047616, 0.06735751295336788, 0.986449864498645}),
           "weights: the background around an object weighs little (the pack's values)");
    expect(nearD(samWeights(maskset(1), box, 48, 40), {1.0, 1.0, 1.0}), "weights: an object that fills the middle weighs 1");
    expect(nearD(samWeights(maskset(1), {0, 0, 48, 40}, 48, 40), {1.0, 1.0, 1.0}), "weights: a box on the picture's edges has no rim");
    expect(nearD(samWeights(maskset(1), {1.0, 3.0, 20.0, 40.0}, 48, 40), {0.8325991189427313, 1.0, 1.0}), "weights: a box with a rim on two sides only");

    const SamDecoded one = maskset(1);
    const std::vector<float> filled = samFillUnsure(std::vector<float>(one.masks.begin(), one.masks.begin() + 480), 20, 24);
    std::vector<std::size_t> changed;
    for (std::size_t i = 0; i < 480; ++i)
        if (filled[i] != one.masks[i])
            changed.push_back(i);
    expect(changed == std::vector<std::size_t>{8 * 24 + 10, 8 * 24 + 11, 9 * 24 + 10, 9 * 24 + 11} && filled[8 * 24 + 10] == 5.0f && filled[11 * 24 + 14] == -3.0f,
           "fill_unsure fills the unsure hole (5.0) and leaves the sure one");

    const SamObject boxOnly = [&] {
        SamObject o;
        o.hasBox = true;
        o.box = box;
        return o;
    }();
    int calls = 0;
    std::vector<SamObject> asked;
    // First answer: the background-like maps, so the box is asked again with its centre; the second answer has the object.
    const SamPlane recursed = samLook(
        [&](const SamObject &o) {
            ++calls;
            asked.push_back(o);
            SamDecoded d = calls == 1 ? maskset(0) : maskset(1);
            d.scores = calls == 1 ? std::vector<float>{0.9f, 0.8f, 0.7f} : std::vector<float>{0.6f, 0.95f, 0.5f};
            return d;
        },
        boxOnly, 48, 40);
    expect(calls == 2 && asked[1].include.size() == 1 && asked[1].include[0] == std::array<double, 2>{24.5, 20.25}, "look: a loose box is asked again with its centre");
    expect(sum(recursed) == 240.0 && samples(recursed) == std::vector<float>{1, 1, 1, 1, -1, 1, 1}, "look: the best of both answers (the pack's plane)");

    calls = 0;
    const SamPlane direct = samLook(
        [&](const SamObject &) {
            ++calls;
            SamDecoded d = maskset(1);
            d.scores = {0.6f, 0.95f, 0.5f};
            return d;
        },
        boxOnly, 48, 40);
    expect(calls == 1 && sum(direct) == 240.0 && samples(direct) == std::vector<float>{1, 1, 1, 1, -1, 1, 1}, "look: a box that gets an object is answered at once");

    SamObject withPoint = boxOnly;
    withPoint.include = {{20.0, 20.0}};
    calls = 0;
    const SamPlane pointed = samLook(
        [&](const SamObject &) {
            ++calls;
            SamDecoded d = maskset(1);
            d.scores = {0.6f, 0.95f, 0.5f};
            return d;
        },
        withPoint, 48, 40);
    expect(calls == 1 && sum(pointed) == 240.0, "look: points with the box take the best score");

    calls = 0;
    const SamPlane healed = samLook(
        [&](const SamObject &) {
            ++calls;
            SamDecoded d = maskset(1);
            d.scores = {0.99f, 0.5f, 0.5f};
            return d;
        },
        boxOnly, 48, 40);
    expect(calls == 1 && sum(healed) == -473.0 && samples(healed) == std::vector<float>{2, 2, 5, -3, -2, 2, 5}, "look: the chosen map of a box has its unsure holes filled");

    SamObject pointOnly;
    pointOnly.include = {{20.0, 20.0}};
    const SamPlane plain = samLook(
        [&](const SamObject &) {
            SamDecoded d = maskset(1);
            d.scores = {0.99f, 0.5f, 0.5f};
            return d;
        },
        pointOnly, 48, 40);
    expect(sum(plain) == -495.0 && samples(plain) == std::vector<float>{2, 2, -0.5f, -3, -2, 2, -0.5f}, "look: points alone are not filled");

    SamPlane both = recursed;
    samUnion(both, healed);
    expect(sum(both) > sum(recursed) - 1e-9 && both.logits[8 * 24 + 10] == 5.0f && both.logits[0] == -1.0f, "the union of two objects is the cell-wise largest");
}

SamPlane logits65() {
    SamPlane p;
    p.height = 5;
    p.width = 6;
    p.logits = {-60, -3, -0.5f, 0, 0.25f, 2.5f, 1, -1, 7, -7, 0.125f, 55, 0, 0, 0.5f, -0.25f, 3, -2, 9, -9, 0.75f, -0.75f, 1.5f, -1.5f, 2, 4, -4, -2, 0.0625f, -0.0625f};
    return p;
}

void masks() {
    const SamPlane p = logits65();
    expect(samMask(p, 9, 7, false, false) ==
               std::vector<uint8_t>{0,   0,   0,   0,   0,   255, 255, 255, 255, 0,   0,   0,   255, 0,   0,   0,   255, 255, 255, 0,   255, 255,
                                    255, 0,   0,   255, 255, 0,   0,   255, 255, 255, 255, 255, 255, 0,   255, 0,   0,   0,   255, 0,   255, 255,
                                    0,   255, 255, 0,   0,   0,   0,   255, 0,   0,   255, 255, 255, 0,   0,   0,   0,   0,   0},
           "a hard mask: the logits scaled up first and cut after, the pack's bytes");
    expect(samMask(p, 9, 7, true, false) ==
               std::vector<uint8_t>{255, 255, 255, 255, 255, 0,   0,   0,   0,   255, 255, 255, 0,   255, 255, 255, 0,   0,   0,   255, 0,   0,
                                    0,   255, 255, 0,   0,   255, 255, 0,   0,   0,   0,   0,   0,   255, 0,   255, 255, 255, 0,   255, 0,   0,
                                    255, 0,   0,   255, 255, 255, 255, 0,   255, 255, 0,   0,   0,   255, 255, 255, 255, 255, 255},
           "an inverted hard mask");
    const std::vector<uint8_t> soft = samMask(p, 9, 7, false, true);
    const std::vector<uint8_t> want{0,   0,   18,  73,  112, 130, 141, 204, 236, 0,   0,   73,  241, 121, 9,   95,  255, 255, 171, 128, 144, 251,
                                    130, 4,   124, 255, 255, 128, 128, 133, 154, 135, 146, 235, 159, 30,  255, 128, 1,   96,  130, 116, 209, 137,
                                    41,  254, 200, 11,  41,  55,  72,  160, 128, 75,  225, 243, 238, 17,  12,  41,  110, 128, 124};
    int off = 0, big = 0;
    for (std::size_t i = 0; i < want.size(); ++i) {
        const int d = std::abs(int(soft[i]) - int(want[i]));
        off += d != 0;
        big += d > 1;
    }
    expect(soft.size() == want.size() && big == 0, "a soft mask is the pack's within 1 of 255 (" + std::to_string(off) + " bytes of 63 differ by 1)");
    expect(off == 0, "a soft mask is the pack's byte for byte");
    const std::vector<uint8_t> softInverted = samMask(p, 9, 7, true, true);
    bool complement = true;
    for (std::size_t i = 0; i < soft.size(); ++i)
        complement = complement && std::abs(int(soft[i]) + int(softInverted[i]) - 255) <= 1;
    expect(complement, "inverted soft is the complement");
}

// ---- the graphs ----

OnnxGraph encoderGraph(int elem = 1, std::vector<int64_t> dims = {1, 3, 1024, 1024}) {
    OnnxGraph g;
    g.ok = true;
    g.inputs.push_back({"image", elem, std::move(dims)});
    g.outputs = {{"high_res_feats_0", 1, {1, 32, 256, 256}}, {"high_res_feats_1", 1, {1, 64, 128, 128}}, {"image_embed", 1, {1, 256, 64, 64}}};
    return g;
}

OnnxGraph decoderGraph() {
    OnnxGraph g;
    g.ok = true;
    g.inputs = {{"image_embed", 1, {1, 256, 64, 64}}, {"high_res_feats_0", 1, {1, 32, 256, 256}}, {"high_res_feats_1", 1, {1, 64, 128, 128}},
                {"point_coords", 1, {1, -1, 2}},      {"point_labels", 1, {1, -1}},               {"mask_input", 1, {1, 1, 256, 256}},
                {"has_mask_input", 1, {1}}};
    g.outputs = {{"masks", 1, {1, 3, 256, 256}}, {"iou_predictions", 1, {1, 3}}};
    return g;
}

void graphs() {
    expect(samEncoderGraphError(encoderGraph()).empty(), "a float [1, 3, 1024, 1024] encoder is accepted");
    expect(samEncoderGraphError(encoderGraph(10, {-1, 3, -1, -1})).empty(), "a float16 encoder with dynamic sides is accepted");
    expect(samEncoderGraphError(encoderGraph(1, {1, 4, 1024, 1024})).find("not float images") != std::string::npos, "four channels are refused");
    expect(samEncoderGraphError(encoderGraph(7)).find("not float images") != std::string::npos, "an integer input is refused");
    OnnxGraph none = encoderGraph();
    none.outputs.clear();
    expect(samEncoderGraphError(none).find("no output") != std::string::npos, "an encoder without output is refused");
    OnnxGraph two = encoderGraph();
    two.inputs.push_back({"x", 1, {1}});
    expect(samEncoderGraphError(two).find("takes 2 inputs") != std::string::npos, "two inputs are refused");
    expect(samDecoderGraphError(decoderGraph(), encoderGraph()).empty(), "the decoder that goes with the encoder is accepted");
    OnnxGraph other = decoderGraph();
    other.inputs.push_back({"mystery", 1, {1}});
    expect(samDecoderGraphError(other, encoderGraph()).find("\"mystery\", which the encoder does not give") != std::string::npos, "an input nothing feeds is refused");
    OnnxGraph half = decoderGraph();
    half.inputs[3].elemType = 10;
    expect(samDecoderGraphError(half, encoderGraph()).find("is not float32") != std::string::npos, "a float16 point_coords is refused");
    OnnxGraph noPoints = decoderGraph();
    noPoints.inputs.erase(noPoints.inputs.begin() + 3);
    expect(samDecoderGraphError(noPoints, encoderGraph()).find("no point_coords") != std::string::npos, "a decoder without point_coords is refused");
    OnnxGraph oneOut = decoderGraph();
    oneOut.outputs.pop_back();
    expect(samDecoderGraphError(oneOut, encoderGraph()).find("masks and scores are two") != std::string::npos, "a decoder with one output is refused");
    OnnxGraph unread;
    expect(samEncoderGraphError(unread).find("not an ONNX model") != std::string::npos && samDecoderGraphError(unread, encoderGraph()).find("not an ONNX model") != std::string::npos,
           "an unreadable graph is refused");
}

// ---- the embeddings' cache ----

SamEmbedding embedding(std::size_t bytes, uint8_t fill) { return {SamTensor{"image_embed", 1, {1, 1}, std::vector<uint8_t>(bytes, fill)}}; }

void cache() {
    SamEmbeddingCache c;
    expect(c.find("a") == nullptr, "an empty cache finds nothing");
    expect(c.put("a", embedding(100, 1)) && c.put("b", embedding(100, 2)) && c.size() == 2, "two pictures are kept");
    expect(c.find("a") && c.find("a")->front().bytes[0] == 1, "a kept embedding comes back");
    c.put("c", embedding(100, 3)); // "b" is the oldest now ("a" was just used)
    expect(c.size() == 2 && c.find("a") && !c.find("b") && c.find("c"), "the least recently used is dropped at the third");
    const std::shared_ptr<const SamEmbedding> held = c.find("a");
    c.put("d", embedding(100, 4));
    c.put("e", embedding(100, 5));
    expect(!c.find("a") && held && held->front().bytes[0] == 1, "an entry in use outlives its eviction");
    c.put("d", embedding(100, 6));
    expect(c.size() == 2 && c.find("d")->front().bytes[0] == 6, "the same key replaces its embedding");
    expect(!c.put("huge", embedding(kSamCacheBytes + 1, 0)) && !c.find("huge") && c.size() == 2, "an embedding over the bound is not kept");
    expect(!c.put("d", embedding(kSamCacheBytes + 1, 0)) && !c.find("d") && c.size() == 1, "and the one it would have replaced goes");
    SamEmbeddingCache d;
    d.put("x", embedding(kSamCacheBytes / 2 + 1, 1));
    d.put("y", embedding(kSamCacheBytes / 2 + 1, 2));
    expect(d.size() == 1 && d.find("y") && !d.find("x"), "two that are too big together keep the newer");
    d.clear();
    expect(d.size() == 0, "clear empties it");
}

// ---- the bundle ----

fs::path scratch;

void write(const fs::path &file, const std::string &text) {
    std::ofstream out(file, std::ios::binary);
    out << text;
}

// A zip with `entries` (name, content); false when the library cannot make it.
bool makeZip(const fs::path &file, const std::vector<std::pair<std::string, std::string>> &entries) {
    zip_t *zip = zip_open(file.c_str(), 6, 'w');
    if (!zip)
        return false;
    for (const auto &[name, content] : entries) {
        if (zip_entry_open(zip, name.c_str()) < 0 || zip_entry_write(zip, content.data(), content.size()) < 0 || zip_entry_close(zip) < 0) {
            zip_close(zip);
            return false;
        }
    }
    zip_close(zip);
    return true;
}

std::string read(const fs::path &file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::size_t folders(const fs::path &root) {
    std::size_t n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        ++n;
    return n;
}

void bundle() {
    const fs::path root = scratch / "unpacked";
    fs::create_directories(root);
    std::string why;

    const fs::path good = scratch / "good.zip";
    expect(makeZip(good, {{"sam/readme.txt", "hello"}, {"sam/sam2.1_tiny.encoder.onnx", "ENCODER-BYTES"}, {"sam/sam2.1_tiny.decoder.onnx", "DECODER-BYTES"}}), "a test bundle is made");
    const SamUnpacked got = samUnpack(good, root, why);
    expect(!got.encoder.empty() && read(got.encoder) == "ENCODER-BYTES" && read(got.decoder) == "DECODER-BYTES" && why.empty(), "the two graphs are unpacked under fixed names");
    expect(fs::path(got.encoder).filename() == "encoder.onnx" && fs::path(got.encoder).parent_path().parent_path() == root, "inside a folder of its own under the root");
    expect(!fs::exists(fs::path(got.encoder).parent_path() / "readme.txt") && folders(fs::path(got.encoder).parent_path()) == 2, "nothing else is unpacked");
    // A second call finds them (the files are not read again: damage one and see it kept).
    write(got.encoder, "TOUCHED-BYTES");
    const SamUnpacked again = samUnpack(good, root, why);
    expect(again.encoder == got.encoder && read(again.encoder) == "TOUCHED-BYTES", "a bundle is unpacked once");

    expect(samUnpack(scratch / "missing.zip", root, why).encoder.empty() && why.find("is not a zip file") != std::string::npos, "a missing file is not a bundle");
    write(scratch / "text.zip", "this is not an archive at all");
    expect(samUnpack(scratch / "text.zip", root, why).encoder.empty() && why.find("is not a zip file") != std::string::npos, "a text file is not a bundle");

    makeZip(scratch / "noDecoder.zip", {{"a.encoder.onnx", "E"}});
    expect(samUnpack(scratch / "noDecoder.zip", root, why).encoder.empty() && why.find("no *.encoder.onnx and *.decoder.onnx") != std::string::npos, "a bundle without a decoder");
    expect(folders(root) == 2, "and leaves nothing of it (only the first bundle's folder and key file are there)");

    makeZip(scratch / "dup.zip", {{"a.encoder.onnx", "E"}, {"b.encoder.onnx", "E2"}, {"a.decoder.onnx", "D"}});
    expect(samUnpack(scratch / "dup.zip", root, why).encoder.empty() && why.find("more than one") != std::string::npos, "two encoders are refused");

    // A name that climbs out: refused, and nothing is written outside the root.
    bool climbs = makeZip(scratch / "climb.zip", {{"x/../../escape.encoder.onnx", "E"}, {"a.decoder.onnx", "D"}});
    if (climbs) {
        const SamUnpacked r = samUnpack(scratch / "climb.zip", root, why);
        expect(r.encoder.empty() && why.find("outside its folder") != std::string::npos && !fs::exists(scratch / "escape.encoder.onnx") && !fs::exists(root.parent_path() / "escape.encoder.onnx"),
               "an entry named with .. refuses the bundle");
    } else {
        expect(true, "the library does not write a .. name (nothing to refuse)");
    }
    expect(!sam_zip_detail::safeName("../a") && !sam_zip_detail::safeName("a/../b") && !sam_zip_detail::safeName("/etc/x") && !sam_zip_detail::safeName("a\\b") &&
               !sam_zip_detail::safeName("") && sam_zip_detail::safeName("a/b.c") && sam_zip_detail::safeName("a..b/c"),
           "the name check: .., a leading /, a backslash");

    // The cap: a graph larger than it says is refused by its declared size, however well it compresses (a zip bomb).
    makeZip(scratch / "bomb.zip", {{"a.encoder.onnx", std::string(4 << 20, '\0')}, {"a.decoder.onnx", "D"}});
    expect(fs::file_size(scratch / "bomb.zip") < (64u << 10), "the bomb is small on disk (" + std::to_string(fs::file_size(scratch / "bomb.zip")) + " bytes for 4 MiB)");
    expect(samUnpack(scratch / "bomb.zip", root, why, 1 << 20).encoder.empty() && why.find("too large") != std::string::npos, "an entry over the cap is refused before it is read");
    expect(!fs::exists(samKeyFile(root, scratch / "bomb.zip")), "and nothing of it is written (not even hashed)");
    expect(!samUnpack(scratch / "bomb.zip", root, why, 8 << 20).encoder.empty(), "the same under a cap that holds it is unpacked");

    // Two helpers on one bundle: a part another process is writing is never touched, and a graph cut short is unpacked again.
    makeZip(scratch / "race.zip", {{"r.encoder.onnx", "ENCODER-R"}, {"r.decoder.onnx", "DECODER-R"}});
    const SamUnpacked race = samUnpack(scratch / "race.zip", root, why);
    const fs::path raceDir = fs::path(race.encoder).parent_path();
    write(raceDir / "encoder.onnx.part.999.0", "somebody else is writing");
    fs::remove(race.encoder);
    const SamUnpacked second = samUnpack(scratch / "race.zip", root, why);
    expect(second.encoder == race.encoder && read(second.encoder) == "ENCODER-R" && read(raceDir / "encoder.onnx.part.999.0") == "somebody else is writing",
           "another process's part file is left alone and the graph is unpacked beside it");
    write(race.decoder, "DEC");
    const SamUnpacked healed = samUnpack(scratch / "race.zip", root, why);
    expect(read(healed.decoder) == "DECODER-R", "a graph whose size is not the archive's is unpacked again");
    write(race.encoder, "XXXXXXXXX"); // the same size, other bytes: kept (the size is what is checked)
    expect(read(samUnpack(scratch / "race.zip", root, why).encoder) == "XXXXXXXXX", "a graph of the right size is kept");
    fs::copy_file(scratch / "race.zip", scratch / "race-copy.zip");
    expect(fs::path(samUnpack(scratch / "race-copy.zip", root, why).encoder).parent_path() == raceDir, "the same bundle at another path finds the same folder (by its SHA-256)");
    samForget(race.encoder);
    expect(!fs::exists(raceDir), "a folder that failed its checks is forgotten");
    const SamUnpacked again2 = samUnpack(scratch / "race.zip", root, why);
    expect(read(again2.encoder) == "ENCODER-R", "and the next job unpacks it again");
    fs::remove_all(raceDir);
    const SamUnpacked noRoom = samUnpack(scratch / "race.zip", root, why, kSamMaxPart, 7, uint64_t(1) << 62);
    expect(noRoom.encoder.empty() && noRoom.code == "disk_full" && why.find("no room to unpack race.zip") == 0 && !fs::exists(raceDir / "encoder.onnx"),
           "no room on the disk: refused before a byte is written, as disk_full");

    // Old folders go: one not used for a week is removed by the next unpack.
    const fs::path stale = root / "sam-0000000000000000";
    fs::create_directories(stale);
    write(stale / "encoder.onnx", "x");
    fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(24 * 10));
    const fs::path other = root / "keep-me";
    fs::create_directories(other);
    fs::last_write_time(other, fs::file_time_type::clock::now() - std::chrono::hours(24 * 10));
    makeZip(scratch / "fresh.zip", {{"a.encoder.onnx", "E"}, {"a.decoder.onnx", "D"}});
    samUnpack(scratch / "fresh.zip", root, why);
    expect(!fs::exists(stale) && fs::exists(other), "a bundle's folder unused for a week is removed, other folders are not touched");
}

} // namespace

int main() {
    scratch = fs::temp_directory_path() / ("fugue-sam-test-" + std::to_string(::getpid()));
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    prompts();
    choosing();
    masks();
    graphs();
    cache();
    bundle();
    fs::remove_all(scratch);
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
