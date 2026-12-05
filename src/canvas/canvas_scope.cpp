// The canvas model's levels and Frames (spec 5.1, 5.2): the scope and its breadcrumb (entering
// and leaving are GroupEdit's, canvas/group_edit.cpp), and Frames made, moved, renamed and deleted. canvas_model.h explains the design.

#include "canvas/canvas_model.h"
#include "canvas/input_links.h"
#include "canvas/tidy.h"

#include "engine/groups.h"
#include "engine/registry.h"
#include "engine/run_targets.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace fugue;
using namespace canvas_detail;

namespace {

// The group ids the scope leads through, outside in, or none when it does not resolve.
std::optional<QStringList> chainOf(const Document &root, const QStringList &scope) {
    QStringList chain;
    const Nodes *nodes = &root.graph.nodes;
    for (const QString &id : scope) {
        const auto it = nodes->constFind(id);
        if (it == nodes->constEnd())
            return std::nullopt;
        const GroupDefinition *group = root.group(it->type);
        if (!group)
            return std::nullopt;
        chain << it->type;
        nodes = &group->nodes;
    }
    return chain;
}

// The value an input of `node`, at level `i` of the scope, takes (see CanvasModel::groupSet); `stored` is what is written on it.
// `level`, `node` and `input` are where the value is held: the outermost instance input that drives it.
struct Held {
    InputValue value;
    bool isDefault = false;
    bool set = false; // an exposed input gave it
    int level = 0;
    QString node;
    QString input;
};
Held heldAt(const Document &root, const QStringList &scope, const QStringList &chain, const QList<const Nodes *> &levels, int i,
            const QString &node, const QString &input, const InputValue &stored) {
    if (i == 0)
        return {stored, false, false, 0, node, input};
    const GroupDefinition *group = root.group(chain.at(i - 1));
    const QString &instance = scope.at(i - 1);
    for (const GroupInput &exposed : group->inputs) {
        if (!exposed.targets.contains(PortRef{node, input}))
            continue;
        const Held outer = heldAt(root, scope, chain, levels, i - 1, instance, exposed.name,
                                  levels.at(i - 1)->value(instance).inputs.value(exposed.name));
        if (!outer.value.isEmpty())
            return {outer.value, outer.isDefault, true, outer.level, outer.node, outer.input};
        if (exposed.defaultValue)
            return {*exposed.defaultValue, true, true, outer.level, outer.node, outer.input};
    }
    return {stored, false, false, i, node, input};
}

QJsonArray rectJson(const QRectF &rect) {
    return QJsonArray{qRound64(rect.x()), qRound64(rect.y()), qRound64(rect.width()), qRound64(rect.height())};
}

std::optional<QRectF> rectOf(const QJsonObject &frame) {
    const QJsonArray rect = frame.value("rect").toArray();
    if (rect.size() != 4)
        return std::nullopt;
    return QRectF(rect[0].toDouble(), rect[1].toDouble(), rect[2].toDouble(), rect[3].toDouble());
}

} // namespace

std::optional<Document> CanvasModel::levelOf(const Document &root, const QStringList &scope) {
    if (scope.isEmpty())
        return root;
    const std::optional<QStringList> chain = chainOf(root, scope);
    if (!chain)
        return std::nullopt;
    const QString group = chain->last();
    Document level = root;
    level.graph.nodes = root.group(group)->nodes;
    QJsonObject layout = root.layout.value("groups").toObject().value(group).toObject();
    layout.remove("view");
    level.layout = layout;
    level.present.layout = true;
    return level;
}

Document CanvasModel::merged(const Document &level) const {
    if (m_scope.isEmpty())
        return level;
    Document root = m_root;
    const QString group = scopeGroup();
    root.groups = level.groups;
    root.present.groups = true;
    root.groups[group].nodes = level.graph.nodes;
    QJsonObject inner = level.layout;
    // A paste inside brings the inner layout of the groups it holds under layout.groups.
    const QJsonObject brought = inner.take("groups").toObject();
    inner.remove("view");
    QJsonObject groupLayouts = root.layout.value("groups").toObject();
    for (auto it = brought.constBegin(); it != brought.constEnd(); ++it)
        if (!groupLayouts.contains(it.key()))
            groupLayouts.insert(it.key(), it.value());
    if (inner.isEmpty())
        groupLayouts.remove(group);
    else
        groupLayouts.insert(group, inner);
    if (groupLayouts.isEmpty())
        root.layout.remove("groups");
    else
        root.layout.insert("groups", groupLayouts);
    if (!root.layout.isEmpty())
        root.present.layout = true;
    // What the face named inside and the level no longer has goes (a deleted inner node).
    static const Registry none;
    pruneGroup(root, group, m_registry ? *m_registry : none);
    return root;
}

