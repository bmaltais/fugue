// Download on run for a workflow set to Run on a pod, with the real node types and kernels (#765's follow-up): which stage reads which
// model file where (modelReaders), what the pod needs (hostModelNeeds), and the plan the run service offers (planHostDownloads).
// Seam: checkGraph and the run_targets.h functions over a fake provider that describes itself as the pod's helper does; no network, no disk
// beyond a temporary folder.

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/fake_provider.h"
#include "engine/file_hashes.h"
#include "engine/host_downloads.h"
#include "engine/hash.h"
#include "engine/model_use.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "engine/run_targets.h"
#include "engine/scheduler.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

const QString pod = QStringLiteral("RunPod");
const QString ownQwen = "sha256:" + QString(64, QLatin1Char('a'));
const QString ownFlux = "sha256:" + QString(64, QLatin1Char('b'));

// What the pod's helper says (helper/src/main.cpp, describe): every stage capability, a ready model with no handle for each (the files go
// in the job), and no shared filesystem.
Description podHelper() {
    Description made;
    made.engine = QStringLiteral("sdcpp");
    made.sharesFilesystem = false;
    for (const char *capability : {"text.encode", "latent.sample", "latent.decode", "latent.encode", "image.upscale", "image.restore"}) {
        OfferedModel model;
        model.status = ModelStatus::Ready;
        made.capabilities << CapabilityOffer{QString::fromLatin1(capability), {model}};
    }
    return made;
}

struct Rig {
    QTemporaryDir dir;
    Registry registry;
    Kernels kernels;
    std::unique_ptr<FileHashes> hashes;
    std::unique_ptr<ResultCache> cache;
    std::shared_ptr<FakeProvider> helper = std::make_shared<FakeProvider>(podHelper());

    Rig() {
        nodes::addBuiltinNodeTypes(registry);
        nodes::addBuiltinKernels(kernels);
        hashes = std::make_unique<FileHashes>(dir.filePath("hashes.json"));
        cache = std::make_unique<ResultCache>(dir.filePath("results"));
        ProviderInstance instance;
        instance.name = pod;
        instance.type = QStringLiteral("runpod");
        instance.address = QStringLiteral("https://pod.example.invalid:8787"); // the pod is up
        if (hasErrors(registry.setProviders({ProviderEntry{instance, helper}})))
            qFatal("the pod does not register");
    }

    RunEnvironment environment() {
        RunEnvironment env;
        env.registry = &registry;
        env.kernels = &kernels;
        env.cache = cache.get();
        env.hashes = hashes.get();
        return env;
    }
};

QJsonObject templateJson(const QString &name) {
    QFile file(fugue_test::sourceDir() + QStringLiteral("/templates/%1/workflow.fugue").arg(name));
    if (!file.open(QIODevice::ReadOnly))
        qFatal("no template %s", qPrintable(name));
    return QJsonDocument::fromJson(file.readAll()).object();
}

Document loaded(const QJsonObject &json) {
    const Result<Document> document = Document::load(QJsonDocument(json).toJson());
    if (!document)
        qFatal("the template does not load");
    return *document;
}

