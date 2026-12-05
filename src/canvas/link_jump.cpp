#include "canvas/link_jump.h"

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
#include "engine/registry.h"
#include "engine/run_targets.h"

#include <QJsonArray>
#include <QScopeGuard>
#include <QSet>

#include <algorithm>
#include <functional>
#include <optional>

using namespace fugue;

namespace {

// How many places back() remembers.
constexpr int historyLimit = 50;

// An input of a node that a link feeds: the node, the input and the item (-1: a single link).
struct Feed {
    QString node;
    QString input;
    int item = -1;
};

// The links of `nodes` that come from `from`, in the order of the nodes' ids, then the inputs' names, then the items.
QList<Feed> feedsOf(const Nodes &nodes, const PortRef &from) {
    QList<Feed> feeds;
    for (auto node = nodes.cbegin(); node != nodes.cend(); ++node) {
        for (auto input = node->inputs.cbegin(); input != node->inputs.cend(); ++input) {
            if (input->kind() == InputValue::Kind::Link) {
                if (input->from() == from)
                    feeds.append({node.key(), input.key(), -1});
            } else if (input->kind() == InputValue::Kind::List) {
                const QList<InputValue> items = input->items();
                for (int k = 0; k < items.size(); ++k)
                    if (items[k].kind() == InputValue::Kind::Link && items[k].from() == from)
                        feeds.append({node.key(), input.key(), k});
            }
        }
    }
    return feeds;
}

// The sources an input is fed from: its link, or a list's linked items (`item` names one, -1 all of them), with the item.
QList<std::pair<PortRef, int>> sourcesOf(const Node &node, const QString &input, int item) {
    QList<std::pair<PortRef, int>> sources;
    const InputValue value = node.inputs.value(input);
    if (value.kind() == InputValue::Kind::Link) {
        if (item <= 0)
            sources.append({value.from(), -1});
    } else if (value.kind() == InputValue::Kind::List) {
        const QList<InputValue> items = value.items();
        for (int k = 0; k < items.size(); ++k)
            if ((item < 0 || item == k) && items[k].kind() == InputValue::Kind::Link)
                sources.append({items[k].from(), k});
    }
    return sources;
}

int commonPrefix(const QStringList &a, const QStringList &b) {
    int n = 0;
    while (n < a.size() && n < b.size() && a[n] == b[n])
        ++n;
    return n;
}

} // namespace

LinkJump::LinkJump(CanvasModel *canvas, QObject *parent) : QObject(parent), m_canvas(canvas) {
    connect(canvas, &CanvasModel::documentReplaced, this, &LinkJump::clear);
    connect(canvas, &CanvasModel::edited, this, &LinkJump::prune);
    // The key goes on with the last jump only while its node stays the one selected: a click elsewhere, or on it again, ends the
    // walk (a jump's own selection is not the person's).
    connect(canvas, &CanvasModel::selectionChanged, this, [this] {
        if (!m_navigating)
            m_memory.step = {};
    });
}

void LinkJump::setHovered(const QVariantMap &port) {
    if (port == m_hovered)
        return;
    m_hovered = port;
    emit hoveredChanged();
}

// --- the levels ---

LinkJump::Level LinkJump::levelAt(const QStringList &scope) const {
    const QStringList &here = m_canvas->m_scope;
    // The level on screen is the live one; an outer level is in the whole workflow kept when its group was entered, and a level
    // inside is below the live one, in its definitions.
    const bool live = commonPrefix(scope, here) == here.size();
    const Document &doc = live ? m_canvas->m_document : m_canvas->m_root;
    const Nodes *nodes = &doc.graph.nodes;
    for (int i = live ? int(here.size()) : 0; i < scope.size(); ++i) {
        const auto instance = nodes->constFind(scope[i]);
        if (instance == nodes->cend())
            return {};
        const GroupDefinition *definition = doc.group(instance->type);
        if (!definition)
            return {};
        nodes = &definition->nodes;
    }
    return {nodes};
}

const Node *LinkJump::nodeAt(const QStringList &scope, const QString &id) const {
    const Level level = levelAt(scope);
    if (!level.nodes)
        return nullptr;
    const auto at = level.nodes->constFind(id);
    return at == level.nodes->cend() ? nullptr : &*at;
}

LinkJump::Spot LinkJump::spotOf(const QStringList &scope, const QString &id) const {
    const Node *node = nodeAt(scope, id);
    return {scope, id, node ? node->type : QString()};
}

