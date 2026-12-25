// The component nodes (spec 14.3, 2.5, 2.6, 8.10): Load Models, Apply LoRA, Text Encode,
// Empty Latent, Sampler, VAE Decode and VAE Encode, run by the helper's stage capabilities.
//
// Seams: the kernels each node type registers, driven by hand as the scheduler drives them
// (a NodeKernel's run, a ProviderKernel's request and outputs); and at the bottom the shipped
// `fugue` binary running a graph of them through the fake helper (tests/helper_support).

#include <algorithm>
#include <cmath>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <vips/vips8>

#include "../test_paths.h"
#include "engine/compile_for_run.h"
#include "engine/document.h"
#include "engine/ffmpeg.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/media.h"
#include "engine/model_catalog.h"
#include "engine/model_library.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/remote_data.h"
#include "engine/remote_helper_provider.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/denoise_cut.h"
#include "nodes/kernels.h"
#include "nodes/model_step.h"
#include "../engine/fake_http.h"
#include "../engine/provider_support.h"

using namespace fugue;

namespace {

const QString kLoadModels = QStringLiteral("fugue/load-models");
const QString kApplyLora = QStringLiteral("fugue/apply-lora");
const QString kTextEncode = QStringLiteral("fugue/text-encode");
const QString kEmptyLatent = QStringLiteral("fugue/empty-latent");
const QString kSampler = QStringLiteral("fugue/sampler");
const QString kVaeDecode = QStringLiteral("fugue/vae-decode");
const QString kEmptyVideoLatent = QStringLiteral("fugue/empty-video-latent");
const QString kVaeDecodeVideo = QStringLiteral("fugue/vae-decode-video");
const QString kVaeEncode = QStringLiteral("fugue/vae-encode");
const QString kVaeEncodeVideo = QStringLiteral("fugue/vae-encode-video");
const QString kTokenizerFile = QStringLiteral("tokenizers/qwen3.5_tokenizer.json");

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(bytes) != bytes.size())
        qFatal("cannot write %s", qPrintable(path));
}

