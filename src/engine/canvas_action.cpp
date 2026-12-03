#include "engine/canvas_action.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QPair>
#include <QSet>

#include <algorithm>

#include "engine/node_type.h"
#include "engine/registry.h"
#include "engine/stage_check.h"

namespace fugue::canvas {

namespace {

const BindingReader &reader() {
    static const BindingReader read{QStringLiteral("action"), QStringLiteral("action_invalid"), actionRoles(),
                                    QStringLiteral("Edit workflow to fix the action's block, or the nodes it names."), 3};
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

constexpr int kWriteDefaultBlend = 16; // Canvas Write's Blend when a workflow gives none (its manifest)

bool linksTo(const InputValue &value, const PortRef &output) {
    if (value.kind() == InputValue::Kind::Link)
        return value.from() == output;
    if (value.kind() == InputValue::Kind::List) {
        const QList<InputValue> items = value.items();
        return std::any_of(items.cbegin(), items.cend(), [&](const InputValue &item) { return linksTo(item, output); });
    }
    return false;
}

// The room the Region of an action that does not read its picture keeps for the blend (#882): the largest Blend of the Writes that take its
// stitch (Canvas Write's default where a Write gives none), or nothing when one is linked and so not known before the run, or when no Write
// takes the stitch straight from the Region (one through another node may still blend).
std::optional<int> blendOfWrites(const Document &document, const ActionGraph &graph) {
    const PortRef stitch{graph.region, QStringLiteral("stitch")};
    std::optional<int> widest;
    for (const QString &write : graph.writes) {
        const Node &node = document.graph.nodes[write];
        if (!linksTo(node.inputs.value(QStringLiteral("stitch")), stitch))
            continue;
        widest = widest.value_or(0);
        const auto blend = node.inputs.constFind(QStringLiteral("blend"));
        if (blend == node.inputs.cend()) {
            widest = std::max(*widest, kWriteDefaultBlend);
            continue;
        }
        if (blend->kind() != InputValue::Kind::Literal)
            return std::nullopt;
        widest = std::max(*widest, blend->literal().toInt());
    }
    return widest;
}

// The click's roles (#238): `include_points` and `include_box` together (a click gives points, a drag gives a box) of a select action that does
// not take words, going to the `include` and the `box` of one top-level Points in Region whose stitch is the selection's Region's. Found by
// role, never by key: a plain input that happens to be named like a role is a plain input. Sets `graph.points` when they do.
void checkClick(const Action &action, const Document &document, ActionGraph &graph, Errors &errors) {
    const ActionInput *include = nullptr, *box = nullptr;
    for (const ActionInput &input : action.inputs) {
        if (!isClickRole(input.role))
            continue;
        const ActionInput *&found = input.role == QLatin1String("include_points") ? include : box;
        if (found)
            errors << invalid(QStringLiteral("The %1 role is given twice.").arg(input.role));
        found = &input;
    }
    if (!include && !box)
        return;
    if (!graph.makesSelection())
        errors << invalid(QStringLiteral("The click's roles are for an action that makes a selection: this one has no Canvas Select."),
                          QStringLiteral("Remove them, or end the action in Canvas Select."));
    if (bool(include) != bool(box)) {
        errors << invalid(QStringLiteral("An action that takes a click has both include_points and include_box: a click gives points, a drag gives a box."));
        return;
    }
    if (action.input(QStringLiteral("prompt")))
        errors << invalid(QStringLiteral("An action takes words or a click, not both."), QStringLiteral("Remove the prompt role, or the click's roles."));
    QString node;
    const auto toward = [&](const ActionInput *input, const QString &port) {
        if (input->targets.size() != 1) {
            errors << invalid(QStringLiteral("The %1 role goes to exactly one input: the %2 of a Points in Region node.").arg(input->role, port));
            return false;
        }
        const PortRef &target = input->targets.first();
        const auto found = document.graph.nodes.constFind(target.node);
        if (found == document.graph.nodes.cend() || found->type != QLatin1String(pointsType) || target.port != port) {
            errors << invalid(QStringLiteral("The %1 role goes to %2, which is not the %3 of a Points in Region node (%4) of the workflow.").arg(input->role, target.toString(), port, QLatin1String(pointsType)));
            return false;
        }
        if (!node.isEmpty() && node != target.node) {
            errors << invalid(QStringLiteral("The click's roles go to different Points in Region nodes (%1 and %2).").arg(node, target.node));
            return false;
        }
        node = target.node;
        return true;
    };
    if (!toward(include, QStringLiteral("include")) || !toward(box, QStringLiteral("box")))
        return;
    const InputValue stitch = document.graph.nodes.value(node).inputs.value(QStringLiteral("stitch"));
    if (stitch.kind() != InputValue::Kind::Link || stitch.from().node != graph.region || stitch.from().port != QLatin1String("stitch")) {
        errors << invalid(QStringLiteral("The stitch of %1 does not come from the stitch of %2, the Canvas Region that reads the selection, so its points would be in another picture.").arg(node, graph.region),
                          QStringLiteral("Link %1's stitch from %2's stitch.").arg(node, graph.region));
        return;
    }
    graph.points = node;
}

void setLiteral(Node &node, const QString &input, const QJsonValue &value) { node.inputs.insert(input, InputValue::fromJson(value)); }

} // namespace

namespace {

Error refusedPoints(const QString &message, const QString &hint = {}) { return makeError(QStringLiteral("act_refused"), message, hint); }

QString textOf(const QList<QPoint> &points) {
    QStringList lines;
    for (const QPoint &point : points)
        lines << QStringLiteral("%1 %2").arg(point.x()).arg(point.y());
    return lines.join(QLatin1Char('\n'));
}

} // namespace

Result<PointPrompt> PointPrompt::make(const QList<QPoint> &include, const std::optional<BoxCorners> &box, QSize canvas) {
    if (include.isEmpty() && !box)
        return refusedPoints(QCoreApplication::translate("CanvasActions", "Click an object on the picture first."), QStringLiteral("Give --point x,y, or --box x1,y1,x2,y2."));
    if (include.size() > most)
        return refusedPoints(QCoreApplication::translate("CanvasActions", "At most %1 points can be given.").arg(most));
    QSet<quint64> seen;
    for (const QPoint &point : include) {
        if (point.x() < 0 || point.y() < 0 || point.x() >= canvas.width() || point.y() >= canvas.height())
            return refusedPoints(QCoreApplication::translate("CanvasActions", "The point %1,%2 is outside the canvas (%3 x %4).")
                                     .arg(point.x()).arg(point.y()).arg(canvas.width()).arg(canvas.height()));
        if (seen.contains((quint64(point.x()) << 32) | quint64(point.y())))
            return refusedPoints(QCoreApplication::translate("CanvasActions", "The point %1,%2 is given twice.").arg(point.x()).arg(point.y()));
        seen.insert((quint64(point.x()) << 32) | quint64(point.y()));
    }
    PointPrompt prompt;
    if (box) {
        const int left = std::min(box->first.x(), box->second.x()), right = std::max(box->first.x(), box->second.x());
        const int top = std::min(box->first.y(), box->second.y()), bottom = std::max(box->first.y(), box->second.y());
        if (left == right || top == bottom)
            return refusedPoints(QCoreApplication::translate("CanvasActions", "The box has no area: its two corners share an x or a y."));
        // A drag may run past the canvas: what overlaps it is kept; a box that misses it, or only touches its edge, is no box.
        const int x1 = std::max(left, 0), y1 = std::max(top, 0), x2 = std::min(right, canvas.width()), y2 = std::min(bottom, canvas.height());
        if (x1 >= x2 || y1 >= y2)
            return refusedPoints(QCoreApplication::translate("CanvasActions", "The box %1,%2,%3,%4 is outside the canvas (%5 x %6).")
                                     .arg(left).arg(top).arg(right).arg(bottom).arg(canvas.width()).arg(canvas.height()));
        prompt.m_box = QRect(x1, y1, x2 - x1, y2 - y1);
    }
    prompt.m_include = include;
    return prompt;
}

QString PointPrompt::includeText() const { return textOf(m_include); }
QString PointPrompt::boxText() const {
    return m_box ? QStringLiteral("%1 %2 %3 %4").arg(m_box->x()).arg(m_box->y()).arg(m_box->x() + m_box->width()).arg(m_box->y() + m_box->height()) : QString();
}

const QStringList &actionRoles() {
    static const QStringList roles = sharedRoles() + QStringList{QStringLiteral("include_points"), QStringLiteral("include_box")};
    return roles;
}

bool isClickRole(const QString &role) {
    return role == QLatin1String("include_points") || role == QLatin1String("include_box");
}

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
                         QStringLiteral("This action is of format %1, and this Fugue reads formats 1 to %2.").arg(action.format).arg(actionFormat),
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
    // A switch is of format 3, not 2: a Fugue that reads format 2 (the click roles) would read it as a plain input and run the stage whatever the
    // switch says, and the reader leaves a `bypass` list of an older block ignored, as that Fugue does (checkAction says so).
    action.inputs = reader().inputs(object.value(QLatin1String("inputs")), errors, action.format);
    for (const ActionInput &input : action.inputs) {
        if (!isClickRole(input.role))
            continue;
        // A click's role is of format 2: an older Fugue stops at the format, this one says which input needs it.
        if (action.format < 2)
            errors << invalid(QStringLiteral("The %1 is of format 1, and the %2 needs format 2.").arg(QStringLiteral("action"), describe(input)),
                              QStringLiteral("Write \"format\": 2 in the action's block."));
        if (!input.name.isEmpty())
            errors << invalid(QStringLiteral("The %1 role takes no name (\"%2\"): the run fills it in.").arg(input.role, input.name), QStringLiteral("Remove the name."));
    }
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
    // The click's node is the run's too, every port of it: no plain input, no --set and no node of the file puts anything there.
    if (target.node == graph.points)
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

namespace {

// The nodes the run itself uses, by what they do: the Region (the shown canvas and the selection go in), Write, New, Select and Points in Region.
// A stage must neither list one nor leave one without an input it had.
const QList<QPair<QString, QString>> &ownKinds() {
    static const QList<QPair<QString, QString>> kinds{{QLatin1String(regionType), QStringLiteral("a Canvas Region, where the shown canvas and the selection go in")},
                                                      {QLatin1String(writeType), QStringLiteral("a Canvas Write, which puts the result on the canvas")},
                                                      {QLatin1String(newType), QStringLiteral("a Canvas New, which makes the new canvas")},
                                                      {QLatin1String(selectType), QStringLiteral("a Canvas Select, which stores the selection")},
                                                      {QLatin1String(pointsType), QStringLiteral("a Points in Region, which maps the click into the picture")}};
    return kinds;
}

} // namespace

QList<SwitchReport> switchReports(const Action &action, const Document &document, const Registry &registry) {
    QStringList own;
    for (auto node = document.graph.nodes.cbegin(); node != document.graph.nodes.cend(); ++node)
        for (const auto &kind : ownKinds())
            if (node->type == kind.first)
                own << node.key();
    // A switch that lists one of the run's own nodes is refused in words and left out of the check; the others are checked as they are.
    QMap<QString, SwitchReport> refused;
    QList<ActionInput> sound;
    for (const ActionInput &input : action.inputs) {
        if (isSwitch(input))
            for (const QString &id : input.bypass) {
                const auto node = document.graph.nodes.constFind(id);
                if (node == document.graph.nodes.cend())
                    continue; // not a node: checkInputTargets-style checks say so elsewhere
                for (const auto &kind : ownKinds())
                    if (node->type == kind.first) {
                        SwitchReport &report = refused[input.key()];
                        report.key = input.key();
                        report.errors << invalid(QStringLiteral("The %1 bypasses %2, %3: the run itself needs it, so it cannot be part of a stage that is turned off.")
                                                     .arg(describe(input), id, kind.second),
                                                 QStringLiteral("List only the nodes of the stage, not the nodes the action runs with."));
                    }
            }
        if (!refused.contains(input.key()))
            sound << input;
    }
    QList<SwitchReport> checked = checkSwitches(reader(), sound, document, registry, own);
    QList<SwitchReport> reports;
    auto next = checked.begin();
    for (const ActionInput &input : action.inputs)
        if (isSwitch(input))
            reports << (refused.contains(input.key()) ? refused.value(input.key()) : *next++);
    return reports;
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
    for (const char *type : {regionType, writeType, newType, selectType, pointsType})
        if (document.groups.contains(QLatin1String(type)))
            return invalid(QStringLiteral("This action has a group with the id of the built-in node %1.").arg(QLatin1String(type)),
                           QStringLiteral("Give the group another id."));
    // An action that only makes new canvases and takes no selection (Create) reads nothing of the shown canvas, so it needs no Region.
    const bool readsNothing = graph.regions.isEmpty() && !graph.news.isEmpty() && graph.writes.isEmpty() && graph.selects.isEmpty()
                              && action.selection == QLatin1String("none") && action.region.isEmpty();
    if (graph.regions.isEmpty() && !readsNothing)
        return invalid(QStringLiteral("This action has no Canvas Region to read the selection."),
                       QStringLiteral("Only an action that makes new canvases from nothing (selection none, a Canvas New and no Canvas Write) goes without one."));
    if (!readsNothing) {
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
    }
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
    checkClick(action, document, graph, errors);
    for (const QString &node : graph.sources + graph.writes + graph.news + graph.selects + QStringList{graph.points})
        if (!node.isEmpty() && !document.graph.nodes.value(node).frozen.isEmpty())
            errors << invalid(QStringLiteral("%1 is frozen, so it would answer with an old result, perhaps of another canvas.").arg(node),
                              QStringLiteral("Edit workflow and unfreeze it."));
    // A bypassed or muted Points in Region gives each output its first input of the same type: the click in the canvas's pixels, not the Region's.
    if (!graph.points.isEmpty() && document.graph.nodes.value(graph.points).mode != NodeMode::Normal)
        errors << invalid(QStringLiteral("%1 is not running (%2), so the click would not be mapped into the Region's picture.").arg(graph.points, nodeModeName(document.graph.nodes.value(graph.points).mode)),
                          QStringLiteral("Edit workflow and turn it on."));
    for (const ActionInput &input : action.inputs)
        for (const PortRef &target : input.targets)
            if (!isClickRole(input.role) && belongsToRun(graph, document, target))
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
    // A `bypass` list of a block too old to hold a switch is ignored, as it was before switches: said, with the format that would make it one.
    Errors warnings;
    for (const ActionInput &input : action.inputs)
        if (input.switchIgnored) {
            Error warning = invalid(QStringLiteral("The %1 has a `bypass` list, which a block of format %2 ignores: a switch needs format %3.").arg(describe(input)).arg(action.format).arg(reader().switchFormat),
                                    QStringLiteral("Write \"format\": %1 in the action's block to make it a switch.").arg(reader().switchFormat));
            warning.severity = Error::Severity::Warning;
            warnings << warning;
        }
    // What turning a switch off does to the rest of the graph (engine/stage_check.h): only for a block whose nodes and targets all exist.
    if (!hasErrors(errors)) {
        const QList<SwitchReport> reports = switchReports(action, document, registry);
        errors << switchErrors(reports);
        for (const SwitchReport &report : reports)
            graph.switchOff.insert(report.key, report.off);
    }
    errors << warnings;
    if (hasErrors(errors))
        return errors;
    return Result<ActionGraph>(graph, errors);
}

bool readsTheArea(const Document &document, const QString &region) {
    const PortRef image{region, QStringLiteral("image")};
    for (const Node &node : document.graph.nodes)
        for (const InputValue &value : node.inputs)
            if (linksTo(value, image))
                return true;
    return false;
}

void fitRegionRoom(Document &document, const ActionGraph &graph) {
    if (graph.region.isEmpty() || !document.graph.nodes.contains(graph.region) || readsTheArea(document, graph.region))
        return;
    if (const std::optional<int> blend = blendOfWrites(document, graph))
        setLiteral(document.graph.nodes[graph.region], QStringLiteral("blend_room"), *blend);
}

Result<Document> bindAction(const Document &document, const Action &action, const ActionGraph &graph, const ActionBinding &binding) {
    if (binding.canvas.trimmed().isEmpty() || binding.revision.trimmed().isEmpty())
        return invalid(QStringLiteral("There is no canvas to run the action on."), QStringLiteral("Open a canvas first."));
    if (!binding.rect && binding.selection.isEmpty() && action.selection == QLatin1String("required"))
        return invalid(QStringLiteral("Select an area first."), QStringLiteral("Draw a rectangle on the picture, or paint a selection with Quick Mask."));
    Document bound = document;
    // An action that reads nothing of the canvas (Create) has no Region: there is nothing to put in it.
    Node *const regionNode = graph.region.isEmpty() ? nullptr : &bound.graph.nodes[graph.region];
    // `none` (Upscale): the action takes the whole picture whatever is selected; the Region keeps its own rectangle, padding and scale.
    const bool wholePicture = action.selection == QLatin1String("none");
    if (regionNode) {
        if (!binding.layer.isEmpty()) // else the workflow's own Layer stays (an action may read one layer by design)
            setLiteral(*regionNode, QStringLiteral("layer"), binding.layer);
        if (binding.padding && !wholePicture)
            setLiteral(*regionNode, QStringLiteral("padding"), *binding.padding);
        if (binding.scale && !wholePicture)
            setLiteral(*regionNode, QStringLiteral("scale"), *binding.scale);
    }
    // The stages the bar switched off are bypassed in the copy and the others put back, as an app's form does (engine/input_binding.h).
    BypassModes modes;
    addSwitches(modes, action.inputs, document, binding.values);
    setBypass(bound, modes);
    for (const ActionInput &input : action.inputs) {
        if (isClickRole(input.role))
            continue; // the click's, put in last
        QJsonValue value = binding.values.value(input.key(), QJsonValue::Undefined);
        if (isSwitch(input))
            value = switchIsOn(input, document, value); // its targets (a Switch's condition) take on or off too
        if (input.role == QLatin1String("prompt") && (value.isUndefined() || value.toString().trimmed().isEmpty())) {
            if (!input.fallback.trimmed().isEmpty() && !input.fallbackTargets.isEmpty()) {
                // The whole instruction goes where the fallback says (a wrapper's own text, not its placeholder); the input's own targets keep the workflow's value.
                setFallbackValue(bound, input, input.fallback);
                continue;
            }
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
    if (regionNode) {
        if (binding.rect && !wholePicture) {
            setLiteral(*regionNode, QStringLiteral("x"), binding.rect->x);
            setLiteral(*regionNode, QStringLiteral("y"), binding.rect->y);
            setLiteral(*regionNode, QStringLiteral("width"), binding.rect->width);
            setLiteral(*regionNode, QStringLiteral("height"), binding.rect->height);
        }
        // A stored selection, or none: a rectangle never reads one the workflow happened to hold.
        if (!binding.selection.isEmpty() && !wholePicture)
            setLiteral(*regionNode, QStringLiteral("selection"), binding.selection);
        else
            regionNode->inputs.remove(QStringLiteral("selection"));
        fitRegionRoom(bound, graph);
    }
    if (graph.takesClick()) {
        if (!binding.points)
            return invalid(QCoreApplication::translate("CanvasActions", "Click an object on the picture first."), QStringLiteral("Give --point x,y, or --box x1,y1,x2,y2."));
        // All three, always: what the click did not give is empty, so nothing the file held there (an old exclude list, a box) stays.
        Node &node = bound.graph.nodes[graph.points];
        setLiteral(node, QStringLiteral("include"), binding.points->includeText());
        setLiteral(node, QStringLiteral("exclude"), QString());
        setLiteral(node, QStringLiteral("box"), binding.points->boxText());
    }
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
