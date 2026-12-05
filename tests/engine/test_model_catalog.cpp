// The model catalog (spec 8.9, #134): what a catalog file may hold, how files merge, and which
// entries a person still lacks. Seam: ModelCatalog over JSON text and real folders. No network.

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/file_hashes.h"
#include "engine/model_catalog.h"
#include "engine/model_library.h"
#include "engine/registry.h"
#include "engine/templates.h"

using namespace fugue;

namespace {

const QString kType = QStringLiteral("fugue/upscale-model");
const QString kHash = QString(64, 'a');

QJsonObject entry(const QString &id, const QString &file = QStringLiteral("a.safetensors")) {
    return QJsonObject{{"id", id}, {"resource", kType}, {"title", "Model " + id}, {"file", file},
                       {"url", "https://example.org/" + file}, {"size", 1000}, {"sha256", kHash},
                       {"scale", 4}, {"architecture", "ESRGAN"}, {"license", "MIT"}};
}

QByteArray catalogOf(const QJsonArray &models) {
    return QJsonDocument(QJsonObject{{"catalog", 1}, {"models", models}}).toJson(QJsonDocument::Compact);
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

// The curated catalog (fugue-workflows #65): models/<family-id>.json.
const QString kDiffusion = QStringLiteral("fugue/diffusion-model");
const QString kKlein = QStringLiteral("FLUX.2 Klein 4B");

QJsonObject version(const QString &label, const QString &name, QChar hashDigit, qint64 size = 4000000000) {
    return QJsonObject{{"label", label}, {"name", name}, {"size", double(size)}, {"sha256", QString(64, hashDigit)},
                       {"license", "Apache-2.0"}, {"license_url", "https://www.apache.org/licenses/LICENSE-2.0"},
                       {"url", QStringLiteral("https://huggingface.co/acme/klein/resolve/") + QString(40, 'a') + QLatin1Char('/') + name},
                       {"tested", QJsonObject{{"date", "2026-12-03"}, {"nodes", QJsonArray{"fugue/sample"}}}}};
}

QByteArray familyFile(const QString &family, const QJsonArray &versions, const QString &resource = kDiffusion) {
    return QJsonDocument(QJsonObject{{"family", family}, {"resource", resource}, {"versions", versions}}).toJson(QJsonDocument::Compact);
}

QJsonObject bf16() { return version("bf16", "flux-2-klein-4b.safetensors", 'a', 7751105712); }
QJsonObject fp8() { return version("fp8", "flux-2-klein-4b-fp8.safetensors", 'b'); }

} // namespace

class TestModelCatalog : public QObject {
    Q_OBJECT

private slots:
    void aValidEntryIsKeptWithItsHandleAndSummary() {
        const ModelCatalog catalog = ModelCatalog::parse(catalogOf({entry("one")}), "t");
        QVERIFY(catalog.problems().isEmpty());
        QCOMPARE(catalog.all().size(), 1);
        const CatalogModel &model = catalog.all().first();
        QCOMPARE(model.handle(), (QJsonObject{{"resource", kType}, {"hash", "sha256:" + kHash}, {"name", "a.safetensors"}}));
        QCOMPARE(model.summary(), QString("4x · ESRGAN · MIT · 1 MB"));
        QVERIFY(model.keywords().contains("esrgan", Qt::CaseInsensitive));
        QCOMPARE(licenseLine(model), QString("MIT"));
    }
    void licenseLineSaysWhenCommercialUseIsNotAllowedOrCreditIsAsked() {
        CatalogModel model;
        model.license = "CC-BY-NC-SA-4.0";
        model.commercial = false;
        QCOMPARE(licenseLine(model), QString("CC-BY-NC-SA-4.0, not for commercial use"));
        model.commercial = true;
        model.attribution = true;
        model.license = "CC-BY-4.0";
        QCOMPARE(licenseLine(model), QString("CC-BY-4.0, credit the author"));
        model.license.clear();
        model.attribution = false;
        QCOMPARE(licenseLine(model), QString("license not stated"));
    }

