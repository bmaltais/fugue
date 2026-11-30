#pragma once

// How much GPU memory a run will hold at its peak, on each GPU it uses, and whether that fits the card (#602, spec 8.10).
// Known before a run, from what the check (checkGraph) already knows: which nodes would run, where each is routed, the
// sizes of their pictures (#601) and their model files. The canvas shows it by Run and `fugue validate` prints it.
//
// The model follows the helper (stable-diffusion.cpp's fork, helper/src/stage_reads.h). A stage loads only the parts of
// the model it reads, when it first reads them, and keeps them for the stages after it while the card has room:
//   - Text Encode reads the text encoders (and the VAE when it is given pictures);
//   - the Sampler reads the diffusion model and its LoRAs (and the VAE with a picture); of Wan 2.2's two diffusion
//     models one is held at a time;
//   - VAE Decode and VAE Encode read the VAE.
// What a stage holds is the parts loaded so far, plus its working memory, plus the runtime's own (CUDA's context). Its
// working memory grows with the work (calibrated on an RTX 3090, 2026-11-30: FLUX.2 Klein 9B, Krea 2 Turbo, Wan 2.2 I2V):
//   - text encode: about 200 MB;
//   - sampling: about 1 GB for each 4096 tokens of the latent (a 1024 x 1024 picture), twice that with guidance above 1
//     (the conditional and unconditional passes run as one batch); a clip's tokens are its frames' over 4, plus one;
//   - VAE decode: about 2.7 GB a megapixel (a clip about 10 GB a megapixel of one frame, its frames go in chunks);
//     when that does not fit the helper decodes in tiles, so it never needs more than the VAE and about 1 GB.
//   A size the check cannot know (one a number node computes) is taken as 1024 x 1024.
// A weight file is held at its size (the engine keeps the file's type: Q8_0 stays Q8_0), except a language-model text
// encoder (Qwen and the like, not T5 or CLIP), of which about 0.69 is held: its unused layers and embeddings stay off the card.
// A node that declares `needs.gpu.vram_mb` (6.3) needs at least that much.
//
// A place is this computer, a paired host or a RunPod pod. A run fits when its peak fits what is free there (what other
// programs leave; Fugue's own helper's memory counts as free); it is tight when the peak does not fit but every stage
// does, as the helper then moves parts it is not using to system memory; and it offloads when a stage alone does not
// fit, which runs that stage from system memory, much slower, or fails.

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSize>
#include <QString>

#include <functional>
#include <optional>

namespace fugue {

struct CompiledGraph;
struct GraphCheck;
class FileHashes;
class GpuMemoryProbe;
class GpuPeaks;
class Registry;

// What part of a model a file is, by its resource type.
enum class GpuPart {
    Diffusion,   // fugue/diffusion-model
    TextEncoder, // fugue/text-encoder, fugue/clip-vision
    Vae,         // fugue/vae
    Checkpoint,  // fugue/model: every part in one file
    Lora,        // fugue/lora
    Own,         // any other model file a node reads itself (an upscale model)
};

struct GpuFile {
    GpuPart part = GpuPart::Own;
    QString name; // the handle's name
    QString path; // on this machine; empty when it is not here
    qint64 bytes = 0;
    bool languageModel = false; // a text encoder that is a language model (not T5 or CLIP)
};

// One node that would run on a GPU, in run order.
struct GpuWork {
    QString node;       // path id
    QString capability; // the provider capability it runs ("latent.sample"); empty for a node with only `needs.gpu`
    QString place;      // the provider instance it is routed to; empty for this computer's own GPU lane
    QList<GpuFile> files;
    QSize size;          // the picture (a clip's frame) it works at; empty when not known
    int frames = 0;      // a clip's frames; 0 for a picture
    bool guided = false; // guidance above 1
    bool withPicture = false; // it is given a picture to encode (a reference, an image-to-video start): the VAE is read too
    qint64 declaredMb = 0;    // needs.gpu.vram_mb
};

// A place GPU work runs, with its card's memory when it is known.
struct GpuPlace {
    QString id;    // the instance name; empty for this computer
    QString label; // "This computer", the host's name, "RunPod"
    QString kind;  // "local", "host" or "cloud"
    QString gpu;   // the card's name, when known
    std::optional<qint64> totalMb;
    std::optional<qint64> freeMb; // what other programs leave for the run
};

struct GpuStageEstimate {
    QString node;
    QString capability;
    qint64 weightsMb = 0;    // the parts it reads
    QMap<QString, qint64> files; // those parts, MB by file name: a group card counts a file its stages share once (#758)
    qint64 workMb = 0;       // its working memory
    qint64 heldMb = 0;       // what the place holds while it runs: the parts loaded so far, its work and the runtime
    qint64 needMb = 0;       // the least it can run in: its own parts, its smallest work and the runtime
    QString work;            // GpuPeaks::workKey of the job, for its measured peak; empty for a node that is not a helper job
    std::optional<qint64> measuredMb; // what the last job of the same work held (stats.peak_vram_mb plus the runtime)
    bool sizeAssumed = false; // its size is not known before the run: a megapixel is assumed
};

struct GpuPlaceEstimate {
    enum class Fit { Unknown, Fits, Tight, Offloads };
    GpuPlace place;
    QList<GpuStageEstimate> stages;
    qint64 peakMb = 0;  // the most held at once
    QString peakNode;   // the stage that holds it
    qint64 needMb = 0;  // the most one stage needs
    QString needNode;   // that stage
    // The most the last run of the same work held there, when its stage that peaks was measured.
    std::optional<qint64> lastRunMb;
    Fit fit = Fit::Unknown;

