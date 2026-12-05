#pragma once

// Node search (spec 12.8, 12.4): search-first node creation. This file holds all the logic
// (what is searched, how results rank, which are left out when a dragged link opened the
// search, what accepting a result does); src/search/NodeSearchPopup.qml only shows it, so
// the look can change without touching any of this.
//
// Search opens four ways: the `node.search` command (Tab, Shift+A) and a double-click on
// empty canvas open it at a world point; a link let go on empty canvas opens it filtered to
// the node types with a compatible port. Results show category, ports and version. The groups
// of the workflow appear too (5.2), as their face, under their category or "Groups"; one the
// level shown is inside of is left out, since adding it would make it hold itself.
//
// With nothing typed, a dragged link's results start with picks (#943): from an output the
// Preview node, then the compatible types added most recently (RecentNodes), then the rest.
// A pick is not repeated below; typed words rank every result with no picks.
//
// Accepting a result adds the node through CanvasModel::addNode and, for a dragged link,
// connects it with CanvasModel::connectPorts, and nothing else touches the document, so
// #17 (undo) can wrap those two calls as one undoable command: it should wrap accept().

#include "engine/node_type.h"
#include "engine/port_type.h"
#include "search/recent_nodes.h"

#include <QAbstractListModel>
#include <QObject>
#include <QPointF>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <optional>
#include <vector>

class CanvasModel;

namespace fugue {
class CommandRegistry;
class Registry;
struct NodeType;

// How well a node type matches a query: 0 for no match, higher is better. The query is
// split into words and every word must match the name, id, category, keywords, aliases or
// description (in that order of weight); a word matches as a prefix or inside a word, or
// loosely as letters in order (fuzzy). Case is ignored; an empty query matches everything.
int searchScore(const NodeType &type, const QString &query);

// Which port of the type a link from/to the dragged port would use, or an empty name when
// none is compatible. `draggedIsOutput`: the drag started on an output, so the new node must
// have a compatible input (the first, in declaration order); else it needs an output.
struct PortMatch {
    QString name;
    bool output = false;
    explicit operator bool() const { return !name.isEmpty(); }
};
// `sameList`: the dragged port is a Switch side that took its type from the other side, so a node's output must also be a
// list exactly when it is.
PortMatch compatiblePort(const NodeType &type, const PortSpec &dragged, bool draggedIsOutput, bool sameList = false);

// The ranked results as a list model for QML.
class SearchResults : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")

public:
    enum Role {
        TypeId = Qt::UserRole + 1,
        Name,
        Category,
        Version,
        Description,
        Inputs,   // list of {name, label, type, color, shape, match}
        Outputs,
        MatchPort, // the port a dragged link would end on, or empty
        Heading,   // what the row is listed under with nothing typed; empty for the pinned Preview
    };

    explicit SearchResults(QObject *parent = nullptr) : QAbstractListModel(parent) {}
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    struct Row {
        const NodeType *type = nullptr;
        int score = 0;
        QString match; // see MatchPort
        bool matchOutput = false; // the match is an output (a link dragged from an input)
        QString heading{};        // see Heading
    };
    void set(std::vector<Row> rows);
    const Row *row(int index) const;

    // Set by NodeSearch, which knows the registry and the canvas.
    void setContext(const Registry *registry) { m_registry = registry; }

private:
    QVariantList portMaps(const NodeType &type, bool outputs, const QString &match) const;
    const Registry *m_registry = nullptr;
    std::vector<Row> m_rows;
};

class NodeSearch : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    Q_PROPERTY(fugue::SearchResults *results READ results CONSTANT)
    Q_PROPERTY(int count READ count NOTIFY resultsChanged)
    // The dragged link this search was opened from, or empty: {node, port, output, type}.
    Q_PROPERTY(QVariantMap link READ link NOTIFY activeChanged)
    // One translated line saying what the results are filtered by, or empty; and the same as
    // a few words for the filter chip ("Takes image"), with the dragged port's color key and
    // shape (CanvasModel::colorKey, shape) in `link`.
    Q_PROPERTY(QString filterText READ filterText NOTIFY activeChanged)
    Q_PROPERTY(QString filterChip READ filterChip NOTIFY activeChanged)
    // How many node types there are to search, for "5 of 61".
    Q_PROPERTY(int total READ total NOTIFY resultsChanged)
    // Where the node goes, in world coordinates.
    Q_PROPERTY(QPointF point READ point NOTIFY activeChanged)

public:
    NodeSearch(const Registry *registry, CanvasModel *canvas, QObject *parent = nullptr);

    bool active() const { return m_active; }
    QString query() const { return m_query; }
    void setQuery(const QString &query);
    SearchResults *results() { return &m_results; }
    int count() const { return m_results.rowCount(); }
    QVariantMap link() const { return m_link; }
    QString filterText() const { return m_filterText; }
    QString filterChip() const { return m_filterChip; }
    int total() const;
    QPointF point() const { return m_point; }

    // Where the recently added types are kept; empty (the default, so a test writes nothing) keeps them in memory.
    void setRecentFile(const QString &path) { m_recent.setPath(path); }
    // A person added a node of this type (CanvasModel::addNode, not a paste or a load).
    void noteAdded(const QString &typeId);

    // Opens search to add a node at the world point; the query starts empty.
    Q_INVOKABLE void openAt(qreal x, qreal y);
    // Opens it for a link let go at the world point; `from` is {node, port, output}, as the
    // canvas emits it. The results are the node types with a compatible port; when the
    // dragged port's type is not known (a placeholder) nothing is compatible.
    Q_INVOKABLE void openFromLink(const QVariantMap &from, qreal x, qreal y);
    Q_INVOKABLE void close();
    // Drops the dragged link's filter (the chip's ×): every node type shows, and accepting
    // one adds it unlinked.
    Q_INVOKABLE void clearFilter();

    // The node type of a row, empty for none (the search's Help, 12.14).
    Q_INVOKABLE QString typeAt(int row) const;
    // Adds the node of the result at `row` at the search point and, for a dragged link,
    // links it to the dragged port. Closes the search; returns the new node's id, or empty
    // when the row does not exist. A link the canvas then refuses leaves the node unlinked.
    Q_INVOKABLE QString accept(int row);

    // Makes `node.search` open search at the pointer: the canvas answers
    // pointerSearchRequested() with the pointer's world point (openAt).
    void registerCommands(CommandRegistry &commands);

    // The results made again from the registry and the workflow's groups as they are now; the
    // registry was filled again (#70), so no row may keep a type it pointed at.
    void refresh();

signals:
    void activeChanged();
    void queryChanged();
    void resultsChanged();
    void pointerSearchRequested();

private:
    // The faces of the workflow's groups that can go in the level shown.
    std::vector<NodeType> groupFaces() const;
    // Moves a dragged link's picks to the front (see the head of this file).
    void putPicksFirst(std::vector<SearchResults::Row> &rows) const;

    const Registry *m_registry;
    CanvasModel *m_canvas;
    SearchResults m_results;
    RecentNodes m_recent;
    bool m_active = false;
    QString m_query;
    QVariantMap m_link;
    std::optional<PortSpec> m_linkType;
    QString m_filterText;
    QString m_filterChip;
    bool m_linkSameList = false; // the dragged input is a Switch side typed by the other side (compatiblePort sameList)
    QPointF m_point;
    std::vector<NodeType> m_groups; // what the group rows point at, until the next refresh
};

} // namespace fugue
