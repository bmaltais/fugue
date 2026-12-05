// A Frame's switch (spec 5.1): off bypasses the nodes in the Frame, on gives them back. It is the nodes' own mode (3.5) and, on
// the Frame, the list `bypassed` of what the switch took, so a node the person had bypassed stays bypassed. Nothing is new at run
// time. What is in a Frame is what lies in it (a node's middle), as for a move. At the end of every edit settleFrames keeps the
// list true and follows nodes into and out of a Frame that is off. canvas_model.h explains the design.

#include "canvas/canvas_model.h"

#include "engine/registry.h"
#include "engine/stage_check.h"

#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>

using namespace fugue;

namespace {

std::optional<QRectF> rectOf(const QJsonObject &frame) {
    const QJsonArray rect = frame.value("rect").toArray();
    if (rect.size() != 4)
        return std::nullopt;
    return QRectF(rect[0].toDouble(), rect[1].toDouble(), rect[2].toDouble(), rect[3].toDouble());
}

QJsonObject frameOf(const QJsonObject &layout, const QString &id) {
    for (const QJsonValue &value : layout.value("frames").toArray())
        if (value.toObject().value("id").toString() == id)
            return value.toObject();
    return {};
}

QStringList takenBy(const QJsonObject &frame) {
    QStringList ids;
    for (const QJsonValue &id : frame.value("bypassed").toArray())
        if (!ids.contains(id.toString()))
            ids << id.toString();
    return ids;
}

bool hasMode(const Nodes &nodes, const QString &id, NodeMode mode) {
    const auto node = nodes.constFind(id);
    return node != nodes.constEnd() && node->mode == mode;
}

// The nodes of `ids` in `mode`, in a settled order.
QStringList inMode(const Nodes &nodes, const QSet<QString> &ids, NodeMode mode) {
    QStringList found;
    for (const QString &id : ids)
        if (hasMode(nodes, id, mode))
            found << id;
    found.sort();
    return found;
}

// A muted node is the person's own and no part of the switch.
QString stateOf(const Nodes &nodes, const QSet<QString> &ids) {
    const bool running = !inMode(nodes, ids, NodeMode::Normal).isEmpty();
    const bool bypassed = !inMode(nodes, ids, NodeMode::Bypass).isEmpty();
    if (running)
        return bypassed ? QStringLiteral("mixed") : QStringLiteral("on");
    return bypassed ? QStringLiteral("off") : QStringLiteral("none");
}

QSet<QString> setOf(const QStringList &ids) { return QSet<QString>(ids.cbegin(), ids.cend()); }

// What turning `ids` off leaves a node outside without, in the engine's words after their opening ("The input ... cannot be
// turned off: "); empty when nothing starves, and when the workflow does not compile (the check cannot tell then).
QString starves(const Document &document, const Registry &registry, const QStringList &ids) {
    if (ids.isEmpty())
        return {};
    InputBinding input;
    input.name = QStringLiteral("frame");
    input.bypass = ids;
    BindingReader reader;
    reader.noun = QStringLiteral("frame");
    reader.code = QStringLiteral("frame_switch");
    for (const SwitchReport &report : checkSwitches(reader, {input}, document, registry))
        for (const Error &error : report.errors)
            if (error.severity == Error::Severity::Error)
                return error.message.mid(error.message.indexOf(QLatin1String(": ")) + 2);
    return {};
}

} // namespace

QSet<QString> CanvasModel::nodesMiddleIn(const QRectF &area) const {
    QSet<QString> found;
    for (const NodeRow &row : m_rows)
        if (area.contains(QRectF(row.pos, QSizeF(row.shownWidth(), row.height)).center()))
            found.insert(row.id);
    return found;
}

std::optional<QRectF> CanvasModel::frameRect(const QString &frame) const { return rectOf(frameOf(m_document.layout, frame)); }

QVariantMap CanvasModel::frameSwitch(const QString &frame) const {
    const QJsonObject entry = frameOf(m_document.layout, frame);
    const std::optional<QRectF> rect = rectOf(entry);
    if (!rect)
        return {};
    const Nodes &nodes = m_document.graph.nodes;
    QSet<QString> held = nodesMiddleIn(*rect);
    for (const QString &id : takenBy(entry))
        if (hasMode(nodes, id, NodeMode::Bypass))
            held.insert(id);
    // Off, the words say what the Frame being off does now; else what switching it off would do.
    QStringList listed = inMode(nodes, held, NodeMode::Normal);
    for (const QString &id : takenBy(entry))
        if (hasMode(nodes, id, NodeMode::Bypass))
            listed << id;
    listed.sort();
    return {{"state", stateOf(nodes, held)},
            {"title", entry.value("title").toString()},
            {"warning", m_registry ? starves(scopeDocument(), *m_registry, listed) : QString()}};
}

