#pragma once

// A canvas control panel, an entry of `layout.panels` (spec 4.5): a titled box that gathers other nodes' results and inputs in
// sections. This is the typed form of its JSON. Keys it does not know are kept in `extra`, at every level, so an edit writes them back.

#include <QJsonObject>
#include <QList>
#include <QPointF>
#include <QString>

#include <optional>

namespace fugue {

// With no `input`, the item shows the node's result; with one, it mirrors that input of the node.
struct PanelItem {
    QString node;
    QString type; // the node's type id when the item was added
    std::optional<QString> input;
    QJsonObject extra;

    static PanelItem fromJson(const QJsonObject &json);
    QJsonObject toJson() const;
};

struct PanelSection {
    QString title;
    QString color; // empty: none
    QList<PanelItem> items;
    QJsonObject extra;

    static PanelSection fromJson(const QJsonObject &json);
    QJsonObject toJson() const;
};

struct Panel {
    QString id;
    QString title;
    QString color; // empty: none
    QPointF pos;   // the only geometry stored: the view works out the size
    QList<PanelSection> sections;
    QJsonObject extra;

    // Nothing for an entry with no id: no command could name it, so it is neither shown nor touched.
    static std::optional<Panel> fromJson(const QJsonObject &json);
    QJsonObject toJson() const;
};

// What an item resolves to in the graph as it is now. A broken item is shown as broken and kept.
enum class PanelItemStatus { Ok, NodeMissing, TypeDiffers, InputMissing };

// "ok", "node_missing", "type_differs", "input_missing".
QString panelItemStatusName(PanelItemStatus status);

} // namespace fugue