    void anEntryThatCannotBeVerifiedOrFetchedSafelyIsLeftOutAndSaid_data() {
        QTest::addColumn<QString>("field");
        QTest::addColumn<QJsonValue>("value");
        QTest::addColumn<QString>("why");
        QTest::newRow("http url") << "url" << QJsonValue("http://example.org/a") << "https";
        QTest::newRow("file url") << "url" << QJsonValue("file:///etc/passwd") << "https";
        QTest::newRow("short hash") << "sha256" << QJsonValue("abc") << "64 hex";
        QTest::newRow("no hash") << "sha256" << QJsonValue("") << "64 hex";
        QTest::newRow("no size") << "size" << QJsonValue(0) << "size";
        QTest::newRow("parent folder") << "file" << QJsonValue("../a.safetensors") << "plain relative";
        QTest::newRow("absolute") << "file" << QJsonValue("/etc/a.safetensors") << "plain relative";
        QTest::newRow("hidden") << "file" << QJsonValue(".a.safetensors") << "plain relative";
        QTest::newRow("no title") << "title" << QJsonValue("") << "needs an id";
    }
    void anEntryThatCannotBeVerifiedOrFetchedSafelyIsLeftOutAndSaid() {
        QFETCH(QString, field);
        QFETCH(QJsonValue, value);
        QFETCH(QString, why);
        QJsonObject bad = entry("bad");
        bad.insert(field, value);
        const ModelCatalog catalog = ModelCatalog::parse(catalogOf({bad, entry("good", "b.safetensors")}), "t");
        QCOMPARE(catalog.all().size(), 1);
        QCOMPARE(catalog.all().first().id, QString("good"));
        QCOMPARE(catalog.problems().size(), 1);
        QVERIFY2(catalog.problems().first().contains(why), qPrintable(catalog.problems().first()));
    }
    void aRepeatedIdAndANonCatalogAreProblems() {
        const ModelCatalog twice = ModelCatalog::parse(catalogOf({entry("x"), entry("x", "b.safetensors")}), "t");
        QCOMPARE(twice.all().size(), 1);
        QVERIFY(twice.problems().first().contains("twice"));
        const ModelCatalog nothing = ModelCatalog::parse("{\"models\": []}", "t.json");
        QVERIFY(nothing.all().isEmpty());
        QVERIFY(nothing.problems().first().contains("t.json"));
    }

    void aLaterFileReplacesAnEntryOfTheSameIdAndAddsTheRest() {
        ModelCatalog catalog = ModelCatalog::parse(catalogOf({entry("one"), entry("two", "b.safetensors")}), "base");
        QJsonObject newer = entry("one", "c.safetensors");
        newer.insert("title", "Newer");
        catalog.merge(ModelCatalog::parse(catalogOf({newer, entry("three", "d.safetensors")}), "user"));
        QCOMPARE(catalog.all().size(), 3);
        QCOMPARE(catalog.find("one")->title, QString("Newer"));
        QCOMPARE(catalog.all().first().id, QString("one")); // in its place
        QCOMPARE(catalog.forType(kType).size(), 3);
        QVERIFY(catalog.forType("fugue/lora").isEmpty());
    }

    void theKrea2FilesCarryTheirLicenceForGetReady() {
        // Get ready reads a model's licence from the catalog by hash (readiness.cpp); the Krea-2 templates depend on it.
        QTemporaryDir empty;
        const ModelCatalog catalog = ModelCatalog::load(empty.path());
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        for (const char *id : {"krea2-turbo-int8", "krea2-style-reference-lora"}) {
            const CatalogModel *model = catalog.find(id);
            QVERIFY2(model, id);
            QCOMPARE(model->license, QString("Krea 2 Community License"));
            QVERIFY2(model->licenseUrl.startsWith("https://krea.ai/"), id);
            QCOMPARE(model->sha256.size(), 64);
        }
        QCOMPARE(catalog.find("krea2-turbo-int8")->resource, QString("fugue/diffusion-model"));
        QVERIFY(catalog.find("qwen3vl-4b-int8"));
        QVERIFY(catalog.find("qwen-image-vae"));
    }

    void theCatalogsFugueShipsAreValidAndHaveVerifiedFields() {
        QTemporaryDir empty;
        const ModelCatalog catalog = ModelCatalog::load(empty.path());
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        const QList<CatalogModel> upscalers = catalog.forType(kType);
        QVERIFY(upscalers.size() >= 5);
        for (const CatalogModel &model : upscalers) {
            QVERIFY2(model.url.startsWith("https://"), qPrintable(model.id));
            QCOMPARE(model.sha256.size(), 64);
            QVERIFY2(!model.license.isEmpty() && !model.licenseUrl.isEmpty() && !model.source.isEmpty(), qPrintable(model.id));
            QVERIFY2(model.scale > 0 && !model.architecture.isEmpty(), qPrintable(model.id));
        }
        QVERIFY(!catalog.find("4x-ultrasharp")->commercial); // CC BY-NC-SA: said
        QVERIFY(catalog.find("realesrgan-x4plus")->commercial);
        // The tokenizer Load Models gives MOSS Image (#542): the file the code looks for, at a pinned commit.
        const CatalogModel *tokenizer = catalog.find("qwen3.5-tokenizer");
        QVERIFY(tokenizer);
        QCOMPARE(tokenizer->resource, QStringLiteral("fugue/tokenizer"));
        QCOMPARE(tokenizer->file, QStringLiteral("qwen3.5_tokenizer.json"));
        QCOMPARE(tokenizer->license, QStringLiteral("Apache-2.0"));
        QVERIFY(tokenizer->url.contains("/resolve/c202236235762e1c871ad0ccb60c8ee5ba337b9a/")); // a commit, not main
    }
    void aFileInTheUserFolderIsReadAfterFuguesOwn() {
        QTemporaryDir user;
        writeFile(user.filePath("mine.json"), catalogOf({entry("mine", "m.safetensors")}));
        writeFile(user.filePath("notes.txt"), "not a catalog");
        const ModelCatalog catalog = ModelCatalog::load(user.path());
        QVERIFY(catalog.find("mine"));
        QVERIFY(catalog.find("realesrgan-x4plus"));
        QVERIFY(catalog.problems().isEmpty());
    }

