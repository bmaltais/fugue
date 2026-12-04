// The apps shelf in the real window (#388, Main.qml, offscreen, QTest events only): Apps is always a window over the body (the left bar,
// the keys, File > All apps…, Fugue's mark), a ready app opens in the App view, a not-ready one opens the one Get ready sheet over its
// App view, Start blank closes it over an empty tab, and a window that never opens it never makes it. The cards' logic is
// test_app_shelf; this is only what QML wiring shows.

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickStyle>
#include <QtTest>

#include "../test_paths.h"
#include "../test_shard.h"
#include "../canvas/canvas_app.h"
#include "../idle_frames.h"
#include "apps/app_shelf.h"
#include "apps/app_window.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

using namespace canvas_test;
using namespace fugue;

namespace {

QQuickItem *shown(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = shown(child, name))
            return found;
    }
    return nullptr;
}


void saveGrab(QQuickWindow *window, const QString &name) {
    const QString out = qEnvironmentVariable("FUGUE_GRAB_DIR");
    if (out.isEmpty())
        return;
    QDir().mkpath(out);
    test_support::grab(window).save(out + "/" + name + ".png");
}

QQuickItem *find(QQuickWindow *window, const QString &name) { return shown(window->contentItem(), name); }

// Opens the Apps window as the key does, and waits for its shelf.
void showApps(App &app) {
    QVERIFY(app.commands.run("app.show-all"));
    QTRY_VERIFY(find(app.window, "appShelfView"));
}

// Taps the item of this name once it is where it will stay: a control made just now is placed over the next frames (the grid
// learns its width). Found again each time, as the window may make it again meanwhile.
void tap(QQuickWindow *window, const QString &name) {
    QRectF last;
    int still = 0;
    QTRY_VERIFY2(([&] {
        QQuickItem *item = find(window, name);
        if (!item)
            return false;
        const QRectF now = item->mapRectToScene(QRectF(QPointF(), item->size()));
        still = now == last ? still + 1 : 0;
        last = now;
        return still >= 3;
    }()), "the item is placed");
    QQuickItem *item = find(window, name);
    const QPoint at = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    QTest::mouseMove(window, at); // the card is hovered before it is pressed, as a person's pointer does
    QTest::mouseClick(window, Qt::LeftButton, {}, at);
}

void write(const QString &path, const QJsonObject &json) {
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(QJsonDocument(json).toJson());
}

// An app template; `needsModel` names one model, with a source to get it from, that is not on this machine.
void makeApp(const QString &root, const QString &id, const QString &title, bool needsModel) {
    QJsonObject nodes{{"encode", QJsonObject{{"type", "fugue/text-encode"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"prompt", "a lake"}}}}},
                      {"save", QJsonObject{{"type", "fugue/save-image"}, {"version", "1.1.0"}, {"inputs", QJsonObject{{"name", "out"}}}}}};
    QJsonObject flow{{"fugue", 1},
                     {"app", QJsonObject{{"format", 1}, {"title", title}, {"defaultView", "app"},
                                         {"inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"encode.prompt"}}, {"label", "Prompt"}}}},
                                         {"outputs", QJsonArray{QJsonObject{{"node", "save"}}}}}},
                     {"graph", QJsonObject{{"nodes", nodes}}}};
    if (needsModel) {
        const QJsonObject model{{"resource", "fugue/diffusion-model"}, {"hash", "sha256:" + QString(64, 'a')}, {"name", "needed.gguf"}};
        QJsonObject recorded = model;
        recorded.insert("source", "http://127.0.0.1:9/needed.gguf"); // never fetched: the test does not say yes
        recorded.insert("size", 1048576);
        nodes.insert("models", QJsonObject{{"type", "fugue/load-models"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"diffusion_model", model}}}});
        flow.insert("graph", QJsonObject{{"nodes", nodes}});
        flow.insert("requires", QJsonObject{{"models", QJsonArray{recorded}}});
    }
    write(root + "/" + id + "/workflow.fugue", flow);
    write(root + "/" + id + "/template.json",
          QJsonObject{{"title", title}, {"description", "Makes " + title}, {"app", QJsonObject{{"title", title}, {"summary", "Does " + title}}}});
}

// An app that needs a provider's model (a served name, no hash), as the fal.ai apps do.
void makeCloudApp(const QString &root, const QString &id, const QString &title) {
    makeApp(root, id, title, false);
    QFile in(root + "/" + id + "/workflow.fugue");
    QVERIFY(in.open(QIODevice::ReadOnly));
    QJsonObject flow = QJsonDocument::fromJson(in.readAll()).object();
    in.close();
    QJsonObject graph = flow.value("graph").toObject();
    QJsonObject nodes = graph.value("nodes").toObject();
    nodes.insert("models", QJsonObject{{"type", "fugue/load-models"}, {"version", "1.0.0"},
                                       {"inputs", QJsonObject{{"diffusion_model", QJsonObject{{"resource", "fugue/image-model"}, {"name", "fal-ai/flux/schnell"}}}}}});
    graph.insert("nodes", nodes);
    flow.insert("graph", graph);
    write(root + "/" + id + "/workflow.fugue", flow);
}

// What main.cpp makes: the App view (nothing runs here) and the shelf over the window's cached template cards and its open.
struct Rig {
    RunSetup setup;
    RunService service;
    CanvasRuns runs;
    AppView view;
    AppShelf shelf;

