// LaMa Fill, the Remove Object node (spec 14.1): what the node asks the helper's image.removeobject for (the capability, the model as a path
// here and a handle for a host, the picture and the mask as files), what it makes of the picture that comes back, and the catalog that offers
// its model. No model runs: the helper's job is driven through the kernel's request and outputs; the stage's numbers are helper/test/lama_test.cpp's.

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
const QString kModelHash = QStringLiteral("sha256:1faef5301d78db7dda502fe59966957ec4b79dd64e16f03ed96913c7a4eb68d6"); // the big-lama file
}

class TestRemoveObject : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;

    NodeContext context(Values inputs) {
        const NodeType *type = m_registry.nodeType("fugue/remove-object");
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("fill");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    QJsonObject model() {
        const QString path = dataDir() + "/models/lama/lama_fp32.onnx";
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("onnx") != 4)
            qFatal("cannot write %s", qPrintable(path));
        file.close();
        m_hashes.remember(path, kModelHash);
        return QJsonObject{{"resource", "fugue/lama-model"}, {"hash", kModelHash}, {"name", "lama_fp32.onnx"}};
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
    ProviderKernel &kernel() { return *m_kernels.provider("fugue/remove-object"); }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void asksTheHelperToFillTheMaskedPartWithTheModel() {
        QCOMPARE(kernel().requirement(*m_registry.nodeType("fugue/remove-object"), {}).capability, QString("image.removeobject"));
        QCOMPARE(m_registry.nodeType("fugue/remove-object")->capabilities.toArray().first().toString(), QString("image.removeobject"));
        const MediaHandle photo = png("photo.png", 32, 16, 90, 3);
        const MediaHandle hole = png("hole.png", 32, 16, 255, 1);
        NodeContext c = context({{"image", Value(photo)}, {"mask", Value(hole)}, {"model", Value(model())}});
        const Result<JobRequest> r = kernel().request(c, selection());
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QCOMPARE(r->capability, QString("image.removeobject"));
        QCOMPARE(r->params.value("context").toObject().value("model_path").toString(), dataDir() + "/models/lama/lama_fp32.onnx");
        QCOMPARE(r->params.value("device").toString(), QString("auto"));
        QCOMPARE(r->inputs.value("image").toObject().value("path").toString(), photo.path()); // PNGs as they are
        QCOMPARE(r->inputs.value("mask").toObject().value("path").toString(), hole.path());
        // A host finds the model in its own folders: it is sent the handle, not this machine's path.
        const Result<JobRequest> remote = kernel().request(c, selection(false));
        QVERIFY(remote.ok());
        const QJsonObject handle = remote->params.value("context").toObject().value("model_path").toObject();
        QCOMPARE(handle.value("name").toString(), QString("lama_fp32.onnx"));
        QCOMPARE(handle.value("sha256").toString(), kModelHash);
    }

    void refusesWhatTheHelperWouldNotTake() {
        const MediaHandle photo = png("photo2.png", 8, 8, 10, 3);
        const MediaHandle hole = png("hole2.png", 8, 8, 255, 1);
        NodeContext noModel = context({{"image", Value(photo)}, {"mask", Value(hole)}});
        const Result<JobRequest> a = kernel().request(noModel, selection());
        QVERIFY(!a.ok());
        QCOMPARE(a.errors().value(0).input, QString("model"));
        NodeContext noMask = context({{"image", Value(photo)}, {"model", Value(model())}});
        const Result<JobRequest> b = kernel().request(noMask, selection());
        QVERIFY(!b.ok());
        QCOMPARE(b.errors().value(0).input, QString("mask"));
        NodeContext badDevice = context({{"image", Value(photo)}, {"mask", Value(hole)}, {"model", Value(model())}, {"device", Value(QStringLiteral("tpu"))}});
        QCOMPARE(kernel().request(badDevice, selection()).errors().value(0).input, QString("device"));
    }

    void thePictureFileIsTheNodesImageOutput() {
        const MediaHandle written = png("filled.png", 8, 4, 200, 3);
        NodeContext c = context({{"image", Value(png("photo3.png", 8, 4, 10, 3))}, {"mask", Value(png("hole3.png", 8, 4, 255, 1))}, {"model", Value(model())}});
        const Result<Values> out = kernel().outputs(c, selection(), JobResult{QJsonObject{{"image", QJsonObject{{"path", written.path()}}}}});
        QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
        QVERIFY(out->value("image").isMedia());
        QCOMPARE(out->value("image").media().path(), written.path());
        QVERIFY(!kernel().outputs(c, selection(), JobResult{}).ok()); // a helper that wrote nothing
    }

    void theCatalogOffersTheLamaFileInItsFolder() {
        const ModelCatalog catalog = ModelCatalog::load();
        const CatalogModel *entry = catalog.find("lama-big-512-onnx");
        QVERIFY(entry);
        QCOMPARE(entry->resource, QString("fugue/lama-model"));
        QVERIFY(entry->file.endsWith(".onnx") && entry->url.startsWith("https://") && entry->sha256.size() == 64 && entry->size > 0);
        QCOMPARE(entry->sha256, kModelHash.mid(7));
        QCOMPARE(entry->license, QString("Apache-2.0"));
        const DeclaredPortType *type = m_registry.portType(*PortType::parse("fugue/lama-model"));
        QVERIFY(type);
        QCOMPARE(type->folders, QStringList{"lama"});
    }
};

QTEST_GUILESS_MAIN(TestRemoveObject)
#include "test_remove_object.moc"
