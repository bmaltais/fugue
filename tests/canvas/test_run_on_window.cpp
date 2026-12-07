// Run on (#405) in the real window (Main.qml, offscreen): the run bar's summary of where the workflow runs and its one menu (the places, then
// the nodes not on the default), a node's header mark and its menu of the targets that can run it, the Run on… command for a selection, and the pictures
// of each (FUGUE_SHOT_DIR, dark and light).
//
// The model's logic (what is offered, the pins, the undo step) is test_run_on_model's and test_run_placement's; this proves the QML is wired
// to it. Fake providers answer in place of hosts; nothing is contacted, and the providers.json of the test is its own scratch folder.
//   FUGUE_SHOT_DIR=/tmp/shots build/test_run_on_window

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QAccessible>
#include <QAccessibleObject>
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

// A workflow that runs on RunPod by default, with the VAE Decode set to this computer: the pictures' graph, and the marks' tests.
const QByteArray defaultOnPod = R"({
  "fugue": 1,
  "graph": {"run_on": "RunPod", "nodes": {
    "smp": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {}},
    "dec": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"samples": {"from": "smp.latent"}}, "provider": "Fugue helper"},
    "res": {"type": "fugue/restore-image", "version": "1.0.0", "inputs": {"image": {"from": "dec.image"}}}}},
  "layout": {"nodes": {"smp": {"pos": [130, 120]}, "dec": {"pos": [460, 120]}, "res": {"pos": [790, 120]}},
             "view": {"center": [560, 300], "zoom": 1.0}}
})";

// The same, with no workflow default and no pins: a plain local graph.
const QByteArray plainLocal = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "smp": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {}},
    "dec": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"samples": {"from": "smp.latent"}}},
    "res": {"type": "fugue/restore-image", "version": "1.0.0", "inputs": {}},
    "txt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}}}},
  "layout": {"nodes": {"smp": {"pos": [130, 120]}, "dec": {"pos": [460, 120]}, "res": {"pos": [790, 120]}, "txt": {"pos": [130, 420]}},
             "view": {"center": [560, 300], "zoom": 1.0}}
})";

// A plain local Flux-like graph for the always-there mark's pictures: Text, Text Encode, Sampler, VAE Decode, Save.
const QByteArray plainFlux = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "txt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a lighthouse at dusk"}},
    "enc": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"text": {"from": "txt.text"}}},
    "smp": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {}},
    "dec": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"samples": {"from": "smp.latent"}}},
    "sav": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {}}}},
  "layout": {"nodes": {"txt": {"pos": [20, 60]}, "enc": {"pos": [300, 60]}, "smp": {"pos": [580, 60]}, "dec": {"pos": [20, 330]}, "sav": {"pos": [300, 330]}},
             "view": {"center": [500, 260], "zoom": 1.0}}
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

    explicit Rig(const QString &theme = {}, const QByteArray &document = graph) : app(load(document), {}, Look{theme, 12}) {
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
    QList<QQuickItem *> itemsNamed(const QString &name) const {
        QList<QQuickItem *> found, todo{app.window->contentItem()};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == name)
                found << at;
            todo << at->childItems();
        }
        return found;
    }
    // Every header mark in the window (they sit in the nodes' own loaders, which are visual children, not QObject children).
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
    // The run bar summary's one menu, its rows, and where a row is.
    QObject *summaryMenu() const { return find("runOnSummaryMenu"); }
    bool summaryOpen() const { return summaryMenu() && summaryMenu()->property("opened").toBool(); }
    QVariantList summaryEntries() const { return summaryMenu()->property("entries").toList(); }
    QStringList summaryTexts() const {
        QStringList texts;
        for (const QVariant &entry : summaryEntries())
            texts << (entry.toMap().value("separator").toBool() ? QStringLiteral("---") : entry.toMap().value("text").toString());
        return texts;
    }
    int summaryRow(const QString &text) const { return summaryTexts().indexOf(text); }
    void openSummary() const {
        QQuickItem *summary = nullptr;
        QTRY_VERIFY((summary = itemNamed("runToolbarRunOn")));
        QMetaObject::invokeMethod(summary, "show");
        QTRY_VERIFY(summaryOpen());
    }
};

} // namespace

