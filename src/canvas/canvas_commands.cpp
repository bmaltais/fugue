#include "canvas/canvas_commands.h"

#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "workflow/image_inputs.h"

#include <QClipboard>
#include <QGuiApplication>
#include <QMimeData>
#include <utility>

namespace {

// One key press zooms as one wheel step does (ComfyUI's 1.1).
constexpr qreal zoomStep = 1.1;

// Whether anything was put on the clipboard.
bool copyToClipboard(const CanvasModel &canvas) {
    const QString text = canvas.copySelection();
    if (text.isEmpty())
        return false;
    auto *data = new QMimeData;
    data->setData(QString::fromLatin1(canvasClipboardType), text.toUtf8());
    data->setText(text);
    QGuiApplication::clipboard()->setMimeData(data);
    return true;
}

void pasteFromClipboard(CanvasModel &canvas, bool connected) {
    const QMimeData *data = QGuiApplication::clipboard()->mimeData();
    if (!data)
        return;
    const QString type = QString::fromLatin1(canvasClipboardType);
    // Plain text works too, when it is a workflow; paste() ignores anything else.
    const QString text = data->hasFormat(type) ? QString::fromUtf8(data->data(type)) : data->text();
    // Workflow data first; when there is none, an image goes into a Load Image node (a plain
    // paste only: an image has no links to keep).
    if (!canvas.paste(text, connected).isEmpty())
        return;
    if (!connected && canvas.images())
        canvas.images()->paste(*data);
}

} // namespace

