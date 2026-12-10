// Select Splat Region (spec 14.7): a mask painted on a view of a splat becomes a weight 0..1 for each Gaussian, saved as the
// splat's `region` property. Made-up splats of a few Gaussians seen through a 64 x 64 pinhole, 3 away, 20 pixels to the unit:
// the mask is the left three quarters of the view, so a Gaussian to the left is inside it, one to the right outside, one right
// behind an opaque one in the view is hidden, and one close to the mask's edge is in between. The renderer's own sums are
// test_splat_render.cpp's.

#include <QDir>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/compiler.h"
#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/registry.h"
#include "engine/splat_file.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"

#include "../engine/scheduler_support.h"

#include <vips/vips8>

using namespace fugue;

namespace {

constexpr int kSide = 64;
constexpr int kEdge = 48; // the mask is white left of this column
const QJsonObject kPose{{"yaw", 180.0}, {"pitch", 0.0}, {"distance", 3.0}, {"width", kSide}, {"height", kSide},
                        {"fx", 60.0},    {"fy", 60.0},   {"cx", 31.5},      {"cy", 31.5},     {"iou", 0.9}};

// The Gaussian at column `u` of the view (on the row 31.5, or `v` rows below it), `behind` units further than the plane 3 away, `sigma` pixels wide.
void put(splats::Cloud &cloud, double u, double sigma, double behind, float opacity, double v = 0) {
    const double depth = 3 + behind; // x and the scale are those of a point that far away, so it lands on the column and is that wide
    cloud.xyz.insert(cloud.xyz.end(), {float((u - 31.5) * depth / 60), float(v * depth / 60), float(behind)});
    const float scale = float(sigma * depth / 60);
    cloud.scale.insert(cloud.scale.end(), {scale, scale, scale});
    cloud.rotation.insert(cloud.rotation.end(), {1, 0, 0, 0});
    cloud.colour.insert(cloud.colour.end(), {0.5f, 0.5f, 0.5f});
    cloud.opacity.push_back(opacity);
}

} // namespace

