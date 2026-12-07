// Choose Images and Continue in the real window (#784, spec 9.10, 12.7), and Video Frame picking by hand (its Use this frame): the run
// ends at the node, which shows its pictures in a strip with a pick ring and its Continue row; a click on a cell picks it (written in the node by the picture's hash); Continue runs only what
// follows, with the node's answer, and the run bar says "waiting for you" meanwhile. Offscreen; the engine's rules (the seeds held, the
// stale picks, Keep last pick, the command line) are tests/nodes/test_pause_choose.cpp.

#include <QBuffer>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <vips/vips8>

#include <memory>

#include "../scroll_checks.h"
#include "../test_home_guard.h"
#include "../test_paths.h"
#include "../window_grab.h"
#include "canvas_app.h"
#include "engine/fake_provider.h"
#include "engine/media.h"
#include "engine/vips.h"
#include "engine/node_kernel.h"
#include "engine/pack_loader.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"
#include "../test_shard.h"

using namespace canvas_test;
using fugue::CanvasRuns;
using fugue::RunService;
using fugue::RunSetup;

namespace {

// A node that makes a list of pictures (the files the test wrote).
class ManyPictures : public fugue::NodeKernel {
public:
    explicit ManyPictures(QList<QJsonObject> pictures) : m_pictures(std::move(pictures)) {}
    fugue::Result<fugue::Values> run(const fugue::NodeContext &) override {
        QList<fugue::Value> items;
        for (const QJsonObject &picture : m_pictures)
            items.append(fugue::Value(fugue::MediaHandle::fromJson(picture).value()));
        return fugue::Values{{"items", fugue::Value::list(items)}};
    }

private:
    QList<QJsonObject> m_pictures;
};

void addManyPicturesType(fugue::Registry &registry) {
    const fugue::Errors errors = registry.addManifest(QJsonDocument::fromJson(
        R"({"manifest": 1, "id": "fugue/many-pictures", "version": "1.0.0", "name": "Many pictures", "runtime": {"kind": "builtin"},
            "inputs": [], "outputs": [{"name": "items", "type": "image", "list": true}]})").object());
    Q_ASSERT(errors.isEmpty());
}

// A Sampler's shape: a randomized seed input and a Count, one picture per item at seed + i, and no seed output, so what the run drew is
// not among its outputs. A picture is a gray of its seed: another seed, other pictures.
class SeededPicture : public fugue::NodeKernel {
public:
    fugue::Result<fugue::Values> run(const fugue::NodeContext &context) override {
        const auto made = fugue::MediaHandle::fromImage(
            (vips::VImage::black(16, 12) + double(qint64(context.input("seed").number()) % 256)).cast(VIPS_FORMAT_UCHAR));
        if (!made)
            return made.error();
        return fugue::Values{{"image", fugue::Value(made.value())}};
    }
};

void addSeededPictureType(fugue::Registry &registry) {
    const fugue::Errors errors = registry.addManifest(QJsonDocument::fromJson(
        R"({"manifest": 1, "id": "fugue/seeded-picture", "version": "1.0.0", "name": "Seeded picture", "runtime": {"kind": "builtin"},
            "inputs": [{"name": "seed", "type": "number", "integer": true, "widget": "seed", "min": 0, "max": 9999, "default": 0},
                       {"name": "count", "type": "number", "integer": true, "min": 1, "max": 16, "default": 1, "count_of": "seed"}],
            "outputs": [{"name": "image", "type": "image"}]})").object());
    Q_ASSERT(errors.isEmpty());
}

QList<QJsonObject> fourPictures(const QString &dir) {
    QList<QJsonObject> pictures;
    for (int i = 0; i < 4; ++i) {
        QImage image(40 + 10 * i, 30, QImage::Format_RGB32);
        image.fill(QColor::fromHsv(i * 90, 200, 220));
        const QString path = QStringLiteral("%1/picture-%2.png").arg(dir).arg(i);
        image.save(path, "PNG");
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            qFatal("cannot read %s", qPrintable(path));
        const QString hash = QStringLiteral("sha256:") + QString::fromLatin1(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex());
        pictures.append({{"type", "image"}, {"path", path}, {"hash", hash}, {"width", image.width()}, {"height", image.height()}, {"format", "png"}});
    }
    return pictures;
}

// The window with its runs, as main() makes them; every folder is in the test's temporary one.
struct RunApp {
    App app;
    std::shared_ptr<fugue::FakeProvider> fake;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;

