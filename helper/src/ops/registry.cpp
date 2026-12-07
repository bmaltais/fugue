// The table of ops. A new op is its own file in this folder (an `OpSpec` factory) plus a declaration and a line here; main.cpp, `describe`
// and the model folders read it from here. An explicit table, not self-registration: a static registrar in an object file nothing else
// references can be dropped by the linker, and a missing op would be a silent one.
#include "op.h"

#include <algorithm>
#include <cstdio>

#include "onnx_support.h"

namespace fugue_ops {

const OpSpec &reconstructOp();
const OpSpec &removebgOp();
const OpSpec &segmentOp();
const OpSpec &findOp();
const OpSpec &removeobjectOp();
const OpSpec &depthOp();
const OpSpec &object3dOp();

const std::vector<const OpSpec *> &registeredOps() {
    static const std::vector<const OpSpec *> ops{&reconstructOp(), &removebgOp(), &segmentOp(), &findOp(), &removeobjectOp(), &depthOp(), &object3dOp()};
    return ops;
}

const OpSpec *findOpByName(const std::string &op) {
    for (const OpSpec *spec : registeredOps())
        if (op == spec->op)
            return spec;
    return nullptr;
}

const OpSpec *findOpByCapability(const std::string &capability) {
    for (const OpSpec *spec : registeredOps())
        if (capability == spec->capability)
            return spec;
    return nullptr;
}

bool opAvailable(const OpSpec &spec) {
    if (spec.needs == Needs::Nothing)
        return true;
#ifdef FUGUE_HELPER_ONNX
    // An ONNX CUDA add-on installed since ONNX Runtime opened here (or did not): a child process loads it (main.cpp runsInChild), so a plain
    // ONNX op is offered even when none opened here, and a CUDA op where a device shows.
    if (onnxRuntimeStale() && (spec.needs == Needs::OnnxRuntime || cudaDeviceShows()))
        return true;
    if (!onnxRuntime().ok)
        return false;
    if (spec.needs == Needs::OnnxRuntime)
        return true;
    // CUDA: the provider is built in, and a device shows (looked once). The model is far too slow on a processor. The provider library and
    // cuDNN are loaded by the first job, not here: one that does not load fails that job and says so.
    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    if (std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") == providers.end())
        return false;
    return cudaDeviceShows();
#else
    return false;
#endif
}

json onnxRuntimeVersion() {
#ifdef FUGUE_HELPER_ONNX
    if (onnxRuntime().ok)
        return onnxRuntime().version;
#endif
    return nullptr;
}

bool cudaDeviceShows() {
#ifdef FUGUE_HELPER_ONNX
    static const bool device = [] {
        const bool found = cudaDeviceExists();
        if (!found)
            std::fprintf(stderr, "fugue-helper: no CUDA device: the NVIDIA driver does not load or shows no device (the ops that need CUDA are not offered)\n");
        return found;
    }();
    return device;
#else
    return false;
#endif
}

bool onnxRuntimeOpened() {
#ifdef FUGUE_HELPER_ONNX
    return onnxRuntime().ok;
#else
    return false;
#endif
}

bool onnxRuntimeStale() {
#ifdef FUGUE_HELPER_ONNX
    if (!onnxRuntimeTried())
        return false;
    return fugue_helper::onnxAddonNewer(onnxRuntime().addonSeen, onnxRuntimeEnv(), binaryDir(), fileThere, fileText, fileIdentity);
#else
    return false;
#endif
}

} // namespace fugue_ops
