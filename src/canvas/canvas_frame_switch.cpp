// A Frame's switch (spec 5.1): off bypasses the nodes in the Frame, on gives them back. It is the nodes' own mode (3.5) and, on
// the Frame, the list `bypassed` of what the switch took, so a node the person had bypassed stays bypassed. Nothing is new at run
// time. What is in a Frame is what lies in it (a node's middle), as for a move. At the end of every edit settleFrames keeps the
// list true and follows nodes into and out of a Frame that is off. canvas_model.h explains the design.

#include "canvas/canvas_model.h"

#include "engine/links.h"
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

// Whether a node outside `ids` takes a link from one of them: without that, nothing outside can starve and there is nothing to check.
bool feedsOutside(const Nodes &nodes, const QSet<QString> &ids) {
    for (auto node = nodes.cbegin(); node != nodes.cend(); ++node) {
        if (ids.contains(node.key()))
            continue;
        for (const InputValue &value : node->inputs)
            for (const auto &[from, item] : linksIn(value))
                if (ids.contains(from.node))
                    return true;
    }
    return false;
}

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

// The state alone, which is cheap enough for every step of a drag; the check's words are what warningPass last found.
QVariantMap CanvasModel::frameSwitch(const QString &frame) const {
    const QJsonObject entry = frameOf(m_document.layout, frame);
    const std::optional<QRectF> rect = rectOf(entry);
    if (!rect)
        return {};
    return {{"state", stateOf(m_document.graph.nodes, heldBy(entry, *rect))},
            {"title", entry.value("title").toString()},
            {"warning", m_warnings.value(frame)}};
}

QSet<QString> CanvasModel::heldBy(const QJsonObject &frame, const QRectF &rect) const {
    QSet<QString> held = nodesMiddleIn(rect);
    for (const QString &id : takenBy(frame))
        if (hasMode(m_document.graph.nodes, id, NodeMode::Bypass))
            held.insert(id);
    return held;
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
    // The warnings wait for the edits to pause; a pass under way is of an older state.
    m_warningQueue.clear();
    if (m_document.layout.value("frames").toArray().isEmpty()) {
        m_warningTimer.stop();
        m_warnings.clear();
    } else {
        m_warningTimer.start(300);
    }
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

// The compile check of each Frame's switch, off the edit's own path: after a pause of 300 ms, never during a drag, and one run of the
// check per turn of the event loop. The scope's document and its hash are made once for the pass, and an answer is kept while the
// graph is the same.
void CanvasModel::warningPass() {
    if (m_moveOpen || m_cloneOpen || m_resizeOpen || m_dragOpen) {
        m_warningQueue.clear();
        m_warningTimer.start(300);
        return;
    }
    if (m_warningQueue.isEmpty()) {
        m_warningDocument = scopeDocument();
        if (const QString hash = m_warningDocument.sourceHash(); hash != m_warningHash) {
            m_warningHash = hash;
            m_warningMemo.clear();
        }
        m_warningsFound.clear();
        for (const QJsonValue &value : m_warningDocument.layout.value("frames").toArray())
            m_warningQueue << value.toObject().value("id").toString();
    }
    while (!m_warningQueue.isEmpty()) {
        const QString frame = m_warningQueue.takeFirst();
        const QJsonObject entry = frameOf(m_document.layout, frame);
        const std::optional<QRectF> rect = rectOf(entry);
        if (!rect || !m_registry)
            continue;
        const Nodes &nodes = m_document.graph.nodes;
        // Off, the words say what the Frame being off does now; else what switching it off would do.
        QStringList listed = inMode(nodes, heldBy(entry, *rect), NodeMode::Normal);
        listed += inMode(nodes, setOf(takenBy(entry)), NodeMode::Bypass);
        listed.sort();
        if (listed.isEmpty() || !feedsOutside(m_warningDocument.graph.nodes, setOf(listed)))
            continue;
        const QString key = listed.join(QLatin1Char('\n'));
        const bool known = m_warningMemo.contains(key);
        if (!known)
            m_warningMemo.insert(key, starves(m_warningDocument, *m_registry, listed));
        if (const QString words = m_warningMemo.value(key); !words.isEmpty())
            m_warningsFound.insert(frame, words);
        if (!known && !m_warningQueue.isEmpty()) {
            m_warningTimer.start(0);
            return;
        }
    }
    m_warningDocument = {};
    if (m_warnings != m_warningsFound) {
        m_warnings = m_warningsFound;
        emit frameSwitchesChanged();
    }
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

QString CanvasModel::frameOfSelection() const { return frameAround(setOf(selectedIds())); }

QString CanvasModel::frameOfNode(const QString &node) const { return frameAround({node}); }

// The smallest Frame that holds all of these nodes, or "".
QString CanvasModel::frameAround(const QSet<QString> &ids) const {
    if (ids.isEmpty())
        return {};
    QString smallest;
    qreal area = 0;
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const std::optional<QRectF> rect = rectOf(value.toObject());
        if (!rect || !nodesMiddleIn(*rect).contains(ids))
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
        // Only a Frame whose switch took something acts on what comes in: one whose nodes were bypassed by hand does not.
        const QStringList taken = inMode(m_document.graph.nodes, held.bypassed, NodeMode::Bypass);
        held.off = !taken.isEmpty() && stateOf(m_document.graph.nodes, held.members + setOf(taken)) == QLatin1String("off");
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

    // A group made of nodes a Frame had taken took them in switched on (engine/groups.cpp). Where the instance is not bypassed itself
    // (it stands outside the Frame, or the Frame was only mixed), nothing would hold them off: they stay bypassed inside.
    bool inner = false;
    for (auto instance = now.nodes.cbegin(); instance != now.nodes.cend(); ++instance) {
        if (before.nodes.contains(instance.key()) || !hasMode(nodes, instance.key(), NodeMode::Normal))
            continue;
        const auto group = document.groups.find(nodes.value(instance.key()).type);
        if (group == document.groups.end())
            continue;
        for (const FrameHeld &held : before.frames)
            for (const QString &node : held.bypassed)
                if (!now.nodes.contains(node) && group->nodes.contains(node) && group->nodes.value(node).mode == NodeMode::Normal) {
                    group->nodes[node].mode = NodeMode::Bypass;
                    inner = true;
                }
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
    if (!modes && !inner && frames == document.layout.value("frames").toArray())
        return false;
    if (!frames.isEmpty())
        document.layout.insert("frames", frames);
    QStringList rows;
    for (const NodeRow &row : m_rows)
        rows << row.id;
    restore({m_scope.isEmpty() ? document : merged(document), rows}, false);
    return true;
}
