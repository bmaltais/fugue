// Run on (#405) in the real window (Main.qml, offscreen): the run bar's choice for the whole workflow, a node's badge and its menu of the
// targets that can run it, the Run on… command for a selection, and the pictures of each (FUGUE_SHOT_DIR, dark and light).
//
// The model's logic (what is offered, the pins, the undo step) is test_run_on_model's and test_run_placement's; this proves the QML is wired
// to it. Fake providers answer in place of hosts; nothing is contacted, and the providers.json of the test is its own scratch folder.
//   FUGUE_SHOT_DIR=/tmp/shots build/test_run_on_window

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QQuickItem>
#include <QtTest>

#include "canvas_app.h"
#include "engine/fake_provider.h"
#include "run/canvas_runs.h"
#include "run/run_bar.h"
#include "run/run_on_model.h"
#include "run/run_queue.h"
#include "run/run_service.h"
#include "../window_grab.h"

using namespace canvas_test;
using namespace fugue;

namespace {

const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "enh": {"type": "fugue/enhance-prompt", "version": "1.1.0", "inputs": {}, "provider": "Spark"},
    "smp": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {}, "provider": "gx10"},
    "dec": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"samples": {"from": "smp.latent"}}, "provider": "RunPod"},
    "res": {"type": "fugue/restore-image", "version": "1.0.0", "inputs": {}, "provider": "Fugue helper"},
    "pic": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {}}}},
  "layout": {"nodes": {"enh": {"pos": [40, 60]}, "smp": {"pos": [380, 60]}, "dec": {"pos": [720, 60]}, "res": {"pos": [1060, 60]}, "pic": {"pos": [40, 360]}},
             "view": {"center": [640, 300], "zoom": 0.8}}
})";

Description offering(const QStringList &capabilities, bool sharesFiles) {
    Description description;
    description.engine = QStringLiteral("fake");
    description.sharesFilesystem = sharesFiles;
    for (const QString &capability : capabilities) {
        CapabilityOffer offer;
        offer.capability = capability;
        OfferedModel model;
        model.status = ModelStatus::Ready;
        offer.models.append(model);
        description.capabilities.append(offer);
    }
    return description;
}

QList<ProviderInstance> instances() {
    ProviderInstance spark;
    spark.name = "Spark";
    spark.type = "omarchy";
    spark.address = "http://spark.example.ts.net:8080";
    ProviderInstance helper;
    helper.name = "Fugue helper";
    helper.type = "fugue-helper";
    ProviderInstance host;
    host.name = "gx10";
    host.type = "fugue-helper";
    host.address = "http://gx10.example.ts.net:8787";
    ProviderInstance pod;
    pod.name = "RunPod";
    pod.type = "runpod"; // no pod up: no address
    return {spark, helper, host, pod};
}

// What ReadinessSheet shows QML (test_get_ready_sheet's way): a made-up plan, so nothing is fetched or installed.
class FakeSheet : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool open MEMBER open NOTIFY changed)
    Q_PROPERTY(QString phase MEMBER phase NOTIFY changed)
    Q_PROPERTY(QVariantMap view MEMBER view NOTIFY changed)
public:
    bool open = true;
    QString phase = QStringLiteral("review");
    QVariantMap view;
    Q_INVOKABLE void start() {}
    Q_INVOKABLE void cancel() {}
    Q_INVOKABLE void setChoice(const QString &, bool) {}
    Q_INVOKABLE void setFetchHost(const QString &, const QString &) {}
    Q_INVOKABLE void close() {}
    Q_INVOKABLE void changeDestination(const QString &) {}
    Q_INVOKABLE void pickDestination(const QString &) {}
    Q_INVOKABLE void answer(bool) {}
signals:
    void changed();
};

// A model that is on this machine, that the pod lacks: "Get it on RunPod", and no "Download here" (the sampler runs there).
QVariantMap podView() {
    const auto row = [](const QString &name, const QString &size, const QString &hash, bool onPod) {
        QVariantMap m{{"name", name}, {"size", size}, {"host", "huggingface.co"}, {"license", "Apache-2.0"}, {"licenseUrl", ""},
                      {"folder", "~/.local/share/fugue/models/diffusion_models"}, {"typeFrom", ""}, {"state", ""}, {"detail", ""}, {"fraction", 0.0},
                      {"hash", hash}, {"use", QVariantMap()}, {"choice", ""}, {"sizeKnown", true}, {"error", ""}};
        if (onPod) {
            m["fetchOffers"] = QVariantList{QVariantMap{{"host", "RunPod"}, {"line", "RunPod downloads it from huggingface.co into its volume (80 GB free there)."}}};
            m["fetchOn"] = "RunPod";
            m["fetchPinned"] = true;
            m["hostOnly"] = true;
        }
        return m;
    };
    return {{"headline", "Fugue will have RunPod get 1 model, 12.7 GB. The file is already on this computer."},
            {"packs", QVariantList{}}, {"models", QVariantList{row("flux1-dev-Q8_0.gguf", "12.7 GB", "flux", true)}},
            {"destination", "/models"}, {"destinationTitle", "Fugue's models folder"}, {"destinations", QVariantList{}}, {"hasModels", true}, {"optionalModels", QVariantList{}},
            {"hasDownloads", false}, {"busy", false}, {"primary", "Install"}, {"usesCount", 0}, {"freeText", "300 GB free"}, {"sizeText", "0 B"},
            {"lowSpace", false}, {"problems", QStringList{}}, {"question", QVariantMap{}}, {"message", ""}, {"ok", false}, {"retry", QStringList{}}, {"empty", false}};
}

