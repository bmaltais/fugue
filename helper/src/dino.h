// image.find (GroundingDINO, spec 8.1): what needs neither ONNX Runtime nor the engine, so it is tested on its own (helper/test/dino_test.cpp):
// the query's phrases, a phrase as the model's text input, the picture as its pixel input, the model's logits and boxes as matches, the merge
// of the phrases' matches, and the check of the .onnx file's inputs and outputs before anything loads.
//
// It follows the Find by Text pack's Python (examples/packs/io.github.bmaltais.fugue-segment/find-by-text/find_by_text.py) to the float:
//   query   pieces between periods, commas, semicolons and line breaks, white space made single, empty ones dropped (a phrase a run);
//   text    `[CLS] wordpieces . [SEP]` (wordpiece.h, BERT uncased), the phrase's word pieces being the span the score is read from;
//   input   a transparent part is white (Pillow's alpha_composite), the picture is scaled to fit `side` x `side` (round half to even, at
//           least 1) with Pillow's 8-bit bilinear filter (pil_resize.h), divided by 255 and ImageNet's mean and deviation applied in float32,
//           zero padding at the bottom and right, `pixel_mask` 1 over the picture;
//   output  the 900 candidates' sigmoid (the logits clipped to +-50) at the phrase's word pieces, the largest being the score, best first
//           (stable), those under the threshold stop the list, a box is (centre x, centre y, width, height) as fractions of the picture's
//           own size, clipped to it, dropped when under a pixel on a side or when it covers more than 0.6 of a better one's area.
// The matches of the phrases are merged best first by the same rule; `max_results` > 0 keeps that many.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include "onnx_file.h"
#include "pil_resize.h"
#include "reconstruct.h" // overWhite
#include "wordpiece.h"

