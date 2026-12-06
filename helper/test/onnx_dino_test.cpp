// One CPU run of ONNX Runtime through the code image.find uses (helper/src/dino_run.h, dino.h): the stand-in graph of the Find by Text
// pack's tests (test/fixtures/tiny-dino.onnx: pixel_values [1, 3, 32, 32], the text inputs, logits [1, 2, 256] and pred_boxes [1, 2, 4] that
// are constants: box 1, centre .25 .25 and size .5 .5, says 0.9 on the first query token; box 2, centre .75 .75, says 0.2) is read for its
// inputs and outputs, accepted by dinoGraphError, fed a picture and a phrase, and its output made matches. Built only where ONNX Runtime's
// headers and library are found; a library that does not start is a skip.
// Run: cmake --build build-helper-<backend> --target fugue-helper-onnx-dino-test && ctest --test-dir build-helper-<backend> -R onnx-dino

#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "bert_vocab.h"
#include "dino.h"
#include "dino_run.h"
#include "wordpiece.h"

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
        std::printf("usage: onnx-dino-test MODEL.onnx\n");
        return 2;
    }
    const std::filesystem::path model = argv[1];
    OnnxGraph graph;
    {
        std::ifstream in(model, std::ios::binary);
        graph = readOnnxGraph(in, std::filesystem::file_size(model));
    }
    expect(graph.ok && dinoGraphError(graph).empty(), "the stand-in graph is a GroundingDINO-shaped graph");
    const int side = dinoSide(graph);
    expect(side == 32, "its side is 32");
    if (failures)
        return 1;

    const WordPiece tokens(std::string_view(kBertUncasedVocab, kBertUncasedVocabSize));
    // A 40 x 30 picture.
    std::vector<uint8_t> rgba(40 * 30 * 4, 255);
    DinoInput picture = dinoInput(rgba.data(), 40, 30, side);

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
    const DinoText text = dinoText("thing", tokens);
    const DinoOutput out = runDino(*session, graph, picture, side, text.ids, run);
    expect(out.queries == 2 && out.tokens == 256 && out.boxes.size() == 8, "the output is [1, 2, 256] and [1, 2, 4]");

    const std::vector<DinoMatch> one = dinoDecode(out.logits.data(), out.queries, out.tokens, out.boxes.data(), text.spanStart, text.spanEnd, "thing", 40, 30, 0.3);
    expect(one.size() == 1 && std::fabs(one[0].score - 0.9) < 1e-5 && std::fabs(one[0].box[0]) < 1e-4 && std::fabs(one[0].box[2] - 20) < 1e-4 &&
               std::fabs(one[0].box[3] - 15) < 1e-4,
           "one match above 0.3: score 0.9, the box (0, 0, 20, 15) in the picture's pixels");
    const std::vector<DinoMatch> two = dinoDecode(out.logits.data(), out.queries, out.tokens, out.boxes.data(), text.spanStart, text.spanEnd, "thing", 40, 30, 0.1);
    expect(two.size() == 2 && std::fabs(two[1].score - 0.2) < 1e-5 && dinoBoxLines(two) == "0 0 20 15\n20 15 40 30", "two above 0.1, best first");
    expect(dinoDecode(out.logits.data(), out.queries, out.tokens, out.boxes.data(), text.spanStart, text.spanEnd, "thing", 40, 30, 0.95).empty(),
           "none above 0.95");
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
