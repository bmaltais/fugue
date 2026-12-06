// Depth Estimate (spec 14.1): what the node asks the helper's image.depth for (the capability, the model as a path here and a handle for a
// host, the resolution), what it makes of the depth picture that comes back, and the catalog that offers its model. No model runs: the
// helper's job is driven through the kernel's request and outputs; the stage's numbers are helper/test/depth_test.cpp's.

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/model_catalog.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"

#include <vips/vips8>

using namespace fugue;

namespace {
const QString kModelHash = QStringLiteral("sha256:afb6a5c28f3b6bf1618c6e43f02073ef9dfdc70e937502d51603e57b0a1df10c"); // the Small file
}

class TestDepth : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;

    NodeContext context(Values inputs) {
        const NodeType *type = m_registry.nodeType("fugue/depth");
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("depth");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    QJsonObject model() {
        const QString path = dataDir() + "/models/depth-anything/depth-anything-v2-small.onnx";
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("onnx") != 4)
            qFatal("cannot write %s", qPrintable(path));
        file.close();
        m_hashes.remember(path, kModelHash);
        return QJsonObject{{"resource", "fugue/depth-anything-model"}, {"hash", kModelHash}, {"name", "depth-anything-v2-small.onnx"}};
    }
    MediaHandle png(const QString &name, int width, int height, int value, int bands) {
        const QString path = m_dir.filePath(name);
        (vips::VImage::black(width, height, vips::VImage::option()->set("bands", bands)) + value).cast(VIPS_FORMAT_UCHAR).write_to_file(QFile::encodeName(path).constData());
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
    ProviderKernel &kernel() { return *m_kernels.provider("fugue/depth"); }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void asksTheHelperForTheDepthWithTheModelAndTheResolution() {
        QCOMPARE(kernel().requirement(*m_registry.nodeType("fugue/depth"), {}).capability, QString("image.depth"));
        QCOMPARE(m_registry.nodeType("fugue/depth")->capabilities.toArray().first().toString(), QString("image.depth"));
        const MediaHandle photo = png("photo.png", 32, 16, 90, 3);
        NodeContext c = context({{"image", Value(photo)}, {"model", Value(model())}, {"resolution", Value(518)}});
        const Result<JobRequest> r = kernel().request(c, selection());
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QCOMPARE(r->capability, QString("image.depth"));
        QCOMPARE(r->params.value("context").toObject().value("model_path").toString(), dataDir() + "/models/depth-anything/depth-anything-v2-small.onnx");
        QCOMPARE(r->params.value("resolution").toInt(), 518);
        QCOMPARE(r->params.value("device").toString(), QString("auto"));
        QCOMPARE(r->inputs.value("image").toObject().value("path").toString(), photo.path()); // a PNG as it is
        NodeContext defaults = context({{"image", Value(photo)}, {"model", Value(model())}});
        QCOMPARE(kernel().request(defaults, selection())->params.value("resolution").toInt(), 832); // the node's default is the pack's
        // A host finds the model in its own folders: it is sent the handle, not this machine's path.
        const Result<JobRequest> remote = kernel().request(c, selection(false));
        QVERIFY(remote.ok());
        const QJsonObject handle = remote->params.value("context").toObject().value("model_path").toObject();
        QCOMPARE(handle.value("name").toString(), QString("depth-anything-v2-small.onnx"));
        QCOMPARE(handle.value("sha256").toString(), kModelHash);
    }

    void refusesWhatTheHelperWouldNotTake() {
        const MediaHandle photo = png("photo2.png", 8, 8, 10, 3);
        NodeContext high = context({{"image", Value(photo)}, {"model", Value(model())}, {"resolution", Value(4096)}});
        const Result<JobRequest> a = kernel().request(high, selection());
        QVERIFY(!a.ok());
        QCOMPARE(a.errors().value(0).input, QString("resolution"));
        NodeContext none = context({{"image", Value(photo)}});
        const Result<JobRequest> b = kernel().request(none, selection());
        QVERIFY(!b.ok());
        QCOMPARE(b.errors().value(0).input, QString("model"));
    }

    void theDepthFileIsTheNodesDepthOutput() {
        const MediaHandle written = png("depth.png", 8, 4, 200, 3);
        NodeContext c = context({{"image", Value(png("photo3.png", 8, 4, 10, 3))}, {"model", Value(model())}});
        const Result<Values> out = kernel().outputs(c, selection(), JobResult{QJsonObject{{"depth", QJsonObject{{"path", written.path()}}}}});
        QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
        QVERIFY(out->value("depth").isMedia());
        QCOMPARE(out->value("depth").media().path(), written.path());
        QVERIFY(!kernel().outputs(c, selection(), JobResult{}).ok()); // a helper that wrote nothing
    }

    void theCatalogOffersTheSmallFileInItsFolder() {
        const ModelCatalog catalog = ModelCatalog::load();
        const CatalogModel *entry = catalog.find("depth-anything-v2-small-onnx");
        QVERIFY(entry);
        QCOMPARE(entry->resource, QString("fugue/depth-anything-model"));
        QVERIFY(entry->file.endsWith(".onnx") && entry->url.startsWith("https://") && entry->sha256.size() == 64 && entry->size > 0);
        QCOMPARE(entry->sha256, kModelHash.mid(7));
        QCOMPARE(entry->license, QString("Apache-2.0"));
        const DeclaredPortType *type = m_registry.portType(*PortType::parse("fugue/depth-anything-model"));
        QVERIFY(type);
        QCOMPARE(type->folders, QStringList{"depth-anything"});
    }
};

QTEST_GUILESS_MAIN(TestDepth)
#include "test_depth.moc"