// The FLUX.2 Klein 4B template as the owner opened it: Run on the pod, with their two files swapped in (withUses, the open flow's); with
// `localEncode` its Text Encode is set to this computer. `flux`: the diffusion model's handle instead of the owner's own.
Document ownersKlein(bool localEncode = false, const QJsonObject &flux = {}) {
    QJsonObject json = templateJson(QStringLiteral("flux2-klein-4b"));
    QJsonObject graph = json.value("graph").toObject();
    graph.insert("run_on", pod);
    if (localEncode) {
        QJsonObject nodes = graph.value("nodes").toObject();
        QJsonObject encode = nodes.value("encode").toObject();
        encode.insert("provider", "local");
        nodes.insert("encode", encode);
        graph.insert("nodes", nodes);
    }
    json.insert("graph", graph);
    const Document document = loaded(json);
    Uses uses;
    for (const QJsonValue value : document.models()) {
        const QJsonObject handle = value.toObject();
        const QString name = handle.value("name").toString();
        if (name == QLatin1String("qwen3/Qwen3-4B-Q8_0.gguf"))
            uses.insert(handle.value("hash").toString(), {{"resource", handle.value("resource")}, {"hash", ownQwen}, {"name", "Qwen3-4B-Q8_0.gguf"}});
        else if (name == QLatin1String("flux-2-klein-4b-fp8.safetensors"))
            uses.insert(handle.value("hash").toString(), !flux.isEmpty() ? flux : QJsonObject{{"resource", handle.value("resource")}, {"hash", ownFlux}, {"name", "flux-2-klein-4b.safetensors"}});
    }
    return withUses(document, uses);
}

// The Krea 2 Turbo style-reference template with only its Sampler set to the pod (no Run on): the rest, its Apply LoRA and Text Encode
// among them, runs here.
Document kreaSamplerOnPod() {
    QJsonObject json = templateJson(QStringLiteral("krea2-turbo-style-reference"));
    QJsonObject groups = json.value("groups").toObject();
    QJsonObject group = groups.value("local/krea2-style-reference").toObject();
    QJsonObject nodes = group.value("nodes").toObject();
    QJsonObject sample = nodes.value("sample").toObject();
    sample.insert("provider", pod);
    nodes.insert("sample", sample);
    group.insert("nodes", nodes);
    groups.insert("local/krea2-style-reference", group);
    json.insert("groups", groups);
    return loaded(json);
}

CompiledGraph compiled(const Document &document, const Registry &registry) {
    const Compilation made = compile(document, registry);
    if (!made.ok())
        qFatal("the workflow does not compile");
    return *made;
}

// What the run service does before a run (run_service.cpp, askRemote): the check, the needs the pod lacks (it has nothing), and the plan.
struct Planned {
    GraphCheck check;
    QMap<QString, QStringList> readers;
    QList<HostModelNeed> needs;
    Errors refused;
    HostDownloadPlan plan;
};

Planned plan(Rig &rig, const Document &document, const QString &templateName, bool withCatalog = false) {
    Planned made;
    const CompiledGraph graph = compiled(document, rig.registry);
    RunOptions options; // the template's own folder: Load Image finds its inputs/ there; none, and it fails
    if (!templateName.isEmpty())
        options.workflow = fugue_test::sourceDir() + QStringLiteral("/templates/%1/workflow.fugue").arg(templateName);
    made.check = checkGraph(graph, rig.environment(), options);
    made.readers = modelReaders(graph, rig.registry, made.check.pins, made.check.states);
    made.needs = hostModelNeeds(graph, rig.registry, made.check.pins);
    QList<HostModelNeed> lacking;
    made.refused = preRunRefusals(graph, made.check, rig.registry, {}, [](const QString &, const QJsonObject &) { return HostHas::Lacks; }, {},
                                  nullptr, nullptr, &lacking);
    SourceLookup lookup;
    lookup.known = withCatalog ? knownModelSources(&rig.registry) : QList<KnownSource>{};
    lookup.documentModels = document.recordedModels();
    lookup.hostFolder = [](const QString &) { return QStringLiteral("models"); };
    lookup.readers = made.readers;
    made.plan = planHostDownloads(lacking, lookup);
    return made;
}

// The models of `needs` for one node, by name.
QStringList namesFor(const QList<HostModelNeed> &needs, const QString &node) {
    QStringList names;
    for (const HostModelNeed &need : needs)
        if (need.node == node)
            names << need.model;
    names.sort();
    return names;
}

QStringList itemNames(const HostDownloadPlan &plan) {
    QStringList names;
    for (const HostDownload &item : plan.items)
        names << item.model;
    names.sort();
    return names;
}

