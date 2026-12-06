// Op find (capability image.find): GroundingDINO through ONNX Runtime (spec 8.1), a picture and words to the boxes of what the words name.
// Registered in registry.cpp.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "json.hpp"
#include "stb_image.h"

#include "op.h"
#include "onnx_support.h"
#ifdef FUGUE_HELPER_ONNX
#include "../bert_vocab.h"
#include "../dino.h"
#include "../dino_run.h"
#include "../wordpiece.h"
#endif
#include "../restore.h"

namespace fugue_ops {
namespace {

#ifdef FUGUE_HELPER_ONNX
const fugue_helper::WordPiece &tokenizer() {
    static const fugue_helper::WordPiece tokens(std::string_view(fugue_helper::kBertUncasedVocab, fugue_helper::kBertUncasedVocabSize));
    return tokens;
}

// A file written beside, then renamed: whole or not there.
void writeWhole(const std::string &out, const std::string &content) {
    const std::string part = out + ".part";
    {
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        file << content;
        if (!file) {
            file.close();
            removeQuietly(part);
            fail("helper_failed", "cannot write " + part);
        }
    }
    std::error_code ec;
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
}
#endif

// image.find: GroundingDINO through ONNX Runtime (spec 8.1), on the processor or CUDA. The pure parts are dino.h (the query, the text, the
// picture's input, the boxes) and wordpiece.h, the run dino_run.h. One run of the model for each phrase of the query (with several phrases in
// one prompt the model scores the later ones far lower), the matches merged best first.
json runFind(const json &request, ModelRoom &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot find things by their words");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot find things by their words: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for find");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");
    const json thresholdValue = params.value("threshold", json(0.3));
    if (!thresholdValue.is_number() || !(thresholdValue.get<double>() >= 0.0 && thresholdValue.get<double>() <= 1.0))
        fail("input_invalid", "threshold must be a number from 0 to 1");
    const double threshold = thresholdValue.get<double>();
    const json maxValue = params.value("max_results", json(0));
    if (!maxValue.is_number_integer() || maxValue.get<int64_t>() < 0 || maxValue.get<int64_t>() > 10000)
        fail("input_invalid", "max_results must be a whole number from 0 to 10000");
    const int maxResults = int(maxValue.get<int64_t>());
    const json queryValue = params.value("query", json(""));
    if (!queryValue.is_string())
        fail("input_invalid", "query must be text");
    const std::string query = queryValue.get<std::string>();
    if (!fugue_helper::isValidUtf8(query))
        fail("input_invalid", "the query is not valid UTF-8");
    const std::vector<std::string> phrases = fugue_helper::dinoPhrases(query);
    if (phrases.empty())
        fail("input_invalid", "Nothing to find. Say what to look for in Query, for example: red balloon");
    if (phrases.size() > size_t(fugue_helper::kDinoMaxPhrases))
        fail("input_invalid", "the query has " + std::to_string(phrases.size()) + " phrases; at most " + std::to_string(fugue_helper::kDinoMaxPhrases));
    if (!tokenizer().ok())
        fail("helper_failed", "the helper's word list is not a BERT vocabulary");
    std::vector<fugue_helper::DinoText> texts;
    for (const std::string &phrase : phrases) {
        fugue_helper::DinoText text = fugue_helper::dinoText(phrase, tokenizer());
        if (!text.error.empty())
            fail("input_invalid", text.error);
        texts.push_back(std::move(text));
    }

