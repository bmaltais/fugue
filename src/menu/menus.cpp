#include "menu/menus.h"

#include <QCoreApplication>
#include <QVariantMap>

#include <algorithm>

namespace fugue::menus {

namespace {

QVariantMap command(const char *id) { return {{"command", QString::fromLatin1(id)}}; }
// A context menu's command that is left out where it does not apply (a group's on a plain node,
// an image's on a node with none), rather than shown off (#72).
QVariantMap ifOn(const char *id) { return {{"command", QString::fromLatin1(id)}, {"hideWhenOff", true}}; }
QVariantMap separator() { return {{"separator", true}}; }
// A row of a window bar menu whose access key is the standard one of its name (Save as: A) where the name, in the language shown,
// has that letter; any other row's letter is picked from its name (CommandRegistry::menu).
QVariantMap withAccess(const char *id, char letter) {
    return {{"command", QString::fromLatin1(id)}, {"accessHint", QString(QLatin1Char(letter))}};
}
// A feature that is planned and not built: a greyed row, never a command (no handler, no key), whose tooltip says which
// issue builds it (#232, docs/canvas-menus-research.md).
QVariantMap planned(const char *title, int issue) {
    return {{"placeholder", QString::fromUtf8(title)}, {"issue", issue}};
}
QVariantMap danger(const char *id) { return {{"command", QString::fromLatin1(id)}, {"danger", true}}; }
QVariantMap submenu(const char *title, const QVariantList &items) {
    return {{"title", QString::fromUtf8(title)}, {"items", items}};
}

QVariantMap colors() {
    QVariantList items;
    for (const QString &role : colorRoles())
        items.append(QVariantMap{{"command", QStringLiteral("node.color.") + role}, {"swatch", role}});
    // The color wheel (#52), after the roles, in a chunk of its own.
    items.append(QVariantMap{{"separator", true}});
    items.append(QVariantMap{{"command", QStringLiteral("node.color.custom")}});
    return {{"title", QStringLiteral(QT_TRANSLATE_NOOP("Menu", "&Colors"))}, {"items", items}, {"swatches", true}};
}

// Align and Distribute (#58), after the toggles in the Node menu and the node's menu. In the
// node's menu a command that does not apply is left out, and a submenu left empty with it.
QVariantMap arrangeMenu(const char *title, std::initializer_list<const char *> ids, bool hideWhenOff) {
    QVariantList items;
    for (const char *id : ids)
        items.append(hideWhenOff ? ifOn(id) : command(id));
    return {{"title", QString::fromUtf8(title)}, {"items", items}};
}

QVariantMap align(bool hideWhenOff) {
    return arrangeMenu(QT_TRANSLATE_NOOP("Menu", "&Align"),
                       {"node.align-left", "node.align-right", "node.align-top", "node.align-bottom"}, hideWhenOff);
}

// The gap Tidy and Distribute leave (#839) is a setting of the workflow, not of the selection: it is in the bar's
// submenu, and always there; the node's menu keeps only what acts on the selected nodes.
QVariantMap distribute(bool hideWhenOff) {
    QVariantMap menu = arrangeMenu(QT_TRANSLATE_NOOP("Menu", "&Distribute"),
                                   {"node.distribute-horizontal", "node.distribute-vertical"}, hideWhenOff);
    if (!hideWhenOff) {
        QVariantList items = menu.value("items").toList();
        items.append(separator());
        items.append(command("node.arrange-gap"));
        menu.insert("items", items);
    }
    return menu;
}

// The picture mode (#263), a choice of three with a check on the one in force.
QVariantMap pictureMenu() {
    return submenu(QT_TRANSLATE_NOOP("Menu", "&Picture"),
                   {command("view.picture-smart"), command("view.picture-sinks"), command("view.picture-all")});
}

// The Run menu, and the menu behind the run toolbar's split button (#60): the same rows.
QVariantList runItems() {
    return {command("run.start"), command("run.start-first"), command("run.to-here"), command("run.from-here"), separator(), command("run.cancel")};
}

// The Bars and panels submenu (#129), as Photoshop's Window menu: every bar and panel with a check
// while it is shown, then focus mode and the way back. A submenu of the empty graph's menu, so a hidden menu bar can be
// found again with a right click. The Window menu itself has the bars in a Bars submenu and the panels beside it (windowMenu).
QVariantList windowItems() {
    return {command("view.toggle-menu-bar"), command("view.toggle-tabs"), command("view.toggle-run-toolbar"),
            command("view.toggle-selection-toolbar"), command("view.toggle-breadcrumb"), command("view.toggle-run-status"),
            command("view.toggle-zoom-readout"), separator(),
            command("panel.nodes"), command("panel.workflows"), command("panel.models"), command("panel.queue"), separator(),
            command("view.focus-mode"), command("view.reset-bars")};
}

QVariantMap barsMenu() {
    return submenu(QT_TRANSLATE_NOOP("Menu", "&Bars and panels"), windowItems());
}

// The Window menu (#262, Blender's): the window's own furniture, not a view's. The App view, the bars (rarely toggled, so
// in a submenu with the way back), the panels as nouns with a check, focus mode, then the areas. 14 rows, not 21.
QVariantList windowMenu() {
    return {command("view.toggle-app"), command("view.toggle-app-inputs"), separator(),
            submenu(QT_TRANSLATE_NOOP("Menu", "&Bars"),
                    {command("view.toggle-menu-bar"), command("view.toggle-tabs"), command("view.toggle-run-toolbar"),
                     command("view.toggle-selection-toolbar"), command("view.toggle-breadcrumb"), command("view.toggle-run-status"),
                     command("view.toggle-zoom-readout"), separator(), command("view.reset-bars")}),
            separator(),
            command("panel.nodes"), command("panel.workflows"), command("panel.models"), command("panel.queue"), separator(),
            command("view.focus-mode"), separator(),
            // The areas: split, close, then the view the active area shows and the way back.
            command("area.split-row"), command("area.split-column"), command("area.close"), separator(),
            command("area.view-graph"), command("area.view-canvas"), command("view.reset-layout")};
}

// The window bar (#262, Blender's top bar): what is global to the window and its documents. Each view's own menus are in
// its area's header (graph() and canvasView()).
QVariantList bar() {
    return {
        // File, in groups of related rows (Microsoft's, KDE's and GNOME's File menus): start something (a workflow, a template, an
        // app or project), the canvases, what is done to this workflow (save, rename, make it an app, share), closing, and Quit
        // alone at the end. Make app… and Edit app… both show here (the bar shows rows that do not apply, off).
        submenu(QT_TRANSLATE_NOOP("Menu", "&File"),
                {command("file.new"), command("file.open"), command("file.open-clipboard"), separator(),
                 command("file.templates"), command("app.show-all"), command("file.projects"), separator(),
                 command("canvas.new"), command("canvas.paste-new"), command("file.canvas-view"), command("app.photocraft"), separator(),
                 command("file.save"), withAccess("file.save-as", 'A'), command("file.rename"), command("file.duplicate"),
                 command("app.make"), ifOn("app.edit"), command("file.export-share"), command("file.export-compiled"), separator(),
                 command("file.close"), command("file.close-others"), command("tab.close-all"), separator(),
                 command("app.quit")}),
        // Edit: the document's Undo and Redo (which follow the active area), the clipboard with its paste variant, Clear, Settings.
        // Clear image preview cache… is Settings > Cache's (its command stays, for the keymap and the CLI's listing).
        submenu(QT_TRANSLATE_NOOP("Menu", "&Edit"),
                {command("edit.undo"), command("edit.redo"), separator(),
                 command("edit.cut"), command("edit.copy"), command("edit.paste"), command("edit.paste-connected"), separator(),
                 command("edit.clear"), separator(), command("app.settings")}),
        submenu(QT_TRANSLATE_NOOP("Menu", "&Run"), runItems()),
        submenu(QT_TRANSLATE_NOOP("Menu", "&Window"), windowMenu()),
        submenu(QT_TRANSLATE_NOOP("Menu", "&Help"),
                {command("app.shortcuts"), command("help.docs"), command("help.report-issue"), separator(),
                 command("help.about")}),
    };
}

// The group rows of the Node menu: make and undo one, go in and out, then what a group definition offers. A submenu (Microsoft: three
// or more commands that begin with the same word); the node's context menu keeps them flat, in the place people learned.
QVariantMap groupMenu() {
    return submenu(QT_TRANSLATE_NOOP("Menu", "&Group"),
                   {command("group.make"), command("group.ungroup"), separator(), command("group.enter"), command("group.leave"), separator(),
                    command("group.make-unique"), command("group.interface"), command("group.save-to-library"), command("group.update")});
}

// The Graph view's own menus (#262), in the header of the area that shows it, as Blender's Node Editor has View, Select, Add and
// Node. Run is not here: it is the window's (Blender's Render menu).
QVariantList graph() {
    return {
        // View: zoom before fit (Microsoft's View menu, Photoshop's), the links, the App view last.
        submenu(QT_TRANSLATE_NOOP("Menu", "&View"),
                {command("view.zoom-in"), command("view.zoom-out"), command("view.fit"), separator(),
                 command("view.toggle-links"), command("view.toggle-tagged"), command("link.tag"), pictureMenu(), separator(), command("view.toggle-app")}),
        // Select: all, none, invert (Blender's), and the jump along a link, which selects the node at its other end.
        submenu(QT_TRANSLATE_NOOP("Menu", "&Select"),
                {command("edit.select-all"), command("edit.select-none"), command("edit.select-invert"), separator(),
                 command("port.jump"), command("port.back"), separator(), command("note.next"), command("note.previous"), separator(),
                 command("control-panel.next"), command("control-panel.previous")}),
        // Add: the search, and the library to browse.
        submenu(QT_TRANSLATE_NOOP("Menu", "&Add"), {command("node.search"), command("note.add"), command("control-panel.add"), separator(), command("panel.nodes")}),
        // Node, in the order of the node's context menu (node()): names, the toggles, pictures, colors, layout, image rows,
        // clone, frame and groups, version and where it runs, and Delete alone at the end.
        submenu(QT_TRANSLATE_NOOP("Menu", "&Node"),
                {command("edit.rename"), ifOn("node.edit-text"), ifOn("node.view-skill"), ifOn("node.open-skill-folder"), ifOn("node.keep-skill-version"), separator(),
                 command("node.bypass"), command("node.mute"), command("node.freeze"), command("node.collapse"), command("node.pin"), separator(),
                 ifOn("node.picture-show"), ifOn("node.picture-hide"), ifOn("node.picture-default"), separator(),
                 colors(), separator(),
                 command("node.tidy"), align(false), distribute(false), separator(),
                 command("node.open-image"), command("node.copy-image"), command("node.save-image"), separator(),
                 command("edit.clone"), separator(),
                 command("frame.make"), command("frame.switch"), groupMenu(), separator(),
                 command("node.move-version"), command("node.run-on"), separator(),
                 command("edit.delete")}),
    };
}

// The Canvas view's own menu bar (#232 slice B), hosted in the view (CanvasView.qml): its File, Edit, Select, Layer and
// View menus. Every toolbar and tool-strip option of the view is a row here; rows of features not built yet are
// `planned` placeholders.
QVariantList canvasView() {
    return {
        // Canvas: get a picture in (new, open, import, place), get it out (export, share, automate), look after the canvas (rename,
        // duplicate, size, edit in another program), clear or delete it, close.
        submenu(QT_TRANSLATE_NOOP("Menu", "&Canvas"),
                {command("canvas-view.new"), command("canvas-view.open"), command("canvas-view.import"), command("canvas-view.place-picture"), separator(),
                 submenu(QT_TRANSLATE_NOOP("Menu", "&Export"),
                         {command("canvas-view.export"), separator(),
                          command("canvas-view.export-options"), command("canvas-view.export-layers"),
                          planned(QT_TRANSLATE_NOOP("Menu", "Export PSD…"), 227)}),
                 command("canvas-view.share"),
                 submenu(QT_TRANSLATE_NOOP("Menu", "&Automate"), {command("canvas-view.batch")}), separator(),
                 command("canvas-view.rename"), command("canvas-view.duplicate"),
                 planned(QT_TRANSLATE_NOOP("Menu", "Canvas size…"), 240),
                 // One row per installed editor that opens a Photoshop file, put in by the view (CanvasView.qml menuItems): the
                 // editor's name in a submenu, or "Edit in <name>" when there is one; none: left out (#847).
                 submenu(QT_TRANSLATE_NOOP("Menu", "Edit &in"), {command("canvas-view.edit-in")}), separator(),
                 command("canvas-view.clear"), danger("canvas-view.delete"), separator(), command("canvas-view.close")}),
        // Edit: history, the clipboard, then transforming (Free transform with Flip and Rotate, as Photoshop's Edit has them).
        submenu(QT_TRANSLATE_NOOP("Menu", "&Edit"),
                {command("canvas-view.undo"), command("canvas-view.redo"), separator(),
                 command("canvas-view.cut"), command("canvas-view.copy"), command("canvas-view.copy-merged"), command("canvas-view.copy-mask"),
                 command("canvas-view.paste-layer"), command("canvas-view.paste-canvas"), separator(),
                 command("canvas-view.free-transform"),
                 submenu(QT_TRANSLATE_NOOP("Menu", "&Transform"),
                         {command("canvas-view.flip-horizontal"), command("canvas-view.flip-vertical"), separator(),
                          command("canvas-view.turn-clockwise"), command("canvas-view.turn-counterclockwise")})}),
        // Select, in Photoshop's order: all, none, inverse; what picks for you; modify and transform; Quick Mask last.
        submenu(QT_TRANSLATE_NOOP("Menu", "&Select"),
                {command("canvas-view.select-all"), command("canvas-view.deselect"), command("canvas-view.invert-selection"), separator(),
                 command("canvas-view.select-subject"), command("canvas-view.select-words"), command("canvas-view.tool-object"), separator(),
                 submenu(QT_TRANSLATE_NOOP("Menu", "&Modify"),
                         {command("canvas-view.selection-border"), command("canvas-view.selection-smooth"),
                          command("canvas-view.selection-expand"), command("canvas-view.selection-contract"),
                          command("canvas-view.selection-feather")}),
                 command("canvas-view.selection-transform"), separator(),
                 command("canvas-view.quick-mask"), command("canvas-view.use-selection")}),
        // Layer: make, copy and remove layers first (Photoshop's and Krita's), then the masks in a submenu, groups, merging.
        submenu(QT_TRANSLATE_NOOP("Menu", "&Layer"),
                {command("canvas-view.new-layer"), command("canvas-view.duplicate-layer"), command("canvas-view.delete-layer"), separator(),
                 command("canvas-view.layer-properties"), separator(),
                 submenu(QT_TRANSLATE_NOOP("Menu", "Layer &mask"),
                         {command("canvas-view.add-mask"), command("canvas-view.mask-reveal"), command("canvas-view.mask-hide"),
                          command("canvas-view.mask-invert"), separator(),
                          command("canvas-view.mask-overlay"), command("canvas-view.mask-alone")}),
                 separator(),
                 command("canvas-view.group"), command("canvas-view.ungroup"), separator(),
                 command("canvas-view.merge-down"), command("canvas-view.flatten")}),
        // View, by kind of row: zoom (before Fit, as Photoshop's and Microsoft's), guides and snapping, modes, panels, then the tools and
        // the brush steps (a submenu holds three to six rows: the brush steps are not tools).
        submenu(QT_TRANSLATE_NOOP("Menu", "&View"),
                {command("canvas-view.zoom-in"), command("canvas-view.zoom-out"), command("canvas-view.fit"), command("canvas-view.actual-size"), separator(),
                 // Rulers, grid and guides (#253).
                 command("canvas-view.rulers"), command("canvas-view.grid"), command("canvas-view.guides"), command("canvas-view.clear-guides"),
                 command("canvas-view.snap"), command("canvas-view.snap-to"), separator(),
                 command("canvas-view.compare"), command("canvas-view.details"), separator(),
                 command("canvas-view.history"), command("canvas-view.layers"), separator(),
                 submenu(QT_TRANSLATE_NOOP("Menu", "&Tools"),
                         {command("canvas-view.tool-hand"), command("canvas-view.tool-zoom"), command("canvas-view.tool-move"), command("canvas-view.tool-region"),
                          command("canvas-view.tool-lasso"), command("canvas-view.tool-object"), command("canvas-view.tool-selection-brush"),
                          command("canvas-view.tool-brush"), command("canvas-view.tool-eraser")}),
                 submenu(QT_TRANSLATE_NOOP("Menu", "&Brush"),
                         {command("canvas-view.brush-swap"), command("canvas-view.brush-smaller"), command("canvas-view.brush-larger"),
                          command("canvas-view.brush-softer"), command("canvas-view.brush-harder")})}),
    };
}

// Right-click on a workflow tab (#59): the tab is made current first, so each command acts on it.
QVariantList tab() {
    return {command("file.rename"), command("file.duplicate"), command("file.tab-color"), separator(),
            command("file.save"), command("file.save-as"), command("file.export-share"), separator(),
            command("file.close"), command("file.close-others"), command("tab.close-all")};
}

// Right-click on empty canvas: what adds to it, then the view.
QVariantList canvas() {
    return {command("node.search"), command("note.add"), command("control-panel.add"), command("edit.paste"), command("edit.paste-connected"), separator(),
            command("edit.select-all"), command("view.fit"), command("view.toggle-links"), ifOn("port.back"),
            barsMenu(), separator(),
            command("frame.make"), command("group.make"), ifOn("group.leave"), ifOn("group.interface"),
            ifOn("group.save-to-library")};
}

// Right-click on a node: it is selected first, so each command acts on the selection.
QVariantList node() {
    return {ifOn("port.go-source"), ifOn("port.go-target"), ifOn("node.item-up"), ifOn("node.item-down"), ifOn("node.item-disconnect"), separator(), ifOn("group.expose"), ifOn("group.unexpose"), command("edit.rename"), ifOn("node.edit-text"), ifOn("node.view-skill"), ifOn("node.open-skill-folder"), ifOn("node.keep-skill-version"), separator(), command("node.bypass"),
            command("node.mute"), command("node.freeze"), command("node.collapse"), command("node.pin"), separator(),
            ifOn("node.picture-show"), ifOn("node.picture-hide"), ifOn("node.picture-default"), separator(),
            colors(), separator(),
            ifOn("node.tidy"), align(true), distribute(true), separator(),
            ifOn("node.open-image"), ifOn("node.copy-image"), ifOn("node.save-image"), ifOn("compare.copy-a"), ifOn("compare.copy-b"),
            ifOn("compare.copy-view"), separator(),
            command("edit.cut"), command("edit.copy"),
            command("edit.clone"), separator(), command("frame.make"), ifOn("frame.switch"), command("group.make"),
            ifOn("group.ungroup"), ifOn("group.enter"), ifOn("group.interface"), ifOn("group.make-unique"),
            ifOn("group.save-to-library"), ifOn("group.update"), ifOn("node.move-version"), separator(),
            ifOn("node.run-on"), command("run.to-here"), command("run.from-here"), separator(),
            command("edit.delete")};
}

// The corner list of This app in the left bar: make the app a plain graph has, or edit the one an app has, share it, open it alone.
QVariantList appCorner(bool hasApp) {
    return {command(hasApp ? "app.edit" : "app.make"), command("file.export-share"), command("app.open-own-window")};
}

// Right-click on a control panel (spec 4.5.2), or its header's menu button. The view makes the section rows a submenu per section
// when the menu was not opened on one (ContextMenu.qml).
QVariantList controlPanel() {
    // The same swatches twice: the panel's own, and `perSection`, which the view fills with the section each row is for.
    QVariantMap sections = colors();
    sections.insert("title", QStringLiteral(QT_TRANSLATE_NOOP("Menu", "Section colors")));
    sections.insert("perSection", true);
    return {command("control-panel.rename"), command("control-panel.add-section"), ifOn("control-panel.rename-section"), separator(),
            colors(), sections, separator(), ifOn("control-panel.delete-section"), danger("control-panel.delete")};
}

// The one row an "Add to panel" submenu is made of, once per panel and section (ContextMenu.qml).
QVariantList controlPanelInput() { return {command("control-panel.add-input")}; }

// Right-click on a note (spec 4.5): it is selected first, so each command acts on it.
QVariantList note() {
    return {command("node.edit-text"), separator(), command("edit.delete")};
}

// Right-click on a wire or a tag: these rows go above the canvas's or the Frame's menu (the "canvas+link" and "frame+link" trees), which is
// otherwise the one it was. Tag acts on that link, and the jump rows on the end the click was at.
QVariantList link() {
    return {command("link.tag"), ifOn("port.go-source"), ifOn("port.go-target"), command("view.toggle-tagged"), separator()};
}

// Right-click on a Frame (spec 5.1); its colors apply to that Frame.
QVariantList frame() {
    return {command("frame.switch"), command("frame.rename"), colors(), command("frame.delete"), separator(), command("node.search"),
            command("edit.paste")};
}

} // namespace

QStringList names() {
    return {QStringLiteral("bar"), QStringLiteral("graph"), QStringLiteral("canvas"), QStringLiteral("node"), QStringLiteral("frame"), QStringLiteral("note"),
            QStringLiteral("canvas+link"), QStringLiteral("frame+link"),
            QStringLiteral("tab"), QStringLiteral("colors"), QStringLiteral("run"), QStringLiteral("canvas-view"),
            QStringLiteral("app-corner"), QStringLiteral("app-corner-edit"),
            QStringLiteral("control-panel"), QStringLiteral("control-panel-input")};
}

QVariantList tree(const QString &name) {
    if (name == QLatin1String("bar"))
        return bar();
    if (name == QLatin1String("graph"))
        return graph();
    if (name == QLatin1String("canvas"))
        return canvas();
    if (name == QLatin1String("node"))
        return node();
    if (name == QLatin1String("frame"))
        return frame();
    if (name == QLatin1String("note"))
        return note();
    if (name == QLatin1String("control-panel"))
        return controlPanel();
    if (name == QLatin1String("control-panel-input"))
        return controlPanelInput();
    if (name == QLatin1String("canvas+link"))
        return link() + canvas();
    if (name == QLatin1String("frame+link"))
        return link() + frame();
    if (name == QLatin1String("tab"))
        return tab();
    if (name == QLatin1String("canvas-view")) // the Canvas view's own menu bar (#232)
        return canvasView();
    if (name == QLatin1String("run")) // the run toolbar's split button (#60)
        return runItems();
    if (name == QLatin1String("app-corner") || name == QLatin1String("app-corner-edit")) // This app's corner list in the left bar
        return appCorner(name == QLatin1String("app-corner-edit"));
    if (name == QLatin1String("colors")) // the selection toolbar's color button (#74)
        return colors().value("items").toList();
    return {};
}

ViewMenus viewMenus(const QString &viewType) {
    if (viewType == QLatin1String("graph"))
        return {QStringLiteral("graph"), QStringLiteral("graph"), false};
    if (viewType == QLatin1String("canvas"))
        return {QStringLiteral("canvas-view"), QStringLiteral("canvasHeader"), true};
    return {};
}

qreal tabWidth(int count, qreal room, qreal preferred, qreal minimum) {
    if (count <= 0)
        return 0;
    return std::max(minimum, std::min(preferred, room / count));
}

qreal tabScroll(int current, int count, qreal width, qreal room, qreal offset) {
    const qreal content = count * width;
    const qreal most = std::max<qreal>(0, content - room);
    if (current >= 0 && current < count) {
        const qreal start = current * width;
        if (start < offset)
            offset = start;
        else if (start + width > offset + room)
            offset = start + width - room;
    }
    return std::clamp(offset, qreal(0), most);
}

QStringList colorRoles() {
    return {QStringLiteral("none"),   QStringLiteral("accent"), QStringLiteral("muted"),
            QStringLiteral("red"),    QStringLiteral("orange"), QStringLiteral("yellow"),
            QStringLiteral("green"),  QStringLiteral("cyan"),   QStringLiteral("blue"),
            QStringLiteral("magenta")};
}

} // namespace fugue::menus
