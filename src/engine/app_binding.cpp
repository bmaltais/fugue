#include "engine/app_binding.h"

#include "engine/prompt_styles.h"

#include <QJsonArray>
#include <QPair>
#include <QSet>

#include <algorithm>

#include "engine/app_input.h"
#include "engine/node_type.h"
#include "engine/picture_identity.h"
#include "engine/registry.h"
#include "engine/stage_check.h"

namespace fugue::app {

namespace {

const BindingReader &reader() {
    static const BindingReader read{QStringLiteral("app"), QStringLiteral("app_invalid"), appRoles(),
                                    QStringLiteral("Edit the app's block, or the nodes it names."), 2};
    return read;
}

Error stale(const QString &message) {
    Error warning = makeError(QStringLiteral("app_stale"), message, QStringLiteral("Edit the app to bind it again."));
    warning.severity = Error::Severity::Warning;
    return warning;
}

} // namespace

const InputBinding *App::input(const QString &key) const {
    for (const InputBinding &in : inputs)
        if (in.key() == key)
            return &in;
    return nullptr;
}

QStringList App::outputNodes() const {
    QStringList nodes;
    for (const AppOutput &output : outputs)
        nodes << output.node;
    return nodes;
}

Result<App> parseApp(const QJsonValue &block) {
    if (!block.isObject())
        return reader().invalid(QStringLiteral("The workflow's `app` is not an object."));
    const QJsonObject object = block.toObject();
    App app;
    Errors errors;
    if (const QJsonValue format = object.value(QLatin1String("format")); !format.isUndefined()) {
        if (!format.isDouble() || format.toDouble() != double(format.toInt()) || format.toInt() < 1)
            return reader().invalid(QStringLiteral("The app's `format` is not a whole number from 1."));
        app.format = format.toInt();
    }
    if (app.format > appFormat)
        return makeError(QStringLiteral("unsupported_format_version"),
                         QStringLiteral("This app is of format %1, and this Fugue reads formats 1 to %2.").arg(app.format).arg(appFormat),
                         QStringLiteral("Needs a newer Fugue: update Fugue to use it."));
    const QString what = QStringLiteral("The app");
    app.title = reader().text(object, "title", errors, what).trimmed();
    if (app.title.isEmpty())
        errors << reader().invalid(QStringLiteral("The app has no title."));
    app.description = reader().text(object, "description", errors, what);
    if (object.contains(QLatin1String("defaultView"))) {
        app.defaultView = reader().text(object, "defaultView", errors, what);
        if (app.defaultView != QLatin1String("app") && app.defaultView != QLatin1String("graph"))
            errors << reader().invalid(QStringLiteral("The app's `defaultView` is \"%1\"; it is app or graph.").arg(app.defaultView));
    }
    app.inputs = reader().inputs(object.value(QLatin1String("inputs")), errors, app.format);
    const QJsonValue outputs = object.value(QLatin1String("outputs"));
    if (!outputs.isUndefined() && !outputs.isArray())
        errors << reader().invalid(QStringLiteral("The app's `outputs` is not a list."));
    QSet<QString> seen;
    const QJsonArray list = outputs.toArray();
    for (int i = 0; i < list.size(); ++i) {
        const QString at = QStringLiteral("The app's output %1").arg(i + 1);
        if (!list.at(i).isObject()) {
            errors << reader().invalid(at + QStringLiteral(" is not an object."));
            continue;
        }
        AppOutput output;
        output.node = reader().text(list.at(i).toObject(), "node", errors, at);
        output.label = reader().text(list.at(i).toObject(), "label", errors, at);
        if (output.node.isEmpty())
            errors << reader().invalid(at + QStringLiteral(" names no node."));
        else if (seen.contains(output.node))
            errors << reader().invalid(QStringLiteral("The app names its output %1 twice.").arg(output.node));
        seen.insert(output.node);
        app.outputs << output;
    }
    if (const QJsonValue compare = object.value(QLatin1String("compare")); !compare.isUndefined()) {
        if (!compare.isObject()) {
            errors << reader().invalid(QStringLiteral("The app's `compare` is not an object."));
        } else {
            const QJsonObject block = compare.toObject();
            const QString at = QStringLiteral("The app's `compare`");
            AppCompare place;
            place.input = reader().text(block, "input", errors, at);
            place.left = reader().text(block, "left", errors, at);
            place.top = reader().text(block, "top", errors, at);
            place.right = reader().text(block, "right", errors, at);
            place.bottom = reader().text(block, "bottom", errors, at);
            const InputBinding *picture = app.input(place.input);
            if (place.input.isEmpty())
                errors << reader().invalid(at + QStringLiteral(" names no `input`."));
            else if (!picture)
                errors << reader().invalid(QStringLiteral("The app's `compare` names the input %1, which the app does not have.").arg(place.input));
            else if (picture->role != QLatin1String("image"))
                errors << reader().invalid(QStringLiteral("The app's `compare` input %1 is not a picture (role image).").arg(place.input));
            for (const QString &side : {place.left, place.top, place.right, place.bottom})
                if (!side.isEmpty() && !app.input(side))
                    errors << reader().invalid(QStringLiteral("The app's `compare` names the input %1, which the app does not have.").arg(side));
            app.compare = place;
        }
    }
    if (hasErrors(errors))
        return errors;
    return app;
}

Result<std::optional<App>> appOf(const Document &document) {
    const QJsonValue block = document.extra.value(QLatin1String("app"));
    if (block.isUndefined())
        return std::optional<App>();
    const Result<App> app = parseApp(block);
    if (!app)
        return app.errors();
    return std::optional<App>(app.value());
}

QJsonObject toJson(const App &app) {
    const bool switches = std::any_of(app.inputs.cbegin(), app.inputs.cend(), [](const InputBinding &input) { return isSwitch(input); });
    QJsonObject o{{QStringLiteral("format"), switches ? std::max(app.format, 2) : app.format}, {QStringLiteral("title"), app.title}};
    if (!app.description.isEmpty())
        o.insert(QStringLiteral("description"), app.description);
    o.insert(QStringLiteral("defaultView"), app.defaultView);
    o.insert(QStringLiteral("inputs"), fugue::toJson(app.inputs));
    QJsonArray outputs;
    for (const AppOutput &output : app.outputs) {
        QJsonObject out{{QStringLiteral("node"), output.node}};
        if (!output.label.isEmpty())
            out.insert(QStringLiteral("label"), output.label);
        outputs.append(out);
    }
    o.insert(QStringLiteral("outputs"), outputs);
    if (app.compare) {
        QJsonObject place{{QStringLiteral("input"), app.compare->input}};
        const QPair<const char *, QString> sides[] = {{"left", app.compare->left}, {"top", app.compare->top},
                                                      {"right", app.compare->right}, {"bottom", app.compare->bottom}};
        for (const auto &side : sides)
            if (!side.second.isEmpty())
                place.insert(QLatin1String(side.first), side.second);
        o.insert(QStringLiteral("compare"), place);
    }
    return o;
}

void setApp(Document &document, const App &app) { document.extra.insert(QStringLiteral("app"), toJson(app)); }

void clearApp(Document &document) { document.extra.remove(QStringLiteral("app")); }

Errors pruneApp(App &app, const Document &document, const Registry &registry) {
    Errors warnings;
    for (const QString &line : pruneStaleTargets(app.inputs, document, registry))
        warnings << stale(line);
    for (auto output = app.outputs.begin(); output != app.outputs.end();) {
        if (document.graph.nodes.contains(output->node)) {
            ++output;
            continue;
        }
        warnings << stale(QStringLiteral("The app's output %1 is gone: the workflow has no node %1.").arg(output->node));
        output = app.outputs.erase(output);
    }
    if (app.compare) {
        // Compare names inputs by key: one that is gone leaves the picture unplaced, so the whole `compare` goes with it.
        QStringList names{app.compare->input, app.compare->left, app.compare->top, app.compare->right, app.compare->bottom};
        names.removeAll(QString());
        for (const QString &name : std::as_const(names))
            if (!app.input(name)) {
                warnings << stale(QStringLiteral("The app's compare is dropped: the app has no input %1.").arg(name));
                app.compare.reset();
                break;
            }
    }
    return warnings;
}

AppCheck checkAppIn(const App &app, const Document &document, const Registry &registry) {
    AppCheck check;
    Errors errors = checkInputTargets(reader(), app.inputs, document, registry);
    if (app.outputs.isEmpty())
        errors << reader().invalid(QStringLiteral("The app has no output: nothing would be shown."),
                                   QStringLiteral("Name a Save or Preview node in the app's `outputs`."));
    for (const AppOutput &output : app.outputs) {
        const auto node = document.graph.nodes.constFind(output.node);
        if (node == document.graph.nodes.constEnd()) {
            errors << reader().invalid(QStringLiteral("The app's output %1 is not a node of the workflow.").arg(output.node));
            continue;
        }
        const NodeType *type = registry.nodeTypeFor(node->type, node->version.major);
        if (type && !type->sink)
            errors << reader().invalid(QStringLiteral("The app's output %1 is a %2 node, which is not a Save or Preview sink.")
                                           .arg(output.node, type->name));
        for (const InputBinding &input : app.inputs)
            if (isSwitch(input) && input.bypass.contains(output.node))
                errors << reader().invalid(QStringLiteral("The %1 bypasses %2, which is an output of the app: with the switch off nothing would be shown.").arg(describe(input), output.node),
                                           QStringLiteral("List only the nodes of the stage, not the Save or Preview that shows its result."));
    }
    // What a block too old to hold a switch ignores (a `bypass` list, an `off` key) is said, with the format that would make it one.
    errors << ignoredWarnings(reader(), app.inputs, app.format);
    // What turning a switch off does to the rest of the graph (engine/stage_check.h): only for a block whose targets and nodes all exist.
    if (!hasErrors(errors)) {
        const QList<SwitchReport> reports = checkSwitches(reader(), app.inputs, document, registry);
        errors << switchErrors(reports);
        for (const SwitchReport &report : reports)
            check.switchOff.insert(report.key, report.off);
    }
    check.errors = errors;
    return check;
}

Errors checkApp(const App &app, const Document &document, const Registry &registry) { return checkAppIn(app, document, registry).errors; }

QList<SwitchReport> switchReports(const App &app, const Document &document, const Registry &registry) {
    return checkSwitches(reader(), app.inputs, document, registry);
}

namespace {

QString literalText(const Document &document, const QString &node, const QString &port) {
    const InputValue value = document.graph.nodes.value(node).inputs.value(port);
    return value.kind() == InputValue::Kind::Literal ? value.literal().toString() : QString();
}

// A style node whose `style` or `use` a form changed: the boxes the form gave no value follow, as a pick on the node's card does.
void followStyles(const Document &document, Document &bound, const App &app, const QMap<QString, QJsonValue> &values) {
    QStringList nodes;
    for (const InputBinding &input : app.inputs)
        for (const PortRef &to : input.targets)
            if ((to.port == QLatin1String("style") || to.port == QLatin1String("use")) && !nodes.contains(to.node)
                && isStyleNode(document.graph.nodes.value(to.node).type))
                nodes << to.node;
    std::optional<PromptStyles> styles;
    for (const QString &node : std::as_const(nodes)) {
        const QString id = literalText(bound, node, QStringLiteral("style"));
        const bool picked = id != literalText(document, node, QStringLiteral("style"));
        const StyleUse from = styleUseOf(literalText(document, node, QStringLiteral("use")));
        const StyleUse use = styleUseOf(literalText(bound, node, QStringLiteral("use")));
        if (!picked && use == from)
            continue;
        if (!styles)
            styles = PromptStyles::load();
        const PromptStyle *style = styles->find(id);
        if (!style)
            continue;
        const auto write = [&](const QString &port, const QString &text) {
            const bool given = std::any_of(app.inputs.cbegin(), app.inputs.cend(), [&](const InputBinding &input) {
                return values.contains(input.key()) && std::any_of(input.targets.cbegin(), input.targets.cend(), [&](const PortRef &to) {
                           return to.node == node && to.port == port;
                       });
            });
            Node &target = bound.graph.nodes[node];
            if (!given && target.inputs.value(port).kind() != InputValue::Kind::Link)
                target.inputs.insert(port, InputValue::literal(text));
        };
        const QString description = QStringLiteral("description");
        if (picked) {
            write(description, styleText(*style, use));
            write(QStringLiteral("keep"), style->keep);
            write(QStringLiteral("negative"), style->negative);
        } else if (const auto swapped = swappedStyleText(*style, literalText(document, node, description), from, use)) {
            write(description, *swapped);
        }
    }
}

} // namespace

Result<Document> bindApp(const Document &document, const App &app, const QMap<QString, QJsonValue> &values) {
    Document bound = document;
    // The nodes the run takes out and puts back: an optional picture's branch (left empty it is out, filled it is back in, whatever the file
    // held, #484) and the stages the form switched. Set once, by the one function the stage check uses too.
    bindModes(bound, app.inputs, values);
    for (const InputBinding &input : app.inputs) {
        // An optional picture left empty (nothing given and no default, or an empty one given) has no value to put in its targets.
        if (isOptionalPicture(input) && isBlank(values.contains(input.key()) ? values.value(input.key()) : input.defaultValue))
            continue;
        QJsonValue given = values.value(input.key(), QJsonValue::Undefined);
        // A switch's value is on or off, whichever words gave it, and its targets (a Switch's condition) take the same.
        if (isSwitch(input))
            given = switchIsOn(input, document, given);
        const Result<QJsonValue> resolved = resolveInputValue(reader(), input, given);
        if (!resolved)
            return resolved.errors();
        setInputValue(bound, input, resolved.value());
        // A camera or a frame on the form is the one the person sees, whichever picture comes, also in a field left as the workflow has it.
        for (const PortRef &target : input.targets)
            if (const auto node = bound.graph.nodes.find(target.node);
                node != bound.graph.nodes.end() && pictureBoundInputs(node->type).contains(target.port))
                node->inputs.remove(QStringLiteral("source"));
    }
    followStyles(document, bound, app, values);
    return bound;
}

} // namespace fugue::app
