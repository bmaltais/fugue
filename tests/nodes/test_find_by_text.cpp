// Find by Text (spec 14.1): what the node asks the helper's image.find for (the capability, the model as a path here and a handle for a
// host, the words and the settings), what it makes of the files that come back (the boxes text and the preview drawn from the matches),
// and the catalog that offers its models. No model runs: the helper's job is driven through the kernel's request and outputs; the stage's
// numbers are helper/test/dino_test.cpp's.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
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
const QString kModelHash = QStringLiteral("sha256:04c18d2db35569f11c47732f2e05ed3a71559a8903823fc581e90b0e3168c9ff"); // the half-precision file
}

class TestFindByText : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;

    NodeContext context(Values inputs) {
        const NodeType *type = m_registry.nodeType("fugue/find-by-text");
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("find");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    QJsonObject model() {
        const QString path = dataDir() + "/models/grounding-dino/grounding-dino-tiny_fp16.onnx";
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("onnx") != 4)
            qFatal("cannot write %s", qPrintable(path));
        file.close();
        m_hashes.remember(path, kModelHash);
        return QJsonObject{{"resource", "fugue/grounding-dino-model"}, {"hash", kModelHash}, {"name", "grounding-dino-tiny_fp16.onnx"}};
    }
    MediaHandle png(const QString &name, int width, int height, int value, int bands) {
        const QString path = m_dir.filePath(name);
        (vips::VImage::black(width, height, vips::VImage::option()->set("bands", bands)) + value).cast(VIPS_FORMAT_UCHAR).write_to_file(QFile::encodeName(path).constData());
        return MediaHandle::probe(MediaType::Image, path, m_hashes).value();
    }
    QString written(const QString &name, const QByteArray &content) {
        const QString path = m_dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size())
            qFatal("cannot write %s", qPrintable(path));
        return path;
    }
    Selection selection(bool shares = true) {
        Selection chosen;
        chosen.instance = QStringLiteral("local");
        chosen.engine = QStringLiteral("fugue-helper");
        chosen.model.status = ModelStatus::Ready;
        chosen.sharesFilesystem = shares;
        return chosen;
    }
    ProviderKernel &kernel() { return *m_kernels.provider("fugue/find-by-text"); }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void asksTheHelperForTheBoxesWithTheModelTheWordsAndTheSettings() {
        QCOMPARE(kernel().requirement(*m_registry.nodeType("fugue/find-by-text"), {}).capability, QString("image.find"));
        QCOMPARE(m_registry.nodeType("fugue/find-by-text")->capabilities.toArray().first().toString(), QString("image.find"));
        QCOMPARE(m_registry.nodeType("fugue/find-by-text")->name, QString("Find by Text")); // the pack node's title, so a template can switch
        const MediaHandle photo = png("photo.png", 32, 16, 90, 3);
        NodeContext c = context({{"image", Value(photo)},
                                 {"model", Value(model())},
                                 {"query", Value(QString("red balloon. the clown"))},
                                 {"threshold", Value(0.4)},
                                 {"max_results", Value(3)}});
        const Result<JobRequest> r = kernel().request(c, selection());
        QVERIFY2(r.ok(), qPrintable(r.errors().value(0).message));
        QCOMPARE(r->capability, QString("image.find"));
        QCOMPARE(r->params.value("context").toObject().value("model_path").toString(), dataDir() + "/models/grounding-dino/grounding-dino-tiny_fp16.onnx");
        QCOMPARE(r->params.value("query").toString(), QString("red balloon. the clown"));
        QCOMPARE(r->params.value("threshold").toDouble(), 0.4);
        QCOMPARE(r->params.value("max_results").toInt(), 3);
        QCOMPARE(r->params.value("device").toString(), QString("auto"));
        QCOMPARE(r->inputs.value("image").toObject().value("path").toString(), photo.path()); // a PNG as it is
        // A host finds the model in its own folders: it is sent the handle, not this machine's path.
        const Result<JobRequest> remote = kernel().request(c, selection(false));
        QVERIFY(remote.ok());
        const QJsonObject handle = remote->params.value("context").toObject().value("model_path").toObject();
        QCOMPARE(handle.value("name").toString(), QString("grounding-dino-tiny_fp16.onnx"));
        QCOMPARE(handle.value("sha256").toString(), kModelHash);
    }

    void refusesWhatTheHelperWouldNotTake() {
        const MediaHandle photo = png("photo2.png", 8, 8, 10, 3);
        NodeContext none = context({{"image", Value(photo)}, {"query", Value(QString("cat"))}});
        const Result<JobRequest> a = kernel().request(none, selection());
        QVERIFY(!a.ok());
        QCOMPARE(a.errors().value(0).input, QString("model"));
        NodeContext empty = context({{"image", Value(photo)}, {"model", Value(model())}, {"query", Value(QString("  \n "))}});
        const Result<JobRequest> b = kernel().request(empty, selection());
        QVERIFY(!b.ok());
        QCOMPARE(b.errors().value(0).input, QString("query"));
        QVERIFY(b.errors().value(0).message.contains("Nothing to find"));
        NodeContext odd = context({{"image", Value(photo)}, {"model", Value(model())}, {"query", Value(QString("cat"))}, {"device", Value(QString("tpu"))}});
        QCOMPARE(kernel().request(odd, selection()).errors().value(0).input, QString("device"));
        NodeContext high = context({{"image", Value(photo)}, {"model", Value(model())}, {"query", Value(QString("cat"))}, {"threshold", Value(1.5)}});
        QCOMPARE(kernel().request(high, selection()).errors().value(0).input, QString("threshold"));
    }

    void theBoxesTextAndAPreviewDrawnFromTheMatchesAreTheNodesOutputs() {
        const MediaHandle photo = png("photo3.png", 40, 30, 10, 3);
        const QString boxes = written("boxes.txt", "0 0 20 15\n20 15 40 30");
        const QJsonArray matches{QJsonObject{{"box", QJsonArray{0.0, 0.0, 20.0, 15.0}}, {"score", 0.9}, {"phrase", "thing"}},
                                 QJsonObject{{"box", QJsonArray{20.0, 15.0, 40.0, 30.0}}, {"score", 0.2}, {"phrase", "thing"}}};
        const QString matchesFile = written("matches.json", QJsonDocument(matches).toJson(QJsonDocument::Compact));
        NodeContext c = context({{"image", Value(photo)}, {"model", Value(model())}, {"query", Value(QString("thing"))}});
        const Result<Values> out = kernel().outputs(c, selection(),
                                                    JobResult{QJsonObject{{"boxes", QJsonObject{{"path", boxes}}}, {"matches", QJsonObject{{"path", matchesFile}}}}});
        QVERIFY2(out.ok(), qPrintable(out.errors().value(0).message));
        QCOMPARE(out->value("boxes").text(), QString("0 0 20 15\n20 15 40 30"));
        QVERIFY(out->value("preview").isMedia());
        const vips::VImage preview = out->value("preview").media().image().value();
        QCOMPARE(preview.width(), 40);
        QCOMPARE(preview.height(), 30);
        // The picture was a dark gray (10 / 255); the second box has its inside left alone (the labels sit above the boxes); the first box's edge is drawn in the first colour, red (230, 60, 60).
        const std::vector<double> edge = preview.getpoint(1, 10);
        QVERIFY(std::abs(edge[0] - 230.0 / 255) < 0.01 && std::abs(edge[1] - 60.0 / 255) < 0.01); // float 0..1
        const std::vector<double> inside = preview.getpoint(30, 22);
        QVERIFY(std::abs(inside[0] - 10.0 / 255) < 0.01);
        // No match: the boxes text is empty and the preview is the picture.
        const QString none = written("none.json", "[]");
        const QString emptyBoxes = written("empty.txt", "");
        const Result<Values> nothing = kernel().outputs(c, selection(), JobResult{QJsonObject{{"boxes", QJsonObject{{"path", emptyBoxes}}}, {"matches", QJsonObject{{"path", none}}}}});
        QVERIFY(nothing.ok());
        QCOMPARE(nothing->value("boxes").text(), QString());
        QVERIFY(std::abs(nothing->value("preview").media().image().value().avg() - 10.0 / 255) < 0.01);
        QVERIFY(!kernel().outputs(c, selection(), JobResult{}).ok()); // a helper that wrote nothing
    }

    void theCatalogOffersTheTwoFilesInTheirFolderUnderOtherIdsThanThePacks() {
        const ModelCatalog catalog = ModelCatalog::load();
        for (const char *id : {"grounding-dino-tiny-fp16-onnx", "grounding-dino-tiny-fp32-onnx"}) {
            const CatalogModel *entry = catalog.find(id);
            QVERIFY2(entry, id);
            QCOMPARE(entry->resource, QString("fugue/grounding-dino-model"));
            QVERIFY(entry->file.endsWith(".onnx") && entry->url.startsWith("https://huggingface.co/") && entry->sha256.size() == 64 && entry->size > 0);
            QCOMPARE(entry->license, QString("Apache-2.0"));
        }
        // The same files as the pack's catalog: a download either of them made is found by both.
        QCOMPARE(catalog.find("grounding-dino-tiny-fp16-onnx")->file, QString("grounding-dino-tiny_fp16.onnx"));
        QCOMPARE(catalog.find("grounding-dino-tiny-fp16-onnx")->sha256, kModelHash.mid(7));
        QCOMPARE(catalog.find("grounding-dino-tiny-fp32-onnx")->file, QString("grounding-dino-tiny_fp32.onnx"));
        QVERIFY(!catalog.find("grounding-dino-tiny-fp16")); // the pack's own ids are the pack's
        const DeclaredPortType *type = m_registry.portType(*PortType::parse("fugue/grounding-dino-model"));
        QVERIFY(type);
        QCOMPARE(type->folders, QStringList{"grounding-dino"});
    }
};

QTEST_GUILESS_MAIN(TestFindByText)
#include "test_find_by_text.moc"
