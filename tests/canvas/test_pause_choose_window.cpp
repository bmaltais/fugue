// Choose Images and Continue in the real window (#784, spec 9.10, 12.7): the run ends at the node, which shows its pictures in a strip
// with a pick ring and its Continue row; a click on a cell picks it (written in the node by the picture's hash); Continue runs only what
// follows, with the node's answer, and the run bar says "waiting for you" meanwhile. Offscreen; the engine's rules (the seeds held, the
// stale picks, Keep last pick, the command line) are tests/nodes/test_pause_choose.cpp.

#include <QBuffer>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

#include "../test_home_guard.h"
#include "../test_paths.h"
#include "canvas_app.h"
#include "engine/fake_provider.h"
#include "engine/media.h"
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

    RunApp(const QByteArray &graph, const QList<QJsonObject> &pictures) : app(load(graph)) {
        RunSetup setup;
        addManyPicturesType(app.registry);
        setup.addNodeTypes = [](fugue::Registry &registry) {
            fugue::nodes::addBuiltinNodeTypes(registry);
            fugue::loadInstalledPacks(registry);
            addManyPicturesType(registry);
        };
        setup.addKernels = [pictures](fugue::Kernels &kernels) {
            fugue::nodes::addBuiltinKernels(kernels);
            kernels.add("fugue/many-pictures", std::make_shared<ManyPictures>(pictures));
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
    QStringList pickedOf(const QString &node) const {
        QStringList picked;
        const QVariantList items = role(node, NodeList::Items).toList();
        for (int i = 0; i < items.size(); ++i)
            if (items.at(i).toMap().value("picked").toBool())
                picked << QString::number(i);
        return picked;
    }
};

const QByteArray kGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "many": {"type": "fugue/many-pictures", "version": "1.0.0"},
    "choose": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": {"from": "many.items"}}},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "choose.images"}, "width": 32, "height": 24}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"many": {"pos": [0, 0]}, "choose": {"pos": [300, 0]}, "rz": {"pos": [700, 0], "picture": "show"}, "show": {"pos": [1000, 0]}}}
})";

} // namespace

class TestPauseChooseWindow : public QObject {
    Q_OBJECT

private slots:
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

        // Two clicks on the strip: the ring, the count and the answer in the node, by the pictures' hashes.
        QVERIFY(r.runs->togglePick("choose", 1));
        QVERIFY(r.runs->togglePick("choose", 3));
        QCOMPARE(r.pickedOf("choose"), (QStringList{"1", "3"}));
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("enabled").toBool(), true);
        QCOMPARE(r.role("choose", NodeList::Action).toMap().value("text").toString(), QStringLiteral("2 of 4 picked"));
        const QJsonArray written = QJsonDocument::fromJson(r.app.model.document().graph.nodes.value("choose").inputs.value("picks").literal().toString().toUtf8()).array();
        QCOMPARE(written.size(), 2);
        QVERIFY(written.at(0).toString().startsWith("sha256:"));
        // A click again takes the pick back.
        QVERIFY(r.runs->togglePick("choose", 3));
        QCOMPARE(r.pickedOf("choose"), (QStringList{"1"}));
        QVERIFY(r.runs->togglePick("choose", 3));

        // The strip's cell is a real item of the window and a click on it picks (the Continue chip is there too).
        QTRY_VERIFY(item(r.app.window->contentItem(), "continueButton"));

        // Continue: only what follows runs, over the two pictures that were picked.
        const QString run = r.runs->continueNode("choose");
        QVERIFY(!run.isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.state("choose"), QStringLiteral("cached"));
        QCOMPARE(r.state("rz"), QStringLiteral("cached"));
        QCOMPARE(r.role("rz", NodeList::Items).toList().size(), 2);
        QCOMPARE(r.runs->waitingCount(), 0);
        QVERIFY(r.role("choose", NodeList::ActionRect).toRectF().isEmpty());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }
};

FUGUE_TEST_MAIN(TestPauseChooseWindow, QGuiApplication)
#include "test_pause_choose_window.moc"