QVariantMap CanvasModel::frameSwitches() const {
    QVariantMap switches;
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const QString id = value.toObject().value("id").toString();
        switches.insert(id, frameSwitch(id));
    }
    return switches;
}

void CanvasModel::switchesDue() {
    if (m_switchesDue)
        return;
    m_switchesDue = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_switchesDue = false;
            emit frameSwitchesChanged();
        },
        Qt::QueuedConnection);
}

bool CanvasModel::setFrameSwitch(const QString &frame, bool on) {
    Document document = scopeDocument();
    QJsonArray frames = document.layout.value("frames").toArray();
    for (qsizetype i = 0; i < frames.size(); ++i) {
        QJsonObject entry = frames.at(i).toObject();
        const std::optional<QRectF> rect = rectOf(entry);
        if (entry.value("id").toString() != frame || !rect)
            continue;
        Nodes &nodes = document.graph.nodes;
        QStringList taken = inMode(nodes, setOf(takenBy(entry)), NodeMode::Bypass);
        const QSet<QString> held = nodesMiddleIn(*rect) + setOf(taken);
        QStringList changed;
        if (on) {
            // What the switch took; when that is nothing (all bypassed by hand), every bypassed node, so the switch never
            // does nothing.
            changed = taken.isEmpty() ? inMode(nodes, held, NodeMode::Bypass) : taken;
            taken.clear();
        } else {
            changed = inMode(nodes, held, NodeMode::Normal);
            taken += changed;
        }
        if (changed.isEmpty())
            return false;
        for (const QString &id : std::as_const(changed))
            nodes[id].mode = on ? NodeMode::Normal : NodeMode::Bypass;
        if (taken.isEmpty())
            entry.remove("bypassed");
        else
            entry.insert("bypassed", QJsonArray::fromStringList(taken));
        frames.replace(i, entry);
        document.layout.insert("frames", frames);
        commit(document, on ? tr("Turn Frame on") : tr("Turn Frame off"));
        return true;
    }
    return false;
}

bool CanvasModel::toggleFrameSwitch(const QString &frame) {
    return setFrameSwitch(frame, frameSwitch(frame).value("state").toString() == QLatin1String("off"));
}

QString CanvasModel::frameOfSelection() const {
    const QSet<QString> selected = setOf(selectedIds());
    if (selected.isEmpty())
        return {};
    QString smallest;
    qreal area = 0;
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const std::optional<QRectF> rect = rectOf(value.toObject());
        if (!rect || !nodesMiddleIn(*rect).contains(selected))
            continue;
        if (smallest.isEmpty() || rect->width() * rect->height() < area) {
            smallest = value.toObject().value("id").toString();
            area = rect->width() * rect->height();
        }
    }
    return smallest;
}

void CanvasModel::revealFrame(const QString &frame) {
    const QJsonObject entry = frameOf(m_document.layout, frame);
    const std::optional<QRectF> rect = rectOf(entry);
    if (entry.isEmpty())
        return;
    QStringList members;
    for (const QJsonValue &node : entry.value("nodes").toArray())
        if (rowOf(node.toString()) >= 0)
            members << node.toString();
    select(members, QStringLiteral("replace"));
    if (rect)
        moveView(rect->center().x(), rect->center().y(), view().value("zoom", 1).toReal());
}

CanvasModel::FramesBefore CanvasModel::captureFrames() const {
    FramesBefore found;
    found.scope = m_scope;
    const QJsonArray frames = m_document.layout.value("frames").toArray();
    if (frames.isEmpty())
        return found;
    for (const NodeRow &row : m_rows)
        found.nodes.insert(row.id, row.pos.toPoint()); // whole units, as the file has them
    for (const QJsonValue &value : frames) {
        const QJsonObject entry = value.toObject();
        const std::optional<QRectF> rect = rectOf(entry);
        if (!rect)
            continue;
        FrameHeld held{*rect, nodesMiddleIn(*rect), setOf(takenBy(entry)), false};
        held.off = stateOf(m_document.graph.nodes, held.members + setOf(inMode(m_document.graph.nodes, held.bypassed, NodeMode::Bypass)))
                   == QLatin1String("off");
        found.frames.insert(entry.value("id").toString(), held);
    }
    return found;
}

