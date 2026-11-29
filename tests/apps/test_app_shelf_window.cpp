// The apps shelf in the real window (#388, Main.qml, offscreen, QTest events only): a window with nothing open shows the shelf in
// the canvas's place, a ready app opens in the App view, a not-ready one opens the one Get ready sheet over its App view, Start
// blank gives the graph, File > Apps… is the same shelf over open tabs, and a window with a file open has no shelf at all. The
// cards' logic is test_app_shelf; this is only what QML wiring shows.

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickStyle>
#include <QtTest>

#include "../test_paths.h"
#include "../test_shard.h"
#include "../canvas/canvas_app.h"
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

// The performance budget's measure: the window is let to settle (no frame swapped for 300 ms; -1 if it never does within 10 s), then the
// frames it swaps in the next 500 ms are counted. Polled in 50 ms steps, not in fixed 500 ms windows.
int framesOnceSettled(QQuickWindow *window) {
    int frames = 0;
    const auto connection = QObject::connect(window, &QQuickWindow::frameSwapped, window, [&frames] { ++frames; });
    QElapsedTimer quietFor;
    quietFor.start();
    int seen = 0;
    bool settled = false;
    for (int waited = 0; waited < 10000 && !settled; waited += 50) {
        QTest::qWait(50);
        if (frames != seen) {
            seen = frames;
            quietFor.restart();
        }
        settled = quietFor.elapsed() >= 300;
    }
    int result = -1;
    if (settled) {
        frames = 0;
        QTest::qWait(500);
        result = frames;
    }
    QObject::disconnect(connection);
    return result;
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
        bindAppView(view, app.workflows, app.model, service, app.commands, runs);
        bindViewSwitch(shelf, view, app.commands);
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
        QTRY_VERIFY(find(app.window, "appShelfGrid"));
        find(app.window, "appShelfGrid")->forceActiveFocus(); // the search field's blinking cursor is a frame of its own
        QTest::mouseMove(app.window, QPoint(5, 5));
        const int frames = framesOnceSettled(app.window);
        QVERIFY2(frames >= 0, "the shelf never stopped drawing");
        QCOMPARE(frames, 0);
        qDeleteAll(app.engine.rootObjects());
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // Nothing open: the shelf lists the apps (not the plain templates), ready first. A ready one opens in the App view; the
    // shelf goes. A not-ready one opens its App view and the one Get ready sheet over it.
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
        QTRY_VERIFY(find(app.window, "appsHome"));
        QVERIFY(!find(app.window, "canvas"));
        QVERIFY(find(app.window, "appViewSwitch")); // always shown: on the shelf App is chosen (apps below)
        // The side strip runs to the shelf's foot, as it does beside the graph (owner, 2026-11-25: it stopped short).
        QQuickItem *strip = nullptr;
        QTRY_VERIFY((strip = find(app.window, "sideTabStrip")) != nullptr);
        QQuickItem *home = find(app.window, "appsHome");
        QTRY_COMPARE(qRound(strip->mapToScene(QPointF(0, strip->height())).y()), qRound(home->mapToScene(QPointF(0, home->height())).y()));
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
        QVERIFY(!find(app.window, "appsHome"));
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
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        tap(app.window, "appCard-ready-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(!find(app.window, "appsHome"));
        QCOMPARE(find(app.window, "appTitle")->property("title").toString(), QStringLiteral("Ready app"));
        QVERIFY(!app.workflows.readiness()->isOpen());
        qDeleteAll(app.engine.rootObjects());
    }

    // Start blank is the graph, and it stays so for the session; File > Apps… is the same shelf over what is open.
    void startBlankGivesTheGraphAndFileAppsIsTheSameShelf() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        QTRY_VERIFY(find(app.window, "appsStartBlank"));
        tap(app.window, "appsStartBlank");
        QTRY_VERIFY(!find(app.window, "appsHome"));
        QTRY_VERIFY(find(app.window, "canvas"));

        // Fugue's mark at the start of the window bar is the same command, in the graph too: it opens the shelf, Escape closes it.
        QVERIFY(find(app.window, "canvas"));
        tap(app.window, "fugueMark");
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!app.window->findChild<QObject *>("appsDialog")->property("visible").toBool());

        QVERIFY(app.commands.run("app.show-all"));
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        QVERIFY(app.window->findChild<QObject *>("appsDialog")->property("visible").toBool());
        tap(app.window, "appCard-ready-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(!app.window->findChild<QObject *>("appsDialog")->property("visible").toBool());
        qDeleteAll(app.engine.rootObjects());
    }

    // Open in Graph from the shelf's app gives the whole window back (the owner's report on #397): the canvas fitted to the
    // workflow's nodes, the window bar with its menus and tabs, no App page and no shelf.
    void openInGraphFromTheShelfShowsTheWholeWindow() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        QTRY_VERIFY(find(app.window, "appCard-ready-app"));
        app.window->resize(1500, 900); // the window is tiled to its place while the shelf hides the canvas, as on Hyprland
        QTRY_COMPARE(app.window->width(), 1500);
        tap(app.window, "appCard-ready-app");
        QTRY_VERIFY(find(app.window, "appPage"));
        saveGrab(app.window, "app-from-shelf");
        rig.view.openInGraph();
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(!find(app.window, "appPage"));
        QVERIFY(!find(app.window, "appsHome"));
        QTRY_VERIFY(find(app.window, "menuBar"));
        QVERIFY(find(app.window, "appViewSwitch")); // the way back to the App view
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
        QVERIFY(rig.shelf.isBookmarked("beta-app"));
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
        QVERIFY(!find(app.window, "appsHome"));
        qDeleteAll(app.engine.rootObjects());
    }


    // FUGUE_SHOT_DIR=<dir>: the shelf at home, the Apps dialog over a graph and the Templates window, at 1888x971 and 900x700, over
    // the bundled templates (their moving previews stay on the poster here: the clip needs the window to be the active one).
    // FUGUE_SHOT_THEME (default tokyo-night) and FUGUE_SHOT_LOOK ("preset=flat;frost=0") as test_app_window's. For looking.
    void theShelfAndTemplatesInTwoSizes() {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString themeName = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG");
        const QString out = QString::fromLocal8Bit(dir) + "/" + themeName + (tag.isEmpty() ? QString() : "-" + tag);
        QDir().mkpath(out);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"), {}, Look{themeName, 12});
        Rig rig(app);
        app.workflows.setTemplateRoots({{(fugueSourceDir() + QStringLiteral("/templates")), false}});
        QVERIFY(app.open());
        for (const QString &part : qEnvironmentVariable("FUGUE_SHOT_LOOK").split(';', Qt::SkipEmptyParts)) {
            const QStringList kv = part.split('=');
            QVERIFY(kv.size() == 2);
            QCOMPARE(kv[0] == "preset" ? app.settings.applyLookPreset(kv[1]) : app.settings.set(kv[0], kv[1].toDouble()), QString());
        }
        rig.shelf.toggleBookmark("remove-background"); // one pinned, to see it
        rig.shelf.setLanding(app.workflows.nothingOpen());
        const auto grab = [&](const QString &name) {
            QTest::qWait(400); // the pictures decode, the frosted buttons measure
            test_support::grab(app.window).save(out + "/" + name + ".png");
        };
        const QList<QSize> sizes{QSize(1888, 971), QSize(900, 700)};
        const auto suffixOf = [](const QSize &size) { return QString("-%1x%2").arg(size.width()).arg(size.height()); };
        for (const QSize &size : sizes) {
            app.window->resize(size);
            QTRY_COMPARE(app.window->width(), size.width());
            QTRY_VERIFY(find(app.window, "appsHome"));
            QTRY_VERIFY(find(app.window, "appCard-remove-background"));
            grab("shelf-home" + suffixOf(size));
            if (QQuickItem *card = find(app.window, "appCard-image-upscale")) { // the pointer on a card: its buttons show
                QTest::mouseMove(app.window, card->mapToScene(QPointF(card->width() / 2, card->height() / 3)).toPoint());
                grab("shelf-hover" + suffixOf(size));
            }
            QTest::mouseMove(app.window, QPoint(2, 2));
        }
        tap(app.window, "appsStartBlank");
        QTRY_VERIFY(find(app.window, "canvas"));
        for (const QSize &size : sizes) {
            app.window->resize(size);
            QTRY_COMPARE(app.window->width(), size.width());
            QVERIFY(app.commands.run("app.show-all"));
            QTRY_VERIFY(app.window->findChild<QObject *>("appsDialog")->property("opened").toBool());
            grab("apps-dialog" + suffixOf(size));
            QTest::keyClick(app.window, Qt::Key_Escape);
            QTRY_VERIFY(!app.window->findChild<QObject *>("appsDialog")->property("visible").toBool());
            QVERIFY(app.commands.run("file.templates"));
            QTRY_VERIFY(app.window->findChild<QObject *>("templatesDialog")->property("opened").toBool());
            QTRY_VERIFY(find(app.window, "templatesGrid"));
            grab("templates" + suffixOf(size));
            QTest::keyClick(app.window, Qt::Key_Escape);
            QTRY_VERIFY(!app.window->findChild<QObject *>("templatesDialog")->property("visible").toBool());
        }
        qDeleteAll(app.engine.rootObjects());
    }


    // Community templates (11.10): the card's chip, the details' line and the Community chip that hides them. The pictures with
    // FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>]: the Browse templates window with the badge, with the
    // filter turned off, and the details; the cards without the mark are the "without" of each.
    void communityTemplatesWearTheChipAndTheFilterHidesThem() {
        QTemporaryDir root;
        const QString bundled = fugueSourceDir() + QStringLiteral("/templates");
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
                if (QString(id) == "flux2-klein-4b")
                    json.insert("community", QJsonObject{{"author", "Bo"}}); // no issue: no link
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
        QTRY_COMPARE(app.workflows.tabs().at(app.workflows.current()).toMap().value("title").toString(), QString("FLUX.2 Klein 4B"));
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
    void theHeaderButtonsAreReachableByTab_data() {
        QTest::addColumn<QString>("preset");
        QTest::newRow("calm") << "calm";
        QTest::newRow("flat") << "flat";
    }
    void theHeaderButtonsAreReachableByTab() {
        QFETCH(QString, preset);
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        QCOMPARE(app.settings.applyLookPreset(preset), QString());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        QQuickItem *search = nullptr;
        QTRY_VERIFY((search = find(app.window, "appsSearch")) && search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Backtab);
        QTRY_VERIFY2(app.window->activeFocusItem() && app.window->activeFocusItem()->objectName() == "appsStartBlank",
                     qPrintable(app.window->activeFocusItem() ? app.window->activeFocusItem()->objectName() : "none"));
        QTest::keyClick(app.window, Qt::Key_Backtab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsBrowseTemplates"));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsStartBlank"));
        QTest::keyClick(app.window, Qt::Key_Tab); // round: the search, the cards, the header again
        QTRY_VERIFY(search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(find(app.window, "appShelfGrid")->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsBrowseTemplates"));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(app.window->activeFocusItem()->objectName(), QString("appsStartBlank"));
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(!find(app.window, "appsHome"));
        qDeleteAll(app.engine.rootObjects());
    }

    // The performance budget (docs/canvas-look.md 20.17, #467): a settled shelf swaps no frame, in the Calm and the Flat look (the moving
    // previews play only when hovered or focused; none is here).
    // One function per look (not a data row), so the two are separate shards.
    void anIdleShelfDoesNotRedrawCalm() { idleShelfDoesNotRedraw("calm"); }
    void anIdleShelfDoesNotRedrawFlat() { idleShelfDoesNotRedraw("flat"); }

    // The Templates window by keys alone (the epic's keyboard rule, #467): it opens with the search focused, Down enters the grid, Enter
    // opens the card's template, Escape closes it and gives the focus back to what opened it.
    void theTemplatesWindowIsKeyboardOnly() {
        QTemporaryDir root;
        makeApp(root.path(), "alpha-app", "Alpha app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        QQuickItem *shelfSearch = nullptr;
        QTRY_VERIFY((shelfSearch = find(app.window, "appsSearch")) && shelfSearch->hasActiveFocus());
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
        QTRY_VERIFY(shelfSearch->hasActiveFocus());
        qDeleteAll(app.engine.rootObjects());
    }

    // A click in the Templates window acts there and nothing else (owner, 2026-11-26: "it also opens the app that happens to be
    // behind the template tile"). A window just started, on the shelf; the side strip's Templates tab opens the window over it, as
    // a person does. A category tab, then a card, each over another app's card on the shelf under it, is clicked: the tab only
    // filters, the card opens its own template, and the shelf's card under them never opens. Each app has a category of its own,
    // so the tabs reach down over the shelf's first row.
    void aClickInTheTemplatesWindowOpensNothingOnTheShelfUnderIt() {
        QTemporaryDir root;
        for (int i = 0; i < 6; ++i) {
            makeApp(root.path(), QString("app-%1").arg(i), QString("App %1").arg(i), false);
            write(root.path() + QString("/app-%1/template.json").arg(i),
                  QJsonObject{{"title", QString("App %1").arg(i)}, {"category", QString("kind-%1").arg(i)},
                              {"app", QJsonObject{{"title", QString("App %1").arg(i)}, {"summary", "Does it"}}}});
        }
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.nothingOpen());
        QTRY_VERIFY(find(app.window, "appCard-app-5"));
        test_support::grab(app.window); // laid out
        QList<QRectF> shelf;
        for (int i = 0; i < 6; ++i) {
            QQuickItem *card = find(app.window, QString("appCard-app-%1").arg(i));
            QVERIFY(card);
            shelf << card->mapRectToScene(QRectF(QPointF(), card->size()));
        }
        // The middle of the first of these items that lies over a shelf card other than `own`'s, or a null point.
        const auto overTheShelf = [&](const QString &pattern, int *index) {
            for (int i = 0; i < 6; ++i) {
                QQuickItem *item = find(app.window, pattern.arg(i));
                if (!item)
                    continue;
                const QPointF middle = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
                for (int j = 0; j < shelf.size(); ++j)
                    if (j != i && shelf[j].contains(middle)) {
                        *index = i;
                        return middle.toPoint();
                    }
            }
            return QPoint();
        };

        tap(app.window, "sideTab-templates");
        QObject *dialog = nullptr;
        QTRY_VERIFY((dialog = app.window->findChild<QObject *>("templatesDialog")) && dialog->property("opened").toBool());
        QTRY_VERIFY(find(app.window, "templateCard-app-0"));
        QTRY_VERIFY(find(app.window, "templatesCategory-kind-5"));
        test_support::grab(app.window);

        int kind = -1;
        const QPoint tabAt = overTheShelf(QStringLiteral("templatesCategory-kind-%1"), &kind);
        QVERIFY2(!tabAt.isNull(), "a category tab lies over an app's card");
        QTest::mouseMove(app.window, tabAt);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, tabAt);
        QTRY_COMPARE(dialog->property("category").toString(), QString("kind-%1").arg(kind));
        QTest::qWait(50); // a stray tap opens at once (Workflows::openTemplateWithFiles)
        QVERIFY(app.workflows.nothingOpen());
        QVERIFY(dialog->property("opened").toBool());
        dialog->setProperty("category", QString()); // every card again
        test_support::grab(app.window);

        int chosen = -1;
        const QPoint cardAt = overTheShelf(QStringLiteral("templateCard-app-%1"), &chosen);
        QVERIFY2(!cardAt.isNull(), "a template card lies over another app's card");
        QTest::mouseMove(app.window, cardAt);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, cardAt);
        QTRY_VERIFY(!dialog->property("visible").toBool()); // the fade has ended
        QTest::qWait(50);
        QCOMPARE(app.workflows.count(), 1);
        QCOMPARE(app.workflows.tabs().first().toMap().value("title").toString(), QString("App %1").arg(chosen));
        qDeleteAll(app.engine.rootObjects());
    }

    // The App | Graph switch in its four states (owner 2026-11-25): which segment is chosen, what pressing the other does, and that
    // Ctrl+Alt+A (view.toggle-app) does the same.
    void theSwitchIsAlwaysThereAndTheOtherSegmentDoesWhatTheStateNeeds() {
        QTemporaryDir root;
        makeApp(root.path(), "ready-app", "Ready app", false);
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.open());
        rig.shelf.setLanding(app.workflows.currentIsPristine());
        const auto chosen = [&] { return find(app.window, "appViewSwitchApp")->property("chosen").toBool(); };

        // 1. The shelf: App chosen; pressing App does nothing; Graph is Start blank; the Window menu row is checked.
        QTRY_VERIFY(find(app.window, "appsHome"));
        QTRY_VERIFY(find(app.window, "appViewSwitch"));
        QVERIFY(chosen());
        QCOMPARE(find(app.window, "appViewSwitchApp")->property("modelData").toString(), QString("App"));
        QVERIFY(app.commands.entry("view.toggle-app").value("checked").toBool());
        QVERIFY(!app.commands.isEnabled("view.toggle-app-inputs")); // the App view's panel: nothing to show on the shelf
        tap(app.window, "appViewSwitchApp");
        QVERIFY(rig.shelf.atHome());
        tap(app.window, "appViewSwitchGraph");
        QTRY_VERIFY(!find(app.window, "appsHome"));
        QTRY_VERIFY(find(app.window, "canvas"));

        // 4. The empty graph Start blank gave: Graph chosen; Graph does nothing; App brings the shelf back, for this tab.
        QVERIFY(!chosen());
        QVERIFY(!app.commands.entry("view.toggle-app").value("checked").toBool());
        tap(app.window, "appViewSwitchGraph");
        QVERIFY(find(app.window, "canvas"));
        tap(app.window, "appViewSwitchApp");
        QTRY_VERIFY(find(app.window, "appsHome"));
        QTRY_VERIFY(chosen());
        QVERIFY(app.commands.trigger("view.toggle-app")); // the key does what the other segment does: Start blank
        QTRY_VERIFY(!find(app.window, "appsHome"));
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "appsHome"));

        // 3. A plain graph with a node: Graph chosen; App opens the builder; cancelling leaves Graph chosen.
        tap(app.window, "appViewSwitchGraph");
        QTRY_VERIFY(find(app.window, "canvas"));
        app.workflows.newWorkflow();
        QVERIFY(!app.model.addNode("fugue/text-encode", 0, 0).isEmpty());
        QTRY_VERIFY(!rig.shelf.landing());
        QVERIFY(!chosen());
        // It says so before the click: "Make app…", not "App", which reads as a view to switch to (owner, 2026-11-26).
        QTRY_COMPARE(find(app.window, "appViewSwitchApp")->property("modelData").toString(), QString("Make app…"));
        tap(app.window, "appViewSwitchGraph");
        QVERIFY(!app.model.appBuilder()->isOpen());
        tap(app.window, "appViewSwitchApp");
        QTRY_VERIFY(app.model.appBuilder()->isOpen());
        app.model.appBuilder()->cancel();
        QTRY_VERIFY(!app.model.appBuilder()->isOpen());
        QVERIFY(!chosen());
        QVERIFY(app.commands.trigger("view.toggle-app")); // Ctrl+Alt+A: the builder too
        QTRY_VERIFY(app.model.appBuilder()->isOpen());
        app.model.appBuilder()->cancel();

        // 2. An app workflow: as before; App is chosen in the App view.
        QVERIFY(rig.shelf.choose("ready-app"));
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(chosen());
        tap(app.window, "appViewSwitchGraph");
        QTRY_VERIFY(find(app.window, "canvas"));
        QVERIFY(!chosen());
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "appPage"));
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
        QVERIFY(!shelf.atHome());
        QVERIFY(find(app.window, "canvas"));
        QVERIFY(!find(app.window, "appsHome"));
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
        QVERIFY(find(app.window, "appsHome"));
        QVERIFY(!find(app.window, "appShelfEmpty"));
        QTRY_VERIFY(find(app.window, "appShelfEmpty"));
        QVERIFY(app.workflows.templatesKnown());
        qDeleteAll(app.engine.rootObjects());
    }
};

FUGUE_TEST_MAIN(TestAppShelfWindow, QGuiApplication)
#include "test_app_shelf_window.moc"