    // {"place", "label", "kind", "gpu"?, "total_mb"?, "free_mb"?, "peak_mb", "need_mb", "peak_node", "need_node", "fit", "last_run_mb"?,
    //  "stages": [{"node", "capability", "weights_mb", "files": {name: MB}, "work_mb", "held_mb", "need_mb", "measured_mb"?, "size_assumed"?}]}
    QJsonObject toJson() const;
    // "about 19.4 GB of 24 GB on This computer: fits", for the command line.
    QString line() const;
};

QString gpuFitName(GpuPlaceEstimate::Fit fit);

// The runtime's own memory on a card (CUDA's context, as nvidia-smi shows it before the first model): it is in every
// stage's figure and is added to a measured peak, which leaves it out.
inline constexpr qint64 kGpuRuntimeMb = 256;

// The estimate for each place of `work` (in the order places are first used), with each place's memory from `places`
// (a place it does not name is unknown). `measured` gives the last measured peak of a stage's work key, without the runtime.
QList<GpuPlaceEstimate> estimateGpuMemory(const QList<GpuWork> &work, const QList<GpuPlace> &places,
                                          const std::function<std::optional<qint64>(const QString &place, const QString &work)> &measured = {});

// The nodes of a check that would run on a GPU, in run order: the stale ones routed to a helper (this machine's, a paired
// host's or a pod's) and those whose type has `needs.gpu`. Their model files are the resource handles written on them and
// on the nodes upstream of their `model` input; `file` resolves a handle to its path and size (nothing when it cannot be
// told). `helperInstance` says whether an instance is a helper whose memory is estimated (any other provider has a card
// of its own nobody here knows).
QList<GpuWork> gpuWorkOf(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry,
                         const std::function<std::optional<GpuFile>(const QJsonObject &handle)> &file,
                         const std::function<bool(const QString &instance)> &helperInstance);

// What estimateCheck reads besides the check.
struct GpuEstimateSetup {
    const Registry *registry = nullptr; // node types, provider instances, model folders
    FileHashes *hashes = nullptr;       // which file a handle names (no file is read: remembered hashes only)
    const GpuMemoryProbe *probe = nullptr; // this computer's card; none: its memory is not known
    // The workflow's recorded models (Document::recordedModels: {"hash", "name", "size"}): the size of a file that is not here.
    QJsonArray recordedModels;
    const GpuPeaks *peaks = nullptr; // the measured peaks; none: no "last run"
    // What Fugue's own helpers hold on this computer's card, in MB (HelperProvider::heldOnThisMachineMb in the window): counted
    // as free, as they hold the models of earlier runs and give them up for this one. None: nothing is counted.
    std::function<qint64()> heldHereMb;
};

// The memory estimate of a check, per place, with each place's card as Fugue knows it: this computer's from `probe`, a
// helper's from what it said in the check (describe's `gpu_memory`; an older helper's card is not known). What is free is
// at most the card's memory. Handles are resolved with the check's own model library when it read one.
QList<GpuPlaceEstimate> estimateCheck(const CompiledGraph &graph, const GraphCheck &check, const GpuEstimateSetup &setup);
// {"places": [GpuPlaceEstimate::toJson...]}; no places when nothing would run on a GPU.
QJsonObject gpuEstimateJson(const QList<GpuPlaceEstimate> &estimates);

} // namespace fugue
