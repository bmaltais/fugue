// Object to 3D (spec 14.7): what the node asks the helper's image.object3d for, what it makes of the splat that comes
// back (the view, the object's mask, the splat with its fitted pose), and the kept splat that lets a new camera draw with
// no job. No model runs: the helper's job is driven through the kernel's request and outputs; the pose search is
// test_splat_pose.cpp's and the drawing test_splat_render.cpp's.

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
#include "engine/model_catalog.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"
#include "engine/scheduler.h"
#include "engine/share_copy.h"
#include "engine/splat_file.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"

#include <vips/vips8>

using namespace fugue;

class TestObject3d : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    ModelCatalog m_catalog = ModelCatalog::load();
    int m_runs = 0;

    // The catalog's file of `id` in its type's folder, its hash remembered (the content does not matter to the node).
    QString place(const QString &id) {
        const CatalogModel *model = m_catalog.find(id);
        if (!model)
            qFatal("no catalog entry %s", qPrintable(id));
        const QString folder = model->resource == "fugue/triposplat-part" ? "triposplat-parts" : "triposplat";
        const QString path = dataDir() + "/models/" + folder + "/" + model->file;
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("onnx") != 4)
            qFatal("cannot write %s", qPrintable(path));
        file.close();
        m_hashes.remember(path, "sha256:" + model->sha256);
        return path;
    }
    QJsonObject model() { return m_catalog.find("triposplat-flow-fp16-onnx")->handle(); }
    NodeContext context(Values inputs) {
        const NodeType *type = m_registry.nodeType("fugue/object-3d");
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("object");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    // A 64 x 48 photo; with alpha, a cut-out square in its middle.
    MediaHandle photo(bool alpha) {
        const QString path = m_dir.filePath(QString("photo%1.png").arg(++m_runs));
        std::vector<unsigned char> pixels;
        const int bands = alpha ? 4 : 3;
        for (int y = 0; y < 48; ++y)
            for (int x = 0; x < 64; ++x) {
                pixels.insert(pixels.end(), {200, 100, 50});
                if (alpha)
                    pixels.push_back(x >= 22 && x < 42 && y >= 14 && y < 34 ? 255 : 0);
            }
        vips::VImage::new_from_memory(pixels.data(), pixels.size(), 64, 48, bands, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB))
            .write_to_file(QFile::encodeName(path).constData());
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
    ProviderKernel &kernel() { return *m_kernels.provider("fugue/object-3d"); }
    // What the helper would write: a flat square of splats about the origin, with its predicted camera.
    JobResult helperResult(const NodeContext &c) {
        splats::Cloud cloud;
        for (int j = -5; j <= 5; ++j)
            for (int i = -5; i <= 5; ++i) {
                cloud.xyz.insert(cloud.xyz.end(), {i / 10.0f, j / 10.0f, 0});
                cloud.scale.insert(cloud.scale.end(), {0.05f, 0.05f, 0.05f});
                cloud.rotation.insert(cloud.rotation.end(), {1, 0, 0, 0});
                cloud.colour.insert(cloud.colour.end(), {0.8f, 0.4f, 0.2f});
                cloud.opacity.push_back(0.95f);
            }
        const QString path = QDir(c.workDir).filePath("splat.ply");
        std::string error;
        if (!splats::write(path.toStdString(), cloud, &error,
                           {"fugue splat {\"camera\":{\"yaw\":0,\"pitch\":0,\"distance\":3,\"fov\":30},\"crop\":[20,12,44,36]}"}))
            qFatal("%s", error.c_str());
        JobResult job;
        job.outputs = QJsonObject{{"splat", QJsonObject{{"path", path}}}};
        return job;
    }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
        place("triposplat-flow-fp16-onnx");
        for (const QString &id : m_catalog.find("triposplat-flow-fp16-onnx")->companions)
            place(id);
    }
    void init() { QDir(cacheDir() + "/splats").removeRecursively(); }

    void itsFaceIsAViewportShownInTheDefaultPictureMode() {
        const NodeType *type = m_registry.nodeType("fugue/object-3d");
        QVERIFY(type);
        QVERIFY(showsPicture(PictureMode::Smart, pictureRole(*type), isInputNode(*type), PictureOverride::Default));
    }

    void asksTheHelperForTheObjectWithTheModelsFiveGraphs() {
        NodeContext c = context({{"image", Value(photo(true))}, {"model", Value(model())}});
        const Result<JobRequest> asked = kernel().request(c, selection());
        QVERIFY2(asked.ok(), qPrintable(asked.ok() ? QString() : asked.errors().first().message));
        QCOMPARE(asked->capability, QStringLiteral("image.object3d"));
        const QJsonObject files = asked->params.value("context").toObject();
        for (const char *key : {"flow_path", "dinov3_path", "vae_path", "octree_path", "gs_path"})
            QVERIFY2(QFileInfo::exists(files.value(key).toString()), key);
        QCOMPARE(asked->params.value("seed").toInt(), 42);
        QCOMPARE(asked->params.value("steps").toInt(), 20);
        // A paired host gets handles it resolves in its own folders.
        const Result<JobRequest> remote = kernel().request(c, selection(false));
        QVERIFY(remote.ok());
        const QJsonObject gs = remote->params.value("context").toObject().value("gs_path").toObject();
        QCOMPARE(gs.value("name").toString(), QStringLiteral("triposplat_gs.onnx"));
        QVERIFY(gs.value("sha256").toString().startsWith("sha256:"));
    }

    void aFileMissingBesideTheModelIsSaidBeforeAnything() {
        const QString weights = place("triposplat-gs-onnx-data");
        QVERIFY(QFile::remove(weights));
        const Errors found = kernel().check(context({{"model", Value(model())}}));
        place("triposplat-gs-onnx-data");
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().code, QStringLiteral("model_missing"));
        QVERIFY(found.first().message.contains("triposplat_gs.onnx.data"));
    }

    void aPoseThatWasNotFoundIsSaidAndNotKept() {
        const Value picture(photo(true));
        NodeContext c = context({{"image", picture}, {"model", Value(model())}});
        const JobResult job = helperResult(c);
        // A camera that looks past the object: nothing is drawn, so nothing fits.
        splats::Cloud far;
        far.xyz = {0, 0, 0};
        far.scale = {0.05f, 0.05f, 0.05f};
        far.rotation = {1, 0, 0, 0};
        far.colour = {0.8f, 0.4f, 0.2f};
        far.opacity = {0.0f};
        std::string error;
        QVERIFY(splats::write(QDir(c.workDir).filePath("splat.ply").toStdString(), far, &error,
                              {"fugue splat {\"camera\":{\"yaw\":0,\"pitch\":0,\"distance\":3,\"fov\":30},\"crop\":[20,12,44,36]}"}));
        const Result<Values> made = kernel().outputs(c, selection(), job);
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        QCOMPARE(made.warnings().size(), 1);
        QCOMPARE(made.warnings().first().code, QStringLiteral("pose_not_found"));
        // The splat is kept (no new job), its pose is not: the next camera searches again.
        const QDir splats(cacheDir() + "/splats");
        QCOMPARE(splats.entryList({"*.ply"}).size(), 1);
        QVERIFY(splats.entryList({"*.json"}).isEmpty());
        NodeContext turned = context({{"image", picture}, {"model", Value(model())}, {"azimuth", Value(30.0)}});
        const Result<JobRequest> none = kernel().request(turned, selection());
        QVERIFY(none.ok());
        QVERIFY(none->capability.isEmpty());
        const Result<Values> again = kernel().outputs(turned, selection(), JobResult{});
        QVERIFY(again.ok());
        QCOMPARE(again.warnings().size(), 1);
    }

    void aCancelDuringTheSearchEndsTheNodeAndKeepsTheSplat() {
        NodeContext c = context({{"image", Value(photo(true))}, {"model", Value(model())}});
        c.cancelled = [] { return true; };
        const Result<Values> made = kernel().outputs(c, selection(), helperResult(c));
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("cancelled"));
        const QDir splats(cacheDir() + "/splats");
        QCOMPARE(splats.entryList({"*.ply"}).size(), 1);
        QVERIFY(splats.entryList({"*.json"}).isEmpty());
    }

    void aPictureWithNoTransparencyIsRefusedBeforeTheModelsLoad() {
        const Result<JobRequest> asked = kernel().request(context({{"image", Value(photo(false))}, {"model", Value(model())}}), selection());
        QVERIFY(!asked.ok());
        QCOMPARE(asked.errors().first().input, QStringLiteral("image"));
    }

    void drawsTheViewAndKeepsTheSplatForANewCamera() {
        const Value picture(photo(true));
        NodeContext c = context({{"image", picture}, {"model", Value(model())}});
        const Result<Values> made = kernel().outputs(c, selection(), helperResult(c));
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        QCOMPARE(made->value("view").media().image().value().width(), 64);
        // The first view is the photo's: the mask is where the cut-out was.
        const vips::VImage mask = made->value("mask").media().image().value();
        QVERIFY(mask.getpoint(32, 24).at(0) > 0.8);
        QVERIFY(mask.getpoint(4, 4).at(0) < 0.2);
        const QJsonObject splat = made->value("splat").json().toObject();
        QCOMPARE(splat.value("data").toString(), QStringLiteral("fugue/splat"));
        QVERIFY(QFileInfo::exists(splat.value("path").toString()));
        const QJsonObject pose = splat.value("meta").toObject().value("pose").toObject();
        QVERIFY(pose.value("iou").toDouble() > 0.8);
        QCOMPARE(pose.value("width").toInt(), 64);

        NodeContext turned = context({{"image", picture}, {"model", Value(model())}, {"azimuth", Value(60.0)}});
        const Result<JobRequest> none = kernel().request(turned, selection());
        QVERIFY(none.ok());
        QVERIFY(none->capability.isEmpty());
        const Result<Values> again = kernel().outputs(turned, selection(), JobResult{});
        QVERIFY(again.ok());
        QCOMPARE(again->value("splat").json().toObject().value("meta").toObject().value("pose").toObject(), pose);
        // Another seed is another object.
        const Result<JobRequest> other =
            kernel().request(context({{"image", picture}, {"model", Value(model())}, {"seed", Value(7.0)}}), selection());
        QVERIFY(other.ok());
        QCOMPARE(other->capability, QStringLiteral("image.object3d"));
    }
};

QTEST_GUILESS_MAIN(TestObject3d)
#include "test_object_3d.moc"
