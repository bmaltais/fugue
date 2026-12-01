// The left bar in the real window (docs/ui-ergonomics.md, 2026-12-01; SideTabStrip.qml, Main.qml, offscreen, QTest events only): the keys
// along it, the corner list of This app (the arrow, a right click, the keys), the ring for keys only, the names and the checked state for
// assistive tools, the divider's colour, the mirror in right-to-left, a hidden bar and focus mode. What the rows hold and which is lit is
// test_side_panels and test_window_view; what each view switch does is test_app_shelf_window. Pictures of the bar (dark, light, right to
// left; the graph, the library, the App view, No app yet, the corner list, a narrow window): FUGUE_SHOT_DIR=<folder>, skipped otherwise.

#include <QAccessible>
#include <QJsonDocument>
#include <QQuickStyle>
#include <QtTest>

#include "../canvas/canvas_app.h"
#include "../test_shard.h"
#include "../window_grab.h"
#include "apps/app_launcher.h"
#include "apps/app_shelf.h"
#include "apps/app_window.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

using namespace canvas_test;
using namespace fugue;

namespace {

const char *appJson = R"({"fugue": 1,
  "app": {"format": 1, "title": "Restyle", "description": "Paints a picture in a style.", "defaultView": "app",
          "inputs": [{"role": "prompt", "targets": ["encode.prompt"], "label": "Prompt"}], "outputs": [{"node": "save"}]},
  "graph": {"nodes": {
    "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "old words"}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}}},
  "layout": {"nodes": {"encode": {"pos": [60, 80]}, "save": {"pos": [360, 80]}}}})";

QByteArray plainJson() {
    QJsonObject json = QJsonDocument::fromJson(appJson).object();
    json.remove("app");
    return QJsonDocument(json).toJson();
}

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
QQuickItem *find(QQuickWindow *window, const QString &name) { return shown(window->contentItem(), name); }
QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

// What main.cpp ties: the runs (never started), the App view, the shelf, the launcher (it spawns nothing; what it was asked is kept) and the bar.
struct Rig {
    RunSetup setup;
    RunService service;
    CanvasRuns runs;
    AppView view;
    AppShelf shelf;
    QTemporaryDir data;
    QList<QStringList> spawned;
    AppLauncher launcher;
    App &owner;

    ~Rig() { owner.closeWindow(); }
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
          view([](const RunRequest &) { return QStringLiteral("r1"); }, [](const QString &) {}, &app.registry),
          shelf([&app] { return app.workflows.cachedTemplates(); }, [&app](const QString &id) { return app.workflows.openTemplateById(id); }),
          launcher(&view, &app.workflows, {}, &app.registry, LauncherEntries(data.path(), "fugue"),
                   [this](const QStringList &arguments) { spawned << arguments; return true; }),
          owner(app) {
        runs.registerCommands(app.commands);
        app.runs = &runs;
        bindAppView(view, app.workflows, app.model, service, app.commands, runs);
        bindLeftBar(&app.sidePanels, shelf, view, app.workflows, &launcher, app.commands);
        QObject::connect(&app.workflows, &Workflows::tabsChanged, &shelf, [this, &app] { shelf.setLanding(app.workflows.currentIsPristine()); });
        app.appView = &view;
        app.appShelf = &shelf;
        app.appLauncher = &launcher;
    }
};

} // namespace

class TestLeftBarWindow : public QObject {
    Q_OBJECT

