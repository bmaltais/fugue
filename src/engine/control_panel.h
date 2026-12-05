#pragma once

// A canvas control panel, an entry of `layout.panels` (spec 4.5): a titled box that gathers other nodes' results and inputs in
// sections. This is the typed form of its JSON. Keys it does not know are kept in `extra`, at every level, so an edit writes them back.
// The functions below take a level's layout object (the document's, or one under layout.groups).

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QPointF>
#include <QSet>
#include <QString>

#include <functional>
#include <optional>

namespace fugue {

// With no `input`, the item shows the node's result; with one, it mirrors that input of the node. With a `frame` it is that
// Frame's switch (5.1) and names no node.
struct PanelItem {
    QString frame;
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
    // It has an item, and every item names a node of `nodes` or a Frame of `frames`: a copy of those takes the panel with it.
    bool showsOnly(const QSet<QString> &nodes, const QSet<QString> &frames = {}) const;
};

// Adds `panel` to the layout, under its id when it has one no panel there has, else under the first free p1, p2...; the id it got.
QString appendPanel(QJsonObject &layout, Panel panel);
// Calls `edit` on every item of every panel, and writes back the panels where it returned true.
void editPanelItems(QJsonObject &layout, const std::function<bool(PanelItem &)> &edit);
// The items on nodes of a type in `renamed` (old id -> new) take the new type id, as the nodes did.
void retypePanelItems(QJsonObject &layout, const QHash<QString, QString> &renamed);

// Takes the switches of the Frame `frame` off every panel (a deleted Frame: its id is free for the next one).
void removeFramePanelItems(QJsonObject &layout, const QString &frame);

// What an item resolves to in the graph as it is now. A broken item is shown as broken and kept.
enum class PanelItemStatus { Ok, NodeMissing, TypeDiffers, InputMissing, FrameMissing };

// "ok", "node_missing", "type_differs", "input_missing", "frame_missing".
QString panelItemStatusName(PanelItemStatus status);

} // namespace fugue