class TestRunOnWindow : public QObject {
    Q_OBJECT

private slots:
    // One press on the chip shows the places (no second dropdown inside it), and one more picks: the menu closes and the default is set in one
    // undo step (docs/ui-ergonomics.md 2026-12-07 "Run on is one menu").
    void theRunBarSummaryOpensThePlacesAndAPickSetsTheWorkflowDefaultInOneUndoStep() {
        Rig r;
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        QQuickItem *summary = nullptr;
        QTRY_VERIFY((summary = r.itemNamed("runToolbarRunOn")));
        QCOMPARE(summary->property("summaryText").toString(), QStringLiteral("Automatic · 4 differ")); // this graph pins every node
        QQuickItem *chip = r.itemNamed("runOnSummaryChip");
        QVERIFY(chip);
        QMetaObject::invokeMethod(chip, "tapped");
        QTRY_VERIFY(r.summaryOpen());
        QVERIFY(!r.itemNamed("runOnChoice") || !r.itemNamed("runOnChoice")->isVisible()); // no dropdown inside the menu
        QStringList values;
        for (const QVariant &entry : r.summaryEntries().mid(0, 6))
            values << entry.toMap().value("value").toString();
        QCOMPARE(values, (QStringList{"auto", "local", "gx10", "RunPod", "", "start:RunPod"}));
        QMetaObject::invokeMethod(r.summaryMenu(), "choose", Q_ARG(QVariant, 2));
        QTRY_VERIFY(!r.summaryOpen());
        QTRY_COMPARE(r.app.model.document().graph.runOn, QStringLiteral("gx10"));
        // The text node and the pinned ones count: the chip says how many nodes are not on the default.
        QTRY_VERIFY(summary->property("summaryText").toString().startsWith("gx10 · "));
        r.app.model.undo();
        QTRY_COMPARE(summary->property("summaryText").toString(), QStringLiteral("Automatic · 4 differ"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The common case is the places alone: no section, no hairline after them, until there is something to say.
    void aSectionShowsOnlyWhenItApplies() {
        Rig r("", plainLocal);
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        r.openSummary();
        QCOMPARE(r.summaryEntries().size(), r.runOn->workflowEntries().size()); // the places, and nothing after them
        QQuickItem *summary = r.itemNamed("runToolbarRunOn");
        summary->setProperty("canSetDefault", true);
        summary->setProperty("missingDefault", QStringLiteral("gone"));
        summary->setProperty("differing", QVariantList{QVariantMap{{"node", "dec"}, {"title", "VAE Decode"}, {"text", "RunPod"}, {"kind", "cloud"}}});
        summary->setProperty("services", QVariantList{QVariantMap{{"name", "fal.ai"}, {"text", "about $0.04"}}});
        summary->setProperty("billed", true);
        const QStringList places = r.summaryTexts().mid(0, r.runOn->workflowEntries().size());
        QTRY_COMPARE(r.summaryTexts().mid(places.size()),
                     (QStringList{"---", "Always use on this computer", "Your default place, \u201cgone\u201d, is not set up here: Automatic is used.",
                                  "---", "Not on the default", "VAE Decode",
                                  "---", "What each paid service would charge", "fal.ai", "RunPod bills while its pod is up."}));
        const QVariantMap cost = r.summaryEntries().at(r.summaryRow("fal.ai")).toMap();
        QCOMPARE(cost.value("detail").toString(), QStringLiteral("about $0.04"));
        QCOMPARE(cost.value("enabled").toBool(), false); // a line to read, not a row to pick
        if (const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR"); !out.isEmpty()) { // the menu with every section, for the record
            QDir().mkpath(out);
            QTest::mouseMove(r.app.window, QPoint(r.app.window->width() - 20, r.app.window->height() - 20));
            QTest::qWait(300);
            QVERIFY(test_support::grab(r.app.window).save(out + "/run-on-menu-every-section.png"));
        }
    }

    // Keys: the chip opens the menu with Space, Down walks the places first, then the action rows; Escape closes and the chip has the keys again.
    void theKeysWalkThePlacesThenTheActionsAndEscapeGoesBackToTheChip() {
        Rig r("", plainLocal);
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        r.runOn->setWorkflow("gx10");
        r.itemNamed("runToolbarRunOn")->setProperty("canSetDefault", true); // "Always use on this computer" applies
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = r.itemNamed("runOnSummaryChip")));
        chip->forceActiveFocus();
        QTest::keyClick(r.app.window, Qt::Key_Space);
        QTRY_VERIFY(r.summaryOpen());
        QQuickItem *list = nullptr;
        QTRY_VERIFY((list = r.summaryMenu()->findChild<QQuickItem *>("widgetMenuList")) && list->hasActiveFocus());
        const QVariantList entries = r.summaryEntries();
        QStringList walked;
        int last = -1;
        for (int i = 0; i < entries.size() && list->property("currentIndex").toInt() != last; ++i) {
            last = list->property("currentIndex").toInt();
            walked << entries.at(last).toMap().value("text").toString();
            QTest::keyClick(r.app.window, Qt::Key_Down);
        }
        QVERIFY2(walked.first().startsWith("gx10"), qPrintable(walked.join(" | "))); // the chosen place first
        QCOMPARE(walked.last(), QStringLiteral("Always use on this computer")); // the action after every place
        QTest::keyClick(r.app.window, Qt::Key_Escape);
        QTRY_VERIFY(!r.summaryOpen());
        QTRY_VERIFY(chip->hasActiveFocus());
        QCOMPARE(r.app.model.document().graph.runOn, QStringLiteral("gx10")); // Escape picks nothing
    }

    void theMenuListsTheNodesThatDifferAndARowFramesThatNode() {
        Rig r("", defaultOnPod);
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        QQuickItem *summary = nullptr;
        QTRY_VERIFY((summary = r.itemNamed("runToolbarRunOn")));
        QCOMPARE(summary->property("summaryText").toString(), QStringLiteral("RunPod · 1 differs"));
        QCOMPARE(summary->property("kind").toString(), QStringLiteral("cloud"));
        r.openSummary();
        QList<int> rows;
        const QVariantList entries = r.summaryEntries();
        for (int i = 0; i < entries.size(); ++i)
            if (entries.at(i).toMap().value("value").toMap().contains("node"))
                rows << i;
        QCOMPARE(rows.size(), 1);
        QCOMPARE(entries.at(rows.first()).toMap().value("value").toMap().value("node").toString(), QStringLiteral("dec"));
        QVERIFY(r.summaryTexts().contains("RunPod bills while its pod is up."));
        QMetaObject::invokeMethod(r.summaryMenu(), "choose", Q_ARG(QVariant, rows.first()));
        QCOMPARE(r.app.model.selectedIds(), QStringList{"dec"});
        QTRY_VERIFY(!r.summaryOpen());
    }

    // A "Not on the default" row reads the node, then where it runs at the end edge: right to left the row mirrors.
    void aDifferingRowSaysWhereItRunsAtTheEndEdge_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void aDifferingRowSaysWhereItRunsAtTheEndEdge() {
        QFETCH(bool, mirrored);
        Rig r("", defaultOnPod);
        QVERIFY(r.app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft); // after open: the window's translator sets it from the language
        QTRY_VERIFY(!r.runOn->asking());
        r.openSummary();
        const QVariantMap row = r.runOn->differing().first().toMap(); // title: the node's, text: where it runs
        QQuickItem *title = nullptr, *where = nullptr;
        QTRY_VERIFY([&] {
            for (QQuickItem *text : r.itemsNamed("widgetMenuText")) {
                if (text->property("text").toString() != row.value("title").toString())
                    continue;
                title = text;
                for (QQuickItem *sibling : text->parentItem()->childItems())
                    if (sibling->objectName() == "widgetMenuDetail")
                        where = sibling;
            }
            return title && where;
        }());
        QCOMPARE(where->property("text").toString(), row.value("text").toString());
        const auto centre = [](QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, 0)).x(); };
        QTRY_VERIFY(mirrored ? centre(title) > centre(where) : centre(title) < centre(where)); // the menu lays out as it opens
    }

    void theMarkShowsOnEveryNodeAProviderServesAndPillsOnlyTheOnesThatDiffer() {
        Rig r("", plainLocal);
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        QTest::qWait(50);
        // Every node a provider serves has the quiet monitor mark, local too; a kernel node (Text) has none.
        QTRY_COMPARE(r.badges().size(), 3);
        for (QQuickItem *mark : r.badges()) {
            QCOMPARE(mark->property("glyph").toString(), QStringLiteral("monitor"));
            QVERIFY(!mark->property("differs").toBool());
        }
        QVERIFY(!r.badgeOf("txt"));
        r.runOn->setWorkflow("RunPod"); // every node follows the pod: a quiet cloud glyph, no pill
        QTRY_COMPARE(r.badges().size(), 3);
        for (QQuickItem *mark : r.badges()) {
            QCOMPARE(mark->property("glyph").toString(), QStringLiteral("cloud"));
            QVERIFY(!mark->property("differs").toBool());
        }
        r.runOn->pinNodes({"dec"}, "Fugue helper"); // this computer: a pill with the monitor
        QTRY_VERIFY(r.badgeOf("dec") && r.badgeOf("dec")->property("differs").toBool());
        QCOMPARE(r.badgeOf("dec")->property("glyph").toString(), QStringLiteral("monitor"));
        QVERIFY(!r.badgeOf("smp")->property("differs").toBool());
        // Never the `pin` glyph, and it is a named button the keyboard reaches.
        QCOMPARE(r.badgeOf("dec")->property("activeFocusOnTab").toBool(), true);
        QAccessibleInterface *access = QAccessible::queryAccessibleInterface(r.badgeOf("dec"));
        QVERIFY(access);
        QCOMPARE(access->role(), QAccessible::Button);
        QCOMPARE(access->text(QAccessible::Name), QStringLiteral("Runs on Fugue helper, pinned"));
        QCOMPARE(QAccessible::queryAccessibleInterface(r.badgeOf("smp"))->text(QAccessible::Name), QStringLiteral("Runs on RunPod, the workflow default"));
        r.runOn->pinNodes({"dec"}, "auto");
        QTRY_VERIFY(!r.badgeOf("dec") || !r.badgeOf("dec")->property("differs").toBool());
    }

    void theMarkOpensTheMenuOnAClickAndOnEnterOrSpace() {
        Rig r("", defaultOnPod);
        QVERIFY(r.app.open());
        QTRY_VERIFY(r.badgeOf("dec"));
        QQuickItem *mark = r.badgeOf("dec");
        QObject *menu = nullptr;
        // A press at the middle of a 24 px hit area, which is larger than the mark itself.
        const QPointF centre = mark->mapToScene(QPointF(mark->width() / 2, mark->height() / 2));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, (centre + QPointF(0, 8)).toPoint());
        QTRY_VERIFY((menu = r.find("runOnNodeMenu")) && menu->property("opened").toBool());
        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("opened").toBool());
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Space}) {
            mark->forceActiveFocus(Qt::TabFocusReason);
            QTest::keyClick(r.app.window, key);
            QTRY_VERIFY(menu->property("opened").toBool());
            QMetaObject::invokeMethod(menu, "close");
            QTRY_VERIFY(!menu->property("opened").toBool());
        }
    }

    void theMarksMenuListsTheTargetsThatCanRunTheNodeAndPinsTheChoice() {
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
        QCOMPARE(restoreBadge->property("glyph").toString(), QStringLiteral("monitor")); // never the `pin` glyph
        QVERIFY(restoreBadge->property("differs").toBool());
        QMetaObject::invokeMethod(restoreBadge, "tapped");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = r.find("runOnNodeMenu")) && menu->property("opened").toBool());
        QStringList values;
        for (const QVariant &entry : menu->property("entries").toList())
            values << entry.toMap().value("value").toString();
        // Pinned to the helper: the menu ends with "Make Fugue helper the workflow default" after a hairline.
        QCOMPARE(values, (QStringList{"auto", "Fugue helper", "gx10", "RunPod", "", "start:RunPod", "", "default:Fugue helper"}));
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
        QCOMPARE(values, (QStringList{"auto", "Spark", "", "default:Spark"})); // a text node: the model server, not the helper hosts
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, 0)); // follow the workflow
        QTRY_VERIFY(r.pinOf("enh").isEmpty());
        r.app.model.select({"pic"}, "replace"); // Load Image: no provider serves it
        QVERIFY(!r.app.commands.isEnabled("node.run-on"));
    }

    // "Always use on this computer" (#941): the menu makes the workflow's choice this computer's setting; a workflow left on Automatic then
    // runs there, says so, and is not written. A setting that names nothing is Automatic, and said.
    void alwaysUseSetsThisComputersDefaultWhichAWorkflowOnAutomaticFollows() {
        const QByteArray config = qgetenv("XDG_CONFIG_HOME");
        const auto restore = qScopeGuard([config] { qputenv("XDG_CONFIG_HOME", config); });
        Rig r("", plainLocal);
        qputenv("XDG_CONFIG_HOME", (r.app.dir.path() + "/config").toUtf8()); // the model reads the settings.json the window writes
        QObject::connect(&r.app.settings, &SettingsModel::changed, r.runOn.get(), &RunOnModel::syncDefault);
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.runOn->asking());
        QQuickItem *summary = nullptr;
        QTRY_VERIFY((summary = r.itemNamed("runToolbarRunOn")));
        r.openSummary();
        QVERIFY(!r.runOn->canSetDefault()); // on Automatic there is nothing to set
        QCOMPARE(r.summaryRow("Always use on this computer"), -1);
        r.runOn->setWorkflow("gx10");
        QTRY_VERIFY(r.summaryRow("Always use on this computer") >= 0);
        QMetaObject::invokeMethod(r.summaryMenu(), "choose", Q_ARG(QVariant, r.summaryRow("Always use on this computer")));
        QTRY_VERIFY(!r.summaryOpen());
        QTRY_COMPARE(r.runOn->computerDefault(), QStringLiteral("gx10"));
        QVERIFY(!r.runOn->canSetDefault());
        // The workflow went back to Automatic with it, as one step Undo takes back (the setting stays).
        QCOMPARE(r.app.model.document().graph.runOn, QString());
        r.app.model.undo();
        QCOMPARE(r.app.model.document().graph.runOn, QStringLiteral("gx10"));
        QCOMPARE(r.runOn->computerDefault(), QStringLiteral("gx10"));
        QTRY_VERIFY(r.summaryTexts().contains("This is this computer's default."));

        r.runOn->setWorkflow("auto");
        QVERIFY(r.runOn->following());
        QTRY_COMPARE(summary->property("summaryText").toString(), QStringLiteral("gx10 (your default)"));
        QCOMPARE(summary->property("kind").toString(), QStringLiteral("host"));
        QCOMPARE(r.runOn->workflowEntries().first().toMap().value("text").toString(), QStringLiteral("gx10 (your default)"));
        QCOMPARE(r.runOn->badgeFor({"latent.sample"}, {}, 0).value("target").toString(), QStringLiteral("gx10"));
        QVERIFY(!r.app.model.document().toJson().value("graph").toObject().contains("run_on"));

        QCOMPARE(r.app.settings.set("run_on", "gone"), QString());
        QCOMPARE(r.runOn->missingDefault(), QStringLiteral("gone"));
        QCOMPARE(r.runOn->workflowText(), QStringLiteral("Automatic"));
        QTRY_VERIFY(r.summaryRow("Your default place, \u201cgone\u201d, is not set up here: Automatic is used.") >= 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<dir>: the menu with "Always use on this computer", and the run bar and menu of a workflow that follows the default.
    void defaultPictures_data() { pictures_data(); }
    void defaultPictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(QString, name);
        if (!QFile::exists("/usr/share/omarchy/themes/" + theme))
            QSKIP("Omarchy's themes are not installed here");
        QDir().mkpath(out);
        const QByteArray config = qgetenv("XDG_CONFIG_HOME");
        const auto restore = qScopeGuard([config] { qputenv("XDG_CONFIG_HOME", config); });
        Rig r(theme, plainLocal);
        qputenv("XDG_CONFIG_HOME", (r.app.dir.path() + "/config").toUtf8());
        QObject::connect(&r.app.settings, &SettingsModel::changed, r.runOn.get(), &RunOnModel::syncDefault);
        QVERIFY(r.app.open());
        r.app.window->resize(1100, 520);
        QTRY_VERIFY(!r.runOn->asking());
        QTest::mouseMove(r.app.window, QPoint(1000, 500));
        const auto shot = [&](const QString &what) { QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/default-%2-%3.png").arg(out, what, name))); };
        const auto popover = [&](bool open) {
            QMetaObject::invokeMethod(r.itemNamed("runToolbarRunOn"), open ? "show" : "aboutToOpen");
            if (!open)
                QMetaObject::invokeMethod(r.summaryMenu(), "close");
            QTest::qWait(300);
        };
        r.runOn->setWorkflow("gx10");
        popover(true);
        shot("a-popover-always");
        popover(false);
        r.runOn->setWorkflow("gx10");
        QCOMPARE(r.app.settings.set("run_on", "gx10"), QString());
        popover(true);
        shot("b-popover-is-default");
        popover(false);
        r.runOn->setWorkflow("auto");
        QTest::qWait(300);
        shot("c-run-bar-following");
        popover(true);
        shot("d-popover-following");
        popover(false);
        QCOMPARE(r.app.settings.set("run_on", "gone"), QString());
        popover(true);
        shot("e-popover-missing");
    }

    // FUGUE_SHOT_DIR=<dir>: (a) the run bar and three nodes of a workflow that defaults to RunPod with one node on this computer, (b) the menu
    // open, (c) the mark's menu open, and Get ready with "Get it on RunPod".
    void pictures_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("name");
        QTest::newRow("dark") << QStringLiteral("tokyo-night") << "dark";
        QTest::newRow("light") << QStringLiteral("catppuccin-latte") << "light";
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
        Rig r(theme, defaultOnPod);
        QVERIFY(r.app.open());
        r.app.window->resize(1100, 520);
        QTRY_VERIFY(!r.runOn->asking());
        QTest::mouseMove(r.app.window, QPoint(1000, 500)); // off the controls, so no tooltip is in the picture
        QTest::qWait(300);
        const auto shot = [&](const QString &what) { QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/run-on-%2-%3.png").arg(out, what, name))); };
        shot("a-header-marks");
        QQuickItem *summary = r.itemNamed("runToolbarRunOn");
        QVERIFY(summary);
        QMetaObject::invokeMethod(summary, "show");
        QTRY_VERIFY(r.summaryOpen());
        QTest::qWait(250);
        shot("b-popover");
        QMetaObject::invokeMethod(r.summaryMenu(), "close");
        QTest::qWait(100);
        QQuickItem *mark = r.badgeOf("dec");
        QVERIFY(mark);
        QMetaObject::invokeMethod(mark, "tapped");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = r.find("runOnNodeMenu")) && menu->property("opened").toBool());
        QTest::mouseMove(r.app.window, QPoint(1000, 500));
        QTest::qWait(400);
        shot("c-mark-menu");
        QMetaObject::invokeMethod(menu, "close");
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

    // FUGUE_SHOT_DIR=<dir>: a plain local graph, every node a provider serves with its quiet monitor mark (2026-11-28 "Run on mark always").
    void alwaysMarkPictures_data() { pictures_data(); }
    void alwaysMarkPictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(QString, name);
        if (!QFile::exists("/usr/share/omarchy/themes/" + theme))
            QSKIP("Omarchy's themes are not installed here");
        QDir().mkpath(out);
        Rig r(theme, plainFlux);
        QVERIFY(r.app.open());
        r.app.window->resize(1100, 620);
        r.app.workflows.dismissPendingTrust();
        r.app.workflows.dismissNotice();
        QTRY_VERIFY(!r.runOn->asking());
        QTest::mouseMove(r.app.window, QPoint(1050, 600));
        QTest::qWait(400);
        QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/run-on-always-%2.png").arg(out, name)));
    }
};

QTEST_MAIN(TestRunOnWindow)
#include "test_run_on_window.moc"
