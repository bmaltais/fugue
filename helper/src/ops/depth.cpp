// Op depth (capability image.depth): Depth Anything V2 through ONNX Runtime (spec 8.1), a picture to its depth picture (gray, near light).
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
#include "../depth.h"
#include "../onnx_image.h"
#endif
#include "../restore.h"


namespace fugue_ops {
namespace {

// image.depth: Depth Anything V2 through ONNX Runtime (spec 8.1), on the processor or CUDA. The pure parts are depth.h, the session's run
// onnx_image.h. The pattern of removebg.cpp, with the model's size taken from the picture and `resolution`.
json runDepth(const json &request, ModelRoom &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot estimate depth");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot estimate depth: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for depth");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");
    const json resolutionValue = params.value("resolution", json(fugue_helper::kDepthDefaultResolution));
    if (!resolutionValue.is_number_integer() || resolutionValue.get<int64_t>() < fugue_helper::kDepthMinResolution ||
        resolutionValue.get<int64_t>() > fugue_helper::kDepthMaxResolution)
        fail("input_invalid", "resolution must be a whole number from " + std::to_string(fugue_helper::kDepthMinResolution) + " to " +
                                  std::to_string(fugue_helper::kDepthMaxResolution));
    const int resolution = int(resolutionValue.get<int64_t>());

    const fs::path path = model;
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph graph;
    checkModelFile(path, weights, graph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::depthGraphError(g); });
    const std::string file = path.filename().string();
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    // The size is read from the header and judged before the picture is decoded: a huge one must not take gigabytes first.
    if (!stbi_info(input.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + input);
    if (const std::string why = fugue_helper::depthImageError(width, height); !why.empty())
        fail("input_invalid", why);
    unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + input);
    std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
    const auto [modelHeight, modelWidth] = fugue_helper::depthModelSize(width, height, resolution);
    const std::vector<float> chw = fugue_helper::birefnetInput(pixels, width, height, modelHeight, modelWidth);
    pixelsOwner.reset();
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "depth was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kDepthChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    constexpr size_t kWorkBytes = size_t(1500) << 20; // what a run at 832 takes beside the weights (an estimate: not measured)
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) + kWorkBytes);

    const auto once = [&]() {
        const auto started = std::chrono::steady_clock::now();
        OnnxSession opened = openOnnxSession(path, cuda, device == "cuda", "depth");
        if (hooks.progress)
            hooks.progress(fugue_helper::kDepthLoaded);
        const auto loaded = std::chrono::steady_clock::now();
        Ort::RunOptions run;
        fugue_helper::OnnxImageOutput output;
        {
            const StopScope stop(hooks, run, "depth");
            try {
                output = fugue_helper::runOnnxImage(*opened.session, graph.inputs.front().name, graph.inputs.front().elemType, chw, modelHeight,
                                                    modelWidth, graph.outputs.front().name, run);
            } catch (const Ort::Exception &e) {
                if (hooks.cancelled && hooks.cancelled())
                    fail("cancelled", "depth was cancelled");
                failOnnx(e, "running " + file);
            } catch (const fugue_helper::OnnxOutputError &e) {
                fail("model_unsupported", file + ": " + e.what());
            }
        }
        std::fprintf(stderr, "fugue-helper: depth on %s: session %.2f s, run %.2f s\n", opened.device.c_str(),
                     std::chrono::duration<double>(loaded - started).count(),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
        return output; // the session ends here: its device memory goes back
    };
    fugue_helper::OnnxImageOutput output;
    try {
        output = once();
    } catch (const Failure &failure) {
        // The engine's loaded models may hold the memory it needs: free them, and try once more.
        if (failure.code != "out_of_memory" || !cuda || !contexts.dropAll())
            throw;
        output = once();
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kDepthRan);
    // One value a pixel: the last two dimensions are the plane's, and nothing else is more than 1 long.
    const size_t rank = output.shape.size();
    if (rank < 2 || output.shape[rank - 2] < 1 || output.shape[rank - 1] < 1 ||
        size_t(output.shape[rank - 2]) * size_t(output.shape[rank - 1]) != output.values.size())
        fail("model_unsupported", file + ": its output is not a plane of one value a pixel");
    const std::vector<uint8_t> picture =
        fugue_helper::depthPicture(output.values.data(), int(output.shape[rank - 1]), int(output.shape[rank - 2]), width, height);
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    if (!stbi_write_png(part.c_str(), width, height, 3, picture.data(), width * 3)) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + part);
    }
    std::error_code ec;
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"depth", out}}})}};
#endif
}

} // namespace

const OpSpec &depthOp() {
    static const OpSpec spec = [] {
        OpSpec s;
        s.op = "depth";
        s.capability = "image.depth";
        s.outputFile = "depth.png";
        s.needs = Needs::OnnxRuntime;
        s.outputs = {{"depth", "png"}};
        s.modelFolders = {{"model_path", {"depth-anything"}, false}};
        s.run = runDepth;
        return s;
    }();
    return spec;
}

} // namespace fugue_ops
