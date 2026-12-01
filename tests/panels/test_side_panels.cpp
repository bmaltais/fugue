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

private slots:
    void startsClosedOnTheLeft() {
        SidePanels panels({});
        QCOMPARE(panels.tab(), QString());
        QCOMPARE(panels.dock(), QString("left"));
        QCOMPARE(panels.width(), int(SidePanels::kDefaultWidth));
    }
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
    void anActionRowIsATabButNeverAPanel() {
        ChromeVisibility chrome({});
        SidePanels panels({}, &chrome);
        const QVariantList list = panels.panels();
        QCOMPARE(list.size(), 5);
        int panelRows = 0, actionRows = 0;
        for (const QVariant &row : list) {
            const QVariantMap map = row.toMap();
            (map.value("kind").toString() == "action" ? actionRows : panelRows)++;
        }
        QCOMPARE(panelRows, 3);
        QCOMPARE(actionRows, 2);
        QCOMPARE(list.last().toMap().value("tab").toString(), QString("settings"));
        for (const QString &action : {QString("templates"), QString("settings")}) {
            panels.toggle(action);
            QCOMPARE(panels.tab(), QString());
            panels.setTab(action);
            QCOMPARE(panels.tab(), QString());
            QVERIFY(!chrome.isVisible(action));
        }
        for (const QVariant &row : panels.panels())
            QVERIFY(!row.toMap().value("open").toBool());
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
    void thereIsATabPerRegisteredPanelWithItsKeyAndItsOpenMark() {
        CommandRegistry commands;
        registerDefaultCommands(commands);
        registerMenuCommands(commands);
        SidePanels panels({});
        panels.registerCommands(commands);
        QVariantList list = panels.panels();
        QCOMPARE(list.size(), 5); // three panels, then the Templates action (#192) at the top, the Settings action at the bottom
        QCOMPARE(list[0].toMap().value("tab").toString(), QString("nodes"));
        QCOMPARE(list[0].toMap().value("keys").toStringList(), QStringList{"N"});
        QCOMPARE(list[1].toMap().value("tab").toString(), QString("models"));
        QCOMPARE(list[1].toMap().value("keys").toStringList(), QStringList{"M"});
        QCOMPARE(list[2].toMap().value("tab").toString(), QString("workflows"));
        QCOMPARE(list[2].toMap().value("keys").toStringList(), QStringList{"W"});
        QCOMPARE(list[3].toMap().value("tab").toString(), QString("templates"));
        QCOMPARE(list[3].toMap().value("kind").toString(), QString("action"));
        QCOMPARE(list[3].toMap().value("command").toString(), QString("file.templates"));
        QCOMPARE(list[3].toMap().value("glyph").toString(), QString("layout-template"));
        QCOMPARE(list[4].toMap().value("tab").toString(), QString("settings"));
        QCOMPARE(list[4].toMap().value("kind").toString(), QString("action"));
        QCOMPARE(list[4].toMap().value("command").toString(), QString("app.settings"));
        QCOMPARE(list[4].toMap().value("glyph").toString(), QString("settings"));
        QCOMPARE(list[4].toMap().value("keys").toStringList(), QStringList{"Ctrl+,"});
        // The registry says where each sits: the panels and Templates at the top, Settings at the bottom.
        for (int i = 0; i < 4; ++i)
            QCOMPARE(list[i].toMap().value("edge").toString(), QString("top"));
        QCOMPARE(list[4].toMap().value("edge").toString(), QString("bottom"));
        for (const QVariant &row : list) {
            QVERIFY(!row.toMap().value("name").toString().isEmpty());
            QVERIFY(!row.toMap().value("glyph").toString().isEmpty());
            QVERIFY(!row.toMap().value("open").toBool());
            // An action's command is the window's (file.templates asks it for the dialog): no handler here.
            if (row.toMap().value("kind").toString() == "panel")
                QVERIFY(commands.entry(row.toMap().value("command").toString()).value("available").toBool());
        }
        QSignalSpy changed(&panels, &SidePanels::tabChanged);
        commands.run("panel.workflows");
        list = panels.panels();
        QVERIFY(!list[0].toMap().value("open").toBool());
        QVERIFY(list[2].toMap().value("open").toBool());
        QCOMPARE(changed.count(), 1); // the strip's `panels` binding follows tabChanged
        QVERIFY(!list[3].toMap().value("open").toBool());
        QVERIFY(!list[4].toMap().value("open").toBool());
        QVERIFY(!commands.entry("app.settings").value("checked").toBool());
        QVERIFY(!commands.entry("file.templates").value("checked").toBool()); // an action is never checked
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