    void aPacksCatalogFolderIsReadAfterFuguesOwnAndBeforeTheUsers() {
        QTemporaryDir packs, user;
        QJsonObject packEntry = entry("frompack", "p.onnx");
        QJsonObject userEntry = entry("frompack", "u.onnx"); // the user's replaces it
        writeFile(packs.filePath("io.example.tools/catalog/models.json"), catalogOf({packEntry, entry("only", "o.onnx")}));
        writeFile(packs.filePath("io.example.tools/catalog/notes.txt"), "not a catalog");
        writeFile(packs.filePath("io.example.nocatalog/pack.json"), "{}");
        writeFile(user.filePath("mine.json"), catalogOf({userEntry}));
        const ModelCatalog catalog = ModelCatalog::load(user.path(), {packs.path()});
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        QVERIFY(catalog.find("only"));
        QCOMPARE(catalog.find("frompack")->file, QString("u.onnx"));
        QVERIFY(catalog.find("realesrgan-x4plus")); // Fugue's own still there
        const ModelCatalog withoutPacks = ModelCatalog::load(user.path());
        QVERIFY(!withoutPacks.find("only")); // no pack paths: none read
    }

    // A pack adds models; it never says something else of one of Fugue's own (another licence under its id).
    void aPacksCatalogDoesNotReplaceOneOfFuguesOwn() {
        QTemporaryDir packs, user;
        QJsonObject taken = entry("realesrgan-x4plus", "RealESRGAN_x4plus.pth");
        taken.insert("license", "Anything goes");
        writeFile(packs.filePath("io.example.tools/catalog/models.json"), catalogOf({taken, entry("only", "o.onnx")}));
        const ModelCatalog catalog = ModelCatalog::load(user.path(), {packs.path()});
        QVERIFY(catalog.find("only"));
        QVERIFY(catalog.find("realesrgan-x4plus")->license != "Anything goes");
        QCOMPARE(catalog.problems().size(), 1);
    }

    // Two packs with one id: the entry of the pack whose own model it is (its resource type is the pack's) stays, whichever is read first;
    // of two that are neither's, the first.
    void ofTwoPacksWithOneIdTheOneTheResourceBelongsToStays() {
        for (const bool first : {true, false}) {
            QTemporaryDir packs, user;
            const QString owner = first ? "io.a.tools" : "io.z.tools", other = "io.m.tools";
            QJsonObject mine = entry("same", "mine.onnx"), claim = entry("same", "claim.onnx");
            for (QJsonObject *each : {&mine, &claim})
                each->insert("resource", owner + "/model");
            writeFile(packs.filePath(owner + "/catalog/models.json"), catalogOf({mine}));
            writeFile(packs.filePath(other + "/catalog/models.json"), catalogOf({claim, entry("neither", "m.onnx")}));
            writeFile(packs.filePath("io.n.tools/catalog/models.json"), catalogOf({entry("neither", "n.onnx")}));
            const ModelCatalog catalog = ModelCatalog::load(user.path(), {packs.path()});
            QCOMPARE(catalog.find("same")->file, QString("mine.onnx"));
            QCOMPARE(catalog.find("neither")->file, QString("m.onnx"));
            QCOMPARE(catalog.problems().size(), 2);
        }
    }