bool CanvasModel::settleFrames() {
    const FramesBefore before = std::exchange(m_framesBefore, {});
    if (before.scope != m_scope || (before.frames.isEmpty() && m_document.layout.value("frames").toArray().isEmpty()))
        return false;
    const FramesBefore now = captureFrames();
    Document document = scopeDocument();
    Nodes &nodes = document.graph.nodes;
    QJsonArray frames = document.layout.value("frames").toArray();
    // A node the edit moved or made, against a Frame it moved or resized: only those go in or out. A node whose height changed
    // (collapsed, a footer) did not go anywhere.
    const auto moved = [&](const QString &node) { return !before.nodes.contains(node) || before.nodes.value(node) != now.nodes.value(node); };

    QStringList order;                   // the Frames, as the file has them
    QHash<QString, QStringList> lists;   // what each has taken, and still holds bypassed
    QList<std::pair<QString, QString>> released; // (node, the Frame letting it go)
    for (const QJsonValue &value : std::as_const(frames)) {
        const QString id = value.toObject().value("id").toString();
        if (!now.frames.contains(id))
            continue;
        order << id;
        const auto was = before.frames.constFind(id);
        for (const QString &node : takenBy(value.toObject())) {
            if (!hasMode(nodes, node, NodeMode::Bypass))
                continue; // deleted, grouped away, or given another mode by hand
            if (was != before.frames.cend() && !now.frames[id].members.contains(node) && (moved(node) || was->rect != now.frames[id].rect))
                released.append({node, id});
            else
                lists[id] << node;
        }
    }
    for (auto it = before.frames.cbegin(); it != before.frames.cend(); ++it)
        if (!now.frames.contains(it.key())) // a deleted Frame
            for (const QString &node : it->bypassed)
                if (hasMode(nodes, node, NodeMode::Bypass))
                    released.append({node, it.key()});

    // A node let go gets back what the Frame took, unless it is still in another Frame that was off: that one holds it now.
    for (const auto &[node, from] : std::as_const(released)) {
        if (std::any_of(lists.cbegin(), lists.cend(), [&](const QStringList &list) { return list.contains(node); }))
            continue;
        const auto holder = std::find_if(order.cbegin(), order.cend(), [&](const QString &id) {
            return id != from && before.frames.value(id).off && now.frames.value(id).members.contains(node);
        });
        if (holder != order.cend())
            lists[*holder] << node;
        else
            nodes[node].mode = NodeMode::Normal;
    }
    // What moved into a Frame that was off is bypassed.
    for (const QString &id : std::as_const(order)) {
        const auto was = before.frames.constFind(id);
        if (was == before.frames.cend() || !was->off)
            continue;
        QStringList entered;
        for (const QString &node : now.frames[id].members)
            if (!was->members.contains(node) && (moved(node) || was->rect != now.frames[id].rect) && hasMode(nodes, node, NodeMode::Normal))
                entered << node;
        entered.sort();
        for (const QString &node : std::as_const(entered))
            nodes[node].mode = NodeMode::Bypass;
        lists[id] += entered;
    }

    for (qsizetype i = 0; i < frames.size(); ++i) {
        QJsonObject entry = frames.at(i).toObject();
        const QString id = entry.value("id").toString();
        if (!now.frames.contains(id) || lists.value(id) == takenBy(entry))
            continue;
        if (lists.value(id).isEmpty())
            entry.remove("bypassed");
        else
            entry.insert("bypassed", QJsonArray::fromStringList(lists.value(id)));
        frames.replace(i, entry);
    }
    const bool modes = std::any_of(nodes.keyBegin(), nodes.keyEnd(),
                                   [&](const QString &id) { return nodes.value(id).mode != m_document.graph.nodes.value(id).mode; });
    if (!modes && frames == document.layout.value("frames").toArray())
        return false;
    if (!frames.isEmpty())
        document.layout.insert("frames", frames);
    QStringList rows;
    for (const NodeRow &row : m_rows)
        rows << row.id;
    restore({m_scope.isEmpty() ? document : merged(document), rows}, false);
    return true;
}
