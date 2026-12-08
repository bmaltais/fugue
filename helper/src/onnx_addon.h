// The ONNX CUDA add-on as the helper finds and loads it, and the plain words for a CUDA that cannot start. Pure: no ONNX Runtime, no
// dlopen, no driver (the caller reads the files and the driver and asks these). The load itself is in ops/onnx_support.h.
//
// The add-on (bin/package-onnx-cuda) is a folder with `lib/` (libonnxruntime.so.1, its CUDA provider, cuRAND, NVRTC, cuDNN) and
// `manifest.json`. The CUDA runtime and cuBLAS are not in it: the helper's own (onnxAddonHelperLibraries). The helper finds it at FUGUE_ONNXRUNTIME (the library inside it) or at <folder of the helper binary>/onnx-cuda/.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace fugue_helper {

// Whether a manifest.json is the add-on's own: it says "addon": "onnx-cuda" (bin/package-onnx-cuda writes it).
inline bool onnxAddonManifest(const std::string &manifest) {
    std::string::size_type at = manifest.find("\"addon\"");
    if (at == std::string::npos)
        return false;
    at = manifest.find(':', at + 7);
    if (at == std::string::npos)
        return false;
    at = manifest.find_first_not_of(" \t\r\n", at + 1);
    return at != std::string::npos && manifest.compare(at, 11, "\"onnx-cuda\"") == 0;
}

// The add-on's library folder, for the FUGUE_ONNXRUNTIME file the caller gave and the folder of the helper binary. `exists` says whether
// a file does, `read` gives a file's text. Empty when there is no add-on. The mark of the add-on is the manifest.json beside its lib/ that
// says so; any other folder with a CUDA provider (Arch's /usr/lib, ONNX Runtime's GPU release, pip's onnxruntime-gpu) is a system ONNX
// Runtime, which brings its CUDA from the system.
template <class Exists, class Read>
inline std::string onnxAddonLib(const std::string &envLibrary, const std::string &binaryDir, Exists &&exists, Read &&read) {
    std::string lib;
    if (!envLibrary.empty()) {
        const std::string::size_type slash = envLibrary.rfind('/');
        if (slash == std::string::npos || !exists(envLibrary))
            return {};
        lib = envLibrary.substr(0, slash);
    } else if (!binaryDir.empty()) {
        lib = binaryDir + "/onnx-cuda/lib";
        if (!exists(lib + "/libonnxruntime.so.1"))
            return {};
    } else {
        return {};
    }
    if (!exists(lib + "/libonnxruntime_providers_cuda.so") || !onnxAddonManifest(read(lib + "/../manifest.json")))
        return {};
    return lib;
}

// A file as the filesystem knows it (stat's device and inode): a reinstall puts a new file in place, so the same path is another file.
struct FileIdentity {
    unsigned long long device = 0, inode = 0;
    bool operator==(const FileIdentity &other) const { return device == other.device && inode == other.inode; }
};

// The add-on's libonnxruntime.so.1 as the helper finds it beside `binaryDir`, or none. `identify` gives a file's identity (nullopt: no file).
template <class Exists, class Read, class Identify>
inline std::optional<FileIdentity> onnxAddonIdentity(const std::string &binaryDir, Exists &&exists, Read &&read, Identify &&identify) {
    const std::string lib = onnxAddonLib({}, binaryDir, exists, read);
    if (lib.empty())
        return std::nullopt;
    return identify(lib + "/libonnxruntime.so.1");
}

// Whether the ONNX CUDA add-on beside the binary is not the one this process saw when it opened ONNX Runtime (`seen`, nullopt: there was none):
// it was installed or reinstalled since, and only a new process loads it (a second ONNX Runtime in one process is unsafe), so the helper runs
// its CUDA ONNX jobs in a child process (run_job.h). Never with FUGUE_ONNXRUNTIME (`envLibrary`): a library the person named is theirs to
// change. An add-on that was there when ONNX Runtime opened (loaded or not) is the same file now: not newer.
template <class Exists, class Read, class Identify>
inline bool onnxAddonNewer(const std::optional<FileIdentity> &seen, const std::string &envLibrary, const std::string &binaryDir, Exists &&exists,
                           Read &&read, Identify &&identify) {
    if (!envLibrary.empty())
        return false;
    const std::optional<FileIdentity> now = onnxAddonIdentity(binaryDir, exists, read, identify);
    return now && !(seen && *seen == *now);
}

// The CUDA major the add-on was built for, from its manifest.json ("cuda_major": 13); 0 when the text has none.
inline int onnxAddonCudaMajor(const std::string &manifest) {
    const std::string key = "\"cuda_major\"";
    std::string::size_type at = manifest.find(key);
    if (at == std::string::npos)
        return 0;
    at = manifest.find(':', at + key.size());
    if (at == std::string::npos)
        return 0;
    ++at;
    while (at < manifest.size() && std::isspace(static_cast<unsigned char>(manifest[at])))
        ++at;
    int value = 0;
    size_t digits = 0;
    for (; at < manifest.size() && std::isdigit(static_cast<unsigned char>(manifest[at])) && digits < 4; ++at, ++digits)
        value = value * 10 + (manifest[at] - '0');
    return value;
}

// The oldest NVIDIA driver (its major version) that runs CUDA `major`: 0 for a CUDA this helper knows nothing about.
inline int minDriverForCuda(int major) {
    switch (major) {
    case 12: return 525;
    case 13: return 580;
    default: return 0;
    }
}