class TestSelectSplatRegion : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;
    enum Gaussian { Front, Behind, Outside, OnTheEdge, Count };

    NodeContext context(Values inputs, const QString &node = QStringLiteral("fugue/select-splat-region")) {
        const NodeType *type = m_registry.nodeType(node);
        for (const InputSpec &spec : type->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("node");
        c.type = type;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return c;
    }
    // A splat of the four Gaussians: a big opaque one on the left (the front), a small one right behind it, a small one on the
    // right (outside the mask) and a small one three pixels inside the mask's edge.
    Value splat(const QString &name, std::size_t more = 0) {
        splats::Cloud cloud;
        put(cloud, 20.5, 10, 0, 1.0f);
        put(cloud, 20.5, 2, 0.5, 0.9f);
        put(cloud, 60.5, 2, 0, 0.9f);
        put(cloud, kEdge - 3.5, 2, 0, 0.9f);
        for (std::size_t i = 0; i < more; ++i)
            put(cloud, 60.5, 2, 0, 0.9f);
        return splat(name, cloud);
    }
    Value splat(const QString &name, const splats::Cloud &cloud) {
        const QString path = m_dir.filePath(name);
        std::string error;
        if (!splats::write(path.toStdString(), cloud, &error, {"made for the test"}))
            qFatal("%s", error.c_str());
        return Value(QJsonObject{{"data", QStringLiteral("fugue/splat")}, {"path", path},
                                 {"meta", QJsonObject{{"photo", QStringLiteral("p")}, {"pose", kPose}}}});
    }
    // A grey mask `side` pixels square saved as `name`: white where `white(x)` says so, for the column x.
    template <typename White>
    Value maskFile(const QString &name, int side, White white) {
        return maskFile(name, side, side, white);
    }
    template <typename White>
    Value maskFile(const QString &name, int width, int height, White white) {
        const QString path = m_dir.filePath(name);
        std::vector<unsigned char> pixels(std::size_t(width) * height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                pixels[std::size_t(y) * width + x] = white(x) ? 255 : 0;
        vips::VImage::new_from_memory(pixels.data(), pixels.size(), width, height, 1, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_B_W))
            .write_to_file(QFile::encodeName(path).constData());
        return Value(MediaHandle::probe(MediaType::Image, path, m_hashes).value());
    }
    // The camera a Render Splat of the splat draws from, turned to `azimuth`.
    Value cameraValue(const Value &input, double azimuth = 0) {
        Values drawing{{"splat", input}, {"azimuth", Value(azimuth)}};
        const Result<Values> drawn = m_kernels.node("fugue/render-splat")->run(context(drawing, QStringLiteral("fugue/render-splat")));
        if (!drawn.ok())
            qFatal("%s", qPrintable(drawn.errors().first().message));
        return drawn.value().value("camera");
    }
    // White left of kEdge, black right of it, `side` pixels square.
    Value mask(int side = kSide) {
        return maskFile(QString("mask%1.png").arg(side), side, [side](int x) { return x < kEdge * side / kSide; });
    }
    Result<Values> select(const Value &splat, Values more = {}) {
        more.insert("splat", splat);
        if (!more.contains("mask") && !more.contains("painted"))
            more.insert("mask", mask());
        return m_kernels.node("fugue/select-splat-region")->run(context(more));
    }
    static splats::Cloud read(const Value &value) {
        std::string error;
        const splats::Cloud cloud = splats::read(value.json().toObject().value("path").toString().toStdString(), &error);
        if (!error.empty())
            qFatal("%s", error.c_str());
        return cloud;
    }
    std::vector<float> weights(const Value &splat, Values more = {}) {
        const Result<Values> made = select(splat, more);
        if (!made.ok())
            qFatal("%s", qPrintable(made.errors().first().message));
        return read(made.value().value("region")).region;
    }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    void aGaussianInsideTheMaskIsTakenOneOutsideIsNotAndOneHiddenBehindATakenOneIsNot() {
        const Value input = splat("a.ply");
        const std::vector<float> w = weights(input, {{"feather", Value(0.0)}});
        QCOMPARE(w.size(), std::size_t(Count));
        QVERIFY2(w[Front] > 0.99f, qPrintable(QString::number(w[Front])));
        QVERIFY2(w[Outside] < 0.01f, qPrintable(QString::number(w[Outside])));
        QVERIFY2(w[Behind] == 0.0f, qPrintable(QString::number(w[Behind]))); // in the mask, but what shows of it is the front's
        QVERIFY2(w[OnTheEdge] > 0.85f && w[OnTheEdge] < 1.0f, qPrintable(QString::number(w[OnTheEdge])));
    }

    void theOutputIsTheSameSplatWithTheRegionAndTheInputsMeta() {
        const Value input = splat("b.ply");
        const Result<Values> made = select(input);
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        const QJsonObject out = made.value().value("region").json().toObject();
        QCOMPARE(out.value("data").toString(), QStringLiteral("fugue/splat"));
        QCOMPARE(out.value("meta"), input.json().toObject().value("meta"));
        const splats::Cloud before = read(input), after = read(made.value().value("region"));
        QCOMPARE(after.xyz, before.xyz);
        QCOMPARE(after.opacity, before.opacity);
        QVERIFY(before.region.empty());
        QCOMPARE(after.region.size(), before.count());
        const Result<nodes::Pixels> preview = nodes::pixelsOf(made.value().value("preview"), "preview");
        QVERIFY(preview.ok());
        QCOMPARE(preview->width, kSide);
        QCOMPARE(preview->height, kSide);
        // The big selected Gaussian is tinted towards the highlight (red up, green down from the grey 0.5).
        QVERIFY(preview->at(20, 32, 0) > 0.7f);
        QVERIFY(preview->at(20, 32, 1) < 0.4f);
    }

    void aFeatherSoftensTheEdgeSoAGaussianOnItIsPartlyTaken() {
        const Value input = splat("c.ply");
        const float sharp = weights(input, {{"feather", Value(0.0)}})[OnTheEdge];
        const float soft = weights(input, {{"feather", Value(8.0)}})[OnTheEdge];
        qInfo() << "on the edge: sharp" << sharp << "feathered" << soft;
        QVERIFY(soft > 0.3f && soft < sharp - 0.05f);
    }

    void anEarlierRegionIsKeptByMax() {
        const Value input = splat("d.ply");
        const Result<Values> first = select(input, {{"feather", Value(0.0)}});
        QVERIFY(first.ok());
        // A second view that selects nothing (an empty mask) leaves the first selection as it was...
        const Value empty = maskFile("empty.png", kSide, [](int) { return false; });
        const std::vector<float> kept = weights(input, {{"mask", empty}, {"region", first.value().value("region")}});
        const std::vector<float> was = read(first.value().value("region")).region;
        QCOMPARE(kept, was);
        QVERIFY(kept[Front] > 0.99f);
        // ... and without the earlier one it selects none.
        QCOMPARE(weights(input, {{"mask", empty}})[Front], 0.0f);
        // Each takes the larger: the second view's mask selects the right part, the first one the left.
        const Value right = maskFile("right.png", kSide, [](int x) { return x >= kEdge; });
        const std::vector<float> both = weights(input, {{"mask", right}, {"feather", Value(0.0)}, {"region", first.value().value("region")}});
        QVERIFY(both[Front] > 0.99f && both[Outside] > 0.99f);
    }

    // The gate looks at how much of a Gaussian the view shows of what it would, not at the part of it that is still open to the eye.
    void aGaussianMostlyBehindAnOpaqueOneWithATailPastItsEdgeIsHidden() {
        splats::Cloud cloud;
        for (int dv = -12; dv <= 12; dv += 2) // a disc of opaque Gaussians 12 pixels in radius round column 20.5
            for (int du = -12; du <= 12; du += 2)
                if (du * du + dv * dv <= 12 * 12)
                    put(cloud, 20.5 + du, 2, 0, 1.0f, dv);
        const std::size_t tail = cloud.opacity.size();
        put(cloud, 26.5, 4, 1, 0.9f); // behind it, and 6 pixels in from its edge: about 3% of it shows, past the edge
        const std::vector<float> w = weights(splat("tail.ply", cloud), {{"feather", Value(0.0)}});
        QVERIFY2(w[tail] == 0.0f, qPrintable(QString::number(w[tail])));
        QVERIFY2(*std::max_element(w.begin(), w.begin() + std::ptrdiff_t(tail)) > 0.9f, "the disc is taken");
    }

    void aGaussianBehindAThinSemiTransparentLayerIsKept() {
        splats::Cloud cloud;
        put(cloud, 20.5, 15, -0.5, 0.5f); // a veil: half of what is behind it shows over the whole of the Gaussian
        put(cloud, 20.5, 3, 1, 0.9f);
        const std::vector<float> w = weights(splat("veil.ply", cloud), {{"feather", Value(0.0)}});
        QVERIFY2(w[1] > 0.99f, qPrintable(QString::number(w[1])));
    }

    void aRegionInputWithNoSelectionInItIsASentence() {
        const Value input = splat("h.ply");
        const Result<Values> made = select(input, {{"region", input}});
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("region"));
        QVERIFY(made.errors().first().message.endsWith('.'));
    }

    void aRegionOfAnotherCountOrAMissingInputIsASentence() {
        const Value input = splat("e.ply");
        const Result<Values> other = select(input, {{"region", splat("f.ply", 2)}});
        QVERIFY(!other.ok());
        QCOMPARE(other.errors().first().input, QStringLiteral("region"));
        QVERIFY(other.errors().first().message.endsWith('.'));
        QJsonObject noPose = input.json().toObject();
        noPose.remove("meta");
        const Result<Values> bare = select(Value(noPose));
        QVERIFY(!bare.ok());
        QCOMPARE(bare.errors().first().input, QStringLiteral("splat"));
    }

    // #1110: the mask painted on the node's own face (`painted`, a file) is the mask when none is wired, and gives the weights the same
    // mask wired in would; a wired one wins; none at all selects nothing, and a mask of another shape is refused on `painted`.
    void aPaintedMaskGivesTheWeightsTheSameMaskWiredInDoes() {
        const Value input = splat("painted.ply");
        const Value wired = mask();
        const Values viaPainted{{"painted", Value(wired.media().path())}, {"feather", Value(0.0)}};
        QCOMPARE(weights(input, viaPainted), weights(input, {{"mask", wired}, {"feather", Value(0.0)}}));
        const Value everything = maskFile("all.png", kSide, [](int) { return true; });
        Values both = viaPainted;
        both.insert("mask", everything);
        QCOMPARE(weights(input, both), weights(input, {{"mask", everything}, {"feather", Value(0.0)}})); // the wired one wins
    }

    void noMaskAtAllRunsAndSelectsNothing() {
        const Result<Values> made = m_kernels.node("fugue/select-splat-region")->run(context({{"splat", splat("empty.ply")}}));
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.errors().first().message));
        const std::vector<float> w = read(made.value().value("region")).region;
        QCOMPARE(w.size(), std::size_t(Count));
        QCOMPARE(*std::max_element(w.begin(), w.end()), 0.0f);
    }

    void aPaintedMaskOfAnotherShapeOrThatIsNotThereIsASentenceOnPainted() {
        const Value input = splat("shape.ply");
        const Value wide = maskFile("wide.png", kSide * 2, kSide, [](int) { return true; });
        const Result<Values> other = select(input, {{"painted", Value(wide.media().path())}});
        QVERIFY(!other.ok());
        QCOMPARE(other.errors().first().input, QStringLiteral("painted"));
        QVERIFY(other.errors().first().message.endsWith('.'));
        const Result<Values> gone = select(input, {{"painted", Value(m_dir.filePath("gone.png"))}});
        QVERIFY(!gone.ok());
        QCOMPARE(gone.errors().first().input, QStringLiteral("painted"));
        NodeContext c = context({{"splat", input}, {"painted", Value(m_dir.filePath("gone.png"))}});
        QCOMPARE(m_kernels.node("fugue/select-splat-region")->check(c).size(), 1);
    }

    // #1109: a linked camera (Render Splat's `camera` output) is the view the mask was painted on, over the node's own numbers.
    void aLinkedCameraReplacesTheNodesOwnCameraAndWindow() {
        const Value input = splat("camera.ply");
        const Values turned{{"azimuth", Value(15.0)}, {"x", Value(0.05)}, {"y", Value(0.1)}, {"w", Value(0.9)}, {"h", Value(0.8)}, {"feather", Value(8.0)}};
        Values drawing = turned;
        drawing.insert("splat", input);
        const Result<Values> drawn = m_kernels.node("fugue/render-splat")->run(context(drawing, QStringLiteral("fugue/render-splat")));
        QVERIFY2(drawn.ok(), qPrintable(drawn.ok() ? QString() : drawn.errors().first().message));
        Values linked = turned;
        for (const char *own : {"azimuth", "x", "y", "w", "h"}) // numbers of its own that the camera must win over
            linked.insert(own, Value(own == QByteArray("azimuth") ? 40.0 : 0.5));
        linked.insert("camera", drawn.value().value("camera"));
        const std::vector<float> viaCamera = weights(input, linked);
        const std::vector<float> typedIn = weights(input, turned);
        QCOMPARE(viaCamera, typedIn);
        QVERIFY(weights(input, {{"feather", Value(8.0)}}) != typedIn); // the camera made a difference
    }

    // #1109 follow-ups: a window the linked camera makes impossible is the camera's fault, and while a camera is linked the node's own
    // camera and window numbers are no part of its cache key (the scheduler reads unkeyedInputs).
    void aLinkedCamerasBadWindowIsReportedOnTheCamera() {
        const Value input = splat("badwindow.ply");
        const Result<Values> drawn = m_kernels.node("fugue/render-splat")->run(context({{"splat", input}}, QStringLiteral("fugue/render-splat")));
        QVERIFY(drawn.ok());
        Value camera = drawn.value().value("camera");
        QJsonObject handle = camera.json().toObject();
        QJsonObject meta = handle.value("meta").toObject();
        meta.insert("w", 0.0);
        handle.insert("meta", meta);
        const Result<Values> made = select(input, {{"camera", Value(handle)}});
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("camera"));
        QCOMPARE(select(input, {{"w", Value(0.0)}}).errors().first().input, QStringLiteral("w")); // its own window: its own number
    }

    void aLinkedCameraLeavesTheNodesOwnNumbersOutOfItsKey() {
        const NodeKernel *kernel = m_kernels.node("fugue/select-splat-region").get();
        NodeContext c = context({{"splat", splat("key.ply")}});
        QVERIFY(kernel->unkeyedInputs(c).isEmpty());
        c.linkedInputs.insert("camera"); // linked, and its value not known (or empty): the node's own numbers are the ones used, so they are keyed
        QVERIFY(kernel->unkeyedInputs(c).isEmpty());
        c.inputs.insert("camera", cameraValue(splat("key.ply")));
        const QStringList left = kernel->unkeyedInputs(c);
        QCOMPARE(left, nodes::cameraNumberNames());
        QCOMPARE(left.size(), 12);
        QVERIFY(left.contains("azimuth") && left.contains("lens") && left.contains("h"));
    }

    // #1110 review: a mask painted at one view is used only at that view. Another view, by a link or a number changed behind the face's back,
    // is a sentence on `painted`, not a selection of the wrong part; a mask with no record (an older document) is believed.
    void aPaintedMaskIsUsedOnlyAtTheViewItWasPaintedAt() {
        const Value input = splat("view.ply");
        const QString file = mask().media().path();
        const auto viewOf = [&](const Values &more) {
            return QString::fromUtf8(QJsonDocument(nodes::viewNumbers(context(more))).toJson(QJsonDocument::Compact));
        };
        const QString here = viewOf({});
        const std::vector<float> wired = weights(input, {{"mask", mask()}, {"feather", Value(0.0)}});
        QCOMPARE(weights(input, {{"painted", Value(file)}, {"painted_view", Value(here)}, {"feather", Value(0.0)}}), wired);
        QCOMPARE(weights(input, {{"painted", Value(file)}, {"feather", Value(0.0)}}), wired); // no record: as before
        // The numbers as a person typed them, a rounding away from the record: the same view.
        QJsonObject rounded = QJsonDocument::fromJson(here.toUtf8()).object();
        rounded.insert("azimuth", rounded.value("azimuth").toDouble() + 1e-9);
        QCOMPARE(weights(input, {{"painted", Value(file)}, {"painted_view", Value(QString::fromUtf8(QJsonDocument(rounded).toJson()))}, {"feather", Value(0.0)}}), wired);
        // Another yaw, another window, a linked camera (whose numbers replace the node's own).
        for (const Values &moved : {Values{{"azimuth", Value(25.0)}}, Values{{"w", Value(0.5)}}, Values{{"camera", cameraValue(input, 40.0)}}}) {
            Values more = moved;
            more.insert("painted", Value(file));
            more.insert("painted_view", Value(here));
            const Result<Values> made = select(input, more);
            QVERIFY(!made.ok());
            QCOMPARE(made.errors().first().input, QStringLiteral("painted"));
            QVERIFY2(made.errors().first().message.contains("another view"), qPrintable(made.errors().first().message));
            QVERIFY(made.errors().first().message.endsWith(')') || made.errors().first().message.endsWith('.'));
        }
        // A wired mask does not care: the paint is not used, whatever it was painted at.
        Values wiredToo{{"mask", mask()}, {"painted", Value(file)}, {"painted_view", Value(here)}, {"azimuth", Value(25.0)}, {"feather", Value(0.0)}};
        QVERIFY(select(input, wiredToo).ok());
        // Nothing painted is no mismatch, whatever the record says.
        QVERIFY(m_kernels.node("fugue/select-splat-region")->run(context({{"splat", input}, {"painted_view", Value(here)}, {"azimuth", Value(25.0)}})).ok());
    }

    // #1110 review: a painted file that is not there is no check's failure while a mask is wired (it is not used).
    void aWiredMaskMakesAMissingPaintedFileNoFault() {
        const NodeKernel *kernel = m_kernels.node("fugue/select-splat-region").get();
        NodeContext c = context({{"splat", splat("unused.ply")}, {"painted", Value(m_dir.filePath("gone.png"))}});
        QCOMPARE(kernel->check(c).size(), 1);
        c.linkedInputs.insert("mask"); // linked, no picture yet: the painted one may be the one used, so it is keyed; a missing file is the run's to report
        QVERIFY(kernel->check(c).isEmpty());
        QVERIFY(kernel->unkeyedInputs(c).isEmpty());
        c.inputs.insert("mask", Value(QStringLiteral("not a picture"))); // linked to something that is no picture: maskFor falls back to the painted one
        QVERIFY(kernel->unkeyedInputs(c).isEmpty());
        QCOMPARE(kernel->check(c).size(), 1);
        c.inputs.insert("mask", mask()); // a picture: the painted one is not used
        QVERIFY(kernel->check(c).isEmpty());
        QCOMPARE(kernel->unkeyedInputs(c), (QStringList{"painted", "painted_view"}));
    }

    // #1110 review, through the scheduler: Select Splat Region's cache key follows the camera it is given, not the numbers it ignores. A
    // changed linked camera (Render Splat's yaw) runs it again; a change that leaves the camera's numbers alone (Render Splat's width), or the
    // node's own number that the camera overrides, does not. With no camera linked the own number decides.
    void theSchedulerReRunsSelectSplatRegionForAChangedCameraOnly() {
        test::World world;
        world.registry = Registry(); // the real nodes, with a fake source of the splat and a sink beside them
        world.kernels = Kernels();
        nodes::addBuiltinNodeTypes(world.registry);
        nodes::addBuiltinKernels(world.kernels);
        const Value input = splat("scheduled.ply");
        world.type("fugue/splat-source", "'inputs': [], 'outputs': [{'name': 'splat', 'type': 'fugue/splat'}]",
                   [input](const NodeContext &) -> Result<Values> { return Values{{"splat", input}}; });
        world.type("fugue/value-sink", "'sink': true, 'inputs': [{'name': 'value', 'type': 'fugue/splat'}], 'outputs': []",
                   [](const NodeContext &) -> Result<Values> { return Values{}; });
        const auto graph = [&](double yaw, int width, double own, bool linked) {
            QJsonObject select{{"type", "fugue/select-splat-region"}, {"version", "1.2.0"},
                               {"inputs", QJsonObject{{"splat", QJsonObject{{"from", "src.splat"}}}, {"azimuth", own}}}};
            if (linked) {
                QJsonObject inputs = select.value("inputs").toObject();
                inputs.insert("camera", QJsonObject{{"from", "render.camera"}});
                select.insert("inputs", inputs);
            }
            return world.graph(QJsonObject{
                {"src", QJsonObject{{"type", "fugue/splat-source"}}},
                {"render", QJsonObject{{"type", "fugue/render-splat"}, {"version", "1.1.0"},
                                       {"inputs", QJsonObject{{"splat", QJsonObject{{"from", "src.splat"}}}, {"azimuth", yaw}, {"width", width}}}}},
                {"select", select},
                {"sink", QJsonObject{{"type", "fugue/value-sink"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "select.region"}}}}}}}});
        };
        const QStringList ran{"node.running select", "node.done select"}, cached{"node.cached select"};
        const auto first = world.run(graph(10, 0, 99, true));
        QCOMPARE(first.outcome.status, RunStatus::Ok);
        QCOMPARE(test::traceOf(world.run(graph(10, 0, 5, true)).events, {"select"}), cached);   // its own yaw: the camera's is the one used
        QCOMPARE(test::traceOf(world.run(graph(10, 96, 5, true)).events, {"select"}), cached);  // the camera's numbers are the same
        QCOMPARE(test::traceOf(world.run(graph(20, 96, 5, true)).events, {"select"}), ran);     // the camera's yaw moved
        QCOMPARE(test::traceOf(world.run(graph(20, 96, 5, false)).events, {"select"}), ran);    // no camera: its own numbers
        QCOMPARE(test::traceOf(world.run(graph(20, 96, 6, false)).events, {"select"}), ran);
    }

    void aValueThatIsNotACameraIsASentence() {
        const Result<Values> made = select(splat("notcamera.ply"), {{"camera", splat("other.ply")}});
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("camera"));
        QVERIFY(made.errors().first().message.endsWith('.'));
    }

    void aCancelStopsIt() {
        NodeContext c = context({{"splat", splat("g.ply")}, {"mask", mask()}});
        c.cancelled = [] { return true; };
        const Result<Values> made = m_kernels.node("fugue/select-splat-region")->run(c);
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("cancelled"));
    }
};

QTEST_GUILESS_MAIN(TestSelectSplatRegion)
#include "test_select_splat_region.moc"
