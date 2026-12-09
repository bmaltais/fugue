// Crop's fraction outputs (#1092, spec 14.1): fx, fy, fw, fh give the box cut as fractions of the picture. A box of a
// 4000 x 3000 picture is exact, the edge is as cut, and a workflow written before the
// outputs existed still compiles.

#include <QtTest>

#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/pixel_io.h"

using namespace fugue;
using nodes::Pixels;

namespace {

// RGBA whose every pixel differs (a cheap hash of its place), alpha included, so a shifted cut is seen.
Value picture(int width, int height) {
    Pixels p(width, height, 4);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < 4; ++c)
                p.at(x, y, c) = float((x * 7 + y * 13 + c * 29) % 251) / 250.0f;
    const vips::VImage image =
        vips::VImage::new_from_memory_copy(p.data.data(), p.data.size() * sizeof(float), width, height, 4, VIPS_FORMAT_FLOAT);
    return Value(MediaHandle::fromImage(image).value());
}

} // namespace

class TestCropFractions : public QObject {
    Q_OBJECT

    Kernels m_kernels;

    Result<Values> crop(const Value &image, int x, int y, int width, int height) {
        NodeContext context;
        context.node = "n";
        context.inputs = Values{{"image", image}, {"x", x}, {"y", y}, {"width", width}, {"height", height}};
        context.progress = [](double, const QString &, const QString &) {};
        return m_kernels.node("fugue/crop")->run(context);
    }

    static QList<double> fractions(const Result<Values> &r) {
        return {r.value().value("fx").number(), r.value().value("fy").number(), r.value().value("fw").number(),
                r.value().value("fh").number()};
    }

private slots:
    void initTestCase() {
        nodes::addBuiltinKernels(m_kernels);
        initVips();
    }

    void aBoxOfABigPictureIsGivenBackExactlyAndTheImageIsTheCuts() {
        const Value image = picture(4000, 3000);
        const Result<Values> got = crop(image, 1000, 300, 2000, 900);
        QVERIFY2(got.ok(), qPrintable(got.errors().value(0).message));
        QCOMPARE(fractions(got), (QList<double>{0.25, 0.1, 0.5, 0.3}));
        const Pixels cut = nodes::pixelsOf(got.value().value("image"), "image").value();
        QCOMPARE(QSize(cut.width, cut.height), QSize(2000, 900));
        QCOMPARE(cut.channels, 4); // alpha kept
        QCOMPARE(cut.at(0, 0, 3), float((1000 * 7 + 300 * 13 + 3 * 29) % 251) / 250.0f); // the cut starts at the box
    }

    void theFractionsAreWhatWasCutAfterTheEdge() {
        const Value image = picture(10, 8);
        QCOMPARE(fractions(crop(image, 6, 6, 100, 100)), (QList<double>{0.6, 0.75, 0.4, 0.25})); // stops at the edge
        QCOMPARE(fractions(crop(image, 50, -3, 2, 2)), (QList<double>{0.9, 0.0, 0.1, 0.25}));    // origin held inside
    }

    void aWorkflowWrittenBeforeTheOutputsStillCompiles() {
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        const QByteArray text = R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "a.png"}},
            "crop": {"type": "fugue/crop", "version": "1.1.0", "inputs": {"image": {"from": "a.image"}, "x": 2, "y": 2, "width": 5, "height": 5}},
            "shown": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "crop.image"}}}
          }}})";
        const Result<Document> doc = Document::load(text);
        QVERIFY(doc.ok());
        const Compilation result = compile(*doc, registry);
        QVERIFY2(result.ok(), qPrintable(QString::fromUtf8(QJsonDocument(errorEnvelope(result.problems())).toJson())));
        QVERIFY(result.problems().isEmpty());
    }
};

QTEST_MAIN(TestCropFractions)
#include "test_crop_fractions.moc"
