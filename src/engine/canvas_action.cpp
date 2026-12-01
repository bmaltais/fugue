#include "engine/canvas_action.h"

#include <QHash>
#include <QJsonArray>
#include <QSet>

#include <algorithm>

#include "engine/node_type.h"
#include "engine/registry.h"

namespace fugue::canvas {

namespace {

const BindingReader &reader() {
    static const BindingReader read{QStringLiteral("action"), QStringLiteral("action_invalid"), actionRoles(),
                                    QStringLiteral("Edit workflow to fix the action's block, or the nodes it names.")};
    return read;
}

Error invalid(const QString &message, const QString &hint = {}) { return reader().invalid(message, hint); }

// A Region's canvas that is left blank: the shown canvas goes in. (A linked one is whatever the link brings.)
bool isBlank(const InputValue &canvas) {
    return canvas.isEmpty() || (canvas.kind() == InputValue::Kind::Literal && canvas.literal().toString().trimmed().isEmpty());
}

// The types of `wanted` that are somewhere inside a group the graph uses, with the group first met holding one. Each group is read
// once, so one that contains itself (the compile refuses it) ends the walk too.
QMap<QString, QString> insideGroups(const Document &document, const QStringList &wanted) {
    QMap<QString, QString> found;
    QSet<QString> seen;
    QStringList queue;
    const auto enter = [&](const Nodes &nodes) {
        for (const Node &node : nodes)
            if (document.groups.contains(node.type) && !seen.contains(node.type)) {
                seen.insert(node.type);
                queue << node.type;
            }
    };
    enter(document.graph.nodes);
    while (!queue.isEmpty()) {
        const QString id = queue.takeFirst();
        const GroupDefinition group = document.groups.value(id);
        for (const Node &node : group.nodes)
            if (wanted.contains(node.type) && !found.contains(node.type))
                found.insert(node.type, group.name.isEmpty() ? id : group.name);
        enter(group.nodes);
    }
    return found;
}

// The nodes `value` links from, a list's items (and theirs) included.
QStringList linkSources(const InputValue &value) {
    QStringList sources;
    QList<InputValue> left{value};
    while (!left.isEmpty()) {
        const InputValue each = left.takeLast();
        if (each.kind() == InputValue::Kind::Link)
            sources << each.from().node;
        else if (each.kind() == InputValue::Kind::List)
            left << each.items();
    }
    return sources;
}

// Every top-level node that reads one of `from`, however far down, without `from` themselves.
QSet<QString> readersOf(const Document &document, const QStringList &from) {
    QHash<QString, QStringList> readers;
    for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it)
        for (const InputValue &value : it->inputs)
            for (const QString &source : linkSources(value))
                readers[source] << it.key();
    QSet<QString> seen(from.cbegin(), from.cend());
    QStringList queue = from;
    while (!queue.isEmpty())
        for (const QString &next : readers.value(queue.takeFirst()))
            if (!seen.contains(next)) {
                seen.insert(next);
                queue << next;
            }
    for (const QString &node : from)
        seen.remove(node);
    return seen;
}

void setLiteral(Node &node, const QString &input, const QJsonValue &value) { node.inputs.insert(input, InputValue::fromJson(value)); }

} // namespace

const QStringList &actionRoles() { return sharedRoles(); }

const ActionInput *Action::input(const QString &key) const {
    for (const ActionInput &in : inputs)
        if (in.key() == key)
            return &in;
    return nullptr;
}

bool Action::needsPrompt() const {
    const ActionInput *prompt = input(QStringLiteral("prompt"));
    return prompt && !prompt->optional && prompt->fallback.trimmed().isEmpty();
}

