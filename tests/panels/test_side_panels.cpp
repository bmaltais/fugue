// What the side panels remember (#56): the open one, its side and its width, kept between runs,
// and the two commands that toggle them.

#include <QTemporaryDir>
#include <QtTest>

#include "commands/command_registry.h"
#include "menu/menu_commands.h"
#include "panels/chrome_visibility.h"
#include "panels/side_panels.h"

using namespace fugue;

class TestSidePanels : public QObject {
    Q_OBJECT

    static bool checked(const CommandRegistry &commands, const QString &id) {
        return commands.entry(id).value("checked").toBool();
    }

    static QStringList tabsOf(const QVariantList &rows) {
        QStringList tabs;
        for (const QVariant &row : rows)
            tabs << row.toMap().value("tab").toString();
        return tabs;
    }
    static QVariantMap rowOf(const QVariantList &rows, const QString &tab) {
        for (const QVariant &row : rows)
            if (row.toMap().value("tab").toString() == tab)
                return row.toMap();
        return {};
    }
    static QStringList litTabs(const QVariantList &rows) {
        QStringList lit;
        for (const QVariant &row : rows)
            if (row.toMap().value("kind") == "view" && row.toMap().value("open").toBool())
                lit << row.toMap().value("tab").toString();
        return lit;
    }
private slots:
    void oneIsOpenAtATimeAndTheSameKeyCloses() {
        SidePanels panels({});
        QSignalSpy focus(&panels, &SidePanels::focusRequested);
        panels.toggle("nodes");
        QCOMPARE(panels.tab(), QString("nodes"));
        panels.toggle("workflows");
        QCOMPARE(panels.tab(), QString("workflows"));
        panels.toggle("workflows");
        QCOMPARE(panels.tab(), QString());
        QCOMPARE(focus.count(), 2); // closing asks for nothing
    }
    void anUnknownTabIsNone() {
        SidePanels panels({});
        panels.setTab("nodes");
        panels.setTab("assets");
        QCOMPARE(panels.tab(), QString());
    }
    void widthStaysInsideItsBounds() {
        SidePanels panels({});
        panels.setWidth(10);
        QCOMPARE(panels.width(), int(SidePanels::kMinWidth));
        panels.setWidth(5000);
        QCOMPARE(panels.width(), int(SidePanels::kMaxWidth));
    }
    void itIsKeptBetweenRuns() {
        QTemporaryDir dir;
        {
            ChromeVisibility chrome(dir.filePath("chrome.json"));
            SidePanels panels(dir.filePath("side-panels.json"), &chrome);
            panels.setTab("workflows");
            panels.setDock("right");
            panels.setWidth(333);
            panels.setAppWidth(-5);
            QCOMPARE(panels.appWidth(), 0); // automatic
            panels.setAppWidth(420); // the App view's inputs panel, dragged
        }
        ChromeVisibility chrome(dir.filePath("chrome.json"));
        SidePanels again(dir.filePath("side-panels.json"), &chrome);
        QCOMPARE(again.tab(), QString("workflows"));
        QCOMPARE(again.dock(), QString("right"));
        QCOMPARE(again.width(), 333);
        QCOMPARE(again.appWidth(), 420);
    }
    void aTabKeptByAnOlderFileIsReadOnceAndThenTheRegistryDecides() {
        QTemporaryDir dir;
        const QString path = dir.filePath("side-panels.json");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{\"tab\": \"nodes\", \"dock\": \"right\", \"width\": 300}");
        file.close();
        {
            ChromeVisibility chrome(dir.filePath("chrome.json"));
            SidePanels panels(path, &chrome);
            QCOMPARE(panels.tab(), QString("nodes"));
            QCOMPARE(panels.dock(), QString("right"));
            panels.setTab(""); // closed: the registry now has its own answer
        }
        ChromeVisibility chrome(dir.filePath("chrome.json"));
        SidePanels again(path, &chrome);
        QCOMPARE(again.tab(), QString());
    }
    void focusModeHidesThePanelAndBringsItBack() {
        ChromeVisibility chrome({});
        SidePanels panels({}, &chrome);
        QSignalSpy changed(&panels, &SidePanels::tabChanged);
        panels.setTab("nodes");
        chrome.setFocusMode(true);
        QCOMPARE(panels.tab(), QString());
        chrome.setFocusMode(false);
        QCOMPARE(panels.tab(), QString("nodes"));
        QCOMPARE(changed.count(), 3);
        panels.toggle("workflows"); // switching sends one change
        QCOMPARE(changed.count(), 4);
    }
    // #192: an action row is a tab, not a panel: it has no chrome id, toggle and setTab ignore it,
    // and it is never open.
    void anActionOrAViewRowIsATabButNeverAPanel() {
        ChromeVisibility chrome({});
        SidePanels panels({}, &chrome);
        for (const QString &row : {QString("templates"), QString("settings"), QString("results"), QString("apps"), QString("app"), QString("graph")}) {
            panels.toggle(row);
            QCOMPARE(panels.tab(), QString());
            panels.setTab(row);
            QCOMPARE(panels.tab(), QString());
            QVERIFY(!chrome.isVisible(row));
        }
        for (const QVariant &row : panels.panels())
            QVERIFY(row.toMap().value("kind") == "view" || !row.toMap().value("open").toBool()); // only a view is lit with nothing open
    }
    void aDamagedFileGivesTheDefaults() {
        QTemporaryDir dir;
        QFile file(dir.filePath("side-panels.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{\"tab\": 3, \"dock\": \"up\", \"width\": 99999}");
        file.close();
        SidePanels panels(file.fileName());
        QCOMPARE(panels.tab(), QString());
        QCOMPARE(panels.dock(), QString("left"));
        QCOMPARE(panels.width(), int(SidePanels::kMaxWidth));
    }
    void thereIsARowPerRegisteredPanelAndActionInGroupsWithItsKeyAndItsOpenMark() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        registerMenuCommands(commands);
        SidePanels panels({});
        panels.registerCommands(commands);
        QVariantList list = panels.panels();
        // Apps and Templates, This app and This graph, then the tools (Results is the App page's), Settings at the foot.
        QCOMPARE(tabsOf(list), (QStringList{"apps", "templates", "app", "graph", "nodes", "models", "workflows", "settings"}));
        const QList<int> groups = {0, 0, 1, 1, 2, 2, 2, 3};
        for (int i = 0; i < list.size(); ++i)
            QCOMPARE(list[i].toMap().value("group").toInt(), groups[i]);
        QCOMPARE(rowOf(list, "nodes").value("keys").toStringList(), QStringList{"N"});
        QCOMPARE(rowOf(list, "models").value("keys").toStringList(), QStringList{"M"});
        QCOMPARE(rowOf(list, "workflows").value("keys").toStringList(), QStringList{"W"});
        QCOMPARE(rowOf(list, "apps").value("keys").toStringList(), QStringList{"Ctrl+Shift+A"});
        // This app and This graph both name the switch's key.
        QCOMPARE(rowOf(list, "app").value("keys").toStringList(), QStringList{"Ctrl+Alt+A"});
        QCOMPARE(rowOf(list, "graph").value("keys").toStringList(), QStringList{"Ctrl+Alt+A"});
        QCOMPARE(rowOf(list, "settings").value("keys").toStringList(), QStringList{"Ctrl+,"});
        QCOMPARE(rowOf(list, "templates").value("kind").toString(), QString("action"));
        QCOMPARE(rowOf(list, "templates").value("command").toString(), QString("file.templates"));
        QCOMPARE(rowOf(list, "app").value("command").toString(), QString("view.show-app"));
        QCOMPARE(rowOf(list, "settings").value("edge").toString(), QString("bottom"));
        for (const QVariant &row : list) {
            QVERIFY(!row.toMap().value("name").toString().isEmpty());
            QVERIFY(!row.toMap().value("word").toString().isEmpty());
            QVERIFY(!row.toMap().value("glyph").toString().isEmpty());
            QVERIFY(row.toMap().value("command").toString().isEmpty() == false);
            // Every row's command exists; a panel's has its handler here, the others are the window's.
            QVERIFY(commands.contains(row.toMap().value("command").toString()));
            if (row.toMap().value("kind").toString() == "panel")
                QVERIFY(commands.entry(row.toMap().value("command").toString()).value("available").toBool());
        }
        QSignalSpy changed(&panels, &SidePanels::tabChanged);
        QSignalSpy rows(&panels, &SidePanels::rowsChanged);
        commands.run("panel.workflows");
        list = panels.panels();
        QVERIFY(!rowOf(list, "nodes").value("open").toBool());
        QVERIFY(rowOf(list, "workflows").value("open").toBool());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(rows.count(), 1); // the strip's `panels` binding follows rowsChanged
        QVERIFY(!rowOf(list, "templates").value("open").toBool());
        QVERIFY(!rowOf(list, "settings").value("open").toBool());
        QVERIFY(!commands.entry("app.settings").value("checked").toBool());
        QVERIFY(!commands.entry("file.templates").value("checked").toBool()); // an action is never checked
    }
    void theToolsAreTheAppPagesResultsWhileItIsTheBodyAndOtherwiseThePanels() {
        SidePanels panels({});
        ViewFacts page;
        page.appShown = true;
        page.isApp = true;
        panels.setFacts(page);
        QVERIFY(panels.page());
        QCOMPARE(tabsOf(panels.panels()), (QStringList{"apps", "templates", "app", "graph", "results", "settings"}));
        QVERIFY(rowOf(panels.panels(), "results").value("enabled").toBool());
        // No app yet is the same body: Results is there and dimmed, since there is nothing to show.
        ViewFacts noApp;
        noApp.noApp = true;
        panels.setFacts(noApp);
        QVERIFY(panels.page());
        QVERIFY(rowOf(panels.panels(), "results").value("dim").toBool());
        QVERIFY(!rowOf(panels.panels(), "results").value("enabled").toBool());
        // The library over an app tab shows the panels again (the page is covered); so does a split window.
        ViewFacts library = page;
        library.library = true;
        panels.setFacts(library);
        QVERIFY(!panels.page());
        QVERIFY(tabsOf(panels.panels()).contains("nodes"));
        ViewFacts split = page;
        split.split = true;
        panels.setFacts(split);
        // ... with Results beside them while the active area shows the App.
        QCOMPARE(tabsOf(panels.panels()), (QStringList{"apps", "templates", "app", "graph", "nodes", "models", "workflows", "results", "settings"}));
        QVERIFY(rowOf(panels.panels(), "results").value("enabled").toBool());
        split.appShown = false;
        panels.setFacts(split);
        QVERIFY(!tabsOf(panels.panels()).contains("results"));
    }
    void exactlyOneViewIsLitAndTheFactsDecideWhich() {
        SidePanels panels({});
        QCOMPARE(litTabs(panels.panels()), QStringList{"graph"}); // nothing known: a graph
        QCOMPARE(panels.view(), QString("graph"));
        ViewFacts app;
        app.appShown = true;
        app.isApp = true;
        panels.setFacts(app);
        QCOMPARE(litTabs(panels.panels()), QStringList{"app"});
        QCOMPARE(panels.view(), QString("app"));
        ViewFacts library = app;
        library.library = true; // it covers the tab and keeps it
        panels.setFacts(library);
        QCOMPARE(litTabs(panels.panels()), QStringList{"apps"});
        ViewFacts noApp;
        noApp.noApp = true;
        panels.setFacts(noApp);
        QCOMPARE(litTabs(panels.panels()), QStringList{"app"});
        ViewFacts hidden; // no area shows the Graph: none is lit, unless the App is
        hidden.split = hidden.graphHidden = true;
        panels.setFacts(hidden);
        QCOMPARE(litTabs(panels.panels()), QStringList());
        QCOMPARE(panels.view(), QString());
        hidden.appShown = true;
        panels.setFacts(hidden);
        QCOMPARE(panels.view(), QString("app"));
        // Told the same facts, the rows are not made again.
        QSignalSpy rows(&panels, &SidePanels::rowsChanged);
        panels.setFacts(hidden);
        QCOMPARE(rows.count(), 0);
    }
    void thisAppIsDimmedOnAPlainGraphAndNotOfferedOnAnEmptyTab() {
        SidePanels panels({});
        ViewFacts plain; // a graph with nodes
        panels.setFacts(plain);
        QVERIFY(rowOf(panels.panels(), "app").value("dim").toBool());
        QVERIFY(rowOf(panels.panels(), "app").value("enabled").toBool()); // dimmed but it works
        ViewFacts noApp;
        noApp.noApp = true;
        panels.setFacts(noApp);
        QVERIFY(!rowOf(panels.panels(), "app").value("dim").toBool()); // lit wins
        ViewFacts app;
        app.isApp = true;
        app.appShown = true;
        panels.setFacts(app);
        QVERIFY(!rowOf(panels.panels(), "app").value("dim").toBool());
        ViewFacts empty;
        empty.landing = true;
        empty.library = true;
        panels.setFacts(empty);
        QVERIFY(!rowOf(panels.panels(), "app").value("enabled").toBool());
        QVERIFY(rowOf(panels.panels(), "app").value("tip").toString().contains("nothing to make one of yet")); // not "Press to make one"
        QVERIFY(rowOf(panels.panels(), "graph").value("enabled").toBool()); // Start blank
    }
    void theCornerListOfThisAppMakesOrEditsAndAlwaysExportsAndOpensItsOwnWindow() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        registerMenuCommands(commands);
        for (const char *id : {"app.make", "app.edit", "file.export-share", "app.open-own-window"})
            commands.setHandler(id, [] {}); // the window's and the launcher's, here only built
        SidePanels panels({});
        panels.registerCommands(commands);
        const auto commandsOf = [&panels] {
            QStringList ids;
            for (const QVariant &row : panels.corner())
                ids << row.toMap().value("command").toString();
            return ids;
        };
        QCOMPARE(commandsOf(), (QStringList{"app.make", "file.export-share", "app.open-own-window"}));
        ViewFacts app;
        app.isApp = true;
        panels.setFacts(app);
        QCOMPARE(commandsOf(), (QStringList{"app.edit", "file.export-share", "app.open-own-window"}));
        QVERIFY(rowOf(panels.panels(), "app").value("corner").toBool());
        QVERIFY(!rowOf(panels.panels(), "graph").value("corner").toBool());
    }
    void theStripIsShownButFocusModeHidesIt() {
        ChromeVisibility chrome({});
        SidePanels panels({}, &chrome);
        QVERIFY(chrome.isVisible("side-tabs"));
        chrome.setFocusMode(true);
        QVERIFY(!chrome.isVisible("side-tabs"));
    }
    void theCommandsToggleAndAreChecked() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        registerMenuCommands(commands);
        SidePanels panels({});
        panels.registerCommands(commands);
        QVERIFY(!checked(commands, "panel.nodes"));
        commands.run("panel.nodes");
        QCOMPARE(panels.tab(), QString("nodes"));
        QVERIFY(checked(commands, "panel.nodes"));
        QVERIFY(!checked(commands, "panel.workflows"));
        commands.run("panel.workflows");
        QVERIFY(checked(commands, "panel.workflows"));
        QVERIFY(!checked(commands, "panel.nodes"));
    }
};

QTEST_MAIN(TestSidePanels)
#include "test_side_panels.moc"
