#include "engine/control_panel.h"

#include <QJsonArray>

#include <initializer_list>

namespace fugue {

namespace {

// The keys of `json` that are not among `known`.
QJsonObject unknownKeys(QJsonObject json, std::initializer_list<const char *> known) {
    for (const char *key : known)
        json.remove(QLatin1String(key));
    return json;
}

void insertUnlessEmpty(QJsonObject &json, const QString &key, const QString &value) {
    if (!value.isEmpty())
        json.insert(key, value);
}

} // namespace

PanelItem PanelItem::fromJson(const QJsonObject &json) {
    PanelItem item;
    item.frame = json.value("frame").toString();
    item.node = json.value("node").toString();
    item.type = json.value("type").toString();
    if (json.contains("input"))
        item.input = json.value("input").toString();
    item.extra = unknownKeys(json, {"frame", "node", "type", "input"});
    return item;
}

QJsonObject PanelItem::toJson() const {
    QJsonObject json = extra;
    if (!frame.isEmpty()) {
        json.insert("frame", frame);
        return json;
    }
    json.insert("node", node);
    json.insert("type", type);
    if (input)
        json.insert("input", *input);
    return json;
}

PanelSection PanelSection::fromJson(const QJsonObject &json) {
    PanelSection section;
    section.title = json.value("title").toString();
    section.color = json.value("color").toString();
    for (const QJsonValue &item : json.value("items").toArray())
        section.items << PanelItem::fromJson(item.toObject());
    section.extra = unknownKeys(json, {"title", "color", "items"});
    return section;
}

QJsonObject PanelSection::toJson() const {
    QJsonObject json = extra;
    json.insert("title", title);
    insertUnlessEmpty(json, "color", color);
    QJsonArray list;
    for (const PanelItem &item : items)
        list.append(item.toJson());
    json.insert("items", list);
    return json;
}

std::optional<Panel> Panel::fromJson(const QJsonObject &json) {
    Panel panel;
    panel.id = json.value("id").toString();
    if (panel.id.isEmpty())
        return std::nullopt;
    panel.title = json.value("title").toString();
    panel.color = json.value("color").toString();
    const QJsonArray pos = json.value("pos").toArray();
    panel.pos = QPointF(pos.at(0).toDouble(), pos.at(1).toDouble());
    for (const QJsonValue &section : json.value("sections").toArray())
        panel.sections << PanelSection::fromJson(section.toObject());
    panel.extra = unknownKeys(json, {"id", "title", "color", "pos", "sections"});
    return panel;
}

QJsonObject Panel::toJson() const {
    QJsonObject json = extra;
    json.insert("id", id);
    json.insert("title", title);
    insertUnlessEmpty(json, "color", color);
    json.insert("pos", QJsonArray{pos.x(), pos.y()});
    QJsonArray list;
    for (const PanelSection &section : sections)
        list.append(section.toJson());
    json.insert("sections", list);
    return json;
}

bool Panel::showsOnly(const QSet<QString> &nodes, const QSet<QString> &frames) const {
    bool any = false;
    for (const PanelSection &section : sections)
        for (const PanelItem &item : section.items) {
            if (item.frame.isEmpty() ? !nodes.contains(item.node) : !frames.contains(item.frame))
                return false;
            any = true;
        }
    return any;
}

QString appendPanel(QJsonObject &layout, Panel panel) {
    QJsonArray panels = layout.value("panels").toArray();
    QSet<QString> taken;
    for (const QJsonValue &other : std::as_const(panels))
        taken.insert(other.toObject().value("id").toString());
    if (panel.id.isEmpty() || taken.contains(panel.id)) {
        panel.id.clear();
        for (int n = 1; panel.id.isEmpty() || taken.contains(panel.id); ++n)
            panel.id = QStringLiteral("p%1").arg(n);
    }
    panels.append(panel.toJson());
    layout.insert("panels", panels);
    return panel.id;
}

void editPanelItems(QJsonObject &layout, const std::function<bool(PanelItem &)> &edit) {
    QJsonArray panels = layout.value("panels").toArray();
    bool changed = false;
    for (qsizetype i = 0; i < panels.size(); ++i) {
        std::optional<Panel> panel = Panel::fromJson(panels.at(i).toObject());
        if (!panel)
            continue;
        bool edited = false;
        for (PanelSection &section : panel->sections)
            for (PanelItem &item : section.items)
                edited = edit(item) || edited;
        if (edited)
            panels.replace(i, panel->toJson());
        changed |= edited;
    }
    if (changed)
        layout.insert("panels", panels);
}

void removeFramePanelItems(QJsonObject &layout, const QString &frame) {
    QJsonArray panels = layout.value("panels").toArray();
    bool changed = false;
    for (qsizetype i = 0; i < panels.size(); ++i) {
        std::optional<Panel> panel = Panel::fromJson(panels.at(i).toObject());
        if (!panel)
            continue;
        qsizetype removed = 0;
        for (PanelSection &section : panel->sections)
            removed += section.items.removeIf([&](const PanelItem &item) { return item.frame == frame; });
        if (removed == 0)
            continue;
        panels.replace(i, panel->toJson());
        changed = true;
    }
    if (changed)
        layout.insert("panels", panels);
}

void retypePanelItems(QJsonObject &layout, const QHash<QString, QString> &renamed) {
    editPanelItems(layout, [&](PanelItem &item) {
        const auto it = renamed.constFind(item.type);
        if (it == renamed.cend())
            return false;
        item.type = *it;
        return true;
    });
}

QString panelItemStatusName(PanelItemStatus status) {
    switch (status) {
    case PanelItemStatus::Ok:
        return QStringLiteral("ok");
    case PanelItemStatus::NodeMissing:
        return QStringLiteral("node_missing");
    case PanelItemStatus::TypeDiffers:
        return QStringLiteral("type_differs");
    case PanelItemStatus::InputMissing:
        return QStringLiteral("input_missing");
    case PanelItemStatus::FrameMissing:
        return QStringLiteral("frame_missing");
    }
    Q_UNREACHABLE_RETURN({});
}

} // namespace fugue
