// The GPU memory estimate (#602, engine/gpu_estimate.h): per stage and per place, what a run would hold at its peak and
// whether it fits; the measured peaks it shows beside itself (engine/gpu_peaks.h); a helper's card from describe.
//
// The calibration is checked against the peaks measured on an RTX 3090 (2026-11-30, CUDA helper, nvidia-smi per process,
// the templates' default sizes): FLUX.2 Klein 9B 19440 MB, Krea 2 Turbo 19594 MB, Wan 2.2 I2V 19502 MB. The estimate is
// held to 10% of each. The works are written here from the templates' files (their recorded sizes), as gpuWorkOf makes
// them (that part goes through `fugue validate` in test_gpu_estimate_cli).

#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include "../../helper/src/peak_memory.h"
#include "engine/gpu_estimate.h"
#include "engine/gpu_peaks.h"
#include "engine/helper_provider.h"
#include "engine/provider.h"

using namespace fugue;

namespace {

GpuFile file(GpuPart part, const QString &name, qint64 bytes, bool languageModel = false) {
    GpuFile made;
    made.part = part;
    made.name = name;
    made.path = QStringLiteral("/models/") + name;
    made.bytes = bytes;
    made.languageModel = languageModel;
    return made;
}

GpuWork stage(const QString &node, const QString &capability, const QList<GpuFile> &files, QSize size = {}, int frames = 0) {
    GpuWork work;
    work.node = node;
    work.capability = capability;
    work.files = files;
    work.size = size;
    work.frames = frames;
    return work;
}

// Text Encode, Sampler and VAE Decode of one model, as a template runs them.
QList<GpuWork> threeStages(const QList<GpuFile> &files, QSize size, int frames = 0, bool guided = false, bool picture = false) {
    QList<GpuWork> work{stage("encode", "text.encode", files), stage("sample", "latent.sample", files, size, frames),
                        stage("decode", "latent.decode", files, size, frames)};
    work[0].withPicture = picture;
    work[1].guided = guided;
    return work;
}

QList<GpuWork> klein9b() {
    return threeStages({file(GpuPart::TextEncoder, "Qwen3-8B-Q8_0.gguf", 8709518112, true),
                        file(GpuPart::Diffusion, "flux-2-klein-9b-Q8_0.gguf", 10245691680),
                        file(GpuPart::Vae, "flux2-vae.safetensors", 336213556)},
                       QSize(1024, 1024));
}

QList<GpuWork> krea2() {
    return threeStages({file(GpuPart::TextEncoder, "qwen3vl_4b_int8_convrot.safetensors", 4858559240, true),
                        file(GpuPart::Diffusion, "krea2_turbo_int8_convrot.safetensors", 13492686496),
                        file(GpuPart::Vae, "qwen_image_vae.safetensors", 253806246)},
                       QSize(1024, 1024));
}

QList<GpuWork> wan22() {
    return threeStages({file(GpuPart::TextEncoder, "umt5_xxl_fp8_e4m3fn_scaled.safetensors", 6735906897),
                        file(GpuPart::Diffusion, "Wan2.2-I2V-A14B-LowNoise-Q4_K_S.gguf", 8748151296),
                        file(GpuPart::Diffusion, "Wan2.2-I2V-A14B-HighNoise-Q4_K_S.gguf", 8748151296),
                        file(GpuPart::Vae, "wan_2.1_vae.safetensors", 253815318)},
                       QSize(640, 384), 33, true, true);
}

// The RTX 3090 the peaks were measured on: 24 GB, of which the desktop and other programs left about 20.3 GB.
GpuPlace rtx3090(qint64 freeMb = 20769) { return {QString(), "This computer", "local", "NVIDIA GeForce RTX 3090", 24576, freeMb}; }

} // namespace

class TestGpuEstimate : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