// A safetensors file's header with these tensor shapes, and no data: what model_shape.h reads.
QByteArray safetensors(const QJsonObject &shapes) {
    QJsonObject header;
    for (auto it = shapes.begin(); it != shapes.end(); ++it)
        header.insert(it.key(), QJsonObject{{"dtype", "F16"}, {"shape", it.value()}, {"data_offsets", QJsonArray{0, 0}}});
    const QByteArray json = QJsonDocument(header).toJson(QJsonDocument::Compact);
    QByteArray out;
    for (int i = 0; i < 8; ++i) // the header's length, little-endian
        out.append(char((quint64(json.size()) >> (8 * i)) & 0xff));
    return out + json;
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// What the helper's stage capabilities offer (engine/helper_provider.h): one model with an empty
// handle, the model files coming in the job.
Selection helperSelection() {
    Selection chosen;
    chosen.instance = QStringLiteral("Fugue helper");
    chosen.engine = QStringLiteral("sdcpp");
    chosen.model.status = ModelStatus::Ready;
    return chosen;
}

// The same on a paired host (8.10): it reads none of this machine's files.
Selection remoteSelection() {
    Selection chosen = helperSelection();
    chosen.instance = QStringLiteral("gx10");
    chosen.sharesFilesystem = false;
    return chosen;
}

class Bench {
public:
    Bench() : hashes(dir.filePath("hashes.json")) {
        nodes::addBuiltinNodeTypes(registry);
        nodes::addBuiltinKernels(kernels);
        QDir().mkpath(workDir());
    }

    // A model file in a folder of Fugue's models folder (the test's own data folder), and its
    // handle.
    QJsonObject model(const QString &type, const QString &file, const QByteArray &bytes = {}) {
        const QByteArray content = bytes.isEmpty() ? file.toUtf8() + " weights" : bytes;
        writeFile(modelPath(file), content);
        return QJsonObject{{"resource", type}, {"hash", sha256(content)}, {"name", QFileInfo(file).fileName()}};
    }
    static QString modelPath(const QString &file) { return dataDir() + "/models/" + file; }

    // Z-Image Turbo as the owner's ComfyUI folder has it.
    QJsonObject zImage() {
        return QJsonObject{{"diffusion_model", model("fugue/diffusion-model", "diffusion_models/z-image-turbo.gguf")},
                           {"text_encoder", model("fugue/text-encoder", "clip/Qwen3-4B.gguf")},
                           {"vae", model("fugue/vae", "vae/ae.safetensors")}};
    }
    // Wan 2.2 14B as the owner's ComfyUI folder has it: a low- and a high-noise diffusion model, UMT5
    // (a T5, which the header says: the file's name does not) and Wan's VAE.
    QJsonObject wan() {
        const QByteArray umt5 = safetensors({{"shared.weight", QJsonArray{256384, 4096}},
                                             {"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}});
        return QJsonObject{{"diffusion_model", model("fugue/diffusion-model", "unet/Wan2.2-T2V-A14B-LowNoise-Q4_K_S.gguf")},
                           {"high_noise_diffusion_model", model("fugue/diffusion-model", "unet/Wan2.2-T2V-A14B-HighNoise-Q4_K_S.gguf")},
                           {"text_encoder", model("fugue/text-encoder", "text_encoders/umt5_xxl_fp8_e4m3fn_scaled.safetensors", umt5)},
                           {"vae", model("fugue/vae", "vae/wan_2.1_vae.safetensors")}};
    }
    // The model Load Models makes of them.
    QJsonObject loaded(const QJsonObject &parts) {
        Values inputs;
        for (auto it = parts.begin(); it != parts.end(); ++it)
            inputs.insert(it.key(), Value(it.value()));
        const Result<Values> out = run(kLoadModels, inputs);
        if (!out)
            qFatal("Load Models failed: %s", qPrintable(out.error().message));
        return out->value("model").json().toObject();
    }

    QString workDir() const { return dir.filePath("work"); }

    const NodeType &type(const QString &id) const { return *registry.nodeType(id); }

    // The scheduler fills defaults in before a kernel sees the inputs (node_kernel.h).
    NodeContext context(const QString &id, Values inputs) {
        for (const InputSpec &spec : type(id).inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext context;
        context.node = QStringLiteral("n");
        context.run = QStringLiteral("20261120-120000-000-test");
        context.type = &type(id);
        context.inputs = inputs;
        context.workDir = workDir();
        context.progress = [](double, const QString &, const QString &) {};
        context.cancelled = [] { return false; };
        context.hashes = &hashes;
        context.registry = &registry;
        return context;
    }

    Result<Values> run(const QString &id, const Values &inputs) { return kernels.node(id)->run(context(id, inputs)); }

    Result<JobRequest> request(const QString &id, const Values &inputs) {
        return kernels.provider(id)->request(context(id, inputs), helperSelection());
    }

    Result<JobRequest> remoteRequest(const QString &id, const Values &inputs) {
        return kernels.provider(id)->request(context(id, inputs), remoteSelection());
    }

    Result<Values> outputs(const QString &id, const Values &inputs, const JobResult &result) {
        return kernels.provider(id)->outputs(context(id, inputs), helperSelection(), result);
    }

    QTemporaryDir dir;
    FileHashes hashes;
    Registry registry;
    Kernels kernels;
};

// A picture of this size and format in the test's folder, probed as the scheduler hands it over.
MediaHandle picture(Bench &bench, const QString &name, int width, int height, int bands = 3) {
    initVips();
    const QString path = bench.dir.filePath(name);
    (vips::VImage::black(width, height, vips::VImage::option()->set("bands", bands)) + 90)
        .cast(VIPS_FORMAT_UCHAR)
        .write_to_file(path.toUtf8().constData());
    const Result<MediaHandle> image = MediaHandle::probe(MediaType::Image, path, bench.hashes);
    if (!image)
        qFatal("cannot probe %s", qPrintable(path));
    return image.value();
}

// A test video of this size, length and rate (ffmpeg's test pattern, H.264 in Matroska), probed as a
// Load Video does.
MediaHandle testVideo(Bench &bench, const QString &name, int width, int height, int frames, int fps, bool sound = false) {
    const QString path = bench.dir.filePath(name);
    const QString seconds = QString::number(double(frames) / fps, 'f', 4);
    QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i",
                     QStringLiteral("testsrc2=size=%1x%2:rate=%3:duration=%4").arg(width).arg(height).arg(fps).arg(seconds)};
    if (sound)
        args << "-f" << "lavfi" << "-i" << QStringLiteral("sine=frequency=440:duration=%1").arg(seconds) << "-c:a" << "flac";
    args << "-frames:v" << QString::number(frames) << "-c:v" << "libx264" << "-pix_fmt" << "yuv420p" << "-f" << "matroska" << path;
    const Result<QByteArray> made = ffmpeg::run(QStringLiteral("ffmpeg"), args, QStringLiteral("node_failed"));
    if (!made)
        qFatal("ffmpeg: %s", qPrintable(made.error().message));
    const Result<MediaHandle> video = MediaHandle::probe(MediaType::Video, path, bench.hashes);
    if (!video)
        qFatal("cannot probe %s", qPrintable(path));
    return video.value();
}

// A one-channel mask of this size with the rectangle `painted` white (255), probed as a picture.
MediaHandle maskPicture(Bench &bench, const QString &name, int width, int height, const QRect &painted, double gray = 255.0) {
    initVips();
    const QString path = bench.dir.filePath(name);
    vips::VImage mask = vips::VImage::black(width, height).copy_memory();
    if (!painted.isEmpty())
        mask.draw_rect(std::vector<double>{gray}, painted.left(), painted.top(), painted.width(), painted.height(),
                       vips::VImage::option()->set("fill", true));
    mask.write_to_file(path.toUtf8().constData());
    const Result<MediaHandle> image = MediaHandle::probe(MediaType::Image, path, bench.hashes);
    if (!image)
        qFatal("cannot probe %s", qPrintable(path));
    return image.value();
}

// The tokenizers folder holds `bytes` as qwen3.5_tokenizer.json, and a person's catalog entry of the id `qwen3.5-tokenizer` (which
// replaces Fugue's) names that file.
void useCatalogTokenizer(Bench &bench, const QByteArray &bytes) {
    bench.model("fugue/tokenizer", kTokenizerFile, bytes);
    QDir().mkpath(dataDir() + "/catalog");
    writeFile(dataDir() + "/catalog/test.json",
              QJsonDocument(QJsonObject{{"catalog", 1},
                                        {"models", QJsonArray{QJsonObject{{"id", "qwen3.5-tokenizer"},
                                                                          {"resource", "fugue/tokenizer"},
                                                                          {"title", "Qwen3.5 tokenizer"},
                                                                          {"file", "qwen3.5_tokenizer.json"},
                                                                          {"url", "https://example.com/tokenizer.json"},
                                                                          {"size", bytes.size()},
                                                                          {"sha256", QString(sha256(bytes)).remove("sha256:")}}}}})
                  .toJson());
}

} // namespace

class TestComponentNodes : public QObject {
    Q_OBJECT

private slots:
    // --- Text Encode's prompt check (12.6): a picture the prompt names that is not linked warns before the run ---

    void aPromptNamingAnUnlinkedPictureWarnsOnReferences() {
        QCOMPARE(nodes::unlinkedItemMentioned("Put the hat of <Picture 3> on <Picture 1>", "Picture %1", 2), 3);
        QCOMPARE(nodes::unlinkedItemMentioned("picture 2 and PICTURE2 and Picture  2", "Picture %1", 1), 2);
        QCOMPARE(nodes::unlinkedItemMentioned("Picture 1 and picture 2", "Picture %1", 2), 0);
        QCOMPARE(nodes::unlinkedItemMentioned("Pictures 3, Picture 30x, image 5, MyPicture 4", "Picture %1", 2), 0);
        QCOMPARE(nodes::unlinkedItemMentioned("Picture 12 then Picture 4", "Picture %1", 3), 12);

        Bench bench;
        const auto check = [&](const QString &prompt, std::optional<int> linked) {
            NodeContext context = bench.context("fugue/text-encode", {{"prompt", Value(prompt)}});
            if (linked) {
                context.linkedInputs.insert("references");
                context.linkedItems.insert("references", *linked);
            }
            return bench.kernels.provider("fugue/text-encode")->check(context);
        };
        Errors found = check("Swap the woman in <Picture 1> with the one in <Picture 3>.", 2);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().severity, Error::Severity::Warning); // a warning: the run is not refused
        QCOMPARE(found.first().input, QString("references"));
        QCOMPARE(found.first().message, QString("The prompt mentions Picture 3, but 2 pictures are linked."));
        QCOMPARE(check("Swap <Picture 1> and <Picture 2>.", 2).size(), 0);
        QCOMPARE(check("Picture 1 in the snow.", std::nullopt).first().message,
                 QString("The prompt mentions Picture 1, but no pictures are linked."));
        // Linked, but how many items is not known before a run (a list output upstream): no word.
        NodeContext unknown = bench.context("fugue/text-encode", {{"prompt", Value("Picture 4")}});
        unknown.linkedInputs.insert("references");
        QVERIFY(bench.kernels.provider("fugue/text-encode")->check(unknown).isEmpty());
        // A prompt that is linked is not known under validate either.
        QVERIFY(bench.kernels.provider("fugue/text-encode")->check(bench.context("fugue/text-encode", {})).isEmpty());
    }

    // --- the types (2.2, 2.6, 8.9) ---

    void theModelTypesAreFoundInComfyUIsFolders() {
        Bench bench;
        const ModelLibrary library({QStringLiteral("/models")}, &bench.registry);
        const auto folders = [&](const char *type) { return library.folders(*PortType::parse(QString::fromLatin1(type))); };
        QCOMPARE(folders("fugue/diffusion-model"),
                 (QStringList{"/models/diffusion-model", "/models/diffusion_models", "/models/unet", "/models/DiffusionModels"}));
        QCOMPARE(folders("fugue/text-encoder"),
                 (QStringList{"/models/text-encoder", "/models/text_encoders", "/models/clip", "/models/TextEncoders"}));
        // ComfyUI's names come first; the A1111, Forge, SwarmUI and Stability Matrix names follow them (#619: pack.json appends them).
        QCOMPARE(folders("fugue/vae"), (QStringList{"/models/vae", "/models/VAE"}));
        QCOMPARE(folders("fugue/lora"), (QStringList{"/models/lora", "/models/loras", "/models/Lora", "/models/LyCORIS"}));
        QCOMPARE(folders("fugue/model"),
                 (QStringList{"/models/checkpoints", "/models/Stable-diffusion", "/models/Stable-Diffusion", "/models/StableDiffusion"}));
        QCOMPARE(bench.registry.portKind(*PortType::parse("fugue/latent")), PortKind::Data);
        QCOMPARE(bench.registry.portKind(*PortType::parse("fugue/conditioning")), PortKind::Data);
    }

    // --- Load Models and Apply LoRA: handles only, nothing is loaded (2.5) ---

    void loadModelsMakesOneModelOfTheThreeFiles() {
        Bench bench;
        const QJsonObject parts = bench.zImage();
        const QJsonObject model = bench.loaded(parts);
        QCOMPARE(model.value("resource").toString(), QStringLiteral("fugue/model"));
        const QJsonObject derived = model.value("derived").toObject();
        QCOMPARE(derived.value("base").toObject(), parts.value("diffusion_model").toObject());
        QCOMPARE(derived.value("text_encoder").toObject(), parts.value("text_encoder").toObject());
        QCOMPARE(derived.value("vae").toObject(), parts.value("vae").toObject());
        QVERIFY(!derived.contains("apply"));
    }

    void applyLoraStacksStepsOnTheModel() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QJsonObject detail = bench.model("fugue/lora", "loras/detail.safetensors");
        const QJsonObject ink = bench.model("fugue/lora", "loras/style/ink.safetensors");
        const Result<Values> once =
            bench.run(kApplyLora, {{"model", Value(model)}, {"lora", Value(detail)}, {"strength", Value(0.8)}});
        QVERIFY(once);
        const Result<Values> twice =
            bench.run(kApplyLora, {{"model", once->value("model")}, {"lora", Value(ink)}});
        QVERIFY(twice);
        const QJsonObject derived = twice->value("model").json().toObject().value("derived").toObject();
        QCOMPARE(derived.value("base"), model.value("derived").toObject().value("base"));
        QCOMPARE(derived.value("vae"), model.value("derived").toObject().value("vae"));
        const QJsonArray apply = derived.value("apply").toArray();
        QCOMPARE(apply.size(), 2);
        QCOMPARE(apply.at(0).toObject(), (QJsonObject{{"lora", detail}, {"strength", 0.8}}));
        QCOMPARE(apply.at(1).toObject(), (QJsonObject{{"lora", ink}, {"strength", 1}})); // the default
    }

    // --- stages on a paired host (8.10): handles, not paths; the host checks ---

    void aHostThatDoesNotShareTheFilesystemGetsHandlesNotPaths() {
        Bench bench;
        const QJsonObject parts = bench.zImage();
        const QJsonObject lora = bench.model("fugue/lora", "loras/detail.safetensors");
        const Result<Values> withLora = bench.run(
            kApplyLora, {{"model", Value(bench.loaded(parts))}, {"lora", Value(lora)}, {"strength", Value(0.5)}});
        QVERIFY(withLora);
        const Result<JobRequest> request =
            bench.remoteRequest(kTextEncode, {{"model", withLora->value("model")}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const auto handle = [](const QJsonObject &part, const QString &file) {
            return QJsonObject{{"name", part.value("name")}, {"sha256", part.value("hash")},
                               {"size", double(QFileInfo(Bench::modelPath(file)).size())}};
        };
        QCOMPARE(request->params.value("context").toObject(),
                 (QJsonObject{{"diffusion_model_path", handle(parts.value("diffusion_model").toObject(), "diffusion_models/z-image-turbo.gguf")},
                              {"llm_path", handle(parts.value("text_encoder").toObject(), "clip/Qwen3-4B.gguf")},
                              {"vae_path", handle(parts.value("vae").toObject(), "vae/ae.safetensors")}}));
        QCOMPARE(request->params.value("loras").toArray(),
                 (QJsonArray{QJsonObject{{"path", handle(lora, "loras/detail.safetensors")}, {"multiplier", 0.5}}}));
    }

    void aModelThatIsNotOnThisMachineIsForTheHostToFind() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        QVERIFY(QFile::remove(Bench::modelPath("vae/ae.safetensors")));
        const Result<JobRequest> remote = bench.remoteRequest(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY2(remote, remote ? "" : qPrintable(remote.error().message));
        const QJsonObject vae = remote->params.value("context").toObject().value("vae_path").toObject();
        QCOMPARE(vae.value("name").toString(), QStringLiteral("ae.safetensors"));
        QVERIFY(vae.value("sha256").toString().startsWith("sha256:"));
        QVERIFY(!vae.contains("size")); // not here, so not known
        // On this machine it is still model_missing.
        QCOMPARE(bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}}).error().code,
                 QStringLiteral("model_missing"));
    }

    void thePartsAreNotCheckedHereForAHost() {
        Bench bench;
        // A text encoder that does not fit, as in aTextEncoderOrVaeThatDoesNotFitIsModelMismatch.
        const auto file = [&](const QString &type, const QString &path, const QJsonObject &shapes) {
            return bench.model(type, path, safetensors(shapes));
        };
        const QJsonObject parts{
            {"diffusion_model", file("fugue/diffusion-model", "diffusion_models/z.safetensors",
                                     {{"cap_embedder.1.weight", QJsonArray{3840, 2560}}, {"x_embedder.weight", QJsonArray{3840, 64}}})},
            {"text_encoder", file("fugue/text-encoder", "text_encoders/t5.safetensors",
                                  {{"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}})},
            {"vae", file("fugue/vae", "vae/flux2-vae.safetensors", {{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}})}};
        const QJsonObject model = bench.loaded(parts);
        const Result<JobRequest> here = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QCOMPARE(here.error().code, QStringLiteral("model_mismatch"));
        QVERIFY(bench.remoteRequest(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}}));
    }

    void stagesOnTwoMachinesPassTheirFilesThroughTheRunFolder() {
        // Encode on this machine (its conditioning is a file in the local run folder), sample on
        // the host: the Sampler's job names that file, and the provider uploads it.
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QString conditioning = bench.workDir() + "/conditioning.bin";
        writeFile(conditioning, "CONDITIONING-BYTES");
        const Result<Values> encoded = bench.outputs(
            kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}},
            JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", conditioning}, {"format", "conditioning"}}}}, {}});
        QVERIFY(encoded);
        const Result<Values> size = bench.run(kEmptyLatent, {{"width", Value(512)}, {"height", Value(512)}});
        QVERIFY(size);
        const Result<JobRequest> request = bench.remoteRequest(
            kSampler, {{"model", Value(model)}, {"conditioning", encoded->value("conditioning")}, {"latent", size->value("latent")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));

        fugue::test::FakeHttpServer host;
        QVERIFY(host.listen());
        host.on("POST", "/fugue/v1/submit", [](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, R"({"job":"j1"})"};
        });
        ProviderInstance instance;
        instance.name = QStringLiteral("gx10");
        instance.type = QStringLiteral("fugue-helper");
        instance.address = QString::fromLatin1(host.origin());
        instance.key = QStringLiteral("k");
        RemoteHelperProvider provider(instance);
        JobRequest sent = *request;
        sent.outputDir = bench.workDir();
        const Result<QString> job = fugue::test::await<QString>([&](Reply<QString> reply) { provider.submit(sent, reply); });
        QVERIFY(job);
        const QJsonObject body = QJsonDocument::fromJson(host.requestsTo("POST", "/fugue/v1/submit").first().body).object();
        const QJsonObject uploaded = body.value("inputs").toObject().value("conditioning").toObject();
        QCOMPARE(QByteArray::fromBase64(uploaded.value("data").toString().toLatin1()), QByteArray("CONDITIONING-BYTES"));
        QCOMPARE(uploaded.value("format").toString(), QStringLiteral("conditioning"));
        QVERIFY(body.value("params").toObject().value("context").toObject().value("vae_path").toObject().contains("sha256"));
    }

    // --- Text Encode ---

    void textEncodeSendsThePromptsAndEveryFileOfTheModel() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a red fox")},
                                        {"negative_prompt", Value("blurry")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->capability, QStringLiteral("text.encode"));
        QVERIFY(request->model.isEmpty()); // any ready model: the files go in the job
        QCOMPARE(request->params.value("prompt").toString(), QStringLiteral("a red fox"));
        QCOMPARE(request->params.value("negative_prompt").toString(), QStringLiteral("blurry"));
        // Every component, as stable-diffusion.cpp loads a model (and checks) as one context.
        QCOMPARE(request->params.value("context").toObject(),
                 (QJsonObject{{"diffusion_model_path", Bench::modelPath("diffusion_models/z-image-turbo.gguf")},
                              {"llm_path", Bench::modelPath("clip/Qwen3-4B.gguf")},
                              {"vae_path", Bench::modelPath("vae/ae.safetensors")}}));
        // The negative set is always made: the Sampler's guidance decides whether it is used.
        QVERIFY(request->params.value("sample.guidance.txt_cfg").toDouble() != 1);
        QVERIFY(!request->params.contains("loras"));
    }

    void textEncodeAppliesTheModelsLoras() {
        Bench bench;
        const Result<Values> withLora = bench.run(
            kApplyLora, {{"model", Value(bench.loaded(bench.zImage()))},
                         {"lora", Value(bench.model("fugue/lora", "loras/detail.safetensors"))}, {"strength", Value(0.5)}});
        QVERIFY(withLora);
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", withLora->value("model")}, {"prompt", Value("a fox")}});
        QVERIFY(request);
        QCOMPARE(request->params.value("loras").toArray(),
                 (QJsonArray{QJsonObject{{"path", Bench::modelPath("loras/detail.safetensors")}, {"multiplier", 0.5}}}));
    }

    void aModelFileThatIsNotHereIsModelMissingOnTheModelInput() {
        Bench bench;
        const QJsonObject parts = bench.zImage();
        const QJsonObject model = bench.loaded(parts);
        QVERIFY(QFile::remove(Bench::modelPath("vae/ae.safetensors")));
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_missing"));
        QCOMPARE(request.error().input, QStringLiteral("model"));
    }

    // #85: parts whose headers say they do not fit fail before the helper is asked.
    void aTextEncoderOrVaeThatDoesNotFitIsModelMismatch() {
        Bench bench;
        const QJsonObject zImage = bench.model("fugue/diffusion-model", "diffusion_models/z.safetensors",
                                               safetensors({{"cap_embedder.1.weight", QJsonArray{3840, 2560}},
                                                            {"x_embedder.weight", QJsonArray{3840, 64}}}));
        const QJsonObject qwen4b = bench.model("fugue/text-encoder", "text_encoders/qwen_3_4b.safetensors",
                                               safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 2560}}}));
        const QJsonObject qwen8b = bench.model("fugue/text-encoder", "text_encoders/qwen_3_8b.safetensors",
                                               safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 4096}}}));
        const QJsonObject ae = bench.model("fugue/vae", "vae/ae.safetensors",
                                           safetensors({{"decoder.conv_in.weight", QJsonArray{512, 16, 3, 3}}}));
        const QJsonObject flux2vae = bench.model("fugue/vae", "vae/flux2-vae.safetensors",
                                                 safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}}));
        const auto encode = [&](const QJsonObject &encoder, const QJsonObject &vae) {
            const QJsonObject model = bench.loaded({{"diffusion_model", zImage}, {"text_encoder", encoder}, {"vae", vae}});
            return bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        };
        QVERIFY(encode(qwen4b, ae));
        const Result<JobRequest> wide = encode(qwen8b, ae);
        QVERIFY(!wide);
        QCOMPARE(wide.error().code, QStringLiteral("model_mismatch"));
        QCOMPARE(wide.error().input, QStringLiteral("model"));
        QCOMPARE(wide.error().message, QStringLiteral("The text encoder qwen_3_8b.safetensors does not fit z.safetensors: "
                                                      "it is 4096 wide, and the model reads 2560."));
        const Result<JobRequest> channels = encode(qwen4b, flux2vae);
        QVERIFY(!channels);
        QCOMPARE(channels.error().message, QStringLiteral("The VAE flux2-vae.safetensors does not fit z.safetensors: "
                                                          "it takes 32-channel latents, and the model makes 16."));
    }

    // #86: a LoRA whose layers are another width than the model's (a Klein 4B LoRA on Klein 9B).
    void aLoraThatDoesNotFitIsModelMismatch() {
        Bench bench;
        const QJsonObject klein9b = bench.model("fugue/diffusion-model", "diffusion_models/klein9b.safetensors",
                                                safetensors({{"txt_in.weight", QJsonArray{4096, 12288}},
                                                             {"img_in.weight", QJsonArray{4096, 128}},
                                                             {"double_blocks.0.img_attn.proj.weight", QJsonArray{4096, 4096}}}));
        const QJsonObject parts{{"diffusion_model", klein9b},
                                {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/qwen_3_8b.safetensors",
                                                             safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 4096}}}))},
                                {"vae", bench.model("fugue/vae", "vae/flux2-vae.safetensors",
                                                    safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}}))}};
        const auto lora = [&](const QString &file, int width) {
            return bench.model("fugue/lora", "loras/" + file,
                               safetensors({{"diffusion_model.double_blocks.0.img_attn.proj.lora_A.weight", QJsonArray{16, width}},
                                            {"diffusion_model.double_blocks.0.img_attn.proj.lora_B.weight", QJsonArray{width, 16}}}));
        };
        const auto encode = [&](const QJsonObject &with) {
            const Result<Values> applied =
                bench.run(kApplyLora, {{"model", Value(bench.loaded(parts))}, {"lora", Value(with)}});
            return bench.request(kTextEncode, {{"model", applied->value("model")}, {"prompt", Value("a fox")}});
        };
        QVERIFY(encode(lora("klein9b-turbo.safetensors", 4096)));
        const Result<JobRequest> wrong = encode(lora("klein4b-rhc.safetensors", 3072));
        QVERIFY(!wrong);
        QCOMPARE(wrong.error().code, QStringLiteral("model_mismatch"));
        QCOMPARE(wrong.error().message, QStringLiteral("The LoRA klein4b-rhc.safetensors does not fit klein9b.safetensors: "
                                                       "it changes a layer 3072 to 3072 wide that is 4096 to 4096 in the model."));
    }

    // ... and the canvas check says so before a run, on the part that does not fit (8.5).
    void fugueValidateWarnsOfPartsThatDoNotFit() {
        Bench bench;
        const auto file = [&](const QString &type, const QString &path, const QJsonObject &shapes) {
            return bench.model(type, path, safetensors(shapes));
        };
        const QJsonObject parts{
            {"diffusion_model", file("fugue/diffusion-model", "diffusion_models/z.safetensors",
                                     {{"cap_embedder.1.weight", QJsonArray{3840, 2560}}, {"x_embedder.weight", QJsonArray{3840, 64}}})},
            {"text_encoder", file("fugue/text-encoder", "text_encoders/qwen_3_4b.safetensors",
                                  {{"model.embed_tokens.weight", QJsonArray{151936, 2560}}})},
            {"vae", file("fugue/vae", "vae/flux2-vae.safetensors", {{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}})}};
        const QString flow = bench.dir.filePath("mismatch.fugue");
        writeFile(flow, QJsonDocument(QJsonObject{{"fugue", 1},
                                                  {"graph", QJsonObject{{"nodes", QJsonObject{
                                                      {"models", QJsonObject{{"type", kLoadModels}, {"version", "1.0.0"}, {"inputs", parts}}},
                                                      {"show", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"},
                                                                           {"inputs", QJsonObject{{"value", QJsonObject{{"from", "models.model"}}}}}}}}}}}})
                            .toJson(QJsonDocument::Compact));
        const QList<QJsonObject> out = fugue(bench, bench.dir.filePath("helper.log"), {"validate", flow, "--json"});
        QVERIFY(!out.isEmpty());
        const QJsonArray warnings = out.first().value("warnings").toArray();
        QVERIFY2(warnings.size() == 1, QJsonDocument(out.first()).toJson().constData());
        const QJsonObject warning = warnings.at(0).toObject();
        QCOMPARE(warning.value("code").toString(), QStringLiteral("model_mismatch"));
        QCOMPARE(warning.value("node").toString(), QStringLiteral("models"));
        QCOMPARE(warning.value("input").toString(), QStringLiteral("vae"));
    }

    // ... and `fugue validate` says so for a graph that has not run: Empty Latent's size reaches the Sampler through the link (#1121).
    // The model is known to a check once Load Models has run or the Sampler is given it, as for Text Encode's reference checks.
    void fugueValidateRefusesASizeIdeogramCannotDraw() {
        Bench bench;
        const QJsonObject parts{
            {"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/ideogram_4.6.safetensors",
                                            safetensors({{"input_proj.weight", QJsonArray{4608, 128}}, {"llm_cond_proj.weight", QJsonArray{4608, 53248}}}))},
            {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/qwen3vl_8b.safetensors",
                                         safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 4096}},
                                                      {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}},
                                                      {"model.visual.blocks.0.attn.qkv.weight", QJsonArray{3456, 1152}}}))},
            {"vae", bench.model("fugue/vae", "vae/flux2-vae.safetensors", safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}}))}};
        const auto link = [](const QString &from) { return QJsonObject{{"from", from}}; };
        // The model is written into the Sampler as Load Models made it: a check only knows what has run (or is written), and Load
        // Models' result is cached once it has run.
        const QJsonObject model = bench.loaded(parts);
        const auto validated = [&](int width, int height) {
            const QString flow = bench.dir.filePath(QString("ideogram-%1x%2.fugue").arg(width).arg(height));
            writeFile(flow, QJsonDocument(QJsonObject{{"fugue", 1},
                                                      {"graph", QJsonObject{{"nodes", QJsonObject{
                {"models", QJsonObject{{"type", kLoadModels}, {"version", "1.0.0"}, {"inputs", parts}}},
                {"encode", QJsonObject{{"type", kTextEncode}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"model", link("models.model")}, {"prompt", "a fox"}}}}},
                {"size", QJsonObject{{"type", kEmptyLatent}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"width", width}, {"height", height}}}}},
                {"sample", QJsonObject{{"type", kSampler}, {"version", "1.0.0"},
                                       {"inputs", QJsonObject{{"model", model}, {"conditioning", link("encode.conditioning")}, {"latent", link("size.latent")}}}}},
                {"show", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", link("sample.latent")}}}}}}}}}})
                                .toJson(QJsonDocument::Compact));
            const QList<QJsonObject> out = fugue(bench, bench.dir.filePath("helper.log"), {"validate", flow, "--json"});
            return out.isEmpty() ? QJsonArray() : out.first().value("warnings").toArray();
        };
        QVERIFY2(validated(4096, 4096).isEmpty(), QJsonDocument(validated(4096, 4096)).toJson().constData());
        for (const QSize &size : {QSize(8192, 8192), QSize(4096, 512)}) {
            const QJsonArray warnings = validated(size.width(), size.height());
            QVERIFY2(warnings.size() == 1, QJsonDocument(warnings).toJson().constData());
            QCOMPARE(warnings.at(0).toObject().value("node").toString(), QStringLiteral("sample"));
            QCOMPARE(warnings.at(0).toObject().value("input").toString(), QStringLiteral("latent"));
            QVERIFY2(warnings.at(0).toObject().value("message").toString().contains(QString("%1 x %2").arg(size.width()).arg(size.height())),
                     qPrintable(warnings.at(0).toObject().value("message").toString()));
        }
    }

    // #703: a diffusion model the engine does not recognise is a warning on Load Models' diffusion_model (a paired host may run
    // another engine), asked of the helper once and kept; with no helper nothing changes.
    void aModelTheEngineDoesNotRecogniseIsAWarning() {
        Bench bench;
        const QString script = bench.dir.filePath("inspect.sh");
        writeFile(script, "#!/bin/sh\nshift\nfor f in \"$@\"; do printf '{\"path\":\"%s\",\"recognised\":false}\\n' \"$f\"; done\n");
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const Values inputs{{"diffusion_model", Value(bench.model("fugue/diffusion-model", "diffusion_models/odd.safetensors"))},
                            {"text_encoder", Value(bench.model("fugue/text-encoder", "clip/Qwen3-4B.gguf"))},
                            {"vae", Value(bench.model("fugue/vae", "vae/ae.safetensors"))}};
        const auto check = [&] { return bench.kernels.node(kLoadModels)->check(bench.context(kLoadModels, inputs)); };
        QVERIFY(check().isEmpty()); // no local helper (the suite sets none)
        const QByteArray before = qgetenv("FUGUE_HELPER");
        qputenv("FUGUE_HELPER", script.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("FUGUE_HELPER", before); });
        const Errors errors = check();
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().severity, Error::Severity::Warning);
        QCOMPARE(errors.first().input, QStringLiteral("diffusion_model"));
        QVERIFY2(errors.first().message.contains("does not recognise odd.safetensors"), qPrintable(errors.first().message));
    }

    void aCheckpointIsOneFile() {
        Bench bench;
        const QJsonObject checkpoint = bench.model("fugue/model", "checkpoints/sd15.safetensors");
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(checkpoint)}, {"prompt", Value("a fox")}});
        QVERIFY(request);
        QCOMPARE(request->params.value("context").toObject(),
                 (QJsonObject{{"model_path", Bench::modelPath("checkpoints/sd15.safetensors")}}));
    }

    void textEncodeGivesTheHelpersConditioningFile() {
        Bench bench;
        const QString file = bench.workDir() + "/conditioning.bin";
        const Result<Values> out = bench.outputs(
            kTextEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"prompt", Value("a fox")}},
            JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out->value("conditioning").json().toObject(),
                 (QJsonObject{{"data", "fugue/conditioning"}, {"path", file}}));
        const Result<Values> none = bench.outputs(
            kTextEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"prompt", Value("a fox")}}, JobResult{});
        QVERIFY(!none);
        QCOMPARE(none.error().code, QStringLiteral("node_failed"));
    }

    // --- Empty Latent and Sampler ---

    void anEmptyLatentIsASizeInAFile() {
        Bench bench;
        const Result<Values> out = bench.run(kEmptyLatent, {{"width", Value(832)}});
        QVERIFY(out);
        const QJsonObject latent = out->value("latent").json().toObject();
        QCOMPARE(latent.value("data").toString(), QStringLiteral("fugue/latent"));
        QCOMPARE(latent.value("meta").toObject(), (QJsonObject{{"width", 832}, {"height", 1024}, {"empty", true}}));
        QVERIFY(QFileInfo(latent.value("path").toString()).absolutePath() == bench.workDir());
        QVERIFY(!readFile(latent.value("path").toString()).isEmpty()); // so the scheduler can hash it
    }

    void theSamplerStartsFromNoiseOfAnEmptyLatentsSize() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(832)}, {"height", Value(1216)}});
        QVERIFY(empty);
        const QJsonObject conditioning{{"data", "fugue/conditioning"}, {"path", "/runs/r/nodes/encode/conditioning.bin"}};
        const Result<JobRequest> request =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", Value(conditioning)},
                                     {"latent", empty->value("latent")}, {"seed", Value(42)}, {"steps", Value(8)},
                                     {"sampler", Value("euler")}, {"scheduler", Value("simple")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->capability, QStringLiteral("latent.sample"));
        QJsonObject params = request->params;
        QCOMPARE(params.take("context").toObject().value("diffusion_model_path").toString(),
                 Bench::modelPath("diffusion_models/z-image-turbo.gguf"));
        // The options stable-diffusion.cpp names (docs/guides/c_api.md at the pin).
        QCOMPARE(params, (QJsonObject{{"width", 832},
                                      {"height", 1216},
                                      {"seed", 42},
                                      {"sample.steps", 8},
                                      {"sample.guidance.txt_cfg", 1},
                                      {"sample.method", "euler"},
                                      {"sample.scheduler", "simple"}}));
        QCOMPARE(request->inputs, (QJsonObject{{"conditioning", QJsonObject{{"path", conditioning.value("path")}}}}));
    }

    // Linked jobs (#735 step 3): a stage sent before the jobs it reads have ended builds its request from what each kernel predicts they
    // will make (a data handle that names the job's output, with the descriptor in its meta), and the scheduler takes the early job over only
    // when the request from the real files is the same. For the owner's chain (Text Encode, Sampler, VAE Decode) the two are the same but
    // for the file each input names; this holds the kernels to it.
    void aStageBuiltFromPredictedInputsMakesTheRequestOfTheRealOnes() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const auto realFile = [](const QString &output) { return QJsonObject{{"path", "/runs/r/nodes/" + output + ".bin"}, {"format", output}}; };
        const auto predictedFile = [](const QString &output) { return jobOutputFile(QStringLiteral("gx10"), QStringLiteral("7"), output); };
        const auto made = [&](const QString &id, const Values &inputs, const QString &output, const QJsonObject &file) {
            const Result<Values> out = bench.outputs(id, inputs, JobResult{QJsonObject{{output, file}}, {}});
            if (!out)
                qFatal("%s", qPrintable(out.error().message));
            return out.value();
        };
        // Text Encode's outputs, from the real file and from the stand-in of a job still to end.
        const Values encoded{{"model", Value(model)}, {"prompt", Value("a red fox")}};
        const Value conditioningReal = made(kTextEncode, encoded, "conditioning", realFile("conditioning")).value("conditioning");
        const Value conditioningPredicted = made(kTextEncode, encoded, "conditioning", predictedFile("conditioning")).value("conditioning");
        QVERIFY(isJobOutput(conditioningPredicted.json().toObject()) && !isJobOutput(conditioningReal.json().toObject()));
        QCOMPARE(conditioningPredicted.json().toObject().value("meta"), conditioningReal.json().toObject().value("meta"));
        // The Sampler's request, with an Empty Latent, from either: the same but for how the conditioning is named.
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(832)}, {"height", Value(1216)}});
        QVERIFY(empty);
        const auto sampleWith = [&](const Value &conditioning) {
            return bench.remoteRequest(kSampler, {{"model", Value(model)}, {"conditioning", conditioning}, {"latent", empty->value("latent")},
                                                  {"seed", Value(42)}, {"steps", Value(8)}, {"sampler", Value("euler")}, {"scheduler", Value("simple")}});
        };
        const Result<JobRequest> early = sampleWith(conditioningPredicted);
        const Result<JobRequest> real = sampleWith(conditioningReal);
        QVERIFY2(early && real, "the Sampler builds its request from a prediction");
        QCOMPARE(early->capability, real->capability);
        QCOMPARE(early->params, real->params);
        QCOMPARE(early->model, real->model);
        QCOMPARE(early->inputs.value("conditioning").toObject(), (QJsonObject{{"job", "7"}, {"output", "conditioning"}}));
        QCOMPARE(real->inputs.value("conditioning").toObject().keys(), QStringList{"path"});
        QCOMPARE(early->inputs.keys(), real->inputs.keys());
        // Its outputs and the Decode's request: the descriptor of the latent (its size, the model it was made for) is the same either way.
        const Values sampled{{"model", Value(model)}, {"conditioning", conditioningReal}, {"latent", empty->value("latent")}};
        const Value latentReal = made(kSampler, sampled, "latent", realFile("latent")).value("latent");
        const Value latentPredicted = made(kSampler, sampled, "latent", jobOutputFile(QStringLiteral("gx10"), QStringLiteral("8"), "latent")).value("latent");
        QVERIFY(isJobOutput(latentPredicted.json().toObject()));
        QCOMPARE(latentPredicted.json().toObject().value("meta"), latentReal.json().toObject().value("meta"));
        const Result<JobRequest> decodeEarly = bench.remoteRequest(kVaeDecode, {{"latent", latentPredicted}});
        const Result<JobRequest> decodeReal = bench.remoteRequest(kVaeDecode, {{"latent", latentReal}});
        QVERIFY2(decodeEarly && decodeReal, "VAE Decode builds its request from a prediction");
        QCOMPARE(decodeEarly->params, decodeReal->params);
        QCOMPARE(decodeEarly->capability, decodeReal->capability);
        QCOMPARE(decodeEarly->inputs.value("latent").toObject(), (QJsonObject{{"job", "8"}, {"output", "latent"}}));
    }

    void theSamplersFlowShiftIsSentOnlyWhenSet() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> empty = bench.run(kEmptyLatent, {});
        QVERIFY(empty);
        const QJsonObject conditioning{{"data", "fugue/conditioning"}, {"path", "/c.bin"}};
        const Values wired{{"model", Value(model)}, {"conditioning", Value(conditioning)}, {"latent", empty->value("latent")}};
        const Result<JobRequest> unset = bench.request(kSampler, wired);
        QVERIFY(unset);
        QVERIFY(!unset->params.contains("sample.flow_shift")); // empty: the engine's own, the request as before
        Values withShift = wired;
        withShift.insert("flow_shift", Value(2.02));
        const Result<JobRequest> set = bench.request(kSampler, withShift);
        QVERIFY(set);
        QCOMPARE(set->params.value("sample.flow_shift").toDouble(), 2.02);
    }

    void theSamplersDistilledGuidanceIsSentOnlyWhenSet() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> empty = bench.run(kEmptyLatent, {});
        QVERIFY(empty);
        const QJsonObject conditioning{{"data", "fugue/conditioning"}, {"path", "/c.bin"}};
        const Values wired{{"model", Value(model)}, {"conditioning", Value(conditioning)}, {"latent", empty->value("latent")}};
        const Result<JobRequest> unset = bench.request(kSampler, wired);
        QVERIFY(unset);
        QVERIFY(!unset->params.contains("sample.guidance.distilled_guidance")); // empty: the engine's own 3.5
        Values withGuidance = wired;
        withGuidance.insert("distilled_guidance", Value(2.5));
        const Result<JobRequest> set = bench.request(kSampler, withGuidance);
        QVERIFY(set);
        QCOMPARE(set->params.value("sample.guidance.distilled_guidance").toDouble(), 2.5);
        QCOMPARE(set->params.value("sample.guidance.txt_cfg").toDouble(), 1.0); // the CFG is a different setting
    }

    void theSamplersStepCacheIsSentOnlyWhenAModeIsSet() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> empty = bench.run(kEmptyLatent, {});
        QVERIFY(empty);
        const QJsonObject conditioning{{"data", "fugue/conditioning"}, {"path", "/c.bin"}};
        const Values wired{{"model", Value(model)}, {"conditioning", Value(conditioning)}, {"latent", empty->value("latent")}};
        const auto cacheKeys = [](const JobRequest& request) {
            QStringList keys;
            for (const QString& key : request.params.keys())
                if (key.startsWith("cache."))
                    keys.append(key);
            keys.sort();
            return keys;
        };
        const Result<JobRequest> unset = bench.request(kSampler, wired);
        QVERIFY(unset);
        QVERIFY(cacheKeys(unset.value()).isEmpty()); // the request, and so its cache key, as before
        // Sub-options with no mode (a workflow that switched the cache off keeps their values): nothing is sent.
        Values noMode = wired;
        noMode.insert("cache_warmup", Value(3));
        noMode.insert("cache_skip_interval", Value(2));
        noMode.insert("cache_threshold", Value(0.2));
        const Result<JobRequest> off = bench.request(kSampler, noMode);
        QVERIFY(off);
        QVERIFY(cacheKeys(off.value()).isEmpty());
        // A mode alone: the engine's own warmup, interval and threshold.
        Values modeOnly = wired;
        modeOnly.insert("cache_mode", Value("taylorseer"));
        const Result<JobRequest> bare = bench.request(kSampler, modeOnly);
        QVERIFY(bare);
        QCOMPARE(cacheKeys(bare.value()), QStringList{"cache.mode"});
        QCOMPARE(bare->params.value("cache.mode").toString(), QString("taylorseer"));
        // taylorseer reads the warmup and the interval, not the threshold.
        const auto withMode = [&](const char* mode) {
            Values values = noMode;
            values.insert("cache_mode", Value(mode));
            return bench.request(kSampler, values);
        };
        const Result<JobRequest> taylor = withMode("taylorseer");
        QVERIFY(taylor);
        QCOMPARE(cacheKeys(taylor.value()), (QStringList{"cache.max_warmup_steps", "cache.mode", "cache.taylorseer_skip_interval"}));
        QCOMPARE(taylor->params.value("cache.max_warmup_steps").toInt(), 3);
        QCOMPARE(taylor->params.value("cache.taylorseer_skip_interval").toInt(), 2);
        // dbcache reads the warmup and the threshold, not the interval.
        const Result<JobRequest> db = withMode("dbcache");
        QVERIFY(db);
        QCOMPARE(cacheKeys(db.value()), (QStringList{"cache.max_warmup_steps", "cache.mode", "cache.residual_diff_threshold"}));
        QCOMPARE(db->params.value("cache.residual_diff_threshold").toDouble(), 0.2);
        // cache_dit reads all three.
        const Result<JobRequest> dit = withMode("cache_dit");
        QVERIFY(dit);
        QCOMPARE(dit->params.value("cache.mode").toString(), QString("cache_dit"));
        QCOMPARE(cacheKeys(dit.value()).size(), 4);
    }

    void textEncodesClipSkipIsSentOnlyWhenSet() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Values wired{{"model", Value(model)}, {"prompt", Value("a fox")}};
        const Result<JobRequest> unset = bench.request(kTextEncode, wired);
        QVERIFY(unset);
        QVERIFY(!unset->params.contains("clip_skip")); // empty: the model's own, the request as before
        Values withSkip = wired;
        withSkip.insert("clip_skip", Value(2));
        const Result<JobRequest> set = bench.request(kTextEncode, withSkip);
        QVERIFY(set);
        QCOMPARE(set->params.value("clip_skip").toInt(), 2);
    }

    void theSamplerRedrawsFromAGivenLatentAsFarAsDenoiseSays() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/runs/r/nodes/encode/latent.bin"},
                                 {"meta", QJsonObject{{"width", 640}, {"height", 480}, {"model", model}}}};
        const Result<JobRequest> request =
            bench.request(kSampler, {{"model", Value(model)},
                                     {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                                     {"latent", Value(latent)}, {"denoise", Value(0.6)}});
        QVERIFY(request);
        QCOMPARE(request->inputs.value("init_latent").toObject(), (QJsonObject{{"path", "/runs/r/nodes/encode/latent.bin"}}));
        QCOMPARE(request->params.value("strength").toDouble(), 0.6);
        QCOMPARE(request->params.value("width").toInt(), 640);
        QCOMPARE(request->params.value("height").toInt(), 480);
        QVERIFY(!request->params.contains("sample.method")); // unset: the model's own
    }

    // ComfyUI's schedule cut (#359): int(steps / denoise) steps, the last `steps` of them run.
    void theScheduleCutIsAsLongAsComfyUIsAndKeepsTheStepsAsked() {
        const auto cut = fugue::denoiseCut(6, 0.6);
        QVERIFY(cut);
        QCOMPARE(cut->steps, 10); // a float would give 9
        QCOMPARE(cut->strength, 5.5 / 10);
        // N equal to steps: the whole schedule, not an error.
        QCOMPARE(fugue::denoiseCut(6, 0.95)->steps, 6);
        // The engine keeps min(floor(N * strength) + 1, N) steps: always `steps`, even through float.
        for (int steps : {1, 4, 6, 8, 20, 50})
            for (double denoise : {0.05, 0.3, 0.5, 0.6, 0.75, 0.9, 0.99}) {
                const auto c = fugue::denoiseCut(steps, denoise);
                QVERIFY(c);
                const float strength = float(c->strength);
                QCOMPARE(std::min(int(std::floor(c->steps * strength)) + 1, c->steps), steps);
            }
        QVERIFY(!fugue::denoiseCut(6, 1.0)); // nothing to cut at a full redraw
        QVERIFY(!fugue::denoiseCut(6, 0.0));
    }

    void theSamplersScheduleCutIsSentOnlyWhenAsked() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/runs/r/nodes/encode/latent.bin"},
                                 {"meta", QJsonObject{{"width", 640}, {"height", 480}, {"model", model}}}};
        const Values wired{{"model", Value(model)},
                           {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                           {"latent", Value(latent)}, {"steps", Value(6)}, {"denoise", Value(0.6)}};
        const Result<JobRequest> unset = bench.request(kSampler, wired);
        QVERIFY(unset);
        QCOMPARE(unset->params.value("sample.steps").toInt(), 6); // as before
        QCOMPARE(unset->params.value("strength").toDouble(), 0.6);
        QVERIFY(!unset->params.contains("sample.args"));
        Values noiseLevel = wired;
        noiseLevel.insert("denoise_mode", Value(QStringLiteral("noise_level")));
        QCOMPARE(bench.request(kSampler, noiseLevel)->params, unset->params);

        Values cut = wired;
        cut.insert("denoise_mode", Value(QStringLiteral("schedule_cut")));
        const Result<JobRequest> request = bench.request(kSampler, cut);
        QVERIFY(request);
        QCOMPARE(request->params.value("sample.steps").toInt(), 10);
        QCOMPARE(request->params.value("strength").toDouble(), 0.55);
        QCOMPARE(request->params.value("sample.args").toString(), QStringLiteral("strength_as_noise_level=false"));
        QCOMPARE(request->inputs.value("init_latent").toObject(), unset->inputs.value("init_latent").toObject());

        // An Empty Latent starts from noise and keeps its steps.
        const Result<Values> empty = bench.run(kEmptyLatent, {});
        QVERIFY(empty);
        cut.insert("latent", empty->value("latent"));
        const Result<JobRequest> fromNoise = bench.request(kSampler, cut);
        QVERIFY(fromNoise);
        QCOMPARE(fromNoise->params.value("sample.steps").toInt(), 6);
        QVERIFY(!fromNoise->params.contains("sample.args"));
        QVERIFY(!fromNoise->params.contains("strength"));
    }

    void aScheduleCutAtDenoiseZeroOrOnAVideoIsRefused() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/l.bin"},
                                 {"meta", QJsonObject{{"width", 64}, {"height", 64}, {"model", model}}}};
        Values wired{{"model", Value(model)},
                     {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                     {"latent", Value(latent)}, {"denoise_mode", Value(QStringLiteral("schedule_cut"))}, {"denoise", Value(0.0)}};
        const Result<JobRequest> zero = bench.request(kSampler, wired);
        QVERIFY(!zero);
        QCOMPARE(zero.error().input, QStringLiteral("denoise"));
        const QJsonObject clip{{"data", "fugue/latent"},
                               {"path", "/v.bin"},
                               {"meta", QJsonObject{{"width", 320}, {"height", 192}, {"frames", 33}, {"fps", 16}, {"model", model}}}};
        wired.insert("latent", Value(clip));
        wired.insert("denoise", Value(0.5));
        const Result<JobRequest> video = bench.request(kSampler, wired);
        QVERIFY(!video);
        QCOMPARE(video.error().input, QStringLiteral("denoise_mode"));
    }

    void aSampledLatentKnowsItsSizeAndModel() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> empty = bench.run(kEmptyLatent, {});
        QVERIFY(empty);
        const QString file = bench.workDir() + "/latent.bin";
        const Result<Values> out =
            bench.outputs(kSampler, {{"model", Value(model)}, {"latent", empty->value("latent")}},
                          JobResult{QJsonObject{{"latent", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out->value("latent").json().toObject(),
                 (QJsonObject{{"data", "fugue/latent"},
                              {"path", file},
                              {"meta", QJsonObject{{"width", 1024}, {"height", 1024}, {"model", model}}}}));
    }


    // --- video (#105): the same stages, a video latent between them ---

    void anEmptyVideoLatentIsASizeALengthAndARate() {
        Bench bench;
        const Result<Values> out = bench.run(kEmptyVideoLatent, {{"frames", Value(81)}});
        QVERIFY(out);
        const QJsonObject latent = out->value("latent").json().toObject();
        QCOMPARE(latent.value("data").toString(), QStringLiteral("fugue/latent"));
        QCOMPARE(latent.value("meta").toObject(),
                 (QJsonObject{{"width", 832}, {"height", 480}, {"frames", 81}, {"fps", 16}, {"empty", true}}));
        QVERIFY(!readFile(latent.value("path").toString()).isEmpty());
        QCOMPARE(QJsonDocument::fromJson(readFile(latent.value("path").toString())).object(),
                 (QJsonObject{{"width", 832}, {"height", 480}, {"frames", 81}, {"fps", 16}})); // so a length has its own hash
    }

    void loadModelsMakesWansTwoDiffusionModelsAndItsUmt5OneModel() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const QJsonObject derived = model.value("derived").toObject();
        QCOMPARE(derived.value("high_noise").toObject().value("name").toString(), QStringLiteral("Wan2.2-T2V-A14B-HighNoise-Q4_K_S.gguf"));
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox runs")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject context = request->params.value("context").toObject();
        QCOMPARE(context.value("diffusion_model_path").toString(), Bench::modelPath("unet/Wan2.2-T2V-A14B-LowNoise-Q4_K_S.gguf"));
        QCOMPARE(context.value("high_noise_diffusion_model_path").toString(), Bench::modelPath("unet/Wan2.2-T2V-A14B-HighNoise-Q4_K_S.gguf"));
        QCOMPARE(context.value("t5xxl_path").toString(), Bench::modelPath("text_encoders/umt5_xxl_fp8_e4m3fn_scaled.safetensors"));
        QVERIFY(!context.contains("llm_path")); // a T5 is not an LLM
        QCOMPARE(context.value("vae_path").toString(), Bench::modelPath("vae/wan_2.1_vae.safetensors"));
    }

    // FLUX.1 Fill (#241): T5 as t5xxl_path and CLIP-L as clip_l_path.
    QJsonObject flux1(Bench &bench, const QString &clip) {
        const QByteArray t5 = safetensors({{"encoder.embed_tokens.weight", QJsonArray{32128, 4096}},
                                           {"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}});
        const QByteArray flux = safetensors({{"txt_in.weight", QJsonArray{3072, 4096}},
                                             {"vector_in.in_layer.weight", QJsonArray{3072, 768}},
                                             {"img_in.weight", QJsonArray{3072, 384}}});
        QJsonObject parts{{"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/flux1-fill.safetensors", flux)},
                          {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/t5xxl.safetensors", t5)},
                          {"vae", bench.model("fugue/vae", "vae/ae.safetensors",
                                              safetensors({{"decoder.conv_in.weight", QJsonArray{512, 16, 3, 3}}}))}};
        if (!clip.isEmpty())
            parts.insert("clip_l", bench.model("fugue/text-encoder", "text_encoders/" + clip + ".safetensors",
                                               safetensors({{"text_model.embeddings.token_embedding.weight",
                                                             QJsonArray{49408, clip == "clip_g" ? 1280 : 768}}})));
        return bench.loaded(parts);
    }

    void loadModelsTakesFlux1sT5AndClipL() {
        Bench bench;
        const QJsonObject model = flux1(bench, "clip_l");
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject context = request->params.value("context").toObject();
        QCOMPARE(context.value("t5xxl_path").toString(), Bench::modelPath("text_encoders/t5xxl.safetensors"));
        QCOMPARE(context.value("clip_l_path").toString(), Bench::modelPath("text_encoders/clip_l.safetensors"));
        QVERIFY(!context.contains("llm_path"));
    }

    void flux1WithoutClipLOrWithAWideOneIsModelMismatchOnTheClipInput() {
        Bench bench;
        const Result<JobRequest> none = bench.request(kTextEncode, {{"model", Value(flux1(bench, {}))}, {"prompt", Value("a fox")}});
        QVERIFY(!none);
        QCOMPARE(none.error().code, QStringLiteral("model_mismatch"));
        QCOMPARE(none.error().input, QStringLiteral("model"));
        QVERIFY(none.error().message.contains("CLIP-L"));
        const Result<JobRequest> wide = bench.request(kTextEncode, {{"model", Value(flux1(bench, "clip_g"))}, {"prompt", Value("a fox")}});
        QVERIFY(!wide);
        QVERIFY(wide.error().message.contains("1280 wide"));
    }

    // #241: SDXL inpainting is the inpaint UNet (unet folder) used with the checkpoint it was made from, which gives the text
    // encoders and the VAE (a separate SDXL VAE beside the inpaint UNet decodes white): the engine's model_path with diffusion_model_path.
    void loadModelsTakesADiffusionModelWithACheckpointAndNeedsNoEncoderOrVae() {
        Bench bench;
        const QJsonObject unet = bench.model("fugue/diffusion-model", "unet/sdxl_inpaint.safetensors");
        const QJsonObject checkpoint = bench.model("fugue/model", "checkpoints/sdxl_base.safetensors");
        const QJsonObject model = bench.loaded({{"diffusion_model", unet}, {"checkpoint", checkpoint}});
        const QJsonObject derived = model.value("derived").toObject();
        QVERIFY(!derived.contains("text_encoder"));
        QVERIFY(!derived.contains("vae"));
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject context = request->params.value("context").toObject();
        QCOMPARE(context.value("model_path").toString(), Bench::modelPath("checkpoints/sdxl_base.safetensors"));
        QCOMPARE(context.value("diffusion_model_path").toString(), Bench::modelPath("unet/sdxl_inpaint.safetensors"));
        QVERIFY(!context.contains("llm_path"));
        QVERIFY(!context.contains("vae_path"));
        // The node's own check has nothing to say of it.
        QVERIFY(bench.kernels.node(kLoadModels)->check(bench.context(kLoadModels, {{"diffusion_model", Value(unet)}, {"checkpoint", Value(checkpoint)}})).isEmpty());
    }

    void withoutACheckpointLoadModelsStillNeedsTheTextEncoderAndTheVae() {
        Bench bench;
        const QJsonObject parts = bench.zImage();
        for (const QString &part : {QStringLiteral("text_encoder"), QStringLiteral("vae")}) {
            QJsonObject less = parts;
            less.remove(part);
            Values inputs;
            for (auto it = less.begin(); it != less.end(); ++it)
                inputs.insert(it.key(), Value(it.value()));
            const Result<Values> out = bench.run(kLoadModels, inputs);
            QVERIFY(!out);
            QCOMPARE(out.error().code, QStringLiteral("input_missing"));
            QCOMPARE(out.error().input, part);
            const Errors checked = bench.kernels.node(kLoadModels)->check(bench.context(kLoadModels, inputs));
            QCOMPARE(checked.size(), 1);
            QCOMPARE(checked.first().input, part);

            // A part linked to a node that has not run is absent from the inputs, and the check does not call it missing.
            NodeContext linked = bench.context(kLoadModels, inputs);
            linked.linkedInputs.insert(part);
            QVERIFY(bench.kernels.node(kLoadModels)->check(linked).isEmpty());
        }
    }

    // #704: SD3's split files (diffusion model, CLIP-L, CLIP-G, T5) and Wan 2.1 image-to-video's CLIP vision model.
    QJsonObject sd3(Bench &bench, const QStringList &without = {}) {
        QJsonObject parts{
            {"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/sd3.5_large.safetensors",
                                            safetensors({{"context_embedder.weight", QJsonArray{2432, 4096}},
                                                         {"x_embedder.proj.weight", QJsonArray{2432, 16, 2, 2}},
                                                         {"y_embedder.mlp.0.weight", QJsonArray{2432, 2048}},
                                                         {"joint_blocks.0.x_block.attn.qkv.weight", QJsonArray{7296, 2432}}}))},
            {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/t5xxl.safetensors",
                                         safetensors({{"encoder.embed_tokens.weight", QJsonArray{32128, 4096}},
                                                      {"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}}))},
            {"clip_l", bench.model("fugue/text-encoder", "text_encoders/clip_l.safetensors",
                                   safetensors({{"text_model.embeddings.token_embedding.weight", QJsonArray{49408, 768}}}))},
            {"clip_g", bench.model("fugue/text-encoder", "text_encoders/clip_g.safetensors",
                                   safetensors({{"text_model.embeddings.token_embedding.weight", QJsonArray{49408, 1280}}}))},
            {"vae", bench.model("fugue/vae", "vae/ae.safetensors", safetensors({{"decoder.conv_in.weight", QJsonArray{512, 16, 3, 3}}}))}};
        for (const QString &part : without)
            parts.remove(part);
        return bench.loaded(parts);
    }

    void loadModelsPassesSd3sThreeEncoders() {
        Bench bench;
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(sd3(bench))}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject context = request->params.value("context").toObject();
        QCOMPARE(context.value("t5xxl_path").toString(), Bench::modelPath("text_encoders/t5xxl.safetensors"));
        QCOMPARE(context.value("clip_l_path").toString(), Bench::modelPath("text_encoders/clip_l.safetensors"));
        QCOMPARE(context.value("clip_g_path").toString(), Bench::modelPath("text_encoders/clip_g.safetensors"));
        QVERIFY(!context.contains("llm_path"));
        QVERIFY(!context.contains("clip_vision_path"));
    }

    void sd3WithoutClipGOrWithTheWrongOneIsModelMismatchOnTheClipGInput() {
        Bench bench;
        const Result<JobRequest> none = bench.request(kTextEncode, {{"model", Value(sd3(bench, {"clip_g"}))}, {"prompt", Value("a fox")}});
        QVERIFY(!none);
        QCOMPARE(none.error().code, QStringLiteral("model_mismatch"));
        QVERIFY2(none.error().message.contains("CLIP-G"), qPrintable(none.error().message));
        // CLIP-L in the CLIP-G input.
        QJsonObject model = sd3(bench);
        QJsonObject derived = model.value("derived").toObject();
        derived.insert("clip_g", derived.value("clip_l"));
        model.insert("derived", derived);
        const Result<JobRequest> wrong = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY(!wrong);
        QVERIFY2(wrong.error().message.contains("768 wide"), qPrintable(wrong.error().message));
    }

    void loadModelsPassesWan21sClipVisionAndAsksForItWhenTheModelReadsOne() {
        Bench bench;
        const QByteArray wan = safetensors({{"patch_embedding.weight", QJsonArray{5120, 36, 1, 2, 2}},
                                            {"text_embedding.0.weight", QJsonArray{5120, 4096}},
                                            {"img_emb.proj.1.weight", QJsonArray{1280, 1280}}});
        QJsonObject parts{{"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/wan2.1_i2v_480p.safetensors", wan)},
                          {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/umt5.safetensors",
                                                       safetensors({{"shared.weight", QJsonArray{256384, 4096}},
                                                                    {"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}}))},
                          {"vae", bench.model("fugue/vae", "vae/wan_2.1_vae.safetensors",
                                              safetensors({{"decoder.conv1.weight", QJsonArray{384, 16, 3, 3, 3}}}))}};
        const Result<JobRequest> none = bench.request(kTextEncode, {{"model", Value(bench.loaded(parts))}, {"prompt", Value("a fox")}});
        QVERIFY(!none);
        QCOMPARE(none.error().code, QStringLiteral("model_mismatch"));
        QVERIFY2(none.error().message.contains("CLIP vision"), qPrintable(none.error().message));
        parts.insert("clip_vision", bench.model("fugue/clip-vision", "clip_vision/clip_vision_h.safetensors",
                                                safetensors({{"vision_model.embeddings.class_embedding", QJsonArray{1280}}})));
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(bench.loaded(parts))}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject context = request->params.value("context").toObject();
        QCOMPARE(context.value("clip_vision_path").toString(), Bench::modelPath("clip_vision/clip_vision_h.safetensors"));
        QCOMPARE(context.value("t5xxl_path").toString(), Bench::modelPath("text_encoders/umt5.safetensors"));
    }

    void aT5ForAnLlmModelSaysWhatTheModelReads() {
        Bench bench;
        const QJsonObject parts{
            {"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/z.safetensors",
                                            safetensors({{"cap_embedder.1.weight", QJsonArray{3840, 2560}},
                                                         {"x_embedder.weight", QJsonArray{3840, 64}}}))},
            {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/t5.safetensors",
                                         safetensors({{"encoder.embed_tokens.weight", QJsonArray{32128, 4096}},
                                                      {"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}}))},
            {"vae", bench.model("fugue/vae", "vae/flux2-vae.safetensors", safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}}))}};
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(parts))}, {"prompt", Value("a fox")}});
        QVERIFY(!request);
        QVERIFY2(request.error().message.contains("the model reads a language model"), qPrintable(request.error().message));
    }

    // MOSS Image (#542): the diffusion model reads Qwen3.5 (text_embedder.proj is 4096 wide, as Qwen3 8B is), and
    // the engine needs the official Qwen3.5 tokenizer.json as the context option `tokenizer`.
    QJsonObject moss(Bench &bench, const QString &encoderArch) {
        const QByteArray dit = safetensors({{"video_embedder.weight", QJsonArray{3072, 128}},
                                            {"shared_block_modulation.weight", QJsonArray{18432, 3072}},
                                            {"text_embedder.proj.weight", QJsonArray{3072, 4096}}});
        const QByteArray encoder = safetensors({{"model.language_model.embed_tokens.weight", QJsonArray{248320, 4096}},
                                                {encoderArch == "qwen3.5" ? "model.language_model.layers.0.linear_attn.A_log"
                                                                          : "model.layers.0.self_attn.q_norm.weight",
                                                 QJsonArray{32}}});
        return QJsonObject{{"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/moss.safetensors", dit)},
                           {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/enc.safetensors", encoder)},
                           {"vae", bench.model("fugue/vae", "vae/flux2-vae.safetensors", safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}}))}};
    }

    void mossWithAQwen3EncoderIsRefusedBeforeTheHelper() {
        Bench bench;
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(moss(bench, "qwen3")))}, {"prompt", Value("a fox")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_mismatch"));
        QVERIFY2(request.error().message.contains("Qwen3 encoder, and the model reads Qwen3.5"), qPrintable(request.error().message));
    }

    void mossWithoutATokenizerSaysWhereToGetIt() {
        Bench bench;
        QFile::remove(Bench::modelPath("tokenizers/qwen3.5_tokenizer.json")); // the data folder outlives a test run
        QFile::remove(dataDir() + "/catalog/test.json");
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(moss(bench, "qwen3.5")))}, {"prompt", Value("a fox")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_missing"));
        QVERIFY2(request.error().message.contains("qwen3.5_tokenizer.json"), qPrintable(request.error().message));
        QVERIFY2(request.error().message.contains("The MOSS Image model from Load Models"), qPrintable(request.error().message));
        QVERIFY2(request.error().hint.contains("Get ready"), qPrintable(request.error().hint));
    }

    void mossFindsTheCatalogsTokenizerByItsHashWhenNoneIsPicked() {
        Bench bench;
        const QByteArray bytes = "{\"version\": \"1.0\"}";
        const QScopeGuard cleanup([] {
            QFile::remove(Bench::modelPath("tokenizers/qwen3.5_tokenizer.json"));
            QFile::remove(dataDir() + "/catalog/test.json");
        });
        bench.model("fugue/tokenizer", "tokenizers/qwen3.5_tokenizer.json", bytes);
        // A person's catalog entry of the same id replaces Fugue's: here, the file this test put in the folder.
        QDir().mkpath(dataDir() + "/catalog");
        writeFile(dataDir() + "/catalog/test.json",
                  QJsonDocument(QJsonObject{{"catalog", 1},
                                            {"models", QJsonArray{QJsonObject{{"id", "qwen3.5-tokenizer"},
                                                                              {"resource", "fugue/tokenizer"},
                                                                              {"title", "Qwen3.5 tokenizer"},
                                                                              {"file", "qwen3.5_tokenizer.json"},
                                                                              {"url", "https://example.com/tokenizer.json"},
                                                                              {"size", bytes.size()},
                                                                              {"sha256", QString(sha256(bytes)).remove("sha256:")}}}}})
                      .toJson());
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(moss(bench, "qwen3.5")))}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("context").toObject().value("tokenizer").toString(),
                 Bench::modelPath("tokenizers/qwen3.5_tokenizer.json"));
    }

    // Ming-Image: a Lumina2 transformer with no pad tokens reads the Ling-mini encoder (a language model with a connector, 2560 wide
    // at its proj_out) through the Ling tokenizer.json, which no model file holds.
    QJsonObject ming(Bench &bench, bool lingEncoder, int pictureChannels = 4) {
        const QByteArray dit = safetensors({{"cap_embedder.0.weight", QJsonArray{2560}},
                                            {"cap_embedder.1.weight", QJsonArray{3840, 2560}},
                                            {"noise_refiner.0.attention_norm1.weight", QJsonArray{3840}},
                                            {"x_embedder.weight", QJsonArray{3840, 64}}});
        const QByteArray ling = safetensors({{"thinker.embed_tokens.weight", QJsonArray{157184, 2048}},
                                             {"thinker.layers.0.attention.dense.weight", QJsonArray{2048, 2048}},
                                             {"connector.layers.0.self_attn.q_proj.weight", QJsonArray{1536, 1536}},
                                             {"proj_out.weight", QJsonArray{2560, 1536}}});
        const QByteArray qwen3 = safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 2560}},
                                              {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}}});
        return QJsonObject{{"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/ming.safetensors", dit)},
                           {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/enc.safetensors", lingEncoder ? ling : qwen3)},
                           {"vae", bench.model("fugue/vae", "vae/ming-vae.safetensors",
                                               safetensors({{"decoder.conv1.weight", QJsonArray{384, 16, 3, 3, 3}},
                                                            {"decoder.head.2.weight", QJsonArray{pictureChannels, 96, 3, 3, 3}}}))}};
    }

    // Wan's and Qwen-Image's VAE are 3D and 16 channels wide too, but make no alpha channel, which Ming-Image's pictures keep: the error
    // names Ming-Image's own VAE and where it is, not "a video VAE (Qwen-Image's or Wan's)".
    void mingWithAnRgbVaeNamesTheMingVae() {
        Bench bench;
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(ming(bench, true, 3)))}, {"prompt", Value("a poster")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_mismatch"));
        for (const char *word : {"Ming-Image's VAE", "ming_image_vae_bf16.safetensors", "Comfy-Org/Ming-Image"})
            QVERIFY2(request.error().message.contains(word), qPrintable(request.error().message));
        QVERIFY2(!request.error().message.contains("Qwen-Image's or Wan's"), qPrintable(request.error().message));
    }

    void mingWithAQwen3EncoderIsRefusedBeforeTheHelper() {
        Bench bench;
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(ming(bench, false)))}, {"prompt", Value("a poster")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_mismatch"));
        QVERIFY2(request.error().message.contains("the model reads"), qPrintable(request.error().message));
    }

    void mingWithoutATokenizerSaysWhereToGetIt() {
        Bench bench;
        QFile::remove(Bench::modelPath("tokenizers/ming_image_ling_tokenizer.json"));
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(ming(bench, true)))}, {"prompt", Value("a poster")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_missing"));
        QVERIFY2(request.error().message.contains("ming_image_ling_tokenizer.json"), qPrintable(request.error().message));
        QVERIFY2(request.error().message.contains("The Ming-Image model from Load Models"), qPrintable(request.error().message));
        QVERIFY2(request.error().hint.contains("Get ready"), qPrintable(request.error().hint));
    }

    void loadModelsNamesMingImageWhenItsTokenizerIsMissing() {
        Bench bench;
        QFile::remove(Bench::modelPath("tokenizers/ming_image_ling_tokenizer.json"));
        QFile::remove(dataDir() + "/catalog/test.json");
        const QJsonObject parts = ming(bench, true);
        Values inputs;
        for (auto it = parts.begin(); it != parts.end(); ++it)
            inputs.insert(it.key(), Value(it.value()));
        const Errors absent = bench.kernels.node(kLoadModels)->check(bench.context(kLoadModels, inputs));
        QCOMPARE(absent.size(), 1);
        QCOMPARE(absent.first().input, QStringLiteral("diffusion_model"));
        QVERIFY2(absent.first().message.contains("The Ming-Image diffusion model") && absent.first().message.contains("ming_image_ling_tokenizer.json"),
                 qPrintable(absent.first().message));
    }

    // Ming-Image's references: its Ling file must hold the vision tower, and Reference size does nothing, which is said.
    void mingReferencesNeedTheVisionTower() {
        Bench bench;
        QJsonObject parts = ming(bench, true);
        const auto checked = [&](const Value &model, const QString &size) {
            NodeContext context = bench.context("fugue/text-encode", {{"model", model}, {"prompt", Value("make it night")}, {"reference_size", Value(size)}});
            context.linkedInputs.insert("references");
            return bench.kernels.provider("fugue/text-encode")->check(context);
        };
        const Errors blind = checked(Value(bench.loaded(parts)), "auto");
        QCOMPARE(blind.size(), 1);
        QCOMPARE(blind.first().severity, Error::Severity::Error);
        QCOMPARE(blind.first().input, QString("references"));
        QVERIFY2(blind.first().message.contains("vision tower"), qPrintable(blind.first().message));
        parts.insert("text_encoder", bench.model("fugue/text-encoder", "text_encoders/enc-vision.safetensors",
                                                 safetensors({{"thinker.layers.0.attention.dense.weight", QJsonArray{2048, 2048}},
                                                              {"connector.layers.0.self_attn.q_proj.weight", QJsonArray{1536, 1536}},
                                                              {"proj_out.weight", QJsonArray{2560, 1536}},
                                                              {"vision.patch_embed.proj.weight", QJsonArray{1176, 1280}},
                                                              {"linear_proj.0.weight", QJsonArray{2048, 8192}}})));
        QCOMPARE(checked(Value(bench.loaded(parts)), "auto").size(), 0);
        const Errors exact = checked(Value(bench.loaded(parts)), "exact");
        QCOMPARE(exact.size(), 1);
        QCOMPARE(exact.first().severity, Error::Severity::Warning);
        QCOMPARE(exact.first().input, QString("reference_size"));
    }

    // Ideogram 4.6 takes sides of 256 to 8192, at most 4096 x 4096 in all and at most 6:1 (ModelShape::sizeLimits, from the file's
    // header): the Sampler says so on `latent` before a run, from the size of the latent linked to it (#1121).
    void theSamplerRefusesASizeTheModelCannotDraw() {
        Bench bench;
        QJsonObject parts = bench.zImage();
        parts.insert("diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/ideogram_4.6_int8_convrot.safetensors",
                                                    safetensors({{"diffusion_model.input_proj.weight", QJsonArray{4608, 128}},
                                                                 {"diffusion_model.llm_cond_proj.weight", QJsonArray{4608, 53248}}})));
        parts.insert("text_encoder", bench.model("fugue/text-encoder", "text_encoders/qwen3vl_8b_int8_convrot.safetensors",
                                                 safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 4096}},
                                                              {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}},
                                                              {"model.visual.blocks.0.attn.qkv.weight", QJsonArray{3456, 1152}}})));
        parts.insert("vae", bench.model("fugue/vae", "vae/flux2-vae.safetensors",
                                        safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}})));
        const Value ideogram(bench.loaded(parts));
        const auto checked = [&](const Value &model, int width, int height) {
            NodeContext context = bench.context("fugue/sampler", {{"model", model}});
            context.inputSizes.insert("latent", QSize(width, height));
            context.linkedInputs.insert("latent");
            return bench.kernels.provider("fugue/sampler")->check(context);
        };
        for (const QSize &fits : {QSize(4096, 4096), QSize(8192, 2048), QSize(1024, 1536), QSize(3072, 512)})
            QVERIFY2(checked(ideogram, fits.width(), fits.height()).isEmpty(), qPrintable(QString("%1 x %2").arg(fits.width()).arg(fits.height())));
        for (const QSize &refused : {QSize(8192, 8192), QSize(4096, 512), QSize(128, 1024), QSize(9000, 100)}) {
            const Errors found = checked(ideogram, refused.width(), refused.height());
            QVERIFY2(found.size() == 1, qPrintable(QString("%1 x %2").arg(refused.width()).arg(refused.height())));
            QCOMPARE(found.first().severity, Error::Severity::Error);
            QCOMPARE(found.first().input, QString("latent"));
            QVERIFY2(found.first().message.contains(QString("%1 x %2").arg(refused.width()).arg(refused.height())), qPrintable(found.first().message));
        }
        QVERIFY2(checked(ideogram, 8192, 8192).first().message.contains("16 megapixels"), "names the limit it breaks");
        QVERIFY2(checked(ideogram, 4096, 512).first().message.contains("6:1"), "names the limit it breaks");
        // Another family's model tells no limits, and a size not known (a latent from a node that has not run) is not guessed.
        QVERIFY(checked(Value(bench.loaded(bench.zImage())), 8192, 8192).isEmpty());
        NodeContext unknown = bench.context("fugue/sampler", {{"model", ideogram}});
        unknown.linkedInputs.insert("latent");
        QVERIFY(bench.kernels.provider("fugue/sampler")->check(unknown).isEmpty());
    }

    // A document saved with Load Models 1.4.0 (before 1.5.0, which only marks the version Ming-Image templates need) opens and compiles as it was.
    void aWorkflowSavedWithLoadModels140StillCompiles() {
        Bench bench;
        const QJsonObject parts = bench.zImage();
        const QJsonObject document{{"fugue", 1},
                                   {"graph", QJsonObject{{"nodes", QJsonObject{{"l", QJsonObject{{"type", "fugue/load-models"}, {"version", "1.4.0"}, {"inputs", parts}}}}}}}};
        const Result<Document> loaded = Document::fromJson(document);
        QVERIFY(loaded);
        QVERIFY2(compileForRun(*loaded, bench.registry, {}, {}).ok(), "a 1.4.0 Load Models node no longer compiles");
        QVERIFY(bench.type(kLoadModels).version.minor >= 5);
    }

    // A file of the tokenizer's name that is not the official one (damaged, cut short) is said to be that, with the way to fix it, not
    // "not in your tokenizers folder".
    void aTokenizerFileWithTheRightNameAndTheWrongHashIsNotCalledMissing() {
        Bench bench;
        const QScopeGuard cleanup([] { QFile::remove(Bench::modelPath("tokenizers/ming_image_ling_tokenizer.json")); });
        bench.model("fugue/tokenizer", "tokenizers/ming_image_ling_tokenizer.json", "{\"cut short");
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(ming(bench, true)))}, {"prompt", Value("a poster")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("model_missing"));
        QVERIFY2(request.error().message.contains("Ming-Image model"), qPrintable(request.error().message));
        QVERIFY2(request.error().message.contains("ming_image_ling_tokenizer.json") && request.error().message.contains("hash differs"),
                 qPrintable(request.error().message));
        QVERIFY2(!request.error().message.contains("is not in your tokenizers folder"), qPrintable(request.error().message));
        QVERIFY2(request.error().hint.contains("Delete") && request.error().hint.contains("Get ready"), qPrintable(request.error().hint));
    }

    void mingIsGivenTheLingTokenizerFromTheCatalogByItsHash() {
        Bench bench;
        const QScopeGuard cleanup([] { QFile::remove(Bench::modelPath("tokenizers/ming_image_ling_tokenizer.json")); });
        // The catalog's own entry names the file and its sha256; a file of other bytes is not it, so the hash the catalog holds is the test.
        const ModelCatalog catalog = ModelCatalog::load();
        const CatalogModel *entry = catalog.find("ming-ling-tokenizer");
        QVERIFY(entry);
        QCOMPARE(entry->resource, QStringLiteral("fugue/tokenizer"));
        QCOMPARE(entry->file, QStringLiteral("ming_image_ling_tokenizer.json"));
        QCOMPARE(entry->size, qint64(12210709));
        QCOMPARE(entry->license, QStringLiteral("MIT"));
        // A person's entry of the same id replaces Fugue's: here, the file this test put in the folder.
        const QByteArray bytes = "{\"version\": \"1.0\"}";
        bench.model("fugue/tokenizer", "tokenizers/ming_image_ling_tokenizer.json", bytes);
        QDir().mkpath(dataDir() + "/catalog");
        const QScopeGuard catalogGuard([] { QFile::remove(dataDir() + "/catalog/test.json"); });
        writeFile(dataDir() + "/catalog/test.json",
                  QJsonDocument(QJsonObject{{"catalog", 1},
                                            {"models", QJsonArray{QJsonObject{{"id", "ming-ling-tokenizer"},
                                                                              {"resource", "fugue/tokenizer"},
                                                                              {"title", "Ling tokenizer"},
                                                                              {"file", "ming_image_ling_tokenizer.json"},
                                                                              {"url", "https://example.com/tokenizer.json"},
                                                                              {"size", bytes.size()},
                                                                              {"sha256", QString(sha256(bytes)).remove("sha256:")}}}}})
                      .toJson());
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(ming(bench, true)))}, {"prompt", Value("a poster")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("context").toObject().value("tokenizer").toString(),
                 Bench::modelPath("tokenizers/ming_image_ling_tokenizer.json"));
    }

    // Z-Image's header (cap_embedder) and FLUX.2 Klein's (txt_in, no vector_in): models that read no tokenizer file.
    QJsonObject zImageWithHeaders(Bench &bench) {
        return QJsonObject{{"diffusion_model", bench.model("fugue/diffusion-model", "diffusion_models/z-real.safetensors",
                                                           safetensors({{"cap_embedder.1.weight", QJsonArray{3840, 2560}},
                                                                        {"x_embedder.weight", QJsonArray{3840, 64}}}))},
                           {"text_encoder", bench.model("fugue/text-encoder", "text_encoders/qwen3-4b.safetensors",
                                                        safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 2560}},
                                                                     {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}}}))},
                           {"vae", bench.model("fugue/vae", "vae/ae16.safetensors", safetensors({{"decoder.conv_in.weight", QJsonArray{512, 16, 3, 3}}}))}};
    }

    void otherModelsAreGivenNoTokenizer() {
        Bench bench;
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(zImageWithHeaders(bench)))}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QVERIFY(!request->params.value("context").toObject().contains("tokenizer"));
        QVERIFY(!bench.loaded(zImageWithHeaders(bench)).value("derived").toObject().contains("tokenizer"));
    }

    // The tokenizer is a companion file of the model, never an input (#544): Load Models lists it missing on the Diffusion model
    // input, as it would a missing model file, so the open's Get ready offer and a check say so before the run.
    void loadModelsChecksTheTokenizerOfAMossModel() {
        Bench bench;
        QFile::remove(Bench::modelPath(kTokenizerFile));
        QFile::remove(dataDir() + "/catalog/test.json");
        const auto check = [&](const QJsonObject &parts) {
            Values inputs;
            for (auto it = parts.begin(); it != parts.end(); ++it)
                inputs.insert(it.key(), Value(it.value()));
            return bench.kernels.node(kLoadModels)->check(bench.context(kLoadModels, inputs));
        };
        const Errors absent = check(moss(bench, "qwen3.5"));
        QCOMPARE(absent.size(), 1);
        QCOMPARE(absent.first().code, QStringLiteral("model_missing"));
        QCOMPARE(absent.first().input, QStringLiteral("diffusion_model"));
        QVERIFY2(absent.first().message.contains("qwen3.5_tokenizer.json"), qPrintable(absent.first().message));
        QVERIFY2(absent.first().message.contains("The MOSS Image diffusion model"), qPrintable(absent.first().message));
        QVERIFY2(absent.first().hint.contains("Get ready"), qPrintable(absent.first().hint));
        QVERIFY(check(zImageWithHeaders(bench)).isEmpty()); // a model that reads none
        useCatalogTokenizer(bench, "{\"version\": \"3.0\"}");
        const QScopeGuard cleanup([] {
            QFile::remove(Bench::modelPath(kTokenizerFile));
            QFile::remove(dataDir() + "/catalog/test.json");
        });
        QVERIFY(check(moss(bench, "qwen3.5")).isEmpty()); // on disk
    }

    // Get ready lists what a workflow's models need (the banner on open, the sheet, the download): the tokenizer of a MOSS model
    // with the catalog's source and size, like a model file; not for another model, not when it is on disk.
    void getReadyListsTheTokenizerOfAMossModelThatLacksIt() {
        Bench bench;
        QFile::remove(Bench::modelPath(kTokenizerFile));
        QFile::remove(dataDir() + "/catalog/test.json");
        const QScopeGuard cleanup([] {
            QFile::remove(Bench::modelPath(kTokenizerFile));
            QFile::remove(dataDir() + "/catalog/test.json");
        });
        const ModelLibrary library = ModelLibrary::current(&bench.registry);
        const QJsonObject mossParts = moss(bench, "qwen3.5");
        const QJsonArray models{mossParts.value("diffusion_model"), mossParts.value("text_encoder"), mossParts.value("vae")};
        const QList<MissingModel> absent = library.missing(models, bench.hashes);
        QCOMPARE(absent.size(), 1);
        QCOMPARE(absent.first().handle.value("name").toString(), QStringLiteral("qwen3.5_tokenizer.json"));
        QCOMPARE(absent.first().handle.value("resource").toString(), QStringLiteral("fugue/tokenizer"));
        QVERIFY(absent.first().size > 0 && absent.first().source.startsWith("https://"));
        QVERIFY(absent.first().folder.endsWith("/tokenizers"));

        const QJsonObject zParts = zImageWithHeaders(bench);
        QVERIFY(library.missing(QJsonArray{zParts.value("diffusion_model"), zParts.value("text_encoder"), zParts.value("vae")}, bench.hashes).isEmpty());

        useCatalogTokenizer(bench, "{\"version\": \"3.0\"}");
        QVERIFY(ModelLibrary::current(&bench.registry).missing(models, bench.hashes).isEmpty());
    }

    // The model is the same on a paired host, which finds the file in its own tokenizers folder: Fugue sends the catalog's handle.
    void aMossModelOnAPairedHostIsSentTheCatalogsTokenizerHandle() {
        Bench bench;
        QFile::remove(Bench::modelPath(kTokenizerFile)); // none here: the host has it
        QFile::remove(dataDir() + "/catalog/test.json");
        const QJsonObject model = bench.loaded(moss(bench, "qwen3.5"));
        const Result<JobRequest> request = bench.remoteRequest(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject sent = request->params.value("context").toObject().value("tokenizer").toObject();
        QCOMPARE(sent.value("name").toString(), QStringLiteral("qwen3.5_tokenizer.json"));
        QCOMPARE(sent.value("sha256").toString(), QStringLiteral("sha256:5f9e4d4901a92b997e463c1f46055088b6cca5ca61a6522d1b9f64c4bb81cb42"));
        const Result<JobRequest> other = bench.remoteRequest(kTextEncode, {{"model", Value(bench.loaded(zImageWithHeaders(bench)))}, {"prompt", Value("a fox")}});
        QVERIFY2(other, other ? "" : qPrintable(other.error().message));
        QVERIFY(!other->params.value("context").toObject().contains("tokenizer"));
    }

    // Load Models 1.1.0 had a Tokenizer input; a workflow saved with it opens and runs, the value ignored without a notice.
    void aWorkflowSavedWithLoadModels110AndATokenizerStillCompiles() {
        Bench bench;
        const NodeType &type = bench.type(kLoadModels);
        QVERIFY(!type.input("tokenizer"));
        QVERIFY(type.retiredInputs.contains("tokenizer"));
        const QJsonObject parts = moss(bench, "qwen3.5");
        const QJsonObject picked = bench.model("fugue/tokenizer", "tokenizers/my-tokenizer.json", "{}");
        const QScopeGuard cleanup([] { QFile::remove(Bench::modelPath("tokenizers/my-tokenizer.json")); });
        QJsonObject inputs{{"diffusion_model", parts.value("diffusion_model")}, {"text_encoder", parts.value("text_encoder")},
                           {"vae", parts.value("vae")}, {"tokenizer", picked}};
        const QJsonObject document{{"fugue", 1},
                                   {"graph", QJsonObject{{"nodes", QJsonObject{{"l", QJsonObject{{"type", "fugue/load-models"}, {"version", "1.1.0"}, {"inputs", inputs}}}}}}}};
        const Result<Document> loaded = Document::fromJson(document);
        QVERIFY(loaded);
        const Compilation compiled = compileForRun(*loaded, bench.registry, {}, {});
        QVERIFY2(compiled.ok(), qPrintable(compiled.errors().value(0).message));
        for (const Error &warning : compiled.warnings()) // no notice about the value (the node feeds no sink here)
            QVERIFY2(warning.input != QLatin1String("tokenizer") && warning.code != QLatin1String("unknown_input"), qPrintable(warning.message));
    }

    void aTokenizerPathTheEngineWouldReadAsSettingsIsRefused() {
        Bench bench;
        const QScopeGuard cleanup([] { QFile::remove(Bench::modelPath("tokenizers/a=b,c.json")); });
        // A model made with a tokenizer file of that name in its handle (the folder of the default one could hold such a character too).
        QJsonObject model = bench.loaded(moss(bench, "qwen3.5"));
        QJsonObject derived = model.value("derived").toObject();
        derived.insert("tokenizer", bench.model("fugue/tokenizer", "tokenizers/a=b,c.json", "{}"));
        model.insert("derived", derived);
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("input_invalid"));
        QVERIFY2(request.error().message.contains("\"=\""), qPrintable(request.error().message));
    }

    void loadModelsPutsTheDefaultTokenizerInTheModelSoTheCacheKnowsIt() {
        Bench bench;
        const QJsonObject model = bench.loaded(moss(bench, "qwen3.5"));
        const QJsonObject tokenizer = model.value("derived").toObject().value("tokenizer").toObject();
        QCOMPARE(tokenizer.value("name").toString(), QStringLiteral("qwen3.5_tokenizer.json"));
        QVERIFY(tokenizer.value("hash").toString().startsWith("sha256:"));
    }

    void aMossCheckpointInOneFileFindsTheDefaultTokenizerToo() {
        Bench bench;
        const QScopeGuard cleanup([] {
            QFile::remove(Bench::modelPath("tokenizers/qwen3.5_tokenizer.json"));
            QFile::remove(dataDir() + "/catalog/test.json");
        });
        const QByteArray bytes = "{\"version\": \"2.0\"}";
        bench.model("fugue/tokenizer", "tokenizers/qwen3.5_tokenizer.json", bytes);
        QDir().mkpath(dataDir() + "/catalog");
        writeFile(dataDir() + "/catalog/test.json",
                  QJsonDocument(QJsonObject{{"catalog", 1},
                                            {"models", QJsonArray{QJsonObject{{"id", "qwen3.5-tokenizer"},
                                                                              {"resource", "fugue/tokenizer"},
                                                                              {"title", "Qwen3.5 tokenizer"},
                                                                              {"file", "qwen3.5_tokenizer.json"},
                                                                              {"url", "https://example.com/tokenizer.json"},
                                                                              {"size", bytes.size()},
                                                                              {"sha256", QString(sha256(bytes)).remove("sha256:")}}}}})
                      .toJson());
        const QByteArray dit = safetensors({{"video_embedder.weight", QJsonArray{3072, 128}},
                                            {"shared_block_modulation.weight", QJsonArray{18432, 3072}},
                                            {"text_embedder.proj.weight", QJsonArray{3072, 4096}},
                                            {"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}});
        const QJsonObject checkpoint = bench.model("fugue/model", "checkpoints/moss-all.safetensors", dit);
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(checkpoint)}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("context").toObject().value("tokenizer").toString(),
                 Bench::modelPath("tokenizers/qwen3.5_tokenizer.json"));
    }

    void aPairedHostGetsWansT5AsT5Too() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const Result<JobRequest> request = bench.remoteRequest(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox runs")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonObject context = request->params.value("context").toObject();
        QVERIFY(context.value("t5xxl_path").toObject().contains("sha256"));
        QVERIFY(context.value("high_noise_diffusion_model_path").toObject().contains("sha256"));
        QVERIFY(!context.contains("llm_path"));
    }

    void theSamplerSendsAVideosLengthAndRate() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const Result<Values> empty = bench.run(kEmptyVideoLatent, {{"frames", Value(49)}, {"fps", Value(24)}});
        QVERIFY(empty);
        const QJsonObject conditioning{{"data", "fugue/conditioning"}, {"path", "/runs/r/nodes/encode/conditioning.bin"}};
        const Result<JobRequest> request =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", Value(conditioning)}, {"latent", empty->value("latent")},
                                     {"steps", Value(20)}, {"guidance", Value(4)}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->capability, QStringLiteral("latent.sample"));
        QCOMPARE(request->params.value("video_frames").toInt(), 49);
        QCOMPARE(request->params.value("fps").toInt(), 24);
        QCOMPARE(request->params.value("width").toInt(), 832);
        QVERIFY(!request->params.contains("strength")); // from noise
        QVERIFY(!request->inputs.contains("init_latent"));
    }

    void aSampledVideoLatentKeepsItsLengthAndRate() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const Result<Values> empty = bench.run(kEmptyVideoLatent, {{"frames", Value(49)}, {"fps", Value(24)}});
        QVERIFY(empty);
        const QString file = bench.workDir() + "/latent.bin";
        const Result<Values> out = bench.outputs(kSampler, {{"model", Value(model)}, {"latent", empty->value("latent")}},
                                                 JobResult{QJsonObject{{"latent", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out->value("latent").json().toObject().value("meta").toObject(),
                 (QJsonObject{{"width", 832}, {"height", 480}, {"frames", 49}, {"fps", 24}, {"model", model}}));
    }

    // Video to video (#130): a sampled or encoded clip is a start like a picture is.
    void theSamplerRedrawsFromAVideoLatentAsFarAsDenoiseSays() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/runs/r/nodes/encode/latent.bin"},
                                 {"meta", QJsonObject{{"width", 320}, {"height", 192}, {"frames", 33}, {"fps", 16}, {"model", model}}}};
        const Result<JobRequest> request =
            bench.request(kSampler, {{"model", Value(model)},
                                     {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                                     {"latent", Value(latent)},
                                     {"denoise", Value(0.6)}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->capability, QStringLiteral("latent.sample"));
        QCOMPARE(request->inputs.value("init_latent").toObject(), (QJsonObject{{"path", "/runs/r/nodes/encode/latent.bin"}}));
        QCOMPARE(request->params.value("strength").toDouble(), 0.6);
        QCOMPARE(request->params.value("video_frames").toInt(), 33);
        QCOMPARE(request->params.value("fps").toInt(), 16);
        QCOMPARE(request->params.value("width").toInt(), 320);
    }

    void vaeEncodeVideoFitsTheClipToTheModelsLengthRateAndSize() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        // 50 frames at 25 a second, 2 seconds: at 16 a second about 32 frames, cut to 4 n + 1 (29 to 33).
        const MediaHandle video = testVideo(bench, "in.mkv", 200, 100, 50, 25);
        const Values inputs{{"model", Value(model)}, {"video", Value(video)}, {"frames", Value(81)}};
        const Result<JobRequest> request = bench.request(kVaeEncodeVideo, inputs);
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->capability, QStringLiteral("latent.encode"));
        // The video's own size in steps of 16.
        QCOMPARE(request->params.value("width").toInt(), 208);
        QCOMPARE(request->params.value("height").toInt(), 96);
        const QString clip = bench.workDir() + "/clip.y4m";
        QCOMPARE(request->inputs, (QJsonObject{{"video", QJsonObject{{"path", clip}}}}));
        QVERIFY(request->params.value("context").toObject().contains("high_noise_diffusion_model_path"));
        const QByteArray y4m = readFile(clip);
        QVERIFY(y4m.startsWith("YUV4MPEG2 W208 H96 F16:1"));
        QVERIFY(y4m.contains("C420jpeg"));
        const int made = int(y4m.count("FRAME\n"));
        QVERIFY2(made >= 29 && made <= 33 && (made - 1) % 4 == 0, qPrintable(QString::number(made)));
        const Result<Values> out = bench.outputs(kVaeEncodeVideo, inputs,
                                                 JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/latent.bin"}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out->value("latent").json().toObject().value("meta").toObject(),
                 (QJsonObject{{"width", 208}, {"height", 96}, {"frames", made}, {"fps", 16}, {"model", model}}));
    }

    void vaeEncodeVideoTakesTheFramesAskedAndTheSizeGiven() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const MediaHandle video = testVideo(bench, "in.mkv", 160, 160, 64, 16);
        const Values inputs{{"model", Value(model)}, {"video", Value(video)}, {"frames", Value(17)}, {"width", Value(96)}, {"height", Value(64)}};
        const Result<JobRequest> request = bench.request(kVaeEncodeVideo, inputs);
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("width").toInt(), 96);
        QCOMPARE(request->params.value("height").toInt(), 64);
        const QByteArray y4m = readFile(bench.workDir() + "/clip.y4m");
        QVERIFY(y4m.startsWith("YUV4MPEG2 W96 H64 F16:1"));
        QCOMPARE(y4m.count("FRAME\n"), 17);
    }

    void vaeEncodeVideoRefusesAVideoTooShortForTheModel() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const MediaHandle video = testVideo(bench, "short.mkv", 64, 64, 3, 16);
        const Result<JobRequest> request = bench.request(kVaeEncodeVideo, {{"model", Value(model)}, {"video", Value(video)}});
        QVERIFY(!request);
        QCOMPARE(request.error().input, QStringLiteral("video"));
    }

    void vaeDecodeVideoSendsTheSameOptionsAsTheOtherStages() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/runs/r/nodes/sample/latent.bin"},
                                 {"meta", QJsonObject{{"width", 832}, {"height", 480}, {"frames", 33}, {"fps", 16}, {"model", model}}}};
        const Result<JobRequest> request = bench.request(kVaeDecodeVideo, {{"latent", Value(latent)}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->capability, QStringLiteral("latent.decode"));
        QCOMPARE(request->params.value("video_frames").toInt(), 33);
        QCOMPARE(request->params.value("fps").toInt(), 16);
        QCOMPARE(request->params.value("context").toObject().value("high_noise_diffusion_model_path").toString(),
                 Bench::modelPath("unet/Wan2.2-T2V-A14B-HighNoise-Q4_K_S.gguf"));
        QCOMPARE(request->inputs, (QJsonObject{{"latent", QJsonObject{{"path", "/runs/r/nodes/sample/latent.bin"}}}}));
    }

    void aLatentOfTheOtherKindIsSaidSoBeforeTheHelperDecodesIt() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const QJsonObject video{{"data", "fugue/latent"},
                                {"path", "/l.bin"},
                                {"meta", QJsonObject{{"width", 832}, {"height", 480}, {"frames", 33}, {"fps", 16}, {"model", model}}}};
        const QJsonObject image{{"data", "fugue/latent"},
                                {"path", "/l.bin"},
                                {"meta", QJsonObject{{"width", 832}, {"height", 480}, {"model", model}}}};
        const Result<JobRequest> asImage = bench.request(kVaeDecode, {{"latent", Value(video)}});
        QVERIFY(!asImage);
        QVERIFY(asImage.error().hint.contains("VAE Decode Video"));
        const Result<JobRequest> asVideo = bench.request(kVaeDecodeVideo, {{"latent", Value(image)}});
        QVERIFY(!asVideo);
        QCOMPARE(asVideo.error().input, QStringLiteral("latent"));
    }

    void vaeDecodeVideoMakesAVideoOfTheHelpersFrames() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/l.bin"},
                                 {"meta", QJsonObject{{"width", 16}, {"height", 16}, {"frames", 2}, {"fps", 8}, {"model", model}}}};
        QByteArray y4m = "YUV4MPEG2 W16 H16 F8:1 Ip A1:1 C420jpeg\n";
        for (int frame = 0; frame < 3; ++frame)
            y4m += "FRAME\n" + QByteArray(16 * 16 + 2 * 8 * 8, char(100 + frame));
        const QString file = bench.workDir() + "/video.y4m";
        writeFile(file, y4m);
        const Result<Values> out = bench.outputs(kVaeDecodeVideo, {{"latent", Value(latent)}},
                                                 JobResult{QJsonObject{{"video", QJsonObject{{"path", file}, {"format", "y4m"}}}}, {}});
        QVERIFY2(out, out ? "" : qPrintable(out.error().message));
        const MediaHandle clip = out->value("video").media();
        QCOMPARE(clip.type(), MediaType::Video);
        QCOMPARE(clip.width(), 16);
        QCOMPARE(clip.frames(), qint64(3));
        QCOMPARE(clip.fps(), 8.0);
        QVERIFY(clip.path().startsWith(bench.workDir()));
    }

    // --- MiniMax-H3 (#1143): a last frame and a reference video, carried to the Sampler, and the sound of the clip ---

    // The last frame goes as the param end_image at the clip's size; the reference video as ref_video (YUV4MPEG2) and ref_video_audio
    // (WAV): at 24 fps, scaled down only, cut to the clip's frames. Both ride the conditioning, and the Sampler sends them again.
    void textEncodeSendsALastFrameAndAReferenceVideoAndTheSamplerSendsThemAgain() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const MediaHandle last = picture(bench, "end.png", 400, 300);
        const MediaHandle reference = testVideo(bench, "ref.mkv", 160, 96, 48, 24, true);
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(33)}, {"fps", Value(24)}});
        const Values inputs{{"model", Value(model)}, {"prompt", Value("<Video 1> runs")}, {"last_frame", Value(last)},
                            {"reference_video", Value(reference)}, {"clip", clip->value("latent")}};
        const Result<JobRequest> encode = bench.request(kTextEncode, inputs);
        QVERIFY2(encode, encode ? "" : qPrintable(encode.error().message));
        const auto check = [&](const JobRequest &request) {
            const QString end = request.params.value("end_image").toObject().value("image").toString();
            const vips::VImage png = vips::VImage::new_from_file(end.toUtf8().constData());
            QCOMPARE(QSize(png.width(), png.height()), QSize(320, 192));
            QVERIFY(!request.inputs.contains("image")); // no first frame
            QFile y4m(request.inputs.value("ref_video").toObject().value("path").toString());
            QVERIFY(y4m.open(QIODevice::ReadOnly));
            const QByteArray header = y4m.readLine();
            QVERIFY2(header.contains(" W160 H96 F24:1 "), header.constData()); // scaled down only: this one is small enough
            QCOMPARE((y4m.size() - header.size()) / (6 + 160 * 96 * 3 / 2), qint64(33)); // the clip's frames
            QVERIFY(QFileInfo(request.inputs.value("ref_video_audio").toObject().value("path").toString()).size() > 44);
        };
        check(encode.value());
        QCOMPARE(encode->params.value("video_frames").toInt(), 33);

        const Result<Values> out = bench.outputs(
            kTextEncode, inputs, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", bench.workDir() + "/conditioning.bin"}}}}, {}});
        QVERIFY(out);
        const QJsonObject meta = out->value("conditioning").json().toObject().value("meta").toObject();
        QCOMPARE(meta.value("last_frame").toObject(), last.toJson());
        QCOMPARE(meta.value("reference_video").toObject(), reference.toJson());
        QVERIFY(!meta.contains("first_frame"));

        const Values sampling{{"model", Value(model)}, {"conditioning", out->value("conditioning")}, {"latent", clip->value("latent")},
                              {"seed", Value(1)}, {"steps", Value(4)}};
        const Result<JobRequest> sample = bench.request(kSampler, sampling);
        QVERIFY2(sample, sample ? "" : qPrintable(sample.error().message));
        check(sample.value());

        const Result<Values> other = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(81)}, {"fps", Value(24)}});
        Values wrong = sampling;
        wrong.insert("latent", other->value("latent"));
        const Result<JobRequest> mismatch = bench.request(kSampler, wrong);
        QVERIFY(!mismatch);
        QCOMPARE(mismatch.error().input, QStringLiteral("latent"));
        QVERIFY(mismatch.error().message.contains("33 frames"));
    }

    void aReferenceVideoOfUnderFiveFramesIsRefused() {
        Bench bench;
        const MediaHandle reference = testVideo(bench, "short.mkv", 64, 64, 3, 24);
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(33)}, {"fps", Value(24)}});
        const Result<JobRequest> request = bench.request(
            kTextEncode, {{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("x")}, {"reference_video", Value(reference)},
                          {"clip", clip->value("latent")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("input_invalid"));
        QCOMPARE(request.error().input, QStringLiteral("reference_video"));
    }

    // A reference video is scaled down only (short side 768, area 768 x 1344) to even sides; one without sound sends no WAV.
    void aLargeReferenceVideoIsScaledDownAndOneWithoutSoundSendsNoWav() {
        Bench bench;
        const MediaHandle reference = testVideo(bench, "big.mkv", 1920, 1080, 12, 24);
        QVERIFY(!reference.hasAudio());
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(9)}, {"fps", Value(24)}});
        const Result<JobRequest> request = bench.request(
            kTextEncode, {{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("<Video 1>")}, {"reference_video", Value(reference)},
                          {"clip", clip->value("latent")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QFile y4m(request->inputs.value("ref_video").toObject().value("path").toString());
        QVERIFY(y4m.open(QIODevice::ReadOnly));
        const QByteArray header = y4m.readLine();
        QVERIFY2(header.contains(" W1354 H762 F24:1 "), header.constData());
        QCOMPARE((y4m.size() - header.size()) / (6 + 1354 * 762 + 2 * 677 * 381), qint64(9));
        QVERIFY(!request->inputs.contains("ref_video_audio"));
    }

    // A Clip with 1 to 4 frames is the clip's fault: it is said on Clip, not on the reference video.
    void aClipTooShortForAReferenceVideoIsSaidOnTheClip() {
        Bench bench;
        const MediaHandle reference = testVideo(bench, "ok.mkv", 64, 64, 12, 24);
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(1)}, {"fps", Value(24)}});
        const Result<JobRequest> request = bench.request(
            kTextEncode, {{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("x")}, {"reference_video", Value(reference)},
                          {"clip", clip->value("latent")}});
        QVERIFY(!request);
        QCOMPARE(request.error().input, QStringLiteral("clip"));
        QVERIFY(request.error().message.contains("The clip has 1 frames"));
    }

    // A reference video does not go with a first or last frame: said on the video before any run.
    void aReferenceVideoWithAFirstOrLastFrameIsRefusedByTheCheck() {
        Bench bench;
        const MediaHandle frame = picture(bench, "f.png", 64, 64);
        const MediaHandle reference = testVideo(bench, "r.mkv", 64, 64, 12, 24);
        const Values base{{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("x")}, {"reference_video", Value(reference)}};
        for (const char *name : {"first_frame", "last_frame"}) {
            Values inputs = base;
            inputs.insert(name, Value(frame));
            const Errors found = bench.kernels.provider(kTextEncode)->check(bench.context(kTextEncode, inputs));
            QCOMPARE(found.size(), 1);
            QCOMPARE(found.first().code, QStringLiteral("input_invalid"));
            QCOMPARE(found.first().input, QStringLiteral("reference_video"));
        }
        QVERIFY(bench.kernels.provider(kTextEncode)->check(bench.context(kTextEncode, base)).isEmpty());
    }

    // A linked video Clip alone is carried with the conditioning (no frames, no reference video), so the Sampler refuses a latent of
    // another clip; without a Clip nothing is carried and no video option is sent.
    void aClipAloneIsCarriedAndTheSamplerChecksIt() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(33)}, {"fps", Value(16)}});
        const Result<Values> other = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(81)}, {"fps", Value(16)}});
        const JobResult stage{QJsonObject{{"conditioning", QJsonObject{{"path", bench.workDir() + "/conditioning.bin"}}}}, {}};
        const Values linked{{"model", Value(model)}, {"prompt", Value("a fox")}, {"clip", clip->value("latent")}};
        const Result<Values> out = bench.outputs(kTextEncode, linked, stage);
        QVERIFY(out);
        const QJsonObject meta = out->value("conditioning").json().toObject().value("meta").toObject();
        QCOMPARE(meta.value("clip").toObject().value("frames").toInt(), 33);
        QVERIFY(!meta.contains("first_frame") && !meta.contains("last_frame") && !meta.contains("reference_video"));
        const Values sampling{{"model", Value(model)}, {"conditioning", out->value("conditioning")}, {"latent", clip->value("latent")},
                              {"seed", Value(1)}, {"steps", Value(4)}};
        QVERIFY(bench.request(kSampler, sampling));
        Values wrong = sampling;
        wrong.insert("latent", other->value("latent"));
        const Result<JobRequest> mismatch = bench.request(kSampler, wrong);
        QVERIFY(!mismatch);
        QCOMPARE(mismatch.error().input, QStringLiteral("latent"));

        // No Clip: nothing carried, nothing sent, and any latent is sampled.
        const Values plain{{"model", Value(model)}, {"prompt", Value("a fox")}};
        const Result<JobRequest> request = bench.request(kTextEncode, plain);
        QVERIFY(request);
        QVERIFY(!request->params.contains("video_frames") && !request->params.contains("width"));
        const Result<Values> bare = bench.outputs(kTextEncode, plain, stage);
        QVERIFY(bare);
        QVERIFY(!bare->value("conditioning").json().toObject().value("meta").toObject().contains("clip"));
        Values any = sampling;
        any.insert("conditioning", bare->value("conditioning"));
        any.insert("latent", other->value("latent"));
        QVERIFY(bench.request(kSampler, any));
    }

    void loadModelsSendsTheAudioVae() {
        Bench bench;
        QJsonObject parts = bench.wan();
        parts.insert("audio_vae", bench.model("fugue/vae", "vae/minimax_h3_audio_vae_fp32.safetensors"));
        const QJsonObject model = bench.loaded(parts);
        QCOMPARE(model.value("derived").toObject().value("audio_vae").toObject(), parts.value("audio_vae").toObject());
        const Result<JobRequest> request = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a fox")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("context").toObject().value("audio_vae_path").toString(),
                 Bench::modelPath("vae/minimax_h3_audio_vae_fp32.safetensors"));
        QVERIFY(!bench.request(kTextEncode, {{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("a fox")}})
                     ->params.value("context").toObject().contains("audio_vae_path"));
    }

    // A clip with sound (the helper's audio.wav) carries it as FLAC; a Wan clip has none.
    void vaeDecodeVideoKeepsTheSoundTheHelperWrote() {
        Bench bench;
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/l.bin"},
                                 {"meta", QJsonObject{{"width", 16}, {"height", 16}, {"frames", 2}, {"fps", 8}, {"model", bench.loaded(bench.wan())}}}};
        QByteArray y4m = "YUV4MPEG2 W16 H16 F8:1 Ip A1:1 C420jpeg\n";
        for (int frame = 0; frame < 8; ++frame)
            y4m += "FRAME\n" + QByteArray(16 * 16 + 2 * 8 * 8, char(100 + frame));
        const QString frames = bench.workDir() + "/video.y4m", sound = bench.workDir() + "/audio.wav";
        writeFile(frames, y4m);
        const Result<QByteArray> wav = ffmpeg::run(QStringLiteral("ffmpeg"),
                                                   {"-nostdin", "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i", "sine=duration=1", "-c:a",
                                                    "pcm_f32le", sound},
                                                   QStringLiteral("node_failed"));
        QVERIFY(wav);
        const auto codecs = [&](const MediaHandle &clip) {
            const Result<QByteArray> found = ffmpeg::run(QStringLiteral("ffprobe"),
                                                         {"-v", "error", "-show_entries", "stream=codec_name", "-of", "csv=p=0", clip.path()},
                                                         QStringLiteral("node_failed"));
            return found ? QString::fromUtf8(found.value()).split('\n', Qt::SkipEmptyParts) : QStringList();
        };
        const Result<Values> silent = bench.outputs(kVaeDecodeVideo, {{"latent", Value(latent)}},
                                                    JobResult{QJsonObject{{"video", QJsonObject{{"path", frames}}}}, {}});
        QVERIFY(silent);
        QVERIFY(!silent->value("video").media().hasAudio());
        QCOMPARE(codecs(silent->value("video").media()), QStringList{"ffv1"});
        const Result<Values> voiced = bench.outputs(
            kVaeDecodeVideo, {{"latent", Value(latent)}},
            JobResult{QJsonObject{{"video", QJsonObject{{"path", frames}}}, {"audio", QJsonObject{{"path", sound}}}}, {}});
        QVERIFY2(voiced, voiced ? "" : qPrintable(voiced.error().message));
        QVERIFY(voiced->value("video").media().hasAudio());
        QCOMPARE(codecs(voiced->value("video").media()), (QStringList{"ffv1", "flac"}));
    }

    void aTextToVideoGraphRunsInStagesOnTheHelper() {
        Bench bench;
        const QJsonObject parts = bench.wan();
        const auto node = [](const QString &type, const QJsonObject &inputs) {
            return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
        };
        const auto from = [](const QString &output) { return QJsonObject{{"from", output}}; };
        const QJsonObject nodes{
            {"models", node(kLoadModels, parts)},
            {"encode", node(kTextEncode, {{"model", from("models.model")}, {"prompt", "a red fox runs in snow"}})},
            {"size", node(kEmptyVideoLatent, {{"width", 480}, {"height", 272}, {"frames", 33}})},
            {"sample", node(kSampler, {{"model", from("models.model")},
                                       {"conditioning", from("encode.conditioning")},
                                       {"latent", from("size.latent")},
                                       {"seed", 1},
                                       {"steps", 4}})},
            {"decode", node(kVaeDecodeVideo, {{"latent", from("sample.latent")}})}};
        const QString flow = bench.dir.filePath("video-flow.fugue");
        writeFile(flow, QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}})
                            .toJson(QJsonDocument::Compact));
        const QString log = bench.dir.filePath("helper.log");
        const QList<QJsonObject> events = fugue(bench, log, {"run", flow, "--to", "decode", "--wait", "--json"});
        QVERIFY(!events.isEmpty());
        QCOMPARE(events.last().value("status").toString(), QStringLiteral("ok"));
        QCOMPARE(jobs(log), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        const QJsonObject clip = doneOutputs(events, "decode").value("video").toObject();
        QCOMPARE(clip.value("type").toString(), QStringLiteral("video"));
        QCOMPARE(clip.value("frames").toInt(), 2);
        QVERIFY(clip.value("hash").toString().startsWith("sha256:"));
        QVERIFY(!clip.value("has_audio").toBool());

        // A helper that writes audio.wav (MiniMax-H3's decode): the clip carries the sound.
        qputenv("FAKE_HELPER_AUDIO", "1");
        const auto unset = qScopeGuard([] { qunsetenv("FAKE_HELPER_AUDIO"); });
        const QList<QJsonObject> voiced = fugue(bench, log, {"run", flow, "--to", "decode", "--set", "sample.seed=2", "--wait", "--json"});
        QVERIFY(!voiced.isEmpty());
        QCOMPARE(voiced.last().value("status").toString(), QStringLiteral("ok"));
        QVERIFY(doneOutputs(voiced, "decode").value("video").toObject().value("has_audio").toBool());
    }

    // A changed last frame or reference video is a new Text Encode and Sampler run (their conditioning and files differ); an unchanged
    // graph is not run again.
    void aChangedLastFrameOrReferenceVideoEncodesAndSamplesAgain() {
        Bench bench;
        const auto node = [](const QString &type, const QString &version, const QJsonObject &inputs) {
            return QJsonObject{{"type", type}, {"version", version}, {"inputs", inputs}};
        };
        const auto from = [](const QString &output) { return QJsonObject{{"from", output}}; };
        QVERIFY(QDir(bench.dir.path()).mkpath("inputs")); // the folder a run may read
        const QString last = picture(bench, "inputs/last.png", 64, 64).path(), last2 = picture(bench, "inputs/last2.png", 80, 48).path();
        const QString video = testVideo(bench, "inputs/ref.mkv", 64, 64, 12, 24).path(),
                      video2 = testVideo(bench, "inputs/ref2.mkv", 96, 64, 12, 24).path();
        const QJsonObject nodes{
            {"models", node(kLoadModels, "1.0.0", bench.wan())},
            {"last", node(QStringLiteral("fugue/load-image"), "1.3.0", {{"file", last}})},
            {"ref", node(QStringLiteral("fugue/load-video"), "1.0.0", {{"file", video}})},
            {"size", node(kEmptyVideoLatent, "1.0.0", {{"width", 480}, {"height", 272}, {"frames", 33}})},
            {"encode", node(kTextEncode, "1.6.0", {{"model", from("models.model")}, {"prompt", "<Video 1>"}, {"last_frame", from("last.image")},
                                                    {"reference_video", from("ref.video")}, {"clip", from("size.latent")}})},
            {"sample", node(kSampler, "1.0.0", {{"model", from("models.model")}, {"conditioning", from("encode.conditioning")},
                                                {"latent", from("size.latent")}, {"seed", 1}, {"steps", 4}})}};
        const QString flow = bench.dir.filePath("h3-flow.fugue");
        writeFile(flow, QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}).toJson(QJsonDocument::Compact));
        const QString log = bench.dir.filePath("helper.log");
        const auto run = [&](const QStringList &sets) {
            QFile::remove(log);
            QStringList args{"run", flow, "--to", "sample", "--wait", "--json"};
            for (const QString &set : sets)
                args << "--set" << set;
            const QList<QJsonObject> events = fugue(bench, log, args);
            if (events.isEmpty() || events.last().value("status").toString() != QLatin1String("ok"))
                return QStringList{"failed"};
            return jobs(log);
        };
        const QStringList both{"text.encode", "latent.sample"};
        QCOMPARE(run({}), both);
        QCOMPARE(run({}), QStringList{}); // nothing changed: all kept
        QCOMPARE(run({"last.file=" + last2}), both);
        QCOMPARE(run({"last.file=" + last2, "ref.file=" + video2}), both);
    }

    // --- VAE Decode and VAE Encode ---

    void vaeDecodeUsesTheModelThatSampledTheLatent() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QJsonObject latent{{"data", "fugue/latent"},
                                 {"path", "/runs/r/nodes/sample/latent.bin"},
                                 {"meta", QJsonObject{{"width", 1024}, {"height", 768}, {"model", model}}}};
        const Result<JobRequest> request = bench.request(kVaeDecode, {{"latent", Value(latent)}});
        QVERIFY(request);
        QCOMPARE(request->capability, QStringLiteral("latent.decode"));
        QCOMPARE(request->params.value("context").toObject().value("vae_path").toString(),
                 Bench::modelPath("vae/ae.safetensors"));
        QCOMPARE(request->inputs, (QJsonObject{{"latent", QJsonObject{{"path", "/runs/r/nodes/sample/latent.bin"}}}}));
    }

    void anEmptyLatentCannotBeDecoded() {
        Bench bench;
        const Result<Values> empty = bench.run(kEmptyLatent, {});
        QVERIFY(empty);
        const Result<JobRequest> request = bench.request(kVaeDecode, {{"latent", empty->value("latent")}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("node_failed"));
        QCOMPARE(request.error().input, QStringLiteral("latent"));
    }

    void vaeEncodeMakesALatentOfTheImagesSize() {
        Bench bench;
        initVips();
        const QString png = bench.dir.filePath("start.png");
        (vips::VImage::black(320, 192, vips::VImage::option()->set("bands", 3)) + 90)
            .cast(VIPS_FORMAT_UCHAR)
            .write_to_file(png.toUtf8().constData());
        const Result<MediaHandle> image = MediaHandle::probe(MediaType::Image, png, bench.hashes);
        QVERIFY(image);
        const QJsonObject model = bench.loaded(bench.zImage());
        const Values inputs{{"model", Value(model)}, {"image", Value(image.value())}};
        const Result<JobRequest> request = bench.request(kVaeEncode, inputs);
        QVERIFY(request);
        QCOMPARE(request->capability, QStringLiteral("latent.encode"));
        QCOMPARE(request->params.value("width").toInt(), 320);
        QCOMPARE(request->params.value("height").toInt(), 192);
        QCOMPARE(request->inputs, (QJsonObject{{"image", QJsonObject{{"path", png}}}}));
        const QString file = bench.workDir() + "/latent.bin";
        const Result<Values> out =
            bench.outputs(kVaeEncode, inputs, JobResult{QJsonObject{{"latent", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out->value("latent").json().toObject().value("meta").toObject(),
                 (QJsonObject{{"width", 320}, {"height", 192}, {"model", model}}));
    }

    // stb_image in the helper reads PNG and JPEG: anything else goes as a PNG, at a size in
    // steps of 16 that the latent's descriptor then tells truly.
    void vaeEncodeSendsOtherFormatsAsAPngAtASizeInStepsOf16() {
        Bench bench;
        initVips();
        const QString webp = bench.dir.filePath("start.webp");
        (vips::VImage::black(330, 200, vips::VImage::option()->set("bands", 4)) + 90)
            .cast(VIPS_FORMAT_UCHAR)
            .write_to_file(webp.toUtf8().constData());
        const Result<MediaHandle> image = MediaHandle::probe(MediaType::Image, webp, bench.hashes);
        QVERIFY(image);
        const QJsonObject model = bench.loaded(bench.zImage());
        const Values inputs{{"model", Value(model)}, {"image", Value(image.value())}};
        const Result<JobRequest> request = bench.request(kVaeEncode, inputs);
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QString sent = request->inputs.value("image").toObject().value("path").toString();
        QCOMPARE(QFileInfo(sent).absolutePath(), bench.workDir());
        const vips::VImage png = vips::VImage::new_from_file(sent.toUtf8().constData());
        QCOMPARE(png.bands(), 3);
        QCOMPARE(QString::fromLatin1(png.get_string("vips-loader")), QStringLiteral("pngload"));
        QCOMPARE(request->params.value("width").toInt(), 336);
        QCOMPARE(request->params.value("height").toInt(), 208);
        const Result<Values> out = bench.outputs(
            kVaeEncode, inputs, JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/latent.bin"}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out->value("latent").json().toObject().value("meta").toObject().value("width").toInt(), 336);
    }

    // --- the size step follows the model's alignment (#711): the engine rounds a picture to 64 on a UNet ---

    static QByteArray unetHeader() {
        return safetensors({{"model.diffusion_model.input_blocks.0.0.weight", QJsonArray{320, 4, 3, 3}}});
    }

    void sizeStepIs64ForAUnetAnd16ForTheOthersAndWhenUnknown() {
        Bench bench;
        const QJsonObject sdxl = bench.model("fugue/diffusion-model", "diffusion_models/sdxl.safetensors", unetHeader());
        const QJsonObject flux = bench.model("fugue/diffusion-model", "diffusion_models/z.safetensors",
                                             safetensors({{"cap_embedder.1.weight", QJsonArray{3840, 2560}},
                                                          {"x_embedder.weight", QJsonArray{3840, 64}}}));
        const QJsonObject gguf = bench.model("fugue/diffusion-model", "diffusion_models/x.gguf"); // no header to read
        const NodeContext context = bench.context(kVaeEncode, {});
        QCOMPARE(nodes::modelSizeStep(context, sdxl), 64);
        QCOMPARE(nodes::modelSizeStep(context, QJsonObject{{"base", sdxl}}), 64);
        QCOMPARE(nodes::modelSizeStep(context, QJsonObject{{"derived", QJsonObject{{"base", sdxl}}}}), 64);
        QCOMPARE(nodes::modelSizeStep(context, flux), 16);
        QCOMPARE(nodes::modelSizeStep(context, gguf), 16);
        QCOMPARE(nodes::modelSizeStep(context, QJsonObject{}), 16);
        QJsonObject missing = sdxl; // a file this machine has not
        missing.insert("hash", "sha256:" + QString(64, QLatin1Char('0')));
        QCOMPARE(nodes::modelSizeStep(context, missing), 16);

        // The step is part of the cache key of the nodes that size by it, so a result made while the file was not found (16)
        // is not served once it is (64); a step of 16 leaves the key as it was.
        const auto keyOf = [&](const QString &id, const QJsonObject &model) {
            NodeContext keyed = bench.context(id, {{"model", Value(model)}});
            return id == kVaeEncode ? bench.kernels.provider(id)->keyExtraFor(keyed) : bench.kernels.node(id)->keyExtraFor(keyed);
        };
        for (const QString &id : {kVaeEncode, QStringLiteral("fugue/crop-to-mask")}) {
            QCOMPARE(keyOf(id, sdxl), QStringLiteral("size_step:64"));
            QCOMPARE(keyOf(id, flux), QString());
            QCOMPARE(keyOf(id, missing), QString());
        }
    }

    void keyingTheSizeStepNeverHashesAModel() {
        Bench bench;
        const QJsonObject sdxl = bench.model("fugue/diffusion-model", "diffusion_models/sdxl.safetensors", unetHeader());
        const QString path = Bench::modelPath("diffusion_models/sdxl.safetensors");
        QVERIFY(bench.hashes.known(path).isEmpty());
        const NodeContext keyed = bench.context(kVaeEncode, {{"model", Value(sdxl)}});
        // The file with the handle's name is taken to be the one, and its header gives the step: no hash is read. Not verified, so
        // the file is in the key: a run that finds another file of that name does not store its result under this one's.
        const QString unverified = "size_step:64@" + path;
        QCOMPARE(bench.kernels.provider(kVaeEncode)->keyExtraFor(keyed), unverified);
        QCOMPARE(bench.kernels.node(QStringLiteral("fugue/crop-to-mask"))->keyExtraFor(keyed), unverified);
        QVERIFY(bench.hashes.known(path).isEmpty());
        QCOMPARE(nodes::modelSizeStep(keyed, sdxl), 64); // a run reads the hash
        QVERIFY(!bench.hashes.known(path).isEmpty());
        QCOMPARE(bench.kernels.provider(kVaeEncode)->keyExtraFor(keyed), QStringLiteral("size_step:64")); // verified: the plain key
    }

    void vaeEncodeAndCropToMaskSizeAUnetsPicturesIn64s() {
        Bench bench;
        initVips();
        const QString png = bench.dir.filePath("start.png");
        (vips::VImage::black(784, 800, vips::VImage::option()->set("bands", 3)) + 90)
            .cast(VIPS_FORMAT_UCHAR)
            .write_to_file(png.toUtf8().constData());
        const Result<MediaHandle> image = MediaHandle::probe(MediaType::Image, png, bench.hashes);
        QVERIFY(image);
        const QJsonObject unet = bench.model("fugue/diffusion-model", "diffusion_models/sdxl.safetensors", unetHeader());
        const QJsonObject checkpoint = bench.model("fugue/model", "checkpoints/sdxl.safetensors", unetHeader());
        // 784 x 800 is what a step of 16 makes of a crop; the engine decodes 768 x 832 (the nearest multiples of 64).
        const Result<JobRequest> request = bench.request(kVaeEncode, {{"model", Value(checkpoint)}, {"image", Value(image.value())}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("width").toInt(), 768);
        QCOMPARE(request->params.value("height").toInt(), 832);

        // Crop to Mask: the same picture and a mask over its middle, at about a megapixel.
        const QString maskFile = bench.dir.filePath("mask.png");
        (vips::VImage::black(784, 800) + 0).insert(vips::VImage::black(200, 300) + 255, 300, 250)
            .cast(VIPS_FORMAT_UCHAR).write_to_file(maskFile.toUtf8().constData());
        const Result<MediaHandle> mask = MediaHandle::probe(MediaType::Image, maskFile, bench.hashes);
        QVERIFY(mask);
        const auto crop = [&](const Values &extra) {
            Values inputs{{"image", Value(image.value())}, {"mask", Value(mask.value())}, {"padding", Value(8)}};
            for (auto it = extra.begin(); it != extra.end(); ++it)
                inputs.insert(it.key(), it.value());
            const Result<Values> out = bench.run("fugue/crop-to-mask", inputs);
            if (!out)
                qFatal("Crop to Mask failed: %s", qPrintable(out.error().message));
            return QSize(int(out->value("width").number()), int(out->value("height").number()));
        };
        const QSize plain = crop({});
        QCOMPARE(plain.width() % 16, 0);
        QVERIFY2(plain.width() % 64 != 0 || plain.height() % 64 != 0, "the test's box must not already sit on 64s");
        const QSize stepped = crop({{"model", Value(unet)}});
        QCOMPARE(stepped.width() % 64, 0);
        QCOMPARE(stepped.height() % 64, 0);
        // A multiple of 24 is kept with the model's 64: their common multiple. Past 256 (100 and 64 share 1600) it is the multiple
        // rounded up to the model's step.
        QCOMPARE(crop({{"model", Value(unet)}, {"multiple", Value(24)}}).width() % 192, 0);
        QCOMPARE(crop({{"model", Value(unet)}, {"multiple", Value(100)}}).width() % 128, 0);
        // A model of another family keeps the multiple as asked.
        const QJsonObject z = bench.model("fugue/diffusion-model", "diffusion_models/z.safetensors",
                                          safetensors({{"cap_embedder.1.weight", QJsonArray{3840, 2560}}}));
        QCOMPARE(crop({{"model", Value(z)}}), plain);
    }

    // --- a mask (#173, spec 14.4): VAE Encode keeps it on the latent, the Sampler sends it ---

    // The mask is not sent to the encode (the helper has no use for it there): the latent carries it
    // with the picture, as handles, and the hash of the latent changes with the mask.
    void vaeEncodeCarriesTheMaskAndThePictureOnTheLatent() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 330, 200);
        const MediaHandle mask = maskPicture(bench, "mask.png", 330, 200, QRect(100, 50, 80, 60));
        const QJsonObject model = bench.loaded(bench.zImage());
        const Values inputs{{"model", Value(model)}, {"image", Value(image)}, {"mask", Value(mask)}};
        const Result<JobRequest> request = bench.request(kVaeEncode, inputs);
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QVERIFY(!request->inputs.contains("mask"));
        const Result<Values> out = bench.outputs(
            kVaeEncode, inputs, JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/latent.bin"}}}}, {}});
        QVERIFY(out);
        QVERIFY(out.warnings().isEmpty());
        const QJsonObject meta = out->value("latent").json().toObject().value("meta").toObject();
        QCOMPARE(meta.value("width").toInt(), 336);
        QCOMPARE(meta.value("image").toObject(), image.toJson());
        QCOMPARE(meta.value("mask").toObject(), mask.toJson());
    }

    void aMaskWithNothingPaintedIsMaskEmpty() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 64, 64);
        const Result<JobRequest> request = bench.request(
            kVaeEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"image", Value(image)},
                         {"mask", Value(maskPicture(bench, "mask.png", 64, 64, QRect()))}});
        QVERIFY(!request);
        QCOMPARE(request.error().code, QStringLiteral("mask_empty"));
        QCOMPARE(request.error().input, QStringLiteral("mask"));
    }

    void aMaskOfAnotherSizeThanThePictureIsRefused() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 64, 64);
        const Result<JobRequest> request = bench.request(
            kVaeEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"image", Value(image)},
                         {"mask", Value(maskPicture(bench, "mask.png", 32, 64, QRect(0, 0, 8, 8)))}});
        QVERIFY(!request);
        QCOMPARE(request.error().input, QStringLiteral("mask"));
    }

    void aMaskOfAllWhiteIsTheWarningMaskFull() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 64, 64);
        const Values inputs{{"model", Value(bench.loaded(bench.zImage()))}, {"image", Value(image)},
                            {"mask", Value(maskPicture(bench, "mask.png", 64, 64, QRect(0, 0, 64, 64)))}};
        QVERIFY(bench.request(kVaeEncode, inputs));
        const Result<Values> out = bench.outputs(
            kVaeEncode, inputs, JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/latent.bin"}}}}, {}});
        QVERIFY(out);
        QCOMPARE(out.warnings().size(), qsizetype(1));
        QCOMPARE(out.warnings().first().code, QStringLiteral("mask_full"));
        QCOMPARE(out.warnings().first().severity, Error::Severity::Warning);
    }

    // The Sampler sends the mask as a gray PNG at the latent's size (the picture's, in steps of 16),
    // scaled by the nearest pixel, and the picture; the start latent and the strength as before.
    void theSamplerSendsTheMaskAndThePictureAtTheLatentsSize() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 330, 200);
        const MediaHandle mask = maskPicture(bench, "mask.png", 330, 200, QRect(0, 0, 165, 200));
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> encoded = bench.outputs(
            kVaeEncode, {{"model", Value(model)}, {"image", Value(image)}, {"mask", Value(mask)}},
            JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/latent.bin"}}}}, {}});
        QVERIFY(encoded);
        const Values sampling{{"model", Value(model)},
                              {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                              {"latent", encoded->value("latent")}, {"denoise", Value(0.8)}};
        const Result<JobRequest> request = bench.request(kSampler, sampling);
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("width").toInt(), 336);
        QCOMPARE(request->params.value("strength").toDouble(), 0.8);
        QCOMPARE(request->inputs.value("init_latent").toObject(), (QJsonObject{{"path", bench.workDir() + "/latent.bin"}}));
        const QString sentMask = request->inputs.value("mask").toObject().value("path").toString();
        const vips::VImage gray = vips::VImage::new_from_file(sentMask.toUtf8().constData());
        QCOMPARE(QSize(gray.width(), gray.height()), QSize(336, 208));
        QCOMPARE(gray.bands(), 1);
        QCOMPARE(gray.format(), VIPS_FORMAT_UCHAR);
        QCOMPARE(gray(10, 100)[0], 255.0);
        QCOMPARE(gray(300, 100)[0], 0.0);
        QCOMPARE(gray.min(), 0.0);
        QCOMPARE(gray.max(), 255.0); // nothing between: a hard mask stays hard
        const QString sentImage = request->inputs.value("image").toObject().value("path").toString();
        QCOMPARE(sentImage, image.path()); // the helper scales it to the request's size, as it does the encode's

        // The result is a new picture: it carries no mask.
        const Result<Values> sampled = bench.outputs(
            kSampler, sampling, JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/sampled.bin"}}}}, {}});
        QVERIFY(sampled);
        QCOMPARE(sampled->value("latent").json().toObject().value("meta").toObject(),
                 (QJsonObject{{"width", 336}, {"height", 208}, {"model", model}}));

        // The mask is the file VAE Encode read: another one at its path is an error.
        maskPicture(bench, "mask.png", 330, 200, QRect(0, 0, 10, 10));
        const Result<JobRequest> changed = bench.request(kSampler, sampling);
        QVERIFY(!changed);
        QCOMPARE(changed.error().code, QStringLiteral("file_not_found"));
    }

    // Soft mask (#179, spec 14.4): the option goes to the helper only for a latent with a mask, and the
    // mask's gray reaches it as it is (the helper reads it as a strength).
    void theSamplerSendsTheSoftMaskOptionAndKeepsTheGray() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 64, 64);
        const MediaHandle mask = maskPicture(bench, "mask.png", 64, 64, QRect(0, 0, 32, 64), 128.0);
        const QJsonObject model = bench.loaded(bench.zImage());
        const Result<Values> encoded = bench.outputs(
            kVaeEncode, {{"model", Value(model)}, {"image", Value(image)}, {"mask", Value(mask)}},
            JobResult{QJsonObject{{"latent", QJsonObject{{"path", bench.workDir() + "/latent.bin"}}}}, {}});
        QVERIFY(encoded);
        Values sampling{{"model", Value(model)},
                        {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                        {"latent", encoded->value("latent")}};
        const Result<JobRequest> off = bench.request(kSampler, sampling);
        QVERIFY(off);
        QVERIFY(!off->params.contains("fugue.soft_mask"));
        sampling.insert("soft_mask", Value(true));
        const Result<JobRequest> on = bench.request(kSampler, sampling);
        QVERIFY2(on, on ? "" : qPrintable(on.error().message));
        QCOMPARE(on->params.value("fugue.soft_mask").toBool(), true);
        const vips::VImage gray = vips::VImage::new_from_file(on->inputs.value("mask").toObject().value("path").toString().toUtf8().constData());
        QCOMPARE(gray(10, 10)[0], 128.0);
        QCOMPARE(gray(50, 10)[0], 0.0);

        // No mask on the latent: nothing to read softly, nothing sent.
        const Result<Values> plain = bench.outputs(
            kVaeEncode, {{"model", Value(model)}, {"image", Value(image)}},
            JobResult{QJsonObject{{"latent", QJsonObject{{"path", "/runs/r/latent.bin"}}}}, {}});
        QVERIFY(plain);
        sampling.insert("latent", plain->value("latent"));
        const Result<JobRequest> unmasked = bench.request(kSampler, sampling);
        QVERIFY(unmasked);
        QVERIFY(!unmasked->params.contains("fugue.soft_mask"));
    }

    // Variation seeds (#553): the helper options go out only above strength 0, so a workflow without it is unchanged.
    void theSamplerSendsVariationOptionsOnlyAboveZero() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        Values sampling{{"model", Value(model)},
                        {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                        {"latent", Value(QJsonObject{{"data", "fugue/latent"}, {"empty", true}, {"width", 512}, {"height", 512}})},
                        {"variation_seed", Value(77)}};
        const Result<JobRequest> off = bench.request(kSampler, sampling);
        QVERIFY2(off, off ? "" : qPrintable(off.error().message));
        QVERIFY(!off->params.contains("fugue.variation_strength"));
        QVERIFY(!off->params.contains("fugue.variation_seed"));
        sampling.insert("variation_strength", Value(0.25));
        const Result<JobRequest> on = bench.request(kSampler, sampling);
        QVERIFY2(on, on ? "" : qPrintable(on.error().message));
        QCOMPARE(on->params.value("fugue.variation_strength").toDouble(), 0.25);
        QCOMPARE(on->params.value("fugue.variation_seed").toInteger(), 77);

        // A clip is refused, never quietly sampled without the variation.
        const QJsonObject wan = bench.loaded(bench.wan());
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"frames", Value(49)}});
        QVERIFY(clip);
        const Result<JobRequest> video =
            bench.request(kSampler, {{"model", Value(wan)}, {"conditioning", sampling.value("conditioning")}, {"latent", clip->value("latent")},
                                     {"variation_strength", Value(0.25)}, {"variation_seed", Value(77)}});
        QVERIFY(!video);
        QCOMPARE(video.error().input, QStringLiteral("variation_strength"));
    }

    // Without a mask the Sampler sends what it sent before (the regression guard of #173).
    void theSamplerWithoutAMaskSendsNoMaskAndNoPicture() {
        Bench bench;
        const MediaHandle image = picture(bench, "start.png", 64, 64);
        const QJsonObject model = bench.loaded(bench.zImage());
        const Values encoding{{"model", Value(model)}, {"image", Value(image)}};
        const Result<Values> encoded = bench.outputs(
            kVaeEncode, encoding, JobResult{QJsonObject{{"latent", QJsonObject{{"path", "/runs/r/latent.bin"}}}}, {}});
        QVERIFY(encoded);
        QVERIFY(!encoded->value("latent").json().toObject().value("meta").toObject().contains("mask"));
        QVERIFY(!encoded->value("latent").json().toObject().value("meta").toObject().contains("image"));
        const Result<JobRequest> request =
            bench.request(kSampler, {{"model", Value(model)},
                                     {"conditioning", Value(QJsonObject{{"data", "fugue/conditioning"}, {"path", "/c.bin"}})},
                                     {"latent", encoded->value("latent")}});
        QVERIFY(request);
        QCOMPARE(request->inputs, (QJsonObject{{"conditioning", QJsonObject{{"path", "/c.bin"}}},
                                               {"init_latent", QJsonObject{{"path", "/runs/r/latent.bin"}}}}));
    }

    // --- references (image editing: FLUX.2 Klein, Qwen-Image Edit) ---

    // stable-diffusion.cpp takes the references as the generation option ref_images; each
    // stage of one generation sends the same options, so Text Encode sends them as well.
    void textEncodeSendsItsReferences() {
        Bench bench;
        const MediaHandle png = picture(bench, "first.png", 320, 192);
        const MediaHandle webp = picture(bench, "second.webp", 200, 200, 4);
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"prompt", Value("make it night")},
                                        {"references", Value::list({Value(png), Value(webp)})}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QJsonArray sent = request->params.value("ref_images").toArray();
        QCOMPARE(sent.size(), 2);
        QCOMPARE(sent.at(0).toObject(), (QJsonObject{{"image", png.path()}})); // a PNG goes as it is
        const QString converted = sent.at(1).toObject().value("image").toString();
        QCOMPARE(QFileInfo(converted).absolutePath(), bench.workDir()); // anything else as a PNG
        QCOMPARE(QString::fromLatin1(vips::VImage::new_from_file(converted.toUtf8().constData()).get_string("vips-loader")),
                 QStringLiteral("pngload"));
    }

    void noReferencesSendsNone() {
        Bench bench;
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"prompt", Value("a fox")}});
        QVERIFY(request);
        QVERIFY(!request->params.contains("ref_images"));
    }

    // The references ride the conditioning to the Sampler, as ComfyUI's ReferenceLatent puts
    // them on it; so the conditioning of one prompt with other pictures is another value.
    void theConditioningCarriesItsReferencesToTheSampler() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const MediaHandle first = picture(bench, "first.png", 320, 192);
        const MediaHandle second = picture(bench, "second.jpg", 256, 256);
        const Values inputs{{"model", Value(model)}, {"prompt", Value("put the hat on the fox")},
                            {"references", Value::list({Value(first), Value(second)})}};
        const QString file = bench.workDir() + "/conditioning.bin";
        const Result<Values> out =
            bench.outputs(kTextEncode, inputs, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        const QJsonObject conditioning = out->value("conditioning").json().toObject();
        QCOMPARE(conditioning.value("meta").toObject().value("references").toArray(),
                 (QJsonArray{first.toJson(), second.toJson()}));

        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(320)}, {"height", Value(192)}});
        const Result<JobRequest> sample =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", Value(conditioning)},
                                     {"latent", empty->value("latent")}, {"seed", Value(1)}, {"steps", Value(4)}});
        QVERIFY2(sample, sample ? "" : qPrintable(sample.error().message));
        QCOMPARE(sample->params.value("ref_images").toArray(),
                 (QJsonArray{QJsonObject{{"image", first.path()}}, QJsonObject{{"image", second.path()}}}));
    }

    // Qwen-Image 2.1 matches what the text encoder saw to the reference latent, and the engine's own sizing follows the output's size,
    // which the encode does not know (#950): under "auto" both stages get the pictures at about a megapixel, kept as they are. A
    // text encoder without the vision tower is refused.
    void qwenImage21SizesItsReferencesTheSameInBothStages() {
        Bench bench;
        const auto part = [&](const char *type, const char *file, const QJsonObject &shapes) {
            return bench.model(QString::fromLatin1(type), QString::fromLatin1(file), safetensors(shapes));
        };
        QJsonObject parts{
            {"diffusion_model", part("fugue/diffusion-model", "diffusion_models/qwen21.safetensors",
                                     {{"img_in.weight", QJsonArray{4096, 64}},
                                      {"time_text_embed.timestep_embedder.linear_1.weight", QJsonArray{4096, 256}},
                                      {"txt_in.in_layer.weight", QJsonArray{4096, 4096}}})},
            {"text_encoder", part("fugue/text-encoder", "text_encoders/qwen3vl.safetensors",
                                  {{"model.embed_tokens.weight", QJsonArray{151936, 4096}},
                                   {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}},
                                   {"model.visual.blocks.0.attn.proj.weight", QJsonArray{1152, 1152}}})},
            {"vae", bench.model("fugue/vae", "vae/qwen21.safetensors")}};
        const QJsonObject model = bench.loaded(parts);
        const Values inputs{{"model", Value(model)}, {"prompt", Value("make it night")},
                            {"references", Value::list({Value(picture(bench, "square.png", 1440, 1440)),
                                                        Value(picture(bench, "wide.png", 330, 190, 4))})}};
        const Result<JobRequest> encode = bench.request(kTextEncode, inputs);
        QVERIFY2(encode, encode ? "" : qPrintable(encode.error().message));
        QCOMPARE(encode->params.value("ref_image_args").toString(), QStringLiteral("resize_before_vae=false"));
        const QJsonArray sent = encode->params.value("ref_images").toArray();
        QCOMPARE(sent.size(), 2);
        const QList<QSize> fitted{{1024, 1024}, {1344, 768}};
        for (qsizetype i = 0; i < fitted.size(); ++i) {
            const vips::VImage image = vips::VImage::new_from_file(sent.at(i).toObject().value("image").toString().toUtf8().constData());
            QCOMPARE(QSize(image.width(), image.height()), fitted.at(i));
            QCOMPARE(image.bands(), 3);
        }
        const Result<Values> out = bench.outputs(
            kTextEncode, inputs, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", bench.workDir() + "/c.bin"}}}}, {}});
        QVERIFY(out);
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(768)}, {"height", Value(768)}});
        const Result<JobRequest> sample =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", out->value("conditioning")},
                                     {"latent", empty->value("latent")}, {"seed", Value(1)}, {"steps", Value(4)}});
        QVERIFY2(sample, sample ? "" : qPrintable(sample.error().message));
        QCOMPARE(sample->params.value("ref_image_args"), encode->params.value("ref_image_args"));
        QCOMPARE(sample->params.value("ref_images"), encode->params.value("ref_images"));

        // The key tells a conditioning sized this way from one made before.
        const auto kernel = bench.kernels.provider("fugue/text-encode");
        QVERIFY(!kernel->keyExtraFor(bench.context("fugue/text-encode", inputs)).isEmpty());
        Values exact = inputs;
        exact.insert("reference_size", Value("exact"));
        QVERIFY(kernel->keyExtraFor(bench.context("fugue/text-encode", exact)).isEmpty());

        QCOMPARE(kernel->check(bench.context("fugue/text-encode", inputs)).size(), 0);
        parts.insert("text_encoder", part("fugue/text-encoder", "text_encoders/qwen3-text-only.safetensors",
                                          {{"model.embed_tokens.weight", QJsonArray{151936, 4096}},
                                           {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}}}));
        Values blind = inputs;
        blind.insert("model", Value(bench.loaded(parts)));
        const Result<JobRequest> refused = bench.request(kTextEncode, blind);
        QVERIFY(!refused);
        QCOMPARE(refused.error().code, QStringLiteral("model_mismatch"));
        QVERIFY2(refused.error().message.contains("vision tower"), qPrintable(refused.error().message));
        blind.remove("references"); // text to image needs no tower
        QVERIFY(bench.request(kTextEncode, blind));
    }

    // Reference size: auto leaves the request as it was; exact asks the engine to keep every picture
    // at the graph's size (ref_image_args) in both stages, the Sampler's value coming from the
    // conditioning, so five pictures of different sizes reach the VAE as they are.
    void exactReferencesKeepTheirGraphSizeInBothStages() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const QList<QSize> sizes{{320, 192}, {256, 256}, {192, 320}, {512, 128}, {64, 64}};
        QList<Value> pictures;
        for (qsizetype i = 0; i < sizes.size(); ++i)
            pictures.append(Value(picture(bench, QStringLiteral("ref%1.png").arg(i), sizes.at(i).width(), sizes.at(i).height())));
        const Values base{{"model", Value(model)}, {"prompt", Value("make it night")}, {"references", Value::list(pictures)}};
        const Result<JobRequest> plain = bench.request(kTextEncode, base);
        QVERIFY(plain);
        Values autoSize = base;
        autoSize.insert("reference_size", Value("auto"));
        const Result<JobRequest> chosenAuto = bench.request(kTextEncode, autoSize);
        QVERIFY(chosenAuto);
        QCOMPARE(chosenAuto->params, plain->params); // auto is the request as before
        QVERIFY(!plain->params.contains("ref_image_args"));

        Values exact = base;
        exact.insert("reference_size", Value("exact"));
        const Result<JobRequest> encode = bench.request(kTextEncode, exact);
        QVERIFY(encode);
        QCOMPARE(encode->params.value("ref_image_args").toString(), QStringLiteral("resize_before_vae=false"));
        const QJsonArray sent = encode->params.value("ref_images").toArray();
        QCOMPARE(sent.size(), sizes.size());
        for (qsizetype i = 0; i < sizes.size(); ++i) {
            const vips::VImage image = vips::VImage::new_from_file(sent.at(i).toObject().value("image").toString().toUtf8().constData());
            QCOMPARE(QSize(image.width(), image.height()), sizes.at(i)); // sent as the graph made them
        }

        const QString file = bench.workDir() + "/conditioning.bin";
        const Result<Values> out =
            bench.outputs(kTextEncode, exact, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(320)}, {"height", Value(192)}});
        const Result<JobRequest> sample =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", out->value("conditioning")},
                                     {"latent", empty->value("latent")}, {"seed", Value(1)}, {"steps", Value(4)}});
        QVERIFY(sample);
        QCOMPARE(sample->params.value("ref_image_args"), encode->params.value("ref_image_args"));
        QCOMPARE(sample->params.value("ref_images"), encode->params.value("ref_images"));
    }

    // Edit format: default sends nothing; Moss-Image-Edit sends the engine's moss_edit_format in both
    // stages, the Sampler's value coming from the conditioning.
    void mossImageEditFormatReachesBothStages() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Value picture0(picture(bench, QStringLiteral("edit-ref.png"), 320, 192));
        const Values base{{"model", Value(model)}, {"prompt", Value("make it night")}, {"references", Value::list({picture0})}};
        const Result<JobRequest> plain = bench.request(kTextEncode, base);
        QVERIFY(plain);
        QVERIFY(!plain->params.contains("moss_edit_format"));
        Values chosenDefault = base;
        chosenDefault.insert("edit_format", Value("default"));
        const Result<JobRequest> same = bench.request(kTextEncode, chosenDefault);
        QVERIFY(same);
        QCOMPARE(same->params, plain->params); // default is the request as before

        Values moss = base;
        moss.insert("edit_format", Value("Moss-Image-Edit"));
        const Result<JobRequest> encode = bench.request(kTextEncode, moss);
        QVERIFY(encode);
        QCOMPARE(encode->params.value("moss_edit_format").toString(), QStringLiteral("moss-image-edit"));

        const QString file = bench.workDir() + "/conditioning.bin";
        const Result<Values> out =
            bench.outputs(kTextEncode, moss, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(320)}, {"height", Value(192)}});
        const Result<JobRequest> sample =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", out->value("conditioning")},
                                     {"latent", empty->value("latent")}, {"seed", Value(1)}, {"steps", Value(4)}});
        QVERIFY(sample);
        QCOMPARE(sample->params.value("moss_edit_format"), encode->params.value("moss_edit_format"));

        // With no references there is nothing to lay out: nothing is sent.
        const Result<JobRequest> none = bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("a cat")}, {"edit_format", Value("Moss-Image-Edit")}});
        QVERIFY(none);
        QVERIFY(!none->params.contains("moss_edit_format"));
    }

    // Krea 2 Edit (#718): the format and its settings reach both stages, the Sampler's from the conditioning, with
    // the placements under the engine's names; the defaults are the engine's (boost 1, aligned, 768).
    void krea2EditSettingsReachBothStages() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const Value scene(picture(bench, QStringLiteral("scene.png"), 320, 192));
        const Value person(picture(bench, QStringLiteral("person.png"), 192, 320));
        Values krea{{"model", Value(model)}, {"prompt", Value("place this person at the table")},
                    {"references", Value::list({scene, person})}, {"edit_format", Value("Krea 2 Edit")}};
        const Result<JobRequest> defaults = bench.request(kTextEncode, krea);
        QVERIFY2(defaults, defaults ? "" : qPrintable(defaults.error().message));
        QCOMPARE(defaults->params.value("krea2_edit_format").toString(), QStringLiteral("krea2edit"));
        // The encode's text conditioning does not read the boosts or placements: only the Sampler is sent them.
        for (const char *key : {"krea2_ref_boost", "krea2_ref_position", "krea2_ref_boost_a", "krea2_ref_position_a"})
            QVERIFY(!defaults->params.contains(QLatin1String(key)));
        QCOMPARE(defaults->params.value("krea2_grounding_px").toInt(), 768);
        QVERIFY(!defaults->params.contains("moss_edit_format"));

        krea.insert("ref_boost", Value(2.5));
        krea.insert("ref_position", Value("bag of features"));
        krea.insert("scene_boost", Value(0.5));
        krea.insert("scene_position", Value("beside"));
        krea.insert("vision_size", Value(512));
        const Result<JobRequest> encode = bench.request(kTextEncode, krea);
        QVERIFY(encode);
        QCOMPARE(encode->params.value("krea2_grounding_px").toInt(), 512);
        QVERIFY(!encode->params.contains("krea2_ref_boost"));
        QVERIFY(!encode->params.contains("krea2_ref_position_a"));

        const QString file = bench.workDir() + "/conditioning.bin";
        const Result<Values> out =
            bench.outputs(kTextEncode, krea, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", file}}}}, {}});
        QVERIFY(out);
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(320)}, {"height", Value(192)}});
        const Result<JobRequest> sample =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", out->value("conditioning")},
                                     {"latent", empty->value("latent")}, {"seed", Value(1)}, {"steps", Value(4)}});
        QVERIFY(sample);
        for (const char *key : {"krea2_edit_format", "krea2_grounding_px"})
            QCOMPARE(sample->params.value(QLatin1String(key)), encode->params.value(QLatin1String(key)));
        QCOMPARE(sample->params.value("krea2_ref_boost").toDouble(), 2.5);
        QCOMPARE(sample->params.value("krea2_ref_position").toString(), QStringLiteral("bag"));
        QCOMPARE(sample->params.value("krea2_ref_boost_a").toDouble(), 0.5);
        QCOMPARE(sample->params.value("krea2_ref_position_a").toString(), QStringLiteral("beside"));
    }

    // A reference whose file is gone or changed since Text Encode ran (a cached conditioning
    // outlives it) is said as such, not sent to the helper.
    void aReferenceThatChangedSinceTheEncodeIsAnError() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.zImage());
        const MediaHandle first = picture(bench, "first.png", 320, 192);
        const Result<Values> out = bench.outputs(
            kTextEncode, {{"model", Value(model)}, {"prompt", Value("x")}, {"references", Value::list({Value(first)})}},
            JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", bench.workDir() + "/conditioning.bin"}}}}, {}});
        const Result<Values> empty = bench.run(kEmptyLatent, {{"width", Value(320)}, {"height", Value(192)}});
        const Values inputs{{"model", Value(model)}, {"conditioning", out->value("conditioning")}, {"latent", empty->value("latent")}};
        picture(bench, "first.png", 320, 192, 4); // other content at the same path
        const Result<JobRequest> changed = bench.request(kSampler, inputs);
        QVERIFY(!changed);
        QCOMPARE(changed.error().code, QStringLiteral("file_not_found"));
        QCOMPARE(changed.error().input, QStringLiteral("conditioning"));
        QFile::remove(first.path());
        QVERIFY(!bench.request(kSampler, inputs));
    }

    // A JPEG that is turned by its EXIF orientation goes to the helper upright, as a PNG: stb_image
    // does not read the orientation.
    void aTurnedJpegGoesUpright() {
        Bench bench;
        initVips();
        const QString jpeg = bench.dir.filePath("turned.jpg");
        vips::VImage image = (vips::VImage::black(320, 192, vips::VImage::option()->set("bands", 3)) + 90).cast(VIPS_FORMAT_UCHAR);
        image = image.copy();
        image.set("orientation", 6); // turned 90 degrees
        image.jpegsave(jpeg.toUtf8().constData());
        const Result<MediaHandle> handle = MediaHandle::probe(MediaType::Image, jpeg, bench.hashes);
        QVERIFY(handle);
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(bench.zImage()))}, {"prompt", Value("x")},
                                        {"references", Value::list({Value(handle.value())})}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        const QString sent = request->params.value("ref_images").toArray().first().toObject().value("image").toString();
        QVERIFY(sent != jpeg);
        const vips::VImage upright = vips::VImage::new_from_file(sent.toUtf8().constData());
        QCOMPARE(QSize(upright.width(), upright.height()), QSize(192, 320));
    }

    // --- image to video (#130): a first frame, encoded for the clip's size and length ---

    // The first frame is cut to the clip's size and goes as the encode's image; the clip's own
    // size, length and rate are the generation options, as every stage of the generation sends them.
    void textEncodeSendsAFirstFrameAtTheClipsSize() {
        Bench bench;
        const MediaHandle frame = picture(bench, "start.png", 400, 300);
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)},
                                                                  {"frames", Value(33)}, {"fps", Value(16)}});
        QVERIFY(clip);
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("a fox runs")},
                                        {"first_frame", Value(frame)}, {"clip", clip->value("latent")}});
        QVERIFY2(request, request ? "" : qPrintable(request.error().message));
        QCOMPARE(request->params.value("width").toInt(), 320);
        QCOMPARE(request->params.value("height").toInt(), 192);
        QCOMPARE(request->params.value("video_frames").toInt(), 33);
        QCOMPARE(request->params.value("fps").toInt(), 16);
        const QString sent = request->inputs.value("image").toObject().value("path").toString();
        QCOMPARE(QFileInfo(sent).absolutePath(), bench.workDir());
        const vips::VImage png = vips::VImage::new_from_file(sent.toUtf8().constData());
        QCOMPARE(QSize(png.width(), png.height()), QSize(320, 192));
    }

    void textToVideoEncodesWithoutAFirstFrame() {
        Bench bench;
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {});
        const Result<JobRequest> request =
            bench.request(kTextEncode, {{"model", Value(bench.loaded(bench.wan()))}, {"prompt", Value("a fox runs")},
                                        {"clip", clip->value("latent")}});
        QVERIFY(request);
        QVERIFY(!request->inputs.contains("image"));
        // With Clip linked the encode always sends the clip's options, so every stage of a generation takes the same ones.
        QCOMPARE(request->params.value("video_frames").toInt(), 33);
        QCOMPARE(request->params.value("width").toInt(), 832);
        QCOMPARE(request->params.value("fps").toInt(), 16);
    }

    void aFirstFrameNeedsAVideoClip() {
        Bench bench;
        const MediaHandle frame = picture(bench, "start.png", 320, 192);
        const QJsonObject model = bench.loaded(bench.wan());
        const Result<JobRequest> none =
            bench.request(kTextEncode, {{"model", Value(model)}, {"prompt", Value("x")}, {"first_frame", Value(frame)}});
        QVERIFY(!none);
        QCOMPARE(none.error().input, QStringLiteral("clip"));
        const Result<Values> image = bench.run(kEmptyLatent, {});
        const Result<JobRequest> asImage = bench.request(
            kTextEncode, {{"model", Value(model)}, {"prompt", Value("x")}, {"first_frame", Value(frame)}, {"clip", image->value("latent")}});
        QVERIFY(!asImage);
        QCOMPARE(asImage.error().input, QStringLiteral("clip"));
        QVERIFY(asImage.error().hint.contains("Empty Video Latent"));
    }

    // The frame rides the conditioning to the Sampler (Wan 2.2 TI2V samples from it), which sends the
    // same picture at the same size; a latent of another clip is said so, not sampled.
    void theConditioningCarriesTheFirstFrameToTheSampler() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const MediaHandle frame = picture(bench, "start.png", 400, 300);
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)},
                                                                  {"frames", Value(33)}, {"fps", Value(16)}});
        const Values inputs{{"model", Value(model)}, {"prompt", Value("a fox runs")}, {"first_frame", Value(frame)},
                            {"clip", clip->value("latent")}};
        const Result<Values> out = bench.outputs(
            kTextEncode, inputs, JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", bench.workDir() + "/conditioning.bin"}}}}, {}});
        QVERIFY(out);
        const QJsonObject meta = out->value("conditioning").json().toObject().value("meta").toObject();
        QCOMPARE(meta.value("first_frame").toObject(), frame.toJson());
        QCOMPARE(meta.value("clip").toObject().value("frames").toInt(), 33);

        const Values sampling{{"model", Value(model)}, {"conditioning", out->value("conditioning")}, {"latent", clip->value("latent")},
                              {"seed", Value(1)}, {"steps", Value(4)}};
        const Result<JobRequest> sample = bench.request(kSampler, sampling);
        QVERIFY2(sample, sample ? "" : qPrintable(sample.error().message));
        const QString sent = sample->inputs.value("image").toObject().value("path").toString();
        QCOMPARE(QFileInfo(sent).absolutePath(), bench.workDir());
        const vips::VImage png = vips::VImage::new_from_file(sent.toUtf8().constData());
        QCOMPARE(QSize(png.width(), png.height()), QSize(320, 192));

        const Result<Values> other = bench.run(kEmptyVideoLatent, {{"width", Value(320)}, {"height", Value(192)}, {"frames", Value(81)}});
        Values wrong = sampling;
        wrong.insert("latent", other->value("latent"));
        const Result<JobRequest> mismatch = bench.request(kSampler, wrong);
        QVERIFY(!mismatch);
        QCOMPARE(mismatch.error().input, QStringLiteral("latent"));
        QVERIFY(mismatch.error().message.contains("33 frames"));

        picture(bench, "start.png", 400, 300, 4); // another picture at the same path
        const Result<JobRequest> changed = bench.request(kSampler, sampling);
        QVERIFY(!changed);
        QCOMPARE(changed.error().code, QStringLiteral("file_not_found"));
    }

    void aTextToVideoConditioningSendsNoFirstFrame() {
        Bench bench;
        const QJsonObject model = bench.loaded(bench.wan());
        const Result<Values> clip = bench.run(kEmptyVideoLatent, {});
        const Result<Values> out = bench.outputs(
            kTextEncode, {{"model", Value(model)}, {"prompt", Value("x")}},
            JobResult{QJsonObject{{"conditioning", QJsonObject{{"path", bench.workDir() + "/conditioning.bin"}}}}, {}});
        const Result<JobRequest> sample =
            bench.request(kSampler, {{"model", Value(model)}, {"conditioning", out->value("conditioning")},
                                     {"latent", clip->value("latent")}, {"seed", Value(1)}, {"steps", Value(4)}});
        QVERIFY(sample);
        QVERIFY(!sample->inputs.contains("image"));
    }

    // --- end to end: the shipped binary, the fake helper (no inference here) ---

    // Text to image in stages, run by the helper Fugue starts itself (no providers.json: the
    // defaults end with it, 8.2). A new seed samples and decodes again, but the prompt's
    // conditioning comes from the cache (2.6).
    void aTextToImageGraphRunsInStagesOnTheHelper() {
        Bench bench;
        const QJsonObject parts = bench.zImage();
        const auto node = [](const QString &type, const QJsonObject &inputs) {
            return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
        };
        const auto from = [](const QString &output) { return QJsonObject{{"from", output}}; };
        const QJsonObject nodes{
            {"models", node(kLoadModels, parts)},
            {"encode", node(kTextEncode, {{"model", from("models.model")}, {"prompt", "a red fox in snow"}})},
            {"size", node(kEmptyLatent, {{"width", 512}, {"height", 512}})},
            {"sample", node(kSampler, {{"model", from("models.model")},
                                       {"conditioning", from("encode.conditioning")},
                                       {"latent", from("size.latent")},
                                       {"seed", 1},
                                       {"steps", 4}})},
            {"decode", node(kVaeDecode, {{"latent", from("sample.latent")}})}};
        const QString flow = bench.dir.filePath("flow.fugue");
        writeFile(flow, QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}})
                            .toJson(QJsonDocument::Compact));
        const QString log = bench.dir.filePath("helper.log");

        const QList<QJsonObject> first = fugue(bench, log, {"run", flow, "--to", "decode", "--wait", "--json"});
        QVERIFY(!first.isEmpty());
        QCOMPARE(first.last().value("event").toString(), QStringLiteral("run.done"));
        QCOMPARE(first.last().value("status").toString(), QStringLiteral("ok"));
        QCOMPARE(jobs(log), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        const QJsonObject decoded = doneOutputs(first, "decode").value("image").toObject();
        QCOMPARE(decoded.value("width").toInt(), 1);
        QVERIFY(decoded.value("hash").toString().startsWith("sha256:"));

        QFile::remove(log);
        const QList<QJsonObject> again =
            fugue(bench, log, {"run", flow, "--to", "decode", "--set", "sample.seed=2", "--wait", "--json"});
        QVERIFY(!again.isEmpty());
        QCOMPARE(again.last().value("status").toString(), QStringLiteral("ok"));
        QCOMPARE(jobs(log), (QStringList{"latent.sample", "latent.decode"})); // the conditioning was kept
    }