// A safetensors file's header with these tensor shapes and no data: what the model's shape is read from (model_shape.h).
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

// A model file in Fugue's own models folder (the test's own home) and its handle.
QJsonObject modelHere(const QString &resource, const QString &file, const QByteArray &bytes) {
    const QString path = dataDir() + QStringLiteral("/models/") + file;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate) || out.write(bytes) != bytes.size())
        qFatal("cannot write %s", qPrintable(path));
    return QJsonObject{{"resource", resource}, {"hash", sha256(bytes)}, {"name", QFileInfo(file).fileName()}};
}

// Load Models with these parts and a Text Encode of its model placed on the pod: the text encoder's stage reads the tokenizer there.
Document loadedAndEncodedOnThePod(const QJsonObject &parts) {
    QJsonObject nodes;
    nodes.insert("models", QJsonObject{{"type", "fugue/load-models"}, {"version", "1.5.0"}, {"inputs", parts}});
    nodes.insert("encode", QJsonObject{{"type", "fugue/text-encode"},
                                       {"version", "1.0.0"},
                                       {"provider", pod},
                                       {"inputs", QJsonObject{{"model", QJsonObject{{"from", "models.model"}}}, {"prompt", "a poster"}}}});
    // Something to run for: a sample and a decode, here, to a preview, so the text encode is a stage of the run.
    nodes.insert("size", QJsonObject{{"type", "fugue/empty-latent"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"width", 1024}, {"height", 1024}}}});
    nodes.insert("sample", QJsonObject{{"type", "fugue/sampler"},
                                       {"version", "1.0.0"},
                                       {"inputs", QJsonObject{{"model", QJsonObject{{"from", "models.model"}}},
                                                              {"conditioning", QJsonObject{{"from", "encode.conditioning"}}},
                                                              {"latent", QJsonObject{{"from", "size.latent"}}},
                                                              {"steps", 4}}}});
    nodes.insert("decode", QJsonObject{{"type", "fugue/vae-decode"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"latent", QJsonObject{{"from", "sample.latent"}}}}}});
    nodes.insert("preview", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "decode.image"}}}}}});
    return loaded(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}});
}

const QByteArray mingDiffusionModel = safetensors({{"cap_embedder.0.weight", QJsonArray{2560}},
                                                   {"cap_embedder.1.weight", QJsonArray{3840, 2560}},
                                                   {"noise_refiner.0.attention_norm1.weight", QJsonArray{3840}},
                                                   {"x_embedder.weight", QJsonArray{3840, 64}}});
const QByteArray mossDiffusionModel = safetensors({{"video_embedder.weight", QJsonArray{3072, 128}},
                                                   {"shared_block_modulation.weight", QJsonArray{18432, 3072}},
                                                   {"text_embedder.proj.weight", QJsonArray{3072, 4096}}});

} // namespace

class TestRunOnDownloads : public QObject {
    Q_OBJECT

private slots:
    // The owner's case: every stage follows Run on to the pod, so each file has one reader's host, the pod, and the two swapped files are
    // offered as the workflow's own (fp8 FLUX.2 Klein, qwen3/Qwen3-4B), the VAE as it is. The text encoder is the encode's need only.
    void theOwnersSwappedTemplateOnAPodOffersTheWorkflowsOwnFiles() {
        Rig rig;
        const Planned made = plan(rig, ownersKlein(), QStringLiteral("flux2-klein-4b"));
        QCOMPARE(made.check.pins, (QMap<QString, QString>{{"decode", pod}, {"encode", pod}, {"sample", pod}}));
        for (const QString &hash : {ownQwen, ownFlux})
            QCOMPARE(made.readers.value(hash), QStringList{pod});
        QVERIFY2(made.refused.isEmpty(), qPrintable(made.refused.isEmpty() ? QString() : made.refused.first().message));
        QCOMPARE(namesFor(made.needs, "encode"), (QStringList{"Qwen3-4B-Q8_0.gguf", "flux-2-klein-4b.safetensors", "flux2-vae.safetensors"}));
        QCOMPARE(namesFor(made.needs, "sample"), (QStringList{"flux-2-klein-4b.safetensors", "flux2-vae.safetensors"}));
        QCOMPARE(namesFor(made.needs, "decode"), (QStringList{"flux-2-klein-4b.safetensors", "flux2-vae.safetensors"}));
        QVERIFY2(made.plan.allDownloadable(), qPrintable(made.plan.lines().join('\n')));
        QCOMPARE(itemNames(made.plan), (QStringList{"flux-2-klein-4b-fp8.safetensors", "flux2-vae.safetensors", "qwen3/Qwen3-4B-Q8_0.gguf"}));
    }

