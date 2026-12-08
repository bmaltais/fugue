// The canvas actions' runner (#231, docs/canvas-actions-design.md 5, 12): CanvasActions with the window's RunService, a
// FakeProvider on the run thread and the session's canvas store in the test's own FUGUE_HOME, no window. Generate binds
// the action's workflow and queues one ordinary run, whose Canvas Write lands one layer on the head; progress, cancel and
// errors come back in plain words; a fully cached Write after an undo is placed again; CanvasRuns ignores these runs.

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>
#include "../quick_try.h"

#include "canvas/canvas_batch.h"
#include "photocraft/photocraft_panel.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/model_catalog.h"
#include "engine/model_library.h"
#include "engine/model_shape.h"
#include "engine/settings.h"
#include "canvas_actions_rig.h"
#include "canvas/mask_layer.h"
#include "canvas/canvas_model.h"
#include "canvas/widget_edit.h"
#include "engine/canvas_layer_ops.h"
#include "engine/canvas_store.h"

using namespace actions_test;

class TestCanvasActions : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    QString m_canvas, m_head, m_prompt;

    canvas::CanvasStore store() const { return canvas::CanvasStore::forSession(); }
    QString head() const { return store().info(m_canvas)->head; }
    int layers(const QString &revision) const {
        return int(store().tree(store().revision(m_canvas, revision)->tree)->layers.size());
    }
    QString topLayer(const QString &revision) const {
        return store().tree(store().revision(m_canvas, revision)->tree)->layers.back().name;
    }
    QVariantMap press(Rig &r, const QVariantMap &extra = {}) {
        QVariantMap request{{"action", "test-fill"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "a red umbrella"},
                            {"rect", rect(96, 96, 64, 64)}};
        for (auto it = extra.begin(); it != extra.end(); ++it)
            request.insert(it.key(), it.value());
        return r.actions->generate(request);
    }
    // One press through to its layer: the job answered with a square picture.
    void pressAndFinish(Rig &r, const QVariantMap &extra = {}) {
        const int before = int(r.jobs().size());
        const QVariantMap started = press(r, extra);
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QTRY_COMPARE(r.jobs().size(), before + 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(before), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->busy());
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        for (const char *variable : {"FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_CACHE_HOME", "FUGUE_BASE_XDG_RUNTIME_DIR"})
            qunsetenv(variable);
        qputenv("FUGUE_HOME", m_dir.filePath("home").toLocal8Bit());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath("config").toLocal8Bit());
        qputenv("XDG_DATA_HOME", m_dir.filePath("data").toLocal8Bit());
        qputenv("XDG_STATE_HOME", m_dir.filePath("state").toLocal8Bit());
        qputenv("XDG_CACHE_HOME", m_dir.filePath("cache").toLocal8Bit());
        QDir().mkpath(m_dir.filePath("run"));
        qputenv("XDG_RUNTIME_DIR", m_dir.filePath("run").toLocal8Bit());
        // The bundled templates are the submodule's: its curated model catalog (templates/models) is not what these tests state a rule about.
        QDir().mkpath(m_dir.filePath("templates"));
        qputenv("FUGUE_TEMPLATES", m_dir.filePath("templates").toLocal8Bit());
    }

    void init() {
        QDir(m_dir.filePath("home")).removeRecursively();
        for (const QString &left : {dataDir() + "/models", stateDir(), configDir()}) // a test's model files, their hashes and its settings
            QDir(left).removeRecursively();
        PaintDocument d(256, 256);
        d.loadLayer(LayerKind::Paint, "Base", true, 1, solid(256, 256, {30, 60, 200, 255}));
        const auto made = store().create("Actions", d, "new");
        QVERIFY(made);
        m_canvas = made->id;
        m_head = made->head;
    }

    void theActionsAreListedWithWhatIsBrokenAndWhatIsMissing() {
        Rig r;
        const QVariantMap fill = r.row("generative-fill");
        QCOMPARE(fill.value("name").toString(), QStringLiteral("Generative fill"));
        QCOMPARE(fill.value("broken").toBool(), false);
        QCOMPARE(fill.value("missing").toInt(), 3); // Klein 4B, Qwen3 4B and the VAE are not in the test's model folders
        QVERIFY(fill.value("download").toString().startsWith("Download 3 models"));
        QCOMPARE(r.row("test-fill").value("missing").toInt(), 0);
        QCOMPARE(r.row("broken").value("broken").toBool(), true);
        QVERIFY(r.row("broken").value("reason").toString().contains("has no node nowhere"));
        // Generate on an action whose models are missing says so and offers the download; nothing is queued.
        const QVariantMap refused = press(r, {{"action", "generative-fill"}});
        QVERIFY(!refused.value("ok").toBool());
        QVERIFY(r.actions->error().contains("needs models"));
        QCOMPARE(r.actions->errorAction(), QStringLiteral("generative-fill"));
        QVERIFY(!r.actions->busy());
        const QVariantMap broken = press(r, {{"action", "broken"}});
        QVERIFY(broken.value("reason").toString().contains("has no node nowhere"));
    }

    // The PhotoCraft panel's reference fixture (slice 5 C, D8): a person's template whose Load Image feeds Klein's references. It is an action, and
    // the panel's own row asks for its switch and its picture file under Options, with the real node types.
    void theReferenceFixtureIsAnOwnActionWithAFileRow() {
        Rig r;
        QFile file(fugueSourceDir() + QStringLiteral("/tests/photocraft/klein-reference/workflow.fugue"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        r.addTemplate("klein-reference", file.readAll());
        QCOMPARE(r.row("klein-reference").value("broken").toBool(), false);
        QList<canvas::ActionEntry> own;
        for (const canvas::ActionEntry &entry : r.actions->entries())
            if (entry.id == QLatin1String("klein-reference"))
                own << entry;
        QCOMPARE(own.size(), 1);
        const QList<photocraft::ShownAction> rows = photocraft::ownActions(own, {}, &r.app.registry);
        QCOMPARE(rows.size(), 1);
        QStringList kinds;
        for (const photocraft::ShownInput &input : rows.first().inputs)
            kinds << input.name + (input.model ? "=model" : input.file ? "=file" : input.percent ? "=percent" : input.numeric ? "=number" : "=" + input.def);
        QCOMPARE(kinds, (QStringList{"model=model", "strength=percent", "repaint_margin=number", "use_reference=false", "reference=file", "steps=number"}));
        // What `canvas act --set use_reference=true --set reference=/abs/x.png` binds: the path in Load Image's file, the branch on; off, it is bypassed.
        canvas::ActionBinding binding;
        binding.canvas = QStringLiteral("c");
        binding.revision = QStringLiteral("sha256:") + QString(64, QLatin1Char('0'));
        binding.rect = canvas::RouteRect{0, 0, 64, 64};
        binding.values = {{"use_reference", true}, {"reference", QStringLiteral("/abs/x.png")}};
        const Result<Document> on = canvas::bindAction(own.first().document, *own.first().action, own.first().graph, binding);
        QVERIFY(on);
        QCOMPARE(on->graph.nodes.value("ref").inputs.value("file").literal().toString(), QStringLiteral("/abs/x.png"));
        QCOMPARE(on->graph.nodes.value("ref").mode, NodeMode::Normal);
        binding.values = {{"use_reference", false}};
        const Result<Document> off = canvas::bindAction(own.first().document, *own.first().action, own.first().graph, binding);
        QVERIFY(off);
        QCOMPARE(off->graph.nodes.value("ref").mode, NodeMode::Bypass);
    }

    // Actions from the template library (#231, design 8): a template whose workflow has a valid block is an action; a plain
    // one is not; one with a broken block is listed as broken; a template wins over the same id compiled into Fugue.
    void aTemplateWithAnActionBlockIsAnAction() {
        Rig r;
        QVERIFY(r.row("lib-fill").isEmpty());
        r.addTemplate("lib-fill", kTestFill);
        QCOMPARE(r.row("lib-fill").value("name").toString(), QStringLiteral("Test fill"));
        QCOMPARE(r.row("lib-fill").value("broken").toBool(), false);
        // The person's own template is `own` (the PhotoCraft panel's Your workflows); a file compiled into Fugue is not.
        const auto ownOf = [&](const QString &id) {
            for (const canvas::ActionEntry &entry : r.actions->entries())
                if (entry.id == id)
                    return entry.own;
            return false;
        };
        QVERIFY(ownOf("lib-fill"));
        QVERIFY(!ownOf("test-fill"));
        r.addTemplate("lib-plain", R"({"fugue": 1, "graph": {"nodes": {}}})");
        QVERIFY(r.row("lib-plain").isEmpty()); // an ordinary workflow is not an action
        r.addTemplate("lib-broken", kBroken);
        QVERIFY(r.row("lib-broken").value("broken").toBool());
        QVERIFY(r.row("lib-broken").value("reason").toString().contains("has no node nowhere"));
        // A template of the library runs like a file one: one press, one layer.
        QVariantMap request{{"action", "lib-fill"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "a hat"}, {"rect", rect(96, 96, 64, 64)}};
        QVERIFY2(r.actions->generate(request).value("ok").toBool(), qPrintable(r.actions->error()));
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(layers(head()), 2);
    }

    void aTemplateReplacesTheActionCompiledIntoFugueOfTheSameId() {
        Rig r;
        QCOMPARE(r.row("test-fill").value("name").toString(), QStringLiteral("Test fill")); // the file of the roots
        QByteArray renamed = kTestFill;
        renamed.replace("Test fill", "House fill");
        r.addTemplate("test-fill", renamed);
        QCOMPARE(r.row("test-fill").value("name").toString(), QStringLiteral("House fill"));
        int same = 0;
        for (const QVariant &row : r.actions->actions())
            same += row.toMap().value("id") == "test-fill";
        QCOMPARE(same, 1);
        // A plain template of that id hides nothing.
        QDir(r.templatesDir + "/test-fill").removeRecursively();
        r.addTemplate("test-fill", R"({"fugue": 1, "graph": {"nodes": {}}})");
        QCOMPARE(r.row("test-fill").value("name").toString(), QStringLiteral("Test fill"));
    }

    // Edit workflow (design 7): the action's graph opens as a tab with no file; nothing is written.
    void editWorkflowOpensTheActionsGraphAsAnUnsavedTab() {
        Rig r;
        r.addTemplate("lib-fill", kTestFill, "Library fill");
        const QVariantMap library = r.actions->editWorkflow("lib-fill");
        QVERIFY2(library.value("ok").toBool(), qPrintable(library.value("reason").toString()));
        QCOMPARE(r.app.workflows.count(), 1); // the blank tab of a fresh window is replaced
        QVariantMap tab = r.app.workflows.tabs().at(r.app.workflows.current()).toMap();
        QCOMPARE(tab.value("title").toString(), QStringLiteral("Library fill"));
        QVERIFY(tab.value("path").toString().isEmpty());
        QVERIFY(tab.value("unsaved").toBool());
        // One compiled into Fugue (a file of the roots) opens as a copy named after the action.
        const QVariantMap file = r.actions->editWorkflow("test-fill");
        QVERIFY(file.value("ok").toBool());
        QCOMPARE(r.app.workflows.count(), 2);
        tab = r.app.workflows.tabs().at(r.app.workflows.current()).toMap();
        QCOMPARE(tab.value("title").toString(), QStringLiteral("Test fill"));
        QVERIFY(tab.value("path").toString().isEmpty());
        // "auto" is the action Auto falls back to; one that is not there says so in words.
        QVERIFY(r.actions->editWorkflow("auto").value("ok").toBool());
        const QVariantMap none = r.actions->editWorkflow("nowhere");
        QVERIFY(!none.value("ok").toBool());
        QCOMPARE(r.app.workflows.count(), 3);
    }

    void generateQueuesOneRunThatLandsALayerOnTheHead() {
        Rig r;
        const QVariantMap started = press(r);
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QVERIFY(r.actions->busy());
        QCOMPARE(r.actions->canvas(), m_canvas);
        QTRY_COMPARE(r.jobs().size(), 1);
        // The bound copy: the prompt, a seed of the runner's, the shown head in full.
        QJsonObject params;
        r.onFake([&](FakeProvider &f) { params = f.submitted(f.jobs().at(0)).params; });
        QCOMPARE(params.value("prompt").toString(), QStringLiteral("a red umbrella"));
        QVERIFY(params.contains("seed"));
        QFile workflow(r.app.dir.path() + "/runs/" + started.value("run").toString() + "/workflow.json");
        QVERIFY(workflow.open(QIODevice::ReadOnly));
        const QJsonObject region = QJsonDocument::fromJson(workflow.readAll()).object().value("graph").toObject()
                                       .value("nodes").toObject().value("region").toObject().value("inputs").toObject();
        QCOMPARE(region.value("canvas").toString(), m_canvas);
        QCOMPARE(region.value("revision").toString(), m_head);
        QCOMPARE(region.value("x").toInt(), 96);
        QCOMPARE(region.value("padding").toInt(), 64); // the router's: half the longer side, at least 64
        QVERIFY(region.value("scale").toDouble() > 1.0); // a small region is brought up toward 1 MP
        // Progress from the provider's node.
        r.onFake([&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.45, "sampling"); });
        QTRY_COMPARE(r.actions->progress(), 0.45);
        QVERIFY(r.actions->running());
        QVERIFY(!r.runs->running()); // CanvasRuns ignores a run of no tab
        QVERIFY(!r.runs->busy());
        QSignalSpy finished(r.actions.get(), &CanvasActions::finished);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        QVERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QString());
        QVERIFY(head() != m_head);
        QCOMPARE(layers(head()), 2);
        QCOMPARE(topLayer(head()), QStringLiteral("a red umbrella")); // named from the prompt
        QCOMPARE(r.runs->lastStatus(), QString());
        QCOMPARE(r.actions->history("test-fill"), QStringList{"a red umbrella"});
    }

    // The live step frame (item 2 of the live preview): the active run's newest node.preview picture, with the context box it
    // is a picture of and the selection inside it, in canvas pixels; gone when the run ends (faded after a good one).
    void aStepFrameShowsInTheSelectionAndGoesWhenTheRunEnds() {
        Rig r;
        const QString run = press(r).value("run").toString();
        QTRY_VERIFY(r.actions->running());
        const auto frame = [&](const QString &id, const QString &url) {
            emit r.service->event(id, {{"event", "node.preview"}, {"node", "gen"}, {"thumbnails", QJsonObject{{"preview", QJsonObject{{"url", url}}}}}});
        };
        frame("another-run", "file:///other.png");
        QCOMPARE(r.actions->liveFrame(), QString());
        frame(run, "file:///step1.png");
        QCOMPARE(r.actions->liveFrame(), QStringLiteral("file:///step1.png"));
        QCOMPARE(r.actions->liveBox(), rect(32, 32, 192, 192)); // the selection 96,96 64x64 and 64 of padding
        QCOMPARE(r.actions->liveClip(), rect(96, 96, 64, 64));  // the frame shows inside the selection only
        frame(run, "file:///step2.png");
        QCOMPARE(r.actions->liveFrame(), QStringLiteral("file:///step2.png")); // the newest wins
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->liveFrame(), QString());
        QVERIFY(!r.actions->liveFade()); // a cancel removes it at once
        // A good end: the frame fades into the new layer.
        const QString second = press(r).value("run").toString();
        QTRY_VERIFY(r.actions->running());
        frame(second, "file:///step3.png");
        QCOMPARE(r.actions->liveFrame(), QStringLiteral("file:///step3.png"));
        QTRY_VERIFY(!r.jobs().isEmpty());
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().last(), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->liveFrame(), QString());
        QVERIFY(r.actions->liveFade());
    }

    // Expand (slice 7): an action on the canvas bounds grows the canvas first (one revision, one side, an "Expanded area" layer
    // under the picture), then its Region reads the grown canvas at that revision: the new strip and the overlap.
    void anActionOnTheBoundsGrowsTheCanvasThenFillsTheStrip() {
        Rig r;
        QByteArray expand = kTestFill;
        expand.replace("\"selection\": \"required\"", "\"selection\": \"bounds\"").replace("Test fill", "Test expand");
        r.addTemplate("lib-expand", expand);
        QCOMPARE(r.row("lib-expand").value("selection").toString(), QStringLiteral("bounds"));
        const auto size = [&](const QString &revision) {
            const auto tree = store().tree(store().revision(m_canvas, revision)->tree);
            return QSize(tree->width, tree->height);
        };
        QVariantMap request{{"action", "lib-expand"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "more sky"}};
        QVERIFY(!r.actions->generate(request).value("ok").toBool()); // no side asked for: nothing grows
        QCOMPARE(size(head()), QSize(256, 256));
        request.insert("expand", QVariantMap{{"side", "left"}, {"percent", 25}});
        const QVariantMap started = r.actions->generate(request);
        QVERIFY2(started.value("ok").toBool(), qPrintable(r.actions->error()));
        QCOMPARE(size(head()), QSize(320, 256));
        QCOMPARE(layers(head()), 2);
        QCOMPARE(store().tree(store().revision(m_canvas, head())->tree)->layers.front().name, QStringLiteral("Expanded area"));
        QTRY_COMPARE(r.jobs().size(), 1);
        QFile workflow(r.app.dir.path() + "/runs/" + started.value("run").toString() + "/workflow.json");
        QVERIFY(workflow.open(QIODevice::ReadOnly));
        const QJsonObject region = QJsonDocument::fromJson(workflow.readAll()).object().value("graph").toObject()
                                       .value("nodes").toObject().value("region").toObject().value("inputs").toObject();
        QCOMPARE(region.value("revision").toString(), head()); // the grown canvas, not the one that was shown
        QCOMPARE(region.value("x").toInt(), 0);
        QCOMPARE(region.value("width").toInt(), 64 + 32); // the strip and the overlap
        QCOMPARE(region.value("height").toInt(), 256);
        QCOMPARE(region.value("padding").toInt(), (320 - 96) / 2); // the whole grown canvas in view (#847)
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
    }

    // An Expand that is cancelled or fails after the canvas grew takes the empty strip back (#310): the head goes back to the revision
    // before the growth (as Undo does; the growth revision stays in the history, Redo brings it back) and the bar says so. A head that
    // moved meanwhile is left alone, and an action that did not grow anything is unaffected.
    void anExpandThatIsCancelledOrFailsTakesTheGrowthBack() {
        Rig r;
        QByteArray expand = kTestFill;
        expand.replace("\"selection\": \"required\"", "\"selection\": \"bounds\"").replace("Test fill", "Test expand");
        r.addTemplate("lib-expand", expand);
        const QVariantMap request{{"action", "lib-expand"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "more sky"},
                                  {"expand", QVariantMap{{"side", "left"}, {"percent", 25}}}};
        const auto width = [&] { return store().tree(store().revision(m_canvas, head())->tree)->width; };
        for (const bool cancel : {true, false}) {
            const QString before = head();
            const int jobs = int(r.jobs().size());
            QVERIFY2(r.actions->generate(request).value("ok").toBool(), qPrintable(r.actions->error()));
            const QString grown = head();
            QVERIFY(grown != before);
            QCOMPARE(width(), 320);
            QTRY_COMPARE(r.jobs().size(), jobs + 1);
            if (cancel)
                r.actions->cancel();
            else
                r.onFake([&](FakeProvider &f) { f.fail(f.jobs().last(), makeError("out_of_memory", "CUDA out of memory.")); });
            QTRY_VERIFY(!r.actions->busy());
            QCOMPARE(head(), before);
            QCOMPARE(width(), 256);
            QVERIFY(bool(store().revision(m_canvas, grown))); // the growth stays in the history
            QCOMPARE(store().redoTarget(m_canvas).value(), grown);
            QVERIFY2(r.actions->notice().contains(cancel ? "was cancelled" : "did not finish"), qPrintable(r.actions->notice()));
            QVERIFY(r.actions->notice().startsWith("The canvas is back to its size"));
        }
        // The head moved after the growth (a person edited the canvas): nothing is taken back.
        const QString before = head();
        QVERIFY(r.actions->generate(request).value("ok").toBool());
        canvas::LayerEdit lock;
        lock.op = canvas::LayerOp::Lock;
        lock.layers = {0};
        lock.flag = true;
        const auto edited = store().editLayers(m_canvas, head(), lock, "test");
        QVERIFY(edited && edited->move.moved);
        QTRY_VERIFY(!r.jobs().isEmpty());
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(head(), edited->revision.id);
        QCOMPARE(width(), 320);
        QVERIFY(r.actions->notice().isEmpty());
        QVERIFY(head() != before);
    }

    // A growth in rounds (#847): a side that grows by more than about half the picture is rounds, one after the other, and the person sees one
    // growth: the bar is busy from the first to the last, the count says "n of m", and a round that fails or is cancelled takes back every round.
    void aGrowthInRoundsIsOneGrowthThatGoesBackWhole() {
        Rig r;
        QByteArray expand = kTestFill;
        expand.replace("\"selection\": \"required\"", "\"selection\": \"bounds\"").replace("Test fill", "Test expand");
        r.addTemplate("lib-expand", expand);
        const QVariantMap request{{"action", "lib-expand"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "more sky"},
                                  {"expand", QVariantMap{{"margins", QVariantMap{{"right", 256}}}}}}; // 256 px on a 256 px picture: two rounds of 128
        const auto width = [&] { return store().tree(store().revision(m_canvas, head())->tree)->width; };
        const auto growths = [&] {
            int n = 0;
            const auto log = store().log(m_canvas); // held: a range-for over the temporary's value() would dangle in C++17
            for (const auto &revision : log.value())
                n += revision.producer.startsWith("action:") ? 1 : 0;
            return n;
        };
        // It goes through: round one lands, round two is planned on what it left.
        QString before = head();
        QVERIFY2(r.actions->generate(request).value("ok").toBool(), qPrintable(r.actions->error()));
        QCOMPARE(width(), 384);
        QCOMPARE(r.actions->runTotal(), 2);
        QCOMPARE(r.actions->runNumber(), 1);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().last(), {{"image.png", png(384, 256)}}); });
        QTRY_COMPARE(width(), 512);
        QVERIFY(r.actions->busy()); // never idle between two rounds
        QCOMPARE(r.actions->runNumber(), 2);
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().last(), {{"image.png", png(512, 256)}}); });
        QTRY_VERIFY(!r.actions->busy());
        QVERIFY2(r.actions->error().isEmpty() && r.actions->notice().isEmpty(), qPrintable(r.actions->error() + " | " + r.actions->notice()));
        QCOMPARE(width(), 512);
        QCOMPARE(growths(), 2);
        QVERIFY(r.actions->notice().isEmpty());
        QVERIFY(r.actions->error().isEmpty());

        // Round two fails (or is cancelled): the canvas is as it was before round one.
        for (int step = 0; step < 4; ++step) // the person undoes the four revisions of the first growth: the canvas as it was
            QVERIFY(store().undo(m_canvas, head())->moved);
        QCOMPARE(width(), 256);
        for (const bool cancel : {true, false}) {
            before = head();
            const int jobs = int(r.jobs().size());
            QVERIFY2(r.actions->generate({{"action", "lib-expand"}, {"canvas", m_canvas}, {"revision", before}, {"prompt", "more sky"},
                                          {"expand", QVariantMap{{"margins", QVariantMap{{"right", 256}}}}}}).value("ok").toBool(), qPrintable(r.actions->error()));
            QTRY_COMPARE(r.jobs().size(), jobs + 1);
            r.onFake([&](FakeProvider &f) { f.finish(f.jobs().last(), {{"image.png", png(384, 256)}}); });
            QTRY_COMPARE(width(), 512);
            QTRY_COMPARE(r.jobs().size(), jobs + 2);
            if (cancel)
                r.actions->cancel();
            else
                r.onFake([&](FakeProvider &f) { f.fail(f.jobs().last(), makeError("out_of_memory", "CUDA out of memory.")); });
            QTRY_VERIFY(!r.actions->busy());
            QCOMPARE(head(), before); // round one's growth and its Write went back too
            QCOMPARE(width(), 256);
            QVERIFY2(r.actions->notice().startsWith("The canvas is back to its size"), qPrintable(r.actions->notice()));
            QVERIFY(r.actions->notice().contains(cancel ? "was cancelled" : "did not finish"));
        }
    }

    // The Advanced popover (slice 4): the rows are the block's inputs the bar has no field for; a value set through the form's
    // widgets, or a choice's word, is remembered per action and root and is what the next Generate's run gets.
    void theAdvancedPopoverListsTheBoundInputsAndRemembersTheirValues() {
        Rig r;
        QVariantList rows = r.actions->advanced("test-advanced");
        QStringList keys;
        for (const QVariant &row : rows)
            keys << row.toMap().value("key").toString();
        QCOMPARE(keys, (QStringList{"strength", "style", "steps"})); // not the prompt or the seed
        QCOMPARE(rows.at(0).toMap().value("kind").toString(), QStringLiteral("widget"));
        QCOMPARE(rows.at(0).toMap().value("node").toString(), QStringLiteral("gen"));
        QCOMPARE(rows.at(1).toMap().value("kind").toString(), QStringLiteral("choice"));
        QCOMPARE(rows.at(1).toMap().value("value").toString(), QStringLiteral("Default"));
        QCOMPARE(rows.at(1).toMap().value("choices").toStringList(), (QStringList{"Light", "Default", "Restyle"}));
        QVERIFY(!r.actions->hasAdvancedChanges("test-advanced"));
        // The form is the action's workflow as a run would have it: the block's default for the strength (the file says 1).
        QCOMPARE(r.actions->form()->inputPort("gen", "strength").value("literal").toDouble(), 0.9);
        // An edit through the Graph's widget editor is remembered.
        QVERIFY(r.actions->form()->widgets()->setValue("gen", "strength", 0.4).isEmpty());
        QVERIFY(r.actions->form()->widgets()->setValue("gen", "steps", 12).isEmpty());
        QVERIFY(r.actions->hasAdvancedChanges("test-advanced"));
        QVERIFY(r.actions->setChoice("test-advanced", "style", "Restyle"));
        QCOMPARE(r.actions->choiceOf("test-advanced", "style"), QStringLiteral("Restyle"));
        QVERIFY(!r.actions->setChoice("test-advanced", "style", "Wild"));    // not one of its words
        QVERIFY(!r.actions->setChoice("test-advanced", "steps", "Light"));   // not a choice input
        QFile file(r.app.dir.path() + "/state/canvas-actions.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject values = QJsonDocument::fromJson(file.readAll()).object().value("actions").toObject()
                                       .value("test-advanced").toObject().value("values").toObject();
        QCOMPARE(values.value("strength").toDouble(), 0.4);
        QCOMPARE(values.value("steps").toInt(), 12);
        QCOMPARE(values.value("style").toString(), QStringLiteral("Restyle"));
        // Another run of the program (a new object over the same file) opens with them.
        CanvasActions again(r.service.get(), &r.app.registry, &r.app.workflows);
        again.setRoots({CanvasActions::bundledRoot(), r.actionsDir});
        again.setSettingsPath(r.app.dir.path() + "/state/canvas-actions.json");
        rows = again.advanced("test-advanced");
        QCOMPARE(again.form()->inputPort("gen", "strength").value("literal").toDouble(), 0.4);
        QCOMPARE(rows.at(1).toMap().value("value").toString(), QStringLiteral("Restyle"));
        QCOMPARE(again.choiceOf("test-fill", "style"), QString()); // per action
        QVERIFY(!again.hasAdvancedChanges("test-fill"));
        // Generate uses them: the number the word stands for, the strength and the steps.
        QVERIFY(press(r, {{"action", "test-advanced"}}).value("ok").toBool());
        QTRY_COMPARE(r.jobs().size(), 1);
        QJsonObject params;
        r.onFake([&](FakeProvider &f) { params = f.submitted(f.jobs().at(0)).params; });
        QCOMPARE(params.value("strength").toDouble(), 0.4);
        QCOMPARE(params.value("steps").toInt(), 12);
        QCOMPARE(params.value("guidance").toDouble(), 9.0);
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        // Putting the value back to the action's own forgets it; Reset forgets the rest.
        r.actions->advanced("test-advanced");
        QVERIFY(r.actions->form()->widgets()->setValue("gen", "strength", 0.9).isEmpty());
        QVERIFY(r.actions->form()->widgets()->setValue("gen", "steps", 12).isEmpty());
        QVERIFY(r.actions->hasAdvancedChanges("test-advanced")); // steps and style are left
        r.actions->resetAdvanced("test-advanced");
        QVERIFY(!r.actions->hasAdvancedChanges("test-advanced"));
        QCOMPARE(r.actions->choiceOf("test-advanced", "style"), QStringLiteral("Default"));
        QCOMPARE(r.actions->form()->inputPort("gen", "strength").value("literal").toDouble(), 0.9);
        // A broken action, or an unknown one, has no rows.
        QVERIFY(r.actions->advanced("broken").isEmpty());
        QVERIFY(r.actions->advanced("nowhere").isEmpty());
    }

    // A switch of the block (spec 4.9) is a row of the Advanced popover that takes its stage out of the run's copy when it is off: here the
    // model's own node, so an off run never asks the provider for a job. It is remembered like a choice, and the action's own state forgets it.
    void aSwitchIsARowThatTakesItsStageOutOfTheRun() {
        Rig r;
        QByteArray json = QByteArray(kTestFill).replace(R"("format": 1)", R"("format": 3)").replace("Test fill", "Test switch")
            .replace(R"({"role": "seed", "targets": ["gen.seed"]}])",
                     R"({"role": "seed", "targets": ["gen.seed"]},
                        {"name": "model_pass", "label": "Redraw with the model", "section": "Model", "bypass": ["gen"], "off": "the selection is put back as it was"}])");
        r.addTemplate("lib-switch", json);
        QVERIFY2(!r.row("lib-switch").value("broken").toBool(), qPrintable(r.row("lib-switch").value("reason").toString()));
        const QVariantList rows = r.actions->advanced("lib-switch");
        QCOMPARE(rows.size(), 1);
        const QVariantMap row = rows.first().toMap();
        QCOMPARE(row.value("kind").toString(), QStringLiteral("switch"));
        QCOMPARE(row.value("key").toString(), QStringLiteral("model_pass"));
        QCOMPARE(row.value("section").toString(), QStringLiteral("Model"));
        QCOMPARE(row.value("value").toBool(), true);
        QCOMPARE(row.value("note").toString(), QStringLiteral("Off: the selection is put back as it was."));
        QVERIFY(r.actions->switchOf("lib-switch", "model_pass"));
        QVERIFY(!r.actions->setSwitch("lib-switch", "seed", false));   // not a switch
        QVERIFY(!r.actions->setChoice("lib-switch", "model_pass", "Off"));
        QVERIFY(r.actions->setSwitch("lib-switch", "model_pass", false));
        QVERIFY(!r.actions->switchOf("lib-switch", "model_pass"));
        QVERIFY(r.actions->hasAdvancedChanges("lib-switch"));
        QCOMPARE(r.actions->advanced("lib-switch").first().toMap().value("value").toBool(), false); // the popover reopens as it was left
        const int before = int(r.jobs().size());
        const QVariantMap started = press(r, {{"action", "lib-switch"}});
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(int(r.jobs().size()), before); // the model's node is bypassed: no job
        QCOMPARE(layers(head()), 2); // and the selection still landed as a layer
        // On is what the action has, so it forgets the value, and the run asks the provider again.
        QVERIFY(r.actions->setSwitch("lib-switch", "model_pass", true));
        QVERIFY(!r.actions->hasAdvancedChanges("lib-switch"));
        QVERIFY(press(r, {{"action", "lib-switch"}}).value("ok").toBool());
        QTRY_COMPARE(int(r.jobs().size()), before + 1);
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
    }

    // Count N (slice 4, design 5): one Generate is N runs of the same head and selection with their own seeds; the first
    // layer is shown, the rest land hidden, each named with its place.
    void countMakesNRunsOfOneGenerateAndTheRestLandHidden() {
        Rig r;
        QCOMPARE(r.actions->variations("test-fill"), 1);
        r.actions->setVariations("test-fill", 3);
        QCOMPARE(r.actions->variations("test-fill"), 3);
        r.actions->setVariations("test-fill", 9);
        QCOMPARE(r.actions->variations("test-fill"), CanvasActions::maxVariations);
        r.actions->setVariations("test-fill", 3);
        const QVariantMap started = press(r, {{"seed", 10}});
        QVERIFY2(started.value("ok").toBool(), qPrintable(r.actions->error()));
        QCOMPARE(started.value("runs").toStringList().size(), 3);
        QCOMPARE(r.actions->runTotal(), 3);
        QCOMPARE(r.actions->runNumber(), 1);
        for (int n = 0; n < 3; ++n) {
            QTRY_COMPARE(r.jobs().size(), n + 1);
            QTRY_COMPARE(r.actions->runNumber(), n + 1);
            QJsonObject params;
            r.onFake([&](FakeProvider &f) { params = f.submitted(f.jobs().at(n)).params; });
            QCOMPARE(params.value("seed").toInt(), 10 + n); // one fixed seed counts up
            r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(n), {{"image.png", png(64, 64, n == 0 ? Qt::red : Qt::green)}}); });
        }
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QString());
        const auto tree = store().tree(store().revision(m_canvas, head())->tree);
        QVERIFY(tree);
        QCOMPARE(tree->layers.size(), size_t(4)); // the base and three
        QStringList names;
        QList<bool> shown;
        for (size_t i = 1; i < tree->layers.size(); ++i) {
            names << tree->layers[i].name;
            shown << tree->layers[i].visible;
        }
        QCOMPARE(names, (QStringList{"a red umbrella (1 of 3)", "a red umbrella (2 of 3)", "a red umbrella (3 of 3)"}));
        QCOMPARE(shown, (QList<bool>{true, false, false}));
        QCOMPARE(r.actions->history("test-fill"), QStringList{"a red umbrella"}); // one Generate, one history entry
        // Random seeds differ; a request's count wins over the remembered one; an action with no seed makes one run.
        QVERIFY(press(r, {{"count", 2}}).value("ok").toBool());
        QCOMPARE(r.actions->runTotal(), 2);
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        QVERIFY(r.actions->runTotal() == 0);
    }

    // The live link (#315, design 16): a preview run stops before Canvas Write, so it lands nothing; a new change cancels the stale
    // run; Generate keeps the preview (the same seed, so the picture is the cached one) and the layer it lands is no new change.
    void aLivePreviewWritesNothingAndGenerateKeepsIt() {
        Rig r;
        r.actions->setLiveQuiet(20);
        connect(r.actions.get(), &CanvasActions::liveDue, this, [&] {
            QVariantMap request{{"action", "test-fill"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", m_prompt}, {"rect", rect(96, 96, 64, 64)}, {"live", true}};
            r.actions->generate(request);
        });
        const auto note = [&](bool ready = true) { r.actions->liveNote(m_canvas + "|" + head() + "|" + m_prompt, head(), ready); };
        m_prompt = "a red umbrella";
        r.actions->setLive(true);
        note();
        QTRY_VERIFY(r.actions->liveBusy());
        QVERIFY(!r.actions->busy()); // a preview is not a Generate: the bar still offers Generate
        QTRY_COMPARE(r.jobs().size(), 1);
        // The prompt changes while it runs: the stale run is cancelled and a new one starts once things are still.
        m_prompt = "a blue umbrella";
        note();
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->liveBusy());
        QCOMPARE(head(), m_head); // nothing landed
        QVERIFY(r.actions->live());
        // Generate keeps it: the same seed and prompt, so the sampler is a cache hit (no third job) and one layer lands.
        const QVariantMap kept = press(r, {{"prompt", m_prompt}});
        QVERIFY2(kept.value("ok").toBool(), qPrintable(kept.value("reason").toString()));
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.jobs().size(), 2);
        QVERIFY(head() != m_head);
        QCOMPARE(layers(head()), 2);
        // That layer's revision is its own: noting it starts no new preview.
        note();
        QTest::qWait(150);
        QVERIFY(!r.actions->liveBusy());
        QCOMPARE(r.jobs().size(), 2);
        // Not ready (the bar has no selection): nothing starts.
        m_prompt = "a green umbrella";
        note(false);
        QTest::qWait(150);
        QCOMPARE(r.jobs().size(), 2);
    }

    void cancelEndsEveryRunOfACountAndAFailureEndsTheRest() {
        Rig r;
        QSignalSpy finished(r.actions.get(), &CanvasActions::finished);
        QVERIFY(press(r, {{"count", 3}}).value("ok").toBool());
        QTRY_COMPARE(r.jobs().size(), 1);
        r.actions->cancel();
        QTRY_COMPARE(finished.size(), 3);
        for (const QList<QVariant> &signal : finished)
            QCOMPARE(signal.at(1).toString(), QStringLiteral("cancelled"));
        QVERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QString());
        QCOMPARE(head(), m_head);
        // A run that fails ends the others; the one error stays.
        finished.clear();
        QVERIFY(press(r, {{"count", 2}}).value("ok").toBool());
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.fail(f.jobs().at(1), makeError("out_of_memory", "CUDA out of memory.")); });
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QStringLiteral("Not enough GPU memory. Try a smaller selection."));
        QCOMPARE(head(), m_head);
    }

    void aFailedRunSaysItInPlainWords() {
        Rig r;
        QVERIFY(press(r).value("ok").toBool());
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.fail(f.jobs().at(0), makeError("out_of_memory", "CUDA out of memory: tried to allocate 2 GiB.")); });
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QStringLiteral("Not enough GPU memory. Try a smaller selection."));
        QCOMPARE(r.actions->errorCode(), QStringLiteral("out_of_memory"));
        QCOMPARE(head(), m_head);
        QVERIFY(r.actions->notice().isEmpty()); // nothing grew, so nothing is taken back
        QCOMPARE(CanvasActions::plainWords(makeError("mask_empty", "x"), "Fill"), QStringLiteral("The selection is empty. Draw one, then Generate."));
        QCOMPARE(CanvasActions::plainWords(makeError("capability_unavailable", "x"), "Generative fill"),
                 QStringLiteral("No model on this computer can run Generative fill."));
    }

    void whatCannotRunIsRefusedBeforeAnythingIsQueued() {
        Rig r;
        QCOMPARE(press(r, {{"rect", QVariantMap()}}).value("reason").toString(), QStringLiteral("Select an area first."));
        QCOMPARE(press(r, {{"rect", rect(10, 10, 4, 4)}}).value("reason").toString(), QStringLiteral("The selection is empty. Draw one, then Generate."));
        QCOMPARE(r.actions->errorCode(), QStringLiteral("mask_empty"));
        QCOMPARE(press(r, {{"prompt", ""}}).value("reason").toString(), QStringLiteral("Type what to put in the selection, then Generate."));
        // Auto: the router picks Generative fill for a selection and a prompt; with no prompt it would be Remove.
        QCOMPARE(r.actions->route(m_canvas, head(), rect(96, 96, 64, 64), true).value("action").toString(), QStringLiteral("generative-fill"));
        QCOMPARE(press(r, {{"action", "auto"}, {"prompt", ""}}).value("reason").toString(), QStringLiteral("Type what to put in the selection, then Generate."));
        QCOMPARE(press(r, {{"action", "auto"}, {"rect", QVariantMap()}, {"prompt", ""}}).value("reason").toString(),
                 QStringLiteral("Select an area first, or type what to change in the whole picture."));
        QCOMPARE(r.jobs().size(), 0);
        QVERIFY(!r.actions->busy());
    }

    // Slice 6, an action that works on the current layer (a layer role, optional selection, Write onto): here with a built-in stand-in
    // for the pack's Remove Background Mask (the red channel of the layer as the mask). One press with nothing selected puts a layer
    // mask on that layer, adds no layer, is one revision Undo takes back, and a locked layer refuses it in words.
    void anActionOnTheCurrentLayerPutsItsMaskOnItWithNothingSelected() {
        Rig r;
        r.addTemplate("lib-cut", kCutAction, "Cut");
        QCOMPARE(r.row("lib-cut").value("broken").toBool(), false);
        QCOMPARE(r.row("lib-cut").value("hasLayer").toBool(), true);
        QCOMPARE(r.row("lib-cut").value("packMissing").toBool(), false);
        QVariantMap request{{"action", "lib-cut"}, {"canvas", m_canvas}, {"revision", head()}};
        // No current layer: said in words, nothing queued.
        QCOMPARE(r.actions->generate(request).value("reason").toString(), QStringLiteral("Select a layer first: click one in the Layers panel."));
        request.insert("currentLayer", "Base");
        QVERIFY2(r.actions->generate(request).value("ok").toBool(), qPrintable(r.actions->error()));
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QString());
        QVERIFY(head() != m_head);
        QCOMPARE(layers(head()), 1); // no layer was added
        const auto tree = store().tree(store().revision(m_canvas, head())->tree);
        QVERIFY(tree->layers.front().hasMask);
        QCOMPARE(store().revision(m_canvas, head())->parent, m_head); // one revision
        QVERIFY(store().undo(m_canvas, head())->moved);
        QCOMPARE(head(), m_head);
        // A locked layer refuses its mask, and nothing changes.
        canvas::LayerEdit lock;
        lock.op = canvas::LayerOp::Lock;
        lock.layers = {0};
        lock.flag = true;
        QVERIFY(store().editLayers(m_canvas, m_head, lock, "test")->move.moved);
        const QString locked = head();
        request.insert("revision", locked);
        QVERIFY(r.actions->generate(request).value("ok").toBool());
        QTRY_VERIFY(!r.actions->busy());
        QVERIFY2(r.actions->error().contains("locked"), qPrintable(r.actions->error()));
        QCOMPARE(head(), locked);
    }

    // Slice 8, Upscale: the result is a NEW canvas (Canvas New), the source stays as it was. The plain Lanczos template runs for real
    // here (no model, CPU): a 256 px canvas at 2x is a 512 px canvas of its own, named Upscaled, announced by canvasMade; a selection
    // given with the press is not read; the source's head and layers do not move. The model template without its model is the
    // Download offer (model_missing), not a crash, and queues nothing.
    void upscaleMakesANewCanvasAndLeavesTheSourceAsItWas() {
        Rig r;
        r.addRepositoryTemplate("upscale-no-model");
        QCOMPARE(r.row("upscale-no-model").value("broken").toBool(), false);
        QCOMPARE(r.row("upscale-no-model").value("selection").toString(), QStringLiteral("none"));
        QSignalSpy made(r.actions.get(), &CanvasActions::canvasMade);
        const QVariantMap started = r.actions->generate({{"action", "upscale-no-model"}, {"canvas", m_canvas}, {"revision", head()}, {"rect", rect(96, 96, 64, 64)}});
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QString());
        QCOMPARE(made.size(), 1);
        QCOMPARE(made.first().at(0).toString(), m_canvas);
        const QString id = made.first().at(1).toString();
        QVERIFY(id != m_canvas);
        const auto info = store().info(id);
        QCOMPARE(info->name, QStringLiteral("Upscaled"));
        const auto tree = store().loadTree(id, info->head);
        QCOMPARE(tree->width, 512); // the default Scale is 2x, of the whole 256 px picture, not of the 64 px selection
        QCOMPARE(tree->height, 512);
        QCOMPARE(head(), m_head);
        QCOMPARE(layers(head()), 1);
        // 4x by the Advanced choice.
        QVERIFY(r.actions->setChoice("upscale-no-model", "scale", "4x"));
        QVERIFY(r.actions->generate({{"action", "upscale-no-model"}, {"canvas", m_canvas}, {"revision", head()}}).value("ok").toBool());
        QTRY_COMPARE(made.size(), 2);
        QCOMPARE(store().loadTree(made.last().at(1).toString(), store().info(made.last().at(1).toString())->head)->width, 1024);
        QCOMPARE(store().info(made.last().at(1).toString())->name, QStringLiteral("Upscaled 2"));
    }

    void upscaleWithoutItsModelIsTheDownloadOfferAndQueuesNothing() {
        Rig r;
        r.addRepositoryTemplate("upscale");
        QSignalSpy made(r.actions.get(), &CanvasActions::canvasMade);
        const QVariantMap refused = r.actions->generate({{"action", "upscale"}, {"canvas", m_canvas}, {"revision", head()}});
        QVERIFY(!refused.value("ok").toBool());
        QCOMPARE(r.actions->errorCode(), QStringLiteral("model_missing"));
        QCOMPARE(r.actions->errorAction(), QStringLiteral("upscale"));
        QCOMPARE(r.jobs().size(), 0);
        QVERIFY(made.isEmpty());
    }

    // A pack is a hard requirement of an action whose node it holds: without it the action is listed with the offer to install it (never
    // broken, never a crash), Generate says so before anything is queued, and installing asks the window (the person agrees there).
    // The other actions are not touched. The repository's Remove background uses the built-in node (fugue-workflows#104) and needs none.
    void aMissingPackIsAnOfferToInstallItAndTheOtherActionsStayUsable() {
        Rig r;
        r.addPackTemplate();
        r.addRepositoryTemplate("remove-background-action");
        const QVariantMap row = r.row("pack-action");
        QVERIFY(!row.isEmpty());
        QCOMPARE(row.value("broken").toBool(), false);
        QCOMPARE(row.value("packMissing").toBool(), true);
        QCOMPARE(row.value("packText").toString(), QStringLiteral("Needs the Remove Background pack"));
        QCOMPARE(row.value("packInstallable").toBool(), true);
        QCOMPARE(r.row("remove-background-action").value("broken").toBool(), false);
        QCOMPARE(r.row("remove-background-action").value("packMissing").toBool(), false);
        QCOMPARE(r.row("generative-fill").value("packMissing").toBool(), false);
        QCOMPARE(r.row("test-fill").value("broken").toBool(), false);
        const QVariantMap refused = r.actions->generate({{"action", "pack-action"}, {"canvas", m_canvas}, {"revision", head()}, {"currentLayer", "Base"}});
        QVERIFY(!refused.value("ok").toBool());
        QVERIFY2(refused.value("reason").toString().contains("needs the Remove Background pack"), qPrintable(refused.value("reason").toString()));
        QCOMPARE(r.actions->errorCode(), QStringLiteral("pack_missing"));
        QCOMPARE(r.actions->errorAction(), QStringLiteral("pack-action"));
        QVERIFY(!r.actions->busy());
        QCOMPARE(r.jobs().size(), 0);
        // Install asks the window with the pack the template carries; nothing is installed here.
        QSignalSpy asked(&r.app.workflows, &Workflows::packInstallRequested);
        QVERIFY(r.actions->installPack("pack-action"));
        QCOMPARE(asked.size(), 1);
        QVERIFY(asked.first().at(0).toString().endsWith("/pack-action/packs/io.github.bmaltais.fugue-remove-background"));
        QVERIFY(!r.actions->installPack("test-fill")); // nothing to install
        QVERIFY(!r.actions->installPack("remove-background-action"));
        QVERIFY(!r.actions->batchAction("pack-action").ok());
    }

    // Design decision 5: the same prompt, seed, selection and head after an undo is a cache hit to the end, Write
    // included; the runner places the revision it landed again, so Generate always shows a result.
    void aFullyCachedWriteAfterAnUndoIsPlacedAgain() {
        Rig r;
        pressAndFinish(r, {{"seed", 7}});
        const QString landed = head();
        QVERIFY(landed != m_head);
        QVERIFY(store().undo(m_canvas, landed)->moved);
        QCOMPARE(head(), m_head);
        QSignalSpy finished(r.actions.get(), &CanvasActions::finished);
        QVERIFY(press(r, {{"seed", 7}}).value("ok").toBool());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.jobs().size(), 1); // nothing ran again
        QCOMPARE(head(), landed);     // the layer is back
        QCOMPARE(r.actions->error(), QString());
        // Read from the same revision again while the layer is still there (what slice 4's "generate again" pins): the
        // cache is right, and the bar says why nothing new came.
        QVERIFY(press(r, {{"seed", 7}, {"revision", m_head}}).value("ok").toBool());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(head(), landed);
        QVERIFY2(r.actions->notice().startsWith("Same prompt, seed and selection as “a red umbrella”"), qPrintable(r.actions->notice()));
        // Another seed is a new layer.
        pressAndFinish(r, {{"seed", 8}});
        QCOMPARE(layers(head()), 3);
    }

    // A Quick Mask selection goes in by its hash (Region 1.2), with its bounds as the rectangle.
    void aQuickMaskSelectionIsStoredByContentAndRuns() {
        Rig r;
        MaskLayer selection;
        selection.setImageSize(QSize(256, 256));
        QVERIFY(!r.actions->storeSelection(&selection).value("ok").toBool()); // nothing painted
        selection.fillRect(100, 110, 40, 40, false); // square, as the fake answers
        const QVariantMap stored = r.actions->storeSelection(&selection);
        QVERIFY2(stored.value("ok").toBool(), qPrintable(stored.value("reason").toString()));
        QVERIFY(stored.value("hash").toString().startsWith("sha256:"));
        QCOMPARE(stored.value("width").toInt(), 40);
        QVERIFY(store().selection(stored.value("hash").toString()));
        pressAndFinish(r, {{"selection", stored.value("hash")}, {"rect", rect(100, 110, 40, 40)}});
        QCOMPARE(r.actions->error(), QString());
        QCOMPARE(layers(head()), 2);
    }

    // A select action (#238) makes a selection, not a picture: no preview, no folder (nor in its list), one at a time, never Auto's pick.
    void aSelectActionRefusesWhatOnlyAPictureCanDo() {
        Rig r;
        r.addTemplate("select-red", kSelectAction);
        QCOMPARE(r.row("select-red").value("makesSelection").toBool(), true);
        QCOMPARE(r.row("test-fill").value("makesSelection").toBool(), false);
        CanvasBatch batch(r.service.get(), r.actions.get());
        for (const QVariant &row : batch.actions())
            QVERIFY(row.toMap().value("id") != "select-red");
        QVERIFY(r.actions->batchAction("select-red").error().message.contains("makes a selection, so it cannot run over a folder"));
        QVERIFY(press(r, {{"action", "select-red"}, {"live", true}}).value("reason").toString().contains("no picture to preview"));
        QVERIFY(press(r, {{"action", "select-red"}, {"count", 2}}).value("reason").toString().contains("Set Count to 1"));
        r.actions->setVariations("select-red", 3); // a Count remembered for it is not used
        QCOMPARE(r.actions->variations("select-red"), 1);
        QVERIFY(!r.actions->busy());
        QCOMPARE(head(), m_head);
        // Auto: a library's select action under a bundled id is not picked, and nothing runs.
        r.addTemplate("generative-fill", kSelectAction);
        QCOMPARE(r.actions->route(m_canvas, head(), rect(96, 96, 64, 64), true).value("action").toString(), QString());
        const QVariantMap automatic = press(r, {{"action", "auto"}});
        QVERIFY(!automatic.value("ok").toBool());
        QVERIFY2(automatic.value("reason").toString().startsWith("Auto found no action"), qPrintable(automatic.value("reason").toString()));
        QVERIFY(!r.actions->busy());
    }

    // Select by words looks in the area it is given and in the whole picture when it is given none (#238 slice 2): the Region gets the
    // rectangle and the stored selection, nothing of the router's, and keeps the workflow's own padding and scale.
    void aSelectActionWithAnOptionalAreaLooksOnlyThereAndKeepsItsOwnPadding() {
        Rig r;
        r.addTemplate("select-words", QByteArray(selectByModel("Select by words", true, "optional")).replace(R"("padding": 0, "scale": 1)", R"("padding": 40, "scale": 1)"));
        QCOMPARE(r.row("select-words").value("selection").toString(), QStringLiteral("optional"));
        MaskPaint paint(256, 256);
        paint.fillRect(100, 110, 40, 30);
        const QString hash = store().storeSelection(paint).value();
        const auto regionOf = [&](const QVariantMap &area) {
            QVariantMap request{{"action", "select-words"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "mug"}};
            for (auto it = area.begin(); it != area.end(); ++it)
                request.insert(it.key(), it.value());
            const QVariantMap started = r.actions->generate(request);
            if (!started.value("ok").toBool())
                qWarning("%s", qPrintable(started.value("reason").toString()));
            QFile workflow(r.app.dir.path() + "/runs/" + started.value("run").toString() + "/workflow.json");
            if (!QTest::qWaitFor([&] { return workflow.exists(); }, 5000) || !workflow.open(QIODevice::ReadOnly))
                return QJsonObject();
            const QJsonObject inputs = QJsonDocument::fromJson(workflow.readAll()).object().value("graph").toObject()
                                           .value("nodes").toObject().value("region").toObject().value("inputs").toObject();
            r.actions->cancel();
            return QTest::qWaitFor([&] { return !r.actions->busy(); }, 5000) ? inputs : QJsonObject();
        };
        // A rectangle: its place, the workflow's padding and scale (the router would have said 64 and more).
        const QJsonObject inRect = regionOf({{"rect", rect(96, 96, 64, 64)}});
        QCOMPARE(inRect.value("x").toInt(), 96);
        QCOMPARE(inRect.value("width").toInt(), 64);
        QCOMPARE(inRect.value("padding").toInt(), 40);
        QCOMPARE(inRect.value("scale").toDouble(), 1.0);
        QVERIFY(!inRect.contains("selection"));
        // A painted selection: its hash and bounds.
        const QJsonObject inSelection = regionOf({{"rect", rect(100, 110, 40, 30)}, {"selection", hash}});
        QCOMPARE(inSelection.value("selection").toString(), hash);
        QCOMPARE(inSelection.value("y").toInt(), 110);
        QCOMPARE(inSelection.value("padding").toInt(), 40);
        // Neither: the whole picture, the Region as the workflow has it.
        const QJsonObject whole = regionOf({});
        QCOMPARE(whole.value("width").toInt(), 0);
        QCOMPARE(whole.value("height").toInt(), 0);
        QVERIFY(!whole.contains("selection"));
        QCOMPARE(whole.value("padding").toInt(), 40);
        QVERIFY(!r.actions->busy());
        // An area outside the picture is nothing, as for a picture.
        QCOMPARE(r.actions->generate({{"action", "select-words"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "mug"}, {"rect", rect(1000, 1000, 10, 10)}})
                     .value("reason").toString(), QStringLiteral("The selection is empty. Draw one, then Generate."));
    }

    // The Select menu runs only an action that makes a selection, whatever a library puts under the id, and says why not.
    void theSelectMenuTakesOnlyAnActionThatMakesASelection() {
        Rig r;
        QVERIFY(r.actions->whyNotSelect("select-subject", false).contains("template this Fugue does not have yet"));
        r.addTemplate("select-subject", kTestFill); // it has a prompt, and ends in Canvas Write
        QVERIFY(r.actions->whyNotSelect("select-subject", false).contains("makes a picture, not a selection"));
        r.addTemplate("select-words", selectByModel("Select by words", false));
        QCOMPARE(r.actions->whyNotSelect("select-words", false), QString());
        QVERIFY(r.actions->whyNotSelect("select-words", true).contains("takes no words"));
        r.addTemplate("select-words", selectByModel("Select by words", true));
        QCOMPARE(r.actions->whyNotSelect("select-words", true), QString());
        r.addTemplate("select-subject", QByteArray(kSelectAction).replace(R"("format": 1)", R"("format": 9)"));
        QCOMPARE(r.actions->whyNotSelect("select-subject", false), QStringLiteral("Needs a newer Fugue."));
    }

    // The licences of a download: by the model's hash, so a pack's catalog that names the same file says nothing; two entries of one hash are
    // both shown; a long one is cut. Fugue's own catalog lists this model (Remove Background runs as a built-in node), so it always has its
    // licence, with what it asks, and the pack entries below add to it.
    void theLicencesOfADownloadAreThoseOfTheHash() {
        Rig r;
        r.addRepositoryTemplate("remove-background-action");
        const QString hash = QStringLiteral("5600024376f572a557870a5eb0afb1e5961636bef4e1e22132025467d0f03333");
        const auto list = [&](const QString &pack, const QString &id, const QString &sha, const QString &license) {
            const QString folder = dataDir() + "/packs/" + pack + "/catalog";
            QDir().mkpath(folder);
            const QJsonObject model{{"id", id}, {"resource", "io.github.bmaltais.fugue-remove-background/birefnet-model"}, {"title", "t"},
                                    {"file", "BiRefNet-general-bb_swin_v1_tiny-epoch_232.onnx"}, {"url", "https://example.org/a.onnx"},
                                    {"size", 10}, {"sha256", sha}, {"license", license}};
            writeFile(folder + "/a.json", QJsonDocument(QJsonObject{{"catalog", 1}, {"models", QJsonArray{model}}}).toJson());
        };
        QCOMPARE(r.actions->downloadLicense("remove-background-action"), QStringLiteral("License: MIT, credit the author.")); // the name only changes nothing
        list("aaa", "other", QString(64, 'b'), "Public domain"); // the name only
        QCOMPARE(r.actions->downloadLicense("remove-background-action"), QStringLiteral("License: MIT, credit the author.")); // the name only changes nothing
        list("bbb", "real", hash, "MIT");
        QCOMPARE(r.actions->downloadLicense("remove-background-action"), QStringLiteral("License: MIT, credit the author; MIT."));
        list("aab", "claims", hash, "Do\nanything " + QString(300, 'x'));
        QString sentence = r.actions->downloadLicense("remove-background-action");
        QVERIFY(sentence.startsWith("License: ") && sentence.endsWith('.'));
        const QStringList both = sentence.mid(9, sentence.size() - 10).split("; ");
        QCOMPARE(both.size(), 3);
        QVERIFY(both.contains("MIT"));
        QVERIFY(both.contains("MIT, credit the author"));
        const auto cut = std::find_if(both.begin(), both.end(), [](const QString &one) { return one.startsWith("Do anything xxx"); });
        QVERIFY(cut != both.end());
        QCOMPARE(cut->size(), 80);
        // What the licence asks is never cut: one of Fugue's own, with a long name.
        const ModelCatalog catalog = ModelCatalog::load();
        const CatalogModel *krea = catalog.find("krea2-identity-edit-v2-r128");
        QVERIFY(krea);
        QCOMPARE(r.app.workflows.licensesToDownload({krea->handle()}), krea->license + ", not for commercial use");
    }

    // "Use my file" (spec 2.5): an action whose model is not here, with the same weights in another file, offers no download, says the file,
    // and the run has it. The file's hash is read off the window's thread when Generate is pressed: the run waits for it, and Cancel ends it.
    void anActionUsesTheFilesOnDiskByItself() {
        Rig r;
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "diffusion_models/flux-2-klein-4b.safetensors", 1);
        writeModel(folder + "text_encoders/qwen_3_4b.safetensors", 2);
        r.addTemplate("model-fill", kModelFill);
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 0);
        QCOMPARE(r.row("model-fill").value("download").toString(), QString());
        QCOMPARE(r.row("model-fill").value("onDisk").toString(),
                 QStringLiteral("Using flux-2-klein-4b.safetensors (same model, full-precision), qwen_3_4b.safetensors (same model, full-precision) from your disk."));
        QCOMPARE(r.actions->downloadLicense("model-fill"), QString());
        const auto runModels = [&](const QString &run) {
            QFile workflow(r.app.dir.path() + "/runs/" + run + "/workflow.json");
            return workflow.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(workflow.readAll()).object().value("graph").toObject().value("nodes").toObject()
                                                            .value("models").toObject().value("inputs").toObject() : QJsonObject();
        };
        const QVariantMap started = press(r, {{"action", "model-fill"}});
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QVERIFY(r.actions->busy());
        QCOMPARE(r.actions->reading(), QStringLiteral("Waiting to read flux-2-klein-4b.safetensors…")); // the disk's turn, not a 0% that stands
        QStringList said;
        connect(r.actions.get(), &CanvasActions::readingChanged, this, [&] { said << r.actions->reading(); });
        QTRY_COMPARE(r.jobs().size(), 1);
        QVERIFY2(said.contains("Reading flux-2-klein-4b.safetensors… 100%"), qPrintable(said.join('|')));
        disconnect(r.actions.get(), &CanvasActions::readingChanged, this, nullptr);
        QCOMPARE(r.actions->reading(), QString());
        const QJsonObject models = runModels(started.value("run").toString());
        QCOMPARE(models.value("diffusion_model").toObject().value("name").toString(), QStringLiteral("flux-2-klein-4b.safetensors"));
        QCOMPARE(models.value("diffusion_model").toObject().value("hash").toString(), sha256File(folder + "diffusion_models/flux-2-klein-4b.safetensors"));
        QCOMPARE(models.value("text_encoder").toObject().value("hash").toString(), sha256File(folder + "text_encoders/qwen_3_4b.safetensors"));
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(layers(head()), 2);
        // The hashes are remembered: the next run starts at once.
        const QVariantMap again = press(r, {{"action", "model-fill"}, {"prompt", "a hat"}});
        QCOMPARE(r.actions->reading(), QString());
        QTRY_COMPARE(r.jobs().size(), 2);
        QCOMPARE(runModels(again.value("run").toString()).value("diffusion_model").toObject().value("name").toString(), QStringLiteral("flux-2-klein-4b.safetensors"));
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        // A folder of pictures has them too, and the action's file is never written.
        canvas::BatchSpec spec;
        const auto batch = r.actions->batchAction("model-fill");
        QVERIFY2(batch, qPrintable(batch ? QString() : batch.error().message));
        spec.action = *batch;
        spec.prompt = "x";
        writeFile(m_dir.filePath("p.png"), png(64, 64));
        canvas::CanvasStore batchStore = canvas::CanvasStore::forSession();
        const auto prepared = canvas::batchPrepare(spec, m_dir.filePath("p.png"), batchStore);
        QVERIFY(prepared);
        QCOMPARE(prepared->bound.graph.nodes.value("models").inputs.value("text_encoder").handle().value("name").toString(), QStringLiteral("qwen_3_4b.safetensors"));
        canvas::batchDiscard(spec, *prepared, batchStore);
        // Also when the block gives the model input a default, which the binding writes over the node.
        r.addTemplate("model-default", QByteArray(kModelFill).replace(R"({"role": "seed", "targets": ["gen.seed"]}])",
            R"({"role": "seed", "targets": ["gen.seed"]}, {"role": "model", "targets": ["models.diffusion_model"], "section": "Advanced",
                "default": {"resource": "fugue/diffusion-model", "name": "flux-2-klein-4b-fp8.safetensors", "hash": ")" + kKlein.toUtf8() + R"("}}])"));
        QCOMPARE(r.row("model-default").value("broken").toBool(), false);
        const auto defaulted = r.actions->batchAction("model-default");
        QVERIFY2(defaulted, qPrintable(defaulted ? QString() : defaulted.error().message));
        spec.action = *defaulted;
        const auto again2 = canvas::batchPrepare(spec, m_dir.filePath("p.png"), batchStore);
        QVERIFY(again2);
        QCOMPARE(again2->bound.graph.nodes.value("models").inputs.value("diffusion_model").handle().value("name").toString(), QStringLiteral("flux-2-klein-4b.safetensors"));
        canvas::batchDiscard(spec, *again2, batchStore);
        // A file of the workflow's own name and another size is another source of the model: the bar says so before Generate.
        writeModel(folder + "diffusion_models/flux-2-klein-4b-fp8.safetensors", 3);
        r.actions->refresh();
        QVERIFY(r.row("model-fill").value("onDisk").toString().startsWith("Using flux-2-klein-4b-fp8.safetensors (same model, fp8, from another source)"));
        const QVariantMap named = press(r, {{"action", "model-fill"}, {"prompt", "a boat"}, {"count", 2}});
        QVERIFY2(r.actions->reading().contains("flux-2-klein-4b-fp8.safetensors"), qPrintable(r.actions->reading()));
        QTRY_COMPARE(r.jobs().size(), 3);
        for (const QString &run : named.value("runs").toStringList()) {
            QTRY_COMPARE(runModels(run).value("diffusion_model").toObject().value("hash").toString(), sha256File(folder + "diffusion_models/flux-2-klein-4b-fp8.safetensors"));
            QCOMPARE(runModels(run).value("text_encoder").toObject().value("name").toString(), QStringLiteral("qwen_3_4b.safetensors"));
        }
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        QFile::remove(folder + "diffusion_models/flux-2-klein-4b-fp8.safetensors");
        // Cancelled while its file is read: nothing is queued, and the bar is free.
        QFile::remove(FileHashes::defaultPath());
        writeModel(folder + "diffusion_models/flux-2-klein-4b.safetensors", 7);
        QSignalSpy finished(r.actions.get(), &CanvasActions::finished);
        QVERIFY(press(r, {{"action", "model-fill"}, {"prompt", "a cat"}}).value("ok").toBool());
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("cancelled"));
        QTest::qWait(100); // the read ends: no run comes of it
        QCOMPARE(r.jobs().size(), 3);
        QCOMPARE(r.actions->error(), QString());
    }

    // A file the workflow names, never read and with no size recorded, is here until it is read: one that cannot be read is said, and then it is a
    // download, as any missing model (spec 2.5). The one that can be read and is another source stands in, and the bar says so.
    void aFileOfTheNameIsReadBeforeTheRunAndOneThatCannotBeIsADownload() {
        Rig r;
        const QString file = dataDir() + "/models/diffusion_models/flux-2-klein-4b-fp8.safetensors";
        writeModel(file);
        writeModel(dataDir() + "/models/text_encoders/qwen_3_4b.safetensors");
        r.addTemplate("model-fill", QByteArray(kModelFill).replace(R"(, "size": 4070624520)", ""));
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 0);
        QVERIFY(QFile::setPermissions(file, {}));
        QVERIFY(press(r, {{"action", "model-fill"}}).value("ok").toBool());
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QStringLiteral("Could not read flux-2-klein-4b-fp8.safetensors, so it is not used."));
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 1);
        QCOMPARE(r.row("model-fill").value("download").toString(), QStringLiteral("Download 1 models"));
        QVERIFY(QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner));
        Rig other; // a window that has not failed on it
        other.addTemplate("model-fill", QByteArray(kModelFill).replace(R"(, "size": 4070624520)", ""));
        const QVariantMap started = press(other, {{"action", "model-fill"}});
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QTRY_COMPARE(other.jobs().size(), 1);
        QVERIFY(other.row("model-fill").value("onDisk").toString().startsWith("Using flux-2-klein-4b-fp8.safetensors (same model, fp8, from another source)"));
        other.actions->cancel();
        QTRY_VERIFY(!other.actions->busy());
    }

    // The PhotoCraft panel (#847) asks the task bar's own question of the same list: what the fill lacks, its size, and what is broken.
    void thePhotoCraftPanelReadsTheModelsOfAnActionFromTheSameList() {
        Rig r;
        ModelsReadiness lacking = readinessOfAction(*r.actions, "generative-fill");
        QCOMPARE(lacking.kind, ModelsReadiness::Kind::Missing);
        QCOMPARE(lacking.missing, 3);
        QVERIFY(!lacking.size.isEmpty());
        QVERIFY(lacking.canFetch); // Get ready is the bar's Download
        QCOMPARE(readinessOfAction(*r.actions, "test-fill").kind, ModelsReadiness::Kind::Ready);
        const ModelsReadiness broken = readinessOfAction(*r.actions, "broken");
        QCOMPARE(broken.kind, ModelsReadiness::Kind::Broken);
        QVERIFY(broken.reason.contains("has no node nowhere"));
        QCOMPARE(readinessOfAction(*r.actions, "no-such-action").kind, ModelsReadiness::Kind::Broken);
    }

    // The model-fill action with a Model input in its block, as Fill's, Expand's and Create's templates have.
    static QByteArray modelFillWithModelInput() {
        return QByteArray(kModelFill).replace(R"({"role": "seed", "targets": ["gen.seed"]}])",
                                              R"({"role": "seed", "targets": ["gen.seed"]}, {"role": "model", "targets": ["models.diffusion_model"], "section": "Advanced"}])");
    }
    // A catalog of the person's own (dataDir()/catalog): the Klein 4B in Q8 and the 9B in Q8, neither on this computer.
    static void writeKleinCatalog() {
        const auto entry = [](const QString &id, const QString &title, const QString &file, char digit, const QString &license) {
            return QStringLiteral(R"({"id": "%1", "resource": "fugue/diffusion-model", "title": "%2", "file": "%3", "url": "https:@@example.org/%3",
                "size": 4300644928, "sha256": "%4", "license": "%5"})").arg(id, title, file, QString(64, QLatin1Char(digit)), license).replace("@@", "//");
        };
        QDir().mkpath(dataDir() + "/catalog");
        writeFile(dataDir() + "/catalog/klein.json",
                  (QStringLiteral(R"({"catalog": 1, "models": [)") + entry("klein-4b-q8", "FLUX.2 Klein 4B (Q8_0)", "flux-2-klein-4b-Q8_0.gguf", 'a', "Apache-2.0") + ","
                   + entry("klein-9b-q8", "FLUX.2 Klein 9B (Q8_0)", "flux-2-klein-9b-Q8_0.gguf", 'b', "Other") + "]}").toUtf8());
    }

    // The PhotoCraft panel's Model chooser (#847): the action's own model, the files of its family that are here, the catalog's of that family
    // that are not. A model of another family needs another text encoder: it is not offered, nor a base model for an action whose own model is
    // distilled (its few steps and guidance 1 would give a base model poor results). Nothing is offered for an action with no Model.
    void theModelChoicesAreTheFamilyOfTheActionsOwnModelHereAndInTheCatalog() {
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "diffusion_models/flux-2-klein-4b-fp8.safetensors", 1);
        writeModel(folder + "diffusion_models/flux-2-klein-4b-Q4_K_M.gguf", 2);
        writeModel(folder + "diffusion_models/flux-2-klein-9b-Q8_0.gguf", 3); // another family
        writeModel(folder + "diffusion_models/my-merge.safetensors", 4);      // no family the table names
        writeModel(folder + "diffusion_models/flux-2-klein-base-4b-fp8.safetensors", 5); // the base of a distilled action: not offered
        writeKleinCatalog();
        // A file that is here and that the catalog lists is called by the catalog's name; its file name is the row's `file` (the tooltip).
        const QJsonObject q4{{"id", "klein-4b-q4"}, {"resource", "fugue/diffusion-model"}, {"title", "FLUX.2 Klein 4B (Q4_K_M)"},
                             {"file", "flux-2-klein-4b-Q4_K_M.gguf"}, {"url", "https://example.org/q4"}, {"size", 2},
                             {"sha256", QString(64, QLatin1Char('c'))}, {"license", "Apache-2.0"}};
        writeFile(dataDir() + "/catalog/q4.json", QJsonDocument(QJsonObject{{"catalog", 1}, {"models", QJsonArray{q4}}}).toJson());
        Rig r;
        r.addTemplate("model-fill", modelFillWithModelInput());
        r.addTemplate("plain-fill", kModelFill);
        const QVariantList rows = r.actions->modelChoices("model-fill");
        QStringList values;
        for (const QVariant &row : rows)
            values << row.toMap().value("value").toString();
        QCOMPARE(values, (QStringList{"", "flux-2-klein-4b-Q4_K_M.gguf", "flux-2-klein-4b-Q8_0.gguf"}));
        const QVariantMap own = rows.at(0).toMap();
        QVERIFY(own.value("own").toBool() && own.value("here").toBool());
        QCOMPARE(own.value("title").toString(), QStringLiteral("flux-2-klein-4b-fp8"));
        const QVariantMap here = rows.at(1).toMap();
        QVERIFY(here.value("here").toBool() && !here.value("own").toBool());
        QCOMPARE(here.value("title").toString(), QStringLiteral("FLUX.2 Klein 4B (Q4_K_M)"));
        QCOMPARE(here.value("file").toString(), QStringLiteral("flux-2-klein-4b-Q4_K_M.gguf"));
        QVERIFY(here.value("size").toLongLong() > 0);
        const QVariantMap download = rows.at(2).toMap();
        QVERIFY(!download.value("here").toBool());
        QCOMPARE(download.value("title").toString(), QStringLiteral("FLUX.2 Klein 4B (Q8_0)"));
        QCOMPARE(download.value("size").toLongLong(), Q_INT64_C(4300644928));
        QCOMPARE(download.value("note").toString(), QStringLiteral("Apache-2.0"));
        QCOMPARE(r.actions->modelChoices("plain-fill"), QVariantList()); // no Model in its block
        QCOMPARE(r.actions->modelChoices("no-such-action"), QVariantList());
    }

    // What the panel says of an action with a model chosen: a file that is here needs nothing (not even the action's own model), a catalog model
    // that is not here is the one download, with its size and licence. What the task bar's Advanced remembers is not read: a command line runs the
    // action's own.
    void theModelsOfAnActionAreThoseOfTheModelChosenAsACommandLineRunsIt() {
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "text_encoders/qwen_3_4b.safetensors", 1); // the same model as the workflow's, from another source (a stand-in)
        writeModel(folder + "diffusion_models/flux-2-klein-4b-Q4_K_M.gguf", 2);
        writeKleinCatalog();
        Rig r;
        r.addTemplate("model-fill", modelFillWithModelInput());
        // Its own model (fp8) is not here: one model missing, the download the workflow's, and the one on disk is a stand-in at most.
        QCOMPARE(r.actions->missingWithModel("model-fill", "").value("missing").toInt(), 1);
        QCOMPARE(readinessOfAction(*r.actions, "model-fill").kind, ModelsReadiness::Kind::Missing);
        // A file that is here: nothing to get.
        QCOMPARE(r.actions->missingWithModel("model-fill", "flux-2-klein-4b-Q4_K_M.gguf").value("missing").toInt(), 0);
        QCOMPARE(readinessOfAction(*r.actions, "model-fill", "flux-2-klein-4b-Q4_K_M.gguf").kind, ModelsReadiness::Kind::Ready);
        // One only the catalog has: that file is the download, its size is the catalog's, its licence the catalog's.
        const ModelsReadiness catalog = readinessOfAction(*r.actions, "model-fill", "flux-2-klein-4b-Q8_0.gguf");
        QCOMPARE(catalog.kind, ModelsReadiness::Kind::Missing);
        QCOMPARE(catalog.missing, 1);
        QVERIFY2(catalog.size.contains("4.3") || catalog.size.contains("4.0"), qPrintable(catalog.size));
        QCOMPARE(catalog.license, QStringLiteral("License: Apache-2.0."));
        QVERIFY(catalog.canFetch);
        // A name nobody lists changes nothing: Fugue refuses it when the action runs.
        QCOMPARE(r.actions->missingWithModel("model-fill", "nothing.gguf").value("missing").toInt(), 1);
    }

    // The command line names the file (`--set model=NAME`) and refuses one that is not there: another precision of the same model that is on disk is
    // not a stand-in for it, so a catalog model chosen in the panel is a download while the action's own file is here (Use my file stays for the
    // action's other models).
    void aNamedCatalogModelIsADownloadEvenWhenAnotherPrecisionOfItIsHere() {
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "diffusion_models/flux-2-klein-4b-fp8.safetensors", 1);
        writeModel(folder + "text_encoders/qwen_3_4b.safetensors", 2); // a stand-in for the workflow's text encoder: the action runs with it
        writeKleinCatalog();
        Rig r;
        r.addTemplate("model-fill", modelFillWithModelInput());
        // The file the workflow names is another file of the same name (not its hash): its own model is a stand-in, as the bar says.
        QCOMPARE(r.actions->missingWithModel("model-fill", "flux-2-klein-4b-fp8.safetensors").value("missing").toInt(), 0);
        const QVariantMap chosen = r.actions->missingWithModel("model-fill", "flux-2-klein-4b-Q8_0.gguf");
        QCOMPARE(chosen.value("missing").toInt(), 1);
        QVERIFY(chosen.value("download").toString().contains("1"));
        QVERIFY2(chosen.value("size").toString().contains("4"), qPrintable(chosen.value("size").toString()));
        QCOMPARE(readinessOfAction(*r.actions, "model-fill", "flux-2-klein-4b-Q8_0.gguf").kind, ModelsReadiness::Kind::Missing);
    }

    // Nothing is looked for in the model folders until somebody looks at the list: not when the window is made.
    void theModelFoldersAreReadWhenTheListIsFirstLookedAt() {
        const QString covering = dataDir() + "/models/diffusion_models/lazy/flux-2-klein-4b.safetensors";
        writeModel(covering);
        Rig r;
        std::optional<ModelShape> shape;
        QVERIFY(!ModelShapes::shared().known(covering, &shape));
        QCOMPARE(r.row("generative-fill").value("missing").toInt(), 2);
        QVERIFY(ModelShapes::shared().known(covering, &shape));
    }

    // A model's companion (the weights beside VGGT's graph) is in no workflow's list: the offer counts it, and the download fetches it.
    void aDownloadFetchesTheCompanionsItCounts() {
        Rig r;
        const ModelCatalog catalog = ModelCatalog::load();
        const CatalogModel *graph = catalog.find("vggt-1b-fp16-onnx");
        QVERIFY(graph && !graph->companions.isEmpty());
        QJsonObject handle = graph->handle();
        handle.insert("source", "http://127.0.0.1:9/g");
        const PortType type = *PortType::parse(handle.value("resource").toString());
        const QString graphFile = ModelLibrary::current(&r.app.registry).downloadFolder(type) + "/" + graph->file;
        QDir().mkpath(QFileInfo(graphFile).absolutePath());
        writeFile(graphFile, "the graph, by its name"); // here: only its companion is not
        const QVariantMap lacks = r.app.workflows.missingModels({handle});
        QCOMPARE(lacks.value("count").toInt(), 1);
        QVERIFY(lacks.value("download").toString().startsWith("Download 1 models"));
        const QString companion = QFileInfo(catalog.find(graph->companions.first())->file).fileName();
        r.app.workflows.downloadModels({handle}, "action:x");
        QVERIFY2(r.app.workflows.downloads()->label().contains(companion), qPrintable(r.app.workflows.downloads()->label() + r.app.workflows.notice()));
        QVERIFY(r.actions->downloadText().contains(companion));
        QVERIFY(!r.actions->downloadProgress().contains(companion)); // the PhotoCraft panel's line names no file
        r.app.workflows.downloads()->cancel();
        QTRY_VERIFY(!r.app.workflows.downloads()->busy());
        // A template's Download too.
        const QJsonObject bare = graph->handle();
        r.addTemplate("vggt", QJsonDocument(QJsonObject{{"fugue", 1}, {"requires", QJsonObject{{"models", QJsonArray{handle}}}},
                                                        {"graph", QJsonObject{{"nodes", QJsonObject{{"n", QJsonObject{{"type", "fugue/load-models"}, {"version", "1.0.0"},
                                                                                                                  {"inputs", QJsonObject{{"diffusion_model", bare}}}}}}}}}}).toJson());
        r.app.workflows.downloadTemplate("vggt");
        QVERIFY2(r.app.workflows.downloads()->label().contains(companion), qPrintable(r.app.workflows.downloads()->label() + r.app.workflows.notice()));
        r.app.workflows.downloads()->cancel();
        QTRY_VERIFY(!r.app.workflows.downloads()->busy());
    }

    // What is not covered is still a download, and a fine-tune covers nothing: only its size, only its licence. With "Ask me" nothing is used.
    void onlyWhatNoFileStandsInForIsADownload() {
        Rig r;
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "diffusion_models/flux-2-klein-4b.safetensors");
        writeModel(folder + "diffusion_models/flux-2-klein-base-4b.safetensors");
        writeModel(folder + "text_encoders/Huihui-Qwen3-4B-abliterated-v2.f16.safetensors");
        writeModel(folder + "text_encoders/qwen3vl_4b_int8_convrot.safetensors");
        r.addTemplate("model-fill", kModelFill);
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 1);
        QCOMPARE(r.row("model-fill").value("size").toString(), QStringLiteral("4.3 GB"));
        QCOMPARE(r.row("model-fill").value("download").toString(), QStringLiteral("Download 1 models, 4.3 GB"));
        QCOMPARE(r.row("model-fill").value("onDisk").toString(), QStringLiteral("Using flux-2-klein-4b.safetensors (same model, full-precision) from your disk."));
        QCOMPARE(r.actions->downloadLicense("model-fill").split("; ").size(), 1);
        QVERIFY(!press(r, {{"action", "model-fill"}}).value("ok").toBool());
        QCOMPARE(r.actions->errorCode(), QStringLiteral("model_missing"));
        QVERIFY(changeSetting(settingsPath(), "use_on_disk", "ask").isEmpty());
        r.app.workflows.settingsChanged(); // as the window does; the bar reads its models again
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 2);
        QCOMPARE(r.row("model-fill").value("onDisk").toString(),
                 QStringLiteral("You have the same model on disk: flux-2-klein-4b.safetensors (same model, full-precision). To use it, choose Use my file in Settings > General."));
    }

    // A file that cannot be read is said, and from then on its model is a download.
    void aFileThatCannotBeReadIsSaidAndItsModelIsADownload() {
        Rig r;
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "diffusion_models/flux-2-klein-4b.safetensors");
        writeModel(folder + "text_encoders/qwen_3_4b.safetensors");
        r.addTemplate("model-fill", kModelFill);
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 0);
        QVERIFY(QFile::setPermissions(folder + "text_encoders/qwen_3_4b.safetensors", {}));
        QVERIFY(press(r, {{"action", "model-fill"}}).value("ok").toBool());
        QTRY_VERIFY(!r.actions->busy());
        QCOMPARE(r.actions->error(), QStringLiteral("Could not read qwen_3_4b.safetensors, so it is not used."));
        QCOMPARE(r.jobs().size(), 0);
        QCOMPARE(r.row("model-fill").value("missing").toInt(), 1);
    }

    void thePromptHistoryIsPerActionNewestFirstAndClearable() {
        Rig r;
        pressAndFinish(r, {{"prompt", "one"}});
        pressAndFinish(r, {{"prompt", "two"}});
        pressAndFinish(r, {{"prompt", "one"}});
        QCOMPARE(r.actions->history("test-fill"), (QStringList{"one", "two"}));
        QCOMPARE(r.actions->history("generative-fill"), QStringList());
        r.actions->clearHistory();
        QCOMPARE(r.actions->history("test-fill"), QStringList());
    }
};

QTEST_MAIN(TestCanvasActions)
#include "test_canvas_actions.moc"