namespace fugue_helper {

constexpr int kDinoMaxTokens = 256;        // the model's text length (its logits have this many columns)
constexpr int kDinoDefaultSide = 800;      // used when the graph's input is dynamic
constexpr double kDinoNmsIou = 0.6;        // a box covering this much of a better one's area is the same match
constexpr int kDinoMaxSide = 16384;        // a picture's side at most (a bigger one is refused before the model loads)
constexpr int kDinoMaxPhrases = 32;        // one run each: more is refused before the model loads
constexpr double kDinoChecked = 0.05, kDinoLoaded = 0.2, kDinoRan = 0.9; // the bar's steps (a run of each phrase moves it from the second to the third)

// The picture's size, refused before the model loads (empty: fine).
inline std::string dinoImageError(int width, int height) {
    if (width < 1 || height < 1)
        return "the picture is empty";
    if (width > kDinoMaxSide || height > kDinoMaxSide)
        return "the picture is " + std::to_string(width) + " x " + std::to_string(height) + "; at most " + std::to_string(kDinoMaxSide) +
               " pixels on a side";
    return {};
}

// The phrases of a query (UTF-8, valid): the pieces between periods, commas, semicolons and line breaks (Python's splitlines: \n \r \v \f
// \x1c-\x1e \x85 U+2028 U+2029), each with its white space made single; the empty ones are dropped.
inline std::vector<std::string> dinoPhrases(std::string_view query) {
    std::vector<std::string> phrases;
    std::u32string piece;
    const auto flush = [&] {
        std::string phrase;
        std::u32string word;
        const auto endWord = [&] {
            if (word.empty())
                return;
            if (!phrase.empty())
                phrase.push_back(' ');
            for (const uint32_t c : word)
                wordpiece_detail::appendUtf8(phrase, c);
            word.clear();
        };
        for (const uint32_t c : piece) {
            if (wordpiece_detail::isSpace(c))
                endWord();
            else
                word.push_back(c);
        }
        endWord();
        piece.clear();
        if (!phrase.empty())
            phrases.push_back(std::move(phrase));
    };
    for (const uint32_t c : wordpiece_detail::decode(query)) {
        if (c == '.' || c == ',' || c == ';' || c == '\n' || c == '\r' || c == 0x0B || c == 0x0C || (c >= 0x1C && c <= 0x1E) || c == 0x85 ||
            c == 0x2028 || c == 0x2029)
            flush();
        else
            piece.push_back(c);
    }
    flush();
    return phrases;
}

// A phrase as the model's text: `[CLS] pieces . [SEP]`, and the [start, end) word pieces of the phrase. Empty `error` when it fits.
struct DinoText {
    std::vector<int64_t> ids;
    int spanStart = 1, spanEnd = 1;
    std::string error;
};

inline DinoText dinoText(const std::string &phrase, const WordPiece &tokenizer) {
    DinoText text;
    const std::vector<int> pieces = tokenizer.encode(phrase);
    text.ids.push_back(tokenizer.id("[CLS]"));
    for (const int id : pieces)
        text.ids.push_back(id);
    text.ids.push_back(tokenizer.id("."));
    text.ids.push_back(tokenizer.id("[SEP]"));
    text.spanStart = 1;
    text.spanEnd = 1 + int(pieces.size());
    if (text.ids.size() > std::size_t(kDinoMaxTokens))
        text.error = "A phrase is " + std::to_string(text.ids.size()) + " word pieces; the model reads at most " + std::to_string(kDinoMaxTokens) +
                     ". Shorten it.";
    return text;
}

// The model's picture input: `pixels` [3][side][side] floats and `mask` [side][side] (1 on the picture), and the picture's scaled size.
struct DinoInput {
    std::vector<float> pixels;
    std::vector<int64_t> mask;
    int validWidth = 0, validHeight = 0;
};

inline DinoInput dinoInput(const uint8_t *rgba, int width, int height, int side) {
    DinoInput out;
    const double scale = double(side) / double(std::max(width, height));
    out.validWidth = std::max(1, std::min(side, int(std::nearbyint(double(width) * scale))));
    out.validHeight = std::max(1, std::min(side, int(std::nearbyint(double(height) * scale))));
    const std::vector<uint8_t> rgb = overWhite(rgba, std::size_t(width) * height);
    const std::vector<uint8_t> small = resizeBilinear(rgb.data(), width, height, out.validWidth, out.validHeight);
    static const float mean[3] = {0.485f, 0.456f, 0.406f};
    static const float deviation[3] = {0.229f, 0.224f, 0.225f};
    const std::size_t plane = std::size_t(side) * side;
    out.pixels.assign(plane * 3, 0.0f);
    out.mask.assign(plane, 0);
    for (int y = 0; y < out.validHeight; ++y)
        for (int x = 0; x < out.validWidth; ++x) {
            const std::size_t at = std::size_t(y) * side + std::size_t(x);
            const std::size_t from = (std::size_t(y) * out.validWidth + std::size_t(x)) * 3;
            for (int ch = 0; ch < 3; ++ch)
                out.pixels[std::size_t(ch) * plane + at] = (float(small[from + std::size_t(ch)]) / 255.0f - mean[ch]) / deviation[ch];
            out.mask[at] = 1;
        }
    return out;
}

struct DinoMatch {
    double box[4] = {0, 0, 0, 0}; // x1 y1 x2 y2 in the picture's pixels
    double score = 0;
    std::string phrase;
};

// The intersection over the union of two boxes (the pack's `iou_covering`).
inline double dinoIou(const double *a, const double *b) {
    const double ix = std::max(0.0, std::min(a[2], b[2]) - std::max(a[0], b[0]));
    const double iy = std::max(0.0, std::min(a[3], b[3]) - std::max(a[1], b[1]));
    const double inter = ix * iy;
    const double uni = (a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - inter;
    return uni > 0 ? inter / uni : 0.0;
}

// The matches of one phrase, best first. `logits` is [queries][tokens] and `boxes` [queries][4] (centre x, centre y, width, height; fractions
// of the real part of the picture), the model's first batch; the span is the phrase's word pieces; `width` x `height` the picture's size.
inline std::vector<DinoMatch> dinoDecode(const float *logits, std::size_t queries, std::size_t tokens, const float *boxes, int spanStart, int spanEnd,
                                         const std::string &phrase, int width, int height, double threshold) {
    std::vector<float> top(queries, -1.0f);
    for (std::size_t q = 0; q < queries; ++q) {
        float best = -1.0f;
        for (int t = spanStart; t < spanEnd; ++t) {
            const float x = std::min(50.0f, std::max(-50.0f, logits[q * tokens + std::size_t(t)]));
            best = std::max(best, 1.0f / (1.0f + std::exp(-x)));
        }
        top[q] = best;
    }
    std::vector<std::size_t> order(queries);
    std::iota(order.begin(), order.end(), std::size_t(0));
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return top[a] > top[b]; });
    const float limit = float(threshold); // numpy compares a float32 with a Python float in float32
    std::vector<DinoMatch> found;
    for (const std::size_t i : order) {
        if (top[i] < limit)
            break;
        const double cx = boxes[i * 4], cy = boxes[i * 4 + 1], w = boxes[i * 4 + 2], h = boxes[i * 4 + 3];
        DinoMatch match;
        match.box[0] = std::max(0.0, (cx - w / 2) * width);
        match.box[1] = std::max(0.0, (cy - h / 2) * height);
        match.box[2] = std::min(double(width), (cx + w / 2) * width);
        match.box[3] = std::min(double(height), (cy + h / 2) * height);
        if (match.box[2] - match.box[0] < 1 || match.box[3] - match.box[1] < 1)
            continue;
        bool same = false;
        for (const DinoMatch &f : found)
            if (dinoIou(match.box, f.box) > kDinoNmsIou) {
                same = true;
                break;
            }
        if (same)
            continue;
        match.score = double(top[i]);
        match.phrase = phrase;
        found.push_back(std::move(match));
    }
    return found;
}

