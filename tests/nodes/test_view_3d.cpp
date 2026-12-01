// 3D View (spec 14.6): what the node asks the helper's image.reconstruct for, what it makes of the cloud that comes
// back (the view, its blank areas, the cloud itself), and the kept cloud that lets a new camera draw with no job.
// No model runs: the helper's job is driven through the kernel's request and outputs; the drawing is
// test_view_render.cpp's.

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/app_binding.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/fake_provider.h"
#include "engine/file_hashes.h"
#include "engine/groups.h"
#include "engine/input_binding.h"
#include "engine/media.h"
#include "engine/model_library.h"
#include "engine/node_picture.h"
#include "engine/paths.h"
#include "engine/picture_identity.h"
#include "engine/points_file.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"
#include "engine/scheduler.h"
#include "engine/share_copy.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"

#include <vips/vips8>

using namespace fugue;

namespace {

// The catalog's VGGT graph and weights (src/catalog/vggt-models.json).
const QString kGraphHash = QStringLiteral("sha256:11cd925f23b9796a863e02dbfb17f5fc037a89430ad94f5a6fc19d6512b1c599");
const QString kWeightsHash = QStringLiteral("sha256:1054d341b8dee016dc7a2b1c2f1515d138d567472a4cbef4971b546f2cc3cce9");

} // namespace