    RunApp(const QByteArray &graph, const QList<QJsonObject> &pictures, const canvas_test::Look &look = {}) : app(load(graph), {}, look) {
        RunSetup setup;
        addManyPicturesType(app.registry);
        addSeededPictureType(app.registry);
        setup.addNodeTypes = [](fugue::Registry &registry) {
            addSeededPictureType(registry);
            fugue::nodes::addBuiltinNodeTypes(registry);
            fugue::loadInstalledPacks(registry);
            addManyPicturesType(registry);
        };
        setup.addKernels = [pictures](fugue::Kernels &kernels) {
            fugue::nodes::addBuiltinKernels(kernels);
            kernels.add("fugue/many-pictures", std::make_shared<ManyPictures>(pictures));
            kernels.add("fugue/seeded-picture", std::make_shared<SeededPicture>());
        };
        auto *self = this;
        setup.registerProviders = [self](fugue::Registry &registry) {
            if (!self->fake)
                self->fake = std::make_shared<fugue::FakeProvider>(fugue::Description{});
            fugue::ProviderInstance instance;
            instance.name = QStringLiteral("This machine");
            instance.type = QStringLiteral("fake");
            return registry.setProviders({fugue::ProviderEntry{instance, self->fake}});
        };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.consentPath = root + "/remote-consent.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        app.runs = runs.get();
    }
    ~RunApp() {
        qDeleteAll(app.engine.rootObjects());
        runs.reset();
        service.reset();
    }
    QVariant role(const QString &node, int role) const {
        const NodeList *nodes = app.model.nodes();
        for (int row = 0; row < nodes->rowCount(); ++row)
            if (nodes->data(nodes->index(row), NodeList::NodeId).toString() == node)
                return nodes->data(nodes->index(row), role);
        return {};
    }
    QString state(const QString &node) const { return role(node, NodeList::RunState).toString(); }
    // A click on the item named `name` at `where` (a fraction of its size), as a person makes it: through the window, on what it has
    // drawn. A strip made or widened in the events just handled has its new cells on top of the first until the next frame (its Row
    // places them in the polish before it), so a click before that frame lands on whichever cell is on top.
    bool click(const QString &name, QPointF where = {0.5, 0.5}) {
        bool swapped = false;
        const auto connection = QObject::connect(app.window, &QQuickWindow::frameSwapped, app.window, [&swapped] { swapped = true; });
        app.window->update();
        const bool drawn = QTest::qWaitFor([&swapped] { return swapped; });
        QObject::disconnect(connection);
        QQuickItem *target = item(app.window->contentItem(), name);
        if (!drawn || !target || !target->isVisible())
            return false;
        QTest::mouseClick(app.window, Qt::LeftButton, {}, target->mapToScene(QPointF(target->width() * where.x(), target->height() * where.y())).toPoint());
        return true;
    }
    // A click on the check in the corner of strip cell `index`.
    bool clickCheck(int index) { return click(QStringLiteral("stripCheck%1").arg(index)); }
    QStringList pickedOf(const QString &node) const {
        QStringList picked;
        const QVariantList items = role(node, NodeList::Items).toList();
        for (int i = 0; i < items.size(); ++i)
            if (items.at(i).toMap().value("picked").toBool())
                picked << QString::number(i);
        return picked;
    }
};

// The Choose Images node is resized wide enough for its four pictures: at the default width the strip pages (+N).
const QByteArray kGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "many": {"type": "fugue/many-pictures", "version": "1.0.0"},
    "choose": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": {"from": "many.items"}}},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "choose.images"}, "width": 32, "height": 24}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"many": {"pos": [0, 0]}, "choose": {"pos": [300, 0], "size": [320, 0]}, "rz": {"pos": [700, 0], "picture": "show"}, "show": {"pos": [1000, 0]}}}
})";

