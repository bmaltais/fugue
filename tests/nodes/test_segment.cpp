// Select Subject / Segment by Points or Box (spec 14.1): what the node asks the helper's image.segment for (the capability, the model as
// a path here and a handle for a host, the points, the box and the settings), what it makes of the mask file that comes back, and the
// catalog that offers its models. No model runs: the helper's job is driven through the kernel's request and outputs; the stage's numbers
// are helper/test/sam_test.cpp's.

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
const QString kModelHash = QStringLiteral("sha256:c602cb3f6fd297312a415f885f0df3f0eef9fbb334b069c9d30e828f2ae7c69a"); // the tiny bundle
}

class TestSegment : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;

    NodeContext context(Values inputs) {
        const NodeType *type = m_registry.nodeType("fugue/segment");
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("pick");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    QJsonObject model() {
        const QString path = dataDir() + "/models/sam2/sam2.1_hiera_tiny_20260221.zip";
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("zip!") != 4)
            qFatal("cannot write %s", qPrintable(path));
        file.close();
        m_hashes.remember(path, kModelHash);
        return QJsonObject{{"resource", "fugue/sam2-model"}, {"hash", kModelHash}, {"name", "sam2.1_hiera_tiny_20260221.zip"}};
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
    ProviderKernel &kernel() { return *m_kernels.provider("fugue/segment"); }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void asksTheHelperForTheMaskWithTheModelThePromptsAndTheSettings() {
        QCOMPARE(kernel().requirement(*m_registry.nodeType("fugue/segment"), {}).capability, QString("image.segment"));
        QCOMPARE(m_registry.nodeType("fugue/segment")->capabilities.toArray().first().toString(), QString("image.segment"));
        QCOMPARE(m_registry.nodeType("fugue/segment")->name, QString("Segment by Points or Box")); // the pack node's title, so a template can switch
        const MediaHandle photo = png("photo.png", 32, 16, 90, 3);
        NodeContext c = context({{"image", Value(photo)},
                                 {"model", Value(model())},
                                 {"positive", Value(QString("10 8\n12 9"))},
                                 {"negative", Value(QString("1 1"))},
                                 {"box", Value(QString("2 2 30 14"))},
                                 {"invert", Value(true)},
                                 {"soft", Value(true)}});
        const Result<JobRequest> r = kernel().request(c, selection());
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QCOMPARE(r->capability, QString("image.segment"));
        QCOMPARE(r->params.value("context").toObject().value("model_path").toString(), dataDir() + "/models/sam2/sam2.1_hiera_tiny_20260221.zip");
        QCOMPARE(r->params.value("positive").toString(), QString("10 8\n12 9"));
        QCOMPARE(r->params.value("negative").toString(), QString("1 1"));
        QCOMPARE(r->params.value("box").toString(), QString("2 2 30 14"));
        QCOMPARE(r->params.value("invert").toBool(), true);
        QCOMPARE(r->params.value("soft").toBool(), true);
        QCOMPARE(r->params.value("device").toString(), QString("auto"));
        QCOMPARE(r->inputs.value("image").toObject().value("path").toString(), photo.path()); // a PNG as it is
        // A host finds the model in its own folders: it is sent the handle, not this machine's path.
        const Result<JobRequest> remote = kernel().request(c, selection(false));
        QVERIFY(remote.ok());
        const QJsonObject handle = remote->params.value("context").toObject().value("model_path").toObject();
        QCOMPARE(handle.value("name").toString(), QString("sam2.1_hiera_tiny_20260221.zip"));
        QCOMPARE(handle.value("sha256").toString(), kModelHash);
    }

    void refusesWhatTheHelperWouldNotTake() {
        const MediaHandle photo = png("photo2.png", 8, 8, 10, 3);
        NodeContext none = context({{"image", Value(photo)}});
        const Result<JobRequest> a = kernel().request(none, selection());
        QVERIFY(!a.ok());
        QCOMPARE(a.errors().value(0).input, QString("model"));
        NodeContext odd = context({{"image", Value(photo)}, {"model", Value(model())}, {"device", Value(QString("tpu"))}});
        const Result<JobRequest> b = kernel().request(odd, selection());
        QVERIFY(!b.ok());
        QCOMPARE(b.errors().value(0).input, QString("device"));
    }

    void theMaskFileIsTheNodesMaskOutput() {
        const MediaHandle written = png("mask.png", 8, 4, 200, 1);
        NodeContext c = context({{"image", Value(png("photo3.png", 8, 4, 10, 3))}, {"model", Value(model())}});
        const Result<Values> out = kernel().outputs(c, selection(), JobResult{QJsonObject{{"mask", QJsonObject{{"path", written.path()}}}}});
        QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
        QVERIFY(out->value("mask").isMedia());
        const vips::VImage mask = out->value("mask").media().image().value();
        QCOMPARE(mask.width(), 8);
        QCOMPARE(mask.height(), 4);
        QVERIFY(std::abs(mask.avg() - 200.0 / 255.0) < 0.01); // float 0..1
        QVERIFY(!kernel().outputs(c, selection(), JobResult{}).ok()); // a helper that wrote nothing
    }

    void theCatalogOffersTheTwoBundlesInTheirFolderUnderOtherIdsThanThePacks() {
        const ModelCatalog catalog = ModelCatalog::load();
        for (const char *id : {"sam2.1-hiera-tiny-onnx", "sam2.1-hiera-base-plus-onnx"}) {
            const CatalogModel *entry = catalog.find(id);
            QVERIFY2(entry, id);
            QCOMPARE(entry->resource, QString("fugue/sam2-model"));
            QVERIFY(entry->file.endsWith(".zip") && entry->url.startsWith("https://") && entry->sha256.size() == 64 && entry->size > 0);
            QCOMPARE(entry->license, QString("Apache-2.0"));
        }
        // The same files as the pack's catalog: a download either of them made is found by both.
        QCOMPARE(catalog.find("sam2.1-hiera-tiny-onnx")->file, QString("sam2.1_hiera_tiny_20260221.zip"));
        QCOMPARE(catalog.find("sam2.1-hiera-tiny-onnx")->sha256, kModelHash.mid(7));
        QVERIFY(!catalog.find("sam2.1-hiera-tiny")); // the pack's own ids are the pack's
        const DeclaredPortType *type = m_registry.portType(*PortType::parse("fugue/sam2-model"));
        QVERIFY(type);
        QCOMPARE(type->folders, QStringList{"sam2"});
    }
};

QTEST_GUILESS_MAIN(TestSegment)
#include "test_segment.moc"