private:
    // The shipped binary with the fake helper as this machine's helper; its events.
    static QList<QJsonObject> fugue(const Bench &bench, const QString &log, const QStringList &args) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *name : {"QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "FUGUE_NODE_MANIFESTS"})
            env.remove(QString::fromLatin1(name));
        // Its own cache and runs (ctest keeps one home per test across runs); the models stay
        // in the data folder Bench wrote them to.
        env.insert("XDG_CACHE_HOME", bench.dir.filePath("cache"));
        env.insert("XDG_STATE_HOME", bench.dir.filePath("state"));
        env.insert("FUGUE_HELPER", fugueFakeHelper());
        env.insert("FAKE_HELPER_LOG", log);
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(bench.dir.path()); // inside the write roots (13.6)
        process.start(fugueBinary(), args);
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
            qWarning("fugue timed out: %s", qPrintable(args.join(' ')));
            return {};
        }
        const QByteArray out = process.readAllStandardOutput();
        if (process.exitCode() != 0)
            qWarning("fugue %s: %s %s", qPrintable(args.join(' ')), out.constData(),
                     process.readAllStandardError().constData());
        QList<QJsonObject> events;
        for (const QByteArray &line : out.trimmed().split('\n'))
            events.append(QJsonDocument::fromJson(line).object());
        return events;
    }

    // The capabilities of the jobs the helper ran, in order.
    static QStringList jobs(const QString &log) {
        QStringList ran;
        for (const QString &line : QString::fromUtf8(readFile(log)).split('\n', Qt::SkipEmptyParts))
            if (line.startsWith(QLatin1String("job ")))
                ran << line.mid(4);
        return ran;
    }

    static QJsonObject doneOutputs(const QList<QJsonObject> &events, const QString &node) {
        for (const QJsonObject &event : events)
            if (event.value("event").toString() == QLatin1String("node.done") && event.value("node").toString() == node)
                return event.value("outputs").toObject();
        return {};
    }
};

QTEST_GUILESS_MAIN(TestComponentNodes)
#include "test_component_nodes.moc"