    static RunSetup setupIn(const QString &root) {
        RunSetup out;
        out.runsRoot = root + "/runs";
        out.queueDir = root + "/queue";
        out.lockPath = root + "/engine.lock";
        out.cacheRoot = root + "/results";
        out.hashesPath = root + "/hashes.json";
        out.thumbnailDir = root + "/thumbnails";
        out.collectGarbage = false;
        return out;
    }
    explicit Rig(App &app)
        : setup(setupIn(app.dir.path())), service(setup), runs(&app.model, &app.workflows, &service, &app.registry),
          view([](const RunRequest &) { return QString(); }, [](const QString &) {}, &app.registry),
          shelf([&app] { return app.workflows.cachedTemplates(); }, [&app](const QString &id) { return app.workflows.openTemplateById(id); }) {
        runs.registerCommands(app.commands);
        app.runs = &runs;
        bindAppView(app.windowView, view, app.workflows, app.model, service, app.commands, runs);
        bindLeftBar(app.windowView, &app.sidePanels, shelf, view, app.workflows, nullptr, app.commands);
        app.appView = &view;
        shelf.setBookmarksFile(app.dir.path() + "/app-bookmarks.json");
        shelf.setActions([&app](const QString &id, const QString &title) { return app.workflows.duplicateTemplate(id, title); },
                         [&app](const QString &id, const QString &title) { return app.workflows.renameTemplate(id, title); });
        QObject::connect(&app.workflows, &Workflows::tabsChanged, &shelf, [this, &app] { shelf.setLanding(app.workflows.nothingOpen()); });
        app.appShelf = &shelf;
    }
};

} // namespace

class TestAppShelfWindow : public QObject {
    Q_OBJECT

