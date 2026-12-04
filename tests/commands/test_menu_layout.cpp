// The window bar's and the area headers' layout rules (#262), at the menu model: which menus a view type's header
// holds (and that each is a real tree), and the workflow tab strip's widths and scroll. No window.
//
// Seams: menu/menus.h, menu/menu_layout_qml.h.

#include <QtTest>

#include <functional>

#include "menu/menu_layout_qml.h"
#include "menu/menus.h"

using namespace fugue;

namespace {

// The ids of one menu's rows, a separator as "-" and a submenu as "> title".
QStringList rows(const QVariantList &items) {
    QStringList out;
    for (const QVariant &value : items) {
        const QVariantMap item = value.toMap();
        out << (item.value("separator").toBool() ? QString("-") : item.contains("items") ? "> " + item.value("title").toString()
                : item.contains("command") ? item.value("command").toString() : "? " + item.value("placeholder").toString());
    }
    return out;
}
QVariantList menuOf(const QVariantList &tree, const QString &title) {
    for (const QVariant &menu : tree)
        if (menu.toMap().value("title").toString() == title)
            return menu.toMap().value("items").toList();
    return {};
}
QVariantList submenuOf(const QVariantList &items, const QString &title) {
    for (const QVariant &item : items)
        if (item.toMap().value("title").toString() == title)
            return item.toMap().value("items").toList();
    return {};
}

} // namespace

class TestMenuLayout : public QObject {
    Q_OBJECT
private slots:
    void aViewTypesHeaderHoldsItsOwnMenus() {
        const menus::ViewMenus graph = menus::viewMenus("graph");
        QVERIFY(menus::names().contains(graph.tree));
        QVERIFY(!graph.needsView);
        const menus::ViewMenus canvas = menus::viewMenus("canvas");
        QCOMPARE(canvas.tree, QString("canvas-view"));
        QVERIFY(canvas.needsView);
        QVERIFY(canvas.prefix != graph.prefix); // two bars of one window never share an object name
        QVERIFY(canvas.prefix != QString("canvas")); // nor with the File > Canvas… dialog's bar
        QVERIFY(menus::viewMenus("a-newer-view").tree.isEmpty());
        QCOMPARE(MenuLayout().viewMenus("canvas").value("tree").toString(), canvas.tree);
    }

    // The window bar holds only global menus: none of a view's menus are in it, and no view menu is global.
    void theWindowBarHoldsNoViewsMenus() {
        QStringList global;
        for (const QVariant &menu : menus::tree("bar"))
            global << menu.toMap().value("title").toString();
        QCOMPARE(global, (QStringList{"&File", "&Edit", "&Run", "&Window", "&Help"}));
        for (const char *view : {"graph", "canvas"})
            QVERIFY(!menus::tree(menus::viewMenus(view).tree).isEmpty());
        // The Canvas view's own Edit stays the view's: the window's Edit is the graph's, so each is told apart by its bar.
        QCOMPARE(menus::tree("canvas-view").first().toMap().value("title").toString(), QString("&Canvas"));
    }

    // --- The menus' order (the review of 2026-12-02, docs/ui-ergonomics.md): checked on the trees, with no window ---

    // File is in groups, and Quit is alone and last (Microsoft's, KDE's and GNOME's File menus).
    void fileIsGroupedAndQuitIsLastAndAlone() {
        const QStringList file = rows(menuOf(menus::tree("bar"), "&File"));
        QCOMPARE(file.last(), QString("app.quit"));
        QCOMPARE(file.at(file.size() - 2), QString("-"));
        QCOMPARE(file.at(file.size() - 3), QString("tab.close-all"));
        QCOMPARE(file.mid(0, 4), (QStringList{"file.new", "file.open", "file.open-clipboard", "-"}));
        // The workflow's own rows are together, Make app and Edit app among them, and Close has its own group.
        const qsizetype save = file.indexOf("file.save");
        QVERIFY(file.indexOf("app.make") > save && file.indexOf("file.export-compiled") > file.indexOf("app.make"));
        QVERIFY(file.indexOf("-", save) > file.indexOf("file.export-compiled"));
        QVERIFY(file.indexOf("file.close") > file.indexOf("-", save));
        // Every row once.
        QCOMPARE(QSet<QString>(file.begin(), file.end()).size(), file.size() - int(file.count("-")) + 1);
    }

    void editHoldsPasteWithConnectionsAndNotTheCacheRow() {
        const QStringList edit = rows(menuOf(menus::tree("bar"), "&Edit"));
        QCOMPARE(edit, (QStringList{"edit.undo", "edit.redo", "-", "edit.cut", "edit.copy", "edit.paste", "edit.paste-connected", "-", "edit.clear", "-", "app.settings"}));
    }