// cuDriverGetVersion's number (12040 is CUDA 12.4) against the CUDA major the libraries need: the driver is too old when it speaks an older major.
inline bool driverTooOld(int driverApiVersion, int cudaMajor) { return cudaMajor > 0 && driverApiVersion > 0 && driverApiVersion / 1000 < cudaMajor; }

// The sentence for a driver too old for `cudaMajor`.
inline std::string driverTooOldText(int driverApiVersion, int cudaMajor) {
    const int need = minDriverForCuda(cudaMajor);
    return "the NVIDIA driver is too old for the ONNX CUDA add-on (it supports CUDA " + std::to_string(driverApiVersion / 1000) + "." +
           std::to_string(driverApiVersion % 1000 / 10) + ", the add-on needs CUDA " + std::to_string(cudaMajor) + ")" +
           (need ? "; update the driver to " + std::to_string(need) + " or newer" : std::string("; update the driver"));
}

// The CUDA runtime and cuBLAS the add-on's provider and cuDNN use, by soname, for the add-on's CUDA major (manifest.json; none for 0): the
// helper's own, not the add-on's (add-on 2 on). Every CUDA helper links them, so they are in the process before ONNX Runtime opens (the
// x86_64 tarball's lib/, the aarch64 helper the host's CUDA), and opening the soname gives that copy. A helper without them (an older one
// built for CUDA 12, a Vulkan or CPU helper) cannot run the add-on: helperCudaMissingText.
inline std::vector<std::string> onnxAddonHelperLibraries(int cudaMajor) {
    if (cudaMajor <= 0)
        return {};
    const std::string major = std::to_string(cudaMajor);
    return {"libcudart.so." + major, "libcublasLt.so." + major, "libcublas.so." + major};
}

// The sentence for a helper that lacks one of onnxAddonHelperLibraries.
inline std::string helperCudaMissingText(const std::string &soname, int cudaMajor) {
    return "this helper has no " + soname + " for the ONNX CUDA add-on (it needs a CUDA " + std::to_string(cudaMajor) +
           " helper); update the helper, or use the processor";
}

// The libraries of the add-on to open, in order, by full path in `lib`, out of `files` (the names in its lib/): NVRTC, cuRAND and cuDNN, after
// the helper's runtime and BLAS (onnxAddonHelperLibraries), and the provider last (ONNX Runtime opens it; its RUNPATH finds the rest here).
// Only the versioned names ("libcudnn.so.9"), never "libcudnn_graph" and the other parts, which cuDNN opens itself from where it sits.
// NVRTC is opened too: the helper's cuBLASLt (in the helper's lib/, where no NVRTC is) asks for it by name when a card needs kernels
// compiled at run time, and only a library already loaded is found that way. nvJitLink and cuFFT are left to the provider's own RUNPATH. An add-on 1's copies of
// cudart and cuBLAS are left alone: the helper's, loaded first under the same soname, are the ones its provider binds to.
inline std::vector<std::string> onnxAddonPreload(const std::string &lib, const std::vector<std::string> &files) {
    static const char *const stems[] = {"libnvrtc.so.", "libcurand.so.", "libcudnn.so."};
    std::vector<std::string> order;
    for (const char *stem : stems) {
        const std::string prefix = stem;
        std::string best; // the shortest name with the stem: the soname ("libcudart.so.13"), not "libcudart.so.13.0.96"
        for (const std::string &file : files)
            if (file.compare(0, prefix.size(), prefix) == 0 && (best.empty() || file.size() < best.size()))
                best = file;
        if (!best.empty())
            order.push_back(lib + "/" + best);
    }
    return order;
}

// A CUDA failure from ONNX Runtime or the loader as one plain sentence: what is missing and what to do. Empty when the text is none of the
// known kinds (the caller keeps its own). `addon` says whether the ONNX CUDA add-on is the one in use (then the remedy is its install).
inline std::string plainCudaFailure(const std::string &raw, bool addon) {
    std::string text = raw;
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string fix = addon ? "reinstall the ONNX CUDA add-on" : "install CUDA 13 and cuDNN 9 (on Arch: cuda and cudnn) or the ONNX CUDA add-on";
    const auto has = [&](const char *part) { return text.find(part) != std::string::npos; };
    if (has("driver version is insufficient") || has("cuda driver version") || has("driver is too old") || has("cudaerrorinsufficientdriver"))
        return "the NVIDIA driver is too old for this CUDA; update the driver (580 or newer for CUDA 13), or use the processor";
    const struct {
        const char *needle;
        const char *name;
        bool helpers; // the helper's own with the add-on (onnxAddonHelperLibraries), not the add-on's
    } libraries[] = {{"libcudnn", "cuDNN", false}, {"libcublaslt", "cuBLAS", true}, {"libcublas", "cuBLAS", true},
                     {"libcudart", "the CUDA runtime", true}, {"libcurand", "cuRAND", false}, {"libnvrtc", "NVRTC", false},
                     {"libnvjitlink", "nvJitLink", false}, {"libcufft", "cuFFT", false}};
    if (has("cannot open shared object file") || has("dlopen failed") || has("failed to load library"))
        for (const auto &library : libraries)
            if (has(library.needle))
                return std::string(library.name) + " is missing for ONNX Runtime's CUDA provider; " +
                       (addon && library.helpers ? std::string("update the helper (the add-on uses its CUDA runtime and cuBLAS)") : fix) +
                       ", or use the processor";
    return {};
}

} // namespace fugue_helper
