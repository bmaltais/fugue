// image.find's pure parts (helper/src/dino.h, wordpiece.h) against the Find by Text pack's own Python (find_by_text.py, run by
// helper/test/gen_dino_reference.py with NumPy 2 and Pillow 13: the expected values are in dino_reference.h): the tokenizer's ids for phrases
// with punctuation, capitals, accents, unknown characters and long words, the query's phrases, the model's text, the picture's input within 1e-6,
// the boxes decoded from fixed logits, the merge of phrases, and the checks of the .onnx graph. The vocabulary is the one the helper embeds.
// No ONNX Runtime, no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-dino-test && ctest --test-dir build-helper-<backend> -R dino

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "bert_vocab.h"
#include "dino.h"
#include "dino_reference.h"
#include "wordpiece.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

const WordPiece &tokens() {
    static const WordPiece t(std::string_view(kBertUncasedVocab, kBertUncasedVocabSize));
    return t;
}

void vocabulary() {
    std::ifstream in(FUGUE_DINO_VOCAB_FILE, std::ios::binary);
    const std::string file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    expect(!file.empty() && file == std::string(kBertUncasedVocab, kBertUncasedVocabSize), "the embedded vocabulary is the file's, byte for byte");
    expect(tokens().ok() && tokens().size() == 30522, "BERT uncased's 30522 tokens");
    expect(tokens().id("[CLS]") == 101 && tokens().id("[SEP]") == 102 && tokens().id("[UNK]") == 100 && tokens().id(".") == 1012 &&
               tokens().id("clown") > 0 && tokens().id("not a token") == -1,
           "the special tokens' ids");
}

void tokenizer() {
    for (const dino_reference::TokenCase &c : dino_reference::kTokens) {
        const std::vector<int> got = tokens().encode(c.text);
        expect(got == c.ids, std::string("the ids of \"") + (std::string(c.text).size() > 30 ? std::string(c.text).substr(0, 30) + "..." : c.text) + "\" are the pack's");
    }
}

void query() {
    for (const dino_reference::QueryCase &c : dino_reference::kQueries) {
        const std::vector<std::string> got = dinoPhrases(c.query);
        bool same = got.size() == c.phrases.size();
        for (std::size_t i = 0; same && i < got.size(); ++i)
            same = got[i] == c.phrases[i];
        expect(same, std::string("the phrases of the query ") + std::to_string(&c - dino_reference::kQueries.data()) + " are the pack's");
    }
}

void text() {
    for (const dino_reference::TextCase &c : dino_reference::kTexts) {
        const DinoText got = dinoText(c.phrase, tokens());
        expect(got.error.empty() && got.ids == c.ids && got.spanStart == c.spanStart && got.spanEnd == c.spanEnd,
               std::string("the model's text of \"") + c.phrase + "\" is [CLS] pieces . [SEP] with the pack's span");
    }
    std::string longest, tooLong;
    for (int i = 0; i < 253; ++i)
        longest += i ? " balloon" : "balloon";
    tooLong = longest + " balloon";
    const DinoText fits = dinoText(longest, tokens());
    expect(fits.error.empty() && int(fits.ids.size()) == dino_reference::kLongestIds && fits.spanEnd == dino_reference::kLongestSpanEnd, "256 word pieces fit");
    expect(dinoText(tooLong, tokens()).error == dino_reference::kTooLong, "257 are refused with the pack's words");
}

std::vector<uint8_t> picture(int w, int h) {
    std::vector<uint8_t> rgba;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            rgba.push_back(uint8_t((x * 37 + y * 11) % 256));
            rgba.push_back(uint8_t((x * 13 + y * 29 + 5) % 256));
            rgba.push_back(uint8_t((x * 7 + y * 3 + 100) % 256));
            rgba.push_back(uint8_t(((x + y * 5) * 23) % 256));
        }
    return rgba;
}

void input() {
    for (const dino_reference::InputCase &c : dino_reference::kInputs) {
        const std::string name = std::to_string(c.width) + " x " + std::to_string(c.height) + " in " + std::to_string(c.side);
        const std::vector<uint8_t> rgba = picture(c.width, c.height);
        const DinoInput got = dinoInput(rgba.data(), c.width, c.height, c.side);
        expect(got.validWidth == c.validWidth && got.validHeight == c.validHeight, "the scaled size of " + name + " is the pack's");
        long long maskSum = 0;
        for (const int64_t v : got.mask)
            maskSum += v;
        expect(maskSum == c.maskSum && got.mask.size() == std::size_t(c.side) * c.side, "the mask of " + name + " covers the picture");
        double sum = 0, squares = 0, worst = 0;
        for (const float v : got.pixels) {
            sum += double(v);
            squares += double(v) * double(v);
        }
        for (std::size_t i = 0; i < c.pixels.size() && i < got.pixels.size(); ++i)
            worst = std::max(worst, std::fabs(double(got.pixels[i]) - double(c.pixels[i])));
        expect(got.pixels.size() == std::size_t(3) * c.side * c.side && (c.pixels.empty() || c.pixels.size() == got.pixels.size()) && worst <= 1e-6,
               "the input of " + name + " is the pack's within 1e-6 (worst " + std::to_string(worst) + ")");
        expect(std::fabs(sum - c.sum) <= 1e-4 * std::max(1.0, std::fabs(c.sum)) && std::fabs(squares - c.sumSquares) <= 1e-4 * std::max(1.0, c.sumSquares),
               "the sums of the input of " + name + " are the pack's");
    }
}

