#include "canvas/link_jump.h"

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
#include "engine/registry.h"

#include <QSet>

#include <algorithm>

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

QString LinkJump::titleOf(const QStringList &scope, const QString &node) const {
    if (scope == m_canvas->m_scope)
        if (const QString title = m_canvas->nodeTitle(node); !title.isEmpty())
            return title;
    const Node *found = nodeAt(scope, node);
    if (!found)
        return node;
    if (scope.isEmpty()) {
        const Document &top = m_canvas->m_scope.isEmpty() ? m_canvas->m_document : m_canvas->m_root;
        const QString title = top.layout.value("nodes").toObject().value(node).toObject().value("title").toString();
        if (!title.isEmpty())
            return title;
    }
    if (const GroupDefinition *group = m_canvas->m_document.group(found->type))
        return group->name.isEmpty() ? node : group->name;
    const NodeType *type = m_canvas->m_registry ? m_canvas->m_registry->nodeTypeFor(found->type, found->version.major) : nullptr;
    return type ? type->name : found->type;
}

QString LinkJump::portLabel(const QStringList &scope, const QString &node, const QString &port, bool output) const {
    const Node *found = nodeAt(scope, node);
    if (!found)
        return port;
    if (const GroupDefinition *group = m_canvas->m_document.group(found->type)) {
        if (output) {
            for (const GroupOutput &exposed : group->outputs)
                if (exposed.name == port)
                    return exposed.label.isEmpty() ? port : exposed.label;
        } else {
            for (const GroupInput &exposed : group->inputs)
                if (exposed.name == port)
                    return exposed.label.isEmpty() ? port : exposed.label;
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
    if (const Node *found = nodeAt(scope, node); found && !found->provider.isEmpty())
        return found->provider;
    // A group's pin reaches the nodes inside it: the nearest instance entered that has one.
    for (int depth = int(scope.size()); depth > 0; --depth)
        if (const Node *instance = nodeAt(scope.mid(0, depth - 1), scope[depth - 1]); instance && !instance->provider.isEmpty())
            return instance->provider;
    const Graph &graph = m_canvas->m_scope.isEmpty() ? m_canvas->m_document.graph : m_canvas->m_root.graph;
    if (!graph.provider.isEmpty())
        return graph.provider;
    return graph.runOn == QLatin1String("auto") ? QString() : graph.runOn;
}

QVariantMap LinkJump::destination(const QStringList &scope, const QString &node, const QString &port, bool output, int item,
                                  const QString &crossing) const {
    QString text = tr("%1 › %2").arg(titleOf(scope, node), portLabel(scope, node, port, output));
    if (!output && item >= 0 && scope == m_canvas->m_scope)
        text = tr("%1 (%2)").arg(text, m_canvas->itemLabel(node, port, item));
    QString detail;
    if (crossing == QLatin1String("into"))
        detail = tr("Inside the group");
    else if (crossing == QLatin1String("out of"))
        detail = tr("Outside the group");
    return {{"node", node},     {"port", port},         {"output", output},         {"item", item},
            {"scope", scope},   {"title", titleOf(scope, node)}, {"text", text},   {"detail", detail},
            {"crossing", crossing}, {"pin", pinOf(scope, node)}, {"place", QString()}};
}

QVariantList LinkJump::destinationsAt(const QStringList &scope, const QString &node, const QString &port, bool output, int item) const {
    QVariantList found;
    const Node *self = nodeAt(scope, node);
    if (!self)
        return found;
    const Level level = levelAt(scope);
    const auto add = [&](const QStringList &where, const QString &id, const QString &name, bool isOutput, int at, const QString &crossing) {
        if (nodeAt(where, id))
            found.append(destination(where, id, name, isOutput, at, crossing));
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
        // An inner input the group exposes: the other end of the card's link, outside.
        if (around && card)
            for (const GroupInput &exposed : around->inputs)
                if (exposed.targets.contains(PortRef{node, port}))
                    for (const auto &[from, at] : sourcesOf(*card, exposed.name, -1))
                        add(outer, from.node, from.port, true, at, QStringLiteral("out of"));
        return found;
    }

    // The inputs this output feeds, in reading order: the nodes' places on the level shown, else their ids.
    QList<Feed> feeds = feedsOf(*level.nodes, PortRef{node, port});
    if (scope == m_canvas->m_scope) {
        std::stable_sort(feeds.begin(), feeds.end(), [this](const Feed &a, const Feed &b) {
            const QPointF pa = m_canvas->position(a.node), pb = m_canvas->position(b.node);
            return pa.y() != pb.y() ? pa.y() < pb.y() : pa.x() != pb.x() ? pa.x() < pb.x() : false;
        });
    }
    for (const Feed &feed : feeds)
        add(scope, feed.node, feed.input, false, feed.item, QString());
    // A group card's exposed output: the inner node that gives it.
    if (face)
        for (const GroupOutput &exposed : face->outputs)
            if (exposed.name == port)
                add(scope + QStringList{node}, exposed.from.node, exposed.from.port, true, -1, QStringLiteral("into"));
    // An inner output the group exposes: the inputs the card's output feeds, outside.
    if (around && card) {
        const Level outside = levelAt(outer);
        for (const GroupOutput &exposed : around->outputs)
            if (exposed.from == PortRef{node, port} && outside.nodes)
                for (const Feed &feed : feedsOf(*outside.nodes, PortRef{scope.last(), exposed.name}))
                    add(outer, feed.node, feed.input, false, feed.item, QStringLiteral("out of"));
    }
    return found;
}

QVariantMap LinkJump::portFor(const QVariantMap &target) const {
    const auto port = [](const QVariantMap &from) {
        return QVariantMap{{"node", from.value("node")}, {"port", from.value("port")},
                           {"output", from.value("output", false).toBool()}, {"item", from.value("item", -1).toInt()}};
    };
    if (target.contains("node") && target.contains("port"))
        return port(target);
    if (m_hovered.contains("node") && m_hovered.contains("port"))
        return port(m_hovered);
    // The focused row of a list input (the keys' row, 12.6), when its node is selected.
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
    return !port.isEmpty() && port.value("output").toBool() == output && !destinations(port).isEmpty();
}

bool LinkJump::canJump(const QVariantMap &target) const {
    const QVariantMap port = portFor(target);
    if (!port.isEmpty())
        return !destinations(port).isEmpty();
    if (continuing())
        return true;
    return !nodeDestinations().isEmpty();
}

bool LinkJump::continuing() const {
    return m_memory.step.valid() && m_canvas->scope() == m_memory.step.reached.scope
           && m_canvas->selectedIds() == QStringList{m_memory.step.reached.node};
}

QVariantList LinkJump::nodeDestinations() const {
    const QStringList selected = m_canvas->selectedIds();
    if (selected.size() != 1)
        return {};
    const QString node = selected.first();
    const int r = m_canvas->rowOf(node);
    if (r < 0)
        return {};
    const QStringList scope = m_canvas->m_scope;
    QVariantList found;
    for (const bool output : {false, true}) {
        const auto &ports = output ? m_canvas->m_rows[size_t(r)].outputs : m_canvas->m_rows[size_t(r)].inputs;
        for (const CanvasModel::Port &port : ports) {
            const QString label = portLabel(scope, node, port.name, output);
            for (const QVariant &d : destinationsAt(scope, node, port.name, output, -1)) {
                QVariantMap map = d.toMap();
                map.insert("text", output ? tr("%1 \u2192 %2").arg(label, map.value("text").toString())
                                          : tr("%1 \u2190 %2").arg(label, map.value("text").toString()));
                found.append(map);
            }
        }
    }
    return found;
}

// --- going ---

bool LinkJump::navigate(const Spot &spot) {
    if (!exists(spot))
        return false;
    const QStringList here = m_canvas->scope();
    const int common = commonPrefix(here, spot.scope);
    if (common < here.size())
        m_canvas->groups()->leaveTo(common);
    for (int i = common; i < spot.scope.size(); ++i)
        if (!m_canvas->groups()->enterGroup(spot.scope[i]))
            return false;
    m_canvas->reveal(spot.node);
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

bool LinkJump::jumpFromSelection() {
    // The keyboard's way in: one node selected and no port pointed at offers every link of the node in one list.
    const QVariantList found = nodeDestinations();
    if (found.isEmpty())
        return false;
    const QString node = m_canvas->selectedIds().first();
    m_asked = Step{spotOf(m_canvas->m_scope, node), QString(), false, -1, -1, {}};
    if (found.size() > 1) {
        emit choiceAsked(found, node, pinOf(m_canvas->m_scope, node));
        return true;
    }
    return goTo(found.first().toMap());
}

bool LinkJump::goTo(const QVariantMap &destination) {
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
        from = m_memory.step;
        again = true;
    } else {
        return jumpFromSelection();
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
    if (m_memory.step.valid() && !exists(m_memory.step.origin))
        m_memory.step = {};
    if (m_memory.back.size() != before)
        emit historyChanged();
}

void LinkJump::clear() {
    m_memory = {};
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
