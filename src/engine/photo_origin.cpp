#include "engine/photo_origin.h"

#include "engine/registry.h"

#include <algorithm>

namespace fugue {

namespace {

// The nodes of the workflow, or of a group's definition seen through one of its instances.
struct Level {
    const Nodes &nodes;
    const Level *outer = nullptr;
    const Node *instance = nullptr;
    const GroupDefinition *group = nullptr;
    QString path = {};
};

// An inner node's input as it holds in this instance, with the level a link in it reads from.
std::pair<InputValue, const Level *> held(const Level &level, const QString &node, const QString &port) {
    if (level.group)
        for (const GroupInput &exposed : level.group->inputs)
            if (exposed.targets.contains(PortRef{node, port})) {
                if (const auto given = level.instance->inputs.constFind(exposed.name); given != level.instance->inputs.cend())
                    return held(*level.outer, level.path.section(QLatin1Char('/'), -1), exposed.name);
                if (exposed.defaultValue)
                    return {*exposed.defaultValue, &level};
            }
    return {level.nodes.value(node).inputs.value(port), &level};
}

QList<PortRef> linksOf(const InputValue &value) {
    QList<PortRef> links;
    if (value.kind() == InputValue::Kind::Link && !value.isEmpty())
        links << value.from();
    else if (value.kind() == InputValue::Kind::List)
        for (const InputValue &item : value.items())
            links << linksOf(item);
    return links;
}

struct Walk {
    const Document &document;
    const Registry &registry;
    PhotoOrigin found;
    QSet<QString> seen; // "<level path>|<node>.<output>"

    // A group inside itself, directly or through others (a broken definition): walking it would never end.
    static bool inside(const Level &level, const GroupDefinition &group) {
        for (const Level *each = &level; each; each = each->outer)
            if (each->group == &group)
                return true;
        return false;
    }

    // The file name a link brings when the graph says it (a Text node's text); else the link itself, as a name no file has.
    QString named(const Level &level, const PortRef &link) const {
        const Node source = level.nodes.value(link.node);
        const NodeType *type = registry.nodeTypeFor(source.type, source.version.major);
        if (type && type->inputs.size() == 1 && type->outputs.size() == 1 && type->inputs.first().type.type.id == QLatin1String("text")) {
            const InputValue value = held(level, link.node, type->inputs.first().name).first;
            if (value.kind() == InputValue::Kind::Literal)
                return value.literal().toString().isEmpty() ? QString() : QStringLiteral("file:") + value.literal().toString();
        }
        return QStringLiteral("named-by:") + link.toString();
    }

    void from(const Level &level, const QString &id, const QString &output) {
        const auto node = level.nodes.constFind(id);
        const QString key = level.path + QLatin1Char('|') + id + QLatin1Char('.') + output;
        if (node == level.nodes.cend() || seen.contains(key))
            return;
        seen.insert(key);
        if (!level.outer)
            found.nodes.insert(id);
        if (const auto group = document.groups.constFind(node->type); group != document.groups.cend()) {
            if (inside(level, *group))
                return;
            for (const GroupOutput &exposed : group->outputs)
                if (exposed.name == output) {
                    const Level within{group->nodes, &level, &*node, &*group, level.path + QLatin1Char('/') + id};
                    from(within, exposed.from.node, exposed.from.port);
                }
            return;
        }
        const NodeType *type = registry.nodeTypeFor(node->type, node->version.major);
        bool followed = false, readsFile = false;
        if (type) {
            QStringList ports = node->inputs.keys();
            if (level.group)
                for (const GroupInput &exposed : level.group->inputs)
                    for (const PortRef &target : exposed.targets)
                        if (target.node == id && !ports.contains(target.port))
                            ports << target.port;
            for (const QString &port : std::as_const(ports)) {
                const InputSpec *spec = type->input(port);
                const std::optional<RowInput> row = spec ? std::nullopt : type->rowInput(port);
                if (row)
                    spec = &type->repeats.at(row->repeat).items.at(row->item);
                if (!spec || spec->role == QLatin1String(kMaskRole))
                    continue;
                const QString &kind = spec->type.type.id;
                if (kind != QLatin1String("image") && kind != QLatin1String("video") && !spec->type.type.isAny())
                    continue;
                const auto [value, where] = held(level, id, port);
                for (const PortRef &link : linksOf(value)) {
                    followed = true;
                    from(*where, link.node, link.port);
                }
            }
        }
        if (followed)
            return;
        // A source: the files it reads, else the node itself.
        if (type)
            for (const InputSpec &spec : type->inputs) {
                if (spec.widget() != QLatin1String("file"))
                    continue;
                readsFile = true;
                const auto [value, where] = held(level, id, spec.name);
                if (value.kind() == InputValue::Kind::Link) {
                    if (const QString name = named(*where, value.from()); !name.isEmpty())
                        found.photos << name;
                } else if (const QString file = value.literal().toString(); !file.isEmpty())
                    found.photos << QStringLiteral("file:") + file;
            }
        if (!readsFile)
            found.photos << QStringLiteral("made:") + id + QLatin1Char('.') + output;
    }
};

} // namespace

QString cameraPhotoInput(const NodeType &type) {
    const bool splat = std::any_of(type.outputs.cbegin(), type.outputs.cend(), [](const OutputSpec &output) {
        return output.type.type.id == QLatin1String("fugue/splat") && !output.type.list;
    });
    if (splat)
        for (const InputSpec &input : type.inputs)
            if (input.type.type.id == QLatin1String("image") && input.role != QLatin1String(kMaskRole)) // a mask is painted on a view, it is no photo
                return input.name;
    return {};
}

PhotoOrigin photoOrigin(const Document &document, const Registry &registry, const QString &node, const QString &input) {
    Walk walk{document, registry, {}, {}};
    const Level top{document.graph.nodes};
    for (const PortRef &link : linksOf(document.graph.nodes.value(node).inputs.value(input)))
        walk.from(top, link.node, link.port);
    walk.found.photos.removeDuplicates();
    walk.found.photos.sort();
    return walk.found;
}

} // namespace fugue
