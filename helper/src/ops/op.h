// What an op of the helper is, and what every op file shares: its failure, its request reader, the hooks the server hands it, the room it
// asks for before it loads a model. An op is one file in this folder that defines `const OpSpec &<name>Op()` and has one line in
// registry.cpp; main.cpp finds ops there (by name for a request, by capability for a job) and reads from them the capability list
// `describe` advertises, the folders a model handle is looked for in, the files a job's result names and their format over HTTP.
// The ops that run on the engine itself (encode, sample, decode, vae_encode, generate, upscale, restore) stay in main.cpp.
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "json.hpp"
#include "stable-diffusion.h"

namespace fugue_ops {

namespace fs = std::filesystem;
using nlohmann::json;

struct Failure {
    std::string code;
    std::string message;
};

[[noreturn]] inline void fail(const std::string &code, const std::string &message) { throw Failure{code, message}; }

// A string field of the request that must be there.
inline std::string required(const json &request, const char *field) {
    if (!request.contains(field) || !request[field].is_string() || request[field].get<std::string>().empty())
        fail("input_invalid", std::string("\"") + field + "\" is required for " + request.value("op", ""));
    return request[field].get<std::string>();
}

// A half-written result does not stay behind.
inline void removeQuietly(const std::string &path) {
    std::error_code ignored;
    fs::remove(path, ignored);
}

// What a job tells the server it is running, and asks of it.
struct Hooks {
    // Told the context just before the generation (false from it: cancelled, do not start) and
    // null after it.
    std::function<bool(sd_ctx_t *)> running;
    // The same for a restore, which runs on a DGL context: told it before the run (false: cancelled) and
    // null after; the server cancels it with sd_dgl_ctx_cancel.
    std::function<bool(sd_dgl_ctx_t *)> runningDgl;
    // The same for a run outside the engine (a reconstruct's ONNX Runtime run): told how to stop it before it starts (false:
    // cancelled) and an empty function after; the server calls it on cancel, from its own thread.
    std::function<bool(std::function<void()>)> runningStop;
    // True once the job is cancelled: polled between the frames of an upscale, which has no
    // cancel inside a frame.
    std::function<bool()> cancelled;
    // The share of an upscale's frames done, 0 to 1 (a job of one image reports its tiles through
    // the library's own callback).
    std::function<void(double)> progress;
    // A preview frame of the sampling was written to this file (the request's "preview_file").
    std::function<void(const std::string &)> preview;
};

// The device memory the engine's loaded models hold, as an op outside the engine sees it: it asks for room before it loads its own
// model, and gives the others up when its load ran out of memory (the server's Contexts is this).
class ModelRoom {
public:
    virtual ~ModelRoom() = default;
    virtual void makeRoom(size_t needed) = 0;
    virtual bool dropAll() = 0; // false when nothing was held
};

// What an op needs of the machine to be offered by `describe`.
enum class Needs {
    Nothing,
    OnnxRuntime,     // the library opens here (the ops that run on the processor too)
    OnnxRuntimeCuda, // and its CUDA provider is built in, and an NVIDIA device shows
};

// The folders (under a models root) a handle of the context key is looked for in, beside the generic ones. `front`: before them, else after.
struct ModelFolders {
    const char *key;
    std::vector<std::string> folders;
    bool front;
};

// A name of a result's outputs and the format its file has over HTTP.
struct OutputType {
    const char *name;
    const char *format;
};

struct OpSpec {
    const char *op = "";             // the request's "op"
    const char *capability = "";     // the provider protocol's, as `describe` lists it
    const char *outputFile = "";     // the file the job writes in its output folder
    Needs needs = Needs::Nothing;
    std::vector<OutputType> outputs; // its result's names
    std::vector<ModelFolders> modelFolders;
    std::vector<const char *> contextKeys; // context options it adds to the ones a remote client may set
    std::vector<const char *> zipFolders;  // model folders whose .zip bundles are models (listed by `models`)
    json (*run)(const json &request, ModelRoom &room, const Hooks &hooks) = nullptr;
};

// Every op that has its own file, in the order `describe` lists their capabilities (registry.cpp).
const std::vector<const OpSpec *> &registeredOps();
const OpSpec *findOpByName(const std::string &op);
const OpSpec *findOpByCapability(const std::string &capability);
// Whether this helper offers it here: ONNX Runtime opens, and CUDA where the op needs it.
bool opAvailable(const OpSpec &spec);
// The ONNX Runtime version this helper runs with, or null.
json onnxRuntimeVersion();
// Whether the ONNX CUDA add-on on disk is newer than what this process saw when it opened ONNX Runtime (src/onnx_addon.h onnxAddonNewer):
// only a new process loads it. False before ONNX Runtime was first opened, and in a build without it.
bool onnxRuntimeStale();
// Whether ONNX Runtime opened in this process (opening it the first time). False in a build without it.
bool onnxRuntimeOpened();
// Whether the NVIDIA driver loads and shows a device (looked once). False in a build without ONNX Runtime.
bool cudaDeviceShows();

} // namespace fugue_ops