    // Window: the bars are one submenu (with the way back), the panels are rows, no row twice.
    void theWindowMenuHoldsTheBarsInASubmenu() {
        const QVariantList window = menuOf(menus::tree("bar"), "&Window");
        const QStringList top = rows(window);
        QCOMPARE(top.count("> &Bars"), 1);
        QVERIFY(!top.contains("view.toggle-menu-bar")); // in the submenu
        const QStringList bars = rows(submenuOf(window, "&Bars"));
        QCOMPARE(bars.first(), QString("view.toggle-menu-bar"));
        QCOMPARE(bars.last(), QString("view.reset-bars"));
        QCOMPARE(bars.size(), 9);
        for (const char *panel : {"panel.nodes", "panel.workflows", "panel.models", "panel.queue", "view.focus-mode", "view.reset-layout"})
            QVERIFY2(top.contains(panel), panel);
        QSet<QString> seen;
        for (const QString &row : top + bars)
            if (row != "-")
                {
                QVERIFY2(!seen.contains(row) || row.startsWith(">"), qPrintable(row + " is listed twice"));
                seen.insert(row);
            }
        QVERIFY(top.size() <= 24); // GNOME: three to twelve rows, and the window keeps a budget
    }

    // The Graph's Node menu is in the node's right-click order, Delete alone at the end; its group rows are a submenu.
    void theNodeMenuAndTheNodesContextMenuAgree() {
        const QStringList header = rows(menuOf(menus::tree("graph"), "&Node"));
        QCOMPARE(header.last(), QString("edit.delete"));
        QCOMPARE(header.at(header.size() - 2), QString("-"));
        QCOMPARE(header.at(header.size() - 3), QString("node.run-on"));
        QVERIFY(header.contains("> &Group"));
        QVERIFY(!header.contains("group.make")); // inside Group
        const QStringList context = rows(menus::tree("node"));
        QCOMPARE(context.last(), QString("edit.delete"));
        QCOMPARE(context.at(context.size() - 2), QString("-"));
        // The shared rows come in the same order in both.
        QStringList shared;
        for (const QString &id : header)
            if (context.contains(id) && id != "-")
                shared << id;
        QStringList sameInContext;
        for (const QString &id : context)
            if (shared.contains(id))
                sameInContext << id;
        // Clone and Copy are the context menu's learned place (Copy, Clone before Frame); the order of what both hold is the same
        // but for them.
        shared.removeAll("edit.clone");
        sameInContext.removeAll("edit.clone");
        QCOMPARE(sameInContext, shared);
        // The Node menu was 31 rows; it is 22 now (GNOME: submenus hold three to six, a menu twelve; the node's own menu is the long one).
        for (const QVariant &menu : menus::tree("graph")) {
            const QStringList menuRows = rows(menu.toMap().value("items").toList());
            QVERIFY2(menuRows.size() - menuRows.count("-") <= 24, qPrintable(menu.toMap().value("title").toString()));
        }
    }

    void theGraphsSelectMenuHasAllNoneAndInvert() {
        const QVariantList graph = menus::tree("graph");
        QCOMPARE(rows(menuOf(graph, "&Select")), (QStringList{"edit.select-all", "edit.select-none", "edit.select-invert", "-", "port.jump", "port.back", "-", "note.next", "note.previous", "-",
                                                          "control-panel.next", "control-panel.previous"}));
        QCOMPARE(rows(menuOf(graph, "&View")).last(), QString("view.toggle-app")); // moved to the bottom, kept in View
        QCOMPARE(rows(menuOf(graph, "&View")).first(), QString("view.zoom-in")); // zoom before fit
        QVERIFY(rows(menuOf(graph, "&Add")).contains("panel.nodes"));
        // Paste with connections is Edit's, beside Paste.
        QVERIFY(!rows(menuOf(graph, "&Add")).contains("edit.paste-connected"));
    }