Result<Action> parseAction(const QJsonValue &block) {
    if (!block.isObject())
        return invalid(QStringLiteral("The workflow's `action` is not an object."));
    const QJsonObject object = block.toObject();
    Action action;
    Errors errors;
    if (const QJsonValue format = object.value(QLatin1String("format")); !format.isUndefined()) {
        if (!format.isDouble() || format.toDouble() != double(format.toInt()) || format.toInt() < 1)
            return invalid(QStringLiteral("The action's `format` is not a whole number from 1."));
        action.format = format.toInt();
    }
    if (action.format > actionFormat)
        return makeError(QStringLiteral("unsupported_format_version"),
                         QStringLiteral("This action is of format %1, and this Fugue reads format %2.").arg(action.format).arg(actionFormat),
                         QStringLiteral("Needs a newer Fugue: update Fugue to use it."));
    action.name = reader().text(object, "name", errors, QStringLiteral("The action")).trimmed();
    if (action.name.isEmpty())
        errors << invalid(QStringLiteral("The action has no name."));
    action.description = reader().text(object, "description", errors, QStringLiteral("The action"));
    action.glyph = reader().text(object, "glyph", errors, QStringLiteral("The action"));
    action.region = reader().text(object, "region", errors, QStringLiteral("The action"));
    if (object.contains(QLatin1String("selection"))) {
        action.selection = reader().text(object, "selection", errors, QStringLiteral("The action"));
        static const QStringList kinds{QStringLiteral("required"), QStringLiteral("optional"), QStringLiteral("bounds"), QStringLiteral("none")};
        if (!kinds.contains(action.selection))
            errors << invalid(QStringLiteral("The action's `selection` is \"%1\"; it is required, optional, bounds or none.").arg(action.selection));
    }
    action.inputs = reader().inputs(object.value(QLatin1String("inputs")), errors);
    if (hasErrors(errors))
        return errors;
    return action;
}

Result<std::optional<Action>> actionOf(const Document &document) {
    const QJsonValue block = document.extra.value(QLatin1String("action"));
    if (block.isUndefined())
        return std::optional<Action>();
    const Result<Action> action = parseAction(block);
    if (!action)
        return action.errors();
    return std::optional<Action>(action.value());
}

bool belongsToRun(const ActionGraph &graph, const Document &document, const PortRef &target) {
    static const QStringList shown{QStringLiteral("canvas"), QStringLiteral("revision"), QStringLiteral("selection")};
    static const QStringList rectangle{QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("width"), QStringLiteral("height")};
    const auto top = document.graph.nodes.constFind(target.node);
    if (top == document.graph.nodes.cend())
        return false;
    if (target.node == graph.region && rectangle.contains(target.port))
        return true;
    // The ports it stands for, through the groups: each (type, port) once, so a group that exposes itself ends.
    QList<PortRef> left{{top->type, target.port}};
    QSet<QString> seen;
    while (!left.isEmpty()) {
        const PortRef each = left.takeLast(); // `node` is a type here
        if (seen.contains(each.toString()))
            continue;
        seen.insert(each.toString());
        if (const GroupDefinition *group = document.group(each.node)) {
            for (const GroupInput &exposed : group->inputs)
                if (exposed.name == each.port)
                    for (const PortRef &inner : exposed.targets)
                        if (const auto node = group->nodes.constFind(inner.node); node != group->nodes.cend())
                            left << PortRef{node->type, inner.port};
        } else if (each.node == QLatin1String(regionType) ? shown.contains(each.port)
                                                          : (each.node == QLatin1String(writeType) || each.node == QLatin1String(selectType)) && each.port == QLatin1String("canvas")) {
            return true;
        }
    }
    return false;
}

