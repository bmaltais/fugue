// Op reconstruct (capability image.reconstruct): VGGT through ONNX Runtime (spec 8.1), a picture to its point cloud as a PLY. The pure parts
// are reconstruct.h. Registered in registry.cpp.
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
#include "../onnx_image.h"
#include "../restore.h"
#include "../reconstruct.h"
#endif


namespace fugue_ops {
namespace {

#ifdef FUGUE_HELPER_ONNX
struct VggtOutputs {
    std::vector<float> pose, depth, confidence;
    std::string device; // where it ran: cuda or cpu
};

// One session for the job, on CUDA when `cuda`, released before it returns so the card is the next model's.
VggtOutputs runVggt(const fs::path &model, const std::string &inputName, int inputType, const fugue_helper::VggtInput &input, bool cuda,
                    bool cudaRequired, const Hooks &hooks) {
    const std::string file = model.filename().string();
    const auto started = std::chrono::steady_clock::now();
    OnnxSession opened = openOnnxSession(model, cuda, cudaRequired, "reconstruct");
    const std::unique_ptr<Ort::Session> &session = opened.session;
    VggtOutputs out;
    out.device = opened.device;
    if (hooks.progress)
        hooks.progress(fugue_helper::kReconstructLoaded);
    const auto loaded = std::chrono::steady_clock::now();

    const std::array<int64_t, 4> shape{1, 3, fugue_helper::kVggtSide, fugue_helper::kVggtSide};
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::Float16_t> half;
    std::vector<float> floats = input.chw; // CreateTensor does not copy, and wants a mutable buffer
    Ort::Value tensor{nullptr};
    if (inputType == 10) {
        half.reserve(floats.size());
        for (const float v : floats)
            half.emplace_back(v);
        tensor = Ort::Value::CreateTensor<Ort::Float16_t>(cpu, half.data(), half.size(), shape.data(), shape.size());
    } else {
        tensor = Ort::Value::CreateTensor<float>(cpu, floats.data(), floats.size(), shape.data(), shape.size());
    }
    const char *inputNames[] = {inputName.c_str()};
    const char *outputNames[] = {"pose_enc", "depth", "depth_conf"};
    Ort::RunOptions run;
    std::vector<Ort::Value> results;
    {
        const StopScope stop(hooks, run, "reconstruct");
        try {
            results = session->Run(run, inputNames, &tensor, 1, outputNames, 3);
        } catch (const Ort::Exception &e) {
            if (hooks.cancelled && hooks.cancelled())
                fail("cancelled", "reconstruct was cancelled");
            failOnnx(e, "running " + file);
        }
    }
    std::fprintf(stderr, "fugue-helper: reconstruct on %s: session %.2f s, run %.2f s\n", out.device.c_str(),
                 std::chrono::duration<double>(loaded - started).count(),
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
    const size_t plane = size_t(fugue_helper::kVggtSide) * fugue_helper::kVggtSide;
    out.pose = outputFloats(results[0], "pose_enc", 9, file);
    out.depth = outputFloats(results[1], "depth", plane, file);
    out.confidence = outputFloats(results[2], "depth_conf", plane, file);
    return out; // the session ends here: its device memory goes back
}
#endif

json runReconstruct(const json &request, ModelRoom &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot reconstruct");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot reconstruct: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for reconstruct");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");

    // The model: the .onnx graph, its weights beside it. The weights file named instead means the graph beside it.
    fs::path path = model;
    std::error_code ec;
    if (path.extension() == ".onnx_data") {
        fs::path graphFile = path;
        graphFile.replace_extension(".onnx");
        if (!fs::is_regular_file(graphFile, ec))
            fail("model_missing", graphFile.filename().string() + " (the model's graph) is not beside its weights " + path.filename().string());
        path = graphFile;
    }
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph graph;
    checkModelFile(path, weights, graph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::vggtGraphError(g); });
    // The picture: a transparent part white, as VGGT's loader makes it.
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + input);
    std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
    if (const std::string why = fugue_helper::reconstructImageError(width, height); !why.empty())
        fail("input_invalid", why);
    const std::vector<uint8_t> rgb = fugue_helper::overWhite(pixels, size_t(width) * height);
    pixelsOwner.reset();
    const fugue_helper::VggtInput vggtIn = fugue_helper::vggtInput(rgb.data(), width, height);
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "reconstruct was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kReconstructChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    // Room for twice the weights: the job peaks at about 1.4 times them on the card (measured: 2.4 GB of fp16 weights, 3.4 GB).
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) * 2);
    VggtOutputs outputs;
    try {
        outputs = runVggt(path, graph.inputs.front().name, graph.inputs.front().elemType, vggtIn, cuda, device == "cuda", hooks);
    } catch (const Failure &failure) {
        // The engine's loaded models may hold the memory it needs: free them, and try once more.
        if (failure.code != "out_of_memory" || !cuda || !contexts.dropAll())
            throw;
        outputs = runVggt(path, graph.inputs.front().name, graph.inputs.front().elemType, vggtIn, cuda, device == "cuda", hooks);
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kReconstructRan);
    const fugue_helper::PointCloud cloud =
        fugue_helper::vggtPoints(vggtIn, outputs.depth.data(), outputs.confidence.data(), outputs.pose.data(), width, height);
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    {
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        const std::string bytes = fugue_helper::pointCloudPly(cloud, outputs.device);
        file.write(bytes.data(), std::streamsize(bytes.size()));
        file.close(); // a full disk may only be told here
        if (!file) {
            removeQuietly(part);
            fail("helper_failed", "cannot write " + part);
        }
    }
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"points", out}}})}};
#endif
}

} // namespace

const OpSpec &reconstructOp() {
    static const OpSpec spec = [] {
        OpSpec s;
        s.op = "reconstruct";
        s.capability = "image.reconstruct";
        s.outputFile = "points.ply";
        s.needs = Needs::OnnxRuntime;
        s.outputs = {{"points", "ply"}};
        s.modelFolders = {{"model_path", {"vggt"}, false}};
        s.run = runReconstruct;
        return s;
    }();
    return spec;
}

} // namespace fugue_ops