bool LinkJump::exists(const Spot &spot) const {
    const Node *node = nodeAt(spot.scope, spot.node);
    return node && node->type == spot.type;
}

// --- where a port leads ---

QJsonObject LinkJump::layoutOf(const QStringList &scope) const {
    // The `nodes` of a level's layout: the top's own, or a group definition's in `layout.groups`.
    const Document &top = m_canvas->m_scope.isEmpty() ? m_canvas->m_document : m_canvas->m_root;
    if (scope == m_canvas->m_scope)
        return m_canvas->m_document.layout.value("nodes").toObject();
    if (scope.isEmpty())
        return top.layout.value("nodes").toObject();
    const Node *instance = nodeAt(scope.mid(0, scope.size() - 1), scope.last());
    return instance ? top.layout.value("groups").toObject().value(instance->type).toObject().value("nodes").toObject() : QJsonObject();
}

QPointF LinkJump::placeOf(const QStringList &scope, const QString &id) const {
    if (scope == m_canvas->m_scope)
        return m_canvas->position(id);
    const QJsonArray pos = layoutOf(scope).value(id).toObject().value("pos").toArray();
    return pos.size() == 2 ? QPointF(pos.at(0).toDouble(), pos.at(1).toDouble()) : QPointF();
}

QString LinkJump::titleOf(const QStringList &scope, const QString &node) const {
    if (scope == m_canvas->m_scope)
        if (const QString title = m_canvas->nodeTitle(node); !title.isEmpty())
            return title;
    const Node *found = nodeAt(scope, node);
    if (!found)
        return node;
    if (const QString title = layoutOf(scope).value(node).toObject().value("title").toString(); !title.isEmpty())
        return title;
    if (const GroupDefinition *group = m_canvas->m_document.group(found->type))
        return group->name.isEmpty() ? node : group->name;
    const NodeType *type = m_canvas->m_registry ? m_canvas->m_registry->nodeTypeFor(found->type, found->version.major) : nullptr;
    return type ? type->name : found->type;
}

QString LinkJump::portLabel(const QStringList &scope, const QString &node, const QString &port, bool output, const QStringList &seen) const {
    const Node *found = nodeAt(scope, node);
    if (!found)
        return port;
    if (const GroupDefinition *group = m_canvas->m_document.group(found->type)) {
        // The label the face gives the port, else the inner port's own, else the name.
        const QStringList inside = scope + QStringList{node};
        if (seen.contains(found->type))
            return port;
        const QStringList deeper = seen + QStringList{found->type};
        if (output) {
            for (const GroupOutput &exposed : group->outputs)
                if (exposed.name == port)
                    return !exposed.label.isEmpty() ? exposed.label : portLabel(inside, exposed.from.node, exposed.from.port, true, deeper);
        } else {
            for (const GroupInput &exposed : group->inputs)
                if (exposed.name == port)
                    return !exposed.label.isEmpty() || exposed.targets.isEmpty()
                               ? (exposed.label.isEmpty() ? port : exposed.label)
                               : portLabel(inside, exposed.targets.first().node, exposed.targets.first().port, false, deeper);
        }
        return port;
    }
    const NodeType *type = m_canvas->m_registry ? m_canvas->m_registry->nodeTypeFor(found->type, found->version.major) : nullptr;
    if (!type)
        return port;
    if (output) {
        for (const OutputSpec &spec : type->outputs)
            if (spec.name == port && !spec.label.isEmpty())
                return spec.label;
    } else {
        for (const InputSpec &spec : type->inputs)
            if (spec.name == port && !spec.label.isEmpty())
                return spec.label;
    }
    return port;
}

QString LinkJump::pinOf(const QStringList &scope, const QString &node) const {
    // As the compiler resolves it: a top-level node's pin that a model pick made on its own gives way to the workflow's Run on.
    const Document &top = m_canvas->m_scope.isEmpty() ? m_canvas->m_document : m_canvas->m_root;
    // Asked only where it decides: effectiveRunOn reads the settings files, and a tooltip asks this for every link.
    std::optional<QString> applies;
    const auto runOn = [&] {
        if (!applies)
            applies = effectiveRunOn({}, top.graph.runOn);
        return *applies;
    };
    if (const Node *found = nodeAt(scope, node); found && !found->provider.isEmpty() && !(scope.isEmpty() && top.hasAutomaticPin(node) && !runOn().isEmpty()))
        return found->provider;
    // A group's pin reaches the nodes inside it: the nearest instance entered that has one.
    for (int depth = int(scope.size()); depth > 0; --depth)
        if (const Node *instance = nodeAt(scope.mid(0, depth - 1), scope[depth - 1]);
            instance && !instance->provider.isEmpty() && !(depth == 1 && top.hasAutomaticPin(scope[0]) && !runOn().isEmpty()))
            return instance->provider;
    if (!top.graph.provider.isEmpty())
        return top.graph.provider;
    return runOn();
}