// The window with its runs and the model of Run on, over fake providers.
struct Rig {
    App app;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;
    std::unique_ptr<RunBar> bar;
    std::unique_ptr<RunQueue> queue;
    std::unique_ptr<RunOnModel> runOn;

    explicit Rig(const QString &theme = {}) : app(load(graph), {}, Look{theme, 12}) {
        RunSetup setup;
        setup.addNodeTypes = [](Registry &registry) { nodes::addBuiltinNodeTypes(registry); };
        setup.addKernels = nodes::addBuiltinKernels;
        setup.registerProviders = [](Registry &registry) { return registry.setProviders({}); };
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
        bar = std::make_unique<RunBar>(runs.get(), root + "/run-bar.json", &app.chrome);
        queue = std::make_unique<RunQueue>(RunQueuePaths{root + "/runs", root + "/queue", root + "/engine.lock"}, service.get());
        runOn = std::make_unique<RunOnModel>(&app.model, [] { return instances(); }, [](const ProviderInstance &instance) {
            QStringList capabilities{"latent.encode", "latent.sample", "latent.decode", "image.restore", "image.upscale", "text.encode"};
            if (instance.name == "Spark")
                capabilities = {"text.generate", "image.generate"};
            return Result<std::shared_ptr<Provider>>(std::make_shared<FakeProvider>(offering(capabilities, instance.name == "Fugue helper")));
        });
        runOn->refresh(true);
        QVERIFY(QTest::qWaitFor([this] { return !runOn->asking(); }, 5000));
        app.runs = runs.get();
        app.runBar = bar.get();
        app.runQueue = queue.get();
        app.runOn = runOn.get();
    }
    ~Rig() {
        qDeleteAll(app.engine.rootObjects());
        queue.reset();
        bar.reset();
        runs.reset();
        service.reset();
    }
    QObject *find(const QString &name) const { return app.window->findChild<QObject *>(name); }
    QQuickItem *itemNamed(const QString &name) const { return item(app.window->contentItem(), name); }
    // Every badge in the window (they sit in the nodes' own loaders, which are visual children, not QObject children).
    QList<QQuickItem *> badges() const {
        QList<QQuickItem *> found, todo{app.window->contentItem()};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "runOnBadge")
                found << at;
            todo << at->childItems();
        }
        return found;
    }
    QQuickItem *badgeOf(const QString &node) const {
        for (QQuickItem *at : badges())
            if (at->property("nodeId").toString() == node)
                return at;
        return nullptr;
    }
    QString pinOf(const QString &node) const { return app.model.document().graph.nodes.value(node).provider; }
};

} // namespace