    // A file a stage here and a stage on the pod both read is still refused: with Text Encode on this computer, it reads the swapped FLUX.2
    // file here (the engine reads the diffusion model's header for every stage), and the Sampler and VAE Decode read it on the pod. The text
    // encoder is read here only: the pod is not asked for it.
    void aFileReadHereAndOnThePodIsNotReplaced() {
        Rig rig;
        const Planned made = plan(rig, ownersKlein(true), QStringLiteral("flux2-klein-4b"));
        QStringList fluxReaders = made.readers.value(ownFlux);
        fluxReaders.sort();
        QCOMPARE(fluxReaders, (QStringList{QString(), pod}));
        QCOMPARE(made.readers.value(ownQwen), QStringList{QString()});
        QVERIFY(namesFor(made.needs, "encode").isEmpty());
        QCOMPARE(itemNames(made.plan), (QStringList{"flux-2-klein-4b.safetensors", "flux2-vae.safetensors"}));
        for (const HostDownload &item : made.plan.items) // the VAE is the workflow's own: downloaded as it is, nothing replaced
            QCOMPARE(item.why.contains(QLatin1String("also uses")), item.model == QLatin1String("flux-2-klein-4b.safetensors"));
        QVERIFY(!made.plan.allDownloadable());
    }

    // The owner's second case: only the Sampler on the pod. It reads the diffusion model, the VAE (the latent's shape) and the style LoRA
    // (applied in sampling); the text encoder is Text Encode's, which runs here. So the pod is asked for three files, not the bundle's four.
    void aSamplerAloneOnThePodNeedsOnlyWhatItReads() {
        Rig rig;
        const Planned made = plan(rig, kreaSamplerOnPod(), QStringLiteral("krea2-turbo-style-reference"));
        QCOMPARE(made.check.pins, (QMap<QString, QString>{{"style/sample", pod}}));
        QVERIFY2(made.refused.isEmpty(), qPrintable(made.refused.isEmpty() ? QString() : made.refused.first().message));
        const QStringList read{"krea2_style_reference.safetensors", "krea2_turbo_int8_convrot.safetensors", "qwen_image_vae.safetensors"};
        QCOMPARE(namesFor(made.needs, "style/sample"), read);
        QCOMPARE(made.needs.size(), 3);
        QVERIFY2(made.plan.allDownloadable(), qPrintable(made.plan.lines().join('\n')));
        QCOMPARE(itemNames(made.plan), read);
    }

    // A Qwen-Image edit's Sampler on the pod reads the text encoder too: with references the engine opens its header there to ask whether
    // it has a vision tower (stage_reads.h). So the pod is asked for it, and the helper never gets a stand-in it would open.
    void anEditSamplerOfQwenImageReadsItsTextEncoder() {
        Rig rig;
        QJsonObject json = templateJson(QStringLiteral("camera-angles"));
        QJsonObject graph = json.value("graph").toObject();
        QJsonObject nodes = graph.value("nodes").toObject();
        QJsonObject sample = nodes.value("sample_back").toObject();
        sample.insert("provider", pod);
        nodes.insert("sample_back", sample);
        graph.insert("nodes", nodes);
        json.insert("graph", graph);
        const Planned made = plan(rig, loaded(json), QStringLiteral("camera-angles"));
        QCOMPARE(made.check.pins, (QMap<QString, QString>{{"sample_back", pod}}));
        QVERIFY(namesFor(made.needs, "sample_back").contains("qwen_2.5_vl_7b_fp8_scaled.safetensors"));
    }

