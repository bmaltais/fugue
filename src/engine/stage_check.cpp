#include "engine/stage_check.h"

#include <QSet>

#include "engine/compiler.h"
#include "engine/node_type.h"
#include "engine/registry.h"

namespace fugue {

namespace {

// The workflow as a run would have it with each switch of `inputs` on or off: its targets take true or false, and its nodes are bypassed or put back.
Document withSwitches(const Document &document, const QList<InputBinding> &inputs, const QString &offKey) {
    Document copy = document;
    QMap<QString, QJsonValue> values;
    for (const InputBinding &input : inputs)
        if (isSwitch(input)) {
            const bool on = input.key() != offKey;
            values.insert(input.key(), on);
            if (!input.targets.isEmpty())
                setInputValue(copy, input, on);
        }
    BypassModes modes;
    addSwitches(modes, inputs, document, values);
    setBypass(copy, modes);
    return copy;
}

// "Save Image (save)": what a person knows the node as, and its id.
QString named(const Document &document, const Registry &registry, const QString &path) {
    const QString top = path.section(QLatin1Char('/'), 0, 0);
    const auto node = document.graph.nodes.constFind(top);
    if (node == document.graph.nodes.constEnd())
        return path;
    const NodeType *type = registry.nodeTypeFor(node->type, node->version.major);
    const QString name = type ? type->name : (document.group(node->type) ? document.group(node->type)->name : node->type);
    return QStringLiteral("%1 (%2)").arg(name, path);
}

QString sentence(QString text) {
    if (!text.isEmpty() && !text.endsWith(QLatin1Char('.')))
        text += QLatin1Char('.');
    return text;
}

struct Stage {
    QSet<QString> listed;
    bool contains(const QString &path) const { return listed.contains(path.section(QLatin1Char('/'), 0, 0)); }
};

// Whether a lazy input the stage's removal emptied is one its node asks for: a Switch asks for the side its condition chooses, any other
// node for every lazy input (the default of NodeKernel::lazyInputs). A condition that is not a literal in the compiled node is not known.
bool asks(const CompiledNode &node, const QString &input) {
    if (node.type != QLatin1String("fugue/switch"))
        return true;
    const InputValue condition = node.inputs.value(QStringLiteral("condition"));
    if (condition.kind() != InputValue::Kind::Literal || !condition.literal().isBool())
        return false;
    return input == (condition.literal().toBool() ? QStringLiteral("on_true") : QStringLiteral("on_false"));
}

// What the readers of the stage get instead, in words.
QString composed(const Document &document, const Registry &registry, const Stage &stage, const CompiledGraph &on, const CompiledGraph &off) {
    QStringList lines;
    for (auto reader = on.nodes.constBegin(); reader != on.nodes.constEnd(); ++reader) {
        if (stage.contains(reader.key()) || !off.nodes.contains(reader.key()))
            continue;
        const QList<CompiledLink> after = off.nodes.value(reader.key()).links();
        for (const CompiledLink &link : reader->links()) {
            if (!stage.contains(link.from.node))
                continue;
            const auto now = std::find_if(after.cbegin(), after.cend(), [&](const CompiledLink &other) { return other.input == link.input && other.item == link.item; });
            lines << (now != after.cend() ? QStringLiteral("%1 takes %2 instead").arg(named(document, registry, reader.key()), named(document, registry, now->from.node))
                                          : QStringLiteral("%1 gets nothing on %2").arg(named(document, registry, reader.key()), link.input));
        }
    }
    lines.removeDuplicates();
    if (lines.isEmpty())
        return {};
    if (lines.size() > 3)
        lines = lines.mid(0, 3) << QStringLiteral("...");
    return sentence(QStringLiteral("Off: ") + lines.join(QStringLiteral("; ")));
}

} // namespace

QList<SwitchReport> checkSwitches(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry) {
    QList<SwitchReport> reports;
    CompileOptions options;
    options.allowUnsetInputs = true; // an app's pictures and prompts are given by the run
    const Document onDocument = withSwitches(document, inputs, QString());
    const Compilation on = compile(onDocument, registry, options);
    for (const InputBinding &input : inputs) {
        if (!isSwitch(input))
            continue;
        SwitchReport report;
        report.key = input.key();
        report.off = input.off.trimmed().isEmpty() ? QString() : QStringLiteral("Off: ") + sentence(input.off.trimmed());
        if (!on.ok()) {
            reports << report; // the graph has its own errors: the compile says so
            continue;
        }
        const Document offDocument = withSwitches(document, inputs, input.key());
        const Compilation off = compile(offDocument, registry, options);
        const QString who = describe(input);
        Stage stage;
        for (const QString &id : input.bypass)
            stage.listed.insert(id);
        if (!off.ok()) {
            QSet<QString> already;
            for (const Error &error : on.problems())
                already.insert(error.message);
            for (const Error &error : off.problems())
                if (error.severity == Error::Severity::Error && !already.contains(error.message))
                    report.errors << reader.invalid(QStringLiteral("The %1 cannot be turned off: without its stage the workflow does not compile (%2)").arg(who, sentence(error.message)),
                                                    QStringLiteral("List the nodes whose absence leaves an input the wrong type, or end the stage in a Switch."));
            reports << report;
            continue;
        }
        // Starved: a node outside the stage the off copy skips and the on copy ran, because an input it needs is empty.
        QStringList starved;
        for (auto skipped = off->skipped.constBegin(); skipped != off->skipped.constEnd(); ++skipped)
            if ((skipped.value() == QLatin1String("upstream_empty") || skipped.value() == QLatin1String("upstream_muted")) && !on->skipped.contains(skipped.key()) &&
                !stage.contains(skipped.key()))
                starved << skipped.key();
        // Name the readers of the stage itself; what follows them is skipped for the same reason and says nothing more.
        QStringList direct;
        for (const QString &path : std::as_const(starved))
            for (const CompiledLink &link : on->nodes.value(path).links())
                if (stage.contains(link.from.node)) {
                    direct << path;
                    report.errors << reader.invalid(
                        QStringLiteral("The %1 cannot be turned off: %2 would get nothing on its input \"%3\", because the bypassed %4 has no input of that type to pass on.")
                            .arg(who, named(document, registry, path), link.input, named(document, registry, link.from.node)),
                        QStringLiteral("Put a Switch after the stage so that its other side feeds %1 when the switch is off (give the Switch's condition to this input's targets), or list the nodes that make that input too.")
                            .arg(named(document, registry, path)));
                    break;
                }
        if (direct.isEmpty() && !starved.isEmpty())
            report.errors << reader.invalid(QStringLiteral("The %1 cannot be turned off: %2 would not run, because what it needs is empty without the stage.")
                                                .arg(who, named(document, registry, starved.first())),
                                            QStringLiteral("End the stage in a Switch, or list the nodes that make that input too."));
        // Lazy: a node outside the stage that asks for a side the stage no longer feeds.
        for (auto node = off->nodes.constBegin(); node != off->nodes.constEnd(); ++node) {
            if (stage.contains(node.key()))
                continue;
            const QMap<QString, QString> before = on->nodes.value(node.key()).lazyDropped;
            for (auto drop = node->lazyDropped.constBegin(); drop != node->lazyDropped.constEnd(); ++drop)
                if (!before.contains(drop.key()) && asks(*node, drop.key()))
                    report.errors << reader.invalid(
                        QStringLiteral("The %1 cannot be turned off: %2 would ask for its input \"%3\", which the stage no longer feeds.")
                            .arg(who, named(document, registry, node.key()), drop.key()),
                        QStringLiteral("Give the Switch's condition to this input's targets, so it chooses the side that skips the stage when the switch is off."));
        }
        if (report.off.isEmpty() && report.errors.isEmpty())
            report.off = composed(document, registry, stage, *on, *off);
        reports << report;
    }
    return reports;
}

Errors switchErrors(const QList<SwitchReport> &reports) {
    Errors errors;
    for (const SwitchReport &report : reports)
        errors << report.errors;
    return errors;
}

} // namespace fugue