class TestView3d : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;
    QStringList m_finished; // the fake provider's jobs answered

    NodeContext context(Values inputs) {
        const NodeType *type = m_registry.nodeType("fugue/view-3d");
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("view");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    // A file in the vggt folder, its hash remembered as `hash` (the content does not matter to the node).
    QString modelFile(const QString &name, const QString &hash) {
        const QString path = dataDir() + "/models/vggt/" + name;
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("onnx") != 4)
            qFatal("cannot write %s", qPrintable(path));
        file.close();
        m_hashes.remember(path, hash);
        return path;
    }
    QJsonObject model() {
        modelFile("vggt_fp16.onnx", kGraphHash);
        return QJsonObject{{"resource", "fugue/vggt-model"}, {"hash", kGraphHash}, {"name", "vggt_fp16.onnx"}};
    }
    // A photo file of `format` (png or jpg), probed as a run gives it to the node (with its hash).
    MediaHandle photo(const QString &format, int value = 90) {
        const QString path = m_dir.filePath(QString("photo%1.%2").arg(++m_runs).arg(format));
        (vips::VImage::black(32, 16, vips::VImage::option()->set("bands", 3)) + value).cast(VIPS_FORMAT_UCHAR).write_to_file(QFile::encodeName(path).constData());
        return MediaHandle::probe(MediaType::Image, path, m_hashes).value();
    }
    Selection selection(bool shares = true) {
        Selection chosen;
        chosen.instance = QStringLiteral("local");
        chosen.engine = QStringLiteral("fugue-helper");
        chosen.model.status = ModelStatus::Ready;
        chosen.sharesFilesystem = shares;
        return chosen;
    }
    ProviderKernel &kernel() { return *m_kernels.provider("fugue/view-3d"); }
    // What the helper would write: a flat wall filling the 32 x 16 photo, a point every 2 pixels (as VGGT's grid is
    // coarser than the photo), into the job's folder as points.ply.
    JobResult helperResult(const NodeContext &c) {
        points::Cloud cloud;
        cloud.source = view3d::Source{32, 16, 30, 30, 15.5, 7.5, 2.0};
        for (int v = 0; v < 16; v += 2)
            for (int u = 0; u < 32; u += 2) {
                const view3d::Vec3 p = view3d::unproject(cloud.source, u + 0.5, v + 0.5, 2.0);
                cloud.xyz.insert(cloud.xyz.end(), {float(p[0]), float(p[1]), float(p[2])});
                cloud.rgb.insert(cloud.rgb.end(), {200, 100, 50});
            }
        const QString path = QDir(c.workDir).filePath("points.ply");
        std::string error;
        if (!points::write(path.toStdString(), cloud, &error))
            qFatal("%s", error.c_str());
        JobResult job;
        job.outputs = QJsonObject{{"points", QJsonObject{{"path", path}}}};
        return job;
    }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
        modelFile("vggt_fp16.onnx_data", kWeightsHash);
    }
    // Each test starts with no kept cloud: the test's HOME stays between runs of the binary (build/test-home), so a cloud kept
    // by the last run made a second run's first reconstruct a cache hit.
    void init() { QDir(cacheDir() + "/points").removeRecursively(); }

    // Its face is its viewport (spec 14.6), so the default picture mode shows it though the node is a transform: hidden,
    // the canvas got no cloud for the face and the owner saw an empty node.
    void itsFaceIsShownInTheDefaultPictureMode() {
        const NodeType *type = m_registry.nodeType("fugue/view-3d");
        QVERIFY(type);
        QVERIFY(showsPicture(PictureMode::Smart, pictureRole(*type), isInputNode(*type), PictureOverride::Default));
    }
    void asksTheHelperToReconstructThePhotoWithTheModel() {
        QCOMPARE(kernel().requirement(*m_registry.nodeType("fugue/view-3d"), {}).capability, QString("image.reconstruct"));
        const MediaHandle png = photo("png");
        NodeContext c = context({{"image", Value(png)}, {"model", Value(model())}});
        const Result<JobRequest> r = kernel().request(c, selection());
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QCOMPARE(r->capability, QString("image.reconstruct"));
        QCOMPARE(r->params.value("context").toObject().value("model_path").toString(), dataDir() + "/models/vggt/vggt_fp16.onnx");
        QCOMPARE(r->inputs.value("image").toObject().value("path").toString(), png.path()); // a PNG as it is
        // Another format is written as a PNG the helper reads; a paired host gets the model's handle to find.
        NodeContext jpeg = context({{"image", Value(photo("jpg"))}, {"model", Value(model())}});
        const Result<JobRequest> j = kernel().request(jpeg, selection(false));
        QVERIFY(j.ok());
        QCOMPARE(j->inputs.value("image").toObject().value("path").toString(), QDir(jpeg.workDir).filePath("photo.png"));
        QVERIFY(QFile::exists(QDir(jpeg.workDir).filePath("photo.png")));
        QCOMPARE(j->params.value("context").toObject().value("model_path").toObject().value("sha256").toString(), kGraphHash);
    }

    void theWeightsMissingBesideTheGraphAreSaidBeforeAnything() {
        QFile::rename(dataDir() + "/models/vggt/vggt_fp16.onnx_data", dataDir() + "/models/vggt.away");
        NodeContext c = context({{"image", Value(photo("png", 91))}, {"model", Value(model())}});
        const Result<JobRequest> r = kernel().request(c, selection());
        const Errors checked = kernel().check(c);
        QFile::rename(dataDir() + "/models/vggt.away", dataDir() + "/models/vggt/vggt_fp16.onnx_data");
        QVERIFY(!r.ok());
        QCOMPARE(r.errors().value(0).code, QString("model_missing"));
        QCOMPARE(r.errors().value(0).input, QString("model"));
        QVERIFY2(r.errors().value(0).message.contains("vggt_fp16.onnx_data"), qPrintable(r.errors().value(0).message));
        QCOMPARE(checked.value(0).code, QString("model_missing"));
        QVERIFY(kernel().check(c).isEmpty()); // back beside it
        // Get ready lists the weights with the graph: the catalog's companion.
        const QJsonObject companion = catalogCompanion(model());
        QCOMPARE(companion.value("hash").toString(), kWeightsHash);
        QCOMPARE(companion.value("resource").toString(), QString("fugue/vggt-weights"));
        QVERIFY(companion.value("source").toString().endsWith("/vggt_fp16.onnx_data"));
    }

    void drawsTheViewItsBlankAreasAndPutsOutTheCloud() {
        NodeContext c = context({{"image", Value(photo("png", 92))}, {"model", Value(model())}});
        c.inputs.insert("azimuth", Value(25.0));
        QVERIFY(kernel().request(c, selection()).ok());
        const Result<Values> out = kernel().outputs(c, selection(), helperResult(c));
        QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
        const QJsonObject points = out->value("points").json().toObject();
        QCOMPARE(points.value("data").toString(), QString("fugue/points"));
        QCOMPARE(points.value("path").toString(), QDir(c.workDir).filePath("points.ply"));
        // The photo's size (under a megapixel); turned, the wall leaves a blank at one side, black in the view and white in
        // the mask, and the wall in the middle keeps its colour.
        const vips::VImage view = out->value("view").media().image().value();
        const vips::VImage mask = out->value("mask").media().image().value();
        QCOMPARE(view.width(), 32);
        QCOMPARE(view.height(), 16);
        QCOMPARE(mask.bands(), 1);
        const double scale = view.format() == VIPS_FORMAT_UCHAR ? 1.0 : 255.0;
        QVERIFY(mask.max() * scale > 254);
        QVERIFY(mask.min() * scale < 1);
        QVERIFY(std::abs(view.extract_area(14, 6, 4, 4)[0].avg() * scale - 200) < 2);
        // With the neutral camera the photo comes back whole: nothing blank.
        NodeContext neutral = context({{"image", Value(photo("png", 92))}, {"model", Value(model())}});
        QCOMPARE(kernel().request(neutral, selection()).value().capability, QString()); // the same photo: kept
        const Result<Values> whole = kernel().outputs(neutral, selection(), JobResult{});
        QVERIFY(whole.ok());
        QCOMPARE(whole->value("mask").media().image().value().max(), 0.0);
    }

    void aNewCameraOnTheSamePhotoAndModelAsksForNoJob() {
        const MediaHandle image = photo("png", 93);
        NodeContext first = context({{"image", Value(image)}, {"model", Value(model())}});
        QCOMPARE(kernel().request(first, selection()).value().capability, QString("image.reconstruct"));
        QVERIFY(kernel().outputs(first, selection(), helperResult(first)).ok());
        NodeContext moved = context({{"image", Value(image)}, {"model", Value(model())}});
        moved.inputs.insert("elevation", Value(10.0));
        const Result<JobRequest> again = kernel().request(moved, selection());
        QVERIFY(again.ok());
        QVERIFY(again->capability.isEmpty()); // no job: the kept cloud is copied in and drawn
        QVERIFY(QFile::exists(QDir(moved.workDir).filePath("points.ply")));
        const Result<Values> out = kernel().outputs(moved, selection(), JobResult({}, {}, QJsonObject{{"seconds", 0.0}}));
        QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
        // Another photo is not served from it.
        NodeContext other = context({{"image", Value(photo("png", 94))}, {"model", Value(model())}});
        QCOMPARE(kernel().request(other, selection()).value().capability, QString("image.reconstruct"));
    }

    // A camera set for another photo (`source`) does not apply: the photo is seen from its own view in that same run (owner, 2026-12-01).
    void aCameraSetForAnotherPhotoDrawsThePhotosOwnView() {
        const MediaHandle image = photo("png", 96);
        const QString identity = pictureIdentity(image.hash());
        const auto meant = [&](const QString &source, const QSet<QString> &linked = {}) {
            NodeContext c = context({{"image", Value(image)}, {"model", Value(model())}, {"azimuth", Value(25.0)}, {"lens", Value(2.0)}, {"source", Value(source)}});
            c.linkedInputs = linked;
            return kernel().effectiveInputs(c, nullptr);
        };
        for (const QString &kept : {QString(), identity}) { // not set for any photo yet, or for this one
            QCOMPARE(meant(kept).value("azimuth").number(), 25.0);
            QCOMPARE(meant(kept).value("source").text(), QString()); // never in the key
        }
        const Values other = meant(QStringLiteral("another"));
        QCOMPARE(other.value("azimuth").number(), 0.0);
        QCOMPARE(other.value("distance").number(), 1.0);
        QCOMPARE(other.value("lens").number(), 1.0);
        QCOMPARE(other.value("source").text(), QString());
        QCOMPARE(meant(QStringLiteral("another"), {"elevation"}).value("azimuth").number(), 25.0); // a number linked
        // What the run then makes is whole, and the cloud says whose photo it is.
        NodeContext c = context({{"image", Value(image)}, {"model", Value(model())}});
        c.inputs = other;
        QVERIFY(kernel().request(c, selection()).ok());
        const Result<Values> out = kernel().outputs(c, selection(), helperResult(c));
        QVERIFY(out.ok());
        QCOMPARE(out->value("mask").media().image().value().max(), 0.0);
        QCOMPARE(out->value("points").json().toObject().value("meta").toObject().value("photo").toString(), identity);
    }

    // A camera given from outside the graph (an app form, --set, a sweep) is for the photo of that run.
    void aCameraGivenFromOutsideIsForThatRunsPhoto() {
        Node node;
        node.type = QStringLiteral("fugue/view-3d");
        node.inputs.insert("source", InputValue::literal("another"));
        setNodeInput(node, "blank_areas", "smooth");
        QVERIFY(node.inputs.contains("source"));
        setNodeInput(node, "azimuth", 30);
        QVERIFY(!node.inputs.contains("source"));
        QCOMPARE(node.inputs.value("azimuth").literal().toDouble(), 30.0);
    }

    // Another shape (owner, 2026-12-01): the size is known before the run and is the one made; the photo's own is as ever.
    void anotherShapeIsPredictedAndMade() {
        const auto make = [&](const Values &shape, PictureSizes *predicted) {
            Values inputs{{"image", Value(photo("png", 97))}, {"model", Value(model())}};
            inputs.insert(shape);
            NodeContext c = context(inputs);
            c.inputSizes.insert("image", QSize(32, 16));
            *predicted = kernel().outputSizes(c);
            if (!kernel().request(c, selection()).ok())
                return Result<Values>(makeError("node_failed", "request"));
            return kernel().outputs(c, selection(), helperResult(c));
        };
        PictureSizes predicted;
        for (const auto &[shape, size] : {std::pair{Values{}, QSize(32, 16)}, std::pair{Values{{"aspect", Value("9:16")}}, QSize(16, 32)},
                                          std::pair{Values{{"aspect", Value("custom")}, {"width", Value(96)}, {"height", Value(200)}}, QSize(96, 200)}}) {
            const Result<Values> out = make(shape, &predicted);
            QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
            for (const char *name : {"view", "mask"}) {
                const MediaHandle made = out->value(name).media();
                QCOMPARE(QSize(made.width(), made.height()), size);
                QCOMPARE(predicted.value(name), size);
            }
        }
        // Above and below the photo is blank: black, and white in the mask.
        const Result<Values> tall = make({{"aspect", Value("custom")}, {"width", Value(96)}, {"height", Value(200)}}, &predicted);
        QCOMPARE(tall->value("view").media().image().value().extract_area(0, 0, 96, 60).max(), 0.0);
        QVERIFY(tall->value("mask").media().image().value().extract_area(0, 0, 96, 60).min() > 0);
        // A linked word that is no shape, and a size not known, are said and not guessed.
        const Result<Values> wrong = make({{"aspect", Value("wide")}}, &predicted);
        QVERIFY(!wrong.ok());
        QCOMPARE(wrong.errors().value(0).input, QString("aspect"));
        QVERIFY(predicted.isEmpty());
        QVERIFY(kernel().outputSizes(context({})).isEmpty());
    }

    // An app's form is the camera the person sees: also a field left as the workflow has it (35), on another photo than `source`'s.
    void anAppsUntouchedCameraIsDrawnOnAnotherPhoto() {
        const MediaHandle image = photo("png", 101);
        const QByteArray text = R"({"fugue": 1,
            "app": {"format": 1, "title": "Turn", "defaultView": "app",
                    "inputs": [{"role": "image", "targets": ["load.file"]}, {"name": "azimuth", "targets": ["view.azimuth"]}],
                    "outputs": [{"node": "show"}]},
            "graph": {"nodes": {
              "load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "a.png"}},
              "view": {"type": "fugue/view-3d", "version": "1.2.0", "inputs": {"image": {"from": "load.image"}, "azimuth": 35, "source": "another"}},
              "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "view.view"}}}}}})";
        const Result<Document> document = Document::load(text);
        QVERIFY(document.ok());
        const auto app = app::appOf(*document);
        QVERIFY(app.ok() && app->has_value());
        const Result<Document> bound = app::bindApp(*document, **app, {});
        QVERIFY(bound.ok());
        const Node view = bound->graph.nodes.value("view");
        NodeContext c = context({{"image", Value(image)}, {"model", Value(model())}, {"azimuth", Value(view.inputs.value("azimuth").literal())},
                                 {"source", Value(view.inputs.value("source").literal().toString())}});
        QCOMPARE(kernel().effectiveInputs(c, nullptr).value("azimuth").number(), 35.0);
    }

    // The photo binding is the top level's: a group's definition is every instance's, so `source` in it is another instance's photo.
    void aGroupHasNoPhotoBinding() {
        const Result<Document> document = Document::load(R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "a.png"}},
            "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "b.png"}},
            "view": {"type": "fugue/view-3d", "version": "1.2.0", "inputs": {"image": {"from": "a.image"}, "azimuth": 35, "source": "aaa",
                     "model": {"resource": "fugue/vggt-model", "name": "x", "hash": "sha256:11cd925f23b9796a863e02dbfb17f5fc037a89430ad94f5a6fc19d6512b1c599"}}},
            "crop": {"type": "fugue/crop", "version": "1.1.0", "inputs": {"image": {"from": "view.view"}, "x": 3, "source": "bbb"}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "crop.image"}}}}}})");
        QVERIFY(document.ok());
        // Make group takes it away, and says nothing (no thawed node).
        const Result<GroupMade> made = makeGroup(*document, {"view", "crop"}, m_registry);
        QVERIFY(made.ok());
        QVERIFY(made->thawed.isEmpty());
        Document grouped = made->document;
        QCOMPARE(grouped.groups.size(), 1);
        for (const Node &node : std::as_const(grouped.groups.first().nodes))
            QVERIFY(!node.inputs.contains("source"));
        // One a file still has is dropped by the compile, in every instance; the top level's stays.
        const QString group = grouped.groups.firstKey();
        for (Node &node : grouped.groups[group].nodes)
            node.inputs.insert("source", InputValue::literal("another instance's"));
        grouped.graph.nodes.insert("top", document->graph.nodes.value("view"));
        grouped.graph.nodes.insert("look", [] { Node n; n.type = "fugue/preview"; n.version = Version{1, 0, 0}; n.inputs.insert("value", InputValue::link({"top", "view"})); return n; }());
        const Compilation compiled = compile(grouped, m_registry);
        QVERIFY2(compiled.ok(), qPrintable(compiled.errors().value(0).message));
        int inside = 0;
        for (auto it = compiled->nodes.cbegin(); it != compiled->nodes.cend(); ++it)
            if (it->type == QLatin1String("fugue/view-3d") || it->type == QLatin1String("fugue/crop")) {
                inside += it.key().contains('/');
                QCOMPARE(it->inputs.contains("source"), !it.key().contains('/'));
            }
        QCOMPARE(inside, 2);
    }

    // What leaves the machine says nothing of a picture that stays: the share copy and a saved own template have no `source`.
    void aShareCopyHasNoPhotoBinding() {
        const QByteArray text = R"({"fugue": 1, "graph": {"nodes": {
            "view": {"type": "fugue/view-3d", "version": "1.2.0", "inputs": {"azimuth": 35, "source": "aaa"}},
            "crop": {"type": "fugue/crop", "version": "1.1.0", "inputs": {"x": 3, "source": "bbb"}},
            "other": {"type": "fugue/stitch", "version": "1.0.0", "inputs": {"source": "mine"}}}}})";
        const QJsonObject nodes = shareCopy(QJsonDocument::fromJson(text).object(), m_registry).value("graph").toObject().value("nodes").toObject();
        const auto inputs = [&](const char *node) { return nodes.value(node).toObject().value("inputs").toObject(); };
        QVERIFY(!inputs("view").contains("source") && !inputs("crop").contains("source"));
        QCOMPARE(inputs("view").value("azimuth").toDouble(), 35.0);
        QCOMPARE(inputs("other").value("source").toString(), QString("mine"));
    }

    // End to end through the scheduler: the run that brings another photo, and the workflow as the canvas resets it after, are one key;
    // so is a starting camera before and after its first photo is recorded. The run says that it drew another camera.
    void theResetWorkflowIsACacheHitOfTheRunThatBroughtThePhoto() {
        const MediaHandle image = photo("png", 102);
        const QString identity = pictureIdentity(image.hash());
        const QJsonObject vggt = model();
        auto provider = std::make_shared<FakeProvider>([] {
            Description d;
            d.engine = QStringLiteral("fake");
            CapabilityOffer offer;
            offer.capability = QStringLiteral("image.reconstruct");
            OfferedModel m;
            m.handle = QJsonObject{{"resource", "fugue/vggt-model"}, {"name", "vggt_fp16.onnx"}, {"hash", kGraphHash}};
            m.status = ModelStatus::Ready;
            offer.models << m;
            d.capabilities << offer;
            return d;
        }());
        ProviderInstance instance;
        instance.name = QStringLiteral("here");
        instance.type = QStringLiteral("omarchy");
        QVERIFY(!hasErrors(m_registry.setProviders({ProviderEntry{instance, provider}})));
        ResultCache cache(m_dir.filePath("results"));
        ResidentModels models;
        RunEnvironment env;
        env.registry = &m_registry;
        env.kernels = &m_kernels;
        env.cache = &cache;
        env.hashes = &m_hashes;
        env.models = &models;
        const auto graph = [&](const QJsonObject &camera) {
            QJsonObject view{{"image", QJsonObject{{"from", "load.image"}}}, {"model", vggt}};
            for (auto it = camera.begin(); it != camera.end(); ++it)
                view.insert(it.key(), it.value());
            const Result<Document> document = Document::fromJson({{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{
                {"load", QJsonObject{{"type", "fugue/load-image"}, {"version", "1.1.0"}, {"inputs", QJsonObject{{"file", image.path()}}}}},
                {"view", QJsonObject{{"type", "fugue/view-3d"}, {"version", "1.2.0"}, {"inputs", view}}},
                {"show", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "view.view"}}}}}}}}}}}});
            return compile(*document, m_registry);
        };
        const auto run = [&](const QJsonObject &camera) {
            const Compilation compiled = graph(camera);
            if (!compiled.ok())
                qFatal("%s", qPrintable(compiled.errors().value(0).message));
            const RunFolder folder = RunFolder::create(m_dir.filePath("runs")).value();
            Run run(*compiled, folder, env);
            run.start();
            const bool ended = QTest::qWaitFor([&] {
                for (const QString &job : provider->jobs())
                    if (!m_finished.contains(job)) {
                        m_finished << job;
                        NodeContext at;
                        at.workDir = provider->submitted(job).outputDir;
                        QFile cloud(helperResult(at).outputs.value("points").toObject().value("path").toString());
                        if (cloud.open(QIODevice::ReadOnly))
                            provider->finish(job, {{"points.ply", cloud.readAll()}});
                    }
                return run.isFinished();
            });
            if (!ended || run.outcome().status != RunStatus::Ok)
                qWarning("%s", qPrintable(run.outcome().errors.value(0).message));
            QStringList viewEvents, warned;
            for (const QJsonObject &event : folder.events())
                if (event.value("node") == QLatin1String("view") && event.value("event").toString().startsWith("node."))
                    viewEvents << event.value("event").toString();
            for (const Error &error : run.outcome().errors)
                warned << error.node + ':' + error.code;
            return std::pair{viewEvents.value(viewEvents.size() - 1), warned};
        };
        const QJsonObject moved{{"azimuth", 13.6}, {"elevation", 40.5}, {"source", "another photo"}};
        const auto brought = run(moved);
        QCOMPARE(brought.first, QString("node.done"));
        QCOMPARE(brought.second, QStringList{"view:camera_of_another_photo"});
        const QJsonObject reset{{"azimuth", 0}, {"elevation", 0}, {"roll", 0}, {"distance", 1}, {"target_x", 0}, {"target_y", 0}, {"target_z", 0}, {"lens", 1}, {"source", identity}};
        const auto after = run(reset);
        QCOMPARE(after.first, QString("node.cached"));
        QCOMPARE(after.second, QStringList{});
        // A cached run of another photo's camera says it too.
        QCOMPARE(run(moved), (std::pair{QString("node.cached"), QStringList{"view:camera_of_another_photo"}}));
        // The first photo of a starting camera, recorded after the run.
        QCOMPARE(run({{"azimuth", 20}}).first, QString("node.done"));
        QCOMPARE(run({{"azimuth", 20}, {"source", identity}}).first, QString("node.cached"));
        const GraphCheck check = checkGraph(*graph({{"azimuth", 20}, {"source", identity}}), env);
        QCOMPARE(check.states.value("view"), NodeState::Cached);
    }

    void smoothFillsTheBlankAreasButTheMaskIsTheSame() {
        const MediaHandle image = photo("png", 95);
        Values in{{"image", Value(image)}, {"model", Value(model())}, {"azimuth", Value(30.0)}};
        NodeContext black = context(in);
        QVERIFY(kernel().request(black, selection()).ok());
        const Result<Values> a = kernel().outputs(black, selection(), helperResult(black));
        in.insert("blank_areas", Value(QStringLiteral("smooth")));
        NodeContext smooth = context(in);
        QVERIFY(kernel().request(smooth, selection()).value().capability.isEmpty());
        const Result<Values> b = kernel().outputs(smooth, selection(), JobResult{});
        QVERIFY(a.ok() && b.ok());
        QCOMPARE(a->value("mask").media().image().value().avg(), b->value("mask").media().image().value().avg());
        QVERIFY(b->value("view").media().image().value().avg() > a->value("view").media().image().value().avg());
    }
};

QTEST_GUILESS_MAIN(TestView3d)
#include "test_view_3d.moc"