// A long text held by a Pause, as a text model's answer is when you are asked to check it.
QByteArray promptPause() {
    QStringList lines;
    for (int i = 1; i <= 30; ++i)
        lines << QString("%1. a red fox in the snow at dawn").arg(i);
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "%1"}},
    "check": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "check": {"pos": [300, 0], "title": "Check the prompt"}, "show": {"pos": [600, 0]}},
             "view": {"center": [420, 200], "zoom": 1}}
})").arg(lines.join("\\n")).toUtf8();
}

// Red, green and blue, one frame each, as an mp4 in `dir`: the colour of a frame names it.
QString threeFrameClip(const QString &dir) {
    const QString path = dir + QStringLiteral("/rgb.mp4");
    QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
    for (const char *colour : {"red", "green", "blue"})
        args << "-f" << "lavfi" << "-i" << QStringLiteral("color=c=%1:s=32x32:r=1:d=1").arg(QLatin1String(colour));
    args << "-filter_complex" << "[0][1][2]concat=n=3,settb=1/24,setpts=N,fps=24[v]" << "-map" << "[v]" << "-c:v" << "libx264" << "-pix_fmt" << "yuv420p" << path;
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"), args);
    if (!ffmpeg.waitForFinished(30000) || ffmpeg.exitCode() != 0)
        qFatal("cannot make %s: %s", qPrintable(path), ffmpeg.readAllStandardError().constData());
    return path;
}

} // namespace

class TestPauseChooseWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QVERIFY(fugue::initVips()); }

    void theRunEndsAtChooseImagesThePicksAreWrittenByHashAndContinueRunsTheRest() {
        QTemporaryDir files;
        RunApp r(kGraph, fourPictures(files.path()));
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        // A run that ends at the node is not a failed one.
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));

        // The node waits, shows its four pictures with a strip nothing is picked on, and asks for a pick; what follows is skipped.
        QCOMPARE(r.state("choose"), QStringLiteral("waiting"));
        QCOMPARE(r.state("rz"), QStringLiteral("skipped"));
        QCOMPARE(r.runs->waitingCount(), 1);
        QCOMPARE(r.role("choose", NodeList::Items).toList().size(), 4);
        QVERIFY(r.role("choose", NodeList::StripRect).toRectF().width() > 0);
        QVERIFY(r.pickedOf("choose").isEmpty());
        QVERIFY(r.role("choose", NodeList::ActionRect).toRectF().width() > 0);
        QVERIFY(r.role("choose", NodeList::ActionRect).toRectF().top() >= r.role("choose", NodeList::StripRect).toRectF().bottom());
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("enabled").toBool(), false);
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("text").toString(), QStringLiteral("Click the ones to keep"));
        // Continue with nothing picked does nothing.
        QVERIFY(r.runs->continueNode("choose").isEmpty());

        // A click on the check in a cell's corner picks it: the ring, the count and the answer in the node, by the pictures' hashes.
        // The check is at least 24 px, and a click on the cell elsewhere only shows the picture.
        QTRY_VERIFY(item(r.app.window->contentItem(), "stripCheck1"));
        QVERIFY(item(r.app.window->contentItem(), "stripCheck1")->width() >= 24);
        QVERIFY(r.clickCheck(1));
        QTRY_COMPARE(r.pickedOf("choose"), (QStringList{"1"}));
        QVERIFY(r.clickCheck(3));
        QTRY_COMPARE(r.pickedOf("choose"), (QStringList{"1", "3"}));
        QCOMPARE(r.role("choose", NodeList::Item).toInt(), 0); // picking did not move the picture shown
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("enabled").toBool(), true);
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("text").toString(), QStringLiteral("2 of 4 picked"));
        const QJsonArray written = QJsonDocument::fromJson(r.app.model.document().graph.nodes.value("choose").inputs.value("picks").literal().toString().toUtf8()).array();
        QCOMPARE(written.size(), 2);
        QVERIFY(written.at(0).toString().startsWith("sha256:"));
        // A click again takes the pick back, and one on the cell itself shows that picture without picking.
        QVERIFY(r.clickCheck(3));
        QTRY_COMPARE(r.pickedOf("choose"), (QStringList{"1"}));
        QVERIFY(r.clickCheck(3));
        QTRY_COMPARE(r.pickedOf("choose"), (QStringList{"1", "3"}));
        QVERIFY(r.click("stripItem2", {0.25, 0.75}));
        QTRY_COMPARE(r.role("choose", NodeList::Item).toInt(), 2);
        QCOMPARE(r.pickedOf("choose"), (QStringList{"1", "3"}));
        QTRY_VERIFY(item(r.app.window->contentItem(), "continueButton"));

        // A check after the edit (the picks are one) does not take the waiting away: the node still has no answer to run with.
        {
            QSignalSpy applied(r.runs.get(), &CanvasRuns::checkApplied);
            r.runs->checkNow();
            QVERIFY(applied.wait(5000));
            QCOMPARE(r.state("choose"), QStringLiteral("waiting"));
            QVERIFY(r.role("choose", NodeList::ActionRect).toRectF().width() > 0);
        }

        // Continue is one press: the node leaves "waiting" at once, and a second press starts nothing.
        // Continue: only what follows runs, over the two pictures that were picked.
        const QString run = r.runs->continueNode("choose");
        QVERIFY(!run.isEmpty());
        QCOMPARE(r.state("choose"), QStringLiteral("stale"));
        QVERIFY(r.runs->continueNode("choose").isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.state("choose"), QStringLiteral("cached"));
        QCOMPARE(r.state("rz"), QStringLiteral("cached"));
        QCOMPARE(r.role("rz", NodeList::Items).toList().size(), 2);
        QCOMPARE(r.runs->waitingCount(), 0);
        QVERIFY(r.role("choose", NodeList::ActionRect).toRectF().isEmpty());
        // The check after a Continue shows what it made as done, not stale (it uses the same answers).
        {
            QSignalSpy applied(r.runs.get(), &CanvasRuns::checkApplied);
            r.runs->checkNow();
            QVERIFY(applied.wait(5000));
            QCOMPARE(r.state("choose"), QStringLiteral("cached"));
            QCOMPARE(r.state("rz"), QStringLiteral("cached"));
        }
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Continue must not make new pictures when the seed is a Sampler's: a randomized seed and a Count of 4 on a node that has no seed
    // output. The paused run's `auto` is held, so the picks still match and the node does not wait again.
    void aSamplersRandomSeedAndCountStayPutAcrossContinue() {
        QTemporaryDir files;
        const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "sam": {"type": "fugue/seeded-picture", "version": "1.0.0", "inputs": {"seed": {"auto": "random"}, "count": 4}},
    "choose": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": {"from": "sam.image"}}},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "choose.images"}, "width": 32, "height": 24}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"sam": {"pos": [0, 0]}, "choose": {"pos": [300, 0]}, "rz": {"pos": [700, 0], "picture": "show"}, "show": {"pos": [1000, 0]}}}
})";
        RunApp r(graph, {});
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("choose"), QStringLiteral("waiting"));
        QCOMPARE(r.role("choose", NodeList::Items).toList().size(), 4);
        QVERIFY(r.runs->togglePick("choose", 0));
        QVERIFY(r.runs->togglePick("choose", 2));
        QVERIFY(!r.runs->continueNode("choose").isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(r.state("choose"), QStringLiteral("cached")); // not waiting again for new pictures
        QCOMPARE(r.role("rz", NodeList::Items).toList().size(), 2);
        QCOMPARE(r.runs->waitingCount(), 0);
    }

    // The sampler-shaped graph with an Increment seed (a literal: no `auto`, and no seed output): Continue sends the seed the paused run
    // was sent, and the seed in the document does not advance again.
    static QByteArray incrementGraph(const QString &middle) {
        return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "sam": {"type": "fugue/seeded-picture", "version": "1.0.0", "inputs": {"seed": 100, "count": 4}},
    %1
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "%2"}, "width": 32, "height": 24}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"sam": {"pos": [0, 0], "increment": ["seed"]}, "rz": {"pos": [700, 0], "picture": "show"}, "show": {"pos": [1000, 0]}}}
})").arg(middle, middle.contains("pause") ? "mid.value" : "mid.images").toUtf8();
    }
    void anIncrementSeedStaysPutAcrossContinueForBothNodes_data() {
        QTest::addColumn<QString>("middle");
        QTest::newRow("choose") << R"("mid": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": {"from": "sam.image"}}},)";
        QTest::newRow("pause") << R"("mid": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "sam.image"}}},)";
    }
    void anIncrementSeedStaysPutAcrossContinueForBothNodes() {
        QFETCH(QString, middle);
        RunApp r(incrementGraph(middle), {});
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("mid"), QStringLiteral("waiting"));
        // The run used 100 and the document went on to 104 (Increment advances by Count).
        QCOMPARE(r.app.model.document().graph.nodes.value("sam").inputs.value("seed").literal().toInt(), 104);
        if (middle.contains("choose")) {
            QVERIFY(r.runs->togglePick("mid", 1));
            QVERIFY(r.runs->togglePick("mid", 2));
        }
        QVERIFY(!r.runs->continueNode("mid").isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(r.state("mid"), QStringLiteral("cached")); // the same pictures: not waiting again
        QCOMPARE(r.runs->waitingCount(), 0);
        QCOMPARE(r.app.model.document().graph.nodes.value("sam").inputs.value("seed").literal().toInt(), 104); // not advanced twice
    }

    // A seed the person edits between the pause and Continue takes effect (the canvas is where they edit): the pictures change, the picks
    // do not match, and the node waits again.
    void aSeedEditedAfterThePauseIsNotHeld() {
        RunApp r(incrementGraph(R"("mid": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": {"from": "sam.image"}}},)"), {});
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(r.runs->togglePick("mid", 0));
        QVERIFY(r.app.model.widgets()->setText("sam", "seed", "5000").isEmpty());
        QVERIFY(!r.runs->continueNode("mid").isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(r.state("mid"), QStringLiteral("waiting"));
    }

    // Deleting an upstream node between the pause and Continue: its drawn seed is dropped, not sent as an override that fails the compile.
    void aDeletedUpstreamNodeDoesNotFailTheContinue() {
        const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/seeded-picture", "version": "1.0.0", "inputs": {"seed": {"auto": "random"}}},
    "b": {"type": "fugue/seeded-picture", "version": "1.0.0", "inputs": {"seed": {"auto": "random"}}},
    "mid": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": [{"from": "a.image"}, {"from": "b.image"}]}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "mid.images"}}}
  }},
  "layout": {"nodes": {"a": {"pos": [0, 0]}, "b": {"pos": [0, 300]}, "mid": {"pos": [400, 0]}, "show": {"pos": [800, 0]}}}
})";
        RunApp r(graph, {});
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("mid"), QStringLiteral("waiting"));
        QVERIFY(r.runs->togglePick("mid", 0));
        r.app.model.select({"b"});
        r.app.model.deleteSelection();
        QVERIFY(!r.runs->continueNode("mid").isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok")); // no "There is no node b" from the compile
        QCOMPARE(r.state("mid"), QStringLiteral("cached"));
    }

    // A Continue that ends without a word from its node (a compile error, a cancel before it began) leaves the node waiting, with its
    // Continue. The end is fed by hand, before the real run's own events come.
    void aContinueThatEndsWithoutAWordLeavesTheNodeWaiting() {
        QTemporaryDir files;
        RunApp r(kGraph, fourPictures(files.path()));
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(r.runs->togglePick("choose", 1));
        const QString id = r.runs->continueNode("choose");
        QVERIFY(!id.isEmpty());
        QCOMPARE(r.state("choose"), QStringLiteral("stale"));
        emit r.service->event(id, QJsonObject{{"event", "run.done"}, {"status", "failed"}, {"errors", QJsonArray()}});
        QCOMPARE(r.state("choose"), QStringLiteral("waiting"));
        QVERIFY(r.role("choose", NodeList::ActionRect).toRectF().width() > 0);
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("enabled").toBool(), true);
    }

    // A Choose Images whose picture is hidden (#263) still shows its strip, its checks and its Continue row while it waits.
    void aHiddenPictureStillShowsTheStripAndThePicks() {
        QTemporaryDir files;
        QByteArray graph = kGraph;
        graph.replace(R"("size": [320, 0]})", R"("size": [320, 0], "picture": "hide"})");
        RunApp r(graph, fourPictures(files.path()));
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("choose"), QStringLiteral("waiting"));
        QCOMPARE(r.role("choose", NodeList::Items).toList().size(), 4);
        QVERIFY(r.role("choose", NodeList::StripRect).toRectF().width() > 0);
        QTRY_VERIFY(item(r.app.window->contentItem(), "stripCheck0"));
        QVERIFY(r.clickCheck(0));
        QTRY_COMPARE(r.pickedOf("choose"), (QStringList{"0"}));
        // Space picks the picture shown, from the strip's own focus.
        QQuickItem *strip = item(r.app.window->contentItem(), "itemStrip");
        QVERIFY(strip);
        strip->forceActiveFocus();
        QTest::keyClick(r.app.window, Qt::Key_Space);
        QTRY_COMPARE(r.pickedOf("choose"), (QStringList{}));
    }

    // The text a Pause holds scrolls in the node when it does not fit, waiting for you and after Continue: the slot is the placeholder's
    // size before the run, and with the node selected the wheel over the words scrolls them, not the canvas.
    void aHeldTextTooLongForItsSlotScrollsInTheNode() {
        RunApp r(promptPause(), {});
        QVERIFY(r.app.open());
        QCOMPARE(r.role("check", NodeList::ThumbnailText).toString(), QStringLiteral("No result yet"));
        const QSizeF placeholder = r.role("check", NodeList::ThumbnailRect).toRectF().size();
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("check"), QStringLiteral("waiting"));
        QCOMPARE(r.role("check", NodeList::ThumbnailRect).toRectF().size(), placeholder);

        const auto scroller = [&] { return item(item(r.app.window->contentItem(), "node-check"), "textScroller"); };
        QTRY_VERIFY(scroller() && scroll_checks::barOf(scroller()) && scroll_checks::barOf(scroller())->isVisible());
        QVERIFY(item(item(r.app.window->contentItem(), "node-show"), "textScroller")); // a Preview of the same text, too
        const auto y = [&] { return scroller()->property("contentY").toDouble(); };
        r.app.model.select({"check"});
        const qreal zoom = r.app.zoom();
        scroll_checks::wheelAt(r.app.window, scroll_checks::centerOf(scroller()), -120);
        QTRY_VERIFY(y() > 0);
        QCOMPARE(r.app.zoom(), zoom);

        QVERIFY(!r.runs->continueNode("check").isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QTRY_COMPARE(r.state("check"), QStringLiteral("cached"));
        QCOMPARE(r.role("check", NodeList::ThumbnailRect).toRectF().size(), placeholder);
        QTRY_VERIFY(scroller() && scroll_checks::barOf(scroller())->isVisible());
        r.app.model.select({"check"});
        scroll_checks::wheelAt(r.app.window, scroll_checks::centerOf(scroller()), -120);
        QTRY_VERIFY(y() > 0);
        QCOMPARE(r.app.zoom(), zoom);
        QTest::mouseDClick(r.app.window, Qt::LeftButton, {}, scroll_checks::centerOf(scroller()));
        QTRY_VERIFY(item(r.app.window->contentItem(), "textArea"));
        QVERIFY(item(r.app.window->contentItem(), "textArea")->property("text").toString().endsWith("30. a red fox in the snow at dawn"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<folder>: a Pause holding a long text, waiting, dark and light. Pictures only.
    void aHeldTextLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        for (const char *theme : {"catppuccin", "catppuccin-latte"}) {
            RunApp r(promptPause(), {}, canvas_test::Look{theme, 8, "compact"});
            QVERIFY(r.app.open());
            r.app.window->resize(1000, 700);
            QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
            r.app.key(Qt::Key_Return, Qt::ControlModifier);
            QTRY_COMPARE(finished.size(), 1);
            QTest::qWait(400);
            QVERIFY(test_support::grab(r.app.window).save(QString("%1/pause-%2.png").arg(out, theme)));
            QQuickItem *scroller = item(item(r.app.window->contentItem(), "node-check"), "textScroller");
            if (!scroller)
                continue;
            r.app.model.select({"check"});
            scroll_checks::wheelAt(r.app.window, scroll_checks::centerOf(scroller), -240);
            QTest::mouseMove(r.app.window, scroll_checks::centerOf(scroll_checks::barOf(scroller)));
            QTest::qWait(400);
            QVERIFY(test_support::grab(r.app.window).save(QString("%1/pause-%2-scrolled.png").arg(out, theme)));
        }
    }

    // Video Frame, Pick by hand (9.10): the run stops at the node with the video made, its face steps to the next frame (written in
    // `position`), and Use this frame goes on with that frame, the video from the cache.
    void aVideoFrameWaitsAndUseThisFrameGoesOnWithTheFrameStepped() {
        QTemporaryDir files;
        const QByteArray graph = QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "clip": {"type": "fugue/load-video", "version": "1.0.0", "inputs": {"file": "%1"}},
    "frame": {"type": "fugue/video-frame", "version": "1.0.0", "inputs": {"video": {"from": "clip.video"}, "position": 0, "mode": "Pick by hand"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "frame.image"}}}
  }},
  "layout": {"nodes": {"clip": {"pos": [0, 0]}, "frame": {"pos": [300, 0]}, "show": {"pos": [700, 0]}}, "view": {"center": [500, 250], "zoom": 1}}
})").arg(threeFrameClip(files.path())).toUtf8();
        RunApp r(graph, {});
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.state("frame"), QStringLiteral("waiting"));
        QCOMPARE(r.state("show"), QStringLiteral("skipped"));
        const QVariantMap action = r.role("frame", NodeList::Action).toMap();
        QCOMPARE(action.value("text").toString(), QStringLiteral("Step to the frame"));
        QCOMPARE(action.value("label").toString(), QStringLiteral("Use this frame"));

        // The face steps to the next frame: the node still waits, with the green frame in `position`.
        QTRY_VERIFY(item(r.app.window->contentItem(), "frameNext") && item(r.app.window->contentItem(), "frameNext")->isEnabled());
        QVERIFY(r.click("frameNext"));
        QTRY_COMPARE(r.app.model.document().graph.nodes.value("frame").inputs.value("position").literal().toDouble(), 0.5);
        QCOMPARE(r.state("frame"), QStringLiteral("waiting"));

        QVERIFY(r.click("continueButton"));
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.state("clip"), QStringLiteral("cached"));
        QCOMPARE(r.state("show"), QStringLiteral("cached"));
        QCOMPARE(r.runs->waitingCount(), 0);
        const QImage shown(QUrl(r.role("show", NodeList::Thumbnail).toString()).toLocalFile());
        QVERIFY(!shown.isNull());
        const QColor middle = shown.pixelColor(shown.width() / 2, shown.height() / 2);
        QVERIFY2(middle.green() > 100 && middle.red() < 50 && middle.blue() < 50, qPrintable(middle.name())); // the green frame (#008000)
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }
};

FUGUE_TEST_MAIN(TestPauseChooseWindow, QGuiApplication)
#include "test_pause_choose_window.moc"