    // The family is read from a file's name here and from its header in the helper. A Qwen-Image file whose name also matches an earlier
    // rule (here Krea 2) is still one whose edit sample reads the text encoder, so the pod is asked for it: else the job fails with
    // model_missing after the other downloads.
    void aQwenImageFileNamedLikeAnotherFamilyStillReadsItsTextEncoder() {
        Rig rig;
        QString text = QString::fromUtf8(QJsonDocument(templateJson(QStringLiteral("camera-angles"))).toJson());
        text.replace(QStringLiteral("qwen-image-edit-2511-Q4_K_M.gguf"), QStringLiteral("qwen-image-edit-krea2-Q4_K_M.gguf"));
        QJsonObject json = QJsonDocument::fromJson(text.toUtf8()).object();
        QJsonObject graph = json.value("graph").toObject();
        QJsonObject nodes = graph.value("nodes").toObject();
        QJsonObject sample = nodes.value("sample_back").toObject();
        sample.insert("provider", pod);
        nodes.insert("sample_back", sample);
        graph.insert("nodes", nodes);
        json.insert("graph", graph);
        const Planned made = plan(rig, loaded(json), QStringLiteral("camera-angles"));
        QVERIFY(namesFor(made.needs, "sample_back").contains("qwen-image-edit-krea2-Q4_K_M.gguf"));
        QVERIFY(namesFor(made.needs, "sample_back").contains("qwen_2.5_vl_7b_fp8_scaled.safetensors"));
    }

    // A stage the check says fails reads nothing on the pod either: preRunRefusals does not ask for what only it reads (as modelReaders).
    void aFailingStageIsNotAskedForFilesOnThePod() {
        Rig rig;
        const Document document = kreaSamplerOnPod();
        const CompiledGraph graph = compiled(document, rig.registry);
        RunOptions options;
        options.workflow = fugue_test::sourceDir() + QStringLiteral("/templates/krea2-turbo-style-reference/workflow.fugue");
        GraphCheck check = checkGraph(graph, rig.environment(), options);
        const auto hasNot = [](const QString &, const QJsonObject &) { return HostHas::Lacks; };
        QList<HostModelNeed> lacking;
        preRunRefusals(graph, check, rig.registry, {}, hasNot, {}, nullptr, nullptr, &lacking);
        QVERIFY(!lacking.isEmpty()); // the Sampler would run: it needs its files
        check.states.insert("style/sample", NodeState::Error);
        lacking.clear();
        preRunRefusals(graph, check, rig.registry, {}, hasNot, {}, nullptr, nullptr, &lacking);
        QVERIFY(lacking.isEmpty());
    }

