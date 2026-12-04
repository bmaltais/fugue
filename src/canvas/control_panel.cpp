#include "canvas/control_panel.h"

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
    item.node = json.value("node").toString();
    item.type = json.value("type").toString();
    if (json.contains("input"))
        item.input = json.value("input").toString();
    item.extra = unknownKeys(json, {"node", "type", "input"});
    return item;
}

QJsonObject PanelItem::toJson() const {
    QJsonObject json = extra;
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
    }
    Q_UNREACHABLE_RETURN({});
}

} // namespace fugue
