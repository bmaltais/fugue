// Use what you have (#605, engine/model_use.h): the file of the same weights that stands in for a model a workflow names that is not on
// disk, and the document with it swapped in.
//
// Seam: findOnDisk and withUses over a folder of small safetensors files with the header figures of Z-Image Turbo (a header alone
// tells the family's shape and whether the engine can load the quantization), and a Registry that declares the diffusion model type.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <cstring>

#include "../test_paths.h"
#include "engine/document.h"
#include "engine/host_downloads.h"
#include "engine/model_library.h"
#include "engine/model_recommend.h"
#include "engine/model_use.h"
#include "engine/model_weights.h"
#include "engine/registry.h"

using namespace fugue;

namespace {

const QString kType = QStringLiteral("fugue/diffusion-model");
const QString kWanted = QStringLiteral("sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");

// A Z-Image Turbo header (Lumina 2's text projection and 16-channel patch embedding); `quant` adds a ComfyUI quantization tensor whose
// payload names the format, as the engine's own reader reads them.
void writeZImage(const QString &path, const QByteArray &quantFormat = {}, int textWidth = 2560) {
    QJsonObject header;
    const auto tensor = [&](const QString &name, const QJsonArray &shape, const char *dtype = "F16", int from = 0, int to = 0) {
        header.insert(name, QJsonObject{{"dtype", dtype}, {"shape", shape}, {"data_offsets", QJsonArray{from, to}}});
    };
    tensor(QStringLiteral("cap_embedder.1.weight"), QJsonArray{3840, textWidth});
    tensor(QStringLiteral("x_embedder.weight"), QJsonArray{3840, 64});
    QByteArray data;
    if (!quantFormat.isEmpty()) {
        const QByteArray payload = QByteArray("{\"format\": \"") + quantFormat + "\"}";
        tensor(QStringLiteral("layers.0.attention.q_proj.comfy_quant"), QJsonArray{payload.size()}, "U8", 0, int(payload.size()));
        data = payload;
    }
    const QByteArray json = QJsonDocument(header).toJson(QJsonDocument::Compact);
    QByteArray out(8, '\0');
    const quint64 size = quint64(json.size());
    std::memcpy(out.data(), &size, 8);
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(out + json + data);
}

QJsonObject wanted(const QString &name) { return {{"resource", kType}, {"hash", kWanted}, {"name", name}}; }

} // namespace