private slots:
    void theBundledTemplatesAreWithinTenPercentOfTheirMeasuredPeaks() {
        const struct {
            const char *name;
            QList<GpuWork> work;
            qint64 measuredMb;
        } cases[] = {{"FLUX.2 Klein 9B", klein9b(), 19440}, {"Krea 2 Turbo", krea2(), 19594}, {"Wan 2.2 I2V", wan22(), 19502}};
        for (const auto &c : cases) {
            const QList<GpuPlaceEstimate> estimate = estimateGpuMemory(c.work, {rtx3090()});
            QCOMPARE(estimate.size(), 1);
            const double off = double(estimate.first().peakMb - c.measuredMb) / double(c.measuredMb);
            QVERIFY2(std::abs(off) <= 0.10, qPrintable(QStringLiteral("%1: %2 MB estimated, %3 measured").arg(c.name).arg(estimate.first().peakMb).arg(c.measuredMb)));
            QCOMPARE(estimate.first().fit, GpuPlaceEstimate::Fit::Fits);
        }
    }

    void eachStageHoldsWhatTheStagesBeforeItLoaded() {
        const QList<GpuPlaceEstimate> estimate = estimateGpuMemory(klein9b(), {rtx3090()});
        const QList<GpuStageEstimate> &stages = estimate.first().stages;
        QCOMPARE(stages.size(), 3);
        QCOMPARE(stages[0].weightsMb, 5731); // 0.69 of the Qwen3 8B file: a language model's unused layers stay off the card
        QCOMPARE(stages[1].weightsMb, 9771); // the diffusion model at its file's size
        QCOMPARE(stages[2].weightsMb, 321);  // the VAE
        QVERIFY(stages[1].heldMb > stages[1].needMb); // the text encoder is still loaded while it samples
        QCOMPARE(stages[2].workMb, 2831);             // a 1024 x 1024 decode
        QCOMPARE(estimate.first().peakNode, QString("decode"));
    }

    void aT5EncoderIsHeldWholeAndOneOfTwoDiffusionModelsAtATime() {
        const QList<GpuStageEstimate> stages = estimateGpuMemory(wan22(), {rtx3090()}).first().stages;
        QCOMPARE(stages[0].weightsMb, 6424 + 242); // UMT5 whole, and the VAE for the start picture
        QCOMPARE(stages[1].weightsMb, 8343);       // one Wan 2.2 model, not both
        QCOMPARE(stages[1].workMb, 4320);          // 640 x 384 x 9 latent frames, twice for guidance 3.5
    }

    void aTooBigGraphDoesNotFitA24GbCard() {
        // MiniMax H3 at its template's 2048 x 2048: its diffusion model and work alone are more than the card has free.
        const QList<GpuWork> minimax = threeStages({file(GpuPart::TextEncoder, "qwen3vl_32b_minimax_h3_int8_convrot.safetensors", 27141342152, true),
                                                    file(GpuPart::Diffusion, "minimax_h3_image_pruned_int8_convrot.safetensors", 20979314802),
                                                    file(GpuPart::Vae, "minimax_h3_image_vae_fp16.safetensors", 1168505312)},
                                                   QSize(2048, 2048));
        const GpuPlaceEstimate estimate = estimateGpuMemory(minimax, {rtx3090()}).first();
        QCOMPARE(estimate.fit, GpuPlaceEstimate::Fit::Offloads);
        QCOMPARE(estimate.needNode, QString("sample")); // the stage that does not fit alone is the one named
        QCOMPARE(estimate.peakNode, QString("decode")); // and the peak is still where everything is loaded
        QVERIFY(estimate.peakMb > 24576);
        QVERIFY2(estimate.line().contains("does not fit"), qPrintable(estimate.line()));
    }

    void aPeakOverTheFreeMemoryWhoseStagesFitIsTight() {
        QCOMPARE(estimateGpuMemory(klein9b(), {rtx3090(16000)}).first().fit, GpuPlaceEstimate::Fit::Tight);
        QCOMPARE(estimateGpuMemory(klein9b(), {rtx3090(10000)}).first().fit, GpuPlaceEstimate::Fit::Offloads);
        // A place whose card is not known (an older helper) has no verdict.
        GpuPlace host{"gx10", "gx10", "host", {}, {}, {}};
        QList<GpuWork> there = klein9b();
        for (GpuWork &work : there)
            work.place = "gx10";
        QCOMPARE(estimateGpuMemory(there, {rtx3090(), host}).first().fit, GpuPlaceEstimate::Fit::Unknown);
    }

    void eachPlaceIsEstimatedOnItsOwn() {
        QList<GpuWork> work = klein9b();
        work[1].place = "gx10"; // the sampling on the paired host, the rest here
        const QList<GpuPlaceEstimate> estimate = estimateGpuMemory(work, {rtx3090(), {"gx10", "gx10", "host", "NVIDIA GB10", 122000, 100000}});
        QCOMPARE(estimate.size(), 2);
        QCOMPARE(estimate[0].stages.size(), 2);
        QCOMPARE(estimate[1].place.gpu, QString("NVIDIA GB10"));
        QCOMPARE(estimate[1].peakMb, 9771 + 1024 + kGpuRuntimeMb);
    }

    void aNodeThatDeclaresItsMemoryNeedsAtLeastThat() {
        GpuWork pack = stage("segment", QString(), {file(GpuPart::Own, "birefnet.onnx", 400 * 1024 * 1024)});
        pack.declaredMb = 6000;
        QCOMPARE(estimateGpuMemory({pack}, {rtx3090()}).first().peakMb, 6000);
    }

    void theLastRunShowsOnlyWhenItsPeakStageWasMeasured() {
        QHash<QString, qint64> measured;
        const auto lookup = [&](const QString &, const QString &work) -> std::optional<qint64> {
            const auto found = measured.constFind(work);
            return found != measured.cend() ? std::optional<qint64>(*found) : std::nullopt;
        };
        GpuPlaceEstimate estimate = estimateGpuMemory(klein9b(), {rtx3090()}, lookup).first();
        QVERIFY(!estimate.lastRunMb);
        measured.insert(estimate.stages[0].work, 6000); // the text encode only
        QVERIFY(!estimateGpuMemory(klein9b(), {rtx3090()}, lookup).first().lastRunMb);
        measured.insert(estimate.stages[2].work, 19184); // the decode, where it peaks
        estimate = estimateGpuMemory(klein9b(), {rtx3090()}, lookup).first();
        QCOMPARE(estimate.lastRunMb, std::optional<qint64>(19184 + kGpuRuntimeMb)); // a measured peak leaves the runtime out
        QVERIFY(estimate.stages[0].work.startsWith("text.encode|")); // a picture's encode names no size, as the helper's job does
        QVERIFY(estimate.stages[0].work.endsWith("||0"));
    }

    void measuredPeaksAreKeptPerDeviceAndWork() {
        const QString path = m_dir.filePath("gpu_peaks.json");
        GpuPeaks peaks(path);
        const QString work = GpuPeaks::workKey("latent.sample", {"/a/dit.gguf", "/b/vae.safetensors"}, QSize(1024, 1024), 0);
        QCOMPARE(work, GpuPeaks::workKey("latent.sample", {"/b/vae.safetensors", "/a/dit.gguf"}, QSize(1024, 1024), 0)); // any order
        QVERIFY(work != GpuPeaks::workKey("latent.sample", {"/a/dit.gguf", "/b/vae.safetensors"}, QSize(1024, 768), 0));
        peaks.record("cuda:RTX", work, 17148);
        peaks.record("cuda:RTX", work, 17200); // the last one is kept
        QCOMPARE(GpuPeaks(path).peak("cuda:RTX", work), std::optional<qint64>(17200));
        QVERIFY(!GpuPeaks(path).peak("vulkan:RTX", work));
        for (int i = 0; i < GpuPeaks::kKept; ++i)
            peaks.record("cuda:RTX", QString::number(i), 100 + i);
        QVERIFY(!peaks.peak("cuda:RTX", work)); // the oldest went
        QCOMPARE(peaks.peak("cuda:RTX", QString::number(GpuPeaks::kKept - 1)), std::optional<qint64>(100 + GpuPeaks::kKept - 1));
    }

    void anUpscaleKeepsTheDiffusionModelsAndARestoreDoesNot() {
        // The helper's Contexts: an upscaler is loaded beside the diffusion context; a restore frees everything first.
        QList<GpuWork> work = klein9b();
        GpuWork upscale = stage("upscale", "image.upscale", {file(GpuPart::Own, "RealESRGAN_x4plus.safetensors", 67040989)});
        work << upscale;
        const GpuPlaceEstimate kept = estimateGpuMemory(work, {rtx3090()}).first();
        QCOMPARE(kept.stages.last().heldMb, 5731 + 9771 + 321 + 64 + 1024 + kGpuRuntimeMb);
        work.last() = stage("restore", "image.restore", {file(GpuPart::Own, "seedvr2_7b_int8_convrot.safetensors", 8000000000)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 7629 + 1024 + kGpuRuntimeMb);
        work << stage("decode2", "latent.decode", klein9b().first().files, QSize(1024, 1024)); // the restore's context ended with it
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 321 + 2831 + kGpuRuntimeMb);
    }

    void aReconstructHoldsOnlyItsOwnModelForItsJob() {
        // VGGT (3D View): the helper frees every other model for it and drops it when the job ends, as for a restore.
        QList<GpuWork> work = klein9b();
        work << stage("view", "image.reconstruct", {file(GpuPart::Own, "vggt_fp16.onnx", 4429215), file(GpuPart::Own, "vggt_fp16.onnx_data", 2385071170)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 4 + 2275 + 750 + kGpuRuntimeMb);
        work << stage("decode2", "latent.decode", klein9b().first().files, QSize(1024, 1024));
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 321 + 2831 + kGpuRuntimeMb);
    }
    void aRemoveBackgroundHoldsOnlyItsOwnModelForItsJob() {
        // BiRefNet (Remove Background Mask, Swin-L): like a reconstruct, the helper frees the others for it and drops it with the job.
        QList<GpuWork> work = klein9b();
        work << stage("cut", "image.removebg", {file(GpuPart::Own, "BiRefNet-general-epoch_244.onnx", 972666916)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 928 + 3000 + kGpuRuntimeMb);
        work << stage("decode2", "latent.decode", klein9b().first().files, QSize(1024, 1024));
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 321 + 2831 + kGpuRuntimeMb);
    }
    void aSegmentHoldsOnlyItsOwnBundleForItsJob() {
        // SAM 2.1 (Select Subject, base+ bundle): the helper frees the others for it and drops it with the job, as for a Remove Background.
        QList<GpuWork> work = klein9b();
        work << stage("pick", "image.segment", {file(GpuPart::Own, "sam2.1_hiera_base_plus_20260221.zip", 271998747)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 259 + 2500 + kGpuRuntimeMb);
        work << stage("decode2", "latent.decode", klein9b().first().files, QSize(1024, 1024));
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 321 + 2831 + kGpuRuntimeMb);
    }
    void aFindHoldsOnlyItsOwnModelForItsJob() {
        // GroundingDINO tiny (Find by Text, half precision file): the helper frees the others for it and drops it with the job, as for a Segment.
        QList<GpuWork> work = klein9b();
        work << stage("find", "image.find", {file(GpuPart::Own, "grounding-dino-tiny_fp16.onnx", 360393267)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 344 + 1500 + kGpuRuntimeMb);
        work << stage("decode2", "latent.decode", klein9b().first().files, QSize(1024, 1024));
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 321 + 2831 + kGpuRuntimeMb);
    }
    void aRemoveObjectAndADepthHoldOnlyTheirOwnModelForTheirJob() {
        // LaMa and Depth Anything Small: as a Find, the helper frees the others for them and drops them with the job.
        QList<GpuWork> work = klein9b();
        work << stage("fill", "image.removeobject", {file(GpuPart::Own, "lama_fp32.onnx", 208044816)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 198 + 2000 + kGpuRuntimeMb);
        work << stage("depth", "image.depth", {file(GpuPart::Own, "depth-anything-v2-small.onnx", 99060839)});
        QCOMPARE(estimateGpuMemory(work, {rtx3090()}).first().stages.last().heldMb, 94 + 1500 + kGpuRuntimeMb);
    }
    void aLoraWorkflowsStagesAreKeyedAsTheHelpersJobs() {
        // The estimate's key of each stage is the one HelperProvider records the job's measured peak under: the context's files,
        // not the LoRAs (the helper is sent them for the encode and the sample only).
        QList<GpuWork> work = klein9b();
        for (GpuWork &item : work)
            item.files << file(GpuPart::Lora, "style.safetensors", 400000000);
        const QList<GpuStageEstimate> stages = estimateGpuMemory(work, {rtx3090()}).first().stages;
        const QJsonObject context{{"diffusion_model_path", "/models/flux-2-klein-9b-Q8_0.gguf"},
                                  {"llm_path", "/models/Qwen3-8B-Q8_0.gguf"},
                                  {"vae_path", "/models/flux2-vae.safetensors"}};
        const QJsonArray loras{QJsonObject{{"path", "/models/style.safetensors"}, {"multiplier", 0.8}}};
        JobRequest decode;
        decode.capability = "latent.decode";
        decode.params = QJsonObject{{"context", context}, {"width", 1024}, {"height", 1024}};
        QCOMPARE(stages[2].work, HelperProvider::peakWork(decode));
        JobRequest sample;
        sample.capability = "latent.sample";
        sample.params = QJsonObject{{"context", context}, {"loras", loras}, {"width", 1024}, {"height", 1024}};
        QCOMPARE(stages[1].work, HelperProvider::peakWork(sample));
        JobRequest encode;
        encode.capability = "text.encode";
        encode.params = QJsonObject{{"context", context}, {"loras", loras}};
        QCOMPARE(stages[0].work, HelperProvider::peakWork(encode));
    }

    void theHelperTellsWhatItHoldsFromItsOwnJobs() {
        using fugue_helper::HeldMemory;
        using Reading = std::optional<std::pair<size_t, size_t>>;
        const size_t total = size_t(24) << 30;
        HeldMemory held;
        held.before(Reading({20ull << 30, total}));
        held.after(Reading({8ull << 30, total}), true); // a job loaded 12 GB and kept it
        QCOMPARE(held.held(), size_t(12) << 30);
        QCOMPARE(held.free(), std::optional<size_t>(size_t(8) << 30));
        held.before(Reading({6ull << 30, total}));      // another program took 2 GB between jobs: not the helper's
        held.after(Reading({5ull << 30, total}), true); // the next job kept 1 GB more
        QCOMPARE(held.held(), size_t(13) << 30);
        held.before(Reading({5ull << 30, total}));
        held.after(Reading({18ull << 30, total}), false); // it freed its models: nothing held, whatever the figures say
        QCOMPARE(held.held(), size_t(0));
        // Vulkan without the memory budget says the whole heap is free, always: nothing can be told.
        held.before(Reading({total, total}));
        held.after(Reading({total, total}), true);
        QCOMPARE(held.held(), size_t(0));
        QVERIFY(!held.free());
        QCOMPARE(held.total(), total);
        fugue_helper::PeakMeter peak([&] { return Reading({total, total}); }, std::chrono::milliseconds(1));
        peak.idle();
        peak.start();
        QVERIFY(!peak.stop()); // no peak_vram_mb: 0 would say the job held nothing
    }

    void aHelperSaysItsCardInDescribe() {
        const Description said = parseDescription(QJsonObject{{"engine", "sdcpp"},
                                                              {"gpu", "NVIDIA GB10"},
                                                              {"free_memory_bytes", 9e10},
                                                              {"gpu_memory", QJsonObject{{"free_bytes", 1e11}, {"total_bytes", 1.28e11}}}},
                                                  "sdcpp", {});
        QCOMPARE(said.gpuTotalBytes, std::optional<qint64>(128000000000));
        QCOMPARE(said.gpuFreeBytes, std::optional<qint64>(100000000000));
        // Free for a run is what is free and what its own models hold, at most the card; no free_bytes, not known.
        const QJsonObject held{{"engine", "sdcpp"}, {"gpu_memory", QJsonObject{{"free_bytes", 9e10}, {"held_bytes", 6e10}, {"total_bytes", 1.28e11}}}};
        QCOMPARE(parseDescription(held, "sdcpp", {}).gpuFreeBytes, std::optional<qint64>(128000000000));
        const QJsonObject unknown{{"engine", "sdcpp"}, {"gpu_memory", QJsonObject{{"held_bytes", 0}, {"total_bytes", 1.28e11}}}};
        QVERIFY(!parseDescription(unknown, "sdcpp", {}).gpuFreeBytes);
        QVERIFY(!parseDescription(QJsonObject{{"engine", "sdcpp"}}, "sdcpp", {}).gpuTotalBytes); // an older helper says nothing
    }
};

QTEST_GUILESS_MAIN(TestGpuEstimate)
#include "test_gpu_estimate.moc"
