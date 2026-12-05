// Control panels: the model side of `layout.panels` (spec 4.5.2, engine/control_panel.h). An edit parses the one panel it changes
// and writes it back; every other entry stays as the file had it.

#include "canvas/canvas_model.h"
#include "engine/groups.h"
#include "engine/registry.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>

using namespace fugue;

namespace {

// Applies `edit` to the panel `id` of `layout`; false, and nothing written, when there is none or `edit` returns false.
bool editPanel(QJsonObject &layout, const QString &id, const std::function<bool(Panel &)> &edit) {
    QJsonArray panels = layout.value("panels").toArray();
    for (qsizetype i = 0; i < panels.size(); ++i) {
        std::optional<Panel> panel = Panel::fromJson(panels.at(i).toObject());
        if (!panel || panel->id != id)
            continue;
        if (!edit(*panel))
            return false;
        panels.replace(i, panel->toJson());
        layout.insert("panels", panels);
        return true;
    }
    return false;
}

bool holds(const QList<PanelSection> &sections, int section) { return section >= 0 && section < sections.size(); }

QPointF wholeUnits(qreal x, qreal y) { return QPointF(qRound64(x), qRound64(y)); }

} // namespace

QVariantList CanvasModel::panels() const {
    QVariantList panels;
    for (const QJsonValue &value : m_document.layout.value("panels").toArray()) {
        const std::optional<Panel> panel = Panel::fromJson(value.toObject());
        if (!panel)
            continue;
        QVariantList sections;
        for (const PanelSection &section : panel->sections) {
            QVariantList items;
            for (const PanelItem &item : section.items)
                items.append(QVariantMap{{"frame", item.frame},
                                         {"node", item.node},
                                         {"type", item.type},
                                         {"input", item.input.value_or(QString())},
                                         {"status", panelItemStatusName(panelItemStatus(item))}});
            sections.append(QVariantMap{{"title", section.title}, {"color", section.color}, {"items", items}});
        }
        panels.append(QVariantMap{{"id", panel->id},
                                  {"title", panel->title},
                                  {"color", panel->color},
                                  {"x", panel->pos.x()},
                                  {"y", panel->pos.y()},
                                  {"sections", sections}});
    }
    return panels;
}

PanelItemStatus CanvasModel::panelItemStatus(const PanelItem &item) const {
    if (!item.frame.isEmpty())
        return frameRect(item.frame) ? PanelItemStatus::Ok : PanelItemStatus::FrameMissing;
    if (rowOf(item.node) < 0)
        return PanelItemStatus::NodeMissing;
    if (m_document.graph.nodes.value(item.node).type != item.type)
        return PanelItemStatus::TypeDiffers;
    if (item.input && !findPort(item.node, *item.input, false))
        return PanelItemStatus::InputMissing;
    return PanelItemStatus::Ok;
}

bool CanvasModel::commitPanel(const QString &id, const QString &text, const std::function<bool(Panel &)> &edit) {
    Document document = scopeDocument();
    if (!editPanel(document.layout, id, edit))
        return false;
    commit(document, text);
    return true;
}

QString CanvasModel::addPanel(qreal x, qreal y) {
    Document document = scopeDocument();
    Panel panel;
    panel.title = tr("Panel");
    panel.pos = wholeUnits(x, y);
    panel.sections = {PanelSection{}};
    const QString id = appendPanel(document.layout, panel);
    document.present.layout = true;
    commit(document, tr("Add Panel"));
    return id;
}

void CanvasModel::renamePanel(const QString &panel, const QString &title) {
    commitPanel(panel, tr("Rename Panel"), [&](Panel &edited) {
        edited.title = title.trimmed();
        return true;
    });
}

void CanvasModel::setPanelColor(const QString &panel, int section, const QString &color) {
    commitPanel(panel, QCoreApplication::translate("Menu", "Color"), [&](Panel &edited) {
        if (section >= 0 && !holds(edited.sections, section))
            return false;
        QString &now = section < 0 ? edited.color : edited.sections[section].color;
        if (now == color)
            return false;
        now = color;
        return true;
    });
}

