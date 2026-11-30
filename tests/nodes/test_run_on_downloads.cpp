// Download on run for a workflow set to Run on a pod, with the real node types and kernels (#765's follow-up): which stage reads which
// model file where (modelReaders), what the pod needs (hostModelNeeds), and the plan the run service offers (planHostDownloads).
// Seam: checkGraph and the run_targets.h functions over a fake provider that describes itself as the pod's helper does; no network, no disk
// beyond a temporary folder.

#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/fake_provider.h"
#include "engine/file_hashes.h"
#include "engine/host_downloads.h"
#include "engine/model_use.h"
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
// `localEncode` its Text Encode is set to this computer.
Document ownersKlein(bool localEncode = false) {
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
            uses.insert(handle.value("hash").toString(), {{"resource", handle.value("resource")}, {"hash", ownFlux}, {"name", "flux-2-klein-4b.safetensors"}});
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

QString dump(const QMap<QString, QString> &pins, const QMap<QString, QStringList> &readers) {
    QStringList lines;
    for (auto pin = pins.cbegin(); pin != pins.cend(); ++pin)
        lines << QStringLiteral("pin %1 -> %2").arg(pin.key(), pin.value());
    for (auto reader = readers.cbegin(); reader != readers.cend(); ++reader)
        lines << QStringLiteral("readers %1 -> [%2]").arg(reader.key().left(16), reader.value().join(QStringLiteral("|")));
    return lines.join('\n');
}

// What the run service does before a run (run_service.cpp, askRemote): the check, the needs the pod lacks (it has nothing), and the plan.
struct Planned {
    GraphCheck check;
    QMap<QString, QStringList> readers;
    QList<HostModelNeed> needs;
    Errors refused;
    HostDownloadPlan plan;
};

Planned plan(Rig &rig, const Document &document, const QString &templateName) {
    Planned made;
    const CompiledGraph graph = compiled(document, rig.registry);
    RunOptions options; // the template's own folder: Load Image finds its inputs/ there; none, and it fails
    if (!templateName.isEmpty())
        options.workflow = fugue_test::sourceDir() + QStringLiteral("/templates/%1/workflow.fugue").arg(templateName);
    made.check = checkGraph(graph, rig.environment(), options);
    made.readers = modelReaders(graph, rig.registry, made.check.pins, made.check.states);
    made.needs = hostModelNeeds(graph, rig.registry, made.check.pins);
    qInfo().noquote() << dump(made.check.pins, made.readers);
    QList<HostModelNeed> lacking;
    made.refused = preRunRefusals(graph, made.check, rig.registry, {}, [](const QString &, const QJsonObject &) { return HostHas::Lacks; }, {},
                                  nullptr, nullptr, &lacking);
    SourceLookup lookup;
    lookup.known = QList<KnownSource>{};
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

    // A stage the check says will not run (here: its style picture is not found, so Load Image fails and all after it are skipped) reads
    // nothing, here or on the pod: it does not count as a reader on this computer for want of a pin.
    void aStageThatWillNotRunReadsNothing() {
        Rig rig;
        const Planned made = plan(rig, kreaSamplerOnPod(), QString());
        QCOMPARE(made.check.states.value("style/sample"), NodeState::Skipped);
        QVERIFY(made.readers.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestRunOnDownloads)
#include "test_run_on_downloads.moc"
