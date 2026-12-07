// What a run will cost, in the real window (#403 part 3, spec 8.12, 12.4): the run toolbar's figure beside the time, the Run on list's line for
// each paid service, and Get ready's row, each from the check the window makes after every edit, with no run. And the pictures of each
// (FUGUE_SHOT_DIR, dark and light, right to left too).
//
// The estimate's own sums are test_cost_estimate's; this proves the window shows them, with their qualifiers, and that they follow an edit.
// The services are fake providers that state a price in their describe (a module that charges), in the window's own run thread; nothing is
// contacted, and no job is ever sent (a check only asks describe).
//   FUGUE_SHOT_DIR=/tmp/shots build/test_run_cost_window

#include <QBuffer>
#include <QDir>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QQuickItem>
#include <QtTest>

#include "apps/app_shelf.h"
#include "apps/app_view.h"
#include "apps/app_window.h"
#include "canvas_app.h"
#include "engine/fake_provider.h"
#include "engine/price.h"
#include "engine/spend_ledger.h"
#include "nodes/builtin.h"
#include "run/canvas_runs.h"
#include "run/run_bar.h"
#include "run/run_on_model.h"
#include "run/run_queue.h"
#include "run/run_service.h"
#include "../test_shard.h"
#include "../window_grab.h"

using namespace canvas_test;
using namespace fugue;

namespace {

Price priceOf(const QByteArray &json) {
    const Result<Price> price = parsePrice(QJsonDocument::fromJson(json).object(), QStringLiteral("test"));
    if (!price.ok())
        qFatal("price does not parse: %s", qPrintable(price.error().message));
    return price.value();
}

OfferedModel model(const QString &name, const std::optional<Price> &price = std::nullopt) {
    OfferedModel offered;
    offered.handle = QJsonObject{{"resource", "fugue/image-model"}, {"name", name}};
    offered.status = ModelStatus::Ready;
    offered.price = price;
    return offered;
}

Description describing(const QList<OfferedModel> &models) {
    Description description;
    description.engine = QStringLiteral("fake");
    CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    offer.models = models;
    description.capabilities.append(offer);
    return description;
}

// This computer's own model, free; two modules that charge, each with the models the tests ask for: `flat` (a price per picture), `estimated`
// (the same, not confirmed on the vendor's page: "about"), `megapixel` (by the megapixel, so the size matters), `unpriced` (no price: never free).
Description freeServices() { return describing({model("local")}); }
Description paidServices() {
    return describing({model("flat", priceOf(R"({"terms": [{"per": "image", "amount_usd": 0.04}]})")),
                       model("estimated", priceOf(R"({"terms": [{"per": "image", "amount_usd": 0.05}], "approximate": true})")),
                       model("megapixel", priceOf(R"({"terms": [{"per": "output_mp", "amount_usd": 0.01, "round": "none"}]})")),
                       model("unpriced")});
}
Description otherServices() { return describing({model("second", priceOf(R"({"terms": [{"per": "image", "amount_usd": 0.1}]})"))}); }

constexpr const char *kFree = "This machine";
constexpr const char *kPaid = "Paid module";
constexpr const char *kOther = "Other module";

// The monthly budget of the paid module, in dollars, for the Rig being made; none below zero (#403 part 4).
double g_budget = -1;
// Where the paid module is, when the Rig makes it a service off this machine (a run then asks the person's consent before it sends data there).
QString g_address;

QList<ProviderInstance> instances() {
    QList<ProviderInstance> list;
    for (const char *name : {kFree, kPaid, kOther}) {
        ProviderInstance instance;
        instance.name = QString::fromLatin1(name);
        instance.type = QStringLiteral("fake"); // a module that runs here: it is paid when its describe states a price
        if (g_budget >= 0 && instance.name == QLatin1String(kPaid))
            instance.settings.insert("monthly_budget_usd", g_budget);
        if (!g_address.isEmpty() && instance.name == QLatin1String(kPaid))
            instance.address = g_address;
        list.append(instance);
    }
    return list;
}

Description descriptionOf(const QString &name) {
    return name == kPaid ? paidServices() : name == kOther ? otherServices() : freeServices();
}

// A Generate Image on `model` (each `extra` is another input, as JSON text) and a Preview of its picture; ids `g<n>` and `p<n>`.
QByteArray generated(int n, const QString &model, const QString &extra = {}) {
    return QStringLiteral(R"("g%1": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat", "model": {"resource": "fugue/image-model", "name": "%2"}%3}},
    "p%1": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g%1.image"}}})")
        .arg(n).arg(model, extra.isEmpty() ? QString() : QStringLiteral(", ") + extra).toUtf8();
}

QByteArray graphOf(const QList<QByteArray> &nodes, int count = -1) {
    QByteArray body;
    QByteArray layout;
    for (int i = 0; i < nodes.size(); ++i) {
        body += (i ? ",\n    " : "") + nodes.at(i);
        layout += (i ? ", " : "") + QStringLiteral(R"("g%1": {"pos": [%2, 0]}, "p%1": {"pos": [%3, 0]})").arg(count < 0 ? i : count).arg(300 * i * 2).arg(300 * i * 2 + 300).toUtf8();
    }
    return "{\"fugue\": 1, \"graph\": {\"nodes\": {\n    " + body + "}}, \"layout\": {\"nodes\": {" + layout + "}}}";
}

// What routes it (never run here: a check only asks describe): an image.generate on the model it names.
class PaidManyKernel : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &inputs) const override {
        Requirement requirement;
        requirement.capability = QStringLiteral("image.generate");
        requirement.model = inputs.value("model").json().toObject();
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &, const Selection &) override { return makeError(QStringLiteral("test"), QStringLiteral("never run")); }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &) override { return makeError(QStringLiteral("test"), QStringLiteral("never run")); }
};

// A node that makes `count` pictures (a counted input, as the Sampler's Count), on a paid model: the figure follows the number.
void addManyType(Registry &registry) {
    const Errors errors = registry.addManifest(QJsonDocument::fromJson(R"({"manifest": 1, "id": "fugue/paid-many", "version": "1.0.0", "name": "Paid many",
        "runtime": {"kind": "builtin"}, "capabilities": ["image.generate"],
        "inputs": [{"name": "prompt", "type": "text"}, {"name": "model", "type": "fugue/image-model", "optional": true},
                   {"name": "seed", "type": "number", "default": 0, "integer": true, "min": 0, "widget": "seed"},
                   {"name": "count", "type": "number", "default": 1, "integer": true, "min": 1, "max": 16, "count_of": "seed"}],
        "outputs": [{"name": "image", "type": "image", "list": true}]})").object());
    if (!errors.isEmpty())
        qFatal("the test's node type does not load: %s", qPrintable(errors.first().message));
}