QString LinkJump::itemWords(const QStringList &scope, const QString &node, const QString &input, int item) const {
    if (scope == m_canvas->m_scope)
        return m_canvas->itemLabel(node, input, item);
    const Node *found = nodeAt(scope, node);
    const NodeType *type = found && m_canvas->m_registry ? m_canvas->m_registry->nodeTypeFor(found->type, found->version.major) : nullptr;
    if (type)
        for (const InputSpec &spec : type->inputs)
            if (spec.name == input)
                return spec.itemLabel.isEmpty() ? tr("%1 %2").arg(spec.label.isEmpty() ? input : spec.label).arg(item + 1)
                                                : spec.itemLabel.arg(item + 1);
    return tr("%1 %2").arg(input).arg(item + 1);
}

QVariantMap LinkJump::destination(const QStringList &scope, const QString &node, const QString &port, bool output, int item,
                                  const QString &crossing) const {
    QString detail;
    if (crossing == QLatin1String("into"))
        detail = tr("Inside the group");
    else if (crossing == QLatin1String("out of"))
        detail = tr("Outside the group");
    return {{"node", node},     {"port", port},         {"output", output},         {"item", item},
            {"scope", scope},   {"title", titleOf(scope, node)}, {"portText", portLabel(scope, node, port, output)},
            {"itemText", !output && item >= 0 ? itemWords(scope, node, port, item) : QString()},
            {"text", QString()}, {"detail", detail},
            {"crossing", crossing}, {"pin", pinOf(scope, node)}, {"place", QString()}};
}

// The words of each destination: "<node title> > <port>" (and the item's label). Two nodes of one title are told apart by their ids,
// as the canvas does (CanvasModel::nodeName).
QVariantList LinkJump::finish(QVariantList list) const {
    QHash<QString, QSet<QString>> ids;
    for (const QVariant &d : std::as_const(list))
        ids[d.toMap().value("title").toString()].insert(d.toMap().value("scope").toStringList().join('/') + '/' + d.toMap().value("node").toString());
    for (QVariant &d : list) {
        QVariantMap map = d.toMap();
        QString title = map.value("title").toString();
        if (ids.value(title).size() > 1)
            title = tr("%1 (%2)").arg(title, map.value("node").toString());
        QString text = tr("%1 \u203a %2").arg(title, map.value("portText").toString());
        if (!map.value("itemText").toString().isEmpty())
            text = tr("%1 (%2)").arg(text, map.value("itemText").toString());
        map.insert("title", title);
        map.insert("text", text);
        d = map;
    }
    return list;
}

QVariantList LinkJump::destinationsAt(const QStringList &scope, const QString &node, const QString &port, bool output, int item) const {
    return finish(rawAt(scope, node, port, output, item));
}

