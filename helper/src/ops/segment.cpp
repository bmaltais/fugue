// Op segment (capability image.segment): SAM 2.1 through ONNX Runtime (spec 8.1), a picture and prompts to the mask of the object they name.
// Registered in registry.cpp.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "json.hpp"
#include "stb_image.h"
#include "stb_image_write.h"

#include "op.h"
#include "onnx_support.h"
#ifdef FUGUE_HELPER_ONNX
#include "../birefnet.h"
#include "../onnx_image.h"
#include "../restore.h"
#include "../sam.h"
#include "../sam_run.h"
#include "../sam_zip.h"
#endif
#include "../sha256.h"
#include "segment.h"


using fugue_helper::Sha256;

namespace fugue_ops {

fs::path &samUnpackRoot() {
    static fs::path root;
    return root;
}

namespace {

#ifdef FUGUE_HELPER_ONNX
// The SAM embeddings of the last pictures, kept between jobs (a click after a click on the same picture runs the decoder alone).
fugue_helper::SamEmbeddingCache &samEmbeddings() {
    static fugue_helper::SamEmbeddingCache cache;
    return cache;
}
#endif

// image.segment: SAM 2.1 through ONNX Runtime (spec 8.1), on the processor or CUDA. The pure parts are sam.h (prompts, choice among the
// masks, the mask) and sam_zip.h (the bundle), the runs sam_run.h. The encoder runs once per picture: its embeddings are kept for the
// last two (by the bundle's and the picture's identity), so a change of points is the decoder's work alone.
json runSegment(const json &request, ModelRoom &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot segment");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot segment: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for segment");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");
    for (const char *flag : {"invert", "soft"})
        if (!params.value(flag, json(false)).is_boolean())
            fail("input_invalid", std::string(flag) + " must be true or false");
    std::string texts[3];
    int index = 0;
    for (const char *name : {"positive", "negative", "box"}) {
        const json value = params.value(name, json(""));
        if (!value.is_string())
            fail("input_invalid", std::string(name) + " must be text");
        texts[index++] = value.get<std::string>();
    }