    static QQuickItem *row(App &app, const char *tab) { return find(app.window, QString("sideTab-") + tab); }
    static void click(App &app, QQuickItem *item, Qt::MouseButton button = Qt::LeftButton) {
        QTest::mouseMove(app.window, centerOf(item));
        QTest::mouseClick(app.window, button, {}, centerOf(item));
    }
    static bool lit(App &app, const char *tab) { return row(app, tab)->property("open").toBool(); }
    static QObject *cornerMenu(App &app) { return app.window->findChild<QObject *>("sideCornerMenu"); }
    static bool cornerOpen(App &app) { return cornerMenu(app) && cornerMenu(app)->property("shown").toBool(); }
    static QStringList cornerRows(App &app) {
        QStringList ids;
        for (const QVariant &item : cornerMenu(app)->property("items").toList())
            ids << item.toMap().value("command").toString();
        return ids;
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void upAndDownHomeAndEndMoveAlongTheBarAndEnterAndSpacePress() {
        App app(load(appJson));
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "appPage"));
        QQuickItem *apps = row(app, "apps");
        apps->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(apps->hasActiveFocus());
        app.key(Qt::Key_Down);
        QVERIFY(row(app, "templates")->hasActiveFocus());
        app.key(Qt::Key_Down);
        QVERIFY(row(app, "app")->hasActiveFocus());
        app.key(Qt::Key_Down);
        QVERIFY(row(app, "graph")->hasActiveFocus());
        app.key(Qt::Key_Down); // the App view's tools: Results, then Settings at the foot
        QVERIFY(row(app, "results")->hasActiveFocus());
        app.key(Qt::Key_Up);
        QVERIFY(row(app, "graph")->hasActiveFocus());
        app.key(Qt::Key_End);
        QVERIFY(row(app, "settings")->hasActiveFocus());
        app.key(Qt::Key_Down); // the end of the bar stays where it is
        QVERIFY(row(app, "settings")->hasActiveFocus());
        app.key(Qt::Key_Home);
        QVERIFY(apps->hasActiveFocus());
        // Enter and Space press: This graph from the App view, then This app back.
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Down);
        QVERIFY(row(app, "graph")->hasActiveFocus());
        app.key(Qt::Key_Return);
        QTRY_VERIFY(app.canvas->isVisible());
        QTRY_VERIFY(lit(app, "graph"));
        row(app, "graph")->forceActiveFocus(Qt::TabFocusReason);
        app.key(Qt::Key_Up);
        QVERIFY(row(app, "app")->hasActiveFocus());
        app.key(Qt::Key_Space);
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(lit(app, "app"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theRingIsForTheKeysAndAClickDrawsNone() {
        App app(load(plainJson()));
        Rig rig(app);
        QVERIFY(app.open());
        QQuickItem *nodes = row(app, "nodes");
        QVERIFY(nodes);
        click(app, row(app, "models")); // opens the panel; the pointer made the focus: no ring
        QTRY_VERIFY(app.sidePanels.tab() == "models");
        // A lit view and an open panel each wear the bar: two of them, one beside This graph and one beside Models.
        QQuickItem *strip = find(app.window, "sideTabStrip");
        int bars = 0;
        for (QQuickItem *child : strip->childItems())
            if (child->objectName() == "sideTabBar")
                ++bars;
        QTRY_COMPARE(bars, 2);
        QCOMPARE(row(app, "models")->property("border").value<QObject *>()->property("width").toInt(), 0);
        row(app, "templates")->forceActiveFocus(Qt::TabFocusReason);
        app.key(Qt::Key_Down); // a key: the ring is drawn on the row it reached
        QVERIFY(row(app, "app")->hasActiveFocus());
        QTRY_COMPARE(row(app, "app")->property("border").value<QObject *>()->property("width").toInt(), 2);
        click(app, row(app, "templates"));
        QCOMPARE(row(app, "app")->property("border").value<QObject *>()->property("width").toInt(), 0);
    }

    void theNamesTheCheckedStateAndTheDimmedRowAreForAssistiveTools() {
        App app(load(plainJson()));
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(lit(app, "graph"));
        const auto access = [&](const char *tab) { return QAccessible::queryAccessibleInterface(row(app, tab)); };
        QCOMPARE(access("apps")->text(QAccessible::Name), QString("Apps"));
        QCOMPARE(access("graph")->text(QAccessible::Name), QString("This graph"));
        QCOMPARE(access("app")->text(QAccessible::Name), QString("This app"));
        QCOMPARE(access("workflows")->text(QAccessible::Name), QString("Workflows"));
        QCOMPARE(access("graph")->role(), QAccessible::Button);
        QVERIFY(access("graph")->state().checkable);
        QVERIFY(access("graph")->state().checked);
        QVERIFY(access("app")->state().checkable);
        QVERIFY(!access("app")->state().checked);
        QVERIFY(!access("templates")->state().checkable); // an action is a plain button
        QVERIFY(!access("settings")->state().checkable);
        // The dimmed row is described by its tip, which says why, and has the key.
        QCOMPARE(access("app")->text(QAccessible::Description), QString("This app: none yet. Press to make one (Ctrl+Alt+A)"));
        QCOMPARE(access("graph")->text(QAccessible::Description), QString("This graph: this workflow's nodes (Ctrl+Alt+A)"));
        QCOMPARE(access("apps")->text(QAccessible::Description), QString("Apps: the library, to open or start one (Ctrl+Shift+A)"));
        click(app, row(app, "app"));
        QTRY_VERIFY(lit(app, "app"));
        QVERIFY(access("app")->state().checked);
        QVERIFY(!access("graph")->state().checked);
    }

    void theLinesBetweenGroupsAreTheThemesTextColour() {
        App app(load(appJson), {}, Look{"tokyo-night", 12});
        QVERIFY(app.open());
        QQuickItem *strip = find(app.window, "sideTabStrip");
        QVERIFY(strip);
        const QColor text = strip->property("look").value<QObject *>()->property("text").value<QColor>();
        int lines = 0;
        for (QQuickItem *child : strip->childItems())
            if (child->objectName() == "sideTabDivider") {
                ++lines;
                QCOMPARE(child->property("color").value<QColor>(), text);
                QCOMPARE(child->height(), 1.0);
            }
        QCOMPARE(lines, 2);
    }

    void theCornerArrowOpensTheListAndDoesNotSwitch() {
        App app(load(plainJson()));
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(lit(app, "graph"));
        QQuickItem *corner = find(app.window, "sideTabCorner");
        QVERIFY(corner);
        QVERIFY(corner->width() >= 22); // a target of its own: 5.5u
        QVERIFY(corner->height() >= 22);
        // On a plain graph: Make app…, Export for sharing…, and Open in its own window greyed (nothing to open).
        click(app, corner);
        QTRY_VERIFY(cornerOpen(app));
        QCOMPARE(cornerRows(app), (QStringList{"app.make", "file.export-share", "app.open-own-window"}));
        QVERIFY(!app.commands.isEnabled("app.open-own-window")); // greyed: a plain graph has no window of its own to open
        QVERIFY(lit(app, "graph")); // the press on the arrow switched nothing
        QVERIFY(cornerMenu(app)->property("x").toReal() >= find(app.window, "sideTabStrip")->width()); // beside the bar, over no row
        QVERIFY(!find(app.window, "noAppView"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!cornerOpen(app));
        // A click on the row itself, beside the arrow, switches.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, row(app, "app")->mapToScene(QPointF(10, 10)).toPoint());
        QTRY_VERIFY(find(app.window, "noAppView"));
        QVERIFY(!cornerOpen(app));
    }

    void aRightClickAndTheKeysOpenTheListOfAnAppAndItsOwnWindowIsStarted() {
        QTemporaryDir root;
        {
            QDir().mkpath(root.path() + "/restyle");
            QFile flow(root.path() + "/restyle/workflow.fugue");
            QVERIFY(flow.open(QIODevice::WriteOnly));
            flow.write(appJson);
            QFile info(root.path() + "/restyle/template.json");
            QVERIFY(info.open(QIODevice::WriteOnly));
            info.write(R"({"title": "Restyle", "description": "Paints.", "app": {"title": "Restyle", "summary": "Paints."}})");
        }
        App app(load(appJson));
        Rig rig(app);
        app.workflows.setTemplateRoots({{root.path(), false}});
        QVERIFY(app.workflows.openTemplateById("restyle"));
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_VERIFY(lit(app, "app"));
        click(app, row(app, "app"), Qt::RightButton);
        QTRY_VERIFY(cornerOpen(app));
        QCOMPARE(cornerRows(app), (QStringList{"app.edit", "file.export-share", "app.open-own-window"}));
        QVERIFY(app.commands.isEnabled("app.open-own-window"));
        QVERIFY(lit(app, "app"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!cornerOpen(app));
        // The keys: Menu, Shift+F10 and Alt+Down on the focused row; Down alone is the bar's.
        row(app, "app")->forceActiveFocus(Qt::TabFocusReason);
        for (const auto &[key, modifiers] : {std::pair{Qt::Key_Menu, Qt::KeyboardModifiers()}, {Qt::Key_F10, Qt::ShiftModifier},
                                             {Qt::Key_Down, Qt::AltModifier}}) {
            app.key(key, modifiers);
            QTRY_VERIFY2(cornerOpen(app), qPrintable(QString::number(key)));
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!cornerOpen(app));
            QVERIFY(row(app, "app")->hasActiveFocus());
        }
        app.key(Qt::Key_Down);
        QVERIFY(!cornerOpen(app));
        QVERIFY(row(app, "graph")->hasActiveFocus());
        // Open in its own window (the list's third row is this command) starts `fugue --app <ref>`.
        QVERIFY(app.commands.trigger("app.open-own-window"));
        QCOMPARE(rig.spawned.size(), 1);
        QCOMPARE(rig.spawned.first(), (QStringList{"--app", "restyle"}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aHiddenBarAndFocusModeTakeItAwayAndTheKeyStillSwitches() {
        App app(load(appJson));
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "appPage"));
        QVERIFY(find(app.window, "sideTabStrip"));
        app.chrome.setVisible("side-tabs", false); // View > Bars and panels
        QTRY_VERIFY(!find(app.window, "sideTabStrip"));
        QVERIFY(find(app.window, "appPage"));
        QVERIFY(app.commands.trigger("view.toggle-app")); // Ctrl+Alt+A still works
        QTRY_VERIFY(app.canvas->isVisible());
        app.chrome.setVisible("side-tabs", true);
        QTRY_VERIFY(find(app.window, "sideTabStrip"));
        QVERIFY(lit(app, "graph"));
        app.commands.run("view.focus-mode");
        QTRY_VERIFY(!find(app.window, "sideTabStrip"));
        QVERIFY(app.commands.trigger("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "appPage") || find(app.window, "areaHeader-1") == nullptr); // the App view, with no bar over it
        app.commands.run("view.focus-mode");
        QTRY_VERIFY(find(app.window, "sideTabStrip"));
        QVERIFY(lit(app, "app"));
    }

    void inRightToLeftTheBarIsAtTheRightEdgeWithItsMarksAndTheArrowOnTheOuterSide() {
        {
            App app(load(appJson));
            Rig rig(app);
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
            QVERIFY(app.open());
            QTRY_VERIFY(find(app.window, "appPage"));
            QQuickItem *strip = find(app.window, "sideTabStrip");
            QVERIFY(strip);
            const QPointF at = strip->mapToScene(QPointF(0, 0));
            QTRY_COMPARE(strip->mapToScene(QPointF(0, 0)).x(), app.window->width() - strip->width());
            Q_UNUSED(at);
            // The lit bar is on the outer (right) edge, the arrow in the row's outer bottom corner, the rows span the bar.
            QQuickItem *bar = find(app.window, "sideTabBar");
            QVERIFY(bar);
            QCOMPARE(bar->x() + bar->width(), strip->width());
            QQuickItem *corner = find(app.window, "sideTabCorner");
            QVERIFY(corner);
            QCOMPARE(corner->x(), 1.0); // the end corner of a mirrored row is on the left, away from the hairline's side
            QVERIFY(row(app, "app")->x() >= 1.0);
            // The page is on the start side of the bar, not under it.
            QQuickItem *page = find(app.window, "appPage");
            QVERIFY(page->mapToScene(QPointF(page->width(), 0)).x() <= strip->mapToScene(QPointF(0, 0)).x() + 0.5);
        }
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);
    }

    void theLeastWindowKeepsTheCanvasItsLeastWidthAndEveryRowInsideTheBar() {
        App app(load(plainJson()));
        Rig rig(app);
        app.sidePanels.setTab("workflows");
        app.sidePanels.setWidth(600);
        QVERIFY(app.open());
        app.window->resize(640, 460);
        QTRY_COMPARE(app.window->width(), 640);
        QTRY_VERIFY(app.canvas->width() >= 160 - 1);
        QQuickItem *strip = find(app.window, "sideTabStrip");
        for (const QVariant &entry : app.sidePanels.panels()) {
            QQuickItem *tab = row(app, qPrintable(entry.toMap().value("tab").toString()));
            QTRY_VERIFY(tab->mapToItem(strip, QPointF(0, tab->height())).y() <= strip->height());
        }
    }

    // FUGUE_SHOT_DIR=<folder>: the bar in each view, dark and light, and right to left (dark), as pictures to look at.
    void thePicturesOfTheBar() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        struct Variant {
            const char *tag;
            const char *theme;
            bool rtl;
        };
        for (const Variant &variant : {Variant{"dark", "tokyo-night", false}, Variant{"light", "catppuccin-latte", false},
                                       Variant{"dark-rtl", "tokyo-night", true}}) {
            QTemporaryDir root;
            QDir().mkpath(root.path() + "/restyle");
            {
                QFile flow(root.path() + "/restyle/workflow.fugue");
                QVERIFY(flow.open(QIODevice::WriteOnly));
                flow.write(appJson);
                QFile info(root.path() + "/restyle/template.json");
                QVERIFY(info.open(QIODevice::WriteOnly));
                info.write(R"({"title": "Restyle", "description": "Paints.", "app": {"title": "Restyle", "summary": "Paints a picture in a style."}})");
            }
            App app(load(appJson), {}, Look{variant.theme, 12});
            Rig rig(app);
            app.workflows.setTemplateRoots({{root.path(), false}});
            if (variant.rtl)
                QGuiApplication::setLayoutDirection(Qt::RightToLeft);
            QVERIFY(app.open());
            app.window->resize(1100, 720);
            QTRY_COMPARE(app.window->width(), 1100);
            const auto shot = [&](const char *name) {
                QTest::qWait(350);
                test_support::grab(app.window).save(QString("%1/%2-%3.png").arg(out, name, variant.tag));
            };
            QTRY_VERIFY(find(app.window, "appPage"));
            shot("app-view");
            click(app, row(app, "graph"));
            QTRY_VERIFY(app.canvas->isVisible());
            QTest::mouseMove(app.window, QPoint(700, 500));
            shot("graph");
            click(app, row(app, "nodes"));
            QTRY_VERIFY(find(app.window, "nodeLibrary"));
            shot("graph-nodes-open");
            click(app, row(app, "nodes"));
            click(app, find(app.window, "sideTabCorner"));
            QTRY_VERIFY(cornerOpen(app));
            shot("corner-list-app");
            app.key(Qt::Key_Escape);
            click(app, row(app, "apps"));
            QTRY_VERIFY(find(app.window, "appsHome"));
            QTest::mouseMove(app.window, QPoint(700, 700));
            shot("library");
            click(app, row(app, "graph"));
            app.workflows.newWorkflow();
            QVERIFY(!app.model.addNode("fugue/text-encode", 60, 80).isEmpty());
            QVERIFY(!app.model.addNode("fugue/save-image", 360, 80).isEmpty());
            QTRY_VERIFY(!find(app.window, "appsHome"));
            QTest::mouseMove(app.window, QPoint(700, 600));
            shot("plain-graph");
            click(app, find(app.window, "sideTabCorner"));
            QTRY_VERIFY(cornerOpen(app));
            shot("corner-list-plain");
            app.key(Qt::Key_Escape);
            click(app, row(app, "app"));
            QTRY_VERIFY(find(app.window, "noAppView"));
            QTest::mouseMove(app.window, QPoint(700, 700));
            shot("no-app-yet");
            app.window->resize(640, 460);
            QTRY_COMPARE(app.window->width(), 640);
            click(app, row(app, "graph"));
            QTRY_VERIFY(app.canvas->isVisible());
            QTest::mouseMove(app.window, QPoint(500, 400));
            shot("narrow-graph");
            QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        }
    }
};

FUGUE_TEST_MAIN(TestLeftBarWindow, QGuiApplication)
#include "test_left_bar_window.moc"