    // Canvas Layer: New, Duplicate, Delete first; masks in a Layer mask submenu; Transform is in Edit with Free transform.
    void theCanvasLayerMenuOpensWithTheLayerRowsAndKeepsMasksInASubmenu() {
        const QVariantList canvas = menus::tree("canvas-view");
        const QVariantList layer = menuOf(canvas, "&Layer");
        QCOMPARE(rows(layer).mid(0, 4), (QStringList{"canvas-view.new-layer", "canvas-view.duplicate-layer", "canvas-view.delete-layer", "-"}));
        QVERIFY(rows(layer).contains("> Layer &mask"));
        QVERIFY(!rows(layer).contains("canvas-view.add-mask"));
        QVERIFY(rows(submenuOf(layer, "Layer &mask")).contains("canvas-view.add-mask"));
        QVERIFY(!rows(layer).contains("> &Transform"));
        const QStringList edit = rows(menuOf(canvas, "&Edit"));
        QVERIFY(edit.indexOf("> &Transform") > edit.indexOf("canvas-view.free-transform"));
        QCOMPARE(edit.at(edit.indexOf("canvas-view.free-transform") - 1), QString("-"));
        // The clipboard rows are Cut, Copy, Paste (Microsoft's, Qt's order) after Undo and Redo, and the Canvas variants follow Copy.
        QCOMPARE(edit.mid(0, 4), (QStringList{"canvas-view.undo", "canvas-view.redo", "-", "canvas-view.cut"}));
        QCOMPARE(edit.at(4), QString("canvas-view.copy"));
        QVERIFY(edit.indexOf("canvas-view.paste-layer") > edit.indexOf("canvas-view.copy-mask"));
        // Select is Photoshop's order, Quick Mask last.
        const QStringList select = rows(menuOf(canvas, "&Select"));
        QCOMPARE(select.mid(0, 3), (QStringList{"canvas-view.select-all", "canvas-view.deselect", "canvas-view.invert-selection"}));
        QCOMPARE(select.last(), QString("canvas-view.use-selection"));
        // View: zoom before fit; the brush steps are not tools.
        const QVariantList view = menuOf(canvas, "&View");
        QCOMPARE(rows(view).mid(0, 3), (QStringList{"canvas-view.zoom-in", "canvas-view.zoom-out", "canvas-view.fit"}));
        QVERIFY(!rows(submenuOf(view, "&Tools")).contains("canvas-view.brush-smaller"));
        QVERIFY(rows(submenuOf(view, "&Brush")).contains("canvas-view.brush-smaller"));
        // Place picture is with the rows that bring a picture in.
        const QStringList canvasMenu = rows(menuOf(canvas, "&Canvas"));
        QCOMPARE(canvasMenu.mid(0, 5), (QStringList{"canvas-view.new", "canvas-view.open", "canvas-view.import", "canvas-view.place-picture", "-"}));
    }

    // Every submenu row of a menu tree is one a person can name by a title: no empty one, and the same title never twice in a menu.
    void aMenuHoldsNoSubmenuTwice() {
        for (const QString &name : menus::names()) {
            std::function<void(const QVariantList &)> walk = [&](const QVariantList &items) {
                QStringList titles;
                for (const QVariant &value : items) {
                    const QVariantMap item = value.toMap();
                    if (!item.contains("items"))
                        continue;
                    QVERIFY2(!item.value("items").toList().isEmpty(), qPrintable(name));
                    titles << item.value("title").toString();
                    walk(item.value("items").toList());
                }
                QCOMPARE(QSet<QString>(titles.begin(), titles.end()).size(), titles.size());
            };
            walk(menus::tree(name));
        }
    }

    void tabsShrinkFromPreferredToMinimumThenTheStripScrolls() {
        QCOMPARE(menus::tabWidth(0, 500, 176, 64), 0.0);
        QCOMPARE(menus::tabWidth(2, 500, 176, 64), 176.0);   // they fit
        QCOMPARE(menus::tabWidth(4, 500, 176, 64), 125.0);   // they share the room
        QCOMPARE(menus::tabWidth(20, 500, 176, 64), 64.0);   // the least a tab is
        QCOMPARE(menus::tabWidth(3, 10, 176, 64), 64.0);     // no room at all
    }

    void theCurrentTabStaysInViewWithTheLeastMove() {
        // 10 tabs of 64 in 256: content 640, most offset 384.
        QCOMPARE(menus::tabScroll(0, 10, 64, 256, 0), 0.0);
        QCOMPARE(menus::tabScroll(3, 10, 64, 256, 0), 0.0);    // the last whole tab: stays
        QCOMPARE(menus::tabScroll(4, 10, 64, 256, 0), 64.0);   // one step to show it
        QCOMPARE(menus::tabScroll(1, 10, 64, 256, 200), 64.0); // brought back from the right
        QCOMPARE(menus::tabScroll(9, 10, 64, 256, 0), 384.0);
        QCOMPARE(menus::tabScroll(2, 3, 64, 256, 90), 0.0);    // all fit: no scroll, whatever it was
        QCOMPARE(menus::tabScroll(-1, 10, 64, 256, 9999), 384.0); // no current tab: only clamped
    }
};

QTEST_GUILESS_MAIN(TestMenuLayout)
#include "test_menu_layout.moc"