    const fs::path bundle = model;
    std::error_code ec;
    if (!fs::is_regular_file(bundle, ec))
        fail("model_missing", "no model file " + bundle.string());
    const std::string file = bundle.filename().string();
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    // The size is read from the header and judged before the picture is decoded: a huge one must not take gigabytes first.
    if (!stbi_info(input.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + input);
    if (const std::string why = fugue_helper::birefnetImageError(width, height); !why.empty())
        fail("input_invalid", why);
    fugue_helper::SamPrompts prompts;
    if (const std::string why = fugue_helper::samParsePrompts(texts[0], texts[1], texts[2], width, height, prompts); !why.empty())
        fail("input_invalid", why);

    // The bundle's two graphs, unpacked once; each is checked like any ONNX model before anything loads.
    fs::path root = samUnpackRoot();
    if (root.empty()) {
        const char *xdg = std::getenv("XDG_CACHE_HOME");
        const char *home = std::getenv("HOME");
        if (xdg && *xdg)
            root = fs::path(xdg) / "fugue-helper";
        else if (home && *home)
            root = fs::path(home) / ".cache" / "fugue-helper";
        else
            fail("input_invalid", "no cache folder to unpack " + file + " in (no --cache, XDG_CACHE_HOME or HOME)");
        root /= "unpacked";
    }
    fs::create_directories(root, ec);
    std::string why;
    const fugue_helper::SamUnpacked unpacked = fugue_helper::samUnpack(bundle, root, why);
    if (unpacked.encoder.empty())
        fail(unpacked.code, why);
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph encoderGraph, decoderGraph;
    try {
        checkModelFile(unpacked.encoder, weights, encoderGraph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::samEncoderGraphError(g); });
        checkModelFile(unpacked.decoder, weights, decoderGraph,
                       [&](const fugue_helper::OnnxGraph &g) { return fugue_helper::samDecoderGraphError(g, encoderGraph); });
    } catch (const Failure &) {
        fugue_helper::samForget(unpacked.encoder); // a graph that fails its checks is not kept: the next job unpacks the bundle again
        throw;
    }
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "segment was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kSamChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    constexpr size_t kWorkBytes = size_t(2500) << 20; // what a 1024 x 1024 encoder run takes beside the weights (an estimate: not measured)
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) + kWorkBytes);

    // The embeddings: kept ones, or the encoder's run on this picture.
    std::string key;
    {
        std::ifstream in(input, std::ios::binary);
        if (!in)
            fail("input_invalid", "cannot read the image " + input);
        Sha256 hash;
        std::vector<unsigned char> chunk(1u << 20);
        while (in) {
            in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            hash.update(chunk.data(), static_cast<size_t>(in.gcount()));
        }
        key = fs::path(unpacked.encoder).parent_path().filename().string() + "|" + hash.hex();
    }
    std::shared_ptr<const fugue_helper::SamEmbedding> embedding = samEmbeddings().find(key);
    if (!embedding) {
        unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
        if (!pixels)
            fail("input_invalid", "cannot read the image " + input);
        std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
        const auto [modelHeight, modelWidth] = fugue_helper::birefnetSize(encoderGraph);
        const std::vector<float> chw = fugue_helper::birefnetInput(pixels, width, height, modelHeight, modelWidth);
        pixelsOwner.reset();
        const auto encodeOnce = [&]() {
            const auto started = std::chrono::steady_clock::now();
            OnnxSession opened = openOnnxSession(unpacked.encoder, cuda, device == "cuda", "segment");
            if (hooks.progress)
                hooks.progress(fugue_helper::kSamLoaded);
            const auto loaded = std::chrono::steady_clock::now();
            Ort::RunOptions run;
            fugue_helper::SamEmbedding result;
            {
                const StopScope stop(hooks, run, "segment");
                try {
                    result = fugue_helper::runSamEncoder(*opened.session, encoderGraph, chw, modelHeight, modelWidth, run);
                } catch (const Ort::Exception &e) {
                    if (hooks.cancelled && hooks.cancelled())
                        fail("cancelled", "segment was cancelled");
                    failOnnx(e, "running " + file + " (encoder)");
                } catch (const fugue_helper::OnnxOutputError &e) {
                    fail("model_unsupported", file + ": " + e.what());
                }
            }
            std::fprintf(stderr, "fugue-helper: segment encoder on %s: session %.2f s, run %.2f s\n", opened.device.c_str(),
                         std::chrono::duration<double>(loaded - started).count(),
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
            return result; // the session ends here: its device memory goes back
        };
        fugue_helper::SamEmbedding fresh;
        try {
            fresh = encodeOnce();
        } catch (const Failure &failure) {
            // The engine's loaded models may hold the memory it needs: free them, and try once more.
            if (failure.code != "out_of_memory" || !cuda || !contexts.dropAll())
                throw;
            fresh = encodeOnce();
        }
        samEmbeddings().put(key, fresh);
        embedding = std::make_shared<const fugue_helper::SamEmbedding>(std::move(fresh));
    } else if (hooks.progress) {
        hooks.progress(fugue_helper::kSamLoaded);
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kSamEncoded);

    // The decoder: one small session for the job, run once per object (twice for a box that needs its centre as a point).
    OnnxSession opened = openOnnxSession(unpacked.decoder, cuda, device == "cuda", "segment");
    Ort::RunOptions run;
    fugue_helper::SamPlane union_;
    {
        const StopScope stop(hooks, run, "segment");
        const auto decode = [&](const fugue_helper::SamObject &object) {
            std::vector<float> coords, labels;
            fugue_helper::samDecoderPrompts(object, width, height, coords, labels);
            try {
                return fugue_helper::runSamDecoder(*opened.session, decoderGraph, *embedding, std::move(coords), std::move(labels), run);
            } catch (const Ort::Exception &e) {
                if (hooks.cancelled && hooks.cancelled())
                    fail("cancelled", "segment was cancelled");
                failOnnx(e, "running " + file + " (decoder)");
            } catch (const fugue_helper::OnnxOutputError &e) {
                fail("model_unsupported", file + ": " + e.what());
            }
        };
        for (const fugue_helper::SamObject &object : fugue_helper::samObjects(prompts)) {
            fugue_helper::samUnion(union_, fugue_helper::samLook(decode, object, width, height));
            if (hooks.cancelled && hooks.cancelled())
                fail("cancelled", "segment was cancelled");
        }
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kSamDecoded);
    const std::vector<uint8_t> mask = fugue_helper::samMask(union_, width, height, params.value("invert", false), params.value("soft", false));
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    if (!stbi_write_png(part.c_str(), width, height, 1, mask.data(), width)) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + part);
    }
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"mask", out}}})}};
#endif
}

} // namespace

const OpSpec &segmentOp() {
    static const OpSpec spec = [] {
        OpSpec s;
        s.op = "segment";
        s.capability = "image.segment";
        s.outputFile = "mask.png";
        s.needs = Needs::OnnxRuntime;
        s.outputs = {{"mask", "png"}};
        s.modelFolders = {{"model_path", {"sam2"}, false}};
        s.zipFolders = {"sam2"};
        s.run = runSegment;
        return s;
    }();
    return spec;
}

} // namespace fugue_ops