QString CanvasModel::scopeGroup() const {
    if (m_scope.isEmpty())
        return {};
    const std::optional<QStringList> chain = chainOf(m_root, m_scope);
    return chain ? chain->last() : QString();
}

std::optional<CanvasModel::GroupSet> CanvasModel::groupSetIn(const Document &root, const QString &node, const QString &input,
                                                             const InputValue &stored) const {
    if (m_scope.isEmpty())
        return std::nullopt;
    const std::optional<QStringList> chain = chainOf(root, m_scope);
    if (!chain)
        return std::nullopt;
    QList<const Nodes *> levels{&root.graph.nodes};
    for (const QString &type : *chain)
        levels << &root.group(type)->nodes;
    const Held held = heldAt(root, m_scope, *chain, levels, int(m_scope.size()), node, input, stored);
    if (!held.set)
        return std::nullopt;
    return GroupSet{held.value, held.isDefault, m_scope.mid(0, held.level), held.node, held.input};
}

std::optional<CanvasModel::GroupSet> CanvasModel::groupSet(const QString &node, const QString &input) const {
    return groupSetIn(m_root, node, input, m_document.graph.nodes.value(node).inputs.value(input));
}

QHash<QString, QString> CanvasModel::groupHeld(const Document &root) const {
    QHash<QString, QString> held;
    const std::optional<QStringList> chain = m_scope.isEmpty() ? std::nullopt : chainOf(root, m_scope);
    if (!chain)
        return held;
    for (const GroupInput &exposed : root.group(chain->last())->inputs)
        for (const PortRef &target : exposed.targets)
            if (const auto set = groupSetIn(root, target.node, target.port, {}))
                held.insert(target.toString(), QString::fromUtf8(QJsonDocument(QJsonArray{set->value.toJson()}).toJson(QJsonDocument::Compact))
                                                   + (set->isDefault ? QStringLiteral("d") : QString()));
    return held;
}

QString CanvasModel::setOnGroupProblem(const QString &node, const QString &input) const {
    if (!groupSet(node, input))
        return {};
    const Port *port = findPort(node, input, false);
    const QVariantList crumbs = breadcrumb();
    return tr("%1 is set on %2, the card of this group; leave the group to change it.")
        .arg(port ? port->label : input, crumbs.isEmpty() ? QString() : crumbs.last().toMap().value("title").toString());
}

QString CanvasModel::inheritedPin() const {
    QString pin = m_root.graph.provider;
    const Nodes *nodes = &m_root.graph.nodes;
    bool top = true;
    for (const QString &id : m_scope) {
        const auto it = nodes->constFind(id);
        if (it == nodes->constEnd())
            break;
        // The top-level instance's pin, when a model pick made it on its own, gives way to the workflow's Run on (as the compiler resolves it).
        const bool gives = top && m_root.hasAutomaticPin(id) && !effectiveRunOn({}, m_root.graph.runOn).isEmpty();
        top = false;
        if (!it->provider.isEmpty() && !gives)
            pin = it->provider;
        const GroupDefinition *group = m_root.group(it->type);
        if (!group)
            break;
        nodes = &group->nodes;
    }
    return pin;
}

QVariantList CanvasModel::breadcrumb() const {
    QVariantList crumbs;
    const Nodes *nodes = &m_root.graph.nodes;
    QJsonObject entries = m_root.layout.value("nodes").toObject();
    for (const QString &id : m_scope) {
        const auto it = nodes->constFind(id);
        const GroupDefinition *group = it == nodes->constEnd() ? nullptr : m_root.group(it->type);
        if (!group)
            break;
        QString title = entries.value(id).toObject().value("title").toString();
        if (title.isEmpty())
            title = group->name.isEmpty() ? it->type : group->name;
        crumbs.append(QVariantMap{{"id", id}, {"title", title}});
        entries = m_root.layout.value("groups").toObject().value(it->type).toObject().value("nodes").toObject();
        nodes = &group->nodes;
    }
    return crumbs;
}

bool CanvasModel::isGroup(const QString &node) const {
    const auto it = m_document.graph.nodes.constFind(node);
    return it != m_document.graph.nodes.constEnd() && m_document.group(it->type);
}