Result<ActionGraph> checkAction(const Action &action, const Document &document, const Registry &registry) {
    ActionGraph graph;
    for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it) {
        if (it->type == QLatin1String(regionType))
            graph.regions << it.key();
        else if (it->type == QLatin1String(writeType))
            graph.writes << it.key();
        else if (it->type == QLatin1String(newType))
            graph.news << it.key();
        else if (it->type == QLatin1String(selectType))
            graph.selects << it.key();
    }
    Errors errors;
    // A group of the workflow wins over an installed type of its id (spec 5.3), so what looks like a Canvas Region would be anything.
    for (const char *type : {regionType, writeType, newType, selectType})
        if (document.groups.contains(QLatin1String(type)))
            return invalid(QStringLiteral("This action has a group with the id of the built-in node %1.").arg(QLatin1String(type)),
                           QStringLiteral("Give the group another id."));
    if (graph.regions.isEmpty())
        return invalid(QStringLiteral("This action has no Canvas Region to read the selection."));
    if (!action.region.isEmpty()) {
        if (!graph.regions.contains(action.region))
            return invalid(QStringLiteral("This action's selection goes to %1, which is not a Canvas Region of the workflow.").arg(action.region));
        graph.region = action.region;
    } else if (graph.regions.size() > 1) {
        return invalid(QStringLiteral("This action has %1 Canvas Regions and does not say which one takes the selection.").arg(graph.regions.size()),
                       QStringLiteral("Name it in the action's `region`."));
    } else {
        graph.region = graph.regions.first();
    }
    const Node &region = document.graph.nodes.value(graph.region);
    for (const char *input : {"canvas", "revision", "x", "y", "width", "height"})
        if (region.inputs.value(QLatin1String(input)).kind() == InputValue::Kind::Link)
            errors << invalid(QStringLiteral("The %1 of %2 is linked to another node, so the selection cannot be put in.").arg(QLatin1String(input), graph.region));
    const QMap<QString, QString> grouped = insideGroups(document, {QLatin1String(writeType), QLatin1String(newType), QLatin1String(selectType)});
    if (!grouped.isEmpty())
        errors << invalid(QStringLiteral("This action's %1 is inside the group %2, where it could land on any canvas.")
                              .arg(grouped.firstKey() == QLatin1String(newType)      ? QStringLiteral("Canvas New")
                                   : grouped.firstKey() == QLatin1String(selectType) ? QStringLiteral("Canvas Select")
                                                                                     : QStringLiteral("Canvas Write"),
                                   grouped.first()),
                          QStringLiteral("Ungroup it: an action's Canvas Write, Canvas New and Canvas Select are at the top level."));
    else if (graph.writes.isEmpty() && graph.news.isEmpty() && graph.selects.isEmpty())
        errors << invalid(QStringLiteral("This action has no Canvas Write, Canvas New or Canvas Select, so nothing would land anywhere."));
    if (graph.makesSelection()) {
        if (graph.selects.size() > 1)
            errors << invalid(QStringLiteral("This action has %1 Canvas Selects; an action makes one selection.").arg(graph.selects.size()),
                              QStringLiteral("Join the masks with Combine Masks and keep one Canvas Select."));
        if (!graph.writes.isEmpty() || !graph.news.isEmpty())
            errors << invalid(QStringLiteral("This action both makes a selection and changes a canvas; it can do one of them."),
                              QStringLiteral("Make two actions: one that ends in Canvas Select, one that ends in Canvas Write or Canvas New."));
        if (action.selection == QLatin1String("bounds"))
            errors << invalid(QStringLiteral("This action makes a selection, so it cannot grow the canvas (its `selection` is bounds)."),
                              QStringLiteral("Use none, optional or required."));
    }
    for (const QString &each : graph.regions)
        if (each == graph.region || isBlank(document.graph.nodes.value(each).inputs.value(QStringLiteral("canvas"))))
            graph.sources << each;
    for (const QString &node : graph.sources + graph.writes + graph.news + graph.selects)
        if (!document.graph.nodes.value(node).frozen.isEmpty())
            errors << invalid(QStringLiteral("%1 is frozen, so it would answer with an old result, perhaps of another canvas.").arg(node),
                              QStringLiteral("Edit workflow and unfreeze it."));
    for (const ActionInput &input : action.inputs)
        for (const PortRef &target : input.targets)
            if (belongsToRun(graph, document, target))
                errors << invalid(QStringLiteral("The %1 goes to %2, which the canvas it runs on and its selection fill in.").arg(describe(input), target.toString()));
    // Every Write lands on the shown canvas: its canvas comes from the selection's Region, or from a Region that is left
    // blank (it gets the shown canvas too).
    for (const QString &write : graph.writes) {
        const InputValue canvas = document.graph.nodes.value(write).inputs.value(QStringLiteral("canvas"));
        const QString from = canvas.kind() == InputValue::Kind::Link ? canvas.from().node : QString();
        if (!graph.sources.contains(from))
            errors << invalid(QStringLiteral("This action writes to another canvas: %1 does not take its canvas from a Canvas Region of the shown canvas.").arg(write));
    }
    for (const QString &select : graph.selects) {
        const InputValue canvas = document.graph.nodes.value(select).inputs.value(QStringLiteral("canvas"));
        if (!graph.sources.contains(canvas.kind() == InputValue::Kind::Link ? canvas.from().node : QString()))
            errors << invalid(QStringLiteral("This action selects on another canvas: %1 does not take its canvas from a Canvas Region of the shown canvas.").arg(select));
    }
    errors << checkInputTargets(reader(), action.inputs, document, registry);
    if (const ActionInput *prompt = action.input(QStringLiteral("prompt")); prompt && graph.makesSelection()) {
        for (const PortRef &target : prompt->targets)
            if (!graph.words.contains(target.node))
                graph.words << target.node;
        graph.afterWords = readersOf(document, graph.words);
    }
    if (hasErrors(errors))
        return errors;
    return graph;
}