void registerCanvasCommands(fugue::CommandRegistry &commands, CanvasModel &canvas) {
    CanvasModel *model = &canvas;
    commands.setHandler("edit.undo", [model] { model->undo(); });
    commands.setHandler("edit.redo", [model] { model->redo(); });
    // Cut is Copy and Delete: the copy is put on the clipboard first, so a copy that failed deletes nothing.
    commands.setHandler("edit.cut", [model] {
        if (copyToClipboard(*model))
            model->deleteSelection();
    });
    commands.setHandler("edit.copy", [model] { copyToClipboard(*model); });
    commands.setHandler("edit.paste", [model] { pasteFromClipboard(*model, false); });
    commands.setHandler("edit.paste-connected", [model] { pasteFromClipboard(*model, true); });
    commands.setHandler("edit.clone", [model] { model->cloneSelection(); });
    commands.setHandler("edit.delete", [model] {
        if (!model->selectedNote().isEmpty())
            model->deleteNote(model->selectedNote());
        else
            model->deleteSelection();
    });
    // Notes: Add note puts one at the pointer (the middle of the view when the pointer is elsewhere) and asks for its text.
    commands.setHandler("note.add", [model, &commands] { emit model->noteAddRequested(commands.target()); });
    commands.setHandler("note.next", [model] { model->stepNote(1); });
    commands.setHandler("note.previous", [model] { model->stepNote(-1); });
    commands.setHandler("note.next-link", [model] { model->stepNoteLink(1); });
    commands.setHandler("note.previous-link", [model] { model->stepNoteLink(-1); });
    commands.setHandler("note.activate", [model] { model->activateNote(); });
    commands.setHandler("edit.select-all", [model] { model->selectAll(); });
    commands.setHandler("edit.select-none", [model] { model->selectNone(); });
    commands.setHandler("edit.select-invert", [model] { model->invertSelection(); });
    commands.setHandler("node.bypass", [model] { model->toggleMode(QStringLiteral("bypass")); });
    commands.setHandler("node.mute", [model] { model->toggleMode(QStringLiteral("mute")); });
    commands.setHandler("node.collapse", [model] { model->toggleCollapsed(); });
    commands.setHandler("view.fit", [model] { model->requestFit(); });
    commands.setHandler("view.zoom-in", [model] { model->requestZoom(zoomStep); });
    commands.setHandler("view.zoom-out", [model] { model->requestZoom(1 / zoomStep); });
    commands.setHandler("view.toggle-links", [model] { model->setLinksHidden(!model->linksHidden()); });
    commands.setHandler("link.tag", [model, &commands] { model->toggleTag(commands.target()); }); // a context menu on a link names it
    commands.setHandler("view.toggle-tagged", [model] { model->setShowTagged(!model->showTagged()); });
    // Control panels (spec 4.5.2): a menu's target names the panel and the section; where a new one lands and which title is typed
    // into are the view's.
    // The section of a section command: the row taken in the panel's own menu (`value`), else the section the menu was opened on.
    const auto sectionOf = [&commands] { return commands.target().value("value", commands.target().value("section", 0)).toInt(); };
    commands.setHandler("control-panel.add", [model, &commands] { emit model->panelAddRequested(commands.target()); });
    commands.setHandler("control-panel.next", [model] { emit model->panelStepRequested(1); });
    commands.setHandler("control-panel.previous", [model] { emit model->panelStepRequested(-1); });
    // `value` is the row picked: {input, panel, section}; no input: the node's result; no panel: a new one right of the node.
    commands.setHandler("control-panel.add-input", [model, &commands] {
        const QString node = commands.target().value("node").toString();
        const QVariantMap value = commands.target().value("value").toMap();
        const QString input = value.value("input").toString(), panel = value.value("panel").toString();
        // A Frame's switch (5.1): the row names the Frame; no panel: a new one right of the selection or at the menu's point.
        if (const QString frame = value.value("frame").toString(); !frame.isEmpty()) {
            if (!panel.isEmpty()) {
                model->addPanelFrame(panel, value.value("section").toInt(), frame);
                return;
            }
            for (const QVariant &entry : model->frames())
                if (const QVariantMap rect = entry.toMap(); rect.value("id").toString() == frame)
                    model->addPanelWithFrame(rect.value("x").toReal() + rect.value("width").toReal() + 6 * model->unit(),
                                             rect.value("y").toReal(), frame);
            return;
        }
        if (panel.isEmpty()) {
            const QRectF rect = model->nodeRect(node);
            model->addPanelWith(rect.right() + 6 * model->unit(), rect.top(), node, input);
        } else {
            model->addPanelItem(panel, value.value("section").toInt(), node, input);
        }
    });
    commands.setHandler("control-panel.rename", [model, &commands] {
        emit model->panelRenameRequested(commands.target().value("panel").toString(), -1);
    });
    commands.setHandler("control-panel.add-section", [model, &commands] {
        model->addPanelSection(commands.target().value("panel").toString());
    });
    commands.setHandler("control-panel.rename-section", [model, &commands, sectionOf] {
        emit model->panelRenameRequested(commands.target().value("panel").toString(), sectionOf());
    });
    commands.setHandler("control-panel.delete-section", [model, &commands, sectionOf] {
        model->deletePanelSection(commands.target().value("panel").toString(), sectionOf());
    });
    commands.setHandler("control-panel.delete", [model, &commands] { model->deletePanel(commands.target().value("panel").toString()); });
    commands.setHandler("frame.make", [model] { model->frameSelection(); });
    commands.setHandler("frame.switch", [model, &commands] {
        QString frame = commands.target().value("frame").toString();
        if (const QString node = commands.target().value("node").toString(); frame.isEmpty())
            frame = node.isEmpty() ? model->frameOfSelection() : model->frameOfNode(node);
        model->toggleFrameSwitch(frame);
    });
    commands.setHandler("frame.rename", [model, &commands] {
        emit model->frameRenameRequested(commands.target().value("frame").toString());
    });
    // Rename: the group port the menu was opened on (#72), else the one selected node (#55).
    commands.setHandler("edit.rename", [model, &commands] {
        const QVariantMap target = commands.target();
        const QString node = target.value("node").toString();
        if (target.contains("port")
            && !model->groups()->portToRename(node, target.value("port").toString(), target.value("output").toBool()).isEmpty()) {
            emit model->portRenameRequested(node, target.value("port").toString(), target.value("output").toBool());
            return;
        }
        if (model->selectedIds().size() == 1)
            emit model->nodeRenameRequested(model->selectedIds().first());
    });
    // Edit text… (#715): the text window on the node the menu was opened on, else the selected one; on a selected note, its text. From a text field that holds the
    // focus the window takes that field's node (an empty `node` says so), whatever is selected.
    commands.setHandler("node.edit-text", [model, &commands] {
        if (!model->selectedNote().isEmpty() && commands.target().value("node").toString().isEmpty()) {
            emit model->noteEditRequested(model->selectedNote());
            return;
        }
        const QString node = model->textEditNode(commands.target().value("node").toString());
        if (!node.isEmpty() || commands.textFieldFocus())
            emit model->textEditRequested(node);
    });
    // Help (12.14): the node the menu was opened on, else the one selected. The key closes what it opened; the menu always shows.
    commands.setHandler("node.help", [model, &commands] {
        const QString asked = commands.target().value("node").toString();
        const QStringList selected = model->selectedIds();
        if (!asked.isEmpty())
            model->requestHelp(asked, {});
        else if (selected.size() == 1)
            model->requestHelp(selected.first(), {}, true);
    });
    // The skill of the node the menu was opened on, else the selected one (#945).
    commands.setHandler("node.view-skill", [model, &commands] {
        const QString node = model->widgets()->skillNode(commands.target().value("node").toString());
        if (!node.isEmpty())
            emit model->skillViewRequested(node);
    });
    commands.setHandler("node.open-skill-folder", [model, &commands] {
        const QString node = model->widgets()->skillNode(commands.target().value("node").toString());
        if (!node.isEmpty())
            model->widgets()->openSkillFolder(node, model->widgets()->skillInput(node)); // off unless it has a folder
    });
    commands.setHandler("node.pin", [model] { model->togglePinned(); });
    // A node whose result is a list shows one item of it; these step through them (12.7). The keys are [ and ], free in the Graph.
    commands.setHandler("graph.item-previous", [model] { model->stepItem(-1); });
    commands.setHandler("graph.item-next", [model] { model->stepItem(1); });
    // A list item's row (12.6): the context menu's target when it names one, else the focused row.
    commands.setHandler("node.item-up", [model, &commands] { model->moveItemBy(commands.target(), -1); });
    commands.setHandler("node.item-down", [model, &commands] { model->moveItemBy(commands.target(), 1); });
    commands.setHandler("node.item-disconnect", [model, &commands] {
        const QVariantMap at = model->itemTarget(commands.target());
        if (!at.isEmpty() && model->disconnectInput(at.value("node").toString(), at.value("port").toString(), at.value("item").toInt()))
            model->clearItemFocus();
    });
    // Jumping along a link (#838): not edits, so no undo step; the port is the menu's target, else the one under the pointer.
    commands.setHandler("port.go-source", [model, &commands] { model->jumps()->goFrom(commands.target()); });
    commands.setHandler("port.go-target", [model, &commands] { model->jumps()->goFrom(commands.target()); });
    commands.setHandler("port.jump", [model, &commands] { model->jumps()->jump(commands.target()); });
    commands.setHandler("port.back", [model] { model->jumps()->back(); });
    commands.setHandler("node.picture-show", [model] { model->setPictureOverride(QStringLiteral("show")); });
    commands.setHandler("node.picture-hide", [model] { model->setPictureOverride(QStringLiteral("hide")); });
    commands.setHandler("node.picture-default", [model] { model->setPictureOverride({}); });
    for (const char *mode : {"left", "right", "top", "bottom"})
        commands.setHandler(QStringLiteral("node.align-") + QLatin1String(mode), [model, mode] { model->alignSelection(QLatin1String(mode)); });
    for (const char *mode : {"horizontal", "vertical"})
        commands.setHandler(QStringLiteral("node.distribute-") + QLatin1String(mode), [model, mode] { model->alignSelection(QLatin1String(mode)); });
    commands.setHandler("node.tidy", [model] { model->tidySelection(); });
    commands.setHandler("node.arrange-gap", [model] { emit model->arrangeGapRequested(); });
    commands.setHandler("frame.delete", [model, &commands] {
        model->deleteFrame(commands.target().value("frame").toString());
    });
    commands.setHandler("group.make", [model] { model->groups()->requestMakeGroup(); });
    commands.setHandler("group.ungroup", [model] { model->groups()->ungroupSelection(); });
    commands.setHandler("group.enter", [model] {
        const QStringList selected = model->selectedIds();
        if (selected.size() == 1)
            model->groups()->enterGroup(selected.first());
    });
    commands.setHandler("group.leave", [model] { model->groups()->leaveGroup(); });
    commands.setHandler("group.make-unique", [model] { model->groups()->makeUnique(); });
    // Inside a group: its face. On a group card (#72): that group's, entered first.
    commands.setHandler("group.interface", [model] {
        const QStringList ids = model->selectedIds();
        if (!model->inGroup() && ids.size() == 1 && model->isGroup(ids.first()))
            model->groups()->enterGroup(ids.first());
        emit model->interfaceEditorRequested();
    });
    // Make app (#393): the builder over the whole workflow; Edit app is the same dialog on the block there.
    for (const char *id : {"app.make", "app.edit"})
        commands.setHandler(id, [model] { model->appBuilder()->requestOpen(); });
    commands.setHandler("group.save-to-library", [model] { model->groups()->saveGroupToLibrary(); });
    commands.setHandler("group.update", [model] { model->groups()->requestGroupUpdate(); });
    commands.setHandler("node.move-version", [model] { model->requestMajorMove(); });
    commands.setHandler("node.run-on", [model, &commands] { model->requestRunOn(commands.target().value("node").toString()); });
    // Compare Images (#62): the node the menu was opened on, else the one selected.
    for (const auto &[id, step] : {std::pair{"compare.flip", "flip"}, {"compare.next-mode", "next-mode"},
                                   {"compare.fit", "fit"}, {"compare.actual", "actual"}})
        commands.setHandler(QString::fromLatin1(id), [model, &commands, step = QString::fromLatin1(step)] {
            const QString target = commands.target().value("node").toString();
            model->compareStep(model->isCompare(target) ? target : model->selectedCompare(), step);
        });
    commands.setContextActive(QStringLiteral("canvas"), true);
    // group-selected: one group instance is selected (Tab enters it); group: one is entered.
    auto contexts = [model, &commands] {
        const QStringList selected = model->selectedIds();
        commands.setContextActive(QStringLiteral("node-selected"), selected.size() == 1);
        commands.setContextActive(QStringLiteral("group-selected"), selected.size() == 1 && model->isGroup(selected.first()));
        commands.setContextActive(QStringLiteral("group"), model->inGroup());
        commands.setContextActive(QStringLiteral("note"), !model->selectedNote().isEmpty());
        commands.setContextActive(QStringLiteral("note-links"), model->noteHasLinks());
        commands.setContextActive(QStringLiteral("compare"), !model->selectedCompare().isEmpty());
    };
    QObject::connect(model, &CanvasModel::selectionChanged, &commands, contexts);
    QObject::connect(model, &CanvasModel::noteSelectionChanged, &commands, contexts);
    QObject::connect(model, &CanvasModel::framesChanged, &commands, contexts); // a note's text (typing, undo) may gain or lose its last link
    QObject::connect(model, &CanvasModel::scopeChanged, &commands, contexts);
    QObject::connect(model, &CanvasModel::documentReset, &commands, contexts);
    contexts();
}