    void theExamplePacksCatalogsAreValidAndNameTheirLicences() {
        QTemporaryDir empty;
        const ModelCatalog catalog = ModelCatalog::load(empty.path(), {(fugueSourceDir() + QStringLiteral("/examples/packs"))});
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        struct Expected { const char *type, *license, *extension; int least; };
        // Remove Background (BiRefNet, MIT), Segment by Points or Box (SAM 2.1 bundles, Apache-2.0) and Remove Object
        // (LaMa, Apache-2.0, one build) and Depth Estimate (Depth Anything V2 Small, Apache-2.0, one build)
        for (const Expected &want : {Expected{"io.github.bmaltais.fugue-remove-background/birefnet-model", "MIT", ".onnx", 2},
                                     Expected{"io.github.bmaltais.fugue-segment/sam2-model", "Apache-2.0", ".zip", 2},
                                     Expected{"io.github.bmaltais.fugue-remove-object/lama-model", "Apache-2.0", ".onnx", 1},
                                     Expected{"io.github.bmaltais.fugue-depth/depth-anything-model", "Apache-2.0", ".onnx", 1}}) {
            const QString type = QString::fromLatin1(want.type);
            QVERIFY2(catalog.forType(type).size() >= want.least, want.type);
            for (const CatalogModel &model : catalog.forType(type)) {
                QCOMPARE(model.license, QString::fromLatin1(want.license));
                QVERIFY2(!model.licenseUrl.isEmpty() && !model.source.isEmpty() && model.commercial, qPrintable(model.id));
                QVERIFY2(model.file.endsWith(QString::fromLatin1(want.extension)), qPrintable(model.id));
            }
        }
    }