Result<Document> bindAction(const Document &document, const Action &action, const ActionGraph &graph, const ActionBinding &binding) {
    if (binding.canvas.trimmed().isEmpty() || binding.revision.trimmed().isEmpty())
        return invalid(QStringLiteral("There is no canvas to run the action on."), QStringLiteral("Open a canvas first."));
    if (!binding.rect && binding.selection.isEmpty() && action.selection == QLatin1String("required"))
        return invalid(QStringLiteral("Select an area first."), QStringLiteral("Draw a rectangle on the picture, or paint a selection with Quick Mask."));
    Document bound = document;
    Node &region = bound.graph.nodes[graph.region];
    // `none` (Upscale): the action takes the whole picture whatever is selected; the Region keeps its own rectangle, padding and scale.
    const bool wholePicture = action.selection == QLatin1String("none");
    if (!binding.layer.isEmpty()) // else the workflow's own Layer stays (an action may read one layer by design)
        setLiteral(region, QStringLiteral("layer"), binding.layer);
    if (binding.padding && !wholePicture)
        setLiteral(region, QStringLiteral("padding"), *binding.padding);
    if (binding.scale && !wholePicture)
        setLiteral(region, QStringLiteral("scale"), *binding.scale);
    for (const ActionInput &input : action.inputs) {
        QJsonValue value = binding.values.value(input.key(), QJsonValue::Undefined);
        if (input.role == QLatin1String("prompt") && (value.isUndefined() || value.toString().trimmed().isEmpty())) {
            if (!input.fallback.trimmed().isEmpty())
                value = input.fallback;
            else if (!input.optional && !value.isUndefined())
                return invalid(graph.makesSelection() ? QStringLiteral("Type what to select first.") : QStringLiteral("Type what to put in the selection first."),
                               QStringLiteral("This action needs a prompt."));
        }
        const Result<QJsonValue> resolved = resolveInputValue(reader(), input, value);
        if (!resolved)
            return resolved.errors();
        setInputValue(bound, input, resolved.value());
    }
    // Last, so nothing above can set them: the shown canvas and revision (a Region of a blank canvas reads the same picture), and the
    // selection.
    for (const QString &source : graph.sources) {
        Node &node = bound.graph.nodes[source];
        setLiteral(node, QStringLiteral("canvas"), binding.canvas);
        setLiteral(node, QStringLiteral("revision"), binding.revision);
    }
    if (binding.rect && !wholePicture) {
        setLiteral(region, QStringLiteral("x"), binding.rect->x);
        setLiteral(region, QStringLiteral("y"), binding.rect->y);
        setLiteral(region, QStringLiteral("width"), binding.rect->width);
        setLiteral(region, QStringLiteral("height"), binding.rect->height);
    }
    // A stored selection, or none: a rectangle never reads one the workflow happened to hold.
    if (!binding.selection.isEmpty() && !wholePicture)
        setLiteral(region, QStringLiteral("selection"), binding.selection);
    else
        region.inputs.remove(QStringLiteral("selection"));
    for (const QString &write : graph.writes) {
        Node &node = bound.graph.nodes[write];
        if (!binding.suffix.isEmpty())
            setLiteral(node, QStringLiteral("suffix"), binding.suffix);
        if (binding.hidden)
            setLiteral(node, QStringLiteral("visible"), false);
    }
    return bound;
}

} // namespace fugue::canvas