bool sameMatches(const std::vector<DinoMatch> &got, const std::vector<double> &want) {
    if (got.size() * 5 != want.size())
        return false;
    for (std::size_t i = 0; i < got.size(); ++i) {
        for (int k = 0; k < 4; ++k)
            if (std::fabs(got[i].box[k] - want[i * 5 + std::size_t(k)]) > 1e-9)
                return false;
        if (std::fabs(got[i].score - want[i * 5 + 4]) > 1e-6)
            return false;
    }
    return true;
}

void decode() {
    std::vector<std::vector<DinoMatch>> all;
    for (const dino_reference::DecodeCase &c : dino_reference::kDecodes) {
        const std::vector<DinoMatch> got = dinoDecode(dino_reference::kLogits.data(), dino_reference::kQueries_, dino_reference::kTokens_,
                                                      dino_reference::kBoxes.data(), c.spanStart, c.spanEnd, c.phrase, c.width, c.height, c.threshold);
        expect(sameMatches(got, c.matches), std::string("the matches of \"") + c.phrase + "\" at threshold " + std::to_string(c.threshold) + " are the pack's (" +
                                                std::to_string(got.size()) + ")");
        all.push_back(got);
    }
    // the cases that make it worth checking: a box dropped by the overlap rule, one by its size, one clipped at the edge, a logit past the clip
    expect(dino_reference::kDecodes[1].matches.size() / 5 >= 2 && dino_reference::kDecodes[2].matches.size() == 5 && dino_reference::kDecodes[2].matches[4] == 1,
           "the fixed arrays give a few matches and, above 0.99, the one whose logit is past the clip");
    const std::vector<std::vector<DinoMatch>> twoPhrases{all[1], all[3]};
    for (const dino_reference::MergeCase &c : dino_reference::kMerges) {
        const std::vector<DinoMatch> got = dinoMerge(twoPhrases, c.maxResults);
        bool who = got.size() == c.phrase.size();
        for (std::size_t i = 0; who && i < got.size(); ++i)
            who = got[i].phrase == (c.phrase[i] == 0 ? "thing" : "other");
        expect(sameMatches(got, c.matches) && who, "the merge of two phrases keeping " + std::to_string(c.maxResults) + " is the pack's");
        expect(dinoBoxLines(got) == c.lines, "its box lines are the pack's");
    }
}

OnnxGraph graphOf(std::vector<OnnxValue> inputs, std::vector<OnnxValue> outputs) {
    OnnxGraph g;
    g.ok = true;
    g.inputs = std::move(inputs);
    g.outputs = std::move(outputs);
    return g;
}

void graphs() {
    const std::vector<OnnxValue> inputs{{"pixel_values", 1, {1, 3, 800, 800}}, {"input_ids", 7, {1, -1}}, {"token_type_ids", 7, {1, -1}},
                                        {"attention_mask", 7, {1, -1}}, {"pixel_mask", 7, {1, 800, 800}}};
    const std::vector<OnnxValue> outputs{{"logits", 1, {1, 900, 256}}, {"pred_boxes", 1, {1, 900, 4}}};
    expect(dinoGraphError(graphOf(inputs, outputs)).empty(), "the real model's inputs and outputs are accepted");
    const std::vector<OnnxValue> small{{"pixel_values", 1, {1, 3, 32, 32}}}, dynamic{{"pixel_values", 1, {1, 3, -1, -1}}};
    expect(dinoSide(graphOf(inputs, outputs)) == 800 && dinoSide(graphOf(small, {})) == 32 && dinoSide(graphOf(dynamic, {})) == 800,
           "the side is the graph's, else 800");
    std::vector<OnnxValue> half = inputs;
    half[0].elemType = 10;
    expect(dinoGraphError(graphOf(half, outputs)).empty(), "a float16 picture input is accepted");
    const std::vector<OnnxValue> bare{inputs[0], inputs[1]};
    expect(dinoGraphError(graphOf(bare, outputs)).empty() && dinoTakes(graphOf(bare, outputs), "input_ids") && !dinoTakes(graphOf(bare, outputs), "pixel_mask"),
           "the optional inputs may be missing");
    expect(dinoGraphError(OnnxGraph{}).find("not an ONNX model") != std::string::npos, "a file with no graph is refused");
    const std::vector<OnnxValue> pictureOnly{inputs[0]};
    expect(dinoGraphError(graphOf(pictureOnly, outputs)).find("pixel_values and input_ids") != std::string::npos, "no text input is refused");
    std::vector<OnnxValue> wrong = inputs;
    wrong[1].elemType = 1;
    expect(dinoGraphError(graphOf(wrong, outputs)).find("input_ids") != std::string::npos, "float ids are refused");
    wrong = inputs;
    wrong.push_back({"extra", 1, {1}});
    expect(dinoGraphError(graphOf(wrong, outputs)).find("\"extra\"") != std::string::npos, "an input nothing feeds is refused");
    const std::vector<OnnxValue> oneOutput{outputs[0]};
    expect(dinoGraphError(graphOf(inputs, oneOutput)).find("logits and pred_boxes") != std::string::npos, "a missing pred_boxes is refused");
    expect(dinoImageError(0, 5).find("empty") != std::string::npos && dinoImageError(16385, 5).find("at most 16384") != std::string::npos &&
               dinoImageError(16384, 16384).empty(),
           "a picture's size is checked");
}

} // namespace

int main() {
    vocabulary();
    tokenizer();
    query();
    text();
    input();
    decode();
    graphs();
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
