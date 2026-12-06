#include "engine/gpu_estimate.h"

#include <QJsonArray>
#include <QSet>

#include <algorithm>
#include <cmath>

#include <QDir>
#include <QFileInfo>

#include "engine/compiler.h"
#include "engine/file_hashes.h"
#include "engine/gpu_memory.h"
#include "engine/gpu_peaks.h"
#include "engine/model_library.h"
#include "engine/model_speed.h"
#include "engine/providers.h"
#include "engine/registry.h"
#include "engine/remote_consent.h"
#include "engine/scheduler.h"

namespace fugue {

namespace {

constexpr qint64 kMiB = 1024 * 1024;
// The calibration of the header (RTX 3090, CUDA, 2026-11-30), in MB (MiB).
constexpr double kLanguageModelHeld = 0.69;   // of a language-model text encoder's file
constexpr qint64 kEncodeWorkMb = 200;
constexpr double kSampleWorkMbPer4096Tokens = 1024;
constexpr double kDecodeWorkMbPerMp = 2700;
constexpr double kVideoDecodeWorkMbPerMp = 10000;
constexpr qint64 kTiledDecodeWorkMb = 1024;   // the least a decode in tiles needs
constexpr qint64 kUpscaleWorkMb = 1024;       // an upscale or a restore runs in tiles: about this much at any size
// VGGT's reconstruct (3D View) of one photo at its 518 px: 3.4 GB at the peak, less the 2.4 GB of weights and the runtime's 256 MB.
constexpr qint64 kReconstructWorkMb = 750;
// BiRefNet (Remove Background) at its 1024 x 1024: working memory beside the weights, which the node names. An estimate (an NVIDIA
// card's measured peak is still to be recorded): the helper's own room for it is the same number.
constexpr qint64 kRemoveBackgroundWorkMb = 3000;
// SAM 2.1 (Segment by Points or Box) at its 1024 x 1024: the encoder's working memory beside the bundle's weights (the node names the .zip, a little
// over the graphs it holds). An estimate, as BiRefNet's: not measured on a card yet.
constexpr qint64 kSegmentWorkMb = 2500;
// GroundingDINO tiny (Find by Text) at its 800 x 800, one run for each phrase: the working memory beside the model file's weights. An
// estimate: not measured on a card yet (the pack's own note says the full-precision file needs about 4 GB in all).
constexpr qint64 kFindWorkMb = 1500;
// LaMa (Remove Object) at its 512 x 512 and Depth Anything V2 Small (Depth Estimate) at 832: the working memory beside the model file's weights.
// Estimates: not measured on a card yet.
constexpr qint64 kRemoveObjectWorkMb = 2000;
constexpr qint64 kDepthWorkMb = 1500;
// TripoSplat (Object to 3D) loads one of its five graphs at a time: 4.3 GB at the peak with the catalog's files (DINOv3 the
// largest), 262,144 Gaussians; less the runtime's 256 MB and the 18 MB graph the node names.
constexpr qint64 kObject3dWorkMb = 3850;
constexpr double kDeclaredMarginFactor = 1.2; // a node with only its own files: their size and a fifth (8.10)

qint64 mbOf(qint64 bytes) { return (bytes + kMiB / 2) / kMiB; }

// The bytes a file takes on the card once loaded.
qint64 heldBytes(const GpuFile &file) {
    return file.languageModel ? qint64(std::llround(double(file.bytes) * kLanguageModelHeld)) : file.bytes;
}

bool encodes(const QString &capability) { return capability == QLatin1String("text.encode"); }
bool samples(const QString &capability) { return capability == QLatin1String("latent.sample"); }
bool decodes(const QString &capability) { return capability == QLatin1String("latent.decode") || capability == QLatin1String("latent.encode"); }
bool upscales(const QString &capability) { return capability == QLatin1String("image.upscale"); }
bool restores(const QString &capability) { return capability == QLatin1String("image.restore"); }
bool reconstructs(const QString &capability) { return capability == QLatin1String("image.reconstruct"); }
bool objects3d(const QString &capability) { return capability == QLatin1String("image.object3d"); }
bool removesBackground(const QString &capability) { return capability == QLatin1String("image.removebg"); }
bool segments(const QString &capability) { return capability == QLatin1String("image.segment"); }
bool finds(const QString &capability) { return capability == QLatin1String("image.find"); }
bool removesObjects(const QString &capability) { return capability == QLatin1String("image.removeobject"); }
bool estimatesDepth(const QString &capability) { return capability == QLatin1String("image.depth"); }
// A job whose context the helper loads alone (makeRoom frees every other model) and drops when the job ends.
bool alone(const QString &capability) { return restores(capability) || reconstructs(capability) || removesBackground(capability) || segments(capability) || finds(capability) || removesObjects(capability) ||
                                                     estimatesDepth(capability) || objects3d(capability); }

// The size a stage is taken to work at: its own, else a 1024 x 1024 picture (a size the check cannot know before the run, as one
// a number node computes, is most often about a megapixel).
QSize sizeOf(const GpuWork &work) { return work.size.isValid() && !work.size.isEmpty() ? work.size : QSize(1024, 1024); }
bool sized(const QString &capability) { return capability == QLatin1String("latent.sample") || capability == QLatin1String("latent.decode") || capability == QLatin1String("latent.encode"); }

// The files of `work` it reads, as 8.10's stages do. A node that is no helper stage reads them all.
QList<GpuFile> readFiles(const GpuWork &work) {
    QList<GpuFile> read;
    const bool stage = encodes(work.capability) || samples(work.capability) || decodes(work.capability);
    const GpuFile *biggestDiffusion = nullptr; // Wan 2.2's high- and low-noise models are held one at a time
    for (const GpuFile &file : work.files) {
        if (!stage || file.part == GpuPart::Checkpoint || file.part == GpuPart::Own) {
            read << file;
            continue;
        }
        if (file.part == GpuPart::Vae && (decodes(work.capability) || work.withPicture))
            read << file;
        else if (file.part == GpuPart::TextEncoder && encodes(work.capability))
            read << file;
        else if (file.part == GpuPart::Lora && samples(work.capability))
            read << file;
        else if (file.part == GpuPart::Diffusion && samples(work.capability) && (!biggestDiffusion || file.bytes > biggestDiffusion->bytes))
            biggestDiffusion = &file;
    }
    if (biggestDiffusion)
        read << *biggestDiffusion;
    return read;
}

// Its working memory: what it takes at its size, and the least it can do with (a decode in tiles).
std::pair<qint64, qint64> workOf(const GpuWork &work) {
    if (encodes(work.capability))
        return {kEncodeWorkMb, kEncodeWorkMb};
    if (samples(work.capability)) {
        // The latent is an eighth of the picture each way and the model takes it in 2 x 2 patches.
        const QSize size = sizeOf(work);
        const double tokens = std::ceil(size.width() / 16.0) * std::ceil(size.height() / 16.0) *
                              (work.frames > 0 ? (work.frames - 1) / 4 + 1 : 1) * (work.guided ? 2 : 1);
        const qint64 mb = qint64(std::llround(tokens / 4096.0 * kSampleWorkMbPer4096Tokens));
        return {mb, mb};
    }
    if (decodes(work.capability)) {
        const QSize size = sizeOf(work);
        const double full = double(size.width()) * size.height() / 1e6 * (work.frames > 0 ? kVideoDecodeWorkMbPerMp : kDecodeWorkMbPerMp);
        const qint64 mb = qint64(std::llround(full));
        return {mb, std::min(mb, kTiledDecodeWorkMb)};
    }
    if (upscales(work.capability) || restores(work.capability))
        return {kUpscaleWorkMb, kUpscaleWorkMb};
    if (reconstructs(work.capability))
        return {kReconstructWorkMb, kReconstructWorkMb};
    if (removesBackground(work.capability))
        return {kRemoveBackgroundWorkMb, kRemoveBackgroundWorkMb};
    if (segments(work.capability))
        return {kSegmentWorkMb, kSegmentWorkMb};
    if (finds(work.capability))
        return {kFindWorkMb, kFindWorkMb};
    if (removesObjects(work.capability))
        return {kRemoveObjectWorkMb, kRemoveObjectWorkMb};
    if (estimatesDepth(work.capability))
        return {kDepthWorkMb, kDepthWorkMb};
    if (objects3d(work.capability))
        return {kObject3dWorkMb, kObject3dWorkMb};
    return {0, 0};
}

QString fileKey(const GpuFile &file) { return file.path.isEmpty() ? file.name : file.path; }

// The helper's context of a stage: its model's files but the LoRAs (generation options, not context options).
QString contextOf(const GpuWork &work) {
    QStringList files;
    for (const GpuFile &file : work.files)
        if (file.part != GpuPart::Lora)
            files << fileKey(file);
    files.sort();
    return files.join(QLatin1Char('\n'));
}

} // namespace

QString gpuFitName(GpuPlaceEstimate::Fit fit) {
    switch (fit) {
    case GpuPlaceEstimate::Fit::Fits: return QStringLiteral("fits");
    case GpuPlaceEstimate::Fit::Tight: return QStringLiteral("tight");
    case GpuPlaceEstimate::Fit::Offloads: return QStringLiteral("offloads");
    case GpuPlaceEstimate::Fit::Unknown: break;
    }
    return QStringLiteral("unknown");
}

QJsonObject GpuPlaceEstimate::toJson() const {
    QJsonObject json{{"place", place.id}, {"label", place.label}, {"kind", place.kind}, {"peak_mb", peakMb}, {"need_mb", needMb},
                     {"peak_node", peakNode}, {"need_node", needNode}, {"fit", gpuFitName(fit)}};
    if (!place.gpu.isEmpty())
        json.insert("gpu", place.gpu);
    if (place.totalMb)
        json.insert("total_mb", *place.totalMb);
    if (place.freeMb)
        json.insert("free_mb", *place.freeMb);
    if (lastRunMb)
        json.insert("last_run_mb", *lastRunMb);
    QJsonArray list;
    for (const GpuStageEstimate &stage : stages) {
        QJsonObject files;
        for (auto it = stage.files.cbegin(); it != stage.files.cend(); ++it)
            files.insert(it.key(), it.value());
        QJsonObject item{{"node", stage.node}, {"capability", stage.capability}, {"weights_mb", stage.weightsMb}, {"files", files},
                         {"work_mb", stage.workMb}, {"held_mb", stage.heldMb}, {"need_mb", stage.needMb}};
        if (stage.measuredMb)
            item.insert("measured_mb", *stage.measuredMb);
        if (stage.sizeAssumed)
            item.insert("size_assumed", true);
        list.append(item);
    }
    json.insert("stages", list);
    return json;
}

QString GpuPlaceEstimate::line() const {
    const auto gb = [](qint64 mb) { return QString::number(double(mb) / 1024.0, 'f', 1); };
    QString text = place.totalMb ? QStringLiteral("about %1 GB of %2 GB on %3").arg(gb(peakMb), QString::number(std::llround(double(*place.totalMb) / 1024.0)), place.label)
                                 : QStringLiteral("about %1 GB on %2").arg(gb(peakMb), place.label);
    if (place.freeMb)
        text += QStringLiteral(" (%1 GB free)").arg(gb(*place.freeMb));
    switch (fit) {
    case Fit::Fits: text += QStringLiteral(": fits"); break;
    case Fit::Tight: text += QStringLiteral(": tight, the helper moves models it is not using to system memory (slower)"); break;
    case Fit::Offloads:
        text += QStringLiteral(": does not fit, %1 needs %2 GB alone and runs from system memory (much slower) or fails").arg(needNode, gb(needMb));
        break;
    case Fit::Unknown: text += QStringLiteral(": the card's memory is not known"); break;
    }
    if (lastRunMb)
        text += QStringLiteral("; the last run held %1 GB").arg(gb(*lastRunMb));
    return text;
}

QList<GpuPlaceEstimate> estimateGpuMemory(const QList<GpuWork> &work, const QList<GpuPlace> &places,
                                          const std::function<std::optional<qint64>(const QString &, const QString &)> &measured) {
    QList<GpuPlaceEstimate> estimates;
    struct Held {
        QString context;              // the helper context loaded last
        QMap<QString, qint64> loaded; // file -> MB, of that context
        qint64 others = 0;            // MB of the contexts before it that are still loaded
        qint64 upscaler = 0;          // MB of the upscale model kept loaded (one at a time)
    };
    QMap<QString, Held> held; // by place
    for (const GpuWork &item : work) {
        auto estimate = std::find_if(estimates.begin(), estimates.end(), [&](const GpuPlaceEstimate &e) { return e.place.id == item.place; });
        if (estimate == estimates.end()) {
            GpuPlaceEstimate made;
            const auto known = std::find_if(places.cbegin(), places.cend(), [&](const GpuPlace &p) { return p.id == item.place; });
            made.place = known != places.cend() ? *known : GpuPlace{item.place, item.place, QStringLiteral("host"), {}, {}, {}};
            estimates.append(made);
            estimate = estimates.end() - 1;
        }
        Held &here = held[item.place];
        const QList<GpuFile> read = readFiles(item);
        const auto [workMb, leastWorkMb] = workOf(item);
        qint64 own = 0;
        GpuStageEstimate stage;
        for (const GpuFile &file : read) {
            own += mbOf(heldBytes(file));
            stage.files.insert(file.name, mbOf(heldBytes(file)));
        }
        stage.node = item.node;
        stage.capability = item.capability;
        stage.weightsMb = own;
        stage.workMb = workMb;
        stage.sizeAssumed = sized(item.capability) && !(item.size.isValid() && !item.size.isEmpty());
        stage.needMb = own + leastWorkMb + kGpuRuntimeMb;
        if (item.declaredMb > 0) // the node's own word (6.3), never less than its files with a fifth
            stage.needMb = std::max(stage.needMb, std::max(item.declaredMb, qint64(std::llround(double(own) * kDeclaredMarginFactor)) + kGpuRuntimeMb));
        // What the helper has loaded on the place now (helper/src/main.cpp Contexts): a restore frees everything else first; an
        // upscale keeps the diffusion models and replaces the last upscale model; a new diffusion context frees the upscale model
        // and keeps the last context only while both fit, as the helper drops the least recently used for room. A node that
        // is no helper stage (a pack's program) adds its own beside what the helper keeps.
        const QString context = contextOf(item);
        const auto loadedNow = [&] {
            qint64 total = here.others + here.upscaler;
            for (const qint64 mb : std::as_const(here.loaded))
                total += mb;
            return total;
        };
        if (item.capability.isEmpty()) {
            stage.heldMb = loadedNow() + stage.needMb;
        } else {
            if (alone(item.capability)) {
                here = {};
            } else if (upscales(item.capability)) {
                here.upscaler = own;
            } else if (context != here.context) {
                const qint64 kept = loadedNow() - here.upscaler;
                here.others = estimate->place.freeMb && kept + stage.needMb > *estimate->place.freeMb ? 0 : kept;
                here.upscaler = 0;
                here.loaded.clear();
                here.context = context;
            }
            if (!upscales(item.capability))
                for (const GpuFile &file : read)
                    here.loaded[fileKey(file)] = mbOf(heldBytes(file));
            stage.heldMb = loadedNow() + workMb + kGpuRuntimeMb;
            if (alone(item.capability))
                here = {}; // its context lives only as long as its job
        }
        if (!item.capability.isEmpty() && !item.files.isEmpty()) {
            // The job's context files, not its LoRAs, as HelperProvider::peakWork names a job.
            QStringList paths;
            qsizetype named = 0;
            for (const GpuFile &file : item.files) {
                if (file.part == GpuPart::Lora)
                    continue;
                ++named;
                if (!file.path.isEmpty())
                    paths << file.path;
            }
            // The helper's job names its size for every stage but a picture's text encode (components.cpp).
            const bool sized = !encodes(item.capability) || item.frames > 0;
            if (!paths.isEmpty() && paths.size() == named)
                stage.work = GpuPeaks::workKey(item.capability, paths, sized ? item.size : QSize(), sized ? item.frames : 0);
            if (measured && !stage.work.isEmpty())
                if (const std::optional<qint64> mb = measured(item.place, stage.work))
                    stage.measuredMb = *mb + kGpuRuntimeMb;
        }
        if (stage.heldMb > estimate->peakMb) {
            estimate->peakMb = stage.heldMb;
            estimate->peakNode = stage.node;
        }
        estimate->needMb = std::max(estimate->needMb, stage.needMb);
        estimate->stages.append(stage);
    }
    for (GpuPlaceEstimate &estimate : estimates) {
        // The last run: what its stages held, when the stage that peaks here was measured.
        const auto peak = std::find_if(estimate.stages.cbegin(), estimate.stages.cend(),
                                       [&](const GpuStageEstimate &s) { return s.node == estimate.peakNode; });
        if (peak != estimate.stages.cend() && peak->measuredMb) {
            qint64 most = 0;
            for (const GpuStageEstimate &stage : std::as_const(estimate.stages))
                most = std::max(most, stage.measuredMb.value_or(0));
            estimate.lastRunMb = most;
        }
        if (!estimate.place.freeMb)
            estimate.fit = GpuPlaceEstimate::Fit::Unknown;
        else if (estimate.needMb > *estimate.place.freeMb)
            estimate.fit = GpuPlaceEstimate::Fit::Offloads;
        else if (estimate.peakMb > *estimate.place.freeMb)
            estimate.fit = GpuPlaceEstimate::Fit::Tight;
        else
            estimate.fit = GpuPlaceEstimate::Fit::Fits;
        for (const GpuStageEstimate &stage : std::as_const(estimate.stages))
            if (stage.needMb == estimate.needMb) {
                estimate.needNode = stage.node;
                break;
            }
    }
    return estimates;
}

namespace {

GpuPart partOf(const QString &resource) {
    if (resource == QLatin1String("fugue/diffusion-model"))
        return GpuPart::Diffusion;
    if (resource == QLatin1String("fugue/text-encoder") || resource == QLatin1String("fugue/clip-vision"))
        return GpuPart::TextEncoder;
    if (resource == QLatin1String("fugue/vae"))
        return GpuPart::Vae;
    if (resource == QLatin1String("fugue/model"))
        return GpuPart::Checkpoint;
    if (resource == QLatin1String("fugue/lora"))
        return GpuPart::Lora;
    return GpuPart::Own;
}

// Every resource handle written on a value: one, or the items of a list.
void handlesIn(const InputValue &value, QList<QJsonObject> &out) {
    if (value.kind() == InputValue::Kind::Resource)
        out << value.handle();
    else if (value.kind() == InputValue::Kind::List)
        for (const InputValue &item : value.items())
            handlesIn(item, out);
}

} // namespace

QList<GpuWork> gpuWorkOf(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry,
                         const std::function<std::optional<GpuFile>(const QJsonObject &)> &file,
                         const std::function<bool(const QString &)> &helperInstance) {
    QList<GpuWork> works;
    // The size of what feeds a linked input, as the check predicted it (#601).
    const auto sizeFrom = [&](const PortRef &from) -> QSize {
        return check.sizes.value(from.node).value(from.port);
    };
    // A clip's frames: the `frames` written on the nearest node up the chain of `input` links (an Empty Video Latent, a VAE
    // Encode Video), through Samplers.
    const std::function<int(const QString &, int)> framesAbove = [&](const QString &path, int depth) -> int {
        const auto node = graph.nodes.constFind(path);
        if (node == graph.nodes.cend() || depth > 16)
            return 0;
        const InputValue frames = node->inputs.value(QStringLiteral("frames"));
        if (frames.kind() == InputValue::Kind::Literal && frames.literal().isDouble())
            return frames.literal().toInt();
        const InputValue latent = node->inputs.value(QStringLiteral("latent"));
        return latent.kind() == InputValue::Kind::Link ? framesAbove(latent.from().node, depth + 1) : 0;
    };
    // A size written on a node (VAE Encode Video's width and height).
    const auto writtenSize = [&](const CompiledNode &node) -> QSize {
        const InputValue width = node.inputs.value(QStringLiteral("width")), height = node.inputs.value(QStringLiteral("height"));
        if (width.kind() == InputValue::Kind::Literal && height.kind() == InputValue::Kind::Literal && width.literal().toInt() > 0 &&
            height.literal().toInt() > 0)
            return QSize(width.literal().toInt(), height.literal().toInt());
        return {};
    };
    // The size of the latent a node reads: what the check predicted for it, else the size written on the node that makes it,
    // else the size of the latent that node read.
    const std::function<QSize(const QString &, int)> latentSize = [&](const QString &path, int depth) -> QSize {
        const auto node = graph.nodes.constFind(path);
        if (node == graph.nodes.cend() || depth > 16)
            return {};
        const InputValue latent = node->inputs.value(QStringLiteral("latent"));
        if (latent.kind() != InputValue::Kind::Link)
            return {};
        if (const QSize size = sizeFrom(latent.from()); size.isValid())
            return size;
        if (const auto from = graph.nodes.constFind(latent.from().node); from != graph.nodes.cend())
            if (const QSize size = writtenSize(*from); size.isValid())
                return size;
        return latentSize(latent.from().node, depth + 1);
    };
    for (const QString &path : graph.order()) {
        if (check.states.value(path) != NodeState::Stale)
            continue;
        const auto found = graph.nodes.constFind(path);
        if (found == graph.nodes.cend())
            continue;
        const CompiledNode &node = *found;
        const NodeType *type = registry.nodeType(node.type);
        if (!type)
            continue;
        GpuWork work;
        work.node = path;
        const auto route = check.routes.constFind(path);
        const QJsonObject gpu = type->needs.value(QStringLiteral("gpu")).toObject();
        if (route != check.routes.cend()) {
            if (!helperInstance(route->instance))
                continue; // a service with its own card
            work.place = route->instance;
            const QJsonArray capabilities = type->capabilities.toArray();
            // A node of several stages (Detail Regions) reads every part.
            work.capability = capabilities.size() == 1 ? capabilities.first().toString() : QStringLiteral("multiple");
        } else if (!type->needs.contains(QStringLiteral("gpu"))) {
            continue;
        }
        work.declaredMb = qint64(gpu.value(QStringLiteral("vram_mb")).toDouble());
        // The model files: the handles on the node, and on every node up its links that carry a model (a model, a latent or
        // conditioning, which name the model they were made with; a Switch's any). A picture's link is not followed: what made
        // it is another run of the GPU, not this node's model.
        QList<QJsonObject> handles;
        for (auto it = node.inputs.cbegin(); it != node.inputs.cend(); ++it)
            handlesIn(it.value(), handles);
        QSet<QString> seen{path};
        QList<QString> above;
        const auto follow = [&](const QString &at) {
            const auto at_ = graph.nodes.constFind(at);
            if (at_ == graph.nodes.cend())
                return;
            const CompiledNode &from = *at_;
            const NodeType *fromType = registry.nodeType(from.type);
            // A Switch whose condition is written passes one side on: only that one is read.
            QString passed;
            if (from.type == QLatin1String("fugue/switch")) {
                const InputValue condition = from.inputs.value(QStringLiteral("condition"));
                if (condition.kind() == InputValue::Kind::Literal && condition.literal().isBool())
                    passed = condition.literal().toBool() ? QStringLiteral("on_true") : QStringLiteral("on_false");
            }
            for (const CompiledLink &link : from.links()) {
                if (!passed.isEmpty() && link.input != passed)
                    continue;
                const InputSpec *spec = fromType ? fromType->input(link.input) : nullptr;
                const QString id = spec ? spec->type.type.id : QString();
                if (spec && (spec->type.type.isAny() || id == QLatin1String("fugue/model") || id == QLatin1String("fugue/latent") ||
                             id == QLatin1String("fugue/conditioning")))
                    above << link.from.node;
            }
        };
        follow(path);
        while (!above.isEmpty()) {
            const QString up = above.takeFirst();
            const auto upper = graph.nodes.constFind(up);
            if (seen.contains(up) || upper == graph.nodes.cend())
                continue;
            seen.insert(up);
            for (auto it = upper->inputs.cbegin(); it != upper->inputs.cend(); ++it)
                handlesIn(it.value(), handles);
            follow(up);
        }
        QSet<QString> named;
        for (const QJsonObject &handle : std::as_const(handles)) {
            const QString resource = handle.value(QStringLiteral("resource")).toString();
            if (resource.isEmpty() || resource == QLatin1String("fugue/tokenizer"))
                continue;
            const QString name = handle.value(QStringLiteral("name")).toString();
            if (named.contains(resource + QLatin1Char('\n') + name))
                continue;
            named.insert(resource + QLatin1Char('\n') + name);
            std::optional<GpuFile> found = file(handle);
            if (!found)
                continue;
            found->part = partOf(resource);
            found->name = name;
            work.files << *found;
            // The weights a catalog model reads from beside it (VGGT's .onnx_data): loaded with it, so held on the card too.
            // A 3D object's graphs are loaded one at a time: its working memory (workOf) counts the largest of them.
            for (const QJsonObject &companion : objects3d(work.capability) ? QList<QJsonObject>() : catalogCompanions(handle)) {
                GpuFile weights;
                weights.part = GpuPart::Own;
                weights.name = companion.value(QStringLiteral("name")).toString();
                if (!found->path.isEmpty())
                    if (const QFileInfo beside(QFileInfo(found->path).dir().filePath(weights.name)); beside.exists()) {
                        weights.path = beside.absoluteFilePath();
                        weights.bytes = beside.size();
                    }
                if (weights.bytes <= 0)
                    weights.bytes = qint64(companion.value(QStringLiteral("size")).toDouble());
                if (!weights.name.isEmpty() && weights.bytes > 0)
                    work.files << weights;
            }
        }
        // Its size: the latent or picture it reads (a latent's up its chain, as a Sampler predicts none), else the one it makes.
        work.size = latentSize(path, 0);
        if (!work.size.isValid())
            work.size = writtenSize(node);
        if (const InputValue image = node.inputs.value(QStringLiteral("image")); !work.size.isValid() && image.kind() == InputValue::Kind::Link)
            work.size = sizeFrom(image.from());
        if (!work.size.isValid())
            for (const QSize &made : check.sizes.value(path))
                if (made.isValid()) {
                    work.size = made;
                    break;
                }
        if (const InputValue latent = node.inputs.value(QStringLiteral("latent")); latent.kind() == InputValue::Kind::Link)
            work.frames = framesAbove(latent.from().node, 0);
        else
            work.frames = framesAbove(path, 0);
        const InputValue guidance = node.inputs.value(QStringLiteral("guidance"));
        work.guided = guidance.kind() == InputValue::Kind::Literal && guidance.literal().toDouble(1) > 1;
        // A text encode given pictures (references, an image-to-video start) or a sample given one reads the VAE too.
        for (const QString &input : {QStringLiteral("image"), QStringLiteral("references"), QStringLiteral("mask")})
            if (node.inputs.contains(input))
                work.withPicture = true;
        works << work;
    }
    // A clip's text encode works at the clip's size and length (the helper's job names them): those of the Sampler that reads it.
    for (GpuWork &work : works) {
        if (work.capability != QLatin1String("text.encode") || work.frames > 0)
            continue;
        for (const CompiledGraph::Consumer &reader : graph.consumers(work.node))
            for (const GpuWork &sample : std::as_const(works))
                if (sample.node == reader.node && sample.frames > 0) {
                    work.size = sample.size;
                    work.frames = sample.frames;
                }
    }
    return works;
}

namespace {

// A text encoder that is a language model, by its name: T5 (UMT5) and CLIP are held whole.
bool languageModelName(const QString &name) {
    const QString lower = QFileInfo(name).fileName().toLower();
    return !(lower.contains(QLatin1String("t5")) || lower.contains(QLatin1String("clip")));
}

qint64 recordedSize(const QJsonArray &models, const QJsonObject &handle) {
    const QString hash = handle.value(QStringLiteral("hash")).toString();
    const QString name = handle.value(QStringLiteral("name")).toString();
    for (const QJsonValue &value : models) {
        const QJsonObject model = value.toObject();
        if ((!hash.isEmpty() && model.value(QStringLiteral("hash")).toString() == hash) ||
            (hash.isEmpty() && !name.isEmpty() && model.value(QStringLiteral("name")).toString() == name))
            return qint64(model.value(QStringLiteral("size")).toDouble());
    }
    return 0;
}

bool isHelper(const ProviderInstance &instance) {
    return instance.type == QLatin1String("fugue-helper") || instance.type == QLatin1String("ssh") || instance.type == QLatin1String("runpod");
}

} // namespace

QList<GpuPlaceEstimate> estimateCheck(const CompiledGraph &graph, const GraphCheck &check, const GpuEstimateSetup &setup) {
    if (!setup.registry || !setup.hashes)
        return {};
    QMap<QString, ProviderInstance> instances;
    for (const ProviderEntry &entry : setup.registry->providers())
        instances.insert(entry.instance.name, entry.instance);
    // The check's own (its folders' listing already read), else read once here.
    const ModelLibrary library = check.library ? *check.library : ModelLibrary::current(setup.registry);
    const auto file = [&](const QJsonObject &handle) -> std::optional<GpuFile> {
        GpuFile found;
        const QString resource = handle.value(QStringLiteral("resource")).toString();
        found.languageModel = resource == QLatin1String("fugue/text-encoder") && languageModelName(handle.value(QStringLiteral("name")).toString());
        if (const Result<QString> path = library.resolve(handle, *setup.hashes, ModelLibrary::Hashing::RememberedOnly); path) {
            found.path = path.value();
            found.bytes = QFileInfo(found.path).size();
        }
        if (found.bytes <= 0)
            found.bytes = recordedSize(setup.recordedModels, handle);
        if (found.bytes <= 0)
            return std::nullopt;
        return found;
    };
    const auto local = [&](const QString &name) {
        const auto it = instances.constFind(name);
        return it != instances.cend() && it->type == QLatin1String("fugue-helper") && !isPairedHelper(*it);
    };
    QList<GpuWork> work = gpuWorkOf(graph, check, *setup.registry, file, [&](const QString &name) {
        const auto it = instances.constFind(name);
        return it != instances.cend() && isHelper(*it);
    });
    if (work.isEmpty())
        return {};
    for (GpuWork &item : work)
        if (local(item.place))
            item.place.clear(); // this machine's helper is this computer's card
    // Each place's card.
    QList<GpuPlace> places;
    GpuPlace here{QString(), QStringLiteral("This computer"), QStringLiteral("local"), {}, {}, {}};
    if (setup.probe)
        if (const std::optional<GpuDevice> device = setup.probe->device(); device && device->kind != GpuDevice::Kind::Cpu) {
            here.gpu = device->name;
            here.totalMb = device->heapMb;
            // Fugue's own helpers' memory is the run's to take: theirs is added, up to the card.
            if (const std::optional<qint64> free = freeGpuMemoryMb(*device, memAvailableMb()))
                here.freeMb = std::min(device->heapMb, *free + (setup.heldHereMb ? std::max<qint64>(0, setup.heldHereMb()) : 0));
        }
    places << here;
    QSet<QString> named;
    for (const GpuWork &item : std::as_const(work)) {
        if (item.place.isEmpty() || named.contains(item.place))
            continue;
        named.insert(item.place);
        const ProviderInstance instance = instances.value(item.place);
        GpuPlace place{item.place, item.place, instance.type == QLatin1String("runpod") ? QStringLiteral("cloud") : QStringLiteral("host"), {}, {}, {}};
        if (const auto said = check.described.constFind(item.place); said != check.described.cend()) {
            place.gpu = said->gpu;
            if (said->gpuTotalBytes)
                place.totalMb = *said->gpuTotalBytes / (1024 * 1024);
            if (said->gpuTotalBytes && said->gpuFreeBytes)
                place.freeMb = std::min(*said->gpuFreeBytes, *said->gpuTotalBytes) / (1024 * 1024);
        }
        places << place;
    }
    // The last measured peaks are this computer's only (a remote helper's jobs are not recorded, gpu_peaks.h).
    const QString device = setup.peaks ? localComputeDevice().id() : QString();
    const auto measured = [&](const QString &place, const QString &key) -> std::optional<qint64> {
        if (!setup.peaks || !place.isEmpty())
            return std::nullopt;
        return setup.peaks->peak(device, key);
    };
    QList<GpuPlaceEstimate> estimates = estimateGpuMemory(work, places, measured);
    // The last run compares only when this run does every helper stage of its place again: a stage served from the cache
    // leaves models out that the measured run had loaded.
    for (auto it = check.routes.cbegin(); it != check.routes.cend(); ++it) {
        if (check.states.value(it.key()) == NodeState::Stale || !instances.contains(it->instance) || !isHelper(instances.value(it->instance)))
            continue;
        const QString place = local(it->instance) ? QString() : it->instance;
        for (GpuPlaceEstimate &estimate : estimates)
            if (estimate.place.id == place)
                estimate.lastRunMb.reset();
    }
    return estimates;
}

QJsonObject gpuEstimateJson(const QList<GpuPlaceEstimate> &estimates) {
    QJsonArray places;
    for (const GpuPlaceEstimate &estimate : estimates)
        places.append(estimate.toJson());
    return QJsonObject{{"places", places}};
}

} // namespace fugue