class TestRunOnWindow : public QObject {
    Q_OBJECT

private slots:
    void theRunBarChoiceSetsTheWorkflowTargetInOneUndoStep() {
        Rig r;
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        QQuickItem *choice = nullptr;
        QTRY_VERIFY((choice = r.itemNamed("runToolbarRunOn")));
        QCOMPARE(choice->property("text").toString(), QStringLiteral("Run on: Automatic"));
        QMetaObject::invokeMethod(choice, "tapped");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = r.find("runOnMenu")) && menu->property("opened").toBool());
        QStringList values;
        for (const QVariant &entry : menu->property("entries").toList())
            values << entry.toMap().value("value").toString();
        QCOMPARE(values, (QStringList{"auto", "local", "gx10", "RunPod"}));
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, 2));
        QTRY_COMPARE(r.app.model.document().graph.runOn, QStringLiteral("gx10"));
        QTRY_COMPARE(choice->property("text").toString(), QStringLiteral("Run on: gx10"));
        r.app.model.undo();
        QTRY_COMPARE(choice->property("text").toString(), QStringLiteral("Run on: Automatic"));
        QVERIFY(r.app.warnings.isEmpty() || !r.app.warnings.join('\n').contains("runOn"));
    }

    void aNodesBadgeListsOnlyTheTargetsThatCanRunItAndPinsTheChoice() {
        Rig r;
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.badges().isEmpty()); // every node here is pinned: its badge shows
        QCOMPARE(r.pinOf("res"), QStringLiteral("Fugue helper"));
        // The restore node's badge: press it, the menu lists the helper, the host and the pod, not the text server.
        r.app.model.select({"res"}, "replace");
        QTest::qWait(50);
        QVERIFY2(r.badges().size() >= 4, qPrintable(QString::number(r.badges().size())));
        QQuickItem *restoreBadge = r.badgeOf("res");
        QVERIFY(restoreBadge);
        QCOMPARE(restoreBadge->property("glyph").toString(), QStringLiteral("pin"));
        QMetaObject::invokeMethod(restoreBadge, "tapped");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = r.find("runOnNodeMenu")) && menu->property("opened").toBool());
        QStringList values;
        for (const QVariant &entry : menu->property("entries").toList())
            values << entry.toMap().value("value").toString();
        QCOMPARE(values, (QStringList{"auto", "Fugue helper", "gx10", "RunPod"}));
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, 2));
        QTRY_COMPARE(r.pinOf("res"), QStringLiteral("gx10"));
        r.app.model.undo();
        QCOMPARE(r.pinOf("res"), QStringLiteral("Fugue helper"));
    }

    void theRunOnCommandOpensTheMenuForTheSelection() {
        Rig r;
        QVERIFY(r.app.open());
        r.app.model.select({"enh"}, "replace");
        QVERIFY(r.app.commands.isEnabled("node.run-on"));
        r.app.commands.trigger("node.run-on");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = r.find("runOnNodeMenu")) && menu->property("opened").toBool());
        QStringList values;
        for (const QVariant &entry : menu->property("entries").toList())
            values << entry.toMap().value("value").toString();
        QCOMPARE(values, (QStringList{"auto", "Spark"})); // a text node: the model server, not the helper hosts
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, 0)); // follow the workflow
        QTRY_VERIFY(r.pinOf("enh").isEmpty());
        r.app.model.select({"pic"}, "replace"); // Load Image: no provider serves it
        QVERIFY(!r.app.commands.isEnabled("node.run-on"));
    }

    void theBadgeNeedsNoItemsOnANodeThatIsNeitherPinnedNorUnderThePointer() {
        Rig r;
        QVERIFY(r.app.open());
        r.app.model.select({"pic"}, "replace");
        QTest::qWait(50);
        QVERIFY(!r.badgeOf("pic"));
    }

    // FUGUE_SHOT_DIR=<dir>: the run bar's menu open, a node's menu open, the mixed graph, and Get ready with "Get it on RunPod".
    void pictures_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("name");
        QTest::newRow("dark") << QStringLiteral("tokyo-night") << "dark";
        QTest::newRow("light") << QStringLiteral("flexoki-light") << "light";
    }
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(QString, name);
        if (!QFile::exists("/usr/share/omarchy/themes/" + theme))
            QSKIP("Omarchy's themes are not installed here");
        QDir().mkpath(out);
        Rig r(theme);
        QVERIFY(r.app.open());
        r.app.window->resize(1400, 760);
        QTRY_VERIFY(!r.runOn->asking());
        QTest::qWait(300);
        const auto shot = [&](const QString &what) { QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/run-on-%2-%3.png").arg(out, what, name))); };
        shot("mixed-graph");
        QQuickItem *choice = r.itemNamed("runToolbarRunOn");
        QVERIFY(choice);
        QMetaObject::invokeMethod(choice, "tapped");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = r.find("runOnMenu")) && menu->property("opened").toBool());
        QTest::qWait(200);
        shot("run-bar-menu");
        QMetaObject::invokeMethod(menu, "close");
        QTest::qWait(100);
        r.app.model.select({"res"}, "replace");
        QTest::qWait(50);
        QQuickItem *restoreBadge = r.badgeOf("res");
        QVERIFY(restoreBadge);
        QMetaObject::invokeMethod(restoreBadge, "tapped");
        QTRY_VERIFY((menu = r.find("runOnNodeMenu")) && menu->property("opened").toBool());
        QTest::qWait(200);
        shot("node-menu");
        QMetaObject::invokeMethod(menu, "close");
        r.app.model.undo(); // nothing was picked; the Get ready sheet reads the workflow run on RunPod
        r.runOn->setWorkflow("RunPod");
        r.app.workflows.readiness()->show();
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = r.app.window->findChild<QObject *>("getReadySheet")));
        FakeSheet fake;
        fake.view = podView();
        QVERIFY(sheet->setProperty("sheetModel", QVariant::fromValue(static_cast<QObject *>(&fake))));
        QTRY_VERIFY(r.itemNamed("getReadyRunOn"));
        QTest::qWait(400);
        shot("get-ready");
    }
};

QTEST_MAIN(TestRunOnWindow)
#include "test_run_on_window.moc"