int CanvasModel::groupInstances(const QString &node) const {
    if (!isGroup(node))
        return 0;
    const QString type = m_document.graph.nodes.value(node).type;
    const Document whole = document();
    int count = 0;
    for (const Node &n : whole.graph.nodes)
        count += n.type == type ? 1 : 0;
    for (const GroupDefinition &group : whole.groups)
        for (const Node &n : group.nodes)
            count += n.type == type ? 1 : 0;
    return count;
}

QString CanvasModel::updateAvailable(const QString &node) const {
    const auto it = m_document.graph.nodes.constFind(node);
    if (it == m_document.graph.nodes.constEnd() || !m_registry)
        return {};
    const GroupDefinition *group = m_document.group(it->type);
    const NodeType *library = m_registry->nodeType(it->type);
    if (!group || !library || library->runtime.value("kind") != QLatin1String("group") || library->version <= group->version)
        return {};
    return library->version.toString();
}

bool CanvasModel::canHoldGroup(const Document &document, const QString &group) const {
    if (m_scope.isEmpty() || !document.group(group))
        return true;
    const std::optional<QStringList> chain = chainOf(m_root, m_scope);
    if (!chain)
        return true;
    return std::none_of(chain->begin(), chain->end(),
                        [&](const QString &outer) { return groupContains(document, group, outer); });
}

// --- Frames (5.1) ------------------------------------------------------------------

QString CanvasModel::frameSelection() {
    const QStringList ids = selectedIds();
    if (ids.isEmpty())
        return {};
    const qreal u = unit();
    const QRectF rect = boundsOf(ids).adjusted(-4 * u, -12 * u, 4 * u, 4 * u);
    Document document = scopeDocument();
    QJsonArray frames = document.layout.value("frames").toArray();
    QSet<QString> taken;
    for (const QJsonValue &frame : frames)
        taken.insert(frame.toObject().value("id").toString());
    QString id;
    for (int n = 1; id.isEmpty() || taken.contains(id); ++n)
        id = QStringLiteral("f%1").arg(n);
    QJsonArray members;
    for (const QString &node : ids)
        members.append(node);
    frames.append(QJsonObject{{"id", id}, {"title", tr("Frame")}, {"rect", rectJson(rect)}, {"nodes", members}});
    document.layout.insert("frames", frames);
    document.present.layout = true;
    commit(document, tr("Frame"));
    return id;
}

QString CanvasModel::frameAt(qreal x, qreal y, qreal band) const {
    const QJsonArray frames = m_document.layout.value("frames").toArray();
    for (qsizetype i = frames.size() - 1; i >= 0; --i) {
        const QJsonObject frame = frames.at(i).toObject();
        const std::optional<QRectF> rect = rectOf(frame);
        if (rect && rect->contains(QPointF(x, y)) && y <= rect->top() + band)
            return frame.value("id").toString();
    }
    return {};
}

void CanvasModel::beginFrameMove(const QString &frameId) {
    if (m_moveOpen)
        endMove();
    const QJsonArray frames = m_document.layout.value("frames").toArray();
    std::optional<QRectF> area;
    for (const QJsonValue &value : frames)
        if (value.toObject().value("id").toString() == frameId)
            area = rectOf(value.toObject());
    if (!area)
        return;
    // What the Frame holds is what lies in it now: the nodes whose middle is inside, and the
    // Frames inside it.
    QStringList members;
    for (const NodeRow &row : m_rows)
        if (area->contains(QRectF(row.pos, QSizeF(row.shownWidth(), row.height)).center()))
            members << row.id;
    select(members, QStringLiteral("replace")); // notes are carried but not selected: a note is selected alone
    beginEdit();
    m_moveOpen = true;
    m_movingNotes = notesIn(*area);
    m_noteStart.clear();
    for (const QString &note : m_movingNotes)
        m_noteStart.push_back(noteRect(note).topLeft());
    m_moving.clear();
    m_moveStart.clear();
    m_pinnedMembers = startMoving(members);
    m_movingFrames.clear();
    m_frameStart.clear();
    for (const QJsonValue &value : frames) {
        const QJsonObject frame = value.toObject();
        const std::optional<QRectF> rect = rectOf(frame);
        if (rect && (frame.value("id").toString() == frameId || area->contains(*rect))) {
            m_movingFrames << frame.value("id").toString();
            m_frameStart.push_back(*rect);
        }
    }
}

