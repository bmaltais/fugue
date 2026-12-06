// Op removeobject (capability image.removeobject): LaMa through ONNX Runtime (spec 8.1), a picture and a mask to the picture with the masked
// part filled from what surrounds it. Registered in registry.cpp.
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
#include "../lama.h"
#include "../lama_run.h"
#include "../onnx_image.h"
#endif
#include "../restore.h"


namespace fugue_ops {
namespace {

// image.removeobject: LaMa through ONNX Runtime (spec 8.1), on the processor or CUDA. The pure parts are lama.h, the session's run lama_run.h.
// The pattern of birefnet's op (removebg.cpp) with a second picture, the mask: both are checked from their headers before anything loads.
json runRemoveObject(const json &request, ModelRoom &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot remove an object");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot remove an object: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for removeobject");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");

    const fs::path path = model;
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph graph;
    checkModelFile(path, weights, graph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::lamaGraphError(g); });
    const std::string file = path.filename().string();
    const std::string imagePath = required(request, "image");
    const std::string maskPath = required(request, "mask");
    int width = 0, height = 0, channels = 0, maskWidth = 0, maskHeight = 0, maskChannels = 0;
    // The sizes are read from the headers and judged before anything is decoded: a huge one must not take gigabytes first.
    if (!stbi_info(imagePath.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + imagePath);
    if (const std::string why = fugue_helper::lamaImageError("picture", width, height); !why.empty())
        fail("input_invalid", why);
    if (!stbi_info(maskPath.c_str(), &maskWidth, &maskHeight, &maskChannels))
        fail("input_invalid", "cannot read the mask " + maskPath);
    if (const std::string why = fugue_helper::lamaImageError("mask", maskWidth, maskHeight); !why.empty())
        fail("input_invalid", why);
    unsigned char *pixels = stbi_load(imagePath.c_str(), &width, &height, &channels, 4);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + imagePath);
    std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
    const bool hasAlpha = channels == 2 || channels == 4;
    unsigned char *maskPixels = stbi_load(maskPath.c_str(), &maskWidth, &maskHeight, &maskChannels, 4);
    if (!maskPixels)
        fail("input_invalid", "cannot read the mask " + maskPath);
    const std::vector<uint8_t> maskGray = fugue_helper::grayOf(maskPixels, std::size_t(maskWidth) * maskHeight);
    stbi_image_free(maskPixels);
    if (!fugue_helper::lamaMaskHasHole(maskGray))
        fail("input_invalid", "The mask is empty: paint what to remove in white.");
    const std::vector<uint8_t> mask = fugue_helper::lamaMaskAtPicture(maskGray, maskWidth, maskHeight, width, height);
    const int side = fugue_helper::lamaSide(graph);
    fugue_helper::LamaInput input = fugue_helper::lamaInput(pixels, mask, width, height, side);
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "removeobject was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kLamaChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    constexpr size_t kWorkBytes = size_t(2000) << 20; // what a 512 x 512 run takes beside the weights (an estimate: not measured)
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) + kWorkBytes);

    const auto once = [&]() {
        const auto started = std::chrono::steady_clock::now();
        OnnxSession opened = openOnnxSession(path, cuda, device == "cuda", "removeobject");
        if (hooks.progress)
            hooks.progress(fugue_helper::kLamaLoaded);
        const auto loaded = std::chrono::steady_clock::now();
        Ort::RunOptions run;
        fugue_helper::OnnxImageOutput output;
        {
            const StopScope stop(hooks, run, "removeobject");
            try {
                output = fugue_helper::runLama(*opened.session, graph, input, side, run);
            } catch (const Ort::Exception &e) {
                if (hooks.cancelled && hooks.cancelled())
                    fail("cancelled", "removeobject was cancelled");
                failOnnx(e, "running " + file);
            } catch (const fugue_helper::OnnxOutputError &e) {
                fail("model_unsupported", file + ": " + e.what());
            }
        }
        std::fprintf(stderr, "fugue-helper: removeobject on %s: session %.2f s, run %.2f s\n", opened.device.c_str(),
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
        hooks.progress(fugue_helper::kLamaRan);
    const std::vector<uint8_t> rgb = fugue_helper::lamaComposite(pixels, mask, width, height, output.values.data(), side, input);
    // The picture's own alpha is kept (the pack's putalpha).
    const int outChannels = hasAlpha ? 4 : 3;
    std::vector<uint8_t> out8(std::size_t(width) * height * outChannels);
    for (std::size_t i = 0; i < std::size_t(width) * height; ++i) {
        for (int ch = 0; ch < 3; ++ch)
            out8[i * outChannels + std::size_t(ch)] = rgb[i * 3 + std::size_t(ch)];
        if (hasAlpha)
            out8[i * 4 + 3] = pixels[i * 4 + 3];
    }
    pixelsOwner.reset();
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    if (!stbi_write_png(part.c_str(), width, height, outChannels, out8.data(), width * outChannels)) {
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
    return {{"outputs", json::array({json{{"image", out}}})}};
#endif
}

} // namespace

const OpSpec &removeobjectOp() {
    static const OpSpec spec = [] {
        OpSpec s;
        s.op = "removeobject";
        s.capability = "image.removeobject";
        s.outputFile = "image.png";
        s.needs = Needs::OnnxRuntime;
        s.outputs = {{"image", "png"}};
        s.modelFolders = {{"model_path", {"lama"}, false}};
        s.run = runRemoveObject;
        return s;
    }();
    return spec;
}

} // namespace fugue_ops
