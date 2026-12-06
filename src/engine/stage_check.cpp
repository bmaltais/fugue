#include "engine/stage_check.h"

#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QPair>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <functional>
#include <optional>

#include "engine/canonical.h"
#include "engine/compiler.h"
#include "engine/node_type.h"
#include "engine/registry.h"

namespace fugue {

namespace {

// The workflow as a run would have it with the switches named in `offKeys` off and the others on (their targets take true or false), and every
// optional picture filled (a stand-in file) or, when `emptied`, left empty. The modes come from bindModes, the function bindApp and bindAction
// set theirs with, so what is checked is the copy a run gets: a picture the file saved as bypassed is Normal when it is filled.
Document withScenario(const Document &document, const QList<InputBinding> &inputs, const QSet<QString> &offKeys, bool emptied) {
    Document copy = document;
    QMap<QString, QJsonValue> values;
    for (const InputBinding &input : inputs) {
        if (isSwitch(input)) {
            const bool on = !offKeys.contains(input.key());
            values.insert(input.key(), on);
            if (!input.targets.isEmpty())
                setInputValue(copy, input, on);
        } else if (isOptionalPicture(input)) {
            values.insert(input.key(), emptied ? QJsonValue(QString()) : QJsonValue(QStringLiteral("picture.png")));
        }
    }
    bindModes(copy, inputs, values);
    return copy;
}

// A set of switches turned off (indexes into the block's switches, ascending), with or without the optional pictures left empty.
struct Scenario {
    QList<int> off;
    bool emptied = false;
};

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

// Whether a lazy input the stage's removal emptied is one its node asks for, from the node's own lazy logic (NodeKernel::lazyInputs):
//   - fugue/switch asks for the side its condition chooses; a condition that is not a literal in the compiled node (it is linked to another node)
//     is not known, so either side may be asked: the check does not pass what it cannot judge;
//   - fugue/route asks for its `value` always (it is lazy only so that it is never mapped over a list of conditions, 2.7);
//   - these two are the lazy nodes the core has. Any other node with a lazy input (a pack's, which has no kernel to ask here) cannot be modelled,
//     so it is taken to ask for every one of them: the check errs towards refusing, never towards a stage that starves a reader.
bool asks(const CompiledNode &node, const QString &input) {
    if (node.type == QLatin1String("fugue/route"))
        return input == QLatin1String("value");
    if (node.type != QLatin1String("fugue/switch"))
        return true;
    const InputValue condition = node.inputs.value(QStringLiteral("condition"));
    if (condition.kind() != InputValue::Kind::Literal || !condition.literal().isBool())
        return true;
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

// One thing a combination breaks: said once (`key` names the reader and input), in words with a hint.
struct Problem {
    QString key;
    QString message;
    QString hint;
    bool warning = false; // said, but it does not refuse the switch: what the check cannot judge
};

// What `now` (the workflow with some switches off) breaks that `reference` (the same with them on) does not. `head` opens each sentence:
// "The input \"scale\" cannot be turned off". `required` are the run's own nodes, which may lose no link.
QList<Problem> problemsOf(const Document &document, const Registry &registry, const Compilation &reference, const Compilation &now, const Stage &stage, const QString &head, const QStringList &required) {
    QList<Problem> problems;
    if (!now.ok()) {
        QSet<QString> already;
        for (const Error &error : reference.problems())
            already.insert(error.message);
        for (const Error &error : now.problems())
            if (error.severity == Error::Severity::Error && !already.contains(error.message))
                problems << Problem{QStringLiteral("compile|") + error.message,
                                    QStringLiteral("%1: without its stage the workflow does not compile (%2)").arg(head, sentence(error.message)),
                                    QStringLiteral("List the nodes whose absence leaves an input the wrong type, or end the stage in a Switch.")};
        return problems;
    }
    // Starved: a node outside the stage the off copy skips and the on copy ran, because an input it needs is empty.
    QStringList starved;
    for (auto skipped = now->skipped.constBegin(); skipped != now->skipped.constEnd(); ++skipped)
        if ((skipped.value() == QLatin1String("upstream_empty") || skipped.value() == QLatin1String("upstream_muted")) && !reference->skipped.contains(skipped.key()) &&
            !stage.contains(skipped.key()))
            starved << skipped.key();
    // Name the readers of the stage itself; what follows them is skipped for the same reason and says nothing more.
    bool direct = false;
    for (const QString &path : std::as_const(starved))
        for (const CompiledLink &link : reference->nodes.value(path).links())
            if (stage.contains(link.from.node)) {
                direct = true;
                // A number or boolean output takes only the input of its own name (3.5), so "of that type" would not say why.
                const auto source = reference->nodes.constFind(link.from.node);
                const NodeType *sourceType = source == reference->nodes.constEnd() ? nullptr : registry.nodeTypeFor(source->type, source->version.major);
                const OutputSpec *sourceOutput = sourceType ? sourceType->output(link.from.port) : nullptr;
                const bool setting = sourceOutput && (sourceOutput->type.type.id == QLatin1String("number") || sourceOutput->type.type.id == QLatin1String("boolean"));
                problems << Problem{QStringLiteral("starved|%1|%2").arg(path, link.input),
                                    QStringLiteral("%1: %2 would get nothing on its input \"%3\", because the bypassed %4 has no input %5.")
                                        .arg(head, named(document, registry, path), link.input, named(document, registry, link.from.node),
                                             setting ? QStringLiteral("to pass on to it") : QStringLiteral("of that type to pass on")),
                                    QStringLiteral("Put a Switch after the stage so that its other side feeds %1 when the switch is off (give the Switch's condition to this input's targets), or list the nodes that make that input too.")
                                        .arg(named(document, registry, path))};
                break;
            }
    if (!direct && !starved.isEmpty())
        problems << Problem{QStringLiteral("starved|%1").arg(starved.first()),
                            QStringLiteral("%1: %2 would not run, because what it needs is empty without the stage.").arg(head, named(document, registry, starved.first())),
                            QStringLiteral("End the stage in a Switch, or list the nodes that make that input too.")};
    // Lazy: a node outside the stage that asks for a side the stage no longer feeds.
    for (auto node = now->nodes.constBegin(); node != now->nodes.constEnd(); ++node) {
        if (stage.contains(node.key()))
            continue;
        // New: the side was fed and is not now, or it was empty already and the Switch did not ask for it (it chose the other side) and now does.
        const CompiledNode &was = reference->nodes.value(node.key());
        for (auto drop = node->lazyDropped.constBegin(); drop != node->lazyDropped.constEnd(); ++drop)
            if (asks(*node, drop.key()) && !(was.lazyDropped.contains(drop.key()) && asks(was, drop.key())))
                problems << Problem{QStringLiteral("lazy|%1|%2").arg(node.key(), drop.key()),
                                    QStringLiteral("%1: %2 would ask for its input \"%3\", which the stage no longer feeds.").arg(head, named(document, registry, node.key()), drop.key()),
                                    QStringLiteral("Give the Switch's condition to this input's targets, so it chooses the side that skips the stage when the switch is off.")};
    }
    // Mask: a bypassed node passes the first input of its output's type (spec 3.5), and a mask is only an image, so a reader's mask input may now
    // be fed a picture. Only an input the stage changed counts: what the workflow already had there is its own business.
    for (auto node = now->nodes.constBegin(); node != now->nodes.constEnd(); ++node) {
        if (stage.contains(node.key()))
            continue;
        const NodeType *type = registry.nodeTypeFor(node->type, node->version.major);
        if (!type)
            continue;
        const QList<CompiledLink> before = reference->nodes.value(node.key()).links();
        for (const CompiledLink &link : node->links()) {
            const InputSpec *spec = type->input(link.input);
            if (!spec || spec->role != QLatin1String("mask") || std::find(before.cbegin(), before.cend(), link) != before.cend())
                continue;
            const auto source = now->nodes.constFind(link.from.node);
            if (source == now->nodes.constEnd())
                continue;
            const NodeType *sourceType = registry.nodeTypeFor(source->type, source->version.major);
            const OutputSpec *output = sourceType ? sourceType->output(link.from.port) : nullptr;
            if (!output || output->role == QLatin1String("mask"))
                continue;
            // The role of a core node's (fugue/...) picture output is known (it has none); a pack node's output of the type image that declares none may be a mask
            // all the same (a pack need not say), so there the check cannot tell and only warns.
            const bool known = sourceType->id.startsWith(QLatin1String("fugue/"));
            problems << Problem{QStringLiteral("mask|%1|%2").arg(node.key(), link.input),
                                known ? QStringLiteral("%1: %2 would take its mask input \"%3\" from %4, which is a picture, not a mask, because the bypassed stage passes a picture on.")
                                            .arg(head, named(document, registry, node.key()), link.input, named(document, registry, link.from.node))
                                      : QStringLiteral("%1: %2 would take its mask input \"%3\" from %4, whose output does not say whether it is a mask (a pack node declares no `role`). This was not checked.")
                                            .arg(head, named(document, registry, node.key()), link.input, named(document, registry, link.from.node)),
                                known ? QStringLiteral("List the nodes that make that mask too, or end the stage in a Switch chosen by the same switch.")
                                      : QStringLiteral("Have the pack declare `\"role\": \"mask\"` on its mask output, or check by hand that the stage leaves a mask there."),
                                !known};
        }
    }
    // The run's own nodes: a link they had that is gone (the stage fed it, and an optional input does not make the node skip) leaves them with less.
    for (const QString &path : required) {
        const auto node = now->nodes.constFind(path);
        if (node == now->nodes.constEnd() || stage.contains(path))
            continue;
        const QList<CompiledLink> after = node->links();
        for (const CompiledLink &link : reference->nodes.value(path).links())
            if (std::none_of(after.cbegin(), after.cend(), [&](const CompiledLink &other) { return other.input == link.input && other.item == link.item; }))
                problems << Problem{QStringLiteral("lost|%1|%2").arg(path, link.input),
                                    QStringLiteral("%1: %2 would lose its input \"%3\", which %4 fed, and the run itself needs it.")
                                        .arg(head, named(document, registry, path), link.input, named(document, registry, link.from.node)),
                                    QStringLiteral("Put a Switch after the stage so that its other side feeds %1 when the switch is off, or list the nodes that make that input too.")
                                        .arg(named(document, registry, path))};
    }
    return problems;
}

} // namespace

namespace {

std::atomic<int> g_runs{0};

// What the check read, as one key: the document's graph (and groups), the block's inputs, what the run itself needs, the reader (its words and code) and
// which node types the registry has for the nodes used (a pack installed or updated meanwhile is another answer). The same key is the same answer.
QString cacheKey(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry, const QStringList &required) {
    QStringList types;
    const auto note = [&](const Nodes &nodes) {
        for (const Node &node : nodes) {
            const NodeType *type = registry.nodeTypeFor(node.type, node.version.major);
            types << node.type + QLatin1Char('@') + QString::number(node.version.major) + QLatin1Char('=') +
                         (type ? type->version.toString() + QLatin1Char('/') + type->packVersion : QStringLiteral("-"));
        }
    };
    note(document.graph.nodes);
    for (const GroupDefinition &group : document.groups)
        note(group.nodes);
    types.sort();
    types.removeDuplicates();
    return QStringList{document.sourceHash(), canonicalHash(toJson(inputs)), reader.code, reader.noun, QString::number(reader.switchFormat), required.join(QLatin1Char('|')),
                       types.join(QLatin1Char('|'))}.join(QLatin1Char('\n'));
}

QMutex g_cacheMutex;
QHash<QString, QList<SwitchReport>> g_cache;
constexpr int kCacheMax = 256; // a template library has fewer than this; a long session of edits forgets the oldest by starting over

QList<SwitchReport> checkUncached(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry,
                                  const QStringList &required);

} // namespace

QList<SwitchReport> checkSwitches(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry,
                                  const QStringList &required) {
    if (std::none_of(inputs.cbegin(), inputs.cend(), [](const InputBinding &input) { return isSwitch(input); }))
        return {}; // no switch: nothing to compile for, nothing to remember
    const QString key = cacheKey(reader, inputs, document, registry, required);
    {
        const QMutexLocker lock(&g_cacheMutex);
        if (const auto hit = g_cache.constFind(key); hit != g_cache.constEnd())
            return hit.value();
    }
    const QList<SwitchReport> reports = checkUncached(reader, inputs, document, registry, required);
    const QMutexLocker lock(&g_cacheMutex);
    if (g_cache.size() >= kCacheMax)
        g_cache.clear();
    g_cache.insert(key, reports);
    return reports;
}

int switchChecksRun() { return g_runs.load(); }

void forgetSwitchChecks() {
    const QMutexLocker lock(&g_cacheMutex);
    g_cache.clear();
}

namespace {

QList<SwitchReport> checkUncached(const BindingReader &reader, const QList<InputBinding> &inputs, const Document &document, const Registry &registry,
                                  const QStringList &required) {
    ++g_runs;
    QList<SwitchReport> reports;
    QList<const InputBinding *> switches;
    for (const InputBinding &input : inputs)
        if (isSwitch(input)) {
            SwitchReport report;
            report.key = input.key();
            report.off = input.off.trimmed().isEmpty() ? QString() : QStringLiteral("Off: ") + sentence(input.off.trimmed());
            reports << report;
            switches << &input;
        }
    if (switches.isEmpty())
        return reports; // nothing to compile for
    QStringList emptiable; // the nodes of every optional picture, which a run with it left empty takes out
    for (const InputBinding &input : inputs)
        if (isOptionalPicture(input))
            emptiable << switchedNodes(input);
    const bool hasEmptiable = !emptiable.isEmpty();

    CompileOptions options;
    options.allowUnsetInputs = true; // an app's pictures and prompts are given by the run
    const Compilation on = compile(withScenario(document, inputs, {}, false), registry, options);
    if (!on.ok()) {
        // Not checked, and said so: a pack that is not installed here, or a graph with its own errors, must not read as "every switch is fine".
        QString why = QStringLiteral("the workflow does not compile");
        for (const Error &error : on.problems())
            if (error.severity == Error::Severity::Error) {
                why = sentence(error.message);
                break;
            }
        for (int i = 0; i < reports.size(); ++i) {
            Error warning = reader.invalid(QStringLiteral("The %1 was not checked for turning off: the workflow does not compile with its switches on (%2)").arg(describe(*switches.at(i)), why),
                                           QStringLiteral("Install what the workflow needs or fix its own errors, then check again."));
            warning.severity = Error::Severity::Warning;
            reports[i].errors << warning;
        }
        return reports;
    }
    // The same with every optional picture left empty: what a switch is compared with when a combination holds that.
    std::optional<Compilation> onEmpty;
    if (hasEmptiable) {
        const Compilation empty = compile(withScenario(document, inputs, {}, true), registry, options);
        if (empty.ok())
            onEmpty = empty;
        else
            for (int i = 0; i < reports.size(); ++i) {
                Error warning = reader.invalid(QStringLiteral("The %1 was not checked for turning off with an optional picture left empty: the workflow does not compile that way").arg(describe(*switches.at(i))),
                                               QStringLiteral("Fix the workflow with the optional picture empty, then check again."));
                warning.severity = Error::Severity::Warning;
                reports[i].errors << warning;
            }
    }

    // The combinations, smallest first: each switch alone, then (up to four switches) every set of them, else all together; each also with the
    // optional pictures left empty. A problem a smaller combination (a subset of this one) already found is not said again.
    const int count = switches.size();
    QList<Scenario> scenarios;
    for (int size = 1; size <= count; ++size) {
        if (count > 4 && size != 1 && size != count)
            continue;
        QList<int> chosen;
        const std::function<void(int)> pick = [&](int from) {
            if (chosen.size() == size) {
                scenarios << Scenario{chosen, false};
                if (hasEmptiable)
                    scenarios << Scenario{chosen, true};
                return;
            }
            for (int i = from; i < count; ++i) {
                chosen << i;
                pick(i + 1);
                chosen.removeLast();
            }
        };
        pick(0);
    }

    QList<QPair<QString, Scenario>> found; // the problems already said, by key, and the combination that said them
    QStringList composedWords(count);
    for (const Scenario &scenario : std::as_const(scenarios)) {
        if (scenario.emptied && !onEmpty)
            continue;
        const Compilation &reference = scenario.emptied ? *onEmpty : on;
        QSet<QString> offKeys;
        Stage stage;
        for (int index : scenario.off) {
            offKeys.insert(switches.at(index)->key());
            for (const QString &id : switches.at(index)->bypass)
                stage.listed.insert(id);
        }
        const Compilation now = compile(withScenario(document, inputs, offKeys, scenario.emptied), registry, options);
        QStringList names;
        for (int index : scenario.off)
            names << describe(*switches.at(index));
        QString head = QStringLiteral("The ") + (names.size() == 1 ? names.first() : names.mid(0, names.size() - 1).join(QStringLiteral(", the ")) + QStringLiteral(" and the ") + names.last());
        head += names.size() == 1 ? QStringLiteral(" cannot be turned off") : QStringLiteral(" cannot be turned off together");
        if (scenario.emptied)
            head += QStringLiteral(" while the optional pictures are left empty");
        const QList<Problem> problems = problemsOf(document, registry, reference, now, stage, head, required);
        for (const Problem &problem : problems) {
            const bool said = std::any_of(found.cbegin(), found.cend(), [&](const QPair<QString, Scenario> &earlier) {
                return earlier.first == problem.key && std::includes(scenario.off.cbegin(), scenario.off.cend(), earlier.second.off.cbegin(), earlier.second.off.cend()) &&
                       (scenario.emptied || !earlier.second.emptied);
            });
            if (said)
                continue;
            found << qMakePair(problem.key, scenario);
            Error error = reader.invalid(problem.message, problem.hint);
            if (problem.warning)
                error.severity = Error::Severity::Warning;
            reports[scenario.off.first()].errors << error;
        }
        if (scenario.off.size() == 1 && !scenario.emptied && problems.isEmpty() && now.ok())
            composedWords[scenario.off.first()] = composed(document, registry, stage, *reference, *now);
    }
    for (int i = 0; i < count; ++i)
        if (reports[i].off.isEmpty() && !hasErrors(reports[i].errors))
            reports[i].off = composedWords.at(i);
    return reports;
}

} // namespace

Errors switchErrors(const QList<SwitchReport> &reports) {
    Errors errors;
    for (const SwitchReport &report : reports)
        errors << report.errors;
    return errors;
}

} // namespace fugue
