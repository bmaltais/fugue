// Dropping a node on a wire wires it in between (#949, docs/spec.md 12.4): which wire a node lies on, whether it
// fits there, and the edit. As Blender's insert on link (node_relationships.cc): the node's box against the drawn wire.

#include "canvas/canvas_model.h"

#include "canvas/input_links.h"
#include "engine/port_type.h"
#include "engine/registry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QScopedValueRollback>

#include <algorithm>
#include <limits>

using namespace fugue;

namespace {

QPointF onCubic(const std::array<QPointF, 4> &c, qreal t) {
    const qreal s = 1 - t;
    return c[0] * (s * s * s) + c[1] * (3 * s * s * t) + c[2] * (3 * s * t * t) + c[3] * (t * t * t);
}

qreal toSegment(const QPointF &p, const QPointF &a, const QPointF &b) {
    const QPointF ab = b - a;
    const qreal length = QPointF::dotProduct(ab, ab);
    const qreal t = length > 0 ? std::clamp(QPointF::dotProduct(p - a, ab) / length, 0.0, 1.0) : 0.0;
    const QPointF d = p - (a + ab * t);
    return std::hypot(d.x(), d.y());
}

// Whether the segment a-b has a point in the rectangle (Liang-Barsky).
bool crosses(const QRectF &rect, const QPointF &a, const QPointF &b) {
    const QPointF d = b - a;
    qreal from = 0, to = 1;
    const std::pair<qreal, qreal> edges[] = {{-d.x(), a.x() - rect.left()},
                                             {d.x(), rect.right() - a.x()},
                                             {-d.y(), a.y() - rect.top()},
                                             {d.y(), rect.bottom() - a.y()}};
    for (const auto &[p, q] : edges) {
        if (p == 0) {
            if (q < 0)
                return false;
            continue;
        }
        const qreal t = q / p;
        if (p < 0)
            from = std::max(from, t);
        else
            to = std::min(to, t);
    }
    return from <= to;
}

// The key of layout.links (4.5) of a link into this input: a list's item has its own.
QString entryKey(const QString &node, const QString &input, int item) {
    return node + QLatin1Char('.') + input + (item >= 0 ? QLatin1Char('#') + QString::number(item) : QString());
}

} // namespace

std::optional<std::pair<QString, QString>> CanvasModel::splicePorts(const NodeRow &node, bool placed, const LinkRow &link) const {
    const std::optional<PortSpec> carried = resolvedType(link.from.node, link.from.port, true);
    const Port *target = findPort(link.toNode, link.toInput, false);
    if (node.missing || !carried || !target || !target->type)
        return std::nullopt;
    const PortSpec downstream = resolvedType(link.toNode, link.toInput, false).value_or(*target->type);
    const QSet<QString> driven = placed ? exposedOn(m_document, node.id) : QSet<QString>();
    if (placed) {
        if (link.from.node == node.id || link.toNode == node.id)
            return std::nullopt;
        // A node already wired with the wire's type has its place in the graph: its other wires may stay.
        for (const bool output : {false, true})
            for (const Port &port : output ? node.outputs : node.inputs)
                if (isWired(node.id, port.name, output)) {
                    const std::optional<PortSpec> type = resolvedType(node.id, port.name, output);
                    if (type && type->type == carried->type)
                        return std::nullopt;
                }
    }
    // The first input, in node order, the wire's source can feed, and the first output the wire's target takes.
    // A node that is on the canvas goes through problem(), which refuses a loop; a new one cannot make one.
    QString input, output;
    for (const Port &port : node.inputs) {
        if (!port.type || port.notUsed || driven.contains(port.name) || (placed && isWired(node.id, port.name, false)))
            continue;
        if (placed ? problem(link.from.node, link.from.port, node.id, port.name, false).isEmpty()
                   : compatibility(*carried, *port.type) == Compatibility::Compatible) {
            input = port.name;
            break;
        }
    }
    if (input.isEmpty())
        return std::nullopt;
    for (const Port &port : node.outputs) {
        if (!port.type)
            continue;
        if (placed ? problem(node.id, port.name, link.toNode, link.toInput, false).isEmpty()
                   : compatibility(*port.type, downstream) == Compatibility::Compatible
                         && (port.type->list == downstream.list || !takesLinkedType(link.toNode, link.toInput))) {
            output = port.name;
            break;
        }
    }
    if (output.isEmpty())
        return std::nullopt;
    return std::pair{input, output};
}

QVariantMap CanvasModel::spliceInto(const NodeRow &node, bool placed) const {
    if (m_linksHidden)
        return {};
    const QRectF box(node.pos, QSizeF(node.shownWidth(), node.height));
    const QPointF center = box.center();
    QVariantMap best;
    qreal bestDistance = std::numeric_limits<qreal>::max();
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        // Only a wire that is drawn: a tagged link at rest is a stub (8.4). A level wire's bounds have no height, which
        // intersects() takes as empty: widened by a unit.
        if (link.curves.empty() || !link.bounds.adjusted(-1, -1, 1, 1).intersects(box) || !linkDrawnReal(link))
            continue;
        qreal distance = std::numeric_limits<qreal>::max();
        int segment = -1; // the curve (the stretch between reroute points) the node lies on
        for (int c = 0; c < int(link.curves.size()); ++c) {
            QPointF previous = link.curves[size_t(c)][0];
            for (int step = 1; step <= 16; ++step) {
                const QPointF next = onCubic(link.curves[size_t(c)], step / 16.0);
                if (crosses(box, previous, next)) {
                    if (const qreal d = toSegment(center, previous, next); d < distance) {
                        distance = d;
                        segment = c;
                    }
                }
                previous = next;
            }
        }
        // `<=`: of two wires as near, the one drawn on top.
        if (segment < 0 || distance > bestDistance)
            continue;
        const auto ports = splicePorts(node, placed, link);
        if (!ports)
            continue;
        bestDistance = distance;
        best = {{"row", i},
                {"fromNode", link.from.node},
                {"fromPort", link.from.port},
                {"toNode", link.toNode},
                {"toPort", link.toInput},
                {"item", link.item},
                {"input", ports->first},
                {"output", ports->second},
                {"segment", segment}};
    }
    return best;
}