// The matches of all the phrases, best first (a tie keeps the phrase order); one the same as a better one of another phrase is dropped;
// `maxResults` > 0 keeps that many.
inline std::vector<DinoMatch> dinoMerge(const std::vector<std::vector<DinoMatch>> &perPhrase, int maxResults) {
    std::vector<const DinoMatch *> all;
    for (const std::vector<DinoMatch> &matches : perPhrase)
        for (const DinoMatch &match : matches)
            all.push_back(&match);
    std::stable_sort(all.begin(), all.end(), [](const DinoMatch *a, const DinoMatch *b) { return a->score > b->score; });
    std::vector<DinoMatch> found;
    for (const DinoMatch *match : all) {
        bool same = false;
        for (const DinoMatch &f : found)
            if (dinoIou(match->box, f.box) > kDinoNmsIou) {
                same = true;
                break;
            }
        if (!same)
            found.push_back(*match);
    }
    if (maxResults > 0 && found.size() > std::size_t(maxResults))
        found.resize(std::size_t(maxResults));
    return found;
}

// One `x1 y1 x2 y2` line a match, in whole pixels (round half to even, as Python's round): the Segment node's Box input.
inline std::string dinoBoxLines(const std::vector<DinoMatch> &found) {
    std::string out;
    for (std::size_t i = 0; i < found.size(); ++i) {
        if (i)
            out.push_back('\n');
        for (int k = 0; k < 4; ++k) {
            if (k)
                out.push_back(' ');
            out += std::to_string(static_cast<long long>(std::nearbyint(found[i].box[k])));
        }
    }
    return out;
}

// Why the graph is not a GroundingDINO export this helper can run (empty: it is): the inputs `pixel_values` (float or float16 [N, 3, H, W]),
// `input_ids` (int64 [N, T]) and the outputs `logits` ([N, queries, tokens], float or float16) and `pred_boxes` ([N, queries, 4]); the other
// inputs the pack feeds when the graph has them (`token_type_ids`, `attention_mask`, `pixel_mask`) are int64.
inline std::string dinoGraphError(const OnnxGraph &graph) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    const auto find = [](const std::vector<OnnxValue> &values, const char *name) -> const OnnxValue * {
        for (const OnnxValue &value : values)
            if (value.name == name)
                return &value;
        return nullptr;
    };
    const OnnxValue *pixels = find(graph.inputs, "pixel_values");
    const OnnxValue *ids = find(graph.inputs, "input_ids");
    if (!pixels || !ids)
        return "not a GroundingDINO model: it has no input named pixel_values and input_ids";
    if ((pixels->elemType != 1 && pixels->elemType != 10) || pixels->dims.size() != 4 || !(pixels->dims[1] == -1 || pixels->dims[1] == 3) ||
        (pixels->dims[2] != -1 && pixels->dims[2] < 32) || (pixels->dims[3] != -1 && pixels->dims[3] < 32) ||
        (pixels->dims[2] > 0 && pixels->dims[2] > kDinoMaxSide) || (pixels->dims[3] > 0 && pixels->dims[3] > kDinoMaxSide))
        return "not a GroundingDINO model: its input \"pixel_values\" is not float images [N, 3, H, W]";
    if (ids->elemType != 7 || ids->dims.size() != 2)
        return "not a GroundingDINO model: its input \"input_ids\" is not int64 [N, T]";
    for (const char *name : {"token_type_ids", "attention_mask"})
        if (const OnnxValue *v = find(graph.inputs, name); v && (v->elemType != 7 || v->dims.size() != 2))
            return std::string("not a GroundingDINO model: its input \"") + name + "\" is not int64 [N, T]";
    if (const OnnxValue *v = find(graph.inputs, "pixel_mask"); v && (v->elemType != 7 || v->dims.size() != 3))
        return "not a GroundingDINO model: its input \"pixel_mask\" is not int64 [N, H, W]";
    for (const OnnxValue &input : graph.inputs)
        if (input.name != "pixel_values" && input.name != "input_ids" && input.name != "token_type_ids" && input.name != "attention_mask" &&
            input.name != "pixel_mask")
            return "not a GroundingDINO model: it also takes \"" + input.name + "\"";
    const OnnxValue *logits = find(graph.outputs, "logits");
    const OnnxValue *boxes = find(graph.outputs, "pred_boxes");
    if (!logits || !boxes)
        return "not a GroundingDINO model: it has no output named logits and pred_boxes";
    if ((logits->elemType != 1 && logits->elemType != 10) || logits->dims.size() != 3 || (boxes->elemType != 1 && boxes->elemType != 10) ||
        boxes->dims.size() != 3)
        return "not a GroundingDINO model: its logits or pred_boxes are not float [N, queries, ...]";
    return {};
}

// The side the model takes: the graph's, when both are whole numbers and equal, else 800.
inline int dinoSide(const OnnxGraph &graph) {
    for (const OnnxValue &input : graph.inputs)
        if (input.name == "pixel_values" && input.dims.size() == 4 && input.dims[2] > 0 && input.dims[2] == input.dims[3])
            return int(input.dims[2]);
    return kDinoDefaultSide;
}

// Whether the graph names its input (the pack feeds only the inputs the model declares).
inline bool dinoTakes(const OnnxGraph &graph, const char *name) {
    for (const OnnxValue &input : graph.inputs)
        if (input.name == name)
            return true;
    return false;
}

} // namespace fugue_helper