    const fs::path path = model;
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph graph;
    checkModelFile(path, weights, graph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::dinoGraphError(g); });
    const std::string file = path.filename().string();
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    // The size is read from the header and judged before the picture is decoded: a huge one must not take gigabytes first.
    if (!stbi_info(input.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + input);
    if (const std::string why = fugue_helper::dinoImageError(width, height); !why.empty())
        fail("input_invalid", why);
    unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + input);
    std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
    const int side = fugue_helper::dinoSide(graph);
    fugue_helper::DinoInput picture = fugue_helper::dinoInput(pixels, width, height, side);
    pixelsOwner.reset();
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "find was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kDinoChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    constexpr size_t kWorkBytes = size_t(1500) << 20; // what an 800 x 800 run takes beside the weights (an estimate: not measured)
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) + kWorkBytes);

    const auto once = [&]() {
        const auto started = std::chrono::steady_clock::now();
        OnnxSession opened = openOnnxSession(path, cuda, device == "cuda", "find");
        if (hooks.progress)
            hooks.progress(fugue_helper::kDinoLoaded);
        const auto loaded = std::chrono::steady_clock::now();
        Ort::RunOptions run;
        std::vector<std::vector<fugue_helper::DinoMatch>> perPhrase;
        {
            const StopScope stop(hooks, run, "find");
            for (size_t n = 0; n < phrases.size(); ++n) {
                const fugue_helper::DinoText &text = texts[n];
                fugue_helper::DinoOutput output;
                try {
                    output = fugue_helper::runDino(*opened.session, graph, picture, side, text.ids, run);
                } catch (const Ort::Exception &e) {
                    if (hooks.cancelled && hooks.cancelled())
                        fail("cancelled", "find was cancelled");
                    failOnnx(e, "running " + file);
                } catch (const fugue_helper::OnnxOutputError &e) {
                    fail("model_unsupported", file + ": " + e.what());
                }
                if (output.tokens < size_t(text.spanEnd))
                    fail("model_unsupported", file + ": its logits have " + std::to_string(output.tokens) + " columns, fewer than the phrase's word pieces");
                perPhrase.push_back(fugue_helper::dinoDecode(output.logits.data(), output.queries, output.tokens, output.boxes.data(), text.spanStart,
                                                            text.spanEnd, phrases[n], width, height, threshold));
                if (hooks.progress)
                    hooks.progress(fugue_helper::kDinoLoaded + (fugue_helper::kDinoRan - fugue_helper::kDinoLoaded) * double(n + 1) / double(phrases.size()));
                if (hooks.cancelled && hooks.cancelled())
                    fail("cancelled", "find was cancelled");
            }
        }
        std::fprintf(stderr, "fugue-helper: find on %s: session %.2f s, %zu run(s) %.2f s\n", opened.device.c_str(),
                     std::chrono::duration<double>(loaded - started).count(), phrases.size(),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
        return perPhrase; // the session ends here: its device memory goes back
    };
    std::vector<std::vector<fugue_helper::DinoMatch>> perPhrase;
    try {
        perPhrase = once();
    } catch (const Failure &failure) {
        // The engine's loaded models may hold the memory it needs: free them, and try once more.
        if (failure.code != "out_of_memory" || !cuda || !contexts.dropAll())
            throw;
        perPhrase = once();
    }
    const std::vector<fugue_helper::DinoMatch> found = fugue_helper::dinoMerge(perPhrase, maxResults);

    // boxes.txt (the Segment node's Box input) and matches.json (each match's box, score and phrase, for the node's preview), whole or not at all.
    const std::string out = required(request, "output");
    json matches = json::array();
    for (const fugue_helper::DinoMatch &match : found)
        matches.push_back({{"box", {match.box[0], match.box[1], match.box[2], match.box[3]}}, {"score", match.score}, {"phrase", match.phrase}});
    const std::string matchesFile = (fs::path(out).parent_path() / "matches.json").string();
    writeWhole(matchesFile, matches.dump());
    try {
        writeWhole(out, fugue_helper::dinoBoxLines(found));
    } catch (...) {
        removeQuietly(matchesFile);
        throw;
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"boxes", out}}, json{{"matches", matchesFile}}})}};
#endif
}

} // namespace

const OpSpec &findOp() {
    static const OpSpec spec = [] {
        OpSpec s;
        s.op = "find";
        s.capability = "image.find";
        s.outputFile = "boxes.txt";
        s.needs = Needs::OnnxRuntime;
        s.outputs = {{"boxes", "txt"}, {"matches", "json"}};
        s.modelFolders = {{"model_path", {"grounding-dino"}, false}};
        s.run = runFind;
        return s;
    }();
    return spec;
}

} // namespace fugue_ops