    void idleShelfDoesNotRedraw(const QString &preset) {
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        makeApp(root.path(), "beta-app", "Beta app", true);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QCOMPARE(app.settings.applyLookPreset(preset), QString());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QTRY_VERIFY(find(app.window, "appShelfGrid"));
        QTRY_VERIFY(app.window->findChild<QObject *>("appsDialog")->property("opened").toBool());
        QTRY_VERIFY(app.workflows.templatesKnown()); // the read the window starts when it opens ends with a change of cards, a frame
        find(app.window, "appShelfGrid")->forceActiveFocus(); // the search field's blinking cursor is a frame of its own
        const int frames = test_support::framesOnceSettled(app.window);
        QVERIFY2(frames >= 0, "the shelf never stopped drawing");
        QCOMPARE(frames, 0);
        qDeleteAll(app.engine.rootObjects());
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // The Apps window lists the apps (not the plain templates), ready first. A ready one opens in the App view; the
    // window goes. A not-ready one opens its App view and the one Get ready sheet over it.
    void theShelfOpensAReadyAppAndAsksOnceForANotReadyOne() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        makeApp(root.path(), "needs-app", "Needs app", true);
        write(root.path() + "/plain/workflow.fugue", QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject()}}}});
        write(root.path() + "/plain/template.json", QJsonObject{{"title", "Plain"}});
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen()); // main.cpp does it once the files are in
        showApps(app);
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "canvas")); // the body is the graph under the window
        QVERIFY(!find(app.window, "sideTab-apps")->property("open").toBool()); // Apps opens its window and is never lit
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        QTRY_VERIFY(find(app.window, "appCard-needs-app"));
        QVERIFY(!find(app.window, "appCard-plain"));
        QCOMPARE(find(app.window, "appReady-ready-app")->property("text").toString(), QStringLiteral("Ready"));
        QVERIFY(find(app.window, "appReady-needs-app")->property("text").toString().startsWith("Needs"));
        const QPointF readyAt = find(app.window, "appCard-ready-app")->mapToScene(QPointF());
        const QPointF needsAt = find(app.window, "appCard-needs-app")->mapToScene(QPointF());
        QVERIFY(readyAt.y() < needsAt.y() || (readyAt.y() == needsAt.y() && readyAt.x() < needsAt.x()));

        tap(app.window, "appCard-needs-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QVERIFY(app.workflows.readiness()->isOpen()); // the one sheet, over the app's own screen
        QCOMPARE(app.workflows.count(), 1);
        app.workflows.readiness()->cancel();
        QTRY_VERIFY(!app.workflows.readiness()->isOpen());
        qDeleteAll(app.engine.rootObjects());
    }

    // A card whose model a configured cloud instance offers wears the cloud badge, with "Runs on <service>" (#164, canvas-look 16.3);
    // an app that needs nothing wears none.
    void anAppRunOnACloudServiceShowsTheCloudBadge() {
        QTemporaryDir root;
        makeCloudApp(root.path(), "cloud-app", "Cloud app");
        makeApp(root.path(), "plain-app", "Plain app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        app.workflows.setModelSource([](const QString &, const QStringList &, std::function<void(QList<ListedModel>)> done) {
            ListedModel model;
            model.name = "fal-ai/flux/schnell";
            model.handle = QJsonObject{{"resource", "fugue/image-model"}, {"name", "fal-ai/flux/schnell"}};
            model.status = "ready";
            model.provider = "fal.ai";
            model.cloud = "fal.ai";
            done({model});
        });
        app.workflows.loadHostModels();
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QTRY_VERIFY(find(app.window, "appCard-cloud-app"));
        QTRY_VERIFY(shown(app.window->contentItem(), "appPlaceCloud-cloud-app"));
        QQuickItem *badge = find(app.window, "appPlaceCloud-cloud-app");
        QCOMPARE(badge->property("kind").toString(), QStringLiteral("cloud"));
        QCOMPARE(badge->property("tip").toString(), QStringLiteral("Runs on fal.ai"));
        QVERIFY(!shown(app.window->contentItem(), "appPlaceCloud-plain-app"));
        QCOMPARE(find(app.window, "appReady-cloud-app")->property("text").toString(), QStringLiteral("Ready"));
        qDeleteAll(app.engine.rootObjects());
    }

    void aReadyAppOpensInTheAppViewWithNoSheet() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        tap(app.window, "appCard-ready-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QCOMPARE(find(app.window, "appTitle")->property("title").toString(), QStringLiteral("Ready app"));
        QVERIFY(!app.workflows.readiness()->isOpen());
        qDeleteAll(app.engine.rootObjects());
    }

    // Start blank closes the Apps window over an empty tab and leaves the blank graph; Fugue's mark and File > All apps… open it again over
    // the graph, Escape closes it, and a card opens the app.
    void startBlankLeavesTheGraphAndTheMarkAndFileAppsOpenTheSameWindow() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QTRY_VERIFY(find(app.window, "appsStartBlank"));
        tap(app.window, "appsStartBlank");
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "canvas"));

        // The mark with the keys: a chord is no press of it.
        QQuickItem *mark = find(app.window, "fugueMark");
        QVERIFY(mark);
        mark->forceActiveFocus();
        QTRY_VERIFY(mark->hasActiveFocus());
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space})
            for (const Qt::KeyboardModifier chord : {Qt::AltModifier, Qt::MetaModifier})
                QTest::keyClick(app.window, key, chord);
        QTest::qWait(50);
        QVERIFY(!find(app.window, "appShelfView"));
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        tap(app.window, "fugueMark");
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        QVERIFY(!find(app.window, "sideTab-apps")->property("open").toBool());
        QVERIFY(app.window->findChild<QObject *>("appsDialog")->property("modal").toBool());
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "canvas"));

        showApps(app);
        tap(app.window, "appCard-ready-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        qDeleteAll(app.engine.rootObjects());
    }

    // Open in Graph from the Apps window's app gives the whole window back (the owner's report on #397): the canvas fitted to the
    // workflow's nodes, the window bar with its menus and tabs, no App page and no Apps window.
    void openInGraphFromTheShelfShowsTheWholeWindow() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        tap(app.window, "appCard-ready-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        app.window->resize(1500, 900); // the window is tiled to its place while the App page hides the canvas, as on Hyprland
        QTRY_COMPARE(app.window->width(), 1500);
        saveGrab(app.window, "app-from-shelf");
        rig.view.openInGraph();
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(!find(app.window, "appPage"));
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QTRY_VERIFY(find(app.window, "menuBar"));
        QVERIFY(find(app.window, "sideTab-app")); // the way back to the App view
        QVERIFY(find(app.window, "areaHeader-1")); // the graph's own menus
        QQuickItem *canvas = find(app.window, "canvas");
        QTRY_VERIFY(canvas->width() > 1300); // laid out at the resized window's width
        QTRY_VERIFY(app.model.view().contains("zoom"));
        const double zoom = app.model.view().value("zoom").toDouble();
        QVERIFY2(zoom > 0.05 && zoom <= 2.0, qPrintable(QString::number(zoom)));
        // The nodes are in the middle of the canvas as it is now, not of the size it had before the window was resized: the point
        // in the canvas's middle is the view's center.
        const auto middleIsCenter = [&] {
            QVariant middle;
            if (!QMetaObject::invokeMethod(canvas, "toWorld", Q_RETURN_ARG(QVariant, middle), Q_ARG(QVariant, canvas->width() / 2),
                                           Q_ARG(QVariant, canvas->height() / 2)))
                return false;
            const QVariantList center = app.model.view().value("center").toList();
            return qAbs(middle.toPointF().x() - center.at(0).toDouble()) < 1.5 && qAbs(middle.toPointF().y() - center.at(1).toDouble()) < 1.5;
        };
        QTRY_VERIFY(middleIsCenter());
        // Fitted to the canvas as it is now: fitting again here changes nothing.
        const QVariantMap before = app.model.view();
        QVERIFY(app.model.fitView(canvas->width(), canvas->height(), canvas->property("reservedTop").toReal(), canvas->property("reservedBottom").toReal()));
        QCOMPARE(app.model.view().value("zoom").toDouble(), before.value("zoom").toDouble());
        QCOMPARE(app.model.view().value("center").toList(), before.value("center").toList());
        saveGrab(app.window, "graph-from-shelf");
        qDeleteAll(app.engine.rootObjects());
    }


    // The shelf by keys alone (#463, #470): the focus is on the search, which narrows the cards live; Down goes to the cards,
    // Ctrl+B pins one to the top (kept in a file), F2 renames one of the person's own apps, Ctrl+D copies one and opens the copy in the
    // App view. A bundled app has no Rename.
    void theShelfSearchesPinsRenamesAndDuplicatesByKeys() {
        QTemporaryDir root, mine;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        makeApp(root.path(), "beta-app", "Beta app", false);
        makeApp(mine.path(), "own-app", "Own app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{mine.path(), true}, {root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QQuickItem *search = nullptr;
        QTRY_VERIFY((search = find(app.window, "appsSearch")) && search->hasActiveFocus());
        QQuickItem *grid = nullptr;
        QTRY_VERIFY((grid = find(app.window, "appShelfGrid")));
        const auto order = [&] {
            QStringList ids;
            for (const QVariant &card : rig.shelf.shown())
                ids << card.toMap().value("id").toString();
            return ids;
        };
        QTRY_COMPARE(order(), (QStringList{"own-app", "alpha-app", "beta-app"}));

        // Typing narrows the cards at once; the others have no card.
        for (const char c : {'b', 'e', 't'})
            QTest::keyClick(app.window, c);
        QTRY_COMPARE(order(), QStringList{"beta-app"});
        QTRY_VERIFY(!find(app.window, "appCard-alpha-app"));
        QVERIFY(find(app.window, "appCard-beta-app"));
        search->setProperty("text", "nothing like it");
        QTRY_VERIFY(find(app.window, "appShelfEmpty"));
        QVERIFY(find(app.window, "appShelfEmptyText")->property("text").toString().contains("nothing like it"));
        search->setProperty("text", "");
        QTRY_COMPARE(order().size(), 3);

        // Down goes to the cards; Ctrl+B pins the focused one to the top, and it stays there in the next session.
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_VERIFY(grid->hasActiveFocus());
        grid->setProperty("currentIndex", 2); // beta
        QTest::keyClick(app.window, Qt::Key_B, Qt::ControlModifier);
        QTRY_COMPARE(order().first(), QString("beta-app"));
        QVERIFY(QFileInfo(app.dir.path() + "/app-bookmarks.json").size() > 0);

        // F2 on a bundled app does nothing; on the person's own it opens the name field, Enter keeps the new name.
        grid->setProperty("currentIndex", 2); // alpha, bundled
        QTest::keyClick(app.window, Qt::Key_F2);
        QTest::qWait(50);
        QVERIFY(!find(app.window, "appRename-alpha-app"));
        grid->setProperty("currentIndex", 1); // own-app
        QTest::keyClick(app.window, Qt::Key_F2);
        QQuickItem *name = nullptr;
        QTRY_VERIFY2((name = find(app.window, "appRename-own-app")), "the name field is made");
        QTRY_VERIFY2(name->hasActiveFocus(), "the name field has the keyboard");
        QCOMPARE(name->property("text").toString(), QString("Own app"));
        name->setProperty("text", "Renamed app");
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_COMPARE(find(app.window, "appTitle-own-app")->property("text").toString(), QString("Renamed app"));
        QVERIFY(!find(app.window, "appRename-own-app"));
        QTRY_VERIFY(grid->hasActiveFocus());
        // Escape in the name field keeps the old name.
        QTest::keyClick(app.window, Qt::Key_F2);
        QTRY_VERIFY((name = find(app.window, "appRename-own-app")) && name->hasActiveFocus());
        name->setProperty("text", "Never kept");
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "appRename-own-app"));
        QCOMPARE(find(app.window, "appTitle-own-app")->property("text").toString(), QString("Renamed app"));

        // Ctrl+D makes the person's copy and opens it in the App view; the shelf goes.
        QTest::keyClick(app.window, Qt::Key_D, Qt::ControlModifier);
        QTRY_VERIFY(find(app.window, "appPage"));
        QVERIFY(QFileInfo(mine.path() + "/own-app-copy/workflow.fugue").isFile());
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        qDeleteAll(app.engine.rootObjects());
    }

    // Spec 4.5.1: the template details show the workflow's first note as the "How to use", drawn as a note is: its Markdown, a web link
    // kept and one that is not web lost, a raw tag left as text, and a picture of the template's own folder. A template with none shows no block.
    // Pictures: FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>].
    void theTemplateDetailsShowTheHowToUse() {
        QTemporaryDir root;
        const QString bundled = fugueSourceDir() + QStringLiteral("/templates");
        for (const char *id : {"enhance-prompt", "text-to-image"})
            for (const char *name : {"template.json", "workflow.fugue", "preview.webp", "poster.png"})
                if (QFileInfo::exists(bundled + "/" + id + "/" + name)) {
                    QDir().mkpath(root.path() + "/" + id);
                    QVERIFY(QFile::copy(bundled + "/" + id + "/" + name, root.path() + "/" + id + "/" + name));
                }
        QFile flow(root.path() + "/enhance-prompt/workflow.fugue");
        QVERIFY(flow.open(QIODevice::ReadWrite));
        QJsonObject json = QJsonDocument::fromJson(flow.readAll()).object();
        QJsonObject layout = json.value("layout").toObject();
        layout.insert("comments", QJsonArray{QJsonObject{{"id", "c1"}, {"pos", QJsonArray{0, 0}}, {"size", QJsonArray{58, 0}},
                                                         {"text", "# How to use\n\n1. Type a **prompt** in the first box.\n2. Press Run.\n\n"
                                                                  "See [the docs](https://example.com/docs) and [a file](file:///etc/passwd). <script>x</script>"}}});
        json.insert("layout", layout);
        flow.resize(0);
        flow.seek(0);
        flow.write(QJsonDocument(json).toJson());
        flow.close();
        const QString themeName = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"), {}, Look{themeName, 12});
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QVERIFY(app.commands.run("file.templates"));
        QObject *dialog = app.window->findChild<QObject *>("templatesDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(find(app.window, "templateCard-enhance-prompt"));
        QVERIFY(QMetaObject::invokeMethod(dialog, "showDetails", Q_ARG(QVariant, "enhance-prompt"), Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(find(app.window, "templateDetailsTitle"));
        QQuickItem *how = find(app.window, "templateDetailsHowToUse");
        QVERIFY(how);
        QVERIFY(how->isVisible());
        const QString html = how->property("text").toString();
        QVERIFY2(html.contains("How to use") && html.contains("prompt") && html.contains("href=\"https://example.com/docs\""), qPrintable(html));
        QVERIFY2(!html.contains("file:///") && !html.contains("<script"), qPrintable(html));
        QVERIFY(html.contains("&lt;script&gt;"));
        // A link of the note is followed through the model's one path: a web address opens, anything else (a file, another scheme, an address with
        // credentials, a node of the workflow that is open, which this note is not drawn over) does nothing, whatever the surface is asked.
        QVERIFY(app.openedUrls.isEmpty());
        for (const char *href : {"file:///etc/passwd", "javascript:alert(1)", "https://user@example.com/", "node:prompt", "frame:f1", "mailto:a@b.c"})
            QVERIFY(QMetaObject::invokeMethod(how, "linkActivated", Q_ARG(QString, QString::fromLatin1(href))));
        QVERIFY(app.openedUrls.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(how, "linkActivated", Q_ARG(QString, "https://example.com/docs")));
        QCOMPARE(app.openedUrls, QList<QUrl>{QUrl("https://example.com/docs")});
        const QString dir = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (!dir.isEmpty()) {
            const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG");
            QDir().mkpath(dir);
            QTest::qWait(400);
            test_support::grab(app.window).save(dir + "/template-howto-" + themeName + (tag.isEmpty() ? QString() : "-" + tag) + ".png");
        }
        QVERIFY(QMetaObject::invokeMethod(dialog, "closeDetails"));
        // A template with no notes (text-to-image has none) shows no How to use.
        QVERIFY(QMetaObject::invokeMethod(dialog, "showDetails", Q_ARG(QVariant, "text-to-image"), Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(find(app.window, "templateDetailsTitle"));
        QVERIFY(!find(app.window, "templateDetailsHowToUse")); // find skips what is not shown
        qDeleteAll(app.engine.rootObjects());
    }

    // Community templates (11.10): the card's chip, the details' line and the Community chip that hides them. The pictures with
    // FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>]: the Browse templates window with the badge, with the
    // filter turned off, and the details; the cards without the mark are the "without" of each.
    void communityTemplatesWearTheChipAndTheFilterHidesThem() {
        QTemporaryDir root;
        const QString bundled = fugueSourceDir() + QStringLiteral("/templates");
        QString kleinTitle;
        for (const char *id : {"flux2-klein-4b", "camera-angles", "enhance-prompt", "expand"}) {
            for (const char *name : {"template.json", "workflow.fugue", "preview.webp", "poster.png"})
                if (QFileInfo::exists(bundled + "/" + id + "/" + name)) {
                    QDir().mkpath(root.path() + "/" + id);
                    QVERIFY(QFile::copy(bundled + "/" + id + "/" + name, root.path() + "/" + id + "/" + name));
                }
            if (QString(id) == "flux2-klein-4b" || QString(id) == "camera-angles") {
                QFile about(root.path() + "/" + id + "/template.json");
                QVERIFY(about.open(QIODevice::ReadWrite));
                QJsonObject json = QJsonDocument::fromJson(about.readAll()).object();
                json.insert("community", QJsonObject{{"author", QString(id) == "camera-angles" ? "Ann Example" : "Bo"},
                                                     {"issue", 12}});
                if (QString(id) == "flux2-klein-4b") {
                    json.insert("community", QJsonObject{{"author", "Bo"}}); // no issue: no link
                    kleinTitle = json.value("title").toString();
                }
                about.resize(0);
                about.seek(0);
                about.write(QJsonDocument(json).toJson());
            }
        }
        const QString themeName = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"), {}, Look{themeName, 12});
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QVERIFY(app.commands.run("file.templates"));
        QObject *dialog = app.window->findChild<QObject *>("templatesDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(find(app.window, "templateCard-enhance-prompt"));
        QCOMPARE(find(app.window, "templateCommunity-camera-angles")->property("text").toString(), QString("Community · by Ann Example"));
        QVERIFY(find(app.window, "templateCommunity-camera-angles")->property("tip").toString().contains("issues/12"));
        QCOMPARE(find(app.window, "templateCommunity-flux2-klein-4b")->property("text").toString(), QString("Community · by Bo"));
        QVERIFY(!find(app.window, "templateCommunity-flux2-klein-4b")->property("tip").toString().contains("issues"));
        QVERIFY(!find(app.window, "templateCommunity-enhance-prompt"));
        // Expand is a canvas action: out of the list until "Show canvas actions" is on (its category with it).
        QVERIFY(!find(app.window, "templateCard-expand"));
        QVERIFY(find(app.window, "templatesActions"));

        const QString dir = qEnvironmentVariable("FUGUE_SHOT_DIR");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG");
        const auto grab = [&](const QString &name) {
            if (dir.isEmpty())
                return;
            QDir().mkpath(dir);
            QTest::qWait(400); // the pictures decode, the frosted chips measure
            test_support::grab(app.window).save(dir + "/" + name + "-" + themeName + (tag.isEmpty() ? QString() : "-" + tag) + ".png");
        };
        grab("templates-community-shown");

        // The Community chip is on while they are shown; a press hides them, a second shows them again.
        QQuickItem *chip = find(app.window, "templatesCommunity");
        QVERIFY(chip);
        QVERIFY(dialog->property("showCommunity").toBool());
        tap(app.window, "templatesCommunity");
        QTRY_VERIFY(!dialog->property("showCommunity").toBool());
        QTRY_VERIFY(!find(app.window, "templateCard-camera-angles"));
        QVERIFY(!find(app.window, "templateCard-flux2-klein-4b"));
        QVERIFY(find(app.window, "templateCard-enhance-prompt"));
        grab("templates-community-hidden");
        tap(app.window, "templatesCommunity");
        QTRY_VERIFY(find(app.window, "templateCard-camera-angles"));

        // The canvas actions switch lists Expand again, under its category; a second press takes it out.
        tap(app.window, "templatesActions");
        QTRY_VERIFY(dialog->property("showActions").toBool());
        QTRY_VERIFY(find(app.window, "templateCard-expand"));
        QVERIFY(!find(app.window, "templateCommunity-expand"));
        grab("templates-community-actions-shown");
        tap(app.window, "templatesActions");
        QTRY_VERIFY(!find(app.window, "templateCard-expand"));

        // The details say it too, with the issue as a link when there is one.
        QVERIFY(QMetaObject::invokeMethod(dialog, "showDetails", Q_ARG(QVariant, "camera-angles"), Q_ARG(QVariant, QVariant())));
        QTRY_COMPARE(find(app.window, "templateDetailsCommunity")->property("text").toString(), QString("Community template, submitted by Ann Example"));
        QCOMPARE(find(app.window, "templateDetailsCommunity")->property("link").toString(), QString("https://github.com/bmaltais/fugue-workflows/issues/12"));
        grab("templates-community-details");
        QVERIFY(QMetaObject::invokeMethod(dialog, "closeDetails"));
        QVERIFY(QMetaObject::invokeMethod(dialog, "showDetails", Q_ARG(QVariant, "enhance-prompt"), Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(!find(app.window, "templateDetailsCommunity"));

        QVERIFY(QMetaObject::invokeMethod(dialog, "closeDetails"));
        // A category the switches leave empty is left, so the grid is not an empty page: Camera Angles is the only template of "edit".
        QVERIFY(dialog->setProperty("category", "edit"));
        QTRY_VERIFY(find(app.window, "templateCard-camera-angles"));
        QVERIFY(!find(app.window, "templateCard-enhance-prompt"));
        tap(app.window, "templatesCommunity");
        QTRY_VERIFY(!dialog->property("showCommunity").toBool());
        QTRY_COMPARE(dialog->property("category").toString(), QString());
        tap(app.window, "templatesCommunity");
        QTRY_VERIFY(dialog->property("showCommunity").toBool());
        tap(app.window, "templatesActions"); // canvas actions on: their category shows, and leaves again with them
        QTRY_VERIFY(find(app.window, "templatesCategory-canvas"));
        QVERIFY(dialog->setProperty("category", "canvas"));
        QTRY_VERIFY(find(app.window, "templateCard-expand"));
        tap(app.window, "templatesActions");
        QTRY_COMPARE(dialog->property("category").toString(), QString());
        QTRY_VERIFY(!find(app.window, "templatesCategory-canvas"));

        // The badge of a template without an issue is a label: no Tab stop, and a press on it opens the template under it. One with an
        // issue is a button (it opens the browser, which a test does not press).
        QVERIFY(!find(app.window, "templateCommunity-flux2-klein-4b")->property("activeFocusOnTab").toBool());
        QVERIFY(find(app.window, "templateCommunity-camera-angles")->property("activeFocusOnTab").toBool());
        tap(app.window, "templateCommunity-flux2-klein-4b");
        QTRY_COMPARE(app.workflows.tabs().at(app.workflows.current()).toMap().value("title").toString(), kleinTitle);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(app.commands.run("file.templates"));
        QTRY_VERIFY(dialog->property("opened").toBool());

        // The setting is reset when the dialog opens again.
        QVERIFY(dialog->setProperty("showCommunity", false));
        QVERIFY(dialog->setProperty("showActions", true));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(app.commands.run("file.templates"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(dialog->property("showCommunity").toBool());
        QVERIFY(!dialog->property("showActions").toBool());
        qDeleteAll(app.engine.rootObjects());
    }

    // Every control of the shelf is reachable by keys (the epic's keyboard rule): Shift+Tab from the search goes back to the header's
    // buttons, Enter on Start blank gives the graph.
    void theHeaderButtonsAreReachableByTab() {
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QCOMPARE(app.settings.applyLookPreset("calm"), QString());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QQuickItem *search = nullptr;
        QTRY_VERIFY((search = find(app.window, "appsSearch")) && search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Backtab);
        QTRY_VERIFY2(app.window->activeFocusItem() && app.window->activeFocusItem()->objectName() == "appsStartBlank",
                     qPrintable(app.window->activeFocusItem() ? app.window->activeFocusItem()->objectName() : "none"));
        QTest::keyClick(app.window, Qt::Key_Backtab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsDialogBrowse"));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsStartBlank"));
        QTest::keyClick(app.window, Qt::Key_Tab); // round: the search, the cards, the header again
        QTRY_VERIFY(search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(find(app.window, "appShelfGrid")->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsDialogBrowse"));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsStartBlank"));
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        qDeleteAll(app.engine.rootObjects());
    }

    // The performance budget (docs/canvas-look.md 20.17, #467): a settled shelf swaps no frame, in the Calm and the Flat look (the moving
    // previews play only when hovered or focused; none is here).
    // One function per look (not a data row), so the two are separate shards.
    void anIdleShelfDoesNotRedrawCalm() { idleShelfDoesNotRedraw("calm"); }
    void anIdleShelfDoesNotRedrawFlat() { idleShelfDoesNotRedraw("flat"); }

    // The Templates window by keys alone (the epic's keyboard rule, #467): it opens with the search focused, Down enters the grid, Enter
    // opens the card's template, Escape closes it.
    void theTemplatesWindowIsKeyboardOnly() {
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QVERIFY(app.commands.run("file.templates"));
        QTRY_VERIFY(app.window->findChild<QObject *>("templatesDialog")->property("opened").toBool());
        QQuickItem *search = nullptr;
        QTRY_VERIFY((search = find(app.window, "templatesSearch")) && search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Down);
        QQuickItem *grid = find(app.window, "templatesGrid");
        QVERIFY(grid);
        QTRY_VERIFY(grid->hasActiveFocus());
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        QTest::keyClick(app.window, Qt::Key_Tab); // out of the grid, on to the next control, never lost
        QTRY_VERIFY(app.window->activeFocusItem() && app.window->activeFocusItem() != grid);
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!app.window->findChild<QObject *>("templatesDialog")->property("visible").toBool());
        qDeleteAll(app.engine.rootObjects());
    }

    // A start with nothing open and the setting on Apps: main.cpp opens the Apps window over the blank graph (when: test_start_window). Escape
    // leaves the blank graph.
    void startingWithNothingOpenOpensTheAppsWindowOverTheBlankGraphAndEscapeLeavesIt() {
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        QVERIFY(!find(app.window, "appShelfView")); // nothing opens before main.cpp asks, after the first frame
        QVERIFY(app.commands.run("app.show-all"));
        QTRY_VERIFY(find(app.window, "appCard-alpha-app"));
        QVERIFY(find(app.window, "canvas")); // the blank graph under it
        QVERIFY(find(app.window, "appsStartBlank"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "canvas"));
        QVERIFY(app.workflows.currentIsPristine());
        qDeleteAll(app.engine.rootObjects());
    }
    // The pictures of the Apps window (FUGUE_SHOT_DIR=<dir>, skipped otherwise), dark and light: a start with nothing open, the window over a
    // graph with nodes, and the Templates window opened from it with nothing of Apps behind.
    void picturesOfTheAppsWindow() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("FUGUE_SHOT_DIR names the folder for the pictures");
        QDir().mkpath(out);
        const QString bundled = fugueSourceDir() + QStringLiteral("/templates");
        for (const auto &[tag, theme] : {std::pair{"dark", "tokyo-night"}, std::pair{"light", "catppuccin-latte"}}) {
            const auto shot = [&](App &app, const char *name) {
                QTest::mouseMove(app.window, QPoint(2, 2));
                QTest::qWait(500);
                test_support::grab(app.window).save(QString("%1/%2-%3.png").arg(out, name, tag));
            };
            for (const bool withNodes : {false, true}) {
                App app(load(withNodes ? QByteArray(R"({"fugue": 1, "graph": {"nodes": {
                    "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "a lake"}},
                    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}}},
                    "layout": {"nodes": {"encode": {"pos": [60, 80]}, "save": {"pos": [360, 80]}}}})")
                                           : QByteArray("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}")),
                        {}, Look{theme, 12, "compact"});
                Rig rig(app);
                app.workflows.setTemplateRoots({{bundled, false}});
                QVERIFY(app.open());
                app.window->resize(1760, 1040); // wider than the window, so the body shows round it
                QTRY_COMPARE(app.window->width(), 1760);
                rig.shelf.setLanding(app.workflows.nothingOpen());
                QVERIFY(app.commands.run("app.show-all")); // what main.cpp asks after the first frame
                QTRY_VERIFY(find(app.window, "appShelfView"));
                QTRY_VERIFY(!rig.shelf.apps().isEmpty());
                QTRY_VERIFY(find(app.window, "appShelfGrid"));
                shot(app, withNodes ? "apps-over-graph" : "start-nothing-open");
                if (withNodes) {
                    tap(app.window, "appsDialogBrowse");
                    QTRY_VERIFY(app.window->findChild<QObject *>("templatesDialog")->property("opened").toBool());
                    QTRY_VERIFY(!find(app.window, "appShelfView"));
                    QTRY_VERIFY(find(app.window, "templatesGrid"));
                    shot(app, "templates-from-apps");
                }
                qDeleteAll(app.engine.rootObjects());
            }
        }
    }

    // Apps and Templates are one window at a time, in one frame, by any route: opening one closes the other, and nothing of Apps is
    // behind Templates (owner, 2026-12-01: "opening templates shows apps behind instead of just templates").
    void appsAndTemplatesAreOneWindowAtATime() {
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        showApps(app);
        QObject *apps = app.window->findChild<QObject *>("appsDialog");
        QVERIFY(apps);
        QTRY_VERIFY(apps->property("opened").toBool());
        // The Browse templates chip, as a person presses it.
        tap(app.window, "appsDialogBrowse");
        QObject *templates = nullptr;
        QTRY_VERIFY((templates = app.window->findChild<QObject *>("templatesDialog")) && templates->property("opened").toBool());
        QVERIFY(!apps->property("visible").toBool()); // gone at once, not fading behind
        QVERIFY(!find(app.window, "appShelfView"));
        // And back: the left bar's Apps (any route is the same command).
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!templates->property("visible").toBool());
        showApps(app);
        QVERIFY(app.commands.run("file.templates"));
        QTRY_VERIFY(templates->property("opened").toBool());
        QVERIFY(!apps->property("visible").toBool());
        QVERIFY(app.commands.run("app.show-all"));
        QTRY_VERIFY(apps->property("opened").toBool());
        QVERIFY(!templates->property("visible").toBool());
        // The same frame.
        QCOMPARE(apps->property("width").toReal(), templates->property("width").toReal());
        QCOMPARE(apps->property("height").toReal(), templates->property("height").toReal());
        qDeleteAll(app.engine.rootObjects());
    }

    // The left bar's views in their states (2026-12-01): Apps and Templates open their windows and are never lit; exactly one of This app and
    // This graph is lit; what pressing them does, that nothing opens by itself, and that Ctrl+Alt+A (view.toggle-app) does what the
    // other of the two would. The Apps window is over the body and leaves it as it was.
    void theBarLightsOneViewAndTheKeyDoesWhatTheOtherWouldInEveryState() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.currentIsPristine());
        const auto lit = [&]() -> QStringList {
            QStringList tabs;
            for (const char *tab : {"apps", "templates", "app", "graph"})
                if (find(app.window, QString("sideTab-") + tab)->property("open").toBool())
                    tabs << tab;
            return tabs;
        };
        const auto press = [&](const char *tab) { tap(app.window, QString("sideTab-") + tab); };
        const auto closeApps = [&] {
            QTest::keyClick(app.window, Qt::Key_Escape);
            QTRY_VERIFY(!find(app.window, "appShelfView"));
        };

        // 1. An empty tab: the blank graph, This graph lit, no Apps window by itself. This app and Ctrl+Alt+A do nothing (no app to show).
        QVERIFY(find(app.window, "canvas"));
        QVERIFY(!find(app.window, "appShelfView"));
        QCOMPARE(lit(), QStringList{"graph"});
        QVERIFY(!app.commands.entry("view.toggle-app").value("checked").toBool());
        QVERIFY(!app.commands.isEnabled("view.toggle-app-inputs")); // the App view's panel: nothing to show
        press("app");
        QVERIFY(!find(app.window, "noAppView"));
        app.commands.trigger("view.toggle-app");
        QVERIFY(!find(app.window, "noAppView"));
        QVERIFY(!find(app.window, "appShelfView"));
        QCOMPARE(lit(), QStringList{"graph"});
        // Apps opens its window over the blank graph, with Start blank, and leaves the bar as it was.
        press("apps");
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "appsStartBlank"));
        QCOMPARE(lit(), QStringList{"graph"});
        closeApps();
        QVERIFY(find(app.window, "canvas"));

        // 2. A plain graph with a node: This graph is lit, This app is dimmed and still works: it shows "No app yet" and opens nothing.
        app.workflows.newWorkflow();
        QVERIFY(!app.model.addNode("fugue/text-encode", 0, 0).isEmpty());
        QTRY_VERIFY(!rig.shelf.landing());
        QTRY_COMPARE(lit(), QStringList{"graph"});
        QVERIFY(find(app.window, "sideTab-app")->property("dim").toBool());
        press("app");
        QTRY_VERIFY(find(app.window, "noAppView"));
        QTRY_VERIFY(!app.canvas->isVisible());
        QCOMPARE(lit(), QStringList{"app"});
        QVERIFY(!app.model.appBuilder()->isOpen()); // a switch only switches
        // Its one button is the builder, as File > Make app… is: over the graph it works on, where cancelling leaves the person.
        tap(app.window, "noAppMake");
        QTRY_VERIFY(app.model.appBuilder()->isOpen());
        app.model.appBuilder()->cancel();
        QTRY_VERIFY(!app.model.appBuilder()->isOpen());
        QTRY_VERIFY(!find(app.window, "noAppView"));
        QCOMPARE(lit(), QStringList{"graph"});
        // The key does what This app does, then what This graph does.
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "noAppView"));
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(!find(app.window, "noAppView"));
        QTRY_VERIFY(app.canvas->isVisible());
        QCOMPARE(lit(), QStringList{"graph"});
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "noAppView"));
        QVERIFY(!app.model.appBuilder()->isOpen());
        press("graph");
        QTRY_VERIFY(!find(app.window, "noAppView"));

        // 3. The Apps window over that tab keeps it as it was, and offers no Start blank: This graph is the way back.
        press("apps");
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QCOMPARE(lit(), QStringList{"graph"});
        QVERIFY(!find(app.window, "appsStartBlank"));
        QVERIFY(app.canvas->isVisible());
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        QCOMPARE(app.workflows.count(), 2);
        closeApps();
        QVERIFY(app.commands.trigger("app.show-all")); // the key and File > All apps… are Apps
        QTRY_VERIFY(find(app.window, "appShelfView"));
        closeApps();
        QCOMPARE(app.model.nodes()->rowCount(), 1);
        QCOMPARE(lit(), QStringList{"graph"});

        // 4. An app workflow: This app is lit in the App view, with Results among the tools; This graph and the key flip it.
        QVERIFY(rig.shelf.choose("ready-app"));
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_COMPARE(lit(), QStringList{"app"});
        QVERIFY(find(app.window, "sideTab-results"));
        QVERIFY(!find(app.window, "sideTab-nodes"));
        QVERIFY(!find(app.window, "sideTab-app")->property("dim").toBool());
        QVERIFY(app.commands.entry("view.toggle-app").value("checked").toBool());
        press("graph");
        QTRY_VERIFY(app.canvas->isVisible());
        QTRY_VERIFY(!find(app.window, "appPage"));
        QCOMPARE(lit(), QStringList{"graph"});
        QVERIFY(find(app.window, "sideTab-nodes"));
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "appPage"));
        // The Apps window over the App view leaves the page and the bar as they are.
        press("apps");
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "appPage"));
        QCOMPARE(lit(), QStringList{"app"});
        QVERIFY(find(app.window, "sideTab-results"));
        closeApps();
        QVERIFY(find(app.window, "appPage"));
        QCOMPARE(lit(), QStringList{"app"});
        qDeleteAll(app.engine.rootObjects());
    }

    // A window with a workflow already open never has the shelf: no item, and the catalog is never read.
    void aWindowWithSomethingOpenHasNoShelfAndReadsNothing() {
        App app(load(R"({"fugue": 1, "graph": {"nodes": {"a": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {}}}}})"));
        int reads = 0;
        AppShelf shelf([&] { ++reads; return QVariantList(); }, [](const QString &) { return false; });
        QObject::connect(&app.workflows, &Workflows::tabsChanged, &shelf, [&] { shelf.setLanding(app.workflows.nothingOpen()); });
        app.appShelf = &shelf;
        QVERIFY(app.open());
        shelf.setLanding(app.workflows.nothingOpen());
        QVERIFY(find(app.window, "canvas"));
        QVERIFY(!find(app.window, "appShelfView"));
        QCOMPARE(reads, 0);
        qDeleteAll(app.engine.rootObjects());
    }

    // The shelf shows the window's cached cards (main.cpp's source): until their first read is done it says nothing (not "No apps
    // here yet"), then it says so when there are none.
    void anEmptyShelfSaysSoOnlyOnceTheCardsAreRead() {
        QTemporaryDir root;
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QVERIFY(!app.workflows.templatesKnown());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        showApps(app);
        QVERIFY(find(app.window, "appShelfView"));
        QVERIFY(!find(app.window, "appShelfEmpty"));
        QTRY_VERIFY(find(app.window, "appShelfEmpty"));
        QVERIFY(app.workflows.templatesKnown());
        qDeleteAll(app.engine.rootObjects());
    }
};

FUGUE_TEST_MAIN(TestAppShelfWindow, QGuiApplication)
#include "test_app_shelf_window.moc"
