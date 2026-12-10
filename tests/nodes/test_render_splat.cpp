// Render Splat (spec 14.7): the splat of Object to 3D drawn through a window. With the camera at its numbers and the whole
// window it is Object to 3D's own view, pixel for pixel; a small window is drawn at the output's size and equals the same part
// cut out of a bigger render of the whole view. The splat is the one Object to 3D's kernel makes of the helper's file (a flat
// square of Gaussians over a 64 x 48 cut-out); drawing itself is test_splat_render.cpp's.

#include <QDir>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include <cmath>

#include "engine/compiler.h"
#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/registry.h"
#include "engine/splat_file.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"

#include <vips/vips8>

using namespace fugue;
using nodes::Pixels;

class TestRenderSplat : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;
    Value m_splat;      // Object to 3D's `splat` output
    Pixels m_objectView; // and its `view` and `mask`, at the photo's camera
    Pixels m_objectMask;

    NodeContext context(const QString &type, Values inputs) {
        const NodeType *nodeType = m_registry.nodeType(type);
        for (const InputSpec &spec : nodeType->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("node");
        c.type = nodeType;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    // A 64 x 48 photo with a cut-out square in its middle.
    MediaHandle photo() {
        const QString path = m_dir.filePath("photo.png");
        std::vector<unsigned char> pixels;
        for (int y = 0; y < 48; ++y)
            for (int x = 0; x < 64; ++x)
                pixels.insert(pixels.end(), {200, 100, 50, static_cast<unsigned char>(x >= 22 && x < 42 && y >= 14 && y < 34 ? 255 : 0)});
        vips::VImage::new_from_memory(pixels.data(), pixels.size(), 64, 48, 4, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB))
            .write_to_file(QFile::encodeName(path).constData());
        return MediaHandle::probe(MediaType::Image, path, m_hashes).value();
    }
    // What the helper writes: a flat square of Gaussians about the origin, with the camera it predicted.
    JobResult helperResult(const NodeContext &c) {
        splats::Cloud cloud;
        for (int j = -5; j <= 5; ++j)
            for (int i = -5; i <= 5; ++i) {
                cloud.xyz.insert(cloud.xyz.end(), {i / 10.0f, j / 10.0f, (i + j) / 40.0f});
                cloud.scale.insert(cloud.scale.end(), {0.05f, 0.05f, 0.05f});
                cloud.rotation.insert(cloud.rotation.end(), {1, 0, 0, 0});
                cloud.colour.insert(cloud.colour.end(), {0.2f + (i + 5) / 15.0f, 0.4f, 0.2f + (j + 5) / 15.0f});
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
    Selection selection() {
        Selection chosen;
        chosen.instance = QStringLiteral("local");
        chosen.engine = QStringLiteral("fugue-helper");
        chosen.model.status = ModelStatus::Ready;
        chosen.sharesFilesystem = true;
        return chosen;
    }
    Pixels pixels(const Values &values, const char *name) {
        const Result<Pixels> read = nodes::pixelsOf(values.value(name), name);
        if (!read)
            qFatal("%s", qPrintable(read.errors().first().message));
        return read.value();
    }
    // Object to 3D's pictures at `camera` (`yaw` and `pitch` as its azimuth and elevation).
    Values objectTo3d(double yaw, double pitch) {
        NodeContext c = context("fugue/object-3d", {{"image", Value(photo())}, {"azimuth", Value(yaw)}, {"elevation", Value(pitch)}});
        const Result<Values> made = m_kernels.provider("fugue/object-3d")->outputs(c, selection(), helperResult(c));
        if (!made)
            qFatal("%s", qPrintable(made.errors().first().message));
        return made.value();
    }
    Result<Values> render(Values inputs) {
        inputs.insert("splat", m_splat);
        return m_kernels.node("fugue/render-splat")->run(context("fugue/render-splat", inputs));
    }
    static double psnr(const Pixels &a, const Pixels &b) {
        double sum = 0;
        for (size_t i = 0; i < a.data.size(); ++i)
            sum += double(a.data[i] - b.data[i]) * (a.data[i] - b.data[i]);
        return 10 * std::log10(1.0 / std::max(sum / double(a.data.size()), 1e-12));
    }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
        const Values made = objectTo3d(0, 0);
        m_splat = made.value("splat");
        QVERIFY(m_splat.json().toObject().value("meta").toObject().value("pose").toObject().value("iou").toDouble() > 0.8);
        m_objectView = pixels(made, "view");
        m_objectMask = pixels(made, "mask");
    }

    void theWholeViewIsObjectTo3dsViewPixelForPixel() {
        const Result<Values> made = render({});
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        QCOMPARE(pixels(made.value(), "view").data, m_objectView.data);
        QCOMPARE(pixels(made.value(), "mask").data, m_objectMask.data);
        QVERIFY(m_objectMask.at(32, 24, 0) > 0.8); // the mask is the splat's alpha
        QVERIFY(m_objectMask.at(2, 2, 0) < 0.05);

        const Values turned = objectTo3d(40, 15); // the same camera numbers, the same picture
        const Result<Values> again = render({{"azimuth", Value(40.0)}, {"elevation", Value(15.0)}});
        QVERIFY(again.ok());
        QCOMPARE(pixels(again.value(), "view").data, pixels(turned, "view").data);
        QCOMPARE(pixels(again.value(), "mask").data, pixels(turned, "mask").data);
    }

    void aWindowIsTheSamePartOfABiggerRenderOfTheWholeView() {
        // Half the view across and down from its quarter point, drawn at the view's size: its pixels are those of a render of
        // the whole view at twice that size (128 x 96), from (32, 24), which has the window's part in as many pixels.
        const Result<Values> windowed = render({{"x", Value(0.25)}, {"y", Value(0.25)}, {"w", Value(0.5)}, {"h", Value(0.5)}});
        QVERIFY2(windowed.ok(), qPrintable(windowed.ok() ? QString() : windowed.errors().first().message));
        const Result<Values> bigger = render({{"width", Value(128.0)}, {"height", Value(96.0)}});
        QVERIFY(bigger.ok());
        const Pixels window = pixels(windowed.value(), "view");
        QCOMPARE(window.width, 64);
        QCOMPARE(window.height, 48);
        const double db = psnr(window, nodes::region(pixels(bigger.value(), "view"), 32, 24, 64, 48));
        qInfo() << "window against the crop of the bigger render:" << db << "dB";
        QVERIFY2(db >= 33, qPrintable(QString::number(db)));
        const double shifted = psnr(window, nodes::region(pixels(bigger.value(), "view"), 36, 24, 64, 48)); // the window is placed, not just any part
        qInfo() << "four pixels off:" << shifted << "dB";
        QVERIFY(shifted < db - 20);
        QVERIFY(psnr(pixels(windowed.value(), "mask"), nodes::region(pixels(bigger.value(), "mask"), 32, 24, 64, 48)) >= 33);
    }

    void aSizeAskedForIsDrawnAndOneSideLeavesTheOtherToTheWindow() {
        const Result<Values> one = render({{"w", Value(0.5)}, {"h", Value(0.25)}, {"width", Value(80.0)}});
        QVERIFY(one.ok());
        QCOMPARE(pixels(one.value(), "view").width, 80);
        QCOMPARE(pixels(one.value(), "view").height, 30); // the window is 32 x 12 pixels of the 64 x 48 view
        const Result<Values> both = render({{"width", Value(50.0)}, {"height", Value(20.0)}});
        QVERIFY(both.ok());
        QCOMPARE(pixels(both.value(), "mask").height, 20);
    }

    void anUnreadableSplatOrAWindowWithNoAreaIsASentence() {
        Result<Values> made = render({{"w", Value(0.0)}});
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("w"));
        QJsonObject broken = m_splat.json().toObject();
        broken.insert("path", m_dir.filePath("nothing.ply"));
        NodeContext c = context("fugue/render-splat", {{"splat", Value(broken)}});
        made = m_kernels.node("fugue/render-splat")->run(c);
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("splat"));
        QVERIFY(made.errors().first().message.endsWith('.'));
        QJsonObject noPose = m_splat.json().toObject();
        noPose.remove("meta");
        made = m_kernels.node("fugue/render-splat")->run(context("fugue/render-splat", {{"splat", Value(noPose)}}));
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("splat"));
    }

    // #1109: the splat goes on as it came (so the node's face is the viewport), and the camera is the numbers it drew with.
    void theSplatGoesOnAsItCameAndTheCameraIsTheNumbersItDrewWith() {
        const Values numbers{{"azimuth", Value(25.0)}, {"elevation", Value(-10.0)}, {"roll", Value(3.0)}, {"distance", Value(1.2)}, {"target_x", Value(0.1)},
                             {"target_y", Value(-0.2)}, {"target_z", Value(0.3)}, {"x", Value(0.1)}, {"y", Value(0.2)}, {"w", Value(0.5)}, {"h", Value(0.6)}};
        const Result<Values> made = render(numbers);
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        QCOMPARE(made.value().value("splat").json(), m_splat.json());
        const QJsonObject camera = made.value().value("camera").json().toObject();
        QCOMPARE(camera.value("data").toString(), QStringLiteral("fugue/camera"));
        const QJsonObject meta = camera.value("meta").toObject();
        QCOMPARE(meta.size(), 12);
        for (auto it = numbers.cbegin(); it != numbers.cend(); ++it)
            QCOMPARE(meta.value(it.key()).toDouble(), it.value().number());
        QCOMPARE(meta.value("lens").toDouble(), 1.0);
        QFile file(camera.value("path").toString()); // its file holds the numbers and nothing else, so its hash is theirs
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(file.readAll()).object(), meta);
        const Result<Values> neutral = render({});
        QCOMPARE(neutral.value().value("camera").json().toObject().value("meta").toObject().value("distance").toDouble(), 1.0);
    }

    // #1109: only a camera fits a `camera` input, and the splat a viewport of its own cannot take its place.
    void aCameraInputTakesACameraAndNothingElse() {
        const Result<Document> loaded = Document::load(R"({"fugue": 1, "graph": {"nodes": {
            "render": {"type": "fugue/render-splat", "version": "1.1.0"},
            "good": {"type": "fugue/add-view", "version": "1.1.0", "inputs": {"camera": {"from": "render.camera"}}},
            "bad": {"type": "fugue/add-view", "version": "1.1.0", "inputs": {"camera": {"from": "render.splat"}}},
            "text": {"type": "fugue/select-splat-region", "version": "1.1.0", "inputs": {"camera": {"from": "render.view"}}}
        }}})");
        QVERIFY(loaded.ok());
        const Compilation compiled = compile(loaded.value(), m_registry);
        QStringList wrong;
        for (const Error &error : compiled.problems())
            if (error.code == QLatin1String("type_mismatch"))
                wrong << error.node + QLatin1Char('.') + error.input;
        wrong.sort();
        QCOMPARE(wrong, (QStringList{"bad.camera", "text.camera"}));
    }

    void aCancelStopsIt() {
        NodeContext c = context("fugue/render-splat", {{"splat", m_splat}, {"width", Value(4096.0)}, {"height", Value(4096.0)}});
        c.cancelled = [] { return true; };
        const Result<Values> made = m_kernels.node("fugue/render-splat")->run(c);
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("cancelled"));
    }
};

QTEST_GUILESS_MAIN(TestRenderSplat)
#include "test_render_splat.moc"