QVariantList LinkJump::rawAt(const QStringList &scope, const QString &node, const QString &port, bool output, int item) const {
    QVariantList found;
    const Node *self = nodeAt(scope, node);
    if (!self)
        return found;
    const Level level = levelAt(scope);
    const auto add = [&](const QStringList &where, const QString &id, const QString &name, bool isOutput, int at, const QString &crossing) {
        if (nodeAt(where, id))
            found.append(destination(where, id, name, isOutput, at, crossing));
    };
    const auto reading = [this](const QStringList &where, QList<Feed> feeds) {
        std::stable_sort(feeds.begin(), feeds.end(), [this, &where](const Feed &a, const Feed &b) {
            const QPointF pa = placeOf(where, a.node), pb = placeOf(where, b.node);
            return pa.y() != pb.y() ? pa.y() < pb.y() : pa.x() != pb.x() ? pa.x() < pb.x() : false;
        });
        return feeds;
    };
    // The sources of the input `name` of the card `cardId` on `level`, as the other end of a jump out of its group; and, while that
    // input is itself fed through the face of the group `level` is the inside of, the sources outside that.
    std::function<void(const QStringList &, const QString &, const QString &)> reachIn;
    reachIn = [&](const QStringList &where, const QString &cardId, const QString &name) {
        if (const Node *outerCard = nodeAt(where, cardId))
            for (const auto &[from, at] : sourcesOf(*outerCard, name, -1))
                add(where, from.node, from.port, true, at, QStringLiteral("out of"));
        if (where.isEmpty())
            return;
        const QStringList above = where.mid(0, where.size() - 1);
        const Node *holder = nodeAt(above, where.last());
        const GroupDefinition *face = holder ? m_canvas->m_document.group(holder->type) : nullptr;
        if (face)
            for (const GroupInput &exposed : face->inputs)
                if (exposed.targets.contains(PortRef{cardId, name}))
                    reachIn(above, where.last(), exposed.name);
    };
    std::function<void(const QStringList &, const QString &, const QString &)> reachOut;
    reachOut = [&](const QStringList &where, const QString &cardId, const QString &name) {
        const Level there = levelAt(where);
        if (there.nodes)
            for (const Feed &feed : reading(where, feedsOf(*there.nodes, PortRef{cardId, name})))
                add(where, feed.node, feed.input, false, feed.item, QStringLiteral("out of"));
        if (where.isEmpty())
            return;
        const QStringList above = where.mid(0, where.size() - 1);
        const Node *holder = nodeAt(above, where.last());
        const GroupDefinition *face = holder ? m_canvas->m_document.group(holder->type) : nullptr;
        if (face)
            for (const GroupOutput &exposed : face->outputs)
                if (exposed.from == PortRef{cardId, name})
                    reachOut(above, where.last(), exposed.name);
    };
    // The group this level is the inside of, and the level outside it.
    const bool inside = !scope.isEmpty();
    const QStringList outer = inside ? scope.mid(0, scope.size() - 1) : QStringList();
    const Node *card = inside ? nodeAt(outer, scope.last()) : nullptr;
    const GroupDefinition *around = card ? m_canvas->m_document.group(card->type) : nullptr;
    // The group this node is the card of, and the face of its definition.
    const GroupDefinition *face = m_canvas->m_document.group(self->type);

    if (!output) {
        for (const auto &[from, at] : sourcesOf(*self, port, item))
            add(scope, from.node, from.port, true, at, QString());
        // A group card's exposed input: the inner nodes it feeds.
        if (face)
            for (const GroupInput &exposed : face->inputs)
                if (exposed.name == port)
                    for (const PortRef &target : exposed.targets)
                        add(scope + QStringList{node}, target.node, target.port, false, -1, QStringLiteral("into"));
        // An inner input the group exposes: the other end of the card's link, outside; when the card's input is itself fed through
        // the face of the group around it, on outwards.
        if (around && card)
            for (const GroupInput &exposed : around->inputs)
                if (exposed.targets.contains(PortRef{node, port}))
                    reachIn(outer, scope.last(), exposed.name);
        return found;
    }

    // The inputs this output feeds, in reading order: the nodes' places on the level shown, else their ids.
    const QList<Feed> feeds = reading(scope, feedsOf(*level.nodes, PortRef{node, port}));
    for (const Feed &feed : feeds)
        add(scope, feed.node, feed.input, false, feed.item, QString());
    // A group card's exposed output: the inner node that gives it.
    if (face)
        for (const GroupOutput &exposed : face->outputs)
            if (exposed.name == port)
                add(scope + QStringList{node}, exposed.from.node, exposed.from.port, true, -1, QStringLiteral("into"));
    // An inner output the group exposes: the inputs the card's output feeds, outside, and on outwards when the group around exposes it.
    if (around && card)
        for (const GroupOutput &exposed : around->outputs)
            if (exposed.from == PortRef{node, port})
                reachOut(outer, scope.last(), exposed.name);
    return found;
}

bool LinkJump::busy() const {
    return !m_canvas->m_drag.isEmpty() || m_canvas->m_dragOpen || m_canvas->m_resizeOpen || m_canvas->m_moveOpen || m_canvas->m_cloneOpen;
}