    // The CLI's source lookup keeps the hash of a file it read (#762): the next run finds it in the store instead of reading the file again.
    void theCliSourceLookupSavesTheHashesItMade() {
        Rig rig;
        QTemporaryDir dir;
        QFile file(dir.filePath("m.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(4096, 'x'));
        file.close();
        QFile::remove(FileHashes::defaultPath()); // the test's own home, not the real one
        const SourceLookup lookup = defaultSourceLookup(&rig.registry, {});
        const QString hash = lookup.localHash(file.fileName());
        QVERIFY(!hash.isEmpty());
        QVERIFY(QFile::exists(FileHashes::defaultPath()));
        QCOMPARE(FileHashes(FileHashes::defaultPath()).hash(file.fileName()), hash);
    }

    // Load Models adds a model's companion tokenizer only when it runs, so the graph's own inputs never list it: a host that lacked it
    // failed at the job (Ming-Image's, MOSS Image's). The text encode on the pod reads it, so it is among what the pod needs, and download on
    // run offers to fetch it from the catalog's source. A model that reads none is asked for none.
    void theCompanionTokenizerOfAMingOrMossModelIsAmongWhatThePodNeeds() {
        struct Case {
            QByteArray diffusionModel, encoder, vae;
            QString tokenizer; // its file in the catalog, "" for a model that reads none
        };
        const QByteArray ling = safetensors({{"thinker.embed_tokens.weight", QJsonArray{157184, 2048}},
                                             {"thinker.layers.0.attention.dense.weight", QJsonArray{2048, 2048}},
                                             {"connector.layers.0.self_attn.q_proj.weight", QJsonArray{1536, 1536}},
                                             {"proj_out.weight", QJsonArray{2560, 1536}}});
        const QByteArray qwen35 = safetensors({{"model.language_model.embed_tokens.weight", QJsonArray{248320, 4096}},
                                               {"model.language_model.layers.0.linear_attn.A_log", QJsonArray{32}}});
        const QByteArray qwen3 = safetensors({{"model.embed_tokens.weight", QJsonArray{151936, 2560}},
                                              {"model.layers.0.self_attn.q_norm.weight", QJsonArray{128}}});
        const QByteArray zImage = safetensors({{"cap_embedder.1.weight", QJsonArray{3840, 2560}}, {"x_embedder.weight", QJsonArray{3840, 64}}});
        const QList<Case> cases{
            {mingDiffusionModel, ling,
             safetensors({{"decoder.conv1.weight", QJsonArray{384, 16, 3, 3, 3}}, {"decoder.head.2.weight", QJsonArray{4, 96, 3, 3, 3}}}),
             "ming_image_ling_tokenizer.json"},
            {mossDiffusionModel, qwen35, safetensors({{"decoder.conv_in.weight", QJsonArray{512, 32, 3, 3}}}), "qwen3.5_tokenizer.json"},
            {zImage, qwen3, safetensors({{"decoder.conv_in.weight", QJsonArray{512, 16, 3, 3}}}), QString()}};
        // The tokenizers are on this machine (the catalog's entries, here with the hash of these bytes), the pod has nothing.
        const QByteArray tokenizerBytes = "{\"version\": \"1.0\"}";
        QDir().mkpath(dataDir() + "/catalog");
        QJsonArray entries;
        for (const QString &file : {QStringLiteral("ming_image_ling_tokenizer.json"), QStringLiteral("qwen3.5_tokenizer.json")}) {
            modelHere("fugue/tokenizer", "tokenizers/" + file, tokenizerBytes);
            entries.append(QJsonObject{{"id", file.startsWith("ming") ? "ming-ling-tokenizer" : "qwen3.5-tokenizer"},
                                       {"resource", "fugue/tokenizer"},
                                       {"title", "Tokenizer"},
                                       {"file", file},
                                       {"url", "https://example.com/" + file},
                                       {"size", tokenizerBytes.size()},
                                       {"sha256", QString(sha256(tokenizerBytes)).remove("sha256:")}});
        }
        QFile catalog(dataDir() + "/catalog/test.json");
        QVERIFY(catalog.open(QIODevice::WriteOnly | QIODevice::Truncate));
        catalog.write(QJsonDocument(QJsonObject{{"catalog", 1}, {"models", entries}}).toJson());
        catalog.close();
        const QScopeGuard cleanup([] {
            QFile::remove(dataDir() + "/catalog/test.json");
            for (const char *file : {"ming_image_ling_tokenizer.json", "qwen3.5_tokenizer.json"})
                QFile::remove(dataDir() + "/models/tokenizers/" + QLatin1String(file));
        });
        for (const Case &model : cases) {
            Rig rig;
            const QJsonObject parts{{"diffusion_model", modelHere("fugue/diffusion-model", "diffusion_models/m.safetensors", model.diffusionModel)},
                                    {"text_encoder", modelHere("fugue/text-encoder", "text_encoders/enc.safetensors", model.encoder)},
                                    {"vae", modelHere("fugue/vae", "vae/vae.safetensors", model.vae)}};
            const Planned made = plan(rig, loadedAndEncodedOnThePod(parts), QString(), true);
            QCOMPARE(made.check.pins.value("encode"), pod);
            const QStringList names = namesFor(made.needs, "encode");
            if (model.tokenizer.isEmpty()) {
                QCOMPARE(names.size(), 3);
                continue;
            }
            QVERIFY2(names.contains(model.tokenizer), qPrintable(model.tokenizer + ": " + names.join(", ")));
            QCOMPARE(names.size(), 4); // the model, its encoder, its VAE and the tokenizer
            QVERIFY(itemNames(made.plan).contains(model.tokenizer)); // the pod has nothing: the plan fetches it
            for (const HostDownload &item : made.plan.items)
                if (item.model == model.tokenizer) {
                    QVERIFY2(item.downloadable(), qPrintable(item.why));
                    QCOMPARE(item.source.scheme(), QStringLiteral("https"));
                }
        }
    }

    // A stage the check says will not run (here: its style picture is not found, so Load Image fails and all after it are skipped) reads
    // nothing, here or on the pod: it does not count as a reader on this computer for want of a pin.
    void aStageThatWillNotRunReadsNothing() {
        Rig rig;
        const Planned made = plan(rig, kreaSamplerOnPod(), QString());
        QCOMPARE(made.check.states.value("style/sample"), NodeState::Skipped);
        QVERIFY(made.readers.isEmpty());
    }

    // #848: Load Models' warning that a file is not in the model folders is dropped when every node that reads it runs on a host that has it
    // (withoutModelsOnRunTargets, onRunTarget), and kept when the host lacks it or a node here reads it too.
    void aFileTheRunTargetHasIsNotMissing() {
        Rig rig;
        ProviderInstance instance;
        instance.name = pod;
        instance.type = QStringLiteral("runpod");
        const auto missingFlux = [&](const Document &document, HostHas has) {
            const CompiledGraph graph = compiled(document, rig.registry);
            const GraphCheck check = checkGraph(graph, rig.environment(), {});
            const HostHasFn hostHas = [&](const QString &host, const QJsonObject &handle) {
                return host != pod ? HostHas::NotAHost : handle.value("name").toString().startsWith(QLatin1String("flux-2")) ? has : HostHas::Lacks;
            };
            int found = 0;
            for (const Error &warning : withoutModelsOnRunTargets(check.warnings, graph, rig.registry, check, {instance}, hostHas))
                found += warning.code == QLatin1String("model_missing") && warning.input == QLatin1String("diffusion_model");
            return found;
        };
        QCOMPARE(missingFlux(ownersKlein(), HostHas::Lacks), 1);
        QCOMPARE(missingFlux(ownersKlein(), HostHas::Has), 0);
        QCOMPARE(missingFlux(ownersKlein(), HostHas::ByName), 0);
        QCOMPARE(missingFlux(ownersKlein(true), HostHas::Has), 1); // Text Encode here reads it here too

        // A file picked from the host's list and not hashed there: named by its type and name, found by name.
        const QJsonObject byName{{"resource", "fugue/diffusion-model"}, {"name", "flux-2-klein-4b-Q8_0.gguf"}};
        QCOMPARE(missingFlux(ownersKlein(false, byName), HostHas::Lacks), 1);
        QCOMPARE(missingFlux(ownersKlein(false, byName), HostHas::Has), 0);
    }
};

QTEST_GUILESS_MAIN(TestRunOnDownloads)
#include "test_run_on_downloads.moc"