QVariantMap CanvasModel::spliceAt(const QString &node) const {
    const int r = rowOf(node);
    return r < 0 ? QVariantMap() : spliceInto(m_rows[size_t(r)], true);
}

QVariantMap CanvasModel::spliceForMove() const {
    // One node, and no other selected with it: a pinned one among them stays put, but it is still a drag of several.
    return m_moving.size() == 1 && m_selected.size() <= 1 ? spliceAt(m_moving.first()) : QVariantMap();
}

// A node dragged out of the library is held by the middle of its title bar.
QPointF CanvasModel::dropCorner(qreal x, qreal y) const { return {x - m_defaultWidth / 2, y - m_headerHeight / 2}; }

QVariantMap CanvasModel::spliceTypeAt(const QString &typeId, qreal x, qreal y) const {
    // The face a new node of this type would have, made as a row is but never added.
    Node node;
    node.type = typeId;
    if (const GroupDefinition *group = m_document.group(typeId)) {
        if (!canHoldGroup(m_document, typeId))
            return {};
        node.version = group->version;
    } else if (const NodeType *type = m_registry ? m_registry->nodeType(typeId) : nullptr) {
        node.version = type->version;
    } else {
        return {};
    }
    NodeRow row;
    portsFromType(row, node);
    row.pos = dropCorner(x, y);
    row.width = m_defaultWidth;
    layOut(row);
    return spliceInto(row, false);
}

bool CanvasModel::applySplice(const QString &node, const QVariantMap &splice) {
    const int r = rowOf(node), at = splice.value("row", -1).toInt();
    if (r < 0 || at < 0 || at >= int(m_links.size()))
        return false;
    const LinkRow link = m_links[size_t(at)];
    const QString input = splice.value("input").toString(), output = splice.value("output").toString();
    const Port *in = findPort(node, input, false);
    if (!in || !in->type)
        return false;
    const QRectF box = nodeRect(node);

    Document document = scopeDocument();
    // The wire's target now reads the node, in the same place of a list.
    Node &target = document.graph.nodes[link.toNode];
    const InputValue through = InputValue::link({node, output});
    const InputValue old = target.inputs.value(link.toInput);
    if (old.kind() == InputValue::Kind::List) {
        QList<InputValue> items = old.items();
        const int k = std::max(0, link.item);
        if (k >= items.size())
            return false;
        items[k] = through;
        target.inputs.insert(link.toInput, InputValue::list(items));
    } else {
        target.inputs.insert(link.toInput, through);
    }
    // And the node reads what the target read: into a list input as its last item, as a connect does.
    Node &between = document.graph.nodes[node];
    const InputValue source = InputValue::link(link.from);
    const InputValue held = between.inputs.value(input);
    int item = -1;
    if (in->type->list && !held.isEmpty()) {
        QList<InputValue> items = held.kind() == InputValue::Kind::List ? held.items() : QList<InputValue>{held};
        item = int(items.size());
        items.append(source);
        between.inputs.insert(input, InputValue::list(items));
    } else {
        between.inputs.insert(input, source);
    }

    // The wire's reroute points are split where the node lies, one under the node goes; its tag stays with the target.
    QJsonObject links = document.layout.value("links").toObject();
    const QString key = linkKey(link), into = entryKey(node, input, item);
    links.remove(into); // an entry the file held for a link that was not there: the new link does not take it
    if (links.contains(key)) {
        QJsonObject kept = links.value(key).toObject();
        const int segment = splice.value("segment").toInt();
        QJsonArray before, after;
        // Counted as the wire is drawn (refreshLinkEnds): a point that does not parse is no corner of it, and goes.
        int corner = 0;
        for (const QJsonValue &value : kept.value("points").toArray()) {
            const auto p = canvas_detail::point(value);
            if (!p)
                continue;
            if (!box.contains(*p))
                (corner < segment ? before : after).append(value);
            ++corner;
        }
        if (after.isEmpty())
            kept.remove("points");
        else
            kept.insert("points", after);
        if (kept.isEmpty())
            links.remove(key);
        else
            links.insert(key, kept);
        if (!before.isEmpty())
            links.insert(into, QJsonObject{{"points", before}});
    }
    if (links.isEmpty())
        document.layout.remove("links");
    else
        document.layout.insert("links", links);
    // The entries are as they should be: commit must not drop the target's for its new source.
    const QScopedValueRollback<bool> own(m_gestureEditing, true);
    commit(document, tr("Insert node"), false);
    return true;
}

QString CanvasModel::addNodeOnWire(const QString &type, qreal x, qreal y, bool splice) {
    beginEdit();
    const QPointF corner = dropCorner(x, y);
    const QString id = addNode(type, corner.x(), corner.y());
    const bool spliced = splice && !id.isEmpty() && applySplice(id, spliceAt(id));
    endEdit(spliced ? tr("Insert node") : tr("Add node"));
    return id;
}