QVariantMap LinkJump::portFor(const QVariantMap &target) const {
    const auto port = [](const QVariantMap &from) {
        return QVariantMap{{"node", from.value("node")}, {"port", from.value("port")},
                           {"output", from.value("output", false).toBool()}, {"item", from.value("item", -1).toInt()}};
    };
    if (target.contains("node"))
        return target.contains("port") ? port(target) : QVariantMap();
    // The pointer, unless a jump moved the view under it since it last moved.
    if (!m_still && m_hovered.contains("node") && m_hovered.contains("port"))
        return port(m_hovered);
    // A walk in progress goes on before anything else; else the focused row of a list input (the keys' row, 12.6), when its node is selected.
    if (continuing())
        return {};
    const QVariantMap row = m_canvas->itemTarget({});
    if (!row.isEmpty())
        return port(row);
    return {};
}

QVariantList LinkJump::destinations(const QVariantMap &port) const {
    if (!port.contains("node") || !port.contains("port"))
        return {};
    return destinationsAt(m_canvas->m_scope, port.value("node").toString(), port.value("port").toString(),
                          port.value("output").toBool(), port.value("item", -1).toInt());
}

bool LinkJump::canGo(const QVariantMap &target, bool output) const {
    const QVariantMap port = portFor(target);
    return !busy() && !port.isEmpty() && port.value("output").toBool() == output && !destinations(port).isEmpty();
}

bool LinkJump::canJump(const QVariantMap &target) const {
    if (busy())
        return false;
    if (target.contains("node") && !target.contains("port"))
        return !nodeDestinations(target.value("node").toString()).isEmpty();
    const QVariantMap port = portFor(target);
    if (!port.isEmpty())
        return !destinations(port).isEmpty();
    if (continuing())
        return true;
    return !nodeDestinations(QString()).isEmpty();
}

bool LinkJump::continuing() const {
    return m_memory.step.valid() && m_canvas->scope() == m_memory.step.reached.scope
           && m_canvas->selectedIds() == QStringList{m_memory.step.reached.node};
}

QVariantList LinkJump::nodeDestinations(const QString &named) const {
    QString node = named;
    if (node.isEmpty()) {
        const QStringList selected = m_canvas->selectedIds();
        if (selected.size() != 1)
            return {};
        node = selected.first();
    }
    const int r = m_canvas->rowOf(node);
    if (r < 0)
        return {};
    const QStringList scope = m_canvas->m_scope;
    QVariantList raw;
    for (const bool output : {false, true}) {
        const auto &ports = output ? m_canvas->m_rows[size_t(r)].outputs : m_canvas->m_rows[size_t(r)].inputs;
        for (const CanvasModel::Port &port : ports)
            for (const QVariant &d : rawAt(scope, node, port.name, output, -1)) {
                QVariantMap map = d.toMap();
                map.insert("via", portLabel(scope, node, port.name, output));
                map.insert("viaOutput", output);
                raw.append(map);
            }
    }
    QVariantList found = finish(raw);
    for (QVariant &d : found) {
        QVariantMap map = d.toMap();
        map.insert("text", (map.value("viaOutput").toBool() ? tr("%1 \u2192 %2") : tr("%1 \u2190 %2")).arg(map.value("via").toString(), map.value("text").toString()));
        d = map;
    }
    return found;
}

// --- going ---

bool LinkJump::navigate(const Spot &spot) {
    if (!exists(spot))
        return false;
    // The selection below is the jump's own: it does not end the key's walk.
    m_navigating = true;
    const auto done = qScopeGuard([this] { m_navigating = false; });
    const QStringList here = m_canvas->scope();
    const int common = commonPrefix(here, spot.scope);
    if (common < here.size())
        m_canvas->groups()->leaveTo(common);
    for (int i = common; i < spot.scope.size(); ++i)
        if (!m_canvas->groups()->enterGroup(spot.scope[i]))
            return false;
    m_canvas->reveal(spot.node);
    // The view moved: the port under a still pointer is not one the person chose.
    m_still = true;
    return true;
}

void LinkJump::remember(const Spot &spot) {
    if (!m_memory.back.isEmpty() && m_memory.back.last() == spot)
        return;
    m_memory.back.append(spot);
    while (m_memory.back.size() > historyLimit)
        m_memory.back.removeFirst();
    emit historyChanged();
}

bool LinkJump::goFrom(const QVariantMap &target) {
    if (busy())
        return false;
    const QVariantMap port = portFor(target);
    const QVariantList found = destinations(port);
    if (found.isEmpty())
        return false;
    m_asked = Step{spotOf(m_canvas->m_scope, port.value("node").toString()), port.value("port").toString(),
                   port.value("output").toBool(), port.value("item").toInt(), -1, {}};
    if (found.size() > 1) {
        emit choiceAsked(found, port.value("node").toString(), pinOf(m_canvas->m_scope, port.value("node").toString()));
        return true;
    }
    return goTo(found.first().toMap());
}