// The drag of a clone takes the copy's Frames and control panels with its nodes: left where they were made, they would lie hidden
// under the originals.
void CanvasModel::carryAdded(qsizetype frameCount, qsizetype panelCount) {
    const QJsonArray frames = m_document.layout.value("frames").toArray();
    for (qsizetype i = frameCount; i < frames.size(); ++i)
        if (const std::optional<QRectF> rect = rectOf(frames.at(i).toObject())) {
            m_movingFrames << frames.at(i).toObject().value("id").toString();
            m_frameStart.push_back(*rect);
        }
    const QJsonArray panels = m_document.layout.value("panels").toArray();
    for (qsizetype i = panelCount; i < panels.size(); ++i)
        if (const std::optional<Panel> panel = Panel::fromJson(panels.at(i).toObject()))
            m_movingPanels.append({panel->id, panel->pos});
}

QVariantMap CanvasModel::frameEdgeAt(qreal x, qreal y, qreal band) const {
    const qreal half = band / 2;
    const QJsonArray frames = m_document.layout.value("frames").toArray();
    for (qsizetype i = frames.size() - 1; i >= 0; --i) {
        const QJsonObject frame = frames.at(i).toObject();
        const std::optional<QRectF> rect = rectOf(frame);
        if (!rect || !rect->adjusted(-half, -half, half, half).contains(QPointF(x, y)))
            continue;
        const qreal reach = std::min({1.5 * band, rect->width() / 3, rect->height() / 3});
        const qreal fromLeft = std::abs(x - rect->left()), fromRight = std::abs(x - rect->right());
        const qreal fromTop = std::abs(y - rect->top()), fromBottom = std::abs(y - rect->bottom());
        const bool west = fromLeft <= reach && fromLeft <= fromRight, east = fromRight <= reach && fromRight < fromLeft;
        const bool north = fromTop <= reach && fromTop <= fromBottom, south = fromBottom <= reach && fromBottom < fromTop;
        QString edge;
        if ((west || east) && (north || south))
            edge = QString(north ? "n" : "s") + (west ? "w" : "e"); // a corner
        else if (std::min(fromLeft, fromRight) <= half)
            edge = fromLeft <= fromRight ? QStringLiteral("w") : QStringLiteral("e");
        else if (std::min(fromTop, fromBottom) <= half)
            edge = fromTop <= fromBottom ? QStringLiteral("n") : QStringLiteral("s");
        if (!edge.isEmpty())
            return {{"frame", frame.value("id").toString()}, {"edge", edge}};
    }
    return {};
}

QString CanvasModel::frameUnder(qreal x, qreal y, qreal band) const {
    const qreal half = band / 2;
    const QJsonArray frames = m_document.layout.value("frames").toArray();
    for (qsizetype i = frames.size() - 1; i >= 0; --i) {
        const QJsonObject frame = frames.at(i).toObject();
        const std::optional<QRectF> rect = rectOf(frame);
        if (rect && rect->adjusted(-half, -half, half, half).contains(QPointF(x, y)))
            return frame.value("id").toString();
    }
    return {};
}

void CanvasModel::beginFrameResize(const QString &frameId, const QString &edge) {
    if (m_resizeOpen)
        endResize();
    std::optional<QRectF> area;
    for (const QJsonValue &value : m_document.layout.value("frames").toArray())
        if (value.toObject().value("id").toString() == frameId)
            area = rectOf(value.toObject());
    if (!area)
        return;
    beginEdit();
    m_resizeOpen = true;
    m_resizeNode.clear();
    m_resizeFrame = frameId;
    m_resizeStart = *area;
    m_resizeWest = edge.contains('w');
    m_resizeEast = edge.contains('e');
    m_resizeNorth = edge.contains('n');
    m_resizeSouth = edge.contains('s');
    // What it holds stays inside (4.5): the reserved bounds of the nodes whose middle lies in it, and the Frames inside it (as a move
    // carries them), with the room the layout check wants right and below, and under the title above.
    QRectF held;
    for (const NodeRow &row : m_rows)
        if (area->contains(QRectF(row.pos, QSizeF(row.shownWidth(), row.height)).center()))
            held = held.united(reservedRect(row.id));
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const std::optional<QRectF> inner = rectOf(value.toObject());
        if (inner && value.toObject().value("id").toString() != frameId && area->contains(*inner))
            held = held.united(*inner);
    }
    for (const QString &note : notesIn(*area))
        held = held.united(noteRect(note));
    m_resizeLeast = held.isValid() ? held.adjusted(-tidy::kMinPad, -m_headerHeight, tidy::kMinPad, tidy::kMinPad) : QRectF();
}