void CanvasModel::beginPanelMove(const QString &panel) {
    if (m_moveOpen)
        endMove();
    for (const QJsonValue &value : m_document.layout.value("panels").toArray()) {
        const std::optional<Panel> found = Panel::fromJson(value.toObject());
        if (!found || found->id != panel)
            continue;
        beginEdit();
        m_moveOpen = true;
        m_movingPanels = {{panel, found->pos}};
        return;
    }
}

void CanvasModel::movePanelsBy(qreal dx, qreal dy) {
    bool moved = false;
    for (const auto &[id, start] : std::as_const(m_movingPanels))
        moved |= editPanel(m_document.layout, id, [&](Panel &panel) {
            panel.pos = wholeUnits(start.x() + dx, start.y() + dy);
            return true;
        });
    if (moved)
        emit panelsChanged();
}

void CanvasModel::deletePanel(const QString &panel) {
    Document document = scopeDocument();
    QJsonArray panels = document.layout.value("panels").toArray();
    const auto named = [&](const QJsonValue &value) {
        const std::optional<Panel> found = Panel::fromJson(value.toObject());
        return found && found->id == panel;
    };
    const auto at = std::find_if(panels.begin(), panels.end(), named);
    if (at == panels.end())
        return;
    panels.erase(at);
    if (panels.isEmpty())
        document.layout.remove("panels");
    else
        document.layout.insert("panels", panels);
    commit(document, tr("Delete Panel"));
}

int CanvasModel::addPanelSection(const QString &panel, const QString &title) {
    int added = -1;
    commitPanel(panel, tr("Add Section"), [&](Panel &edited) {
        PanelSection section;
        section.title = title.trimmed();
        edited.sections << section;
        added = int(edited.sections.size()) - 1;
        return true;
    });
    return added;
}

void CanvasModel::renamePanelSection(const QString &panel, int section, const QString &title) {
    commitPanel(panel, tr("Rename Section"), [&](Panel &edited) {
        if (!holds(edited.sections, section))
            return false;
        edited.sections[section].title = title.trimmed();
        return true;
    });
}

void CanvasModel::deletePanelSection(const QString &panel, int section) {
    commitPanel(panel, tr("Delete Section"), [&](Panel &edited) {
        if (!holds(edited.sections, section) || edited.sections.size() < 2)
            return false;
        edited.sections.removeAt(section);
        return true;
    });
}

bool CanvasModel::addPanelItem(const QString &panel, int section, const QString &node, const QString &input) {
    PanelItem added;
    added.node = node;
    added.type = m_document.graph.nodes.value(node).type;
    if (!input.isEmpty())
        added.input = input;
    return appendPanelItem(panel, section, added);
}

bool CanvasModel::addPanelFrame(const QString &panel, int section, const QString &frame) {
    PanelItem added;
    added.frame = frame;
    return appendPanelItem(panel, section, added);
}

bool CanvasModel::appendPanelItem(const QString &panel, int section, const PanelItem &added) {
    if (panelItemStatus(added) != PanelItemStatus::Ok)
        return false;
    return commitPanel(panel, tr("Add to Panel"), [&](Panel &edited) {
        const auto same = [&](const PanelItem &item) { return item.frame == added.frame && item.node == added.node && item.input == added.input; };
        const bool there = std::any_of(edited.sections.cbegin(), edited.sections.cend(), [&](const PanelSection &each) {
            return std::any_of(each.items.cbegin(), each.items.cend(), same);
        });
        if (there || !holds(edited.sections, section))
            return false;
        edited.sections[section].items << added;
        return true;
    });
}

void CanvasModel::removePanelItem(const QString &panel, int section, int item) {
    commitPanel(panel, tr("Remove from Panel"), [&](Panel &edited) {
        if (!holds(edited.sections, section) || item < 0 || item >= edited.sections[section].items.size())
            return false;
        edited.sections[section].items.removeAt(item);
        return true;
    });
}

