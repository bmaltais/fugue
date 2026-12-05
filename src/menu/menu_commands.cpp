#include "menu/menu_commands.h"

#include <algorithm>
#include <QClipboard>
#include <QCoreApplication>
#include <QDebug>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QMimeData>

#include "canvas/canvas_commands.h"
#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "menu/menus.h"
#include "panels/chrome_commands.h"
#include "workspace/workspace.h"
#include "workflow/image_inputs.h"

namespace fugue {

namespace {

const char *const docsUrl = "https://github.com/bmaltais/fugue#readme";
const char *const issuesUrl = "https://github.com/bmaltais/fugue/issues/new";

struct Row {
    const char *id;
    const char *description;
    const char *label;
    QStringList keys;
    const char *context;
    const char *versus;
};

QList<Row> menuRows() {
    return {
        // Also registered by registerFileCommands (workflows.h) when this has not run.
        {"file.open-clipboard", QT_TRANSLATE_NOOP("Command", "Open the workflow on the clipboard"),
         QT_TRANSLATE_NOOP("Command", "Open from clipboard"), {}, "app", "added"},
        // Also registered by registerFileCommands (workflows.h) when this has not run (#83).
        // "Templates…": the window it opens is one to choose from (an ellipsis), and the left bar calls it Templates.
        {"file.templates", QT_TRANSLATE_NOOP("Command", "Browse templates"), QT_TRANSLATE_NOOP("Command", "Templates…"), {}, "app", "same"},
        // The apps shelf (#388): the installed apps as cards; the window opens it (Main.qml).
        {"app.show-all", QT_TRANSLATE_NOOP("Command", "All apps: the shelf of apps, to open another"), QT_TRANSLATE_NOOP("Command", "All apps…"), {"Ctrl+Shift+A"}, "app", "added"},
        // Make app and Edit app (#393): the builder, opened by the window (AppBuilderDialog.qml); both run one handler.
        {"app.make", QT_TRANSLATE_NOOP("Command", "Turn this workflow into an app: pick its inputs and outputs"),
         QT_TRANSLATE_NOOP("Command", "Make app…"), {"Ctrl+Alt+M"}, "app", "added"},
        {"app.edit", QT_TRANSLATE_NOOP("Command", "Change the inputs, outputs and look of this workflow's app"),
         QT_TRANSLATE_NOOP("Command", "Edit app…"), {}, "app", "added"},
        // The projects dialog (spec 1.4.2): the window opens it; ProjectModel sets the handler.
        {"file.projects", QT_TRANSLATE_NOOP("Command", "Projects: switch, make or add one"), QT_TRANSLATE_NOOP("Command", "Projects…"), {}, "app", "added"},
        // The PhotoCraft panel (#847): Fugue's fill from inside PhotoCraft, a window of its own; the window opens it (Main.qml).
        {"app.photocraft", QT_TRANSLATE_NOOP("Command", "PhotoCraft panel: fill a selection in PhotoCraft with Fugue"), QT_TRANSLATE_NOOP("Command", "PhotoCraft panel…"), {}, "app", "added"},
        // The canvas revisions and candidates (#210); the window opens the dialog (Main.qml).
        // The New canvas dialog (#232): a blank canvas of a size, the clipboard's picture or a file; the window opens it (CommandUi.qml).
        {"canvas.new", QT_TRANSLATE_NOOP("Command", "New canvas: a size and a background, the clipboard's picture or a file"),
         QT_TRANSLATE_NOOP("Command", "New canvas…"), {"Ctrl+Alt+N"}, "app", "added"},
        // The clipboard's picture as a canvas at once, no dialog (#232); on only while the clipboard holds a picture.
        {"canvas.paste-new", QT_TRANSLATE_NOOP("Command", "Paste the clipboard's picture as a new canvas"),
         QT_TRANSLATE_NOOP("Command", "Paste as new canvas"), {}, "app", "added"},
        // The Canvas view (#221): the picture of a canvas, its revisions and candidates; the window opens the dialog (CommandUi.qml).
        {"file.canvas-view", QT_TRANSLATE_NOOP("Command", "Canvas view: the picture, revisions, candidates, region"), QT_TRANSLATE_NOOP("Command", "Canvas…"), {}, "app", "added"},
        {"file.export-share", QT_TRANSLATE_NOOP("Command", "Export for sharing: a .fuguepack (a .fugueapp for an app) with its images, local paths removed"),
         QT_TRANSLATE_NOOP("Command", "Export for sharing…"), {}, "app", "same"},
        {"file.export-compiled", QT_TRANSLATE_NOOP("Command", "Export the compiled graph, for the CLI"),
         QT_TRANSLATE_NOOP("Command", "Export compiled graph…"), {}, "app", "same"},
        // The tab menu's (#59); also registered by registerFileCommands (workflows.h) when this has not run.
        {"file.rename", QT_TRANSLATE_NOOP("Command", "Rename the workflow"), QT_TRANSLATE_NOOP("Command", "Rename…"), {}, "app", "added"},
        {"file.duplicate", QT_TRANSLATE_NOOP("Command", "Duplicate the workflow into a new tab"),
         QT_TRANSLATE_NOOP("Command", "Duplicate"), {}, "app", "added"},
        {"file.close-others", QT_TRANSLATE_NOOP("Command", "Close the other workflows"),
         QT_TRANSLATE_NOOP("Command", "Close other workflows"), {}, "app", "added"},
        {"tab.close-all", QT_TRANSLATE_NOOP("Command", "Close every workflow (asks once if some have unsaved changes)"),
         QT_TRANSLATE_NOOP("Command", "Close all workflows"), {}, "app", "added"},
        {"file.tab-color", QT_TRANSLATE_NOOP("Command", "Pick the tab's color"), QT_TRANSLATE_NOOP("Command", "Tab color…"), {}, "app", "added"},
        {"edit.clear", QT_TRANSLATE_NOOP("Command", "Clear the workflow (remove every node)"),
         QT_TRANSLATE_NOOP("Command", "Clear workflow"), {}, "canvas", "same"},
        {"node.color.none", QT_TRANSLATE_NOOP("Command", "Color: none"), QT_TRANSLATE_NOOP("Command", "No color"), {}, "canvas", "same"},
        {"node.color.accent", QT_TRANSLATE_NOOP("Command", "Color: accent"), QT_TRANSLATE_NOOP("Command", "Accent"), {}, "canvas", "same"},
        {"node.color.muted", QT_TRANSLATE_NOOP("Command", "Color: muted"), QT_TRANSLATE_NOOP("Command", "Muted"), {}, "canvas", "same"},
        {"node.color.red", QT_TRANSLATE_NOOP("Command", "Color: red"), QT_TRANSLATE_NOOP("Command", "Red"), {}, "canvas", "same"},
        {"node.color.orange", QT_TRANSLATE_NOOP("Command", "Color: orange"), QT_TRANSLATE_NOOP("Command", "Orange"), {}, "canvas", "same"},
        {"node.color.yellow", QT_TRANSLATE_NOOP("Command", "Color: yellow"), QT_TRANSLATE_NOOP("Command", "Yellow"), {}, "canvas", "same"},
        {"node.color.green", QT_TRANSLATE_NOOP("Command", "Color: green"), QT_TRANSLATE_NOOP("Command", "Green"), {}, "canvas", "same"},
        {"node.color.cyan", QT_TRANSLATE_NOOP("Command", "Color: cyan"), QT_TRANSLATE_NOOP("Command", "Cyan"), {}, "canvas", "same"},
        {"node.color.blue", QT_TRANSLATE_NOOP("Command", "Color: blue"), QT_TRANSLATE_NOOP("Command", "Blue"), {}, "canvas", "same"},
        {"node.color.magenta", QT_TRANSLATE_NOOP("Command", "Color: magenta"), QT_TRANSLATE_NOOP("Command", "Magenta"), {}, "canvas", "same"},
        {"node.color.custom", QT_TRANSLATE_NOOP("Command", "Color: pick any color"), QT_TRANSLATE_NOOP("Command", "Custom…"), {}, "canvas", "added"},
        // Align and distribute (#58): no default keys; the handlers are in canvas_commands.cpp.
        {"node.align-left", QT_TRANSLATE_NOOP("Command", "Align the selected nodes to the left edge"), QT_TRANSLATE_NOOP("Command", "Left"), {}, "canvas", "same"},
        {"node.align-right", QT_TRANSLATE_NOOP("Command", "Align the selected nodes to the right edge"), QT_TRANSLATE_NOOP("Command", "Right"), {}, "canvas", "same"},
        {"node.align-top", QT_TRANSLATE_NOOP("Command", "Align the selected nodes to the top edge"), QT_TRANSLATE_NOOP("Command", "Top"), {}, "canvas", "same"},
        {"node.align-bottom", QT_TRANSLATE_NOOP("Command", "Align the selected nodes to the bottom edge"), QT_TRANSLATE_NOOP("Command", "Bottom"), {}, "canvas", "same"},
        {"node.distribute-horizontal", QT_TRANSLATE_NOOP("Command", "Space the selected nodes evenly, left to right"), QT_TRANSLATE_NOOP("Command", "Horizontally"), {}, "canvas", "same"},
        {"node.distribute-vertical", QT_TRANSLATE_NOOP("Command", "Space the selected nodes evenly, top to bottom"), QT_TRANSLATE_NOOP("Command", "Vertically"), {}, "canvas", "same"},
        // Freeze (10.4, #845): no default key; the handler is CanvasRuns::toggleFreeze (it knows the results the nodes show).
        {"node.freeze", QT_TRANSLATE_NOOP("Command", "Freeze the result the selected nodes show: kept, never evicted, served whatever changes upstream"),
         QT_TRANSLATE_NOOP("Command", "Freeze"), {}, "canvas", "added"},
        // Tidy and the gap (#839): no default keys; the handlers are in canvas_commands.cpp.
        {"node.tidy", QT_TRANSLATE_NOOP("Command", "Lay the selected nodes out left to right by their links"), QT_TRANSLATE_NOOP("Command", "Tidy"), {}, "canvas", "added"},
        {"node.arrange-gap", QT_TRANSLATE_NOOP("Command", "Set the gap Tidy and Distribute leave between nodes"), QT_TRANSLATE_NOOP("Command", "Gap…"), {}, "canvas", "added"},
        // Node pictures (#263): a node's own override of the picture mode; handlers are bound below.
        {"node.picture-show", QT_TRANSLATE_NOOP("Command", "Show the node's picture whatever the picture mode says"),
         QT_TRANSLATE_NOOP("Command", "Show picture"), {}, "canvas", "added"},
        {"node.picture-hide", QT_TRANSLATE_NOOP("Command", "Hide the node's picture whatever the picture mode says"),
         QT_TRANSLATE_NOOP("Command", "Hide picture"), {}, "canvas", "added"},
        {"node.picture-default", QT_TRANSLATE_NOOP("Command", "Let the picture mode decide whether the node shows its picture"),
         QT_TRANSLATE_NOOP("Command", "Default picture"), {}, "canvas", "added"},
        // The picture mode (#263), a preference: the settings model binds these (settings_model.cpp).
        {"view.picture-smart", QT_TRANSLATE_NOOP("Command", "Node pictures: Smart (nodes that make, load or end a chain show one)"),
         QT_TRANSLATE_NOOP("Command", "Smart"), {}, "canvas", "added"},
        {"view.picture-sinks", QT_TRANSLATE_NOOP("Command", "Node pictures: only the nodes that load a file or end a chain"),
         QT_TRANSLATE_NOOP("Command", "Sinks and inputs only"), {}, "canvas", "added"},
        {"view.picture-all", QT_TRANSLATE_NOOP("Command", "Node pictures: every node that has one"),
         QT_TRANSLATE_NOOP("Command", "All"), {}, "canvas", "added"},
        // Handlers come from ImageActions (image_actions.h).
        {"node.open-image", QT_TRANSLATE_NOOP("Command", "Open the node's image in the default viewer"),
         QT_TRANSLATE_NOOP("Command", "Open image"), {}, "canvas", "same"},
        {"node.copy-image", QT_TRANSLATE_NOOP("Command", "Copy the node's image to the clipboard"),
         QT_TRANSLATE_NOOP("Command", "Copy image"), {}, "canvas", "same"},
        {"node.save-image", QT_TRANSLATE_NOOP("Command", "Save the node's image to a file"),
         QT_TRANSLATE_NOOP("Command", "Save image…"), {}, "canvas", "same"},
        // Compare Images (#62): act on the selected Compare Images node, and on the one open in
        // the large view. Handlers are in canvas_commands.cpp (view) and image_actions.cpp (copy).
        {"compare.flip", QT_TRANSLATE_NOOP("Command", "Compare: flip between A and B"), QT_TRANSLATE_NOOP("Command", "Flip A and B"),
         {"\\"}, "compare", "added"},
        {"compare.next-mode", QT_TRANSLATE_NOOP("Command", "Compare: next view (slider, side by side, flip, difference)"),
         QT_TRANSLATE_NOOP("Command", "Next compare view"), {"M"}, "compare", "added"},
        {"compare.fit", QT_TRANSLATE_NOOP("Command", "Compare: fit the images in the view"), QT_TRANSLATE_NOOP("Command", "Fit"),
         {"0"}, "compare", "added"},
        {"compare.actual", QT_TRANSLATE_NOOP("Command", "Compare: one image pixel to one screen pixel"), QT_TRANSLATE_NOOP("Command", "100%"),
         {"1"}, "compare", "added"},
        {"compare.copy-a", QT_TRANSLATE_NOOP("Command", "Copy image A to the clipboard"), QT_TRANSLATE_NOOP("Command", "Copy A"), {}, "canvas", "added"},
        {"compare.copy-b", QT_TRANSLATE_NOOP("Command", "Copy image B to the clipboard"), QT_TRANSLATE_NOOP("Command", "Copy B"), {}, "canvas", "added"},
        {"compare.copy-view", QT_TRANSLATE_NOOP("Command", "Copy the compare view as it is drawn"), QT_TRANSLATE_NOOP("Command", "Copy view"), {}, "canvas", "added"},
        // Opens Settings > Cache with the question for the image previews (settings_model.cpp, #141).
        {"cache.clear-previews", QT_TRANSLATE_NOOP("Command", "Clear the image preview cache"),
         QT_TRANSLATE_NOOP("Command", "Clear image preview cache…"), {}, "app", "added"},
        {"help.docs", QT_TRANSLATE_NOOP("Command", "Open the documentation"), QT_TRANSLATE_NOOP("Command", "Documentation"), {}, "app", "same"},
        {"help.report-issue", QT_TRANSLATE_NOOP("Command", "Report an issue"), nullptr, {}, "app", "same"},
        {"help.about", QT_TRANSLATE_NOOP("Command", "About Fugue"), nullptr, {}, "app", "same"},
        {"group.make-unique", QT_TRANSLATE_NOOP("Command", "Make the selected group unique (its own copy of the definition)"),
         QT_TRANSLATE_NOOP("Command", "Make unique"), {}, "group-selected", "same"},
        {"group.interface", QT_TRANSLATE_NOOP("Command", "Edit the inputs and outputs of the group shown or selected"),
         QT_TRANSLATE_NOOP("Command", "Group inputs and outputs…"), {}, "canvas", "added"},
        {"group.save-to-library", QT_TRANSLATE_NOOP("Command", "Save the selected group, or the group shown, to the library"),
         QT_TRANSLATE_NOOP("Command", "Save to library"), {}, "canvas", "added"},
        {"group.update", QT_TRANSLATE_NOOP("Command", "Update the selected group from the library"),
         QT_TRANSLATE_NOOP("Command", "Update group…"), {}, "group-selected", "added"},
        {"node.move-version", QT_TRANSLATE_NOOP("Command", "Move the selected node to the newer major version of its type"),
         QT_TRANSLATE_NOOP("Command", "Move to newer version…"), {}, "canvas", "added"},
        {"node.run-on", QT_TRANSLATE_NOOP("Command", "Choose where the selected nodes run: this computer, a host, a RunPod pod, a model server or a service"),
         QT_TRANSLATE_NOOP("Command", "Run on…"), {}, "canvas", "added"},
        // Jumping along a link (#838): the port's menu, and J on the port under the pointer (or the focused list row), Shift+J back.
        // J and Shift+J: no other command of the Graph or the 3D view's orbit keys uses them, and a letter is how the Graph's other
        // one-key commands (P, L, N, W) are given. Alt+Left (the browsers' Back) is left to the 3D view's arrow keys.
        {"port.go-source", QT_TRANSLATE_NOOP("Command", "Select the node this input comes from and bring it into view"),
         QT_TRANSLATE_NOOP("Command", "Go to source"), {}, "canvas", "added"},
        {"port.go-target", QT_TRANSLATE_NOOP("Command", "Select a node this output goes to and bring it into view"),
         QT_TRANSLATE_NOOP("Command", "Go to target"), {}, "canvas", "added"},
        {"port.jump", QT_TRANSLATE_NOOP("Command", "Jump along the link of the port under the pointer: to its source, or to the first target, then the next on each press"),
         QT_TRANSLATE_NOOP("Command", "Jump along the link"), {"J"}, "canvas", "added"},
        {"port.back", QT_TRANSLATE_NOOP("Command", "Back to the node the last jump came from"),
         QT_TRANSLATE_NOOP("Command", "Jump back"), {"Shift+J"}, "canvas", "added"},
        // Tagged links (docs/spec.md 4.5, ui-ergonomics.md 2026-12-03). The jump keys above are how a tag is followed: J on its stub goes to
        // the other end (a source's stub: to its targets, one more on each press). T tags: "T" is free in the Graph, Photoshop's Type
        // and Blender's Tool bar are other editors' keys. Shift+L is the L family's: L hides every link, Shift+L draws the tagged ones
        // as wires (Shift only reveals what L hides, and L is how the Graph's links are named).
        {"link.tag", QT_TRANSLATE_NOOP("Command", "Draw the selected links as tags, a short stub with the source's title, or back as wires; with nodes selected, the links that leave them"),
         QT_TRANSLATE_NOOP("Command", "Tag"), {"T"}, "canvas", "added"},
        {"view.toggle-tagged", QT_TRANSLATE_NOOP("Command", "Draw every tagged link as a wire, or back as tags"),
         QT_TRANSLATE_NOOP("Command", "Show tagged links"), {"Shift+L"}, "canvas", "added"},
        {"group.expose", QT_TRANSLATE_NOOP("Command", "Expose the port on the group's face"),
         QT_TRANSLATE_NOOP("Command", "Expose on the group"), {}, "group", "same"},
        {"group.unexpose", QT_TRANSLATE_NOOP("Command", "Stop exposing the port on the group's face"),
         QT_TRANSLATE_NOOP("Command", "Stop exposing"), {}, "group", "same"},
        // Control panels (spec 4.5.2). F6 and Shift+F6 are the desktop's keys for the next and the previous pane; neither was bound.
        {"control-panel.add", QT_TRANSLATE_NOOP("Command", "Add a control panel: a box on the canvas that gathers inputs of other nodes"),
         QT_TRANSLATE_NOOP("Command", "Add control panel"), {}, "canvas", "added"},
        {"control-panel.next", QT_TRANSLATE_NOOP("Command", "Move the keys to the next control panel and bring it into view"),
         QT_TRANSLATE_NOOP("Command", "Next control panel"), {"F6"}, "canvas", "added"},
        {"control-panel.previous", QT_TRANSLATE_NOOP("Command", "Move the keys to the previous control panel and bring it into view"),
         QT_TRANSLATE_NOOP("Command", "Previous control panel"), {"Shift+F6"}, "canvas", "added"},
        {"control-panel.add-input", QT_TRANSLATE_NOOP("Command", "Show a node's input or result in a control panel"),
         QT_TRANSLATE_NOOP("Command", "Add to panel"), {}, "canvas", "added"},
        {"control-panel.rename", QT_TRANSLATE_NOOP("Command", "Rename the control panel"),
         QT_TRANSLATE_NOOP("Command", "Rename panel…"), {}, "canvas", "added"},
        {"control-panel.add-section", QT_TRANSLATE_NOOP("Command", "Add a section, a column, to the control panel"),
         QT_TRANSLATE_NOOP("Command", "Add section"), {}, "canvas", "added"},
        {"control-panel.rename-section", QT_TRANSLATE_NOOP("Command", "Rename a section of the control panel"),
         QT_TRANSLATE_NOOP("Command", "Rename section…"), {}, "canvas", "added"},
        {"control-panel.delete-section", QT_TRANSLATE_NOOP("Command", "Delete a section of the control panel and what it shows"),
         QT_TRANSLATE_NOOP("Command", "Delete section"), {}, "canvas", "added"},
        {"control-panel.delete", QT_TRANSLATE_NOOP("Command", "Delete the control panel (its nodes stay)"),
         QT_TRANSLATE_NOOP("Command", "Delete panel"), {}, "canvas", "added"},
        {"frame.switch", QT_TRANSLATE_NOOP("Command", "Switch the Frame off or on: bypass its nodes, or give them back"),
         QT_TRANSLATE_NOOP("Command", "Switch Frame off"), {"Ctrl+Shift+B"}, "canvas", "added"},
        {"frame.rename", QT_TRANSLATE_NOOP("Command", "Rename the Frame"), QT_TRANSLATE_NOOP("Command", "Rename Frame…"), {}, "canvas", "same"},
        {"frame.delete", QT_TRANSLATE_NOOP("Command", "Delete the Frame (its nodes stay)"),
         QT_TRANSLATE_NOOP("Command", "Delete Frame"), {}, "canvas", "same"},
        // The left bar's views (docs/ui-ergonomics.md, 2026-12-01); apps/app_window.cpp (bindLeftBar) does the switching. The key does what
        // the other of This app and This graph would.
        {"view.toggle-app", QT_TRANSLATE_NOOP("Command", "Switch this workflow between its App view and the graph"),
         QT_TRANSLATE_NOOP("Command", "App view"), {"Ctrl+Alt+A"}, "app", "added"},
        {"view.show-app", QT_TRANSLATE_NOOP("Command", "Show this workflow as an app (on a plain graph: No app yet, with a button to make one)"),
         QT_TRANSLATE_NOOP("Command", "This app"), {}, "app", "added"},
        {"view.show-graph", QT_TRANSLATE_NOOP("Command", "Show this workflow as a graph"),
         QT_TRANSLATE_NOOP("Command", "This graph"), {}, "app", "added"},
        {"view.back", QT_TRANSLATE_NOOP("Command", "Back to the workflow, from No app yet"),
         QT_TRANSLATE_NOOP("Command", "Back to the workflow"), {"Escape"}, "cover", "added"},
        {"app.results", QT_TRANSLATE_NOOP("Command", "Results and pictures of the shown app"),
         QT_TRANSLATE_NOOP("Command", "Results"), {"Ctrl+Alt+R"}, "app", "added"},
        {"app.open-own-window", QT_TRANSLATE_NOOP("Command", "Open this app's saved file in its own window"),
         QT_TRANSLATE_NOOP("Command", "Open in its own window"), {}, "app", "added"},
        {"app.menu-bar", QT_TRANSLATE_NOOP("Command", "Open the menu bar"), nullptr, {"F10"}, "app", "added"},
        {"app.context-menu", QT_TRANSLATE_NOOP("Command", "Open the context menu"), nullptr, {"Shift+F10", "Menu"}, "canvas", "added"},
    };
}

// Shorter names for the menus than the keymap table's descriptions.
QList<QPair<const char *, const char *>> menuLabels() {
    return {
        {"file.close", QT_TRANSLATE_NOOP("Command", "Close workflow")},
        {"file.open", QT_TRANSLATE_NOOP("Command", "Open…")},
        {"file.save-as", QT_TRANSLATE_NOOP("Command", "Save as…")},
        {"app.quit", QT_TRANSLATE_NOOP("Command", "Quit")},
        {"app.shortcuts", QT_TRANSLATE_NOOP("Command", "Keyboard shortcuts")},
        {"app.settings", QT_TRANSLATE_NOOP("Command", "Settings…")},
        {"node.search", QT_TRANSLATE_NOOP("Command", "Add node…")},
        {"node.pin", QT_TRANSLATE_NOOP("Command", "Pin")},
        {"frame.make", QT_TRANSLATE_NOOP("Command", "Frame selection")},
        {"group.enter", QT_TRANSLATE_NOOP("Command", "Enter group")},
        {"group.leave", QT_TRANSLATE_NOOP("Command", "Leave group")},
        {"view.toggle-links", QT_TRANSLATE_NOOP("Command", "Show links")},
        {"panel.queue", QT_TRANSLATE_NOOP("Command", "Run queue")},
        {"run.start-first", QT_TRANSLATE_NOOP("Command", "Run first in the queue")},
        {"run.to-here", QT_TRANSLATE_NOOP("Command", "Run to here")},
        {"run.from-here", QT_TRANSLATE_NOOP("Command", "Run from here")},
        {"run.cancel", QT_TRANSLATE_NOOP("Command", "Cancel run")},
    };
}

} // namespace

void registerMenuCommands(CommandRegistry &registry) {
    addChromeCommands(registry); // the Bars and panels menu's rows
    addAreaCommands(registry);   // the Areas menu's rows (#217)
    for (const Row &row : menuRows()) {
        if (registry.contains(QString::fromLatin1(row.id)))
            continue;
        CommandSpec spec;
        spec.id = QString::fromLatin1(row.id);
        spec.description = QString::fromUtf8(row.description);
        if (row.label)
            spec.label = QString::fromUtf8(row.label);
        spec.keys = row.keys;
        spec.context = QString::fromLatin1(row.context);
        spec.versus = QString::fromLatin1(row.versus);
        if (const QString problem = registry.add(spec); !problem.isEmpty())
            qCritical().noquote() << "menu command:" << problem;
    }
    for (const auto &[id, label] : menuLabels())
        registry.setLabel(QString::fromLatin1(id), QString::fromUtf8(label));
    for (const char *id : {"app.menu-bar", "app.context-menu", "help.about", "app.show-all", "app.photocraft", "file.canvas-view", "canvas.new", "canvas.paste-new"})
        registry.setHandler(QString::fromLatin1(id), [&registry, id] { emit registry.windowRequested(QString::fromLatin1(id)); });
    // Only a picture itself makes a canvas (a copied file's path is not one): the same test the dialog's Clipboard choice uses.
    registry.setEnabledWhen("canvas.paste-new", [] {
        const QMimeData *data = QGuiApplication::clipboard()->mimeData();
        return data && data->hasImage();
    });
}

void bindMenuCommands(CommandRegistry &registry, CanvasModel &canvas, std::function<void(const QUrl &)> openUrl) {
    CanvasModel *model = &canvas;
    if (!openUrl)
        openUrl = [](const QUrl &url) { QDesktopServices::openUrl(url); };
    model->setOpenUrl(openUrl); // a web link in a note opens the same way, and only from a click or a key
    registry.setHandler("help.docs", [openUrl] { openUrl(QUrl(QString::fromLatin1(docsUrl))); });
    registry.setHandler("help.report-issue", [openUrl] { openUrl(QUrl(QString::fromLatin1(issuesUrl))); });

    registry.setHandler("edit.clear", [model] {
        model->beginEdit();
        model->selectAll();
        model->deleteSelection();
        model->endEdit(QCoreApplication::translate("Menu", "Clear workflow"));
    });
    for (const QString &role : menus::colorRoles())
        registry.setHandler(QStringLiteral("node.color.") + role, [model, &registry, role] {
            applyLayoutColor(*model, role, registry.target());
        });

    registry.setHandler("node.color.custom", [model, &registry] {
        emit model->colorPickRequested(registry.target());
    });

    const auto selected = [model] { return !model->selectedIds().isEmpty(); };
    const auto hasNodes = [model] { return model->nodes()->rowCount() > 0; };
    // A picture override acts on the selected nodes that can have a picture, and is offered only where it changes one.
    for (const auto &[id, value] : {std::pair{"node.picture-show", PictureOverride::Show}, {"node.picture-hide", PictureOverride::Hide},
                                    {"node.picture-default", PictureOverride::Default}})
        registry.setEnabledWhen(QString::fromLatin1(id), [model, value = value] { return model->pictureCommandApplies(value); });
    registry.setEnabledWhen("graph.item-previous", [model] { return model->canStepItem(-1); });
    registry.setEnabledWhen("graph.item-next", [model] { return model->canStepItem(1); });
    registry.setEnabledWhen("node.item-up", [model, &registry] { return model->canMoveItemBy(registry.target(), -1); });
    registry.setEnabledWhen("node.item-down", [model, &registry] { return model->canMoveItemBy(registry.target(), 1); });
    registry.setEnabledWhen("node.item-disconnect", [model, &registry] { return model->canDisconnectItem(registry.target()); });
    registry.setEnabledWhen("edit.undo", [model] { return model->canUndo(); });
    registry.setEnabledWhen("edit.redo", [model] { return model->canRedo(); });
    // Delete takes a selected note too.
    registry.setEnabledWhen("edit.delete", [model] { return !model->selectedIds().isEmpty() || !model->selectedNote().isEmpty(); });
    registry.setEnabledWhen("note.next", [model] { return !model->noteIds().isEmpty(); });
    registry.setEnabledWhen("note.previous", [model] { return !model->noteIds().isEmpty(); });
    // Select none also lets go of the links picked by a click.
    registry.setEnabledWhen("edit.select-none", [model] { return !model->selectedIds().isEmpty() || !model->linkSelectionRows().isEmpty(); });
    for (const char *id : {"edit.cut", "edit.copy", "edit.clone", "node.bypass", "node.mute", "node.freeze",
                           "node.collapse", "node.pin", "frame.make", "group.make"})
        registry.setEnabledWhen(QString::fromLatin1(id), selected);
    // Align needs two nodes to line up; distribute needs three, or there is no gap to even out (#58).
    for (const char *id : {"node.align-left", "node.align-right", "node.align-top", "node.align-bottom"})
        registry.setEnabledWhen(QString::fromLatin1(id), [model] { return model->selectedIds().size() >= 2; });
    for (const char *id : {"node.distribute-horizontal", "node.distribute-vertical"})
        registry.setEnabledWhen(QString::fromLatin1(id), [model] { return model->selectedIds().size() >= 3; });
    // Tidy lays out what is linked, so it needs two nodes; the gap is a setting of the workflow, always there.
    registry.setEnabledWhen("node.tidy", [model] { return model->selectedIds().size() >= 2; });
    // Edit text…: a node with a text input (#715).
    // From a text field that holds the focus it needs no selection: the field's own node is the one (the window finds it).
    registry.setEnabledWhen("node.edit-text", [model, &registry] {
        const QString target = registry.target().value("node").toString();
        return !model->textEditNode(target).isEmpty() || (target.isEmpty() && (registry.textFieldFocus() || !model->selectedNote().isEmpty()));
    });
    // View skill, Open skill folder and Keep the previous version (#945): a node with a skill chosen; the last when it changed.
    registry.setEnabledWhen("node.view-skill", [model, &registry] {
        return !model->widgets()->skillNode(registry.target().value("node").toString()).isEmpty();
    });
    registry.setEnabledWhen("node.keep-skill-version", [model, &registry] {
        const QString node = model->widgets()->skillNode(registry.target().value("node").toString());
        return !node.isEmpty() && model->widgets()->skillView(node, model->widgets()->skillInput(node)).value("kept").toBool();
    });
    registry.setEnabledWhen("node.open-skill-folder", [model, &registry] {
        const QString node = model->widgets()->skillNode(registry.target().value("node").toString());
        return !node.isEmpty() && model->widgets()->skillView(node, model->widgets()->skillInput(node)).value("canOpen").toBool();
    });
    // Rename: one node (#55), or a group's port the menu was opened on (#72).
    registry.setEnabledWhen("edit.rename", [model, &registry] {
        const QVariantMap target = registry.target();
        if (target.contains("port")
            && !model->groups()->portToRename(target.value("node").toString(), target.value("port").toString(),
                                    target.value("output").toBool()).isEmpty())
            return true;
        return model->selectedIds().size() == 1;
    });
    // Run to here runs up to one node (spec 12.4); with several selected it would do nothing.
    registry.setEnabledWhen("run.to-here", [model] { return model->selectedIds().size() == 1; });
    registry.setEnabledWhen("run.from-here", [model] { return model->selectedIds().size() == 1; });
    for (const char *id : {"edit.select-all", "edit.select-invert", "edit.clear", "view.fit", "run.start", "run.start-first",
                           "file.export-share", "file.export-compiled"})
        registry.setEnabledWhen(QString::fromLatin1(id), hasNodes);
    // Paste takes Fugue's own nodes, a workflow as text (a JSON object, checked cheaply here and
    // in full by the paste), or an image (a Load Image node, 14.1); not any text (#72).
    const auto workflowOnClipboard = [](const QMimeData *data) {
        return data->hasFormat(QString::fromLatin1(canvasClipboardType))
               || data->text().trimmed().startsWith(QLatin1Char('{'));
    };
    registry.setEnabledWhen("edit.paste", [workflowOnClipboard] {
        const QMimeData *data = QGuiApplication::clipboard()->mimeData();
        return data && (workflowOnClipboard(data) || clipboardHasImage(*data));
    });
    registry.setEnabledWhen("edit.paste-connected", [workflowOnClipboard] {
        const QMimeData *data = QGuiApplication::clipboard()->mimeData();
        return data && workflowOnClipboard(data);
    });
    // A right-click on a port inside a group: the menu's target names it.
    const auto exposed = [model, &registry] {
        const QVariantMap target = registry.target();
        return model->groups()->exposedName(target.value("node").toString(), target.value("port").toString(),
                                  target.value("output").toBool());
    };
    // Jumping along a link (#838): the port the menu was opened on, else the one under the pointer (LinkJump::portFor).
    LinkJump *jumps = model->jumps();
    registry.setEnabledWhen("port.go-source", [jumps, &registry] { return jumps->canGo(registry.target(), false); });
    registry.setEnabledWhen("port.go-target", [jumps, &registry] { return jumps->canGo(registry.target(), true); });
    registry.setEnabledWhen("port.jump", [jumps, &registry] { return jumps->canJump(registry.target()); });
    registry.setEnabledWhen("port.back", [jumps] { return jumps->canGoBack(); });
    const auto onPort = [model, &registry] { return model->inGroup() && registry.target().contains("port"); };
    registry.setEnabledWhen("group.expose", [onPort, exposed] { return onPort() && exposed().isEmpty(); });
    registry.setEnabledWhen("group.unexpose", [onPort, exposed] { return onPort() && !exposed().isEmpty(); });
    registry.setHandler("group.expose", [model, &registry] {
        const QVariantMap target = registry.target();
        if (target.value("output").toBool())
            model->groups()->exposeOutput(target.value("node").toString(), target.value("port").toString());
        else
            model->groups()->exposeInput(target.value("node").toString(), target.value("port").toString());
    });
    registry.setHandler("group.unexpose", [model, &registry, exposed] {
        const QVariantMap target = registry.target();
        if (target.value("output").toBool())
            model->groups()->unexposeOutput(exposed());
        else
            model->groups()->unexposeInput(target.value("node").toString(), target.value("port").toString());
    });
    registry.setEnabledWhen("group.save-to-library", [model] {
        const QStringList ids = model->selectedIds();
        return (ids.size() == 1 && model->isGroup(ids.first())) || model->inGroup();
    });
    // Make unique detaches an instance from a definition others share (5.3); alone, it has none to
    // leave.
    registry.setEnabledWhen("group.make-unique", [model] {
        const QStringList ids = model->selectedIds();
        return ids.size() == 1 && model->groupInstances(ids.first()) > 1;
    });
    registry.setEnabledWhen("app.edit", [model] { return model->appBuilder()->hasBlock(); });
    registry.setEnabledWhen("group.interface", [model] {
        const QStringList ids = model->selectedIds();
        return model->inGroup() || (ids.size() == 1 && model->isGroup(ids.first()));
    });
    registry.setEnabledWhen("node.move-version", [model] {
        const QStringList ids = model->selectedIds();
        return ids.size() == 1 && !model->newerMajor(ids.first()).isEmpty();
    });
    registry.setEnabledWhen("node.run-on", [model, &registry] {
        const QString node = registry.target().value("node").toString();
        const QStringList ids = node.isEmpty() || model->selectedIds().contains(node) ? model->selectedIds() : QStringList{node};
        return std::any_of(ids.cbegin(), ids.cend(), [model](const QString &id) { return !model->needsOf(id).isEmpty(); });
    });
    registry.setEnabledWhen("group.update", [model] {
        const QStringList ids = model->selectedIds();
        return ids.size() == 1 && !model->updateAvailable(ids.first()).isEmpty();
    });
    const auto onFrame = [&registry] { return !registry.target().value("frame").toString().isEmpty(); };
    // The Frame the switch acts on: the Frame menu's, the one holding the node menu's node, else the one holding the selection (keys).
    const auto switched = [model, &registry] {
        QString frame = registry.target().value("frame").toString();
        if (const QString node = registry.target().value("node").toString(); frame.isEmpty())
            frame = node.isEmpty() ? model->frameOfSelection() : model->frameOfNode(node);
        return model->frameSwitch(frame);
    };
    registry.setEnabledWhen("frame.switch", [switched] { return switched().value("state", "none").toString() != QLatin1String("none"); });
    registry.setLabelWhen("frame.switch", [switched] {
        return switched().value("state").toString() == QLatin1String("off") ? QString::fromUtf8(QT_TRANSLATE_NOOP("Command", "Switch Frame on")) : QString();
    });
    registry.setEnabledWhen("frame.rename", onFrame);
    registry.setEnabledWhen("frame.delete", onFrame);
    // The panel a menu was opened on, as panels() reports it.
    const auto targetPanel = [model, &registry] {
        const QString id = registry.target().value("panel").toString();
        for (const QVariant &panel : model->panels())
            if (!id.isEmpty() && panel.toMap().value("id").toString() == id)
                return panel.toMap();
        return QVariantMap();
    };
    for (const char *id : {"control-panel.rename", "control-panel.add-section", "control-panel.rename-section", "control-panel.delete"})
        registry.setEnabledWhen(QString::fromLatin1(id), [targetPanel] { return !targetPanel().isEmpty(); });
    registry.setEnabledWhen("control-panel.delete-section", [targetPanel] { return targetPanel().value("sections").toList().size() > 1; });
    registry.setEnabledWhen("control-panel.add-input", [&registry] {
        return !registry.target().value("node").toString().isEmpty() || !registry.target().value("frame").toString().isEmpty();
    });
    for (const char *id : {"control-panel.next", "control-panel.previous"})
        registry.setEnabledWhen(QString::fromLatin1(id), [model] { return !model->panels().isEmpty(); });
    registry.setEnabledWhen("group.ungroup", [model] {
        const QStringList ids = model->selectedIds();
        return std::any_of(ids.begin(), ids.end(), [model](const QString &id) { return model->isGroup(id); });
    });
    for (const QString &role : menus::colorRoles() + QStringList{QStringLiteral("custom")})
        registry.setEnabledWhen(QStringLiteral("node.color.") + role, [model, &registry] {
            const QVariantMap target = registry.target();
            return !model->selectedIds().isEmpty() || !target.value("frame").toString().isEmpty() || !target.value("panel").toString().isEmpty();
        });
    // A toggle names what it will do to the selection: it undoes the state only when every
    // selected node has it, as the command itself does (spec 12.4).
    const auto toggleLabel = [model, &registry](const char *id, const char *state, const char *undo) {
        registry.setLabelWhen(QString::fromLatin1(id), [model, state, undo] {
            return model->selectionAll(QString::fromLatin1(state)) ? QString::fromUtf8(undo) : QString();
        });
    };
    toggleLabel("node.bypass", "bypass", QT_TRANSLATE_NOOP("Command", "Remove bypass"));
    toggleLabel("node.mute", "mute", QT_TRANSLATE_NOOP("Command", "Unmute"));
    toggleLabel("node.collapse", "collapsed", QT_TRANSLATE_NOOP("Command", "Expand"));
    toggleLabel("node.pin", "pinned", QT_TRANSLATE_NOOP("Command", "Unpin"));
    registry.setCheckedWhen("view.toggle-links", [model] { return !model->linksHidden(); });
    // Tagged links: Tag acts on the link a context menu was opened on, else the selected links, else the links leaving the selected
    // nodes, and names what it will do.
    registry.setEnabledWhen("link.tag", [model, &registry] { return !model->tagTargets(registry.target()).isEmpty(); });
    registry.setLabelWhen("link.tag", [model, &registry] {
        return model->allTagged(model->tagTargets(registry.target())) ? QString::fromUtf8(QT_TRANSLATE_NOOP("Command", "Untag")) : QString();
    });
    registry.setCheckedWhen("view.toggle-tagged", [model] { return model->showTagged(); });
}

void applyLayoutColor(CanvasModel &canvas, const QString &role, const QVariantMap &target) {
    // From a control panel's menu (4.5.2) the color is the panel's, or with a row of Section colors that section's.
    if (const QString panel = target.value("panel").toString(); !panel.isEmpty()) {
        canvas.setPanelColor(panel, target.value("value", -1).toInt(), role == QLatin1String("none") ? QString() : role);
        return;
    }
    const QString frame = target.value("frame").toString();
    Document document = canvas.scopeDocument();
    QJsonObject nodes = document.layout.value("nodes").toObject();
    const auto paint = [&role](QJsonObject entry) {
        if (role == QLatin1String("none"))
            entry.remove("color");
        else
            entry.insert("color", role);
        return entry;
    };
    // From a Frame's menu the color is the Frame's alone, whatever is selected (Appendix A).
    const QStringList selected = frame.isEmpty() ? canvas.selectedIds() : QStringList();
    for (const QString &id : selected)
        nodes.insert(id, paint(nodes.value(id).toObject()));
    if (!selected.isEmpty())
        document.layout.insert("nodes", nodes);
    if (!frame.isEmpty()) {
        QJsonArray frames = document.layout.value("frames").toArray();
        for (qsizetype i = 0; i < frames.size(); ++i)
            if (frames.at(i).toObject().value("id").toString() == frame)
                frames.replace(i, paint(frames.at(i).toObject()));
        document.layout.insert("frames", frames);
    }
    document.present.layout = true;
    canvas.commit(document, QCoreApplication::translate("Menu", "Color"));
}

} // namespace fugue