void CanvasModel::resizeFrameBy(qreal dx, qreal dy) {
    QJsonArray frames = m_document.layout.value("frames").toArray();
    qsizetype at = -1;
    for (qsizetype i = 0; i < frames.size(); ++i)
        if (frames.at(i).toObject().value("id").toString() == m_resizeFrame)
            at = i;
    if (at < 0)
        return;
    // An edge never goes where the Frame would hold less than it holds, nor makes it smaller than its least size; one that starts past
    // a limit (a Frame already tight, or small) may go out but not further in.
    const QRectF &start = m_resizeStart;
    const bool held = m_resizeLeast.isValid();
    constexpr qreal unbounded = std::numeric_limits<qreal>::infinity();
    const qreal leastWidth = std::min(20 * unit(), start.width()), leastHeight = std::min(m_headerHeight + 4 * unit(), start.height());
    const qreal leftMost = held ? std::floor(std::max(m_resizeLeast.left(), start.left())) : unbounded;
    const qreal topMost = held ? std::floor(std::max(m_resizeLeast.top(), start.top())) : unbounded;
    const qreal rightLeast = held ? std::ceil(std::min(m_resizeLeast.right(), start.right())) : -unbounded;
    const qreal bottomLeast = held ? std::ceil(std::min(m_resizeLeast.bottom(), start.bottom())) : -unbounded;
    qreal left = start.left(), right = start.right(), top = start.top(), bottom = start.bottom();
    if (m_resizeWest)
        left = std::min({std::round(start.left() + dx), start.right() - leastWidth, leftMost});
    if (m_resizeEast)
        right = std::max({std::round(start.right() + dx), start.left() + leastWidth, rightLeast});
    if (m_resizeNorth)
        top = std::min({std::round(start.top() + dy), start.bottom() - leastHeight, topMost});
    if (m_resizeSouth)
        bottom = std::max({std::round(start.bottom() + dy), start.top() + leastHeight, bottomLeast});
    QJsonObject frame = frames.at(at).toObject();
    frame.insert("rect", rectJson(QRectF(QPointF(left, top), QPointF(right, bottom))));
    frames.replace(at, frame);
    m_document.layout.insert("frames", frames);
    emit framesChanged();
}

void CanvasModel::endFrameResize() {
    m_resizeOpen = false;
    const QString frameId = std::exchange(m_resizeFrame, QString());
    const QRectF start = m_resizeStart;
    m_resizeLeast = {};
    QJsonArray frames = m_document.layout.value("frames").toArray();
    for (qsizetype i = 0; i < frames.size(); ++i) {
        QJsonObject frame = frames.at(i).toObject();
        const std::optional<QRectF> rect = rectOf(frame);
        if (frame.value("id").toString() != frameId || !rect || *rect == start)
            continue;
        // As after a move, what it holds is what lies in it now: a node it grew over joins it.
        QJsonArray members;
        for (const NodeRow &row : m_rows)
            if (rect->contains(QRectF(row.pos, QSizeF(row.shownWidth(), row.height)).center()))
                members.append(row.id);
        frame.insert("nodes", members);
        frames.replace(i, frame);
    }
    m_document.layout.insert("frames", frames);
    endEdit(tr("Resize Frame"));
}

void CanvasModel::renameFrame(const QString &frameId, const QString &title) {
    Document document = scopeDocument();
    QJsonArray frames = document.layout.value("frames").toArray();
    for (qsizetype i = 0; i < frames.size(); ++i) {
        QJsonObject frame = frames.at(i).toObject();
        if (frame.value("id").toString() != frameId)
            continue;
        frame.insert("title", title.trimmed());
        frames.replace(i, frame);
    }
    document.layout.insert("frames", frames);
    commit(document, tr("Rename Frame"));
}

void CanvasModel::deleteFrame(const QString &frameId) {
    Document document = scopeDocument();
    QJsonArray frames = document.layout.value("frames").toArray();
    for (qsizetype i = frames.size() - 1; i >= 0; --i)
        if (frames.at(i).toObject().value("id").toString() == frameId)
            frames.removeAt(i);
    if (frames.isEmpty())
        document.layout.remove("frames");
    else
        document.layout.insert("frames", frames);
    removeFramePanelItems(document.layout, frameId); // what its switch bypassed goes back at the end of the edit
    commit(document, tr("Delete Frame"));
}