bool CanvasModel::canShowResult(const QString &node) const {
    if (!m_registry || rowOf(node) < 0)
        return false;
    const Node &found = m_document.graph.nodes.value(node);
    if (const NodeType *type = m_registry->nodeTypeFor(found.type, found.version.major))
        return hasPictureSlot(*type);
    if (!isGroup(node))
        return false;
    // A group's card shows its first image output, or the file of a Load node on its face (CanvasRuns::readNodes).
    const NodeType face = groupFace(m_document, *m_registry, found.type);
    return isInputNode(face) || std::any_of(face.outputs.cbegin(), face.outputs.cend(), [](const OutputSpec &output) {
               return output.type.type.id == QLatin1String("image") && !output.type.list;
           });
}

QVariantMap CanvasModel::resultPreview(const QString &node) const {
    const RunInfo run = m_run.value(node);
    // Only a picture has a size: the blank slot under a text or a placeholder has none (CanvasRuns::show).
    const bool picture = !run.thumbnailSize.isEmpty() && run.thumbnailText.isEmpty();
    // At half strength a text is a placeholder's words, unless a result is behind it (the last run's while the node runs again).
    const bool text = !run.thumbnailText.isEmpty() && (!run.thumbnailDim || resultText(node).value(QStringLiteral("has")).toBool());
    const QString kind = !run.media.isEmpty()     ? QStringLiteral("media")
                         : picture                ? QStringLiteral("picture")
                         : text                   ? QStringLiteral("text")
                         : !run.viewport.isEmpty() ? QStringLiteral("viewport")
                         : run.thumbnail.isEmpty() && !showsPicture(node) ? QStringLiteral("hidden")
                                                                          : QStringLiteral("empty");
    // As a double-click on the card (CanvasGesture::doubleClick); a player opens its large view, as its expand button does.
    const QString viewer = isCompare(node) && run.compare.value(QStringLiteral("a")).isValid() ? QStringLiteral("compare")
                           : kind == QLatin1String("picture")                                  ? pictureViewer(node)
                           : kind == QLatin1String("media")                                    ? kind
                           : textResultOpens(node)                                             ? QStringLiteral("text")
                                                                                               : QString();
    return {{"kind", kind},
            {"state", run.state},
            {"progress", run.progress},
            {"thumbnail", run.thumbnail},
            {"aspect", run.thumbnail.isEmpty() ? 0 : run.thumbnailAspect},
            {"info", run.thumbnailInfo},
            {"file", run.thumbnailFile},
            {"text", run.thumbnailText},
            {"dim", run.thumbnailDim},
            {"crop", run.thumbnailCrop},
            {"framed", run.thumbnailCrop.width() > 0 || (picture && isCrop(node))},
            {"viewer", viewer},
            {"items", run.items},
            {"item", item(node)}};
}

QString CanvasModel::addPanelWith(qreal x, qreal y, const QString &node, const QString &input) {
    if (input.isEmpty() ? rowOf(node) < 0 : !findPort(node, input, false))
        return {};
    beginEdit();
    const QString id = addPanel(x, y);
    addPanelItem(id, 0, node, input);
    endEdit(tr("Add to Panel"));
    return id;
}

QString CanvasModel::addPanelWithFrame(qreal x, qreal y, const QString &frame) {
    if (!frameRect(frame))
        return {};
    beginEdit();
    const QString id = addPanel(x, y);
    addPanelFrame(id, 0, frame);
    endEdit(tr("Add to Panel"));
    return id;
}

QVariantList CanvasModel::panelInputs(const QString &node) const {
    QVariantList inputs;
    if (const int r = rowOf(node); r >= 0)
        for (const Port &port : m_rows[size_t(r)].inputs)
            if (port.widget && !port.hidden && !port.notUsed)
                inputs.append(QVariantMap{{"input", port.name}, {"label", port.label}});
    return inputs;
}