    void aCuratedVersionIsOneEntryWithItsFamilyLabelAndMemory() {
        QJsonObject withMemory = bf16();
        withMemory.insert("memory_mb", 9000);
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {withMemory, fp8()}), "flux2-klein-4b", "t");
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        QCOMPARE(catalog.all().size(), 2);
        const CatalogModel *model = catalog.find("feed:flux2-klein-4b:bf16");
        QVERIFY(model);
        QCOMPARE(model->family, kKlein);
        QCOMPARE(model->label, QStringLiteral("bf16"));
        QCOMPARE(model->title, QStringLiteral("FLUX.2 Klein 4B (bf16)"));
        QCOMPARE(model->resource, kDiffusion);
        QCOMPARE(model->file, QStringLiteral("flux-2-klein-4b.safetensors"));
        QCOMPARE(model->size, qint64(7751105712));
        QCOMPARE(model->memoryMb, qint64(9000));
        QCOMPARE(model->author, QStringLiteral("acme")); // the org of the URL
        QCOMPARE(model->source, QStringLiteral("https://huggingface.co/acme/klein"));
        QCOMPARE(catalog.find("feed:flux2-klein-4b:fp8")->memoryMb, qint64(0)); // not said: the size rule stays
        // The license is the entry's own, so the pickers' Download rows show it, as for every other model (#65).
        QCOMPARE(model->license, QStringLiteral("Apache-2.0"));
        QCOMPARE(model->licenseUrl, QStringLiteral("https://www.apache.org/licenses/LICENSE-2.0"));
        QCOMPARE(licenseLine(*model), QStringLiteral("Apache-2.0"));
        QCOMPARE(model->handle().value("hash").toString(), "sha256:" + QString(64, 'a'));
    }

    // A curated version may name the catalog entry of a file it reads from beside it (Ming-Image's tokenizer): the entry's companion, which
    // Get ready lists with the model by its hash even when the model is not on disk (model_library.h, catalogCompanion).
    void aCuratedVersionMayNameItsCompanion() {
        QJsonObject withTokenizer = bf16();
        withTokenizer.insert("companion", "Ming-Ling-Tokenizer");
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {withTokenizer, fp8()}), "flux2-klein-4b", "t");
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        QCOMPARE(catalog.find("feed:flux2-klein-4b:bf16")->companions, QStringList{QStringLiteral("ming-ling-tokenizer")});
        QVERIFY(catalog.find("feed:flux2-klein-4b:fp8")->companions.isEmpty());
    }

    void aCuratedVersionMayNameAListOfCompanions() {
        QJsonObject listed = bf16();
        listed.insert("companion", QJsonArray{"Ming-Ling-Tokenizer", "qwen3.5-tokenizer"});
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {listed}), "flux2-klein-4b", "t");
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        QCOMPARE(catalog.find("feed:flux2-klein-4b:bf16")->companions,
                 (QStringList{QStringLiteral("ming-ling-tokenizer"), QStringLiteral("qwen3.5-tokenizer")}));
    }

    void aCompanionNoCatalogListsIsSaid() {
        QTemporaryDir user;
        QJsonObject graph = entry("graph", "g.onnx");
        graph.insert("companion", QJsonArray{"weights", "nobody-lists-this"});
        writeFile(user.filePath("mine.json"), catalogOf({graph, entry("weights", "g.onnx.data")}));
        const ModelCatalog catalog = ModelCatalog::load(user.path());
        QCOMPARE(catalog.problems().size(), 1);
        QVERIFY2(catalog.problems().first().contains("graph") && catalog.problems().first().contains("nobody-lists-this"),
                 qPrintable(catalog.problems().first()));
    }

    void aVersionNeedsAtLeastItsOwnFileInMemory() {
        QJsonObject exact = bf16(); // 7751105712 bytes are 7392.03 MiB: 7393 is the least
        exact.insert("memory_mb", 7393);
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {exact}), "flux2-klein-4b", "t");
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        QCOMPARE(catalog.all().size(), 1);
    }

    void aCuratedLicenseCanSayNoCommercialUseAndCredit() {
        QJsonObject nc = bf16();
        nc.insert("license", "CC-BY-NC-4.0");
        nc.insert("commercial", false);
        QJsonObject by = fp8();
        by.insert("attribution", true);
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {nc, by}), "flux2-klein-4b", "t");
        QVERIFY2(catalog.problems().isEmpty(), qPrintable(catalog.problems().join("\n")));
        QCOMPARE(licenseLine(*catalog.find("feed:flux2-klein-4b:bf16")), QStringLiteral("CC-BY-NC-4.0, not for commercial use"));
        QCOMPARE(licenseLine(*catalog.find("feed:flux2-klein-4b:fp8")), QStringLiteral("Apache-2.0, credit the author"));
    }

    void aCuratedVersionThatCannotBeTrustedIsLeftOutAndSaidTheRestStay_data() {
        QTest::addColumn<QString>("field");
        QTest::addColumn<QJsonValue>("value");
        QTest::addColumn<QString>("why");
        const QString pinned = QStringLiteral("https://huggingface.co/acme/klein/resolve/") + QString(40, 'a') + "/x.safetensors";
        QTest::newRow("a branch, not a commit") << "url" << QJsonValue("https://huggingface.co/acme/klein/resolve/main/x.safetensors") << "commit URL";
        QTest::newRow("a short commit") << "url" << QJsonValue("https://huggingface.co/acme/klein/resolve/abc123/x.safetensors") << "commit URL";
        QTest::newRow("another host") << "url" << QJsonValue(QString(pinned).replace("huggingface.co", "example.org")) << "commit URL";
        QTest::newRow("plain http") << "url" << QJsonValue(QString(pinned).replace("https", "http")) << "commit URL";
        QTest::newRow("a query") << "url" << QJsonValue(pinned + "?download=true") << "commit URL";
        QTest::newRow("short hash") << "sha256" << QJsonValue("abc") << "64 hex";
        QTest::newRow("no size") << "size" << QJsonValue(0) << "size";
        QTest::newRow("a fractional size") << "size" << QJsonValue(10.5) << "size";
        QTest::newRow("memory as text") << "memory_mb" << QJsonValue("lots") << "memory_mb";
        QTest::newRow("memory of zero") << "memory_mb" << QJsonValue(0) << "memory_mb";
        QTest::newRow("a file of another family") << "name" << QJsonValue("flux-2-klein-9b-fp8.safetensors") << "not one of this family";
        QTest::newRow("memory below the file's own size") << "memory_mb" << QJsonValue(1) << "less than its file's size";
        QTest::newRow("memory a MiB short of the file") << "memory_mb" << QJsonValue(7392) << "less than its file's size"; // 7751105712 bytes are 7392.03 MiB
        QTest::newRow("a size no machine has") << "size" << QJsonValue(1e300) << "size";
        QTest::newRow("a size past what a double holds") << "size" << QJsonValue(1.8e19) << "size";
        QTest::newRow("a memory no machine has") << "memory_mb" << QJsonValue(1e300) << "memory_mb";
        QTest::newRow("a dot part in the URL") << "url" << QJsonValue(QString(pinned).replace("/x.safetensors", "/../flux-2-klein-4b.safetensors")) << "commit URL";
        QTest::newRow("an encoded dot part in the URL") << "url" << QJsonValue(QString(pinned).replace("/x.safetensors", "/%2e%2E/flux-2-klein-4b.safetensors")) << "commit URL";
        QTest::newRow("an encoded slash in the URL") << "url" << QJsonValue(QString(pinned).replace("/x.safetensors", "/a%2Fflux-2-klein-4b.safetensors")) << "commit URL";
        QTest::newRow("an empty part in the URL") << "url" << QJsonValue(QString(pinned).replace("/x.safetensors", "//flux-2-klein-4b.safetensors")) << "commit URL";
        QTest::newRow("an org that is dots") << "url" << QJsonValue(QString(pinned).replace("/acme/", "/../").replace("x.safetensors", "flux-2-klein-4b.safetensors")) << "commit URL";
        QTest::newRow("a control character in the URL") << "url" << QJsonValue(QString(pinned).replace("/x.safetensors", "/flux-2-klein-4b.safetensors%1b")) << "commit URL";
        QTest::newRow("a URL for another file than its name") << "url" << QJsonValue(QString(pinned).replace("x.safetensors", "flux-2-klein-4b-fp8.safetensors")) << "does not end in its file name";
        QTest::newRow("a license with an escape") << "license" << QJsonValue(QString("Apache-2.0") + QChar(0x1b) + "[2J") << "license is not a short plain name";
        QTest::newRow("a license with a bidi mark") << "license" << QJsonValue(QString("Apache") + QChar(0x202e) + "0.2") << "license is not a short plain name";
        QTest::newRow("a license over lines") << "license" << QJsonValue("Apache-2.0\nbuy this") << "license is not a short plain name";
        QTest::newRow("a license that is a paragraph") << "license" << QJsonValue(QString(81, 'x')) << "license is not a short plain name";
        QTest::newRow("a license address with a space") << "license_url" << QJsonValue("https://example.org/a b") << "license_url";
        QTest::newRow("a license address with a control") << "license_url" << QJsonValue(QString("https://example.org/") + QChar(0x1b)) << "license_url";
        QTest::newRow("a file name with a bidi mark") << "name" << QJsonValue(QString("flux-2-klein-4b") + QChar(0x202e) + ".safetensors") << "plain relative";
        QTest::newRow("a file nobody names") << "name" << QJsonValue("mystery.gguf") << "not one of this family";
        QTest::newRow("a parent folder") << "name" << QJsonValue("../flux-2-klein-4b.safetensors") << "plain relative";
        QTest::newRow("a label with a space") << "label" << QJsonValue("full precision") << "label";
        QTest::newRow("no license") << "license" << QJsonValue(QJsonValue::Undefined) << "names no license";
        QTest::newRow("a blank license") << "license" << QJsonValue("  ") << "names no license";
        QTest::newRow("a license that is not text") << "license" << QJsonValue(7) << "names no license";
        QTest::newRow("a license address that is not https") << "license_url" << QJsonValue("http://example.org/l") << "license_url";
        QTest::newRow("a companion that is no id") << "companion" << QJsonValue("../x y") << "companion";
        QTest::newRow("a companion that is not text") << "companion" << QJsonValue(7) << "companion";
        QTest::newRow("an empty list of companions") << "companion" << QJsonValue(QJsonArray()) << "companion";
        QTest::newRow("a list with a companion that is no id") << "companion" << QJsonValue(QJsonArray{"ok-id", "../x"}) << "companion";
        QTest::newRow("a list with a companion that is not text") << "companion" << QJsonValue(QJsonArray{"ok-id", 7}) << "companion";
        QTest::newRow("never tested") << "tested" << QJsonValue(QJsonObject()) << "no test";
        QTest::newRow("tested on no node") << "tested" << QJsonValue(QJsonObject{{"date", "2026-12-03"}, {"nodes", QJsonArray()}}) << "no test";
        QTest::newRow("tested on no day") << "tested" << QJsonValue(QJsonObject{{"date", "2026-13-40"}, {"nodes", QJsonArray{"x"}}}) << "no test";
    }
    void aCuratedVersionThatCannotBeTrustedIsLeftOutAndSaidTheRestStay() {
        QFETCH(QString, field);
        QFETCH(QJsonValue, value);
        QFETCH(QString, why);
        QJsonObject bad = bf16();
        bad.insert(field, value);
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {bad, fp8()}), "flux2-klein-4b", "models/flux2-klein-4b.json");
        QCOMPARE(catalog.all().size(), 1);
        QCOMPARE(catalog.all().first().label, QStringLiteral("fp8"));
        QCOMPARE(catalog.problems().size(), 1);
        QVERIFY2(catalog.problems().first().contains(why) && catalog.problems().first().contains("models/flux2-klein-4b.json"),
                 qPrintable(catalog.problems().first()));
    }

    void aRepeatedLabelOrFileInOneCuratedFileKeepsTheFirst() {
        const ModelCatalog catalog = ModelCatalog::parseFeed(
            familyFile(kKlein, {bf16(), version("BF16", "flux-2-klein-4b-fp8.safetensors", 'c'),
                                version("again", "flux-2-klein-4b-Q8_0.gguf", 'a')}), "flux2-klein-4b", "t");
        QCOMPARE(catalog.all().size(), 1);
        QCOMPARE(catalog.problems().size(), 2);
    }

    void aCuratedFileWhoseFamilyIsNotTheOneItsNameSaysIsLeftOutWhole() {
        const ModelCatalog nine = ModelCatalog::parseFeed(familyFile("FLUX.2 Klein 9B", {bf16()}), "flux2-klein-4b", "t.json");
        QVERIFY(nine.all().isEmpty());
        QCOMPARE(nine.problems().size(), 1);
        QVERIFY2(nine.problems().first().contains("FLUX.2 Klein 9B") && nine.problems().first().contains(kKlein), qPrintable(nine.problems().first()));
        const ModelCatalog unnamed = ModelCatalog::parseFeed(familyFile("Mystery", {bf16()}), "mystery", "t.json");
        QVERIFY(unnamed.all().isEmpty() && unnamed.problems().size() == 1);
        for (const QByteArray &text : {QByteArray("not json"), QByteArray("[]"), QByteArray("{\"family\": \"x\"}")}) {
            const ModelCatalog broken = ModelCatalog::parseFeed(text, "flux2-klein-4b", "t.json");
            QVERIFY(broken.all().isEmpty());
            QCOMPARE(broken.problems().size(), 1);
        }
    }

    // A word of the feed that reaches the window is clean: the family the file claims is cut of escapes and bidi marks in the sentence.
    void theFamilyAFileClaimsIsCleanInTheSentenceAboutIt() {
        const QString dirty = QString("FLUX.2 ") + QChar(0x1b) + "[31m" + QChar(0x202e) + "Klein 9B";
        const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(dirty, {bf16()}), "flux2-klein-4b", "t.json");
        QCOMPARE(catalog.problems().size(), 1);
        const QString sentence = catalog.problems().first();
        QVERIFY2(sentence.contains("FLUX.2 [31mKlein 9B"), qPrintable(sentence));
        for (const QChar c : sentence)
            QVERIFY2(c.category() != QChar::Other_Control && c.category() != QChar::Other_Format, qPrintable(sentence));
    }

    void aFileOverItsLimitsIsRefusedWholeNotRead() {
        QJsonArray many;
        for (int i = 0; i < kFeedVersionLimit; ++i)
            many.append(version(QString("v%1").arg(i), "flux-2-klein-4b-fp8.safetensors", QChar('a' + i % 6)));
        // 64 versions are read (the duplicate files among them are left out, which is another sentence), 65 are refused whole.
        QVERIFY(!ModelCatalog::parseFeed(familyFile(kKlein, many), "flux2-klein-4b", "t.json").problems().join(' ').contains("more than"));
        many.append(version("one-more", "flux-2-klein-4b-fp8.safetensors", 'f'));
        const ModelCatalog tooMany = ModelCatalog::parseFeed(familyFile(kKlein, many), "flux2-klein-4b", "t.json");
        QVERIFY(tooMany.all().isEmpty());
        QCOMPARE(tooMany.problems().size(), 1);
        QVERIFY2(tooMany.problems().first().contains("more than 64 versions"), qPrintable(tooMany.problems().first()));

        QJsonObject padded{{"family", kKlein}, {"resource", kDiffusion}, {"versions", QJsonArray{bf16()}}, {"note", QString(kFeedFileLimit, 'x')}};
        const ModelCatalog big = ModelCatalog::parseFeed(QJsonDocument(padded).toJson(QJsonDocument::Compact), "flux2-klein-4b", "t.json");
        QVERIFY(big.all().isEmpty());
        QVERIFY2(big.problems().first().contains("larger than 256 KB"), qPrintable(big.problems().first()));

        // The folder reader never reads more than one byte past the limit of a file, and says the same.
        QTemporaryDir models;
        writeFile(models.filePath("flux2-klein-4b.json"), QJsonDocument(padded).toJson(QJsonDocument::Compact));
        const ModelCatalog folder = ModelCatalog::readFeedFolder(models.path());
        QVERIFY(folder.all().isEmpty());
        QVERIFY2(folder.problems().join(' ').contains("larger than 256 KB"), qPrintable(folder.problems().join(' ')));
    }

    void aFileNotNamedForAFamilyIdIsLeftOutWhole() {
        for (const QString &id : {QString("Flux2-Klein-4B"), QString("flux2 klein 4b"), QString("flux2.klein-4b"), QString("-flux2")}) {
            const ModelCatalog catalog = ModelCatalog::parseFeed(familyFile(kKlein, {bf16()}), id, "t.json");
            QVERIFY2(catalog.all().isEmpty() && catalog.problems().size() == 1, qPrintable(id));
        }
    }

    // One folder is read the way a person's Fugue reads it, so CI can judge a pull request with it: a file another file of the folder already lists is left out.
    void aFolderLeavesOutAVersionAnotherFileAlreadyLists() {
        QTemporaryDir models;
        writeFile(models.filePath("flux2-klein-4b.json"), familyFile(kKlein, {bf16(), fp8()}));
        // The 9B file lists the 4B bf16 file again, under its own name: the same sha256.
        writeFile(models.filePath("flux2-klein-9b.json"), familyFile("FLUX.2 Klein 9B", {version("bf16", "flux-2-klein-9b.safetensors", 'a'), version("fp8", "flux-2-klein-9b-fp8.safetensors", 'd')}));
        writeFile(models.filePath("publishers.json"), "{\"publishers\": []}");
        const ModelCatalog catalog = ModelCatalog::readFeedFolder(models.path());
        QCOMPARE(catalog.all().size(), 3);
        QVERIFY(catalog.find("feed:flux2-klein-4b:bf16") && catalog.find("feed:flux2-klein-9b:fp8"));
        QVERIFY(!catalog.find("feed:flux2-klein-9b:bf16"));
        QCOMPARE(catalog.problems().size(), 1);
        QVERIFY2(catalog.problems().first().contains("another file"), qPrintable(catalog.problems().first()));
    }

    // The curated layer adds; it never says something else of an entry another layer has, nor lists a file twice.
    void theCuratedLayerIsReadLastAndReplacesNothing() {
        QTemporaryDir user, models;
        writeFile(models.filePath("flux2-klein-4b.json"), familyFile(kKlein, {bf16(), fp8()}));
        writeFile(models.filePath("flux2-klein-9b.json"), "not json"); // one broken file does not break the rest
        writeFile(models.filePath("publishers.json"), "{\"publishers\": []}"); // a check's file, not a model
        writeFile(models.filePath("notes.txt"), "not a catalog");
        QJsonObject mine = entry("feed:flux2-klein-4b:bf16", "mine.safetensors"); // the user's own entry under a curated id
        QJsonObject sameFile = entry("renamed", "renamed.safetensors"); // the user lists the fp8 file under another id
        sameFile.insert("sha256", QString(64, 'b'));
        writeFile(user.filePath("mine.json"), catalogOf({mine, sameFile}));
        const ModelCatalog catalog = ModelCatalog::load(user.path(), {}, models.path());
        QCOMPARE(catalog.find("feed:flux2-klein-4b:bf16")->file, QStringLiteral("mine.safetensors")); // not replaced
        QVERIFY(!catalog.find("feed:flux2-klein-4b:fp8")); // the file is the user's already
        QVERIFY(catalog.find("realesrgan-x4plus")); // Fugue's own stay
        QCOMPARE(catalog.problems().size(), 1);
        QVERIFY2(catalog.problems().first().contains("flux2-klein-9b.json"), qPrintable(catalog.problems().first()));
        // Without a folder named, a load with a user folder reads no curated file.
        const ModelCatalog withoutFolder = ModelCatalog::load(user.path());
        QVERIFY(!withoutFolder.find("feed:flux2-klein-4b:fp8"));
    }

    // The default load reads the folder TemplateLibrary names (here FUGUE_TEMPLATES, the one root a development session reads).
    void aPlainLoadReadsTheCuratedFolderOfTheTemplatesRoot() {
        QTemporaryDir templates;
        writeFile(templates.filePath("models/flux2-klein-4b.json"), familyFile(kKlein, {bf16(), fp8()}));
        qputenv("FUGUE_TEMPLATES", templates.path().toUtf8());
        const QString folder = TemplateLibrary::modelsFolder();
        const ModelCatalog catalog = ModelCatalog::load();
        qunsetenv("FUGUE_TEMPLATES");
        QCOMPARE(folder, templates.filePath("models"));
        QVERIFY(catalog.find("feed:flux2-klein-4b:fp8"));
        const QList<CatalogModel> klein = catalog.forType(kDiffusion);
        QCOMPARE(std::count_if(klein.cbegin(), klein.cend(), [](const CatalogModel &model) { return model.family == kKlein; }), 2);
    }

    void missingListsWhatIsNotOnDiskByNameOrKnownHash() {
        QTemporaryDir dir;
        Registry registry;
        DeclaredPortType declared;
        declared.type = *PortType::parse(kType);
        declared.kind = PortKind::Resource;
        declared.name = "Upscale model";
        declared.folders = {"upscale_models"};
        QVERIFY(registry.add(declared).isEmpty());
        writeFile(dir.filePath("models/upscale_models/a.safetensors"), "x"); // by name
        writeFile(dir.filePath("models/upscale_models/renamed.safetensors"), "yy"); // by remembered hash
        const ModelLibrary library({dir.filePath("models")}, &registry);
        FileHashes hashes(dir.filePath("hashes.json"));
        const QString renamedHash = hashes.hash(dir.filePath("models/upscale_models/renamed.safetensors"));
        QJsonObject byHash = entry("byhash", "other.safetensors");
        byHash.insert("sha256", renamedHash.mid(7));
        const ModelCatalog catalog = ModelCatalog::parse(
            catalogOf({entry("byname"), byHash, entry("absent", "c.safetensors")}), "t");
        const QList<CatalogModel> missing = catalog.missing(kType, library, *PortType::parse(kType), hashes);
        QCOMPARE(missing.size(), 1);
        QCOMPARE(missing.first().id, QString("absent"));
    }
};

QTEST_GUILESS_MAIN(TestModelCatalog)
#include "test_model_catalog.moc"
