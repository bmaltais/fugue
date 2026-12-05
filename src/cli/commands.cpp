#include "cli/commands.h"
#include "cli/use_on_disk.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QThread>

#include "cli/compile_step.h"
#include "cli/process.h"
#include "engine/queue.h"
#include "engine/run_lane.h"
#include "cli/run_text.h"
#include "cli/runs.h"
#include "engine/app_binding.h"
#include "engine/canvas_action.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/json.h"
#include "engine/node_help.h"
#include "engine/pack_loader.h"
#include "engine/run_folder.h"

namespace fugue::cli {

namespace {

// ---- helpers ----

QString humanProblem(const Error &error) {
    return QStringLiteral("%1 %2%3: %4")
        .arg(error.severity == Error::Severity::Warning ? "warning" : "error", error.code,
             error.node.isEmpty() ? QString() : " (" + error.node + ")", error.message);
}

QJsonObject nodeSummary(const NodeType &type) {
    QJsonObject summary{{"id", type.id}, {"version", type.version.toString()}, {"name", type.name},
                        {"category", type.category}, {"description", type.description}, {"sink", type.sink}};
    return summary;
}

Reply loadFailed(const Errors &errors) {
    Errors list = errors;
    if (list.isEmpty())
        list << makeError("internal", "The document could not be loaded.");
    return Reply::failure(list);
}

Result<RunFolder> openRun(const Command &command, Context &context) {
    return RunFolder::open(context.runsRoot, command.positionals.at(0));
}

// Per-node state from the events (9.4).
QJsonObject foldNodes(const QList<QJsonObject> &events) {
    QJsonObject nodes;
    for (const QJsonObject &event : events) {
        const QString node = event.value("node").toString();
        const QString kind = event.value("event").toString();
        if (node.isEmpty() || !kind.startsWith("node.") || kind == "node.preview")
            continue;
        QJsonObject entry = nodes.value(node).toObject();
        if (kind == "node.item") { // an item of a mapped node (2.7): listed, and the node's own state is the next event's
            QJsonArray items = entry.value("items").toArray();
            QJsonObject item{{"item", event.value("item")}, {"cached", event.value("cached")}, {"key", event.value("key")}};
            if (event.value("cost").isObject())
                item.insert("cost", event.value("cost")); // #403
            items.append(item);
            entry.insert("items", items);
            nodes.insert(node, entry);
            continue;
        }
        entry.insert("state", kind == "node.progress" ? QStringLiteral("running") : kind.mid(5));
        if (kind == "node.progress") {
            for (const char *key : {"value", "stage", "message", "item"})
                if (event.contains(key))
                    entry.insert(key, event.value(key));
        } else if (kind == "node.skipped") {
            entry.insert("reason", event.value("reason"));
        } else if (kind == "node.error") {
            entry.insert("error", event.value("error"));
        }
        if (event.value("cost").isObject()) // what its paid jobs cost (#403)
            entry.insert("cost", event.value("cost"));
        if (kind == "node.done" || kind == "node.cached") {
            entry.remove("value");
            entry.remove("item"); // the item a progress named is not the node's once it has ended
        }
        nodes.insert(node, entry);
    }
    return nodes;
}

} // namespace

Reply nodeList(const Command &command, Context &context) {
    std::optional<PortType> filter;
    if (command.has("type")) {
        filter = PortType::parse(command.value("type"));
        if (!filter) {
            Error error = makeError("usage", QStringLiteral("\"%1\" is not a port type.").arg(command.value("type")),
                                    "Use a name such as image, text or a pack's <namespace>/<name>.");
            return Reply::failure(error);
        }
    }
    QJsonArray nodes;
    QStringList lines;
    for (const NodeType *type : context.registry.nodeTypes()) {
        if (filter) {
            bool uses = false;
            for (const InputSpec &input : type->inputs)
                uses = uses || input.type.type == *filter;
            for (const RepeatSpec &repeat : type->repeats)
                for (const InputSpec &input : repeat.items)
                    uses = uses || input.type.type == *filter;
            for (const OutputSpec &output : type->outputs)
                uses = uses || output.type.type == *filter;
            if (!uses)
                continue;
        }
        nodes.append(nodeSummary(*type));
        lines << QStringLiteral("%1  %2  %3").arg(type->id, type->version.toString(), type->name);
    }
    return Reply::success(QJsonObject{{"nodes", nodes}}, lines.join('\n'));
}

Reply nodeDescribe(const Command &command, Context &context) {
    QJsonArray nodes;
    QJsonArray help; // each node's help page (12.15), in the order of `nodes`
    Errors errors;
    for (const QString &id : command.positionals) {
        // `<id>@<major>` is that major of the type (3.6); a bare id is the newest.
        const PackRef ref = parsePackRef(id);
        const NodeType *type = ref.major >= 0 ? context.registry.nodeTypeAt(ref.id, ref.major) : context.registry.nodeType(id);
        if (!type) {
            Error error = makeError("unknown_node_type", QStringLiteral("There is no node type %1.").arg(id),
                                    "`fugue node list` shows the installed types.");
            errors << error;
        } else {
            nodes.append(type->toJson());
            help.append(nodeHelpPage(*type));
        }
    }
    if (!errors.isEmpty())
        return Reply::failure(errors);
    return Reply::success(QJsonObject{{"nodes", nodes}, {"help", help}}, QString::fromUtf8(writeJson(nodes)));
}

namespace {

// A switch that was not checked (the workflow does not compile with its switches on: warned by the check) is a fault here: `validate` has every pack
// the template needs, so a workflow that does not compile is a template to fix, and the file must not pass as if its switches were fine.
Errors switchFaults(const Document &document, const Registry &registry) {
    Errors errors;
    if (const auto app = app::appOf(document); app && app->has_value()) {
        app::App block = **app;
        app::pruneApp(block, document, registry);
        errors << switchErrors(app::switchReports(block, document, registry));
    }
    if (const auto action = canvas::actionOf(document); action && action->has_value())
        errors << switchErrors(canvas::switchReports(**action, document, registry));
    for (Error &error : errors)
        error.severity = Error::Severity::Error;
    return errors;
}

} // namespace

Reply validateWorkflow(const Command &command, Context &context) {
    const Result<Document> document = Document::loadFile(command.positionals.at(0));
    if (!document)
        return loadFailed(document.errors());
    // A model that is not on disk, whose same weights are: used for this check when asked, else said (#605).
    if (const Errors conflict = onDiskFlagConflict(command); !conflict.isEmpty())
        return Reply::failure(conflict);
    const bool swaps = usesOnDisk(command);
    const Document checked = swaps ? useOnDisk(*document, context) : *document;
    Validation validation = validateDocument(checked, context, command.positionals.at(0));
    if (!swaps)
        addOnDiskHints(validation.errors, *document, context);
    if (hasErrors(validation.errors))
        return Reply::failure(validation.errors);
    // A switch of the app or action block that cannot be turned off without starving a node (spec 4.9) is a fault of the file, found here as
    // `fugue app info` and the canvas find it: the rest of the block is those commands' to check.
    if (const Errors starved = switchFaults(checked, context.registry); !starved.isEmpty())
        return Reply::failure(starved);
    // The state of every node (10.3), for people too.
    QStringList lines{QStringLiteral("%1 is valid.").arg(command.positionals.at(0))};
    for (auto it = validation.nodes.begin(); it != validation.nodes.end(); ++it) {
        const QJsonObject node = it.value().toObject();
        const QString reason = node.value("reason").toString();
        lines << (node.contains("state")
                      ? QStringLiteral("  %1  %2%3").arg(it.key(), node.value("state").toString(),
                                                         reason.isEmpty() ? QString() : " (" + reason + ")")
                      : QStringLiteral("  %1").arg(it.key())); // a group instance: its inner nodes have the states
        QStringList sizes;
        const QJsonObject made = node.value("sizes").toObject();
        for (auto size = made.begin(); size != made.end(); ++size)
            sizes << QStringLiteral("%1 %2 x %3").arg(size.key()).arg(size->toArray().at(0).toInt()).arg(size->toArray().at(1).toInt());
        if (!sizes.isEmpty())
            lines << QStringLiteral("    makes: %1").arg(sizes.join(QStringLiteral(", ")));
        for (const QJsonValue &input : node.value("not_used").toArray())
            lines << QStringLiteral("    not used: %1: %2").arg(input.toObject().value("input").toString(),
                                                                  input.toObject().value("why").toString());
    }
    // What a run would hold on each GPU, and whether it fits (#602).
    for (const GpuPlaceEstimate &place : validation.gpu)
        lines << QStringLiteral("GPU memory: %1").arg(place.line());
    QJsonObject json{{"valid", true}, {"nodes", validation.nodes}};
    if (!validation.gpu.isEmpty())
        json.insert("gpu_memory", gpuEstimateJson(validation.gpu));
    // How long it would take, from the runs before it (#603); nothing when a node that would run has never run.
    if (validation.runTime.hasEstimate()) {
        lines << QStringLiteral("Run time: %1").arg(validation.runTime.line());
        json.insert("run_time", validation.runTime.toJson());
    }
    // What it would cost on the paid services it is routed to (#403); nothing when no node of one would run.
    if (validation.cost.hasEstimate()) {
        lines << QStringLiteral("Cost: %1").arg(validation.cost.line());
        json.insert("cost", validation.cost.toJson());
    }
    Reply reply = Reply::success(json, lines.join('\n'));
    reply.errors = validation.errors; // warnings only
    return reply;
}

Reply compileWorkflow(const Command &command, Context &context) {
    const Result<Document> document = Document::loadFile(command.positionals.at(0));
    if (!document)
        return loadFailed(document.errors());
    const Compilation compilation = compileDocument(*document, context.registry);
    if (!compilation.ok())
        return Reply::failure(compilation.errors());
    const QJsonObject compiled = compilation->toJson();
    Reply reply = Reply::success(compiled, QString::fromUtf8(writeJson(compiled)));
    reply.errors = compilation.warnings();
    return reply;
}

Reply workflowNew(const Command &command, Context &context) {
    if (command.has("template"))
        return workflowFromTemplate(command, context);
    const QString path = command.positionals.at(0);
    if (QFileInfo::exists(path))
        return Reply::failure(makeError("usage", QStringLiteral("%1 already exists.").arg(path),
                                        "Choose a new file name; fugue does not overwrite."));
    const Errors errors = Document().saveFile(path);
    if (hasErrors(errors))
        return loadFailed(errors);
    return Reply::success(QJsonObject{{"file", path}}, QStringLiteral("Wrote %1.").arg(path));
}

Reply workflowDescribe(const Command &command, Context &context) {
    const Result<Document> document = Document::loadFile(command.positionals.at(0));
    if (!document)
        return loadFailed(document.errors());
    QJsonArray nodes;
    QJsonArray links;
    QStringList lines;
    const Nodes &all = document->graph.nodes;
    const QMap<QString, QList<UnusedInput>> unused = unusedInputs(*document, context.registry);
    for (auto it = all.cbegin(); it != all.cend(); ++it) {
        const NodeType *type = context.registry.nodeType(it->type);
        QJsonObject node{{"id", it.key()}, {"type", it->type}, {"mode", nodeModeName(it->mode)}};
        if (unused.contains(it.key()))
            node.insert("not_used", notUsedJson(unused.value(it.key())));
        // A group id is not a node type, so only a missing type outside groups counts.
        node.insert("known", type != nullptr || document->group(it->type) != nullptr);
        nodes.append(node);
        lines << QStringLiteral("node %1: %2").arg(it.key(), it->type);
        for (const UnusedInput &input : unused.value(it.key()))
            lines << QStringLiteral("not used %1.%2: %3").arg(it.key(), input.input, input.why);
        for (auto input = it->inputs.cbegin(); input != it->inputs.cend(); ++input) {
            if (input->kind() == InputValue::Kind::Link) {
                links.append(QJsonObject{{"from", input->from().toString()},
                                         {"to", it.key() + "." + input.key()}});
                lines << QStringLiteral("link %1 -> %2.%3").arg(input->from().toString(), it.key(), input.key());
            }
        }
    }
    // What the compiler finds: sinks when it compiles, and every problem that keeps it from
    // compiling. `missing` is the part about things that are not there.
    const Compilation compilation = compileDocument(*document, context.registry);
    QJsonArray sinks;
    QJsonArray missing;
    const QJsonArray problems = toJson(compilation.problems());
    if (compilation.ok())
        for (const QString &sink : compilation->sinks())
            sinks.append(sink);
    static const QSet<QString> missingCodes{"missing_input", "unknown_node_type", "unknown_link_source", "unknown_output",
                                            "unknown_input"};
    for (const Error &error : compilation.problems()) {
        lines << humanProblem(error);
        if (missingCodes.contains(error.code))
            missing.append(error.toJson());
    }
    for (const QJsonValue &sink : sinks)
        lines << QStringLiteral("sink %1").arg(sink.toString());
    return Reply::success(QJsonObject{{"nodes", nodes}, {"links", links}, {"sinks", sinks}, {"missing", missing},
                                      {"problems", problems}},
                          lines.join('\n'));
}

Reply runsList(const Command &, Context &context) {
    endDeadRuns(context);
    QJsonArray runs;
    QStringList lines;
    // 0 is the run that is going, then the waiting ones in order, in each lane's own queue (run_lane.h); the lane's name goes with it.
    QMap<QString, int> positions;
    QMap<QString, QString> laneOf;
    QMap<QString, int> next;
    for (const LaneEntry &queued : allEntries(context.queueDir, context.lockPath)) {
        positions.insert(queued.entry.run, next[queued.lane.id]++);
        laneOf.insert(queued.entry.run, queued.lane.name());
    }
    const QStringList ids = QDir(context.runsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
    for (const QString &id : ids) {
        const Result<RunFolder> folder = RunFolder::open(context.runsRoot, id);
        if (!folder)
            continue;
        const QJsonObject state = folder->state();
        const RunStatus status = folder->status();
        QJsonObject run{{"id", id}, {"status", runStatusName(status)}};
        for (const char *key : {"workflow", "started", "ended"})
            if (state.contains(key))
                run.insert(key, state.value(key));
        if (positions.contains(id) && !isTerminal(status)) {
            run.insert("position", positions.value(id));
            run.insert("lane", laneOf.value(id));
        }
        runs.append(run);
        lines << QStringLiteral("%1  %2").arg(id, run.value("status").toString());
    }
    return Reply::success(QJsonObject{{"runs", runs}}, lines.join('\n'));
}

Reply runsStatus(const Command &command, Context &context) {
    const Result<RunFolder> folder = openRun(command, context);
    if (!folder)
        return Reply::failure(folder.errors());
    endDeadRuns(context);
    const QList<QJsonObject> events = folder->events();
    QJsonObject data = folder->state();
    data.insert("id", folder->id());
    data.insert("status", runStatusName(folder->status(events)));
    data.insert("nodes", foldNodes(events));
    return Reply::success(data, QStringLiteral("%1  %2").arg(folder->id(), data.value("status").toString()));
}

Reply runsResult(const Command &command, Context &context) {
    const Result<RunFolder> folder = openRun(command, context);
    if (!folder)
        return Reply::failure(folder.errors());
    const QList<QJsonObject> events = folder->events();
    // The sinks of the compiled graph that ran (a "run to here" graph has its target
    // instead); with no readable compiled.json, every node's outputs.
    QSet<QString> wanted;
    bool filter = false;
    if (const QJsonObject json = folder->compiled(); !json.isEmpty()) {
        if (const Result<CompiledGraph> graph = CompiledGraph::fromJson(json)) {
            filter = true;
            for (const QString &sink : graph->sinks())
                wanted.insert(sink);
            if (wanted.isEmpty() && !graph->target.isEmpty())
                wanted.insert(graph->target);
            if (wanted.isEmpty() && !graph->from.isEmpty())
                wanted.insert(graph->from);
        }
    }
    // A target or `from` that is a group instance (its card, 3.4) stands for every node inside it.
    const auto isWanted = [&wanted](const QString &node) {
        if (wanted.contains(node))
            return true;
        for (const QString &end : wanted)
            if (node.startsWith(end + QLatin1Char('/')))
                return true;
        return false;
    };
    QJsonObject outputs;
    QJsonObject nodeCosts; // what each node's paid jobs cost (#403): only the nodes that ran one
    QJsonValue cost;       // and the run's total
    QJsonArray errors;
    for (const QJsonObject &event : events) {
        const QString kind = event.value("event").toString();
        if ((kind == "node.done" || kind == "node.error") && event.value("cost").isObject()) // every node's, not only the sinks' and not only those that ended well: the run's total is the sum of them
            nodeCosts.insert(event.value("node").toString(), event.value("cost"));
        if (kind == "node.done" || kind == "node.cached") {
            if (!filter || isWanted(event.value("node").toString())) {
                // A sink with no outputs (Preview) reports what it shows as `shown`: its inputs
                // are its result.
                QJsonObject values = event.value("outputs").toObject();
                const QJsonObject shown = event.value("shown").toObject();
                for (auto it = shown.begin(); it != shown.end(); ++it)
                    values.insert(it.key(), it.value());
                outputs.insert(event.value("node").toString(), values);
            }
        } else if (kind == "run.done") {
            errors = event.value("errors").toArray();
            cost = event.value("cost");
        }
    }
    QJsonObject data{{"id", folder->id()}, {"status", runStatusName(folder->status(events))}, {"outputs", outputs}};
    if (!errors.isEmpty())
        data.insert("errors", errors);
    if (cost.isObject()) { // never lower than the bill without saying so: `at_least`, `unknown` and `approximate` are in it (spec 8.12)
        data.insert("cost", cost);
        data.insert("node_cost", nodeCosts);
    }
    return Reply::success(data, QString::fromUtf8(terminalSafe(writeJson(outputs))));
}

Reply runsEvents(const Command &command, Context &context) {
    const Result<RunFolder> folder = openRun(command, context);
    if (!folder)
        return Reply::failure(folder.errors());
    if (command.has("follow")) {
        Reply reply;
        reply.streamed = true;
        reply.exitCode = streamEvents(*folder, context) == RunStatus::Ok ? 0 : 1;
        return reply;
    }
    const QList<QJsonObject> events = folder->events();
    QJsonArray array;
    QStringList lines;
    for (const QJsonObject &event : events) {
        array.append(event);
        lines << QString::fromUtf8(terminalSafe(compactJson(event)));
    }
    return Reply::success(QJsonObject{{"events", array}}, lines.join('\n'));
}

Reply execute(const Command &command, Context &context) {
    if (!command.handler)
        return Reply::failure(makeError("usage", QStringLiteral("`fugue %1` is not available in this version.").arg(QString(command.name).replace('.', ' ')),
                                        "It arrives in a later release."));
    return command.handler(command, context);
}

} // namespace fugue::cli
