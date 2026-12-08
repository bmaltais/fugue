// Where the helper finds ONNX Runtime, which CUDA libraries it opens before the CUDA provider, and the plain words for a CUDA that cannot start.
// Pure: no ONNX Runtime, no dlopen (the load itself is in ops/onnx_support.h).
//
// The portable tarballs carry ONNX Runtime in lib/ (bin/package-helper): the CUDA one its GPU build with cuRAND, NVRTC and cuDNN 9 beside it,
// the Vulkan and CPU ones its CPU build.
#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace fugue_helper {

// The ONNX Runtime libraries to try, in order: FUGUE_ONNXRUNTIME (`envLibrary`) when set, the one beside the binary, the one in its lib/ (the
// tarball's), then the loader's own search (a system ONNX Runtime).
inline std::vector<std::string> onnxRuntimeCandidates(const std::string &envLibrary, const std::string &binaryDir) {
    std::vector<std::string> names;
    if (!envLibrary.empty())
        names.push_back(envLibrary);
    if (!binaryDir.empty()) {
        names.push_back(binaryDir + "/libonnxruntime.so.1");
        names.push_back(binaryDir + "/lib/libonnxruntime.so.1");
    }
    names.push_back("libonnxruntime.so.1");
    names.push_back("libonnxruntime.so");
    return names;
}

// Whether `library`, the ONNX Runtime that opened, is the helper's own (beside the binary or in its lib/): a CUDA library missing then means a
// broken install of the helper, not a CUDA to install.
inline bool onnxRuntimeBundled(const std::string &library, const std::string &binaryDir) {
    return !binaryDir.empty() && (library == binaryDir + "/libonnxruntime.so.1" || library == binaryDir + "/lib/libonnxruntime.so.1");
}

// The CUDA libraries to open, in order, by full path in `folder` (the folder of the ONNX Runtime that opened), out of `files` (the names in it):
// NVRTC, cuRAND and cuDNN, before the provider (ONNX Runtime opens it; its RUNPATH finds the rest there). Opened by hand so a system cuDNN never
// takes the place of the one beside the provider, and NVRTC because cuBLASLt asks for it by name when a card needs kernels compiled at run time,
// and only a library already loaded is found that way. Only the versioned names ("libcudnn.so.9"), never "libcudnn_graph" and the other parts,
// which cuDNN opens itself from where it sits.
inline std::vector<std::string> cudaPreload(const std::string &folder, const std::vector<std::string> &files) {
    static const char *const stems[] = {"libnvrtc.so.", "libcurand.so.", "libcudnn.so."};
    std::vector<std::string> order;
    for (const char *stem : stems) {
        const std::string prefix = stem;
        std::string best; // the shortest name with the stem: the soname ("libcudnn.so.9"), not "libcudnn.so.9.29.0"
        for (const std::string &file : files)
            if (file.compare(0, prefix.size(), prefix) == 0 && (best.empty() || file.size() < best.size()))
                best = file;
        if (!best.empty())
            order.push_back(folder + "/" + best);
    }
    return order;
}

// A CUDA failure from ONNX Runtime or the loader as one plain sentence: what is missing and what to do. Empty when the text is none of the
// known kinds (the caller keeps its own). `bundled` says whether the ONNX Runtime in use is the helper's own (then the remedy is a reinstall).
inline std::string plainCudaFailure(const std::string &raw, bool bundled) {
    std::string text = raw;
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto has = [&](const char *part) { return text.find(part) != std::string::npos; };
    if (has("driver version is insufficient") || has("cuda driver version") || has("driver is too old") || has("cudaerrorinsufficientdriver"))
        return "the NVIDIA driver is too old for this CUDA; update the driver (580 or newer for CUDA 13), or use the processor";
    const struct {
        const char *needle;
        const char *name;
    } libraries[] = {{"libcudnn", "cuDNN"},  {"libcublaslt", "cuBLAS"}, {"libcublas", "cuBLAS"},      {"libcudart", "the CUDA runtime"},
                     {"libcurand", "cuRAND"}, {"libnvrtc", "NVRTC"},     {"libnvjitlink", "nvJitLink"}, {"libcufft", "cuFFT"}};
    if (has("cannot open shared object file") || has("dlopen failed") || has("failed to load library"))
        for (const auto &library : libraries)
            if (has(library.needle))
                return std::string(library.name) + " is missing for ONNX Runtime's CUDA provider; " +
                       (bundled ? "reinstall the CUDA helper, which carries it" : "install CUDA 13 and cuDNN 9 (on Arch: cuda and cudnn)") +
                       ", or use the processor";
    return {};
}

} // namespace fugue_helper