bool LinkJump::jumpFromNode(const QString &named) {
    // The keyboard's way in: one node (named, else the selected one) and no port to act on offers every link of the node in one list.
    const QVariantList found = nodeDestinations(named);
    if (found.isEmpty())
        return false;
    const QString node = named.isEmpty() ? m_canvas->selectedIds().first() : named;
    m_asked = Step{spotOf(m_canvas->m_scope, node), QString(), false, -1, -1, {}};
    if (found.size() > 1) {
        emit choiceAsked(found, node, pinOf(m_canvas->m_scope, node));
        return true;
    }
    return goTo(found.first().toMap());
}

bool LinkJump::goTo(const QVariantMap &destination) {
    if (busy())
        return false;
    const Spot to = spotOf(destination.value("scope").toStringList(), destination.value("node").toString());
    if (m_asked.origin.node.isEmpty() || !exists(m_asked.origin) || !exists(to))
        return false;
    const Spot origin = m_asked.origin;
    if (!navigate(to))
        return false;
    remember(origin);
    // A choice is not a step of the key's walk: the next press starts again.
    m_memory.step = {};
    return true;
}

bool LinkJump::jump(const QVariantMap &target) {
    if (busy())
        return false;
    if (target.contains("node") && !target.contains("port"))
        return jumpFromNode(target.value("node").toString());
    const QVariantMap port = portFor(target);
    Step from;
    bool again = false;
    if (!port.isEmpty()) {
        from.origin = spotOf(m_canvas->m_scope, port.value("node").toString());
        from.port = port.value("port").toString();
        from.output = port.value("output").toBool();
        from.item = port.value("item", -1).toInt();
        const Step &last = m_memory.step;
        again = last.valid() && last.origin == from.origin && last.port == from.port && last.output == from.output && last.item == from.item;
    } else if (continuing()) {
        // No port to act on, and the last jump's node is the one shown: the key goes on with that jump's port.
        again = true;
    } else {
        return jumpFromNode(QString());
    }
    if (again)
        from = m_memory.step;
    if (!exists(from.origin))
        return false;
    const QVariantList found = destinationsAt(from.origin.scope, from.origin.node, from.port, from.output, from.item);
    if (found.isEmpty()) {
        m_memory.step = {};
        return false;
    }
    // One place to go and the key pressed with no port: nothing to step through, so it is the node's links that are offered.
    if (again && port.isEmpty() && found.size() == 1) {
        m_memory.step = {};
        return jumpFromNode(QString());
    }
    const int index = again ? (m_memory.step.index + 1) % int(found.size()) : 0;
    const QVariantMap at = found.at(index).toMap();
    const Spot to = spotOf(at.value("scope").toStringList(), at.value("node").toString());
    if (!navigate(to))
        return false;
    if (!again)
        remember(from.origin);
    from.index = index;
    from.reached = to;
    m_memory.step = from;
    return true;
}

bool LinkJump::back() {
    if (busy())
        return false;
    while (!m_memory.back.isEmpty()) {
        const Spot spot = m_memory.back.takeLast();
        if (navigate(spot)) {
            m_memory.step = {};
            emit historyChanged();
            return true;
        }
    }
    emit historyChanged();
    return false;
}

void LinkJump::prune() {
    if (m_memory.back.isEmpty() && !m_memory.step.valid())
        return;
    const qsizetype before = m_memory.back.size();
    m_memory.back.erase(std::remove_if(m_memory.back.begin(), m_memory.back.end(), [this](const Spot &spot) { return !exists(spot); }),
                        m_memory.back.end());
    if (m_memory.step.valid() && (!exists(m_memory.step.origin) || !exists(m_memory.step.reached)))
        m_memory.step = {};
    if (m_memory.back.size() != before)
        emit historyChanged();
}

void LinkJump::clear() {
    m_memory = {};
    m_still = false;
    m_asked = {};
    emit historyChanged();
}

LinkJump::Memory LinkJump::takeMemory() {
    Memory taken = std::move(m_memory);
    m_memory = {};
    m_asked = {};
    emit historyChanged();
    return taken;
}

void LinkJump::setMemory(Memory memory) {
    m_memory = std::move(memory);
    m_asked = {};
    emit historyChanged();
}
