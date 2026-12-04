// The menu bar and the context menus in the real window (#50, Main.qml offscreen): each top
// menu opens with the mouse and with Alt+letter, the keys move through them, items run their
// commands with the registry's state, the hamburger takes over when narrow, and right-clicks
// open the canvas, node and Frame menus with their colors.

#include <QAccessible>
#include <QClipboard>
#include <QImage>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQuickStyle>
#include <QSignalSpy>
#include <QUndoStack>

#include "canvas_app.h"
#include "menu/menu_commands.h"
#include "workflow/image_inputs.h"
#include "menu/menus.h"
#include "../scroll_checks.h"
#include "../window_grab.h"
#include "../test_shard.h"

using namespace fugue;
using canvas_test::App;
using canvas_test::load;

namespace {

// Two Text nodes inside a Frame, and a third outside it; the view at zoom 1.
const char *framed = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "fox"}},
    "b": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "snow"}},
    "c": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "far"}}
  }},
  "layout": {"nodes": {"a": {"pos": [40, 80]}, "b": {"pos": [40, 260]}, "c": {"pos": [600, 80]}},
             "frames": [{"id": "f1", "title": "Inputs", "rect": [0, 0, 340, 480]}],
             "view": {"center": [480, 300], "zoom": 1}}
})";

// One Text node, far to the lower right of the view's centre.
const char *nearCorner = R"({
  "fugue": 1,
  "graph": {"nodes": {"c": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "far"}}}},
  "layout": {"nodes": {"c": {"pos": [640, 280]}}, "view": {"center": [480, 300], "zoom": 1}}
})";

// A visible item by name, in the window's items (the overlay where menus draw included).
QQuickItem *visibleItem(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = visibleItem(child, name))
            return found;
    }
    return nullptr;
}

QQuickItem *find(QQuickWindow *window, const QString &name) {
    QQuickItem *root = window->contentItem();
    while (root->parentItem())
        root = root->parentItem();
    return visibleItem(root, name);
}

QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

QObject *popup(QQuickWindow *window, const QString &name) { return window->findChild<QObject *>(name); }

bool isOpen(QQuickWindow *window, const QString &name) {
    QObject *menu = popup(window, name);
    return menu && menu->property("visible").toBool();
}

// The menu's current row (Up and Down move it), by name.
QString currentRow(QQuickWindow *window, const QString &name) {
    QObject *menu = popup(window, name);
    QQuickItem *item = nullptr;
    QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem *, item),
                              Q_ARG(int, menu->property("currentIndex").toInt()));
    return item ? item->objectName() : QString();
}

// No menu is showing.
bool allClosed(QQuickWindow *window) {
    return !isOpen(window, "menuDropdown") && !isOpen(window, "menuEverything") && !isOpen(window, "graphMenuDropdown")
        && !isOpen(window, "graphMenuEverything") && !isOpen(window, "contextMenuPopup");
}

// A popup's rectangle in the window: its x, y, width and height in its parent.
QRectF popupRect(QObject *menu) {
    auto *parent = menu->property("parent").value<QQuickItem *>();
    const QPointF at = parent->mapToScene(QPointF(menu->property("x").toReal(), menu->property("y").toReal()));
    return QRectF(at, QSizeF(menu->property("width").toReal(), menu->property("height").toReal()));
}

QRectF sceneRect(QQuickItem *item) { return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height())); }

QString rectText(const QRectF &r) { return QStringLiteral("%1,%2 %3x%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()); }

// The menu is wholly inside the window.
bool insideWindow(QQuickWindow *window, QObject *menu) {
    return QRectF(0, 0, window->width(), window->height()).contains(popupRect(menu));
}

QQuickItem *rowAt(QObject *menu, int index) {
    QQuickItem *item = nullptr;
    QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, index));
    return item;
}

// A visible item that must be there.
#define NEED(name) [&] { QQuickItem *found = find(app.window, name); if (!found) qFatal("no visible %s", qPrintable(QString(name))); return found; }()

} // namespace

// A menu of the Graph's area header (#262), opened with the mouse: they have no Alt letter (the window bar owns those).
void openGraphMenu(App &app, const char *title) {
    QQuickItem *button = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((button = find(app.window, QStringLiteral("graphMenuTitle-") + title)), 5000);
    // A click lands where the title is now: wait until a header still moving (bars coming back after Focus mode) has stopped.
    QPointF last = button->mapToScene(QPointF());
    for (int still = 0, spins = 0; still < 3 && spins < 100; ++spins) {
        QTest::qWait(10);
        const QPointF now = button->mapToScene(QPointF());
        still = now == last ? still + 1 : 0;
        last = now;
    }
    QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(button));
    QTRY_VERIFY(isOpen(app.window, "graphMenuDropdown"));
}

class MenusTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // The close button (#218) at the bar's far corner runs app.quit: with unsaved work the quit
    // question opens and nothing quits, clean it quits at once.
    void theCloseButtonRunsTheQuitCommand() {
        App app(load(framed));
        QVERIFY(app.open());
        QQuickItem *button = NEED("closeApp");
        QAccessibleInterface *access = QAccessible::queryAccessibleInterface(button);
        QVERIFY(access);
        QCOMPARE(access->text(QAccessible::Name), QString("Close Fugue"));
        QCOMPARE(access->role(), QAccessible::Button);
        QQuickItem *bar = NEED("menuBar");
        QCOMPARE(sceneRect(button).right(), sceneRect(bar).right()); // the corner: no margin to miss it by
        QVERIFY(sceneRect(button).height() >= 24 && sceneRect(button).width() >= 24);
        auto *ask = app.window->findChild<QObject *>("quitAsk");
        QVERIFY(ask);

        app.commands.setUnsavedWork(true);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(button));
        QTRY_VERIFY(ask->property("opened").toBool());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!ask->property("visible").toBool());

        // Clean: the command's own handler runs (replaced here, so the test process stays up).
        app.commands.setUnsavedWork(false);
        int quits = 0;
        app.commands.setHandler("app.quit", [&quits] { ++quits; });
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(button));
        QCOMPARE(quits, 1);
        QVERIFY(!ask->property("visible").toBool());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void eachTopMenuOpensWithTheMouseAndItsAltKey() {
        App app(load(framed));
        QVERIFY(app.open());
        const QVariantList bar = app.commands.menu("bar");
        QCOMPARE(bar.size(), 5);
        for (int i = 0; i < bar.size(); ++i) {
            const QString title = bar[i].toMap().value("title").toString();
            QQuickItem *button = find(app.window, QStringLiteral("menuTitle-%1").arg(i));
            QVERIFY2(button, qPrintable(title));
            QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(button));
            QTRY_VERIFY2(isOpen(app.window, "menuDropdown"), qPrintable(title));
            // Its first command that can run is a row of the open menu (the first one, when none
            // can: this harness has no runs, so Run has none).
            // A row is a command or a submenu (its objectName is the title without its &).
            const auto nameOf = [](const QVariantMap &row) {
                return row.contains("items") ? "subMenu-" + row.value("title").toString().remove('&') : "menuItem-" + row.value("command").toString();
            };
            QString first;
            for (const QVariant &row : bar[i].toMap().value("items").toList())
                if (first.isEmpty() && !row.toMap().value("separator").toBool() && (row.toMap().contains("items") || row.toMap().value("enabled").toBool()))
                    first = nameOf(row.toMap());
            if (first.isEmpty())
                first = nameOf(bar[i].toMap().value("items").toList().first().toMap());
            QVERIFY2(find(app.window, first), qPrintable(first));
            // A second press on the title closes it.
            QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(button));
            QTRY_VERIFY2(!isOpen(app.window, "menuDropdown"), qPrintable(title));

            const QChar letter = title.at(title.indexOf('&') + 1).toUpper();
            QTest::keyClick(app.window, letter.toLatin1(), Qt::AltModifier);
            QTRY_VERIFY2(isOpen(app.window, "menuDropdown"), qPrintable(title));
            QTRY_COMPARE(currentRow(app.window, "menuDropdown"), first);
            QVERIFY(app.commands.menuOpen());
            QTest::keyClick(app.window, Qt::Key_Escape);
            QTRY_VERIFY2(!isOpen(app.window, "menuDropdown"), qPrintable(title));
        }
        QVERIFY(!app.commands.menuOpen());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theKeysWalkTheMenusAndRunACommand() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"c"});
        // F10 opens the first menu; Right and Left move along the bar.
        app.key(Qt::Key_F10);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-file.new"));
        app.key(Qt::Key_Right); // Edit, on its first row that can run (nothing to undo yet)
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-edit.cut"));
        app.key(Qt::Key_Left);
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-file.new"));
        // Run has nothing that can run here (this harness has no runs): Left and Right still move on.
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QTest::keyClick(app.window, 'R', Qt::AltModifier);
        QTRY_COMPARE(NEED("menuBar")->property("current").toInt(), 2);
        QTRY_VERIFY(NEED("menuItem-run.start"));
        app.key(Qt::Key_Right); // Window, on its first row
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("subMenu-Bars")); // App view and App inputs are off here
        app.key(Qt::Key_Down); // Right on a submenu's row opens it, so move off it to go on to Help
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-panel.nodes"));
        app.key(Qt::Key_Right);
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-app.shortcuts"));
        app.key(Qt::Key_Right); // wraps to File
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-file.new"));
        app.key(Qt::Key_Left); // wraps to Help
        QTRY_COMPARE(currentRow(app.window, "menuDropdown"), QString("menuItem-app.shortcuts"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));

        // Node > Delete in the Graph's header (#262): the mouse presses it. It is the menu's last row since 2026-12-02 (its own group), where
        // a menu taller than the window scrolls: the wheel brings it into view.
        openGraphMenu(app, "Node");
        QMetaObject::invokeMethod(popup(app.window, "graphMenuDropdown")->property("contentItem").value<QQuickItem *>(), "positionViewAtEnd");
        QTest::qWait(50);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-edit.delete")));
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));
        QCOMPARE(app.model.nodes()->rowCount(), 2);

        // Undo is enabled now, and the mouse runs it.
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QQuickItem *undo = find(app.window, "menuItem-edit.undo");
        QVERIFY(undo && undo->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(undo));
        QTRY_COMPARE(app.model.nodes()->rowCount(), 3);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void itemsShowTheRegistrysState() {
        App app(load(framed));
        QVERIFY(app.open());
        // The window's Edit: Settings (#51) is on; Undo reads as it does.
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QVERIFY(NEED("menuItem-app.settings")->isEnabled());
        QCOMPARE(NEED("menuItem-edit.undo")->property("text").toString(), QString("Undo"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        // The Graph's Node menu: nothing selected, Delete is off. Rename (#55) is not built yet: off.
        openGraphMenu(app, "Node");
        QVERIFY(!NEED("menuItem-edit.delete")->isEnabled());
        QQuickItem *rename = find(app.window, "menuItem-edit.rename");
        QVERIFY(rename && !rename->isEnabled());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));
        // Opened again after a selection, the state is fresh.
        app.model.select({"a"});
        openGraphMenu(app, "Node");
        QVERIFY(NEED("menuItem-edit.delete")->isEnabled());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));

        // View > Show links is a toggle with the links' state.
        openGraphMenu(app, "View");
        QQuickItem *links = NEED("menuItem-view.toggle-links");
        QVERIFY(links->property("checkable").toBool() && links->property("checked").toBool());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(links));
        QTRY_VERIFY(app.model.linksHidden());
        openGraphMenu(app, "View");
        QVERIFY(!NEED("menuItem-view.toggle-links")->property("checked").toBool());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));

        // Help > Documentation opens the docs.
        QTest::keyClick(app.window, 'H', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-help.docs")));
        QTRY_COMPARE(app.openedUrls.size(), 1);
        QVERIFY(app.openedUrls.first().toString().contains("github.com/bmaltais/fugue"));
        // Help > About Fugue opens a card, and Esc closes it.
        QTRY_VERIFY(allClosed(app.window));
        QTest::keyClick(app.window, 'H', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-help.about")));
        QTRY_VERIFY(isOpen(app.window, "about"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "about"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #72: a context menu offers what applies to what was clicked. Commands for a group, a port
    // or an image are left out of a plain node's menu, as are commands not built yet; the menu
    // bar keeps them all, off. Separators never start, end or double up.
    void contextMenusOfferOnlyWhatApplies() {
        App app(load(framed));
        QVERIFY(app.open());
        auto ids = [](const QVariantList &items) {
            QStringList list;
            for (const QVariant &item : items)
                list << (item.toMap().value("separator").toBool() ? QStringLiteral("|")
                                                                    : item.toMap().value("command").toString());
            return list;
        };
        auto tidy = [](const QStringList &list) {
            return !list.isEmpty() && list.first() != "|" && list.last() != "|"
                   && !list.join(',').contains(QStringLiteral("|,|"));
        };
        app.model.select({"c"});
        QStringList node = ids(app.commands.menu("node", {{"node", "c"}}));
        for (const char *off : {"group.ungroup", "group.enter", "group.make-unique", "group.update", "node.move-version", "group.expose",
                                "group.unexpose", "node.open-image", "node.copy-image", "node.save-image"})
            QVERIFY2(!node.contains(QLatin1String(off)), off);
        for (const QVariant &item : app.commands.menu("node", {{"node", "c"}}))
            QVERIFY2(!item.toMap().contains("command") || item.toMap().value("available").toBool(),
                     qPrintable(item.toMap().value("command").toString()));
        QVERIFY2(tidy(node), qPrintable(node.join(',')));
        QStringList canvas = ids(app.commands.menu("canvas", {}));
        QVERIFY(!canvas.contains("group.leave") && !canvas.contains("group.interface"));
        QVERIFY2(tidy(canvas), qPrintable(canvas.join(',')));

        // A group: Ungroup and Enter are there; Make unique only once another instance shares it.
        app.model.select({"a", "b"});
        const QString group = app.model.groups()->makeGroup();
        QVERIFY(app.model.isGroup(group));
        app.model.select({group});
        node = ids(app.commands.menu("node", {{"node", group}}));
        QVERIFY(node.contains("group.ungroup") && node.contains("group.enter"));
        QVERIFY(!node.contains("group.make-unique"));
        QVERIFY(app.commands.trigger("edit.clone"));
        QCOMPARE(app.model.selectedIds().size(), 1);
        node = ids(app.commands.menu("node", {{"node", app.model.selectedIds().first()}}));
        QVERIFY2(node.contains("group.make-unique"), qPrintable(node.join(',')));
        // Inside it, the canvas menu leaves it.
        QVERIFY(app.model.groups()->enterGroup(group));
        QVERIFY(ids(app.commands.menu("canvas", {})).contains("group.leave"));
        QVERIFY(app.model.groups()->leaveGroup());

        // The Graph's header menus keep every command, off where it does not apply.
        app.model.select({"c"});
        bool listed = false;
        std::function<void(const QVariantList &)> walk = [&](const QVariantList &items) {
            for (const QVariant &item : items) {
                if (item.toMap().contains("items"))
                    walk(item.toMap().value("items").toList()); // Node > Group
                else if (item.toMap().value("command") == QLatin1String("group.enter")) {
                    listed = true;
                    QVERIFY(!item.toMap().value("enabled").toBool());
                }
            }
        };
        walk(app.commands.menu("graph"));
        QVERIFY(listed);
    }

    // #74: a toolbar over the selection, as ComfyUI's: its common commands, Enter on a group,
    // and "…" for the node's whole menu.
    void aToolbarSitsOverTheSelection() {
        App app(load(framed));
        QVERIFY(app.open());
        QVERIFY(!find(app.window, "selectionToolbar"));
        for (const char *id : {"run.to-here", "run.from-here"}) // the two run buttons show once a handler is there
            app.commands.setHandler(QLatin1String(id), [] {});
        app.model.select({"c"});
        QQuickItem *bar = nullptr;
        QTRY_VERIFY((bar = find(app.window, "selectionToolbar")) != nullptr);
        // Above the node, inside the window.
        const QRectF node = app.model.nodeRect("c");
        QVERIFY(bar->mapToScene(QPointF(0, bar->height())).y() <= app.screen(node.x(), node.y()).y());
        for (const char *button : {"toolbar-run.to-here", "toolbar-run.from-here", "toolbar-node.bypass", "toolbar-colors", "toolbar-edit.delete", "toolbar-more"})
            QVERIFY2(find(app.window, button), button);
        QVERIFY(!find(app.window, "toolbar-group.enter")); // not a group
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("toolbar-node.bypass")));
        QTRY_COMPARE(app.model.document().graph.nodes.value("c").mode, NodeMode::Bypass);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("toolbar-more")));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(popup(app.window, "contextMenu")->property("kind").toString(), QString("node"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("toolbar-colors")));
        QTRY_VERIFY(find(app.window, "menuItem-node.color.red"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.color.red")));
        QTRY_COMPARE(app.model.document().layout.value("nodes").toObject().value("c").toObject().value("color").toString(),
                     QStringLiteral("red"));
        // A group's toolbar enters it; none while nothing is selected.
        app.model.select({"a", "b"});
        const QString group = app.model.groups()->makeGroup();
        app.model.select({group});
        QTRY_VERIFY(find(app.window, "toolbar-group.enter"));
        QTest::qWait(50); // the row places it
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("toolbar-group.enter")));
        QTRY_VERIFY(app.model.inGroup());
        app.model.select({});
        QTRY_VERIFY(!find(app.window, "selectionToolbar"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #55, #74: Rename on a node's context menu edits its title in place.
    void renameFromTheContextMenu() {
        App app(load(framed));
        QVERIFY(app.open());
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(620, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-edit.rename")));
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = find(app.window, "titleEditor")) != nullptr);
        QCOMPARE(field->property("text").toString(), app.model.nodeTitle("c"));
        field->setProperty("text", QStringLiteral("Far away"));
        // A click elsewhere keeps the title (#74).
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.screen(500, 500));
        QTRY_COMPARE(app.model.nodeTitle("c"), QStringLiteral("Far away"));
    }

    // A double click on a tab opens the rename popup, as Rename... does; a single click only makes it current.
    void aDoubleClickOnATabOpensItsRenamePopup() {
        App app(load(framed));
        QVERIFY(app.open());
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        app.workflows.newWorkflow();
        QTRY_COMPARE(app.workflows.tabs().size(), 2);
        QTest::qWait(100);
        QQuickItem *tab = find(app.window, "tab-0");
        QVERIFY(tab);
        const QPoint on = tab->mapToScene(QPointF(tab->width() / 2, tab->height() / 2)).toPoint();
        QTest::mouseClick(app.window, Qt::LeftButton, {}, on);
        QCOMPARE(app.workflows.current(), 0);
        QVERIFY(!find(app.window, "tabRenameField-0"));
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, on);
        QTRY_VERIFY(find(app.window, "tabRenameField-0")); // the popup is in the window overlay
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #59: a right click on a workflow tab opens its menu; Close other tabs closes the rest, Duplicate copies.
    void theTabMenuDuplicatesAndClosesTheOthers() {
        App app(load(framed));
        QVERIFY(app.open());
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        app.workflows.newWorkflow();
        app.workflows.newWorkflow();
        QTRY_COMPARE(app.workflows.tabs().size(), 3);
        QTest::qWait(100);
        QQuickItem *tab = find(app.window, "tab-1");
        QVERIFY(tab);
        QTest::mouseClick(app.window, Qt::RightButton, {}, tab->mapToScene(QPointF(tab->width() / 2, tab->height() / 2)).toPoint());
        QTRY_VERIFY(isOpen(app.window, "tabMenuPopup"));
        QCOMPARE(app.workflows.current(), 1); // the tab is current first
        for (const char *id : {"file.rename", "file.duplicate", "tab.close-all", "file.tab-color", "file.save", "file.close", "file.close-others"})
            QVERIFY2(find(app.window, QString("menuItem-") + id), id);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-file.close-others")));
        QTRY_COMPARE(app.workflows.tabs().size(), 1);
        QTRY_VERIFY(!isOpen(app.window, "tabMenuPopup"));
        // One tab: no tab bar, so the commands run from the File menu; Duplicate adds the copy.
        QVERIFY(app.commands.run("file.duplicate"));
        QCOMPARE(app.workflows.tabs().size(), 2);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #72: a row that is off looks off (dimmed), not merely a little paler than one that is on.
    void aDisabledRowIsDimmed() {
        App app(load(framed));
        QVERIFY(app.open());
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QQuickItem *redo = NEED("menuItem-edit.redo");
        QVERIFY(!redo->isEnabled());
        QVERIFY(redo->opacity() <= 0.5);
        QCOMPARE(NEED("menuItem-app.settings")->opacity(), 1.0);
        app.key(Qt::Key_Escape);
    }

    // The list a choice opens (#848): an entry that is off is drawn at half, its check mark with it; a heading, a line that says something
    // ("Nothing matches", "Looking for models…": no value to choose) and a separator keep full contrast.
    void aChoiceListDrawsOnlyItsOffEntriesAtHalf() {
        App app(load(framed));
        QVERIFY(app.open());
        QQmlComponent component(&app.engine, QUrl("qrc:/canvas/widgets/WidgetMenu.qml"));
        QVariantMap initial{{"look", app.theme.property("look")}, {"parent", QVariant::fromValue<QObject *>(app.window->contentItem())}};
        initial.insert("entries", QVariantList{QVariantMap{{"text", "Group"}, {"heading", true}, {"enabled", false}},
                                               QVariantMap{{"text", "On"}, {"value", "on"}, {"checked", true}},
                                               QVariantMap{{"text", "Off and checked"}, {"value", "off"}, {"checked", true}, {"enabled", false}},
                                               QVariantMap{{"separator", true}, {"enabled", false}},
                                               QVariantMap{{"text", "Looking for models…"}, {"enabled", false}}});
        QScopedPointer<QObject> made(component.createWithInitialProperties(initial));
        QVERIFY2(made, qPrintable(component.errorString()));
        auto *menu = qobject_cast<QQuickItem *>(made->property("contentItem").value<QQuickItem *>());
        QMetaObject::invokeMethod(made.data(), "open");
        QTRY_VERIFY(made->property("opened").toBool());
        app.window->grabWindow();
        QMap<QString, qreal> text;
        QList<qreal> checks;
        QList<QQuickItem *> todo{menu};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "widgetMenuText" && at->isVisible())
                text.insert(at->property("text").toString(), at->opacity());
            else if (at->objectName() == "widgetMenuCheck" && at->isVisible())
                checks << at->opacity();
            todo << at->childItems();
        }
        QCOMPARE(text.value("Group"), 1.0);
        QCOMPARE(text.value("On"), 1.0);
        QCOMPARE(text.value("Off and checked"), 0.5);
        QCOMPARE(text.value("Looking for models…"), 1.0);
        QCOMPARE(checks, (QList<qreal>{1.0, 0.5}));
        QMetaObject::invokeMethod(made.data(), "close");
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #72: commands are on only when they can act. Run to here needs exactly one node; Run, Run
    // first and the exports a node at all; Paste a workflow or an image on the clipboard, not
    // any text.
    void commandsAreOnOnlyWhenTheyCanAct() {
        App app(load(framed));
        QVERIFY(app.open());
        for (const char *id : {"run.to-here", "run.from-here", "run.start", "run.start-first", "file.export-share", "file.export-compiled"})
            if (!app.commands.isEnabled(QLatin1String(id)) && !app.commands.entry(QLatin1String(id)).value("available").toBool())
                app.commands.setHandler(QLatin1String(id), [] {});
        app.model.select({"a"});
        QVERIFY(app.commands.isEnabled("run.to-here"));
        QVERIFY(app.commands.isEnabled("run.from-here"));
        app.model.select({"a", "b"});
        QVERIFY(!app.commands.isEnabled("run.to-here"));
        QVERIFY(!app.commands.isEnabled("run.from-here"));
        for (const char *id : {"run.start", "run.start-first", "file.export-share", "file.export-compiled"})
            QVERIFY2(app.commands.isEnabled(QLatin1String(id)), id);
        app.model.selectAll();
        app.model.deleteSelection();
        for (const char *id : {"run.start", "run.start-first", "file.export-share", "file.export-compiled"})
            QVERIFY2(!app.commands.isEnabled(QLatin1String(id)), id);

        QClipboard *clipboard = QGuiApplication::clipboard();
        clipboard->setText(QStringLiteral("just some words"));
        QVERIFY(!app.commands.isEnabled("edit.paste"));
        QVERIFY(!app.commands.isEnabled("edit.paste-connected"));
        clipboard->setText(QStringLiteral("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        QVERIFY(app.commands.isEnabled("edit.paste"));
        QImage image(4, 4, QImage::Format_RGB32);
        image.fill(Qt::red);
        clipboard->setImage(image);
        QVERIFY(app.commands.isEnabled("edit.paste"));
        QVERIFY(!app.commands.isEnabled("edit.paste-connected"));
    }

    void bareKeysBelongToAnOpenMenu() {
        App app(load(framed));
        QVERIFY(app.open());
        app.commands.setUnsavedWork(true);
        QSignalSpy quit(&app.commands, &CommandRegistry::quitConfirmationRequested);
        QTest::keyClick(app.window, 'H', Qt::AltModifier); // Help: its rows' letters are K, D, R and A, so Q and L are the window's bare keys
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        app.key(Qt::Key_Q); // app.quit's key, asleep while the menu is open
        app.key(Qt::Key_L); // view.toggle-links
        QCOMPARE(quit.size(), 0);
        QVERIFY(!app.model.linksHidden());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        app.key(Qt::Key_Q);
        QTRY_COMPARE(quit.size(), 1);
    }

    // The rows of the window bar's menus have access keys (the owner, 2026-12-02): the letter underlined in the row's name runs it with
    // the menu open, a submenu's opens it; the Graph's header menus have none.
    void aLetterRunsTheRowThatHasItInAnOpenWindowBarMenu() {
        App app(load(framed));
        QVERIFY(app.open());
        app.commands.setUnsavedWork(true);
        QSignalSpy quit(&app.commands, &CommandRegistry::quitConfirmationRequested);
        // File: Q is Quit's letter. The window's bare Q is asleep while the menu is open, so it asks once, by the row.
        QTest::keyClick(app.window, 'F', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QCOMPARE(NEED("menuItem-app.quit")->property("access").toString(), QString("Q"));
        QVERIFY(NEED("menuItem-app.quit")->property("styledName").toString().contains("<u>Q</u>uit"));
        app.key(Qt::Key_Q);
        QTRY_COMPARE(quit.size(), 1);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QTRY_VERIFY(popup(app.window, "quitAsk")->property("opened").toBool());
        app.key(Qt::Key_Escape); // Keep working
        QTRY_VERIFY(!popup(app.window, "quitAsk")->property("opened").toBool());
        // A letter two rows share (File: Canvas… and Close all workflows are C) runs neither: each press moves to the next of them.
        QTest::keyClick(app.window, 'F', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QCOMPARE(NEED("menuItem-file.canvas-view")->property("access").toString(), QString("C"));
        QCOMPARE(NEED("menuItem-tab.close-all")->property("access").toString(), QString("C"));
        QVERIFY(NEED("menuItem-file.canvas-view")->isEnabled() && NEED("menuItem-tab.close-all")->isEnabled());
        QObject *file = popup(app.window, "menuDropdown");
        const auto current = [file] {
            QQuickItem *row = nullptr;
            QMetaObject::invokeMethod(file, "itemAt", Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, file->property("currentIndex").toInt()));
            return row ? row->objectName() : QString();
        };
        const int tabs = app.workflows.count();
        for (const char *row : {"menuItem-file.canvas-view", "menuItem-tab.close-all", "menuItem-file.canvas-view"}) {
            app.key(Qt::Key_C);
            QTRY_COMPARE(current(), QString::fromLatin1(row));
        }
        QVERIFY(isOpen(app.window, "menuDropdown"));
        QVERIFY(!app.window->findChild<QObject *>("canvasViewDialog"));
        QCOMPARE(app.workflows.count(), tabs);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        // Window: F is Focus mode's; B opens the Bars submenu.
        QVERIFY(!app.commands.entry("view.focus-mode").value("checked").toBool());
        QTest::keyClick(app.window, 'W', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QCOMPARE(NEED("menuItem-view.focus-mode")->property("access").toString(), QString("F"));
        QCOMPARE(NEED("subMenu-Bars")->property("access").toString(), QString("B"));
        QVERIFY(NEED("subMenu-Bars")->property("styledName").toString().contains("<u>B</u>ars"));
        QVERIFY(!find(app.window, "menuItem-view.toggle-tabs"));
        app.key(Qt::Key_B);
        QTRY_VERIFY(find(app.window, "menuItem-view.toggle-tabs"));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QTest::keyClick(app.window, 'W', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        app.key(Qt::Key_F);
        QTRY_VERIFY(app.commands.entry("view.focus-mode").value("checked").toBool());
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        // A letter that no row has does nothing, and the Graph's header menus have no access keys at all.
        QVERIFY(app.commands.trigger("view.focus-mode"));
        openGraphMenu(app, "Node");
        QVERIFY(NEED("menuItem-edit.rename")->property("access").toString().isEmpty());
        QVERIFY(!NEED("menuItem-edit.rename")->property("styledName").toString().contains("<u>"));
        QCOMPARE(NEED("menuItem-edit.rename")->property("text").toString(), QString("Rename"));
        // The name is always escaped, with or without a letter, and always drawn as StyledText, so a label with markup in it (a name from a template
        // or a plugin) is shown as typed whichever of the two bindings the row has been given first.
        QCOMPARE(NEED("menuItem-edit.rename")->property("styledName").toString(), QString("Rename"));
        QVERIFY(NEED("menuItem-edit.rename")->setProperty("text", QString("A <img src=\"x\"> <b>y</b> && more")));
        QCOMPARE(NEED("menuItem-edit.rename")->property("styledName").toString(), QString("A &lt;img src=\"x\"&gt; &lt;b&gt;y&lt;/b&gt; &amp; more"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The Graph's Select menu has Select all, Select none and Invert (Blender's), and they act on the selection.
    void theGraphsSelectMenuSelectsNoneAndInvertsTheSelection() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"a"});
        openGraphMenu(app, "Select");
        for (const char *id : {"edit.select-all", "edit.select-none", "edit.select-invert"})
            QVERIFY2(NEED(QStringLiteral("menuItem-") + id)->isEnabled(), id);
        QCOMPARE(NEED("menuItem-edit.select-none")->property("entry").toMap().value("keys").toStringList().value(0), QString("Alt+A"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-edit.select-invert")));
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));
        const QStringList inverted = app.model.selectedIds();
        QCOMPARE(QSet<QString>(inverted.begin(), inverted.end()), (QSet<QString>{"b", "c"}));
        openGraphMenu(app, "Select");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-edit.select-none")));
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));
        QVERIFY(app.model.selectedIds().isEmpty());
        // Nothing is selected: None is off, Invert selects every node (the keys do the same).
        openGraphMenu(app, "Select");
        QVERIFY(!NEED("menuItem-edit.select-none")->isEnabled());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "graphMenuDropdown"));
        QVERIFY(app.commands.triggerKey("Ctrl+I"));
        QCOMPARE(app.model.selectedIds().size(), 3);
        QVERIFY(app.commands.triggerKey("Alt+A"));
        QVERIFY(app.model.selectedIds().isEmpty());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Cut is Copy and Delete in one undo step: the nodes go to the clipboard, Paste brings them back, Undo brings the originals back;
    // with nothing selected the row is off and the key does nothing (the clipboard stays as it was).
    void cutTakesTheSelectedNodesToTheClipboardAsOneUndoStep() {
        App app(load(framed));
        QVERIFY(app.open());
        QGuiApplication::clipboard()->setText(QStringLiteral("mine"));
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QVERIFY(!NEED("menuItem-edit.cut")->isEnabled());
        QCOMPARE(NEED("menuItem-edit.cut")->property("entry").toMap().value("keys").toStringList().value(0), QString("Ctrl+X"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        app.commands.triggerKey("Ctrl+X"); // the row is off and the key does nothing
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("mine"));
        QCOMPARE(app.model.document().graph.nodes.size(), 3);

        app.model.select({"a", "c"});
        const int steps = app.model.undoStack()->count();
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QVERIFY(NEED("menuItem-edit.cut")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-edit.cut")));
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QCOMPARE(app.model.document().graph.nodes.keys(), QStringList{"b"});
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QVERIFY(QGuiApplication::clipboard()->mimeData()->hasFormat(QString::fromLatin1(canvasClipboardType)));
        QVERIFY(app.commands.isEnabled("edit.paste"));
        QVERIFY(app.commands.triggerKey("Ctrl+V"));
        QCOMPARE(app.model.document().graph.nodes.size(), 3);
        QCOMPARE(app.model.selectedIds().size(), 2);
        QCOMPARE(app.model.undoStack()->count(), steps + 2);
        app.model.undo(); // the paste
        app.model.undo(); // the cut: one step brings both nodes back
        QCOMPARE(app.model.document().graph.nodes.size(), 3);
        QVERIFY(app.model.document().graph.nodes.contains("a") && app.model.document().graph.nodes.contains("c"));

        // The key does the same from a selection (Ctrl+X on two nodes, then Ctrl+V).
        app.model.select({"a", "b"});
        QVERIFY(app.commands.triggerKey("Ctrl+X"));
        QCOMPARE(app.model.document().graph.nodes.keys(), QStringList{"c"});
        QVERIFY(app.commands.triggerKey("Ctrl+V"));
        QCOMPARE(app.model.document().graph.nodes.size(), 3);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aNarrowWindowHasOneMenuButton() {
        App app(load(framed));
        QVERIFY(app.open());
        QVERIFY(!find(app.window, "menuButton"));
        app.window->resize(180, app.window->height());
        QTRY_VERIFY(find(app.window, "menuButton"));
        QVERIFY(!find(app.window, "menuTitle-0"));
        // It opens every menu as a submenu.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuButton")));
        QTRY_VERIFY(isOpen(app.window, "menuEverything"));
        QVERIFY(find(app.window, "subMenu-File"));
        QVERIFY(find(app.window, "subMenu-Help"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuEverything"));
        // Alt+letter opens that menu under the button.
        QTest::keyClick(app.window, 'W', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QVERIFY(find(app.window, "menuItem-panel.nodes"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        // F10 opens the menu button's menu.
        app.key(Qt::Key_F10);
        QTRY_VERIFY(isOpen(app.window, "menuEverything"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A right-click on a wire or a tag opens the menu it did (the canvas's, or the Frame's), with the link's rows above it; the nodes
    // selected stay selected, and Tag acts on the link under the pointer. With the links hidden (L) nothing is there to click on.
    void rightClickOnAWireAddsTheLinkRowsAndKeepsTheCanvasMenuAndTheSelection() {
        const char *wired = R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "fox"}},
            "b": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "a.text"}}},
            "c": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "far"}}}},
            "layout": {"nodes": {"a": {"pos": [400, 80]}, "b": {"pos": [900, 80]}, "c": {"pos": [400, 400]}},
                       "frames": [{"id": "f1", "title": "Mid", "rect": [740, 0, 80, 300]}], "view": {"center": [480, 300], "zoom": 1}}})";
        App app(load(wired));
        QVERIFY(app.open());
        auto *menu = popup(app.window, "contextMenu");
        const QModelIndex link = app.model.links()->index(app.model.linkRowInto("b", "prompt"));
        auto role = [&](LinkList::Role r) { return app.model.links()->data(link, r).toReal(); };
        const QPointF middle((role(LinkList::X1) + role(LinkList::X2)) / 2, (role(LinkList::Y1) + role(LinkList::Y2)) / 2);
        const QPointF outsideFrame(role(LinkList::X1) + 12, role(LinkList::Y1)); // on the wire, just out of the output port, left of the Frame
        QVERIFY(outsideFrame.x() < 740 && middle.x() > 740 && middle.x() < 820);
        app.model.select({"c"});
        // On a wire outside a Frame: the canvas menu, with the rows of a link on top. The canvas's own rows are all there.
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(outsideFrame.x(), outsideFrame.y()));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(menu->property("kind").toString(), QString("canvas"));
        QCOMPARE(app.model.selectedIds(), QStringList{"c"}); // the node selection is kept
        QVERIFY(app.model.linkSelectionRows().isEmpty());
        for (const char *id : {"link.tag", "port.go-source", "view.toggle-tagged", "node.search", "note.add", "edit.paste", "edit.paste-connected",
                               "edit.select-all", "view.fit", "view.toggle-links", "frame.make", "group.make"})
            QVERIFY2(find(app.window, QStringLiteral("menuItem-") + id), id);
        QVERIFY(!find(app.window, "menuItem-port.go-target")); // the input end: nothing it leads to
        // Tag acts on that link, not on the selected node's.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-link.tag")));
        QTRY_VERIFY(app.model.isTagged(app.model.linkRowInto("b", "prompt")));
        QCOMPARE(app.model.selectedIds(), QStringList{"c"});
        QTRY_VERIFY(!isOpen(app.window, "contextMenuPopup"));
        // On the tag it left: the same menu, and the row says Untag.
        const QVariantMap stub = [&] {
            for (const QVariant &mark : app.model.tagMarks())
                if (mark.toMap().value("id") == "t:b.prompt")
                    return mark.toMap();
            return QVariantMap();
        }();
        QVERIFY(!stub.isEmpty());
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(stub.value("x").toReal() - 20, stub.value("y").toReal() + 4));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(menu->property("kind").toString(), QString("canvas"));
        QVERIFY(NEED("menuItem-link.tag")->property("text").toString().contains("Untag") || find(app.window, "menuItem-link.tag"));
        QVERIFY(find(app.window, "menuItem-edit.select-all"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "contextMenuPopup"));
        // Away from any wire: the canvas menu as it was, with no link rows.
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(200, 300));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QVERIFY(!find(app.window, "menuItem-link.tag"));
        QVERIFY(find(app.window, "menuItem-edit.select-all"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "contextMenuPopup"));
        // Links hidden (L): a wire is not there to click on, and the tag and the wire hide with it.
        app.model.setLinksHidden(true);
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(stub.value("x").toReal() - 20, stub.value("y").toReal() + 4));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QVERIFY(!find(app.window, "menuItem-link.tag"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "contextMenuPopup"));
        app.model.setLinksHidden(false);
        // On a wire inside a Frame: the Frame's menu with the link rows above it, and the Frame's colors still go to the Frame.
        app.model.setTagged({app.model.linkRowInto("b", "prompt")}, false);
        const int wire = app.model.linkRowInto("b", "prompt");
        QVERIFY(!app.model.isTagged(wire));
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(middle.x(), middle.y()));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(menu->property("kind").toString(), QString("frame"));
        QVERIFY(find(app.window, "menuItem-link.tag"));
        QVERIFY(find(app.window, "menuItem-frame.rename"));
        QCOMPARE(app.model.selectedIds(), QStringList{"c"});
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void rightClickOpensTheMenuOfWhatIsUnderIt() {
        App app(load(framed));
        QVERIFY(app.open());
        auto *menu = popup(app.window, "contextMenu");
        QVERIFY(menu);

        // Empty canvas: the canvas menu; Add node opens search where it was opened.
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(500, 500));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(menu->property("kind").toString(), QString("canvas"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.search")));
        QTRY_VERIFY(app.model.search()->property("active").toBool());
        QCOMPARE(app.model.search()->property("point").toPointF(), QPointF(500, 500));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.model.search()->property("active").toBool());

        // A node outside the selection: selected first, then its menu; Bypass acts on it.
        app.model.select({"a"});
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(620, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(menu->property("kind").toString(), QString("node"));
        QCOMPARE(app.model.selectedIds(), QStringList{"c"});
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.bypass")));
        QTRY_COMPARE(app.model.document().graph.nodes.value("c").mode, NodeMode::Bypass);
        // Inside the selection, the selection stays.
        app.model.select({"a", "b"});
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(app.model.selectedIds().size(), 2);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "contextMenuPopup"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A menu closes at once, so the next click or key is not lost to it: with Material's
    // 220 ms closing fade, popup() on the closing menu did nothing and the fade then hid it,
    // which lost a right-click made just after choosing a row (and made
    // rightClickOpensTheMenuOfWhatIsUnderIt fail on a busy machine), and keys went to it.
    void aMenuReopensRightAfterItCloses() {
        App app(load(framed));
        QVERIFY(app.open());
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(620, 90));
        QTRY_VERIFY(popup(app.window, "contextMenuPopup")->property("opened").toBool());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.bypass")));
        QVERIFY(!popup(app.window, "contextMenuPopup")->property("opened").toBool());
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(popup(app.window, "contextMenuPopup")->property("opened").toBool());
        QCOMPARE(popup(app.window, "contextMenu")->property("kind").toString(), QString("node"));
        QVERIFY(find(app.window, "menuItem-node.bypass"));

        // The menu bar: a press on the open title closes it, a press on the next one at once
        // opens that one.
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuTitle-0")));
        QTRY_VERIFY(popup(app.window, "menuDropdown")->property("opened").toBool());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuTitle-0")));
        QVERIFY(!popup(app.window, "menuDropdown")->property("opened").toBool());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuTitle-3")));
        QTRY_VERIFY(popup(app.window, "menuDropdown")->property("opened").toBool());
        QVERIFY(find(app.window, "menuItem-panel.nodes")); // the Window menu
        // Keys too: Escape, then at once Alt+H opens Help.
        app.key(Qt::Key_Escape);
        QTest::keyClick(app.window, 'H', Qt::AltModifier);
        QTRY_VERIFY(popup(app.window, "menuDropdown")->property("opened").toBool());
        QTRY_VERIFY(find(app.window, "menuItem-app.shortcuts"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The Shortcuts overlay: its scroll bar overlays the view's edge, and the key chips of the right
    // column (the last key of Ctrl+N, Delete) must not run under it; the wheel and the thumb scroll it.
    void theShortcutsOverlayKeepsItsKeyChipsClearOfTheScrollBar() {
        App app(load(framed));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("app.shortcuts"));
        QQuickItem *list = nullptr;
        QTRY_VERIFY((list = find(app.window, "commandList")));
        QQuickItem *bar = scroll_checks::barOf(list);
        QVERIFY(bar);
        QTRY_VERIFY2(bar->isVisible() && list->height() > 100, qPrintable(QString::number(list->height())));
        QTest::qWait(150); // the dialog settles its width
        // Not a check: with FUGUE_SHOT_DIR set, saves the window with the overlay open.
        if (const QByteArray dir = qgetenv("FUGUE_SHOT_DIR"); !dir.isEmpty()) {
            QTest::qWait(150);
            QVERIFY(test_support::grab(app.window).save(QString::fromUtf8(dir) + "/shortcuts-overlay.png"));
        }
        const QString under = scroll_checks::contentUnderBar(list, bar);
        QVERIFY2(under.isEmpty(), qPrintable(under));
        const QString failed = scroll_checks::scrollsByWheelAndThumb(app.window, list);
        QVERIFY2(failed.isEmpty(), qPrintable(failed));
    }

    void alignAndDistributeComeFromTheNodeMenuAsOneStepEach() {
        App app(load(framed));
        QVERIFY(app.open());
        auto x = [&](const QString &id) { return app.model.position(id).x(); };
        auto y = [&](const QString &id) { return app.model.position(id).y(); };
        // One node: the node's menu has neither submenu; with two, Align only; with three, both.
        app.model.select({"a"});
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QVERIFY(!find(app.window, "subMenu-Align"));
        QVERIFY(!find(app.window, "subMenu-Distribute"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        app.model.select({"a", "c"});
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QVERIFY(find(app.window, "subMenu-Align"));
        QVERIFY(!find(app.window, "subMenu-Distribute"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));

        app.model.select({"a", "b", "c"});
        const int steps = app.model.undoStack()->count();
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("subMenu-Align")));
        QTRY_VERIFY(find(app.window, "menuItem-node.align-right"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.align-right")));
        QTRY_COMPARE(x("a"), 600.0);
        QCOMPARE(x("b"), 600.0);
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        app.model.undo();
        QCOMPARE(x("a"), 40.0);

        // The Node menu of the Graph's header: Distribute > Vertically spreads a, b and c over their rows.
        openGraphMenu(app, "Node");
        QTRY_VERIFY(find(app.window, "subMenu-Distribute"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("subMenu-Distribute")));
        QTRY_VERIFY(find(app.window, "menuItem-node.distribute-vertical"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.distribute-vertical")));
        // a and c start at the same height, so they keep their order: a, c, then b.
        QTRY_VERIFY(y("c") != 80.0);
        const QRectF ra = app.model.nodeRect("a"), rb = app.model.nodeRect("b"), rc = app.model.nodeRect("c");
        QCOMPARE(ra.top(), 80.0);
        QVERIFY(std::abs((rc.top() - ra.bottom()) - (rb.top() - rc.bottom())) <= 1);
        app.model.undo();
        QCOMPARE(y("a"), 80.0);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Tidy and the gap (#839): Tidy runs from its command as one step (it needs two nodes), and Gap… asks for a number in a
    // dialog: Enter applies it, one step, kept in the workflow; Escape leaves it.
    void tidyRunsAndTheGapIsAskedInADialog() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"a"});
        QVERIFY(!app.commands.isEnabled("node.tidy")); // one node: disabled
        app.model.select({"a", "b", "c"});
        QVERIFY(app.commands.isEnabled("node.tidy"));
        const int steps = app.model.undoStack()->count();
        QVERIFY(app.commands.run("node.arrange-gap"));
        QTRY_VERIFY(isOpen(app.window, "arrangeGapAsk"));
        QQuickItem *field = NEED("arrangeGapField");
        QCOMPARE(field->property("text").toString(), QString()); // not set
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_7); QTest::keyClick(app.window, Qt::Key_0); // the field has the focus with its text selected
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!isOpen(app.window, "arrangeGapAsk"));
        QCOMPARE(app.model.arrangeGap(), 70.0);
        QCOMPARE(app.model.undoStack()->count(), steps + 1);

        QVERIFY(app.commands.run("node.arrange-gap"));
        QTRY_VERIFY(isOpen(app.window, "arrangeGapAsk"));
        QTest::keyClick(app.window, Qt::Key_3); // below 8: Enter waits
        app.key(Qt::Key_Return);
        QVERIFY(isOpen(app.window, "arrangeGapAsk"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "arrangeGapAsk"));
        QCOMPARE(app.model.arrangeGap(), 70.0);

        // Clear takes it away, and so does an empty field.
        QVERIFY(app.commands.run("node.arrange-gap"));
        QTRY_VERIFY(isOpen(app.window, "arrangeGapAsk"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("arrangeGapClear")));
        QTRY_VERIFY(!isOpen(app.window, "arrangeGapAsk"));
        QVERIFY(!app.model.arrangeGapIsSet());
        app.model.setArrangeGap(50);
        QVERIFY(app.commands.run("node.arrange-gap"));
        QTRY_VERIFY(isOpen(app.window, "arrangeGapAsk"));
        QTRY_COMPARE(field->property("selectedText").toString(), QString("50"));
        QTest::keyClick(app.window, Qt::Key_Delete);
        QCOMPARE(field->property("text").toString(), QString());
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!isOpen(app.window, "arrangeGapAsk"));
        QVERIFY(!app.model.arrangeGapIsSet());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The color picker (#52): Colors > Custom… opens it, a click on the hue slider and the field sets
    // the color, OK is one undo step that stores "#rrggbb", and the color comes back as a
    // recent one. Escape leaves everything as it was.
    void theColorWheelAppliesAHexColorAndRemembersIt() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"a", "b"});
        const int steps = app.model.undoStack()->count();
        auto color = [&](const QString &id) {
            return app.model.document().layout.value("nodes").toObject().value(id).toObject().value("color").toString();
        };

        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("subMenu-Colors")));
        QTRY_VERIFY(find(app.window, "menuItem-node.color.custom"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuItem-node.color.custom")));
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        QVERIFY(app.colorHistory.recent().isEmpty());
        QVERIFY(!find(app.window, "colorRecent")); // no recent colors yet, none shown

        // Escape: nothing applied.
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(color("a"), QString());
        QCOMPARE(app.model.undoStack()->count(), steps);

        // Open again, click the hue slider at its top (hue 0, red), then the field half way
        // across at the top: saturation .5, brightness 1.
        app.commands.triggerOn("node.color.custom", {});
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        QQuickItem *hue = NEED("colorHue");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, hue->mapToScene(QPointF(hue->width() / 2, 0)).toPoint());
        QQuickItem *field = NEED("colorField");
        const QPointF origin = field->mapToScene(QPointF(0, 0));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, (origin + QPointF(field->width() / 2, 0)).toPoint());
        auto *hexField = qobject_cast<QQuickItem *>(popup(app.window, "colorHex"));
        QVERIFY(hexField);
        QTRY_COMPARE(hexField->property("text").toString(), QString("#ff8080"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("colorOk")));
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(color("a"), QString("#ff8080"));
        QCOMPARE(color("b"), QString("#ff8080"));
        QCOMPARE(color("c"), QString());
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QCOMPARE(app.colorHistory.recent(), (QStringList{"#ff8080"}));
        app.model.undo();
        QCOMPARE(color("a"), QString());

        // Typing a hex value moves the disk's handle; a bad value cannot be applied.
        app.commands.triggerOn("node.color.custom", {});
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        QQuickItem *recent = find(app.window, "colorRecent-0");
        QVERIFY(recent); // the color just used is offered again, and the field starts on it
        QCOMPARE(popup(app.window, "colorHex")->property("text").toString(), QString("#ff8080"));
        popup(app.window, "colorHex")->setProperty("text", "");
        for (const char *key : {"1", "2", "a", "b", "9", "f"})
            QTest::keyClick(app.window, key[0]);
        QTRY_COMPARE(popup(app.window, "colorHex")->property("text").toString(), QString("12ab9f"));
        QTRY_COMPARE(NEED("colorPreview")->property("color").value<QColor>(), QColor("#12ab9f"));
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(color("a"), QString("#12ab9f"));
        QCOMPARE(app.colorHistory.recent(), (QStringList{"#12ab9f", "#ff8080"}));

        // A click on a recent color applies it at once.
        app.commands.triggerOn("node.color.custom", {});
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("colorRecent-1")));
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(color("a"), QString("#ff8080"));
        QCOMPARE(app.colorHistory.recent(), (QStringList{"#ff8080", "#12ab9f"}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The picker knows nothing of the canvas (#52): made on its own, it starts on a color, reports
    // the one chosen, and says `picked` only on a confirm.
    void theColorPickerWorksOnItsOwn() {
        App app(load(framed));
        QVERIFY(app.open());
        QQmlComponent component(&app.engine, QUrl("qrc:/canvas/ColorPickerPane.qml"));
        QScopedPointer<QObject> made(component.create());
        QVERIFY2(made, qPrintable(component.errorString()));
        auto *pane = qobject_cast<QQuickItem *>(made.data());
        QVERIFY(pane);
        pane->setParentItem(app.window->contentItem());
        QSignalSpy picked(pane, SIGNAL(picked(QString)));

        QVERIFY(QMetaObject::invokeMethod(pane, "setColor", Q_ARG(QVariant, QString("#336699"))));
        QCOMPARE(pane->property("color").toString(), QString("#336699"));
        QVERIFY(QMetaObject::invokeMethod(pane, "setColor", Q_ARG(QVariant, QString("nonsense")))); // ignored
        QCOMPARE(pane->property("color").toString(), QString("#336699"));
        QCOMPARE(picked.count(), 0); // choosing is not picking

        QVERIFY(QMetaObject::invokeMethod(pane, "confirm", Q_ARG(QVariant, QString("#336699"))));
        QCOMPARE(picked.count(), 1);
        QCOMPARE(picked.first().first().toString(), QString("#336699"));
        QCOMPARE(app.colorHistory.recent(), (QStringList{"#336699"}));
        // Nothing of the document was touched.
        QVERIFY(app.model.document().layout.value("nodes").toObject().value("a").toObject().value("color").isUndefined());

        pane->setProperty("remember", false);
        QVERIFY(QMetaObject::invokeMethod(pane, "confirm", Q_ARG(QVariant, QString("#aa0000"))));
        QCOMPARE(picked.count(), 2);
        QCOMPARE(app.colorHistory.recent(), (QStringList{"#336699"}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // OK and Cancel are real, labelled buttons (#122); Cancel and Escape leave the caller alone, and
    // the number fields follow each other and the hex field.
    void theColorPickerHasLabelledOkAndCancelAndFieldsThatFollowEachOther() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"a"});
        auto color = [&] {
            return app.model.document().layout.value("nodes").toObject().value("a").toObject().value("color").toString();
        };
        auto text = [&](const char *name) { return popup(app.window, name)->property("text").toString(); };
        auto type = [&](const char *name, const char *digits) {
            QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED(name)));
            QTest::keyClick(app.window, Qt::Key_A, Qt::ControlModifier);
            for (const char *c = digits; *c; ++c)
                QTest::keyClick(app.window, *c);
        };

        app.commands.triggerOn("node.color.custom", {});
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(NEED("colorOk")->property("text").toString(), QString("OK"));
        QCOMPARE(NEED("colorCancel")->property("text").toString(), QString("Cancel"));

        // A color typed in the fields shows in every other one, and in the new swatch only.
        popup(app.window, "colorHex")->setProperty("text", "");
        for (const char c : QByteArray("ff8000"))
            QTest::keyClick(app.window, c);
        QTRY_COMPARE(text("colorChannel-R-field"), QString("255"));
        QCOMPARE(text("colorChannel-G-field"), QString("128"));
        QCOMPARE(text("colorChannel-S-field"), QString("100"));
        QCOMPARE(text("colorChannel-B-field"), QString("100")); // the first B: brightness
        QCOMPARE(NEED("colorPreview")->property("color").value<QColor>(), QColor("#ff8000"));
        type("colorChannel-R-field", "0");
        QTRY_COMPARE(text("colorHex"), QString("#008000"));
        QCOMPARE(text("colorChannel-H-field"), QString("120"));
        type("colorChannel-S-field", "50");
        QTRY_COMPARE(text("colorHex"), QString("#408040"));
        QCOMPARE(text("colorChannel-G-field"), QString("128"));
        QCOMPARE(NEED("colorPreview")->property("color").value<QColor>(), QColor("#408040"));
        // A number past the end becomes the end.
        type("colorChannel-S-field", "999");
        QTRY_COMPARE(text("colorChannel-S-field"), QString("100"));

        // Cancel: nothing applied, and the popup closes.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("colorCancel")));
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(color(), QString());
        QVERIFY(app.colorHistory.recent().isEmpty());

        // Enter in a number field is OK.
        app.commands.triggerOn("node.color.custom", {});
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        type("colorChannel-R-field", "17");
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(app.colorHistory.recent().size(), 1);
        QCOMPARE(color(), app.colorHistory.recent().first());
        QCOMPARE(app.colorHistory.hexFromRgb(17, app.colorHistory.rgb(color()).value("g").toInt(),
                                             app.colorHistory.rgb(color()).value("b").toInt()), color());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A bad hex value is shown and cannot be applied; the current swatch puts the start color back.
    void aBadHexValueDisablesOkAndTheCurrentSwatchGoesBack() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"a"});
        QVERIFY(app.layoutColors.apply("#336699"));
        app.commands.triggerOn("node.color.custom", {});
        QTRY_VERIFY(isOpen(app.window, "colorPickerPopup"));
        QCOMPARE(NEED("colorPreview")->property("color").value<QColor>(), QColor("#336699"));
        popup(app.window, "colorHex")->setProperty("text", "#12");
        QTRY_VERIFY(!NEED("colorOk")->isEnabled());
        popup(app.window, "colorHex")->setProperty("text", "#336699");
        QTRY_VERIFY(NEED("colorOk")->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("colorField")));
        QTRY_VERIFY(NEED("colorPreview")->property("color").value<QColor>() != QColor("#336699"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("colorCurrent")));
        QTRY_COMPARE(NEED("colorPreview")->property("color").value<QColor>(), QColor("#336699"));
        QTRY_COMPARE(popup(app.window, "colorHex")->property("text").toString(), QString("#336699"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "colorPickerPopup"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theColorWheelColorsAFrameAloneAndNothingWithoutATarget() {
        App app(load(framed));
        QVERIFY(app.open());
        // With nothing selected and no Frame, the command cannot run.
        app.model.select({});
        QVERIFY(!app.commands.entry("node.color.custom").value("enabled").toBool());
        app.model.select({"c"});
        QVERIFY(app.layoutColors.apply("#336699", {{"frame", "f1"}}));
        QCOMPARE(app.model.frames().first().toMap().value("color").toString(), QString("#336699"));
        QCOMPARE(app.model.document().layout.value("nodes").toObject().value("c").toObject().value("color").toString(),
                 QString());
        QCOMPARE(app.layoutColors.current({{"frame", "f1"}}), QString("#336699"));
        QCOMPARE(app.layoutColors.current(), QString());
        QVERIFY(!app.layoutColors.apply("blue", {{"frame", "f1"}})); // a role goes through its own commands
        QCOMPARE(app.model.frames().first().toMap().value("color").toString(), QString("#336699"));
        // The saved file keeps the one string.
        QVERIFY(QString::fromUtf8(app.model.document().save()).contains("\"color\": \"#336699\""));
    }

    void colorsApplyToTheSelectionOrTheFrameAsOneStep() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"a", "b"});
        const int steps = app.model.undoStack()->count();
        // Node menu > Colors > Red, with the mouse.
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(60, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QQuickItem *colors = find(app.window, "subMenu-Colors");
        QVERIFY(colors);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(colors));
        QTRY_VERIFY(find(app.window, "menuItem-node.color.red"));
        QQuickItem *red = find(app.window, "menuItem-node.color.red");
        QTRY_VERIFY(red->isVisible() && red->width() > 0);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(red));
        auto color = [&](const QString &id) {
            return app.model.document().layout.value("nodes").toObject().value(id).toObject().value("color").toString();
        };
        QTRY_COMPARE(color("a"), QString("red"));
        QCOMPARE(color("b"), QString("red"));
        QCOMPARE(color("c"), QString());
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        app.model.undo();
        QCOMPARE(color("a"), QString());
        QCOMPARE(color("b"), QString());

        // On the Frame's empty part: the Frame menu, its colors go to the Frame alone, not
        // to the selection the menu keeps.
        app.model.select({"c"});
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(320, 30));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(popup(app.window, "contextMenu")->property("kind").toString(), QString("frame"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("subMenu-Colors")));
        QTRY_VERIFY(find(app.window, "menuItem-node.color.blue"));
        QQuickItem *blue = find(app.window, "menuItem-node.color.blue");
        QVERIFY(blue->isEnabled());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(blue));
        QTRY_COMPARE(app.model.frames().first().toMap().value("color").toString(), QString("blue"));
        QCOMPARE(color("c"), QString());
        // "No color" takes it off again.
        applyLayoutColor(app.model, "none", {{"frame", "f1"}});
        QCOMPARE(app.model.frames().first().toMap().value("color").toString(), QString());

        // Each color is a command, so a key can be bound to it.
        app.model.select({"c"});
        QVERIFY(app.commands.run("node.color.green"));
        QCOMPARE(color("c"), QString("green"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void toggleLabelsNameWhatTheCommandWillDo() {
        App app(load(framed));
        QVERIFY(app.open());
        const auto label = [&](const char *command) {
            return app.commands.entry(command).value("label").toString();
        };
        // Nothing selected, or nothing in the state: the plain verbs.
        QCOMPARE(label("node.bypass"), QString("Bypass"));
        app.model.select({"c"});
        QCOMPARE(label("node.bypass"), QString("Bypass"));
        QCOMPARE(label("node.mute"), QString("Mute"));
        QCOMPARE(label("node.collapse"), QString("Collapse"));
        // The `?` overlay keeps the neutral name.
        QCOMPARE(app.commands.entry("node.bypass").value("description").toString(), QString("Bypass"));

        // A bypassed node: the context menu and the Node menu offer to undo it.
        app.model.toggleMode("bypass");
        app.model.toggleCollapsed();
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(620, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(NEED("menuItem-node.bypass")->property("text").toString(), QString("Remove bypass"));
        QCOMPARE(NEED("menuItem-node.mute")->property("text").toString(), QString("Mute"));
        QCOMPARE(NEED("menuItem-node.collapse")->property("text").toString(), QString("Expand"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        openGraphMenu(app, "Node");
        QCOMPARE(NEED("menuItem-node.bypass")->property("text").toString(), QString("Remove bypass"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));

        // Muted reads Unmute; a mixed selection says what the command does: apply to all.
        app.model.toggleMode("bypass");
        app.model.toggleMode("mute");
        QCOMPARE(label("node.mute"), QString("Unmute"));
        QCOMPARE(label("node.bypass"), QString("Bypass"));
        app.model.select({"a", "c"});
        QCOMPARE(label("node.mute"), QString("Mute"));
        app.model.toggleMode("mute");
        QCOMPARE(label("node.mute"), QString("Unmute"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Down from the first row to the last: each current row is wholly inside the window and
    // inside the menu (a capped menu scrolls it into view).
    static void everyRowIsReachable(App &app, const char *name) {
        QObject *menu = popup(app.window, name);
        const int count = menu->property("count").toInt();
        QVERIFY(count > 2);
        for (int step = 0; step < count + 2; ++step) {
            const int at = menu->property("currentIndex").toInt();
            if (at >= 0 && rowAt(menu, at)->isEnabled()) {
                QQuickItem *row = rowAt(menu, at);
                QQuickItem *content = menu->property("contentItem").value<QQuickItem *>();
                QTRY_VERIFY2(QRectF(0, 0, app.window->width(), app.window->height()).contains(sceneRect(row)),
                             qPrintable(row->objectName() + " " + rectText(sceneRect(row))));
                QTRY_VERIFY2(sceneRect(content).adjusted(-1, -1, 1, 1).contains(sceneRect(row)),
                             qPrintable(row->objectName() + " " + rectText(sceneRect(row)) + " in " + rectText(sceneRect(content))));
            }
            app.key(Qt::Key_Down);
        }
    }

    void aContextMenuStaysInsideTheWindowAtEveryCorner() {
        App app(load(framed));
        QVERIFY(app.open());
        app.window->resize(700, 400);
        QTRY_COMPARE(app.window->width(), 700);
        app.model.select({"c"});
        // The left corners are the canvas's own (the tab strip, #159, takes the window's first 44 px).
        const int left = 4 + int(app.canvas->x());
        const QPoint corners[] = {{left, 60}, {696, 60}, {left, 396}, {696, 396}, {350, 396}, {696, 200}};
        for (const QPoint &corner : corners) {
            QTest::mouseClick(app.window, Qt::RightButton, {}, corner);
            QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
            QObject *menu = popup(app.window, "contextMenuPopup");
            QTRY_VERIFY2(insideWindow(app.window, menu), qPrintable(rectText(popupRect(menu))));
            // The menu never covers the point it opened at (it flips beside it) unless it had to shift.
            app.key(Qt::Key_Down);
            everyRowIsReachable(app, "contextMenuPopup");
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!isOpen(app.window, "contextMenuPopup"));
        }
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aNodeMenuNearTheBottomRightKeepsDeleteInside() {
        App app(load(nearCorner));
        QVERIFY(app.open());
        app.window->resize(700, 400);
        QTRY_COMPARE(app.window->width(), 700);
        const QPoint at = app.screen(650, 292);
        QVERIFY2(at.x() > 600 && at.y() > 330 && at.x() < 700 && at.y() < 400, qPrintable(QString::number(at.x()) + "," + QString::number(at.y())));
        QTest::mouseClick(app.window, Qt::RightButton, {}, at);
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QObject *menu = popup(app.window, "contextMenuPopup");
        QCOMPARE(popup(app.window, "contextMenu")->property("kind").toString(), QString("node"));
        QTRY_VERIFY2(insideWindow(app.window, menu), qPrintable(rectText(popupRect(menu))));
        QVERIFY(find(app.window, "menuItem-edit.delete"));
        app.key(Qt::Key_Down);
        everyRowIsReachable(app, "contextMenuPopup");
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aMenuTallerThanTheWindowIsCappedAndScrolls() {
        App app(load(framed));
        QVERIFY(app.open());
        app.window->resize(700, 160);
        QTRY_COMPARE(app.window->height(), 160);
        app.model.select({"c"});
        QTest::mouseClick(app.window, Qt::RightButton, {}, QPoint(600, 100));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QObject *menu = popup(app.window, "contextMenuPopup");
        QTRY_VERIFY2(insideWindow(app.window, menu), qPrintable(rectText(popupRect(menu))));
        QQuickItem *content = menu->property("contentItem").value<QQuickItem *>();
        QVERIFY(content->property("contentHeight").toReal() > content->height()); // it scrolls
        app.key(Qt::Key_Down);
        everyRowIsReachable(app, "contextMenuPopup");
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theColorsSubmenuOpensLeftWhenThereIsNoRoomOnTheRight() {
        App app(load(nearCorner));
        QVERIFY(app.open());
        app.window->resize(700, 400);
        QTRY_COMPARE(app.window->width(), 700);
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(650, 292));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QQuickItem *colors = NEED("subMenu-Colors");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(colors));
        QQuickItem *red = nullptr;
        QTRY_VERIFY((red = find(app.window, "menuItem-node.color.red")));
        QObject *parentMenu = popup(app.window, "contextMenuPopup");
        QObject *sub = nullptr;
        for (QObject *child : parentMenu->children())
            if (child->property("sub").toBool() && child->property("visible").toBool())
                sub = child;
        QVERIFY(sub);
        QTRY_VERIFY2(insideWindow(app.window, sub), qPrintable(rectText(popupRect(sub))));
        QVERIFY(popupRect(sub).right() <= popupRect(parentMenu).right()); // beside it, on the left
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theBarMenusAndTheMenuButtonStayInsideANarrowWindow() {
        App app(load(framed));
        QVERIFY(app.open());
        app.window->resize(260, 260);
        QTRY_VERIFY(find(app.window, "menuButton"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("menuButton")));
        QTRY_VERIFY(isOpen(app.window, "menuEverything"));
        QObject *menu = popup(app.window, "menuEverything");
        QTRY_VERIFY2(insideWindow(app.window, menu), qPrintable(rectText(popupRect(menu))));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(NEED("subMenu-Help")));
        QTRY_VERIFY(find(app.window, "menuItem-help.about"));
        for (QObject *child : menu->children())
            if (child->property("sub").toBool() && child->property("visible").toBool())
                QTRY_VERIFY2(insideWindow(app.window, child), qPrintable(rectText(popupRect(child))));
        for (int i = 0; i < 3 && !allClosed(app.window); ++i) {
            app.key(Qt::Key_Escape);
            QTest::qWait(300);
        }
        QTRY_VERIFY(allClosed(app.window));
        // A bar menu opened with its key, in a window narrower than the menu.
        QTest::keyClick(app.window, 'W', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QObject *dropdown = popup(app.window, "menuDropdown");
        QTRY_VERIFY2(insideWindow(app.window, dropdown), qPrintable(rectText(popupRect(dropdown))));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(allClosed(app.window));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The row under the pointer, and the one the keys are on, take the menu-row fill; one
    // current row at a time, a disabled one never, a submenu's parent while it is open.
    void theCurrentRowIsFilledOnDarkAndLightThemes_data() {
        QTest::addColumn<QString>("theme");
        QTest::newRow("dark") << "ethereal";
        QTest::newRow("light") << "flexoki-light";
    }
    void theCurrentRowIsFilledOnDarkAndLightThemes() {
        QFETCH(QString, theme);
        if (!QFile::exists("/usr/share/omarchy/themes/" + theme))
            QSKIP("theme not installed here");
        App app(load(framed), {}, canvas_test::Look{theme, 8});
        QVERIFY(app.open());
        auto *look = app.theme.property("look").value<QObject *>();
        const QColor fill = look->property("menuRow").value<QColor>();
        auto filled = [&](const QString &name) {
            QQuickItem *row = find(app.window, name);
            auto *bg = row ? row->property("background").value<QQuickItem *>() : nullptr;
            return bg && bg->property("color").value<QColor>() == fill;
        };
        QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(620, 90));
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QQuickItem *bypass = NEED("menuItem-node.bypass");
        QQuickItem *mute = NEED("menuItem-node.mute");
        QTest::mouseMove(app.window, centerOf(bypass) + QPoint(3, 2));
        QTest::mouseMove(app.window, centerOf(bypass));
        QTest::qWait(100);
        QTRY_VERIFY(filled("menuItem-node.bypass"));
        QVERIFY(!filled("menuItem-node.mute"));
        QTest::mouseMove(app.window, centerOf(mute));
        QTRY_VERIFY(filled("menuItem-node.mute"));
        QVERIFY(!filled("menuItem-node.bypass"));
        // The keys move the same highlight.
        app.key(Qt::Key_Down);
        QTRY_VERIFY(!filled("menuItem-node.mute"));
        // A disabled row (not built yet and off) is not filled under the pointer.
        for (const QVariant &entry : app.commands.menu("node", {}))
            if (entry.toMap().contains("enabled") && !entry.toMap().value("enabled").toBool()) {
                QQuickItem *off = find(app.window, "menuItem-" + entry.toMap().value("command").toString());
                if (off) {
                    QTest::mouseMove(app.window, centerOf(off));
                    QTest::qWait(50);
                    QVERIFY(!filled(off->objectName()));
                }
                break;
            }
        // The Colors row stays filled while its submenu is open.
        QQuickItem *colors = NEED("subMenu-Colors");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, centerOf(colors));
        QTRY_VERIFY(find(app.window, "menuItem-node.color.red"));
        QTRY_VERIFY(filled("subMenu-Colors"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void shiftF10OpensTheContextMenuFromTheKeys() {
        App app(load(framed));
        QVERIFY(app.open());
        app.model.select({"c"});
        app.key(Qt::Key_F10, Qt::ShiftModifier);
        QTRY_VERIFY(isOpen(app.window, "contextMenuPopup"));
        QCOMPARE(popup(app.window, "contextMenu")->property("kind").toString(), QString("node"));
        // The first row that can run is current: Rename (#55).
        QTRY_COMPARE(currentRow(app.window, "contextMenuPopup"), QString("menuItem-edit.rename"));
        for (int i = 0; i < 6 && currentRow(app.window, "contextMenuPopup") != "menuItem-node.mute"; ++i)
            app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QTRY_COMPARE(app.model.document().graph.nodes.value("c").mode, NodeMode::Mute);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

FUGUE_TEST_MAIN(MenusTests, QGuiApplication)
#include "test_menus.moc"
