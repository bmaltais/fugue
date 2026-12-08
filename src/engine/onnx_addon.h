#pragma once

// The ONNX CUDA add-on on a host (docs/helper.md, "The ONNX CUDA add-on"): a separate release asset,
// fugue-helper-onnx-cuda-<arch>-linux.tar.zst, installed beside the helper program as <helper folder>/onnx-cuda/. This file is the pure
// part of installing it: what the host needs it for, and in plain words where it stands. No ssh, no files (the plan in engine/pairing.h
// reads the host and runs the script).
//
// The install stamps the sha256 of the tarball it unpacked into onnx-cuda/.tarball-sha256. "Up to date" is that stamp against the line
// of the release's signed SHA256SUMS, so a rebuilt add-on is picked up even when its manifest.json version did not change.

#include <QString>
#include <QtGlobal>

namespace fugue {

// The NVIDIA driver (its major version) that runs CUDA 13.0, the one CUDA of every Fugue build (the helper tarballs and this add-on): pairing
// gives an x86_64 host below it the Vulkan helper (engine/pairing.h releaseBackendFor). And the CUDA major itself (manifest.json "cuda_major").
inline constexpr int kCudaMinDriver = 580;
inline constexpr int kOnnxAddonCudaMajor = 13;

// The release asset for a host's architecture ("x86_64", "aarch64"), or empty for any other.
QString onnxAddonAsset(const QString &arch);

// The driver's major version from what `nvidia-smi --query-gpu=driver_version --format=csv,noheader` printed ("580.95.05", one line per GPU;
// the first line counts), or 0 when it is not a version ("", "N/A", "Fake GPU").
int driverMajorOf(const QString &text);

// What the host's own files and card say. `installedSha` is the stamp of the add-on there ("" when none, or when it was unpacked by hand);
// `installedVersion` is a short text for a person ("1, ONNX Runtime 1.32.0"), "" when none.
struct OnnxAddonHost {
    QString os;
    QString arch;
    bool nvidia = false;
    int driverMajor = 0; // 0: unknown
    bool installed = false; // a manifest.json that names the add-on is there
    QString installedSha;
    QString installedVersion;
};

enum class OnnxAddonState {
    NotNeeded,    // no NVIDIA GPU, or no add-on for this OS or architecture
    DriverTooOld, // the card's driver cannot run the add-on's CUDA
    NotInRelease, // the release this install comes from has no add-on for the architecture
    NotInstalled, // wanted, absent
    Outdated,     // there, but not the release's build
    Installed,    // there and the release's build
};

struct OnnxAddonDecision {
    OnnxAddonState state = OnnxAddonState::NotNeeded;
    bool install = false; // download and unpack it now
    QString asset;        // when install
    QString sha256;       // when install: from the signed SHA256SUMS
    QString note;         // a plain sentence worth showing (driver too old, release without one), else empty
    QString version;      // what is installed now, for the status line
    qint64 needKb = 0;    // when install: the free space the target filesystem must have (the tarball, the unpacked folder, and the old one kept until the swap)
};

// Free space an install needs, in KB: at most about 1 GB tarball + 2 GB unpacked (add-on 2, the CUDA runtime and cuBLAS being the helper's;
// x86_64 0.7 + 1.4 GB), plus the old folder (2 GB) while it is replaced, with room to spare.
inline constexpr qint64 kOnnxAddonFreshKb = 4LL * 1024 * 1024;
inline constexpr qint64 kOnnxAddonReplaceKb = 6LL * 1024 * 1024;

// `releaseSha` is the signed line of the add-on's asset in the release (empty: the release has none for this architecture).
OnnxAddonDecision decideOnnxAddon(const OnnxAddonHost &host, const QString &releaseSha);

// "ONNX CUDA add-on: installed v1" and its siblings (not installed, not needed (no GPU), driver too old).
QString onnxAddonStatusText(const OnnxAddonDecision &decision);
// A stable word for the JSON result: installed, outdated, not_installed, not_needed, driver_too_old, not_in_release.
QString onnxAddonStateName(OnnxAddonState state);

// The one place that says which ops run on the add-on (depth, remove background, segment, find by text, 3D object, remove object): the
// capabilities their nodes ask a helper for. A run waits for a host's add-on (#997) only before such a job; no other job ever waits.
bool capabilityNeedsOnnxAddon(const QString &capability);

// What the add-on weighs and takes, for the question that offers its install (#997): "about 0.7 GB, a few minutes on a fast line".
inline constexpr int kOnnxAddonDownloadMb = 700;
// Names every host the run waits on. `needed`: a step told to use CUDA "needs" it; a device-auto step would run on the processor without it, so
// it "runs faster with" it.
QString onnxAddonOfferText(const QStringList &hosts, bool needed = true);

} // namespace fugue