class TestModelUse : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    Registry m_registry;
    ModelShapes m_shapes;

    QString root(const QString &name) const { return m_dir.filePath(name); }
    ModelLibrary library(const QString &name) {
        return ModelLibrary({root(name)}, &m_registry);
    }
    static RecommendContext context() { return {ComputeDevice{"cuda", "NVIDIA GeForce RTX 3090", 8.6, 24576}, 0, nullptr}; }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        DeclaredPortType declared;
        declared.type = *PortType::parse(kType);
        declared.kind = PortKind::Resource;
        declared.name = QStringLiteral("A diffusion model");
        declared.extensions = {QStringLiteral(".safetensors"), QStringLiteral(".gguf")};
        declared.folders = {QStringLiteral("diffusion_models")};
        QVERIFY(m_registry.add(declared).isEmpty());
    }

    // The owner's case: the template wants the INT8 file; the bf16 and the fp8 one are here. The Recommended one (the best quality that
    // fits) stands in, and it says so.
    void aMissingInt8IsReplacedByTheRecommendedOtherQuantization() {
        const QString folder = root("a") + "/diffusion_models/";
        writeZImage(folder + "z_image_turbo_bf16.safetensors");
        writeZImage(folder + "z_image_turbo_fp8_e4m3fn.safetensors");
        const std::optional<OnDiskMatch> match =
            findOnDisk(wanted("z_image_turbo_int8_convrot.safetensors"), library("a"), context(), m_shapes);
        QVERIFY(match);
        QCOMPARE(match->name, QStringLiteral("z_image_turbo_bf16.safetensors"));
        QCOMPARE(match->tier, QStringLiteral("bf16"));
        QVERIFY(match->recommended);
        QVERIFY(!match->otherSource); // another quantization, not another source
        const OnDiskUse use{wanted("z_image_turbo_int8_convrot.safetensors"), *match};
        QCOMPARE(use.sameModelText(), QStringLiteral("same model, bf16"));
        QVERIFY(use.cliHint("models.diffusion_model").contains("--use-on-disk"));
        QVERIFY(use.cliHint("models.diffusion_model").contains(match->path));
    }

    // The file of the same name in another folder, another publisher's bytes: the same model at the same quantization, said so.
    void theSameNameFromAnotherSourceIsOfferedAndSaidSo() {
        writeZImage(root("b") + "/diffusion_models/z_image_turbo_bf16.safetensors");
        const std::optional<OnDiskMatch> match =
            findOnDisk(wanted("zimage/z_image_turbo_bf16.safetensors"), library("b"), context(), m_shapes);
        QVERIFY(match);
        QVERIFY(match->otherSource);
        const OnDiskUse use{wanted("x"), *match};
        QVERIFY(use.sameModelText().contains("from another source"));
    }

    // #624: the owner's Qwen3-8B Q8_0 from another publisher sits beside a better-ranked other quantization (an INT8 file the picker
    // marks Recommended). The file of the quantization the workflow pins is the one it needs, so it wins and says "from another source".
    void theSameQuantizationFromAnotherSourceBeatsARecommendedOtherQuantization() {
        const QString folder = root("q") + "/diffusion_models/";
        writeZImage(folder + "z_image_turbo_bf16.safetensors");
        writeZImage(folder + "other/z_image_turbo_fp8_e4m3fn.safetensors");
        const std::optional<OnDiskMatch> match =
            findOnDisk(wanted("zimage/z_image_turbo_fp8_e4m3fn.safetensors"), library("q"), context(), m_shapes);
        QVERIFY(match);
        QCOMPARE(match->name, QStringLiteral("other/z_image_turbo_fp8_e4m3fn.safetensors"));
        QVERIFY(match->otherSource);
        QVERIFY(!match->recommended);
    }

    // The pinned quantization from another source takes precedence only when it fits the device, as Recommended does: a 10 GB bf16 on an
    // 8 GB device loses to the 5 GB fp8 that fits.
    void theSameQuantizationThatDoesNotFitDoesNotBeatOneThatDoes() {
        const QString folder = root("m") + "/diffusion_models/";
        writeZImage(folder + "other/z_image_turbo_bf16.safetensors");
        writeZImage(folder + "z_image_turbo_fp8_e4m3fn.safetensors");
        QVERIFY(QFile::resize(folder + "other/z_image_turbo_bf16.safetensors", 10'000'000'000LL));
        QVERIFY(QFile::resize(folder + "z_image_turbo_fp8_e4m3fn.safetensors", 5'000'000'000LL));
        const RecommendContext small{ComputeDevice{"cuda", "small GPU", 8.6, 8192}, 0, nullptr};
        const std::optional<OnDiskMatch> match = findOnDisk(wanted("zimage/z_image_turbo_bf16.safetensors"), library("m"), small, m_shapes);
        QVERIFY(match);
        QCOMPARE(match->name, QStringLiteral("z_image_turbo_fp8_e4m3fn.safetensors"));
    }

    // Another model of the family (the base, a different stem) is never offered, nor a file of another kind.
    void anotherModelIsNeverOffered() {
        const QString folder = root("c") + "/diffusion_models/";
        writeZImage(folder + "z_image_bf16.safetensors"); // Z-Image, not Turbo: another stem
        QVERIFY(!findOnDisk(wanted("z_image_turbo_int8_convrot.safetensors"), library("c"), context(), m_shapes));
        QVERIFY(!findOnDisk(wanted("notamodel.safetensors"), library("c"), context(), m_shapes)); // no family: nothing to compare
    }

    // A file the engine cannot load (an NVFP4 quantization) is never offered, alone or beside one it can.
    void aFileTheEngineCannotLoadIsNeverOffered() {
        const QString folder = root("d") + "/diffusion_models/";
        writeZImage(folder + "z_image_turbo_nvfp4.safetensors", "nvfp4");
        QVERIFY(!findOnDisk(wanted("z_image_turbo_int8_convrot.safetensors"), library("d"), context(), m_shapes));
        writeZImage(folder + "z_image_turbo_bf16.safetensors");
        const std::optional<OnDiskMatch> match =
            findOnDisk(wanted("z_image_turbo_int8_convrot.safetensors"), library("d"), context(), m_shapes);
        QVERIFY(match);
        QCOMPARE(match->name, QStringLiteral("z_image_turbo_bf16.safetensors"));
    }

    // A file whose header does not read is not known to be the same weights.
    void aFileWithNoReadableHeaderIsNeverOffered() {
        QDir().mkpath(root("e") + "/diffusion_models");
        QFile junk(root("e") + "/diffusion_models/z_image_turbo_bf16.safetensors");
        QVERIFY(junk.open(QIODevice::WriteOnly));
        junk.write("not a model");
        junk.close();
        QVERIFY(!findOnDisk(wanted("z_image_turbo_int8_convrot.safetensors"), library("e"), context(), m_shapes));
    }

    // Applying swaps the handle wherever it is, in a document's nodes and groups; the document it came from is unchanged, and the
    // document then names the file (what the plan and the run read).
    void aDocumentWithTheFileInPlaceOfTheMissingModel() {
        const QByteArray text = R"({"fugue": 1, "graph": {"nodes": {
            "models": {"type": "fugue/load-models", "version": "1.0.0",
                       "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "hash": "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name": "z_image_turbo_int8_convrot.safetensors"}}}}}})";
        const Result<Document> loaded = Document::load(text);
        QVERIFY(loaded);
        const QString replacement = QStringLiteral("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        OnDiskUse use{wanted("z_image_turbo_int8_convrot.safetensors"), {}};
        use.match.name = QStringLiteral("z_image_turbo_bf16.safetensors");
        use.match.resource = kType;
        const Uses uses{{kWanted, useHandle(use, replacement)}};
        const Document swapped = withUses(*loaded, uses);
        const QJsonArray models = swapped.models();
        QCOMPARE(models.size(), 1);
        QCOMPARE(models.first().toObject().value("hash").toString(), replacement);
        QCOMPARE(models.first().toObject().value("name").toString(), QStringLiteral("z_image_turbo_bf16.safetensors"));
        QCOMPARE(loaded->models().first().toObject().value("hash").toString(), kWanted); // the original keeps its own
        QCOMPARE(withUses(*loaded, {}).models(), loaded->models());
    }

    // The same quantization spelled another way ("zimage-turbo" for "z_image_turbo"): still another source, whatever the words.
    void anotherSpellingOfTheSameQuantizationIsFromAnotherSource() {
        writeZImage(root("g") + "/diffusion_models/z_image_turbo_q8_0.safetensors");
        const std::optional<OnDiskMatch> match =
            findOnDisk(wanted("zimage-turbo-Q8_0.safetensors"), library("g"), context(), m_shapes);
        QVERIFY(match);
        QVERIFY(match->otherSource);
    }

    // The wanted model's header is known when a file of its name is here (another hash): a file of its stem whose header figures are
    // another architecture is not the same weights, and a file with its figures is.
    void aRenamedFileOfAnotherArchitectureIsNeverOffered() {
        const QString folder = root("h") + "/diffusion_models/";
        writeZImage(folder + "z_image_turbo_bf16.safetensors", "nvfp4"); // the wanted name, here but not loadable: only its header counts
        writeZImage(folder + "z_image_turbo_fp8.safetensors", {}, 2048); // same stem, other figures
        QVERIFY(weightsKey(m_shapes.of(folder + "z_image_turbo_fp8.safetensors"), "z_image_turbo_fp8.safetensors") !=
                weightsKey(m_shapes.of(folder + "z_image_turbo_bf16.safetensors"), "z_image_turbo_bf16.safetensors"));
        QVERIFY(!findOnDisk(wanted("z_image_turbo_bf16.safetensors"), library("h"), context(), m_shapes));
        writeZImage(folder + "z_image_turbo_fp16.safetensors"); // the same figures
        const std::optional<OnDiskMatch> match = findOnDisk(wanted("z_image_turbo_bf16.safetensors"), library("h"), context(), m_shapes);
        QVERIFY(match);
        QCOMPARE(match->name, QStringLiteral("z_image_turbo_fp16.safetensors"));
    }

    // A workflow saved with a file used in place of the missing model lists the file in requires.models, not the old hash.
    void theSavedRequirementsListTheModelsInUse() {
        const QByteArray text = R"({"fugue": 1, "graph": {"nodes": {
            "models": {"type": "fugue/load-models", "version": "1.0.0",
                       "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "hash": "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name": "z_image_turbo_int8_convrot.safetensors"}}}}},
            "requires": {"models": [{"resource": "fugue/diffusion-model", "hash": "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name": "z_image_turbo_int8_convrot.safetensors", "source": "https://example.com/z.safetensors", "size": 5}]}})";
        const Result<Document> loaded = Document::load(text);
        QVERIFY(loaded);
        const QString replacement = QStringLiteral("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        OnDiskUse use{wanted("z_image_turbo_int8_convrot.safetensors"), {}};
        use.match.name = QStringLiteral("z_image_turbo_bf16.safetensors");
        use.match.resource = kType;
        Document saved = withUses(*loaded, Uses{{kWanted, useHandle(use, replacement)}});
        saved.refreshRequirements(QStringLiteral("1.0.0"));
        const QJsonArray listed = saved.toJson().value("requires").toObject().value("models").toArray();
        // The file in use (no source of its own), and the workflow's own it stands in for, which still says where it comes from.
        QCOMPARE(listed.size(), 2);
        QJsonObject inUse;
        QJsonObject original;
        for (const QJsonValue entry : listed)
            (entry.toObject().value("hash").toString() == replacement ? inUse : original) = entry.toObject();
        QVERIFY(!inUse.isEmpty());
        QVERIFY(!inUse.contains("source")); // the old model's source is not the file's
        QCOMPARE(original.value("hash").toString(), kWanted);
        QCOMPARE(original.value("source").toString(), QStringLiteral("https://example.com/z.safetensors"));
    }

    // An app field (or an action's) whose default is the missing model takes the file too, or a run would bind the missing one back.
    void anAppFieldDefaultHoldingTheMissingModelTakesTheFile() {
        const QByteArray text = R"({"fugue": 1, "graph": {"nodes": {
            "models": {"type": "fugue/load-models", "version": "1.0.0",
                       "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "hash": "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name": "z_image_turbo_int8_convrot.safetensors"}}}}},
            "app": {"format": 1, "inputs": [{"name": "unet", "targets": ["models.diffusion_model"], "default": {"resource": "fugue/diffusion-model", "hash": "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name": "z_image_turbo_int8_convrot.safetensors"}}]}})";
        const Result<Document> loaded = Document::load(text);
        QVERIFY(loaded);
        const QString replacement = QStringLiteral("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        OnDiskUse use{wanted("z_image_turbo_int8_convrot.safetensors"), {}};
        use.match.name = QStringLiteral("z_image_turbo_bf16.safetensors");
        use.match.resource = kType;
        const Document swapped = withUses(*loaded, Uses{{kWanted, useHandle(use, replacement)}});
        const QJsonObject field = swapped.extra.value("app").toObject().value("inputs").toArray().first().toObject();
        QCOMPARE(field.value("default").toObject().value("hash").toString(), replacement);
    }


    // The owner's pairs: the workflow's own names and the files swapped in for them are one model each.
    void theOwnersSwappedFilesAreTheSameModelAsTheTemplatesOwn() {
        QCOMPARE(modelStem("Qwen3-4B-Q8_0.gguf"), modelStem("qwen3/Qwen3-4B-Q8_0.gguf"));
        QVERIFY(!modelStem("Qwen3-4B-Q8_0.gguf").isEmpty());
        QCOMPARE(modelStem("flux-2-klein-4b.safetensors"), modelStem("flux-2-klein-4b-fp8.safetensors"));
        QVERIFY(!modelStem("flux-2-klein-4b.safetensors").isEmpty());
        const QJsonArray recorded{QJsonObject{{"resource", "fugue/text-encoder"}, {"hash", "sha256:1"}, {"name", "qwen3/Qwen3-4B-Q8_0.gguf"}, {"source", "https://h/q.gguf"}},
                                  QJsonObject{{"resource", "fugue/diffusion-model"}, {"hash", "sha256:2"}, {"name", "flux-2-klein-4b-fp8.safetensors"}, {"source", "https://h/f.safetensors"}}};
        const auto qwen = originalOf({{"resource", "fugue/text-encoder"}, {"hash", "sha256:3"}, {"name", "Qwen3-4B-Q8_0.gguf"}}, recorded);
        QVERIFY(qwen);
        QCOMPARE(qwen->value("hash").toString(), QStringLiteral("sha256:1"));
        const auto flux = originalOf({{"resource", "fugue/diffusion-model"}, {"hash", "sha256:4"}, {"name", "flux-2-klein-4b.safetensors"}}, recorded);
        QVERIFY(flux);
        QCOMPARE(flux->value("hash").toString(), QStringLiteral("sha256:2"));
        // The workflow's own file stands in for nothing; another model has no original.
        QVERIFY(!originalOf(recorded.at(0).toObject(), recorded));
        QVERIFY(!originalOf({{"resource", "fugue/diffusion-model"}, {"hash", "sha256:5"}, {"name", "flux-2-klein-9b.safetensors"}}, recorded));
    }

    // What the owner's folders hold beside them is other models: a base, a distillation, a fine-tune, a vision model of the same size.
    void theOwnersOtherFilesAreNotThoseModels() {
        for (const char *name : {"flux-2-klein-base-4b.safetensors", "flux-2-klein-base-4b-Q8_0.gguf", "flux.2-klein-turbo-24steps-FP8.safetensors",
                                 "flux-2-klein-9b-Q8_0.gguf", "flux-2-klein-9b-kv-Q8_0.gguf"})
            QVERIFY2(modelStem(name) != modelStem("flux-2-klein-4b-fp8.safetensors"), name);
        for (const char *name : {"Huihui-Qwen3-4B-abliterated-v2.f16.gguf", "Huihui-Qwen3-4B-abliterated-v2.Q8_0.gguf", "qwen3vl_4b_int8_convrot.safetensors", "qwen_3_8b_fp8mixed.safetensors"})
            QVERIFY2(modelStem(name) != modelStem("qwen3/Qwen3-4B-Q8_0.gguf"), name);
        QCOMPARE(modelStem("qwen_3_4b.safetensors"), modelStem("qwen3/Qwen3-4B-Q8_0.gguf")); // ComfyUI's name for it
    }

    // The template's own handles with the owner's two files swapped in, as the open flow does (withUses).
    static Document swappedTemplate() {
        QFile file(fugue_test::sourceDir() + QStringLiteral("/templates/flux2-klein-4b/workflow.fugue"));
        if (!file.open(QIODevice::ReadOnly))
            return {};
        const Result<Document> loaded = Document::load(file.readAll());
        if (!loaded)
            return {};
        Uses uses;
        for (const QJsonValue value : loaded->models()) {
            const QJsonObject handle = value.toObject();
            const QString name = handle.value("name").toString();
            if (name == QLatin1String("qwen3/Qwen3-4B-Q8_0.gguf"))
                uses.insert(handle.value("hash").toString(), {{"resource", handle.value("resource")}, {"hash", "sha256:" + QString(64, 'a')}, {"name", "Qwen3-4B-Q8_0.gguf"}});
            else if (name == QLatin1String("flux-2-klein-4b-fp8.safetensors"))
                uses.insert(handle.value("hash").toString(), {{"resource", handle.value("resource")}, {"hash", "sha256:" + QString(64, 'b')}, {"name", "flux-2-klein-4b.safetensors"}});
        }
        return withUses(*loaded, uses);
    }

    // Plans the three models of `document` on a host that has nothing; every one must be downloadable, the swapped two as the workflow's own.
    static void expectAllDownloadable(const Document &document) {
        QList<HostModelNeed> lacking;
        for (const QJsonValue value : document.models())
            lacking.append({"n", "pod", value.toObject().value("name").toString(), value.toObject()});
        QCOMPARE(lacking.size(), 3);
        SourceLookup lookup;
        lookup.known = QList<KnownSource>{};
        lookup.documentModels = document.recordedModels();
        lookup.hostFolder = [](const QString &) { return QStringLiteral("models"); };
        const HostDownloadPlan plan = planHostDownloads(lacking, lookup);
        QVERIFY2(plan.allDownloadable(), qPrintable(plan.lines().join('\n')));
        QCOMPARE(plan.items.size(), 3);
        int originals = 0;
        for (const HostDownload &item : plan.items)
            if (item.via == QLatin1String("original"))
                ++originals;
        QCOMPARE(originals, 2);
    }

    void aSwappedTemplateStillDownloadsItsOwnFiles() {
        const Document swapped = swappedTemplate();
        QCOMPARE(swapped.models().size(), 3);
        expectAllDownloadable(swapped);
    }

    void theOriginalsSurviveASaveRoundTrip() {
        Document swapped = swappedTemplate();
        swapped.refreshRequirements(QStringLiteral("1.0.0"));
        QCOMPARE(swapped.requirements.value("models").toArray().size(), 5);
        const Result<Document> again = Document::load(QJsonDocument(swapped.toJson()).toJson());
        QVERIFY(again);
        expectAllDownloadable(*again);
        // And a second save keeps them.
        Document twice = *again;
        twice.refreshRequirements(QStringLiteral("1.0.0"));
        QCOMPARE(twice.requirements.value("models").toArray().size(), 5);
    }

    void aRecordedModelNothingStandsInForIsDropped() {
        const QByteArray text = R"({"fugue": 1, "graph": {"nodes": {
            "models": {"type": "fugue/load-models", "version": "1.0.0",
                       "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "hash": "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name": "z_image_turbo_int8_convrot.safetensors"}}}}},
            "requires": {"models": [{"resource": "fugue/diffusion-model", "hash": "sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc", "name": "unrelated-model.safetensors", "source": "https://example.com/u.safetensors"}]}})";
        Result<Document> loaded = Document::load(text);
        QVERIFY(loaded);
        QCOMPARE(loaded->recordedModels().size(), 1);
        loaded->refreshRequirements(QStringLiteral("1.0.0"));
        const QJsonArray listed = loaded->requirements.value("models").toArray();
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.first().toObject().value("hash").toString(), kWanted);
    }

    void quantizationReadsAsPeopleSayIt() {
        QCOMPARE(quantLabel("z_image_turbo_bf16.safetensors"), QStringLiteral("bf16"));
        QCOMPARE(quantLabel("z-image-turbo-Q8_0.gguf"), QStringLiteral("Q8_0"));
        QCOMPARE(quantLabel("z_image_turbo_int8_convrot.safetensors"), QStringLiteral("INT8"));
        QCOMPARE(quantLabel("flux-2-klein-9b.safetensors"), qualityTierName(QualityTier::Full));
    }
};

QTEST_APPLESS_MAIN(TestModelUse)
#include "test_model_use.moc"