QByteArray png() {
    QImage image(48, 36, QImage::Format_RGB32);
    image.fill(Qt::darkCyan);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

// The counted node as an app: a form with one number, "How many", that the run binds into its own copy of the document.
QByteArray appOf(int count) {
    return QStringLiteral(R"({"fugue": 1,
  "app": {"format": 1, "title": "Paid", "defaultView": "app",
          "inputs": [{"name": "count", "targets": ["g0.count"], "label": "How many", "min": 1, "max": 16}],
          "outputs": [{"node": "p0"}]},
  "graph": {"nodes": {
    "g0": {"type": "fugue/paid-many", "version": "1.0.0", "inputs": {"prompt": "a cat", "model": {"resource": "fugue/image-model", "name": "flat"}, "count": %1}},
    "p0": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g0.image"}}}}}})").arg(count).toUtf8();
}

// A made-up Get ready plan (test_run_on_window's way): a window cannot be handed a real plan without files to fetch.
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

QVariantMap plan() {
    QVariantMap row{{"name", "flux1-dev-Q8_0.gguf"}, {"size", "12.7 GB"}, {"host", "huggingface.co"}, {"license", "Apache-2.0"}, {"licenseUrl", ""},
                    {"folder", "~/.local/share/fugue/models/diffusion_models"}, {"typeFrom", ""}, {"state", ""}, {"detail", ""}, {"fraction", 0.0},
                    {"hash", "flux"}, {"use", QVariantMap()}, {"choice", ""}, {"sizeKnown", true}, {"error", ""}};
    return {{"headline", "Fugue will download 1 model, 12.7 GB."}, {"packs", QVariantList{}}, {"models", QVariantList{row}},
            {"destination", "/models"}, {"destinationTitle", "Fugue's models folder"}, {"destinations", QVariantList{}}, {"hasModels", true}, {"optionalModels", QVariantList{}},
            {"hasDownloads", true}, {"busy", false}, {"primary", "Install"}, {"usesCount", 0}, {"freeText", "300 GB free"}, {"sizeText", "0 B"},
            {"lowSpace", false}, {"problems", QStringList{}}, {"question", QVariantMap{}}, {"message", ""}, {"ok", false}, {"retry", QStringList{}}, {"empty", false}};
}

// The window with its runs, over fake providers that live on the run thread, and the model of Run on over its own fakes of the same targets.
struct Rig {
    App app;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;
    std::unique_ptr<RunBar> bar;
    std::unique_ptr<RunQueue> queue;
    std::unique_ptr<RunOnModel> runOn;
    std::shared_ptr<FakeProvider> made[3];
    QSignalSpy *checks = nullptr;
    // The App view over the same window (test_app_window's way): what a run of its form binds into a copy of the workflow.
    QList<RunRequest> started;
    std::unique_ptr<AppShelf> shelf;
    std::unique_ptr<AppView> appView;

    explicit Rig(const QByteArray &document, const QString &theme = {}, double budget = -1, const QString &address = {}) : app(load(document), {}, Look{theme, 12}) {
        g_budget = budget;
        g_address = address;
        addManyType(app.registry);
        RunSetup setup;
        setup.addNodeTypes = [](Registry &registry) {
            nodes::addBuiltinNodeTypes(registry);
            addManyType(registry);
        };
        setup.addKernels = [](Kernels &kernels) {
            nodes::addBuiltinKernels(kernels);
            kernels.add("fugue/paid-many", std::make_shared<PaidManyKernel>());
        };
        auto *self = this;
        setup.registerProviders = [self](Registry &registry) {
            QList<ProviderEntry> entries;
            const QList<ProviderInstance> all = instances();
            for (int i = 0; i < all.size(); ++i) {
                if (!self->made[i])
                    self->made[i] = std::make_shared<FakeProvider>(descriptionOf(all.at(i).name));
                entries.append(ProviderEntry{all.at(i), self->made[i]});
            }
            return registry.setProviders(entries);
        };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.consentPath = root + "/remote-consent.json";
        setup.spendPath = root + "/spend.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        bar = std::make_unique<RunBar>(runs.get(), root + "/run-bar.json", &app.chrome);
        queue = std::make_unique<RunQueue>(RunQueuePaths{root + "/runs", root + "/queue", root + "/engine.lock"}, service.get());
        runOn = std::make_unique<RunOnModel>(&app.model, [] { return instances(); }, [](const ProviderInstance &instance) {
            return Result<std::shared_ptr<Provider>>(std::make_shared<FakeProvider>(descriptionOf(instance.name)));
        });
        runOn->refresh(true);
        QVERIFY(QTest::qWaitFor([this] { return !runOn->asking(); }, 5000));
        app.runs = runs.get();
        app.runBar = bar.get();
        app.runQueue = queue.get();
        app.runOn = runOn.get();
        checks = new QSignalSpy(service.get(), &RunService::checked);
    }
    void addAppView() {
        shelf = std::make_unique<AppShelf>([this] { return app.workflows.templates(); }, [this](const QString &id) { return app.workflows.openTemplateById(id); });
        appView = std::make_unique<AppView>([this](const RunRequest &request) { started << request; return QStringLiteral("r%1").arg(started.size()); },
                                            [](const QString &) {}, &app.registry);
        app.appShelf = shelf.get();
        bindAppView(app.windowView, *appView, app.workflows, app.model, *service, app.commands, *runs);
        bindLeftBar(app.windowView, &app.sidePanels, *shelf, *appView, app.workflows, nullptr, app.commands);
        app.appView = appView.get();
    }
    ~Rig() {
        g_budget = -1;
        g_address.clear();
        delete checks;
        qDeleteAll(app.engine.rootObjects());
        app.appView = nullptr;
        appView.reset();
        shelf.reset();
        queue.reset();
        bar.reset();
        runs.reset();
        service.reset();
    }
    // The paid module's month, as the ledger of this window holds it (#403 part 4); `spend(0.03)` puts three cents in it first.
    SpendLedger ledger() const { return SpendLedger(app.dir.path() + "/spend.json"); }
    void spendBefore(double usd) {
        SpendLedger l = ledger();
        const NanoUsd nano = NanoUsd(std::llround(usd * double(kNanoPerUsd)));
        const QString token = l.reserve(kPaid, nano, std::nullopt, false)->token;
        l.settle(token, nano, false);
    }
    // Ends every run of the window: each Cancel ends one (the one going, then those waiting), and the run thread answers meanwhile.
    void cancelAll() {
        for (int i = 0; i < 6 && runs->busy(); ++i) {
            runs->cancel();
            QTest::qWait(30);
        }
        QTRY_VERIFY(!runs->busy());
    }
    // How the cost readout looks of a budget, as the memory readout beside it does: "" (the ordinary look), "warn" (the glyph in the ordinary ink) or
    // "error" (the error ink too).
    QString toolbarTone() const {
        QQuickItem *readout = itemNamed("runCostReadout");
        if (!readout)
            return QStringLiteral("(no readout)");
        return readout->property("warning").toBool() ? QStringLiteral("error") : !readout->property("glyph").toString().isEmpty() ? QStringLiteral("warn") : QString();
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
    // A check has come back to the window (the window applies it before this spy hears of it): what a window with no figure shows is then final.
    void afterACheck() { QTRY_VERIFY2_WITH_TIMEOUT(checks->size() >= 1, "no check came back", 8000); }
    // The figure the toolbar shows: empty when it shows none.
    QString figure() const {
        QQuickItem *readout = itemNamed("runCostReadout");
        return readout && readout->isVisible() ? readout->property("text").toString() : QString();
    }
    // The Run on menu's lines a service: "name: text" (the rows under "What each paid service would charge").
    QStringList serviceLines() const {
        QStringList lines;
        bool under = false;
        QObject *menu = find("runOnSummaryMenu");
        for (const QVariant &row : menu ? menu->property("entries").toList() : QVariantList{}) {
            const QVariantMap entry = row.toMap();
            if (entry.value("separator").toBool() || entry.value("heading").toBool())
                under = entry.value("text").toString() == QStringLiteral("What each paid service would charge");
            else if (under && entry.contains("detail"))
                lines << entry.value("text").toString() + ": " + entry.value("detail").toString();
        }
        return lines;
    }
    // The Get ready sheet over a made-up plan, open in its review phase (the sheet's own model is a fake: a real plan needs files to fetch).
    void openSheet() {
        app.workflows.readiness()->show();
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = app.window->findChild<QObject *>("getReadySheet")));
        fakeSheet.view = plan();
        QVERIFY(sheet->setProperty("sheetModel", QVariant::fromValue(static_cast<QObject *>(&fakeSheet))));
    }
    FakeSheet fakeSheet;
    void openList() {
        QQuickItem *summary = itemNamed("runToolbarRunOn");
        QVERIFY(summary);
        QMetaObject::invokeMethod(summary, "show");
        QTRY_VERIFY(find("runOnSummaryMenu") && find("runOnSummaryMenu")->property("opened").toBool());
    }
    void closeList() {
        if (find("runOnSummaryMenu") && find("runOnSummaryMenu")->property("opened").toBool())
            QMetaObject::invokeMethod(find("runOnSummaryMenu"), "close");
    }
    // An input of a node written as an edit would write it, in one undo step.
    void write(const QString &node, const QString &input, const QJsonValue &value) {
        Document whole = app.model.document();
        whole.graph.nodes[node].inputs.insert(input, InputValue::literal(value));
        app.model.commitWhole(whole, QStringLiteral("Edit"));
    }
    // A run's event of this name has been heard (the spy is of RunService::event).
    static bool eventSeen(const QSignalSpy &events, const QString &run, const char *name) {
        for (const QList<QVariant> &event : events)
            if (event.at(0).toString() == run && event.at(1).toJsonObject().value("event").toString() == QLatin1String(name))
                return true;
        return false;
    }
    // Nothing was ever asked of a service to make a picture: the figure came from the check alone.
    int jobsSent() {
        int sent = 0;
        service->onRunThread([&] {
            for (const auto &provider : made)
                if (provider)
                    sent += int(provider->jobs().size());
        });
        return sent;
    }
};

const char *sheetObject = "getReadySheet";

} // namespace

class TestRunCostWindow : public QObject {
    Q_OBJECT

private slots:
    // Beside the time, the toolbar says what the paid nodes would charge, worded as the History row words a recorded cost: the figure alone when
    // the prices are confirmed, "about" when one is not, "at least" when a node's cost is not known, "price unknown" when none is, and nothing when
    // no paid service runs.
    void theToolbarSaysWhatThePaidServicesWouldCharge_data() {
        QTest::addColumn<QByteArray>("graph");
        QTest::addColumn<QString>("figure");
        QTest::newRow("a confirmed price") << graphOf({generated(0, "flat")}) << QStringLiteral("$0.04");
        QTest::newRow("a price not confirmed") << graphOf({generated(0, "estimated")}) << QStringLiteral("about $0.05");
        QTest::newRow("one node has no price") << graphOf({generated(0, "flat"), generated(1, "unpriced")}) << QStringLiteral("at least $0.04");
        QTest::newRow("no node has a price") << graphOf({generated(0, "unpriced")}) << QStringLiteral("price unknown");
        QTest::newRow("a free model") << graphOf({generated(0, "local")}) << QString();
    }
    void theToolbarSaysWhatThePaidServicesWouldCharge() {
        QFETCH(QByteArray, graph);
        QFETCH(QString, figure);
        Rig r(graph);
        QVERIFY(r.app.open());
        if (figure.isEmpty()) {
            r.afterACheck();
            QVERIFY2(r.figure().isEmpty(), qPrintable(r.figure()));
            QVERIFY(r.runs->runCost().isEmpty());
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(r.figure(), figure, 8000);
            // The tooltip says what the figure rests on, and the readout is a stop of the keyboard's Tab.
            const QString tip = r.itemNamed("runCostReadout")->property("tip").toString();
            QVERIFY2(tip.contains("could be priced") || tip.contains("No price is known"), qPrintable(tip));
            QVERIFY(r.itemNamed("runCostReadout")->property("activeFocusOnTab").toBool());
        }
        QCOMPARE(r.jobsSent(), 0); // no run was made for it
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The figure is the check's, so it follows an edit as the time does, with no run: the size of a picture priced by its megapixels, a
    // number of pictures made by a counted node, and where a node runs (Run on, a pin).
    void theFigureFollowsTheSizeAndNeedsNoRun() {
        Rig r(graphOf({generated(0, "megapixel", R"("width": 1024, "height": 1024)")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.01"), 8000);
        r.write("g0", "width", 2048);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.02"), 8000);
        r.write("g0", "height", 2048);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        r.app.model.undo();
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.02"), 8000);
        QCOMPARE(r.jobsSent(), 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    void theFigureFollowsTheCountOfPictures() {
        Rig r(graphOf({R"("g0": {"type": "fugue/paid-many", "version": "1.0.0", "inputs": {"prompt": "a cat", "model": {"resource": "fugue/image-model", "name": "flat"}, "count": 2}},
    "p0": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g0.image"}}})"}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.08"), 8000);
        r.write("g0", "count", 5);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.20"), 8000);
        QCOMPARE(r.jobsSent(), 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    void theFigureFollowsWhereANodeRuns() {
        // No model written: the node goes where Automatic puts it (the first service, this computer's), which is free.
        Rig r(graphOf({QByteArray(R"("g0": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat"}},
    "p0": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g0.image"}}})")}));
        QVERIFY(r.app.open());
        r.afterACheck();
        QVERIFY2(r.figure().isEmpty(), qPrintable(r.figure()));
        const QVariantMap pinned = r.runOn->pinNodes({"g0"}, QString::fromLatin1(kPaid));
        QVERIFY2(pinned.value("refused").toList().isEmpty(), qPrintable(pinned.value("text").toString()));
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000); // the paid module's first model, the one "any model" takes
        r.runOn->pinNodes({"g0"}, QString::fromLatin1(kFree));
        QTRY_VERIFY2_WITH_TIMEOUT(r.figure().isEmpty(), qPrintable(r.figure()), 8000);
        QCOMPARE(r.jobsSent(), 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The Run on list: each paid service the workflow goes to, with what it alone would charge; the toolbar has the sum. No line when none is paid.
    void theRunOnListSaysWhatEachPaidServiceWouldCharge() {
        Rig r(graphOf({generated(0, "flat"), generated(1, "second"), generated(2, "estimated")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("about $0.19"), 8000); // 0.04 + 0.10 + 0.05
        r.openList();
        QTRY_COMPARE(r.serviceLines(), (QStringList{"Paid module: about $0.09", "Other module: $0.10"}));
        r.closeList();
        // A service's line follows the edit too: the second node moves to a model the first module has, and the other has nothing left to charge.
        r.write("g1", "model", QJsonObject{{"resource", "fugue/image-model"}, {"name", "flat"}});
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("about $0.13"), 8000);
        r.openList();
        QTRY_COMPARE(r.serviceLines(), (QStringList{"Paid module: about $0.13"}));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A paid service's line goes when its node moves to a free model: the list is the one that showed it, so the absence is of a line that was there.
    void aFreeRunHasNoLineInTheRunOnList() {
        Rig r(graphOf({generated(0, "flat")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        r.openList();
        QTRY_COMPARE(r.serviceLines(), (QStringList{"Paid module: $0.04"}));
        r.closeList();
        r.write("g0", "model", QJsonObject{{"resource", "fugue/image-model"}, {"name", "local"}});
        QTRY_VERIFY2_WITH_TIMEOUT(r.figure().isEmpty(), qPrintable(r.figure()), 8000);
        r.openList();
        QTRY_VERIFY(r.serviceLines().isEmpty());
    }

    // Get ready: a row says what the run will cost, before the yes, from the same check; none for a free run. A person on the keyboard opens its
    // reasons with Enter, as for the other rows.
    void getReadyHasARowForTheCost() {
        Rig r(graphOf({generated(0, "estimated")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("about $0.05"), 8000);
        r.app.workflows.readiness()->show();
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = r.app.window->findChild<QObject *>(sheetObject)));
        FakeSheet fake;
        fake.view = plan();
        QVERIFY(sheet->setProperty("sheetModel", QVariant::fromValue(static_cast<QObject *>(&fake))));
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = r.itemNamed("getReadyCost")) && row->isVisible());
        QCOMPARE(row->property("trailing").toString(), QStringLiteral("about $0.05"));
        QCOMPARE(row->property("title").toString(), QStringLiteral("Cost of the run"));
        QVERIFY(row->property("more").toString().contains("paid node could be priced"));
        QVERIFY(row->property("activeFocusOnTab").toBool());
        // Enter on the row opens its reasons.
        QVERIFY(!row->property("open").toBool());
        row->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_VERIFY(row->property("open").toBool());
        // It follows an edit made under the sheet: the price becomes unknown.
        r.write("g0", "model", QJsonObject{{"resource", "fugue/image-model"}, {"name", "unpriced"}});
        QTRY_COMPARE_WITH_TIMEOUT(row->property("trailing").toString(), QStringLiteral("price unknown"), 8000);
    }

    // The row goes with the cost: with the sheet open on a paid run it is there, and an edit to a free model takes it away (and with it the group, when
    // Run on is not offered: the group waited on the row, which hides with it).
    void getReadyHasNoRowForAFreeRun() {
        Rig r(graphOf({generated(0, "flat")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        r.openSheet();
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = r.itemNamed("getReadyCost")) && row->isVisible());
        r.write("g0", "model", QJsonObject{{"resource", "fugue/image-model"}, {"name", "local"}});
        QTRY_VERIFY2_WITH_TIMEOUT(!row->isVisible(), "the row stays after the run became free", 8000);
        QVERIFY(r.figure().isEmpty());
    }

    // Without Run on (no model of it) the cost row alone is the group: it shows, though the group's visibility waits on the row's own.
    void getReadyShowsTheCostRowWhenRunOnIsNotOffered() {
        Rig r(graphOf({generated(0, "flat")}));
        r.app.runOn = nullptr;
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        r.openSheet();
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = r.itemNamed("getReadyCost")) && row->isVisible());
        QCOMPARE(row->property("trailing").toString(), QStringLiteral("$0.04"));
    }

    // The App view runs a copy of the workflow with its form bound in (a Count of 4 makes four pictures), which the window's check never sees: its
    // figure would be lower than the bill. So Get ready, shown while the App view runs the workflow, says none; the graph's own run says it.
    void getReadyDoesNotSayAFigureTheAppsRunWouldNotKeep() {
        Rig r(appOf(2));
        r.addAppView();
        QVERIFY(r.app.open());
        QTRY_VERIFY(r.appView->shown());
        QTRY_COMPARE_WITH_TIMEOUT(r.runs->runCost().value("text").toString(), QStringLiteral("$0.08"), 8000); // the canvas's check: 2 pictures
        r.appView->openInGraph();
        QTRY_VERIFY(!r.appView->shown());
        r.openSheet();
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = r.itemNamed("getReadyCost")) && row->isVisible()); // the graph's run is the canvas's: its figure is right
        QCOMPARE(row->property("trailing").toString(), QStringLiteral("$0.08"));
        r.appView->showApp();
        QTRY_VERIFY(r.appView->shown());
        QTRY_VERIFY2_WITH_TIMEOUT(!row->isVisible(), "a figure for the graph's own copy is on the app's Get ready", 8000);
        // What the app runs: its form's Count, bound in, so the bill is for 4 pictures while the canvas's figure is for 2.
        r.appView->setValue("count", 4);
        QVERIFY2(!r.appView->run().isEmpty(), "the form did not run");
        QCOMPARE(r.started.size(), 1);
        QCOMPARE(r.started.last().document.graph.nodes.value("g0").inputs.value("count").toJson().toInt(), 4);
        QCOMPARE(r.runs->runCost().value("text").toString(), QStringLiteral("$0.08"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Each tab has the figure of its own check: switching tabs gives the shown one's (it is emitted with the other readouts, since no check need come back).
    void theFigureIsOfTheTabShown() {
        Rig r(graphOf({generated(0, "flat")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        QVERIFY(r.app.workflows.openText(QString::fromUtf8(graphOf({generated(0, "local")}))));
        QTRY_VERIFY2_WITH_TIMEOUT(r.figure().isEmpty(), qPrintable(r.figure()), 8000);
        r.app.workflows.setCurrent(0);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        r.app.workflows.setCurrent(1);
        QTRY_VERIFY2_WITH_TIMEOUT(r.figure().isEmpty(), qPrintable(r.figure()), 8000);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // While a run goes the figure is what it was: an edit meanwhile (the size of the picture) is left to the check after the run, which then gives the figure of
    // the edited workflow, whose result is not the one that ran.
    void theFigureIsHeldWhileARunGoes() {
        Rig r(graphOf({generated(0, "megapixel", R"("width": 1024, "height": 1024)")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.01"), 8000);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_VERIFY(r.runs->busy());
        QTRY_COMPARE(r.jobsSent(), 1);
        r.write("g0", "width", 2048);
        QTest::qWait(700); // longer than the check's own delay
        QCOMPARE(r.figure(), QStringLiteral("$0.01"));
        r.service->onRunThread([&] { r.made[1]->finish(r.made[1]->jobs().at(0), {{"image.png", png()}}); });
        QTRY_VERIFY_WITH_TIMEOUT(!r.runs->busy(), 8000);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.02"), 8000);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Once every paid node is served from the cache nothing is left to pay: no figure (not "$0"), and no line in the Run on list.
    void nothingIsSaidOnceEveryPaidNodeIsCached() {
        Rig r(graphOf({generated(0, "flat")}));
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        QVERIFY(r.app.commands.run("run.start"));
        QTRY_COMPARE(r.jobsSent(), 1);
        r.service->onRunThread([&] { r.made[1]->finish(r.made[1]->jobs().at(0), {{"image.png", png()}}); });
        QTRY_VERIFY_WITH_TIMEOUT(!r.runs->busy(), 8000);
        QTRY_VERIFY2_WITH_TIMEOUT(r.figure().isEmpty(), qPrintable(r.figure()), 8000);
        QVERIFY(r.runs->runCost().isEmpty());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // #403 part 4: beside the figure the toolbar says how much of the month's budget the run uses, from the same check; it warns (the error ink) from
    // 80% on (the glyph, as the memory readout says "tight"; the error ink once past it), says "over budget" when the run would pass it, and "budget can't be kept" when a node has no price. No budget, no words.
    void theToolbarSaysHowMuchOfTheBudgetARunUses_data() {
        QTest::addColumn<QByteArray>("graph");
        QTest::addColumn<double>("budget");
        QTest::addColumn<double>("spent");
        QTest::addColumn<QString>("figure");
        QTest::addColumn<QString>("tone");
        const QByteArray flat = graphOf({generated(0, "flat")});
        QTest::newRow("no budget") << flat << -1.0 << 0.0 << QStringLiteral("$0.04") << QString();
        QTest::newRow("a share of it") << flat << 0.10 << 0.0 << QStringLiteral("$0.04 · 40% of budget") << QString();
        QTest::newRow("what the month has spent counts") << flat << 0.10 << 0.03 << QStringLiteral("$0.04 · 70% of budget") << QString();
        QTest::newRow("at the warning") << flat << 0.05 << 0.0 << QStringLiteral("$0.04 · 80% of budget") << QStringLiteral("warn");
        QTest::newRow("past it") << flat << 0.03 << 0.0 << QStringLiteral("$0.04 · over budget") << QStringLiteral("error");
        QTest::newRow("no price") << graphOf({generated(0, "unpriced")}) << 0.10 << 0.0 << QStringLiteral("price unknown · budget can't be kept") << QStringLiteral("error");
        QTest::newRow("a free run") << graphOf({generated(0, "local")}) << 0.10 << 0.0 << QString() << QString();
    }
    void theToolbarSaysHowMuchOfTheBudgetARunUses() {
        QFETCH(QByteArray, graph);
        QFETCH(double, budget);
        QFETCH(double, spent);
        QFETCH(QString, figure);
        QFETCH(QString, tone);
        Rig r(graph, {}, budget);
        if (spent > 0)
            r.spendBefore(spent);
        QVERIFY(r.app.open());
        if (figure.isEmpty()) {
            r.afterACheck();
            QVERIFY2(r.figure().isEmpty(), qPrintable(r.figure()));
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(r.figure(), figure, 8000);
            QCOMPARE(r.toolbarTone(), tone);
            if (budget >= 0) // the tip says each service's month
                QVERIFY2(r.itemNamed("runCostReadout")->property("tip").toString().contains(kPaid), qPrintable(r.itemNamed("runCostReadout")->property("tip").toString()));
        }
        QCOMPARE(r.jobsSent(), 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A run that would pass the budget asks before anything is sent, and the question opens on Cancel (Enter, Escape cancel; Tab then Enter is Run
    // anyway). The yes is for that run alone, and the month holds the job while it is out.
    void aRunPastTheBudgetAsksAndRunAnywayIsForThatRunAlone() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03);
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · over budget"), 8000);
        QObject *ask = r.app.window->findChild<QObject *>("budgetAsk");
        QVERIFY(ask);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QTRY_VERIFY(ask->property("opened").toBool());
        const QVariantMap question = r.runs->budgetQuestion();
        QCOMPARE(question.value("title").toString(), QStringLiteral("This run would go past a monthly budget"));
        const QString words = question.value("services").toList().first().toMap().value("text").toString();
        QVERIFY2(words.contains("Paid module") && words.contains("$0.04") && words.contains("$0.03"), qPrintable(words));
        QCOMPARE(r.jobsSent(), 0);
        // A stray Enter cancels: nothing is sent, nothing is held.
        r.app.key(Qt::Key_Return);
        QTRY_VERIFY(r.runs->budgetQuestion().isEmpty());
        QTRY_VERIFY(!r.runs->busy());
        QCOMPARE(r.jobsSent(), 0);
        QCOMPARE(r.ledger().spend(kPaid).reserved, NanoUsd(0));
        // Escape is Cancel too.
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(ask->property("opened").toBool());
        r.app.key(Qt::Key_Escape);
        QTRY_VERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.jobsSent(), 0);
        // Tab, Enter: Run anyway. The job goes, and the month holds its estimate.
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(ask->property("opened").toBool());
        r.app.key(Qt::Key_Tab);
        r.app.key(Qt::Key_Return);
        QTRY_COMPARE(r.jobsSent(), 1);
        QVERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.ledger().spend(kPaid).reserved, NanoUsd(40000000));
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        // The yes was for that run: the next asks again.
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        r.runs->answerBudget(false);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Within the budget nothing is asked: the run goes at once and the month holds its job.
    void aRunWithinTheBudgetAsksNothing() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.10);
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · 40% of budget"), 8000);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobsSent(), 1);
        QVERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.ledger().spend(kPaid).reserved, NanoUsd(40000000));
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // A node that has no price cannot be kept to a budget: the run asks, and Run anyway sends it; with no budget set it is never asked.
    void aJobWithNoPriceAsksWhenABudgetIsSet() {
        Rig r(graphOf({generated(0, "unpriced")}), {}, 0.10);
        QVERIFY(r.app.open());
        QTRY_VERIFY(!r.figure().isEmpty());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.runs->budgetQuestion().value("title").toString(), QStringLiteral("This run has a job nobody can price"));
        QCOMPARE(r.jobsSent(), 0);
        r.runs->answerBudget(true);
        QTRY_COMPARE(r.jobsSent(), 1);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        Rig free(graphOf({generated(0, "unpriced")}));
        QVERIFY(free.app.open());
        QTRY_VERIFY(!free.figure().isEmpty());
        free.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(free.jobsSent(), 1);
        QVERIFY(free.runs->budgetQuestion().isEmpty());
        free.runs->cancel();
        QTRY_VERIFY(!free.runs->busy());
    }

    // The runs of one click of Run (a batch of three) are alike, so one question covers them and it says what they cost together; one run alone fits
    // the month, three do not. They were each looked at alone before: nothing was asked, and the later two failed at their node. The yes starts all
    // three, the no ends all three.
    void aBatchAsksOnceForAllItsRuns() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.10); // one run is 40% of it, three are 120%
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · 40% of budget"), 8000);
        r.runs->setBatch(3);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        const QVariantMap question = r.runs->budgetQuestion();
        const QString words = question.value("services").toList().first().toMap().value("text").toString();
        QVERIFY2(words.contains("the 3 runs of this batch cost $0.12 together") && words.contains("$0.10"), qPrintable(words));
        // A yes starts all three, so the question is about all three, not "this run".
        QCOMPARE(question.value("title").toString(), QStringLiteral("These 3 runs would go past a monthly budget"));
        QVERIFY2(question.value("advice").toString().contains("Run anyway lets these 3 runs go"), qPrintable(question.value("advice").toString()));
        QCOMPARE(r.jobsSent(), 0);
        QTRY_COMPARE(r.service->askedRuns(), 3); // the other two have joined it
        r.runs->answerBudget(false); // no: all three end, and there is no second question
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.jobsSent(), 0);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QTRY_COMPARE(r.service->askedRuns(), 3);
        r.runs->answerBudget(true); // yes: all three go (one job at a time on the service)
        QTRY_COMPARE(r.jobsSent(), 1);
        QVERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.runs->count(), 3);
        r.cancelAll();
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // With Run x3 the click takes three runs of the month's budget, and the toolbar says so: it said one run's share ("26%", no warning) when the click took
    // the month to 80%.
    void theToolbarSaysWhatTheClickOfABatchCosts() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.15);
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · 26% of budget"), 8000);
        QCOMPARE(r.toolbarTone(), QString());
        r.runs->setBatch(3);
        QTRY_COMPARE(r.figure(), QStringLiteral("$0.12 for 3 runs · 80% of budget"));
        QCOMPARE(r.toolbarTone(), QStringLiteral("warn"));
        const QString tip = r.itemNamed("runCostReadout")->property("tip").toString();
        QVERIFY2(tip.contains("one run costs $0.04") && tip.contains("with these 3 runs 80%"), qPrintable(tip));
        r.runs->setBatch(4);
        QTRY_COMPARE(r.figure(), QStringLiteral("$0.16 for 4 runs · over budget"));
        QCOMPARE(r.toolbarTone(), QStringLiteral("error"));
        r.runs->setBatch(1);
        QTRY_COMPARE(r.figure(), QStringLiteral("$0.04 · 26% of budget"));
        QCOMPARE(r.jobsSent(), 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A ledger that does not read keeps no month: the toolbar says so and why, in place of a share of a budget nobody can count.
    void theToolbarSaysWhenTheLedgerDoesNotRead() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.10);
        QFile ledger(r.app.dir.path() + "/spend.json");
        QVERIFY(ledger.open(QIODevice::WriteOnly) && ledger.write("{not json") > 0);
        ledger.close();
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · budget can't be read"), 8000);
        QCOMPARE(r.toolbarTone(), QStringLiteral("error"));
        const QString tip = r.itemNamed("runCostReadout")->property("tip").toString();
        QVERIFY2(tip.contains("spend.json"), qPrintable(tip));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The runs of one click are decided once. The first run to be checked looked at the click's figure; a later run that looked again would count the job its
    // own earlier run already holds, and ask a question the click does not need: two runs of 4 cents fit a budget of 10, though one held and two more are 12.
    void aBatchThatFitsIsNotAskedForTheJobsItsOwnEarlierRunsHold() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.10);
        QVERIFY(r.app.open());
        QSignalSpy asked(r.service.get(), &RunService::budgetQuestionNeeded);
        QSignalSpy events(r.service.get(), &RunService::event);
        RunRequest request;
        request.document = r.app.model.document();
        request.batch = QStringLiteral("one click");
        request.batchRuns = 2;
        const QString first = r.service->start(request);
        QTRY_COMPARE(r.jobsSent(), 1); // the first run's job is out, and the month holds it
        QCOMPARE(r.ledger().spend(kPaid).reserved, NanoUsd(40000000));
        const QString second = r.service->start(request); // checked while the first holds
        QTRY_VERIFY2_WITH_TIMEOUT(asked.size() > 0 || r.eventSeen(events, second, "run.queued"), "the second run neither asked nor queued", 8000);
        QCOMPARE(asked.size(), 0);
        r.service->cancel(first);
        r.service->cancel(second);
        r.cancelAll();
    }

    // A yes is for the click: its runs checked after the answer go with it, and a no ends them, with no second question (a run was asked again, the month
    // then holding the click's first job).
    void aYesToABatchCoversItsLaterRunsAndANoEndsThem() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03);
        QVERIFY(r.app.open());
        QSignalSpy asked(r.service.get(), &RunService::budgetQuestionNeeded);
        QSignalSpy events(r.service.get(), &RunService::event);
        RunRequest request;
        request.document = r.app.model.document();
        request.batch = QStringLiteral("a click to say yes to");
        request.batchRuns = 2;
        const QString first = r.service->start(request);
        QTRY_COMPARE(asked.size(), 1);
        r.service->answerBudget(first, true, asked.last().at(2).toInt());
        QTRY_COMPARE(r.jobsSent(), 1);
        const QString second = r.service->start(request); // checked after the answer, with the first run's job held
        QTRY_VERIFY2_WITH_TIMEOUT(asked.size() > 1 || r.eventSeen(events, second, "run.queued"), "the second run neither asked nor queued", 8000);
        QCOMPARE(asked.size(), 1);
        r.service->cancel(first);
        r.service->cancel(second);
        r.cancelAll();

        request.batch = QStringLiteral("a click to say no to");
        const QString third = r.service->start(request);
        QTRY_COMPARE(asked.size(), 2);
        r.service->answerBudget(third, false, asked.last().at(2).toInt());
        QTRY_VERIFY(r.eventSeen(events, third, "run.done"));
        const QString fourth = r.service->start(request);
        QTRY_VERIFY2_WITH_TIMEOUT(asked.size() > 2 || r.eventSeen(events, fourth, "run.done"), "the fourth run neither asked nor ended", 8000);
        QCOMPARE(asked.size(), 2);
        QCOMPARE(r.jobsSent(), 1);
    }

    // Two clicks of Run are two questions: a yes to the first lets that run go, and the second, which may cost far more, asks for itself. (It joined the
    // first's question when it named the same services, and one "Run anyway" started both.)
    void runsOfSeparateClicksDoNotShareAQuestion() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03);
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · over budget"), 8000);
        r.runs->start(false);
        r.runs->start(false);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        r.runs->answerBudget(true);
        QTRY_COMPARE(r.jobsSent(), 1); // the first goes
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty()); // and the second asks
        QCOMPARE(r.jobsSent(), 1);
        r.runs->answerBudget(false);
        r.cancelAll();
    }

    // A yes is for the question as it was shown: when a run of the batch joins and the month has moved so that it asks about more, the question is a new
    // revision, and a yes to the old one starts nothing and asks again as it is now.
    void aYesToAQuestionThatWidenedStartsNothingAndAsksAgain() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03);
        QVERIFY(r.app.open());
        QSignalSpy asked(r.service.get(), &RunService::budgetQuestionNeeded);
        RunRequest request;
        request.document = r.app.model.document();
        request.batch = QStringLiteral("one click");
        request.batchRuns = 2;
        const QString first = r.service->start(request);
        QTRY_COMPARE(asked.size(), 1);
        const int shown = asked.first().at(2).toInt();
        r.spendBefore(0.01); // the month moved
        const QString second = r.service->start(request);
        QTRY_COMPARE(asked.size(), 2); // it joined, and widened the question
        QVERIFY(asked.last().at(2).toInt() > shown);
        QCOMPARE(asked.last().at(0).toString(), first); // the first run is still its lead
        r.service->answerBudget(first, true, shown); // the person answered what they saw
        QTRY_COMPARE(asked.size(), 3); // asked again as it is now
        QCOMPARE(r.jobsSent(), 0);
        r.service->answerBudget(first, true, asked.last().at(2).toInt());
        QTRY_COMPARE(r.jobsSent(), 1);
        r.service->cancel(first);
        r.service->cancel(second);
        QTRY_COMPARE(r.jobsSent(), 1);
    }

    // A question that widens keeps the larger of each figure: a run that joins with a dearer month but a cheaper estimate (the workflow was edited between
    // the clicks' runs) took the cheaper estimate along with the month, and the question said less than the first run needed.
    void aQuestionThatWidensKeepsTheLargerOfEachFigure() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03);
        QVERIFY(r.app.open());
        QSignalSpy asked(r.service.get(), &RunService::budgetQuestionNeeded);
        RunRequest request;
        request.document = r.app.model.document();
        request.batch = QStringLiteral("one click");
        request.batchRuns = 2;
        const QString first = r.service->start(request); // 2 x 4 cents
        QTRY_COMPARE(asked.size(), 1);
        r.spendBefore(0.025);
        r.write("g0", "model", QJsonObject{{"resource", "fugue/image-model"}, {"name", "megapixel"}});
        r.write("g0", "width", 1024);
        r.write("g0", "height", 1024);
        request.document = r.app.model.document();
        const QString second = r.service->start(request); // 2 x 1 cent, in a month with 2.5 cents spent
        QTRY_COMPARE(asked.size(), 2);
        const QJsonObject figure = asked.last().at(1).toJsonArray().first().toObject();
        QCOMPARE(figure.value("estimate_usd").toDouble(), 0.08);
        QCOMPARE(figure.value("spent_usd").toDouble(), 0.025);
        r.service->cancel(first);
        r.service->cancel(second);
        r.cancelAll();
    }

    // The budget is the first question: a run past it asks that before the consent for a service off this machine (and so before anything is looked
    // up, planned for download or sent). The consent came first, then the models, and the budget last, after the files had gone.
    void theBudgetIsAskedBeforeTheConsentAndNothingIsSentMeanwhile() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03, "https://paid.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · over budget"), 8000);
        r.runs->start(false);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QVERIFY(r.runs->remoteQuestion().isEmpty());
        r.runs->answerBudget(true);
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty()); // now the consent, for what the yes let through
        QVERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.jobsSent(), 0);
        r.runs->answerRemote(true);
        QTRY_COMPARE(r.jobsSent(), 1);
        QVERIFY(r.runs->budgetQuestion().isEmpty()); // no second budget question after the consent
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // A ledger that does not read keeps no month: no question is asked about a budget nobody can keep, and the run ends with the reason, naming the file.
    void aLedgerThatDoesNotReadEndsTheRunWithTheReason() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.10);
        QFile ledger(r.app.dir.path() + "/spend.json");
        QVERIFY(ledger.open(QIODevice::WriteOnly) && ledger.write("{not json") > 0);
        ledger.close();
        QVERIFY(r.app.open());
        QSignalSpy events(r.service.get(), &RunService::event);
        r.runs->start(false);
        QString code, message;
        QTRY_VERIFY2_WITH_TIMEOUT(([&] {
            for (const QList<QVariant> &event : events) {
                const QJsonObject object = event.at(1).toJsonObject();
                if (object.value("event").toString() == QLatin1String("run.done") && object.value("status").toString() == QLatin1String("failed")) {
                    code = object.value("errors").toArray().at(0).toObject().value("code").toString();
                    message = object.value("errors").toArray().at(0).toObject().value("message").toString();
                    return true;
                }
            }
            return false;
        })(), "the run did not end", 8000);
        QCOMPARE(code, QString("invalid_json"));
        QVERIFY2(message.contains("spend.json") && message.contains(kPaid), qPrintable(message));
        for (const QList<QVariant> &event : events) // refused before it was queued: no run folder, no worker made for it (the node refused it, after both, before)
            QVERIFY2(event.at(1).toJsonObject().value("event").toString() != QLatin1String("run.queued"), "the run was queued");
        QVERIFY(r.runs->budgetQuestion().isEmpty());
        QCOMPARE(r.jobsSent(), 0);
    }

    // While a run waits for the person's answer the run pill says so, not that it waits for the GPU.
    void thePillSaysItWaitsForAnAnswer() {
        Rig r(graphOf({generated(0, "flat")}), {}, 0.03);
        QVERIFY(r.app.open());
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · over budget"), 8000);
        r.runs->start(false);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QQuickItem *pill = nullptr;
        QTRY_VERIFY((pill = r.itemNamed("runPillText")) && pill->isVisible());
        QTRY_COMPARE(pill->property("text").toString(), QStringLiteral("Waiting for your answer"));
        r.runs->answerBudget(false);
        QTRY_VERIFY(!r.runs->busy());
    }

    // The text of a question starts at the start edge: right to left at the right. A label with no alignment of its own keeps the words' direction, not
    // the window's, so an English line stayed at the left of a mirrored question (the off-machine consent's, one of about fifteen).
    void aQuestionsTextStartsAtTheStartEdge_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void aQuestionsTextStartsAtTheStartEdge() {
        QFETCH(bool, mirrored);
        Rig r(graphOf({generated(0, "flat")}), {}, -1, "https://paid.example.com/v1");
        QVERIFY(r.app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        r.runs->start(false);
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        QQuickItem *service = nullptr;
        QTRY_VERIFY((service = r.itemNamed("remoteConsentService")) && service->isVisible());
        QTRY_COMPARE(service->property("effectiveHorizontalAlignment").toInt(), int(mirrored ? Qt::AlignRight : Qt::AlignLeft));
        r.runs->answerRemote(false);
        QTRY_VERIFY(!r.runs->busy());
    }

    // The run toolbar floats over the canvas, which is never mirrored, and so was not mirrored itself: right to left its grip is at the right and the
    // queue at the left, and the arrow keys go to the next control on screen.
    void theToolbarMirrorsRightToLeft_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void theToolbarMirrorsRightToLeft() {
        QFETCH(bool, mirrored);
        Rig r(graphOf({generated(0, "flat")}));
        QVERIFY(r.app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        const auto centre = [](QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, 0)).x(); };
        QQuickItem *grip = nullptr, *queue = nullptr, *run = nullptr, *menu = nullptr, *cancel = nullptr;
        QTRY_VERIFY((grip = r.itemNamed("runToolbarGrip")) && (queue = r.itemNamed("runQueueButton")) && (run = r.itemNamed("runButton")) &&
                    (menu = r.itemNamed("runMenuButton")) && (cancel = r.itemNamed("runCancelButton")));
        QTRY_VERIFY(mirrored ? centre(grip) > centre(queue) : centre(grip) < centre(queue));
        QVERIFY(mirrored ? centre(run) > centre(cancel) : centre(run) < centre(cancel));
        QVERIFY(mirrored ? centre(run) > centre(menu) : centre(run) < centre(menu)); // Run, then its menu, in the direction of reading
        // The next control on screen: the menu's, to the right in left to right and to the left in right to left.
        run->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(run->hasActiveFocus());
        QTest::keyClick(r.app.window, mirrored ? Qt::Key_Left : Qt::Key_Right);
        QTRY_VERIFY(menu->hasActiveFocus());
        QTest::keyClick(r.app.window, mirrored ? Qt::Key_Right : Qt::Key_Left);
        QTRY_VERIFY(run->hasActiveFocus());
    }

    // Right to left the Run on list and Get ready mirror: the service's name at the start edge (the right), its figure after it (to the left).
    void theLinesMirrorRightToLeft_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void theLinesMirrorRightToLeft() {
        QFETCH(bool, mirrored);
        Rig r(graphOf({generated(0, "flat")}));
        QVERIFY(r.app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04"), 8000);
        const auto centre = [](QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, 0)).x(); };
        r.openList();
        QQuickItem *name = nullptr, *amount = nullptr;
        QTRY_VERIFY([&] {
            for (QQuickItem *text : r.itemsNamed("widgetMenuText"))
                if (text->property("text").toString() == QStringLiteral("Paid module"))
                    for (QQuickItem *sibling : (name = text)->parentItem()->childItems())
                        if (sibling->objectName() == "widgetMenuDetail")
                            amount = sibling;
            return name && amount;
        }());
        QTRY_VERIFY(mirrored ? centre(name) > centre(amount) : centre(name) < centre(amount));
        r.closeList();
        r.app.workflows.readiness()->show();
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = r.app.window->findChild<QObject *>(sheetObject)));
        FakeSheet fake;
        fake.view = plan();
        QVERIFY(sheet->setProperty("sheetModel", QVariant::fromValue(static_cast<QObject *>(&fake))));
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = r.itemNamed("getReadyCost")) && row->isVisible());
        QQuickItem *title = nullptr, *trailing = nullptr;
        for (QQuickItem *child : row->findChildren<QQuickItem *>()) {
            const QString text = child->property("text").toString();
            if (text == QStringLiteral("Cost of the run"))
                title = child;
            else if (text == QStringLiteral("$0.04"))
                trailing = child;
        }
        QVERIFY(title && trailing);
        QTRY_VERIFY(mirrored ? centre(title) > centre(trailing) : centre(title) < centre(trailing));
    }

    // FUGUE_SHOT_DIR=<dir>: the toolbar, the Run on list and Get ready, in a window with two paid services and a figure that is "about" (the pictures
    // are the same graph before and after the change: the "before" run is the tests' file run against main, where these controls are absent).
    void pictures_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<bool>("mirrored");
        QTest::addColumn<QString>("name");
        QTest::newRow("dark") << QStringLiteral("tokyo-night") << false << "dark";
        QTest::newRow("light") << QStringLiteral("catppuccin-latte") << false << "light";
        QTest::newRow("dark-rtl") << QStringLiteral("tokyo-night") << true << "dark-rtl";
        QTest::newRow("light-rtl") << QStringLiteral("catppuccin-latte") << true << "light-rtl";
    }
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(bool, mirrored);
        QFETCH(QString, name);
        if (!QFile::exists("/usr/share/omarchy/themes/" + theme))
            QSKIP("Omarchy's themes are not installed here");
        QDir().mkpath(out);
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("after"));
        Rig r(graphOf({generated(0, "estimated"), generated(1, "second")}), theme);
        QVERIFY(r.app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        r.app.window->resize(1100, 560);
        QTRY_VERIFY(!r.runOn->asking());
        r.afterACheck();
        QTest::qWait(600); // the check, the run bar's layout
        QTest::mouseMove(r.app.window, QPoint(500, 540)); // off the controls: no tooltip in the picture
        const auto shot = [&](const QString &what) { QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/cost-%2-%3-%4.png").arg(out, what, name, tag))); };
        shot("a-toolbar");
        r.openList();
        QTest::qWait(300);
        shot("b-run-on-list");
        r.closeList();
        QTest::qWait(150);
        r.app.workflows.readiness()->show();
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = r.app.window->findChild<QObject *>(sheetObject)));
        FakeSheet fake;
        fake.view = plan();
        QVERIFY(sheet->setProperty("sheetModel", QVariant::fromValue(static_cast<QObject *>(&fake))));
        QTest::qWait(500);
        shot("c-get-ready");
    }

    // FUGUE_SHOT_DIR=<dir>: the toolbar's share of the budget, near it and past it, and the question a run past it asks (#403 part 4), as the pictures above.
    void budgetPictures_data() { pictures_data(); }
    void budgetPictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(bool, mirrored);
        QFETCH(QString, name);
        if (!QFile::exists("/usr/share/omarchy/themes/" + theme))
            QSKIP("Omarchy's themes are not installed here");
        QDir().mkpath(out);
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        // The run toolbar alone, to see it mirrored right to left: the grip at the right, then the batch, Run, its menu, the readouts, Cancel and the queue.
        const auto barShot = [&](Rig &r, const QString &what) {
            QQuickItem *bar = r.itemNamed("runToolbar");
            QVERIFY(bar);
            QQuickItem *surface = qvariant_cast<QQuickItem *>(bar->property("surface"));
            QVERIFY(surface);
            const QRect area = surface->mapRectToScene(QRectF(0, 0, surface->width(), surface->height())).toAlignedRect().adjusted(-14, -14, 14, 18);
            QVERIFY(test_support::grab(r.app.window).copy(area).scaled(area.size() * 2, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                        .save(QStringLiteral("%1/budget-%2-%3.png").arg(out, what, name)));
        };
        {
            // Run x3 near the budget: 12 of 15 cents, the figure the click costs, with the warning glyph in the ordinary ink.
            Rig batch(graphOf({generated(0, "flat")}), theme, 0.15);
            QVERIFY(batch.app.open());
            if (mirrored)
                QGuiApplication::setLayoutDirection(Qt::RightToLeft);
            batch.app.window->resize(1100, 560);
            batch.runs->setBatch(3);
            QTRY_COMPARE_WITH_TIMEOUT(batch.figure(), QStringLiteral("$0.12 for 3 runs · 80% of budget"), 8000);
            QTest::qWait(600);
            QTest::mouseMove(batch.app.window, QPoint(500, 540));
            barShot(batch, "f-run-toolbar-batch");
            QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        }
        Rig r(graphOf({generated(0, "flat")}), theme, 0.05); // 4 of 5 cents: the warning
        QVERIFY(r.app.open());
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        r.app.window->resize(1100, 560);
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · 80% of budget"), 8000);
        QTest::qWait(600);
        QTest::mouseMove(r.app.window, QPoint(500, 540));
        const auto shot = [&](const QString &what) { QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/budget-%2-%3.png").arg(out, what, name))); };
        shot("a-toolbar-near");
        barShot(r, "e-run-toolbar");
        r.spendBefore(0.03); // a month with three cents spent already: this run would make it 7 of 5
        r.write("g0", "prompt", "a dog"); // an edit: the check again
        QTRY_COMPARE_WITH_TIMEOUT(r.figure(), QStringLiteral("$0.04 · over budget"), 8000);
        QTest::qWait(300);
        shot("b-toolbar-over");
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QTest::qWait(600);
        shot("c-question");
        r.runs->answerBudget(false);
        QTRY_VERIFY(!r.runs->busy());
        // Three runs of one click ask once, and the question says what they cost together.
        r.runs->setBatch(3);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->budgetQuestion().isEmpty());
        QTRY_COMPARE(r.service->askedRuns(), 3);
        QTest::qWait(600);
        shot("d-question-batch");
        r.runs->answerBudget(false);
        QTRY_VERIFY(!r.runs->busy());
    }
};

FUGUE_TEST_MAIN(TestRunCostWindow, QGuiApplication)
#include "test_run_cost_window.moc"
