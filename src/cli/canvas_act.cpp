// `fugue canvas act <canvas> <action> ...` and `fugue canvas actions` (#231 slice 10): a canvas action, the ones the Canvas view's
// task bar offers, run from the command line the way the bar's Generate runs it. The binding (the selection, Expand's growth of the
// canvas, the layer role, the seeds of Count N, the hidden variations) is engine/canvas_act.h's planAct, the same code the bar calls
// (canvas/canvas_actions.h); this reads the arguments, queues each run the way `fugue run` does, waits for them with --wait, and says
// which layers (or which new canvas) came of it.

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include <algorithm>
#include <memory>
#include <optional>

#include "cli/canvas_run.h"
#include "cli/commands.h"
#include "cli/compile_step.h"
#include "cli/process.h"
#include "cli/runs.h"
#include "cli/use_on_disk.h"
#include "engine/atomic_file.h"
#include "engine/canvas_act.h"
#include "engine/canvas_act_outcome.h"
#include "engine/canvas_store.h"
#include "engine/file_hashes.h"
#include "engine/host_models.h"
#include "engine/hash.h"
#include "engine/lazy_reach.h"
#include "engine/mask_paint.h"
#include "engine/model_library.h"
#include "engine/model_offers.h"
#include "engine/model_use.h"
#include "engine/queue.h"
#include "engine/remote_consent.h"
#include "engine/run_targets.h"
#include "engine/registry.h"
#include "engine/templates.h"

namespace fugue::cli {

namespace {

using canvas::ActionEntry;

Error usageProblem(const QString &message, const QString &hint = {}) { return makeError(QStringLiteral("usage"), message, hint); }

// The actions of this computer: a file named on the command line first, then the template library, then the ones compiled into Fugue.
QList<ActionEntry> allActions(Context &context, const QString &file = {}) {
    QList<canvas::ActionSource> sources;
    if (!file.isEmpty())
        sources.append({QFileInfo(file).completeBaseName(), QFileInfo(file).absoluteFilePath(), false, {}});
    for (const Template &t : TemplateLibrary(TemplateLibrary::standardRoots(), &context.registry).list())
        sources.append({t.id, t.workflow, true, t.carriedPacks});
    const QString root = QStringLiteral(":/fugue/actions");
    for (const QString &name : QDir(root).entryList({QStringLiteral("*.fugue")}, QDir::Files, QDir::Name))
        sources.append({QFileInfo(name).completeBaseName(), QDir(root).filePath(name), false, {}});
    return canvas::collectActions(sources, context.registry);
}

const ActionEntry *find(const QList<ActionEntry> &entries, const QString &id) {
    for (const ActionEntry &e : entries)
        if (e.id == id)
            return &e;
    return nullptr;
}

// What the workflow's run has to have and is not here: the models `fugue run` counts, and the ones it swaps.
QList<MissingModel> missingModels(const Document &document, Context &context) {
    FileHashes hashes(FileHashes::defaultPath());
    return ModelLibrary::current(&context.registry).missing(modelsToHave(document, context.registry), hashes);
}

// Those no file on disk stands in for, and the files that do for the others (nothing is read but headers).
StandIns lacking(const QList<MissingModel> &absent, Context &context) {
    if (absent.isEmpty())
        return {};
    const ModelSpeeds speeds;
    return standIns(absent, ModelLibrary::current(&context.registry), RecommendContext{localComputeDevice(), 0, &speeds}, ModelShapes::shared());
}

// The resource type a block input's targets take (the handle each holds in the action's workflow, else the port's declared type), or
// nothing when it is not a model input.
std::optional<PortType> resourceTypeOf(const ActionEntry &e, const canvas::ActionInput &input, const Registry &registry) {
    for (const PortRef &target : input.targets) {
        const auto node = e.document.graph.nodes.constFind(target.node);
        if (node == e.document.graph.nodes.cend())
            continue;
        const InputValue held = node->inputs.value(target.port);
        if (held.kind() == InputValue::Kind::Resource)
            if (const std::optional<PortType> type = PortType::parse(held.handle().value(QStringLiteral("resource")).toString()))
                return type;
        if (const NodeType *type = registry.nodeType(node->type))
            if (const InputSpec *spec = type->input(target.port); spec && registry.portKind(spec->type.type) == PortKind::Resource)
                return spec->type.type;
    }
    return std::nullopt;
}

} // namespace

// A model picked by its file name, as the task bar's picker does: the model files of `type` (the model folders, as `fugue model list`
// shows them) whose name is `word` or whose file name is, hashed once (the hash is remembered, so the next run is quick). The handle
// the file's content names, or a plain error that lists the names there are.
Result<QJsonObject> modelByName(const PortType &type, const QString &word, Context &context) {
    FileHashes hashes(FileHashes::defaultPath());
    const ModelLibrary library = ModelLibrary::current(&context.registry);
    const QList<ModelFile> files = library.list(type);
    const auto same = [&](const ModelFile &file, Qt::CaseSensitivity sensitivity) {
        return file.name.compare(word, sensitivity) == 0 || QFileInfo(file.path).fileName().compare(word, sensitivity) == 0;
    };
    QList<ModelFile> found;
    for (const Qt::CaseSensitivity sensitivity : {Qt::CaseSensitive, Qt::CaseInsensitive}) {
        for (const ModelFile &file : files)
            if (same(file, sensitivity))
                found << file;
        if (!found.isEmpty())
            break;
    }
    if (found.size() > 1) {
        Error error = usageProblem(QStringLiteral("%1 names %2 model files; give the name with its folder.").arg(word).arg(found.size()));
        for (const ModelFile &file : std::as_const(found))
            error.valid.append(file.name);
        return Result<QJsonObject>(error);
    }
    if (found.isEmpty()) {
        Error error = usageProblem(QStringLiteral("There is no %1 model file named \"%2\" in the model folders.").arg(type.toString(), word),
                                   QStringLiteral("`fugue model list --type %1` lists them; a full resource handle also works.").arg(type.toString()));
        for (const ModelFile &file : files)
            error.valid.append(file.name);
        return Result<QJsonObject>(error);
    }
    const QString hash = hashes.hash(found.first().path);
    if (hash.isEmpty())
        return Result<QJsonObject>(makeError(QStringLiteral("media_unreadable"), QStringLiteral("%1 could not be read.").arg(found.first().path)));
    hashes.save();
    return diskHandle(type.toString(), found.first().name, hash);
}

namespace {

QString nameOf(const ActionEntry &e) { return e.action ? e.action->name : e.id; }

// The inputs of the block, as a list and as the words of --help for each.
QJsonArray inputsJson(const ActionEntry &e) {
    QJsonArray out;
    if (!e.action)
        return out;
    const QMap<QString, QString> &off = e.graph.switchOff; // what each switch leaves running when it is off, worked out with the check (engine/stage_check.h)
    for (const canvas::ActionInput &input : e.action->inputs) {
        if (canvas::isClickRole(input.role))
            continue; // a click's, given as --point and --box; `needs_points` says so
        QJsonObject row{{"key", input.key()}, {"label", input.label.isEmpty() ? input.key() : input.label}, {"advanced", canvas::inPopover(input)}};
        if (isSwitch(input)) {
            // A switch (spec 4.9): `--set <key>=on|off`; its nodes are bypassed while it is off, and `off` says what goes on in their place.
            row.insert("type", "toggle");
            row.insert("bypass", QJsonArray::fromStringList(input.bypass));
            if (!off.value(input.key()).isEmpty())
                row.insert("off", off.value(input.key()));
        }
        if (input.choices)
            row.insert("choices", QJsonArray::fromStringList(*input.choices));
        if (!input.defaultValue.isUndefined())
            row.insert("default", input.defaultValue);
        out.append(row);
    }
    return out;
}

QString download(const ActionEntry &e) {
    return QStringLiteral("`fugue model get %1` fetches them").arg(e.id);
}

} // namespace

Reply canvasActions(const Command &command, Context &context) {
    const bool uses = usesOnDisk(command);
    const QList<ActionEntry> entries = allActions(context);
    QJsonArray listed;
    QStringList lines;
    for (const ActionEntry &e : entries) {
        const Document staged = canvas::withValues(e, {}); // the action as a run with the bar's defaults has it: a stage that starts off needs none of its models
        const QList<MissingModel> missing = missingModels(staged, context);
        const StandIns found = lacking(missing, context);
        const QList<MissingModel> &absent = uses ? found.missing : missing;
        const int total = int(modelsThatRun(staged).size()), onDisk = uses ? int(found.uses.size()) : 0;
        const QString pack = e.needPacks.isEmpty() ? QString() : e.needPacks.first().toMap().value("name").toString();
        QStringList needs;
        if (total > 0)
            needs << (absent.isEmpty() ? QStringLiteral("%1 model(s), here").arg(total) : QStringLiteral("%1 of %2 model(s) missing").arg(absent.size()).arg(total));
        if (onDisk > 0)
            needs.last() += QStringLiteral(" (%1 in another file of the same model)").arg(onDisk);
        if (!pack.isEmpty())
            needs << QStringLiteral("the %1 pack (not installed)").arg(pack);
        const QString selection = e.action ? e.action->selection : QStringLiteral("required");
        const QJsonArray inputs = inputsJson(e);
        QJsonObject row{{"id", e.id},
                        {"name", nameOf(e)},
                        {"description", e.action ? e.action->description : QString()},
                        {"selection", selection},
                        {"needs_prompt", e.action && e.action->needsPrompt()},
                        {"has_seed", e.action && e.action->input(QStringLiteral("seed")) != nullptr},
                        {"has_layer", e.action && e.action->input(QStringLiteral("layer")) != nullptr},
                        {"makes_selection", e.graph.makesSelection()},
                        {"needs_points", e.graph.takesClick()},
                        {"needs", QJsonObject{{"models", total}, {"models_missing", int(absent.size())}, {"models_on_disk", onDisk}, {"pack", pack}}},
                        {"broken", !e.broken.isEmpty()},
                        {"inputs", inputs}};
        if (!e.broken.isEmpty())
            row.insert("reason", e.broken);
        listed.append(row);
        QStringList keys;
        for (const QJsonValue &input : inputs)
            keys << input.toObject().value("key").toString();
        lines << QStringLiteral("%1  %2  selection: %3%4  needs: %5  inputs: %6")
                     .arg(e.id, nameOf(e), selection, (e.action && e.action->needsPrompt() ? QStringLiteral(", prompt") : QString()) +
                                                         (e.graph.takesClick() ? QStringLiteral(", --point or --box") : QString()) +
                                                         (e.graph.makesSelection() ? QStringLiteral(", makes a selection") : QString()),
                          needs.isEmpty() ? QStringLiteral("nothing") : needs.join(QStringLiteral(", ")), keys.join(QStringLiteral(", ")))
                     .append(e.broken.isEmpty() ? QString() : QStringLiteral("  BROKEN: ") + e.broken);
    }
    return Reply::success(QJsonObject{{"actions", listed}}, lines.join('\n'));
}

namespace {

// The words that name a layer: its position (0 is the bottom) or its exact name. The name, or why not.
Result<QString> layerName(const canvas::Tree &tree, const QString &word) {
    static const QRegularExpression digits(QStringLiteral("^[0-9]{1,4}$"));
    if (digits.match(word).hasMatch()) {
        const int at = word.toInt();
        if (at >= int(tree.layers.size()))
            return Result<QString>(usageProblem(QStringLiteral("The canvas has %1 layer(s): there is no layer at position %2.").arg(tree.layers.size()).arg(at),
                                                QStringLiteral("`fugue canvas layer list <canvas>` lists them, 0 the bottom.")));
        return tree.layers[size_t(at)].name;
    }
    int found = 0;
    for (const canvas::LayerRecord &layer : tree.layers)
        found += layer.name == word;
    if (found != 1)
        return Result<QString>(usageProblem(found == 0 ? QStringLiteral("No layer is named \"%1\".").arg(word)
                                                       : QStringLiteral("%1 layers are named \"%2\"; give the one you mean by its position.").arg(found).arg(word),
                                            QStringLiteral("`fugue canvas layer list <canvas>` lists the layers with their positions, 0 the bottom.")));
    return word;
}

// A value as a JSON literal when it parses as one (a number, true, "text"), else the plain text: as `fugue run --set`.
QJsonValue literalOf(const QString &raw) {
    const QJsonDocument parsed = QJsonDocument::fromJson("[" + raw.toUtf8() + "]");
    return parsed.isArray() && parsed.array().size() == 1 ? parsed.array().at(0) : QJsonValue(raw);
}

Result<qint64> wholeNumber(const Command &command, const QString &name, qint64 least, qint64 most) {
    bool ok = false;
    const qint64 value = command.value(name).toLongLong(&ok);
    if (!ok || value < least || value > most)
        return Result<qint64>(usageProblem(QStringLiteral("--%1 is a whole number from %2 to %3.").arg(name).arg(least).arg(most), command.value(name)));
    return value;
}

// --set <input>=<value> (an input of the action's block: `fugue canvas actions` lists them) or <node>.<input>=<value> (a node's input in the run's
// copy of the workflow, as `fugue run --set`): the block's values by input key, and the node sets in `nodeSets`. `canvas act` and `canvas places` read them alike.
Result<QJsonObject> setValues(const ActionEntry &e, const QStringList &sets, Context &context, QList<canvas::NodeSet> *nodeSets) {
    QJsonObject values;
    for (const QString &set : sets) {
        const int equals = set.indexOf(QLatin1Char('='));
        if (equals < 1)
            return Result<QJsonObject>(usageProblem(QStringLiteral("--set takes <input>=<value> or <node>.<input>=<value>, not \"%1\".").arg(set)));
        const QString key = set.left(equals), raw = set.mid(equals + 1);
        const int dot = key.indexOf(QLatin1Char('.'));
        if (dot > 0) {
            nodeSets->append({key.left(dot), key.mid(dot + 1), literalOf(raw)});
            continue;
        }
        const canvas::ActionInput *input = e.action ? e.action->input(key) : nullptr;
        if (!input || !canvas::inPopover(*input)) {
            Error error = usageProblem(QStringLiteral("%1 has no input \"%2\" to set.").arg(nameOf(e), key),
                                       QStringLiteral("The prompt, seed and layer have their own options (--prompt, --seed, --layer)."));
            if (e.action)
                for (const canvas::ActionInput &each : e.action->inputs)
                    if (canvas::inPopover(each))
                        error.valid.append(each.key());
            return Result<QJsonObject>(error);
        }
        if (isSwitch(*input)) {
            const std::optional<bool> on = onOffOf(raw);
            if (!on)
                return Result<QJsonObject>(usageProblem(QStringLiteral("%1 is a switch: give on or off (or true or false), not \"%2\".").arg(key, raw)));
            values.insert(key, *on);
        } else if (input->choices && input->choiceValues) {
            const auto word = std::find_if(input->choices->cbegin(), input->choices->cend(), [&](const QString &c) { return c.compare(raw, Qt::CaseInsensitive) == 0; });
            if (word == input->choices->cend()) {
                Error error = usageProblem(QStringLiteral("\"%1\" is not one of the choices of %2.").arg(raw, key));
                for (const QString &c : *input->choices)
                    error.valid.append(c);
                return Result<QJsonObject>(error);
            }
            values.insert(key, *word);
        } else if (const std::optional<PortType> model = resourceTypeOf(e, *input, context.registry); model && !literalOf(raw).isObject()) {
            // A model input: its file name (the way the bar's picker names it), unless a whole resource handle was given.
            const Result<QJsonObject> handle = modelByName(*model, raw, context);
            if (!handle)
                return Result<QJsonObject>(handle.errors());
            values.insert(key, handle.value());
        } else {
            values.insert(key, literalOf(raw));
        }
    }
    return values;
}

void cancelBound(const RunFolder &folder, Context &context) {
    const std::optional<LaneEntry> entry = findRun(context.queueDir, context.lockPath, folder.id());
    cancelRun(folder, entry ? std::optional<QueueEntry>(entry->entry) : std::nullopt, context);
}

} // namespace

Reply canvasAct(const Command &command, Context &context) {
    if (command.has("list") || command.positionals.isEmpty()) {
        if (!command.positionals.isEmpty() || (command.options.size() > (command.has("list") ? 1 : 0)))
            return Reply::failure(usageProblem(QStringLiteral("--list takes no canvas or action."), QStringLiteral("`fugue canvas act --list`, or `fugue canvas actions`.")));
        return canvasActions(command, context);
    }
    if (command.positionals.size() != 2)
        return Reply::failure(usageProblem(QStringLiteral("`fugue canvas act` takes a canvas and an action."), QStringLiteral("`fugue canvas act --list` shows the actions.")));
    if (const Errors conflict = onDiskFlagConflict(command); !conflict.isEmpty())
        return Reply::failure(conflict);
    const QString canvasId = command.positionals.at(0).section(QLatin1Char('@'), 0, 0);
    const QString revisionWord = command.positionals.at(0).contains(QLatin1Char('@')) ? command.positionals.at(0).section(QLatin1Char('@'), 1) : QStringLiteral("head");
    const QString actionId = command.positionals.at(1);

    const QList<ActionEntry> entries = allActions(context, QFileInfo(actionId).isFile() ? actionId : QString());
    const ActionEntry *chosen = find(entries, QFileInfo(actionId).isFile() ? QFileInfo(actionId).completeBaseName() : actionId);
    if (!chosen) {
        Error error = makeError(QStringLiteral("file_not_found"), QStringLiteral("There is no action %1.").arg(actionId),
                                QStringLiteral("`fugue canvas actions` lists the actions; give one's id (or a workflow file with an `action` block)."));
        for (const ActionEntry &e : entries)
            error.valid.append(e.id);
        return Reply::failure(error);
    }
    if (const std::optional<Error> why = canvas::notRunnable(*chosen)) {
        Error error = *why;
        if (error.code == QLatin1String("pack_missing") && chosen->needPacks.first().toMap().value("source").toString().isEmpty() == false)
            error.hint = QStringLiteral("`fugue pack add %1` installs it.").arg(chosen->needPacks.first().toMap().value("source").toString());
        return Reply::failure(error);
    }
    const canvas::Action &action = *chosen->action;

    // The canvas and the revision that is shown.
    const Result<canvas::Shown> shown = canvas::shownOf(canvasId, revisionWord);
    if (!shown)
        return Reply::failure(shown.errors());
    canvas::CanvasStore store = canvas::CanvasStore::forSession();
    const Result<canvas::Revision> shownRevision = store.revision(canvasId, shown->revision);
    if (!shownRevision)
        return Reply::failure(shownRevision.errors());
    const Result<canvas::Tree> tree = store.tree(shownRevision->tree);
    if (!tree)
        return Reply::failure(tree.errors());

    canvas::ActRequest request;
    request.canvas = canvasId;
    request.revision = shown->revision;
    request.prompt = command.value("prompt");
    if (command.has("seed")) {
        const Result<qint64> seed = wholeNumber(command, QStringLiteral("seed"), 0, Q_INT64_C(4294967295));
        if (!seed)
            return Reply::failure(seed.errors());
        request.seed = seed.value();
    }
    if (command.has("count")) {
        const Result<qint64> count = wholeNumber(command, QStringLiteral("count"), 1, canvas::maxActVariations);
        if (!count)
            return Reply::failure(count.errors());
        if (count.value() > 1 && !chosen->graph.makesSelection() && !action.input(QStringLiteral("seed")))
            return Reply::failure(usageProblem(QStringLiteral("%1 has no seed, so --count %2 would make the same picture %2 times.").arg(action.name).arg(count.value()),
                                               QStringLiteral("Leave --count out.")));
        request.count = int(count.value());
    }
    if (command.has("layer")) {
        const Result<QString> name = layerName(tree.value(), command.value("layer"));
        if (!name)
            return Reply::failure(name.errors());
        (action.input(QStringLiteral("layer")) ? request.currentLayer : request.layer) = name.value();
    }
    const bool takesSelection = action.selection == QLatin1String("required") || action.selection == QLatin1String("optional");
    if (command.has("rect") && command.has("selection"))
        return Reply::failure(usageProblem(QStringLiteral("Give --rect or --selection, not both.")));
    QStringList notes;
    if (command.has("rect")) {
        static const QRegularExpression pattern(QStringLiteral("^(-?[0-9]{1,6}),(-?[0-9]{1,6}),([0-9]{1,6}),([0-9]{1,6})$"));
        const QRegularExpressionMatch match = pattern.match(command.value("rect"));
        if (!match.hasMatch() || match.captured(3).toInt() <= 0 || match.captured(4).toInt() <= 0)
            return Reply::failure(usageProblem(QStringLiteral("--rect is x,y,width,height in canvas pixels, such as 100,80,512,512."), command.value("rect")));
        request.rect = canvas::RouteRect{match.captured(1).toInt(), match.captured(2).toInt(), match.captured(3).toInt(), match.captured(4).toInt()};
    }
    if (command.has("selection")) {
        // A selection already in the store by its hash (what a select action printed), or a picture of one.
        const QString word = command.value("selection");
        QFile file(word);
        if (!isSha256(word) && !file.open(QIODevice::ReadOnly))
            return Reply::failure(makeError(QStringLiteral("file_not_found"), QStringLiteral("The selection file %1 cannot be read.").arg(word)));
        const Result<mask::MaskPaint> painted = isSha256(word) ? store.selection(word) : mask::MaskPaint::fromPng(file.readAll());
        if (!painted)
            return Reply::failure(painted.errors());
        if (painted->width() != shown->width || painted->height() != shown->height)
            return Reply::failure(usageProblem(QStringLiteral("The selection is %1 x %2 but the canvas is %3 x %4.").arg(painted->width()).arg(painted->height()).arg(shown->width).arg(shown->height),
                                               QStringLiteral("Make the mask the size of the canvas: white where selected.")));
        int left = painted->width(), top = painted->height(), right = -1, bottom = -1;
        for (int y = 0; y < painted->height(); ++y)
            for (int x = 0; x < painted->width(); ++x)
                if (painted->at(x, y) > 0) {
                    left = std::min(left, x);
                    right = std::max(right, x);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y);
                }
        if (right < 0)
            return Reply::failure(makeError(QStringLiteral("mask_empty"), QStringLiteral("The selection is empty. Draw one, then Generate."), QStringLiteral("White is selected: the file has no white.")));
        const Result<QString> hash = store.storeSelection(painted.value());
        if (!hash)
            return Reply::failure(hash.errors());
        request.selection = hash.value();
        request.rect = canvas::RouteRect{left, top, right - left + 1, bottom - top + 1};
    }
    // --selection-out <file.png>: where a select action's selection is also written, as a picture (white is selected, gray partly),
    // for a program that takes the selection to another application. Refused before anything runs when there would be nothing to write,
    // or when the file is there already: like `canvas export`, it never replaces one.
    const QString selectionOut = command.has("selection-out") ? QFileInfo(command.value("selection-out")).absoluteFilePath() : QString();
    if (command.has("selection-out")) {
        if (!chosen->graph.makesSelection())
            return Reply::failure(usageProblem(QStringLiteral("%1 makes a picture, not a selection: --selection-out is for a select action.").arg(action.name)));
        if (!command.has("wait"))
            return Reply::failure(usageProblem(QStringLiteral("--selection-out writes the selection when the run ends: add --wait.")));
        if (command.value("selection-out").isEmpty() || QFileInfo(command.value("selection-out")).suffix().compare(QLatin1String("png"), Qt::CaseInsensitive) != 0)
            return Reply::failure(usageProblem(QStringLiteral("--selection-out names a .png file."), command.value("selection-out")));
        if (const QFileInfo there(selectionOut); there.exists() || there.isSymLink())
            return Reply::failure(makeError(QStringLiteral("permission_denied"), QStringLiteral("%1 is there already; Fugue does not replace it.").arg(selectionOut),
                                            QStringLiteral("Pick another name.")));
    }
    // --point x,y (repeatable: several points of ONE object), in canvas pixels. planAct checks them against the canvas and the action; here only their shape.
    static const QRegularExpression pointPattern(QStringLiteral("^(-?[0-9]{1,6}),(-?[0-9]{1,6})$"));
    for (const QString &word : command.options.value(QStringLiteral("point"))) {
        const QRegularExpressionMatch match = pointPattern.match(word);
        if (!match.hasMatch())
            return Reply::failure(usageProblem(QStringLiteral("--point is x,y in canvas pixels, such as 412,300."), word));
        request.include.append(QPoint(match.captured(1).toInt(), match.captured(2).toInt()));
    }
    // --box x1,y1,x2,y2 (once): the EDGES of a rectangle in canvas pixels, corners in any order; a drag past the canvas is cut to it.
    if (command.has("box")) {
        static const QRegularExpression boxPattern(QStringLiteral("^(-?[0-9]{1,6}),(-?[0-9]{1,6}),(-?[0-9]{1,6}),(-?[0-9]{1,6})$"));
        if (command.options.value("box").size() > 1)
            return Reply::failure(usageProblem(QStringLiteral("Give --box once: an action takes one box around one object.")));
        const QRegularExpressionMatch match = boxPattern.match(command.value("box"));
        if (!match.hasMatch())
            return Reply::failure(usageProblem(QStringLiteral("--box is x1,y1,x2,y2 in canvas pixels, such as 120,80,520,640."), command.value("box")));
        request.box = canvas::BoxCorners{QPoint(match.captured(1).toInt(), match.captured(2).toInt()), QPoint(match.captured(3).toInt(), match.captured(4).toInt())};
    }
    if ((command.has("rect") || command.has("selection")) && !takesSelection)
        notes << QStringLiteral("%1 works on the whole picture or the canvas bounds: --rect and --selection are left out.").arg(action.name);
    const bool bounds = action.selection == QLatin1String("bounds");
    if (command.has("expand") || command.has("percent") || command.has("pixels") || command.has("ratio") || command.has("orientation") || command.has("margins")) {
        if (!bounds)
            return Reply::failure(usageProblem(QStringLiteral("--expand, --percent, --pixels, --ratio, --orientation and --margins are for an action that grows the canvas, such as expand; %1 does not.").arg(action.name)));
        if (int(command.has("expand")) + int(command.has("ratio")) + int(command.has("margins")) > 1)
            return Reply::failure(usageProblem(QStringLiteral("Give one way to grow: --expand <side>, --ratio <ratio> or --margins <l,t,r,b>.")));
        if (command.has("percent") && command.has("pixels"))
            return Reply::failure(usageProblem(QStringLiteral("Give --percent or --pixels, not both.")));
        if ((command.has("ratio") || command.has("margins")) && (command.has("percent") || command.has("pixels")))
            return Reply::failure(usageProblem(QStringLiteral("--percent and --pixels go with --expand <side>.")));
        if (command.has("orientation") && !command.has("ratio"))
            return Reply::failure(usageProblem(QStringLiteral("--orientation goes with --ratio.")));
        if (command.has("ratio")) {
            if (!canvas::expandRatios().contains(command.value("ratio"))) {
                Error error = usageProblem(QStringLiteral("--ratio is one of %1.").arg(canvas::expandRatios().join(QStringLiteral(", "))), command.value("ratio"));
                error.valid = QJsonArray::fromStringList(canvas::expandRatios());
                return Reply::failure(error);
            }
            if (command.has("orientation") && !canvas::expandOrientations().contains(command.value("orientation"))) {
                Error error = usageProblem(QStringLiteral("--orientation is landscape or portrait."), command.value("orientation"));
                error.valid = QJsonArray::fromStringList(canvas::expandOrientations());
                return Reply::failure(error);
            }
            request.expand.insert("ratio", command.value("ratio"));
            request.expand.insert("orientation", command.has("orientation") ? command.value("orientation") : QStringLiteral("landscape"));
        } else if (command.has("margins")) {
            // --margins left,top,right,bottom: each pixels (256) or a percent of that axis (25%); 0 leaves a side as it is. Nothing crops.
            static const QRegularExpression marginPattern(QStringLiteral("^[0-9]{1,5}%?$"));
            const QStringList words = command.value("margins").split(QLatin1Char(','));
            if (words.size() != 4 || !std::all_of(words.cbegin(), words.cend(), [&](const QString &word) { return marginPattern.match(word.trimmed()).hasMatch(); }))
                return Reply::failure(usageProblem(QStringLiteral("--margins is left,top,right,bottom, each pixels or a percent, such as 256,0,256,0 or 25%,0,25%,0. Expand never crops: no negative margin."), command.value("margins")));
            request.expand.insert("margins", QVariantMap{{"left", words[0].trimmed()}, {"top", words[1].trimmed()}, {"right", words[2].trimmed()}, {"bottom", words[3].trimmed()}});
        } else {
            request.expand.insert("side", command.value("expand"));
            if (command.has("percent")) {
                const QString percent = command.value("percent");
                if (percent != QLatin1String("25") && percent != QLatin1String("50"))
                    return Reply::failure(usageProblem(QStringLiteral("--percent is 25 or 50."), percent));
                request.expand.insert("percent", percent.toInt());
            }
            if (command.has("pixels")) {
                const Result<qint64> pixels = wholeNumber(command, QStringLiteral("pixels"), 1, 16384);
                if (!pixels)
                    return Reply::failure(pixels.errors());
                request.expand.insert("pixels", int(pixels.value()));
            }
        }
        // A growth in rounds plans each after the last one has landed, so it cannot be queued and left: it needs to wait.
        if (!command.has("wait"))
            if (const Result<canvas::Margins> total = canvas::expandMargins(request.expand, shown->width, shown->height); total)
                if (const QList<canvas::Margins> rounds = canvas::expandRounds(total.value(), shown->width, shown->height); rounds.size() > 1)
                    return Reply::failure(usageProblem(QStringLiteral("This growth takes %1 rounds, each after the last has landed: add --wait.").arg(rounds.size()),
                                                       QStringLiteral("Or grow by less: no side by more than half the picture's size.")));
    }
    const Result<QJsonObject> values = setValues(*chosen, command.options.value("set"), context, &request.nodeSets);
    if (!values)
        return Reply::failure(values.errors());
    for (auto it = values->cbegin(); it != values->cend(); ++it)
        request.values.insert(it.key(), it.value());

    // Where it runs and what the person said yes to (spec 8.3, 8.10), as `fugue run` takes them: --on <name|local|auto> and --provider <name>
    // choose the place, --allow-remote and --over-budget answer the consent and the monthly-budget questions for this run alone, and
    // --fetch-missing (--upload-missing, --use-host-files) is download on run for a host.
    registerProviders(context.registry); // the names --allow-remote and --over-budget take are the configured instances (the compile reports a bad file)
    CompileSettings placement;
    placement.runOn = command.value("on");
    placement.provider = command.value("provider");
    const Result<QJsonObject> allowRemote = allowRemoteFingerprints(command.options.value("allow-remote"), context);
    if (!allowRemote)
        return Reply::failure(allowRemote.errors());
    const Result<QStringList> overBudget = overBudgetNames(command.options.value("over-budget"), context);
    if (!overBudget)
        return Reply::failure(overBudget.errors());
    HostOptions hostOptions;
    hostOptions.available = true;
    hostOptions.fetchMissing = command.has("fetch-missing");
    hostOptions.uploadMissing = command.has("upload-missing");
    hostOptions.useHostFiles = command.has("use-host-files");
    // The models it would run with must be here before anything is changed (Expand grows the canvas first): the ones this computer reads.
    // Placed on a host, the host's list is the question (the run's own check, which `--fetch-missing` answers), not the files here.
    const QString onWhere = effectiveRunOn(placement.runOn, chosen->document.graph.runOn);
    const bool onAHost = !onWhere.isEmpty() && onWhere != QLatin1String("local");
    QList<OnDiskUse> used;
    request.models = [&]() -> Result<Uses> {
        if (onAHost)
            return Uses();
        const Document document = canvas::withValues(*chosen, request.values);
        const bool uses = usesOnDisk(command);
        QList<MissingModel> absent;
        Uses swaps;
        if (uses)
            swaps = usesWhenAllCovered(document, context, &used, &absent);
        else
            absent = missingModels(document, context);
        if (absent.isEmpty())
            return swaps;
        QStringList names;
        for (const MissingModel &model : absent)
            names << model.handle.value(QStringLiteral("name")).toString();
        Error error = makeError(QStringLiteral("model_missing"),
                                QStringLiteral("%1 needs %2 model(s) that are not on this computer: %3.").arg(action.name).arg(absent.size()).arg(names.join(QStringLiteral(", "))),
                                download(*chosen) + QStringLiteral(" (or put the files in the models folder)."));
        if (!uses)
            for (const OnDiskUse &use : lacking(absent, context).uses)
                error.hint += QStringLiteral(" The same model as %1 is on disk as %2: pass --use-on-disk to use it.").arg(use.wanted.value(QStringLiteral("name")).toString(), use.match.path);
        return error;
    };

    const Result<canvas::ActPlan> first = canvas::planAct(*chosen, request);
    if (!first)
        return Reply::failure(first.errors());
    canvas::ActPlan plan = first.value();

    for (const QString &note : std::as_const(notes))
        context.log(note);
    QStringList made;
    QString status = QStringLiteral("ok"), notice, selection, growthNotice;
    Error failure;
    std::optional<Error> notPlaced;
    int finished = 0, started = 0;
    QJsonArray runJson;
    QJsonObject data{{"canvas", canvasId}, {"action", chosen->id}, {"previous", shown->revision}};
    // One round of a growth in rounds, or the one run of anything else: queue its runs, then (with --wait) follow them. The canvas is
    // untouched until a Canvas Write lands. A growth in rounds plans the next round when this one has landed, and takes ALL of them back
    // when any fails or is cancelled.
    for (;;) {
        // Queue every run (they wait for the one GPU in order).
        QList<RunFolder> runs;
        for (const Document &bound : plan.runs) {
            const Result<RunFolder> folder = startBoundRun(bound, chosen->file, context, *allowRemote, placement, {}, *overBudget, BudgetWay::Flag, hostOptions);
            if (!folder) {
                for (const RunFolder &queued : std::as_const(runs))
                    cancelBound(queued, context);
                canvas::takeBackGrowth(plan);
                return Reply::failure(folder.errors());
            }
            runs.append(folder.value());
        }
        started += int(runs.size());
        for (int n = 0; n < runs.size(); ++n) {
            QJsonObject row{{"run", runs.at(n).id()}};
            if (const canvas::ActionInput *seed = action.input(QStringLiteral("seed")); seed && !seed->targets.isEmpty()) {
                const PortRef &target = seed->targets.first();
                row.insert("seed", plan.runs.at(n).graph.nodes.value(target.node).inputs.value(target.port).literal());
            }
            runJson.append(row);
        }
        data.insert("runs", runJson);
        if (!used.isEmpty() && !data.contains("on_disk")) {
            QJsonArray files;
            for (const OnDiskUse &use : std::as_const(used))
                files.append(QJsonObject{{"model", use.wanted.value(QStringLiteral("name"))}, {"file", use.match.path}, {"tier", use.match.tier}, {"other_source", use.match.otherSource}});
            data.insert("on_disk", files);
        }
        if (plan.grew)
            data.insert("expanded", QJsonObject{{"revision", plan.growRevision}, {"width", plan.width}, {"height", plan.height}, {"rounds", plan.rounds}});
        if (!command.has("wait")) {
            data.insert("status", QStringLiteral("queued"));
            QStringList ids;
            for (const RunFolder &run : std::as_const(runs))
                ids << run.id();
            return Reply::success(data, QStringLiteral("Queued %1 run(s) of %2 on %3: %4. `fugue runs status <run>` follows one; --wait blocks until they end.").arg(runs.size()).arg(action.name, canvasId, ids.join(QStringLiteral(", "))));
        }

        installStopHandlers();
        if (plan.rounds > 1)
            context.log(QStringLiteral("Round %1 of %2: the canvas is now %3 x %4.").arg(plan.round).arg(plan.rounds).arg(plan.width).arg(plan.height));
        canvas::ActOutcome outcome(chosen->graph, plan, action.name);
        notPlaced.reset();
        for (int n = 0; n < runs.size(); ++n) {
            int lastPercent = -10;
            QString lastNode;
            const std::function<void(const QJsonObject &)> onEvent = [&](const QJsonObject &event) {
                outcome.note(runs.at(n).id(), event);
                const QString kind = event.value("event").toString(), node = event.value("node").toString();
                const QString prefix = runs.size() > 1 ? QStringLiteral("[%1 of %2] ").arg(n + 1).arg(runs.size()) : QString();
                if (kind == QLatin1String("node.running")) {
                    lastPercent = -10;
                    context.log(prefix + node + QStringLiteral(" ..."));
                } else if (kind == QLatin1String("node.progress")) {
                    const int percent = int(event.value("value").toDouble() * 100);
                    if (node != lastNode || percent >= lastPercent + 10) {
                        lastNode = node;
                        lastPercent = percent;
                        context.log(prefix + node + QStringLiteral(" %1%").arg(percent));
                    }
                } else if (kind == QLatin1String("node.preview")) {
                    context.log(prefix + node + QStringLiteral(" preview frame"));
                } else if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) {
                    context.log(prefix + node + (kind == QLatin1String("node.cached") ? QStringLiteral(" (cached)") : QStringLiteral(" done")));
                }
            };
            const canvas::BatchRunResult result = waitForRun(runs.at(n), context, onEvent);
            const canvas::ActOutcome::RunEnd end =
                outcome.endRun(runs.at(n).id(), result.status, result.code.isEmpty() ? Errors{} : Errors{makeError(result.code, result.message)});
            made << end.made;
            if (!end.selection.isEmpty())
                selection = end.selection;
            if (!end.notice.isEmpty())
                notice = end.notice;
            if (result.status == QLatin1String("ok")) {
                if (end.error)
                    notPlaced = end.error; // its result is not on the canvas: the command says so, as the bar does
                else
                    ++finished;
                continue;
            }
            status = result.status;
            failure = result.status == QLatin1String("cancelled") ? makeError(QStringLiteral("cancelled"), QStringLiteral("Cancelled.")) : *end.error;
            for (int rest = n + 1; rest < runs.size(); ++rest) // one Generate ends as one
                cancelBound(runs.at(rest), context);
            break;
        }
        if (status == QLatin1String("ok") && notPlaced) {
            status = QStringLiteral("failed");
            failure = *notPlaced;
        }
        // An Expand that was cancelled or failed after the canvas grew, or whose result was not placed: the empty strip is taken back when
        // nothing else changed the canvas (#310; the growth stays in the history, Redo brings it back). In rounds, the rounds before it too.
        growthNotice = outcome.finish();
        if (status != QLatin1String("ok") || plan.later.isEmpty())
            break;
        const Result<canvas::ActPlan> next = canvas::planNextRound(*chosen, request, plan, outcome.landed());
        if (!next) {
            status = QStringLiteral("failed");
            failure = next.error();
            const Result<canvas::CanvasInfo> now = store.info(canvasId);
            if (now && now->head == plan.base)
                growthNotice = canvas::growthTakenBack(action.name, false);
            break;
        }
        plan = next.value();
    }

    const Result<canvas::CanvasInfo> info = store.info(canvasId);
    QJsonArray layers;
    QString head = shown->revision;
    if (info && !info->head.isEmpty()) {
        head = info->head;
        const Result<canvas::Revision> after = store.revision(canvasId, head);
        const Result<canvas::Tree> afterTree = after ? store.tree(after->tree) : Result<canvas::Tree>(after.errors());
        if (afterTree) {
            QStringList before;
            for (const canvas::LayerRecord &layer : tree->layers)
                before << layer.name;
            for (const canvas::LayerRecord &layer : afterTree->layers)
                if (!before.removeOne(layer.name))
                    layers.append(QJsonObject{{"name", layer.name}, {"visible", layer.visible}});
        }
    }
    data.insert("status", status);
    data.insert("head", head);
    data.insert("layers", layers);
    if (!made.isEmpty())
        data.insert("canvases", QJsonArray::fromStringList(made));
    if (!selection.isEmpty())
        data.insert("selection", selection);
    if (!notice.isEmpty())
        data.insert("notice", notice);
    if (status == QLatin1String("ok") && !selectionOut.isEmpty() && !selection.isEmpty()) {
        // The stored selection as a picture: read back by its hash, so the file is what `--selection <hash>` would use.
        const Result<mask::MaskPaint> stored = store.selection(selection);
        const Result<QByteArray> png = stored ? stored->toPng() : Result<QByteArray>(stored.errors());
        if (!png)
            return Reply::failure(png.errors());
        if (const Errors written = createFile(selectionOut, png.value(), QStringLiteral("the selection")); hasErrors(written))
            return Reply::failure(written);
        data.insert("selection_file", selectionOut);
    }
    if (status != QLatin1String("ok")) {
        failure.message += QStringLiteral(" (%1 of %2 run(s) finished.)").arg(finished).arg(started);
        if (!growthNotice.isEmpty())
            failure.message += QLatin1Char(' ') + growthNotice;
        return Reply::failure(failure);
    }
    QStringList names;
    for (const QJsonValue &layer : layers)
        names << QStringLiteral("\"%1\"").arg(layer.toObject().value("name").toString());
    QString text = made.isEmpty() ? QStringLiteral("%1 on %2: head is now %3.").arg(action.name, canvasId, head)
                                  : QStringLiteral("%1 made canvas %2 (%3 is as it was).").arg(action.name, made.join(QStringLiteral(", ")), canvasId);
    if (!selection.isEmpty())
        text = QStringLiteral("%1 on %2: selection %3 (the canvas is as it was).").arg(action.name, canvasId, selection);
    if (!names.isEmpty())
        text += QStringLiteral(" New layer(s): %1.").arg(names.join(QStringLiteral(", ")));
    if (!notice.isEmpty())
        text += QLatin1Char(' ') + notice;
    return Reply::success(data, text);
}

// `fugue canvas places <action>` (#847 slice 6): where the action can run, and what each place says of it. The places are the window's Run on
// (engine/run_targets.h workflowTargets: Automatic, This computer, each paired or SSH host, each RunPod instance, in the person's order) and a cloud
// service that can run every provider node of the action (`--provider`). For each: whether it answers, and for a host or a pod the models of the action
// it lacks (the readiness plan with that Run on: what the host gets by itself from the source is `fetchable`) and what it would cost on the paid
// services, from the same estimate and monthly budget `fugue run` checks (`cost`, `budget`). Nothing is started, fetched or changed.
namespace {

// What the instances say of themselves, within `limitMs`: one that has not answered by then is `provider_unreachable`. An answer after the limit
// lands in the shared state, never in this frame, and quits no loop (as cli/app.cpp's paired placement waits).
QList<Candidate> describedWithin(const QList<ProviderInstance> &instances, int limitMs) {
    struct Wait {
        std::optional<QList<Candidate>> found;
        QPointer<QEventLoop> loop;
    };
    const auto wait = std::make_shared<Wait>();
    QEventLoop loop;
    wait->loop = &loop;
    describeCandidates(instances, [wait](QList<Candidate> candidates) {
        wait->found = std::move(candidates);
        if (wait->loop)
            wait->loop->quit();
    });
    QTimer limit;
    limit.setSingleShot(true);
    QObject::connect(&limit, &QTimer::timeout, &loop, &QEventLoop::quit);
    limit.start(limitMs);
    if (!wait->found)
        loop.exec();
    wait->loop = nullptr;
    if (wait->found)
        return *wait->found;
    QList<Candidate> found;
    for (const ProviderInstance &instance : instances) {
        Candidate candidate;
        candidate.instance = instance;
        candidate.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 did not answer in %2 seconds.").arg(instance.name).arg(limitMs / 1000)));
        found.append(candidate);
    }
    return found;
}

// The paired hosts' model lists, asked again now (the kept list of a host that is stale tells what it had). A host that does not answer keeps its old one.
void refreshHostLists(const QList<ProviderInstance> &instances, const QStringList &names, int limitMs) {
    struct Wait {
        int left = 0;
        QPointer<QEventLoop> loop;
    };
    const auto wait = std::make_shared<Wait>();
    QEventLoop loop;
    wait->loop = &loop;
    for (const ProviderInstance &instance : instances)
        if (names.contains(instance.name) && instance.enabled && isPairedHelper(instance)) {
            ++wait->left;
            HostModelCache::shared().refresh(instance, false, {}, [wait](const HostModelList &) {
                if (--wait->left == 0 && wait->loop)
                    wait->loop->quit();
            });
        }
    if (wait->left > 0) {
        QTimer limit;
        limit.setSingleShot(true);
        QObject::connect(&limit, &QTimer::timeout, &loop, &QEventLoop::quit);
        limit.start(limitMs);
        loop.exec();
    }
    wait->loop = nullptr;
}

// The models of the action at a host or a pod: what the run lacks there and what `--fetch-missing` alone gets, decided by the run's own check
// (compile_step.cpp remoteConsentProblems and hostDownloadProblems, as `canvas act --on <place>` makes it) as a look that asks, fetches and sends
// nothing; the licences and the models nodes that stay here lack come from the readiness plan of the window's Run on.
QJsonObject modelsAt(const ActionEntry &e, const QString &place, Context &context) {
    ReadinessRequest request = requestFor(e.document, context.registry, e.carried, QFileInfo(e.file).absolutePath());
    request.runOn = place;
    const ReadinessPlan readiness = readinessPlanFor(request, context);
    int here = 0;
    QStringList licenses;
    for (const ReadinessModel &model : readiness.models) {
        if (!model.hostOnly)
            ++here;
        else if (!model.license.isEmpty() && !licenses.contains(model.license))
            licenses << model.license;
    }
    QJsonArray problems;
    QJsonArray hostFiles; // the host's own files of the models' names that the person may say yes to ("Use it?")
    int missing = 0, fetchable = 0, unknownSizes = 0;
    qint64 bytes = 0;
    CompileSettings settings;
    settings.runOn = place;
    const Compilation compilation = compileDocument(e.document, context.registry, settings);
    if (!compilation.ok()) {
        for (const Error &problem : compilation.errors())
            problems.append(problem.message);
    } else {
        FetchMissing look;
        look.offered = true;
        look.allowed = true; // what --fetch-missing would get; the uploads and the host's own files stay the person's choice
        look.documentModels = e.document.recordedModels();
        HostDownloadPlan plan;
        look.planned = &plan;
        const Result<QJsonObject> asIfAllowed = allowRemoteFingerprints({place}, context); // a look sends nothing: the consent is the run's question
        const Errors refused = remoteConsentProblems(*compilation, context, e.file, asIfAllowed ? *asIfAllowed : QJsonObject(), look);
        for (const Error &problem : refused)
            problems.append(problem.message);
        for (const HostDownload &item : std::as_const(plan.items)) {
            if (item.present)
                continue;
            ++missing;
            if (!item.sameName && !item.uploadable && item.downloadable()) {
                ++fetchable;
                if (item.size >= 0)
                    bytes += item.size;
                else
                    ++unknownSizes;
            } else if (item.sameName && item.downloadable()) {
                hostFiles.append(QJsonObject{{"model", item.model}, {"file", item.hostFile}, {"size", double(item.hostSize)}});
            } else if (item.sameName) {
                problems.append(QStringLiteral("%1 has a file named %2, and %3").arg(item.host, item.hostFile, item.why));
            } else if (item.uploadable) {
                problems.append(QStringLiteral("%1 cannot get %2 itself (no source is known): this computer can send it (Run on in Fugue's window, or "
                                               "`--upload-missing`).").arg(item.host, item.model));
            } else {
                problems.append(QStringLiteral("%1 cannot get %2: %3").arg(item.host, item.model, item.why));
            }
        }
    }
    for (const Error &problem : readiness.problems)
        problems.append(problem.message);
    return QJsonObject{{"total", int(modelsThatRun(e.document).size())}, {"missing", missing}, {"missing_here", here}, {"fetchable", fetchable},
                       {"size_bytes", double(bytes)}, {"unknown_sizes", unknownSizes}, {"licenses", QJsonArray::fromStringList(licenses)},
                       {"problems", problems}, {"host_files", hostFiles}};
}

} // namespace

Reply canvasPlaces(const Command &command, Context &context) {
    const QString actionId = command.positionals.at(0);
    const QList<ActionEntry> entries = allActions(context, QFileInfo(actionId).isFile() ? actionId : QString());
    const ActionEntry *chosen = find(entries, QFileInfo(actionId).isFile() ? QFileInfo(actionId).completeBaseName() : actionId);
    if (!chosen) {
        Error error = makeError(QStringLiteral("file_not_found"), QStringLiteral("There is no action %1.").arg(actionId),
                                QStringLiteral("`fugue canvas actions` lists the actions; give one's id."));
        for (const ActionEntry &e : entries)
            error.valid.append(e.id);
        return Reply::failure(error);
    }
    // The values the run will bind (`--set`, as `canvas act` takes them: the panel's Model chooser sends `--set model=<file>`), so a place's models
    // and cost are those of the run that will go, not the action's own.
    ActionEntry bound = *chosen;
    {
        QList<canvas::NodeSet> nodeSets;
        const Result<QJsonObject> values = setValues(*chosen, command.options.value("set"), context, &nodeSets);
        if (!values)
            return Reply::failure(values.errors());
        bound.document = canvas::withValues(*chosen, *values);
        for (const canvas::NodeSet &set : std::as_const(nodeSets)) {
            if (!bound.document.graph.nodes.contains(set.node))
                return Reply::failure(usageProblem(QStringLiteral("%1 has no node %2.").arg(nameOf(*chosen), set.node)));
            bound.document.graph.nodes[set.node].inputs.insert(set.input, InputValue::fromJson(set.value));
        }
    }
    if (const Errors problems = registerProviders(context.registry); hasErrors(problems))
        return Reply::failure(problems);
    const QList<ProviderInstance> instances = registeredInstances(context.registry);
    const QList<Candidate> candidates = describedWithin(instances, 8000);
    // What each provider node of the action asks for: a cloud service is a place only when it can serve all of them.
    QList<QStringList> needs;
    for (auto node = bound.document.graph.nodes.cbegin(); node != bound.document.graph.nodes.cend(); ++node) {
        const NodeType *type = context.registry.nodeType(node->type);
        if (!type || type->capabilities.isUndefined() || node->mode == NodeMode::Bypass) // a bypassed node (a stage the --set turned off) asks no service
            continue;
        QStringList anyOf;
        const QJsonValue raw = type->capabilities;
        for (const QJsonValue &item : raw.isArray() ? raw.toArray() : QJsonArray{raw})
            if (item.isString())
                anyOf << item.toString();
        if (!anyOf.isEmpty())
            needs << anyOf;
    }
    const bool localHelper = localHelperInstalled();
    QList<RunTarget> targets = workflowTargets(candidates, localHelper);
    for (const Candidate &candidate : candidates)
        if (candidate.instance.enabled && targetKind(candidate.instance) == QLatin1String("cloud") && canRunAll(candidate, needs))
            targets.append({candidate.instance.name, QStringLiteral("cloud"), targetState(candidate), candidate.instance.name});
    QStringList hosts;
    for (const RunTarget &target : std::as_const(targets))
        if (target.kind == QLatin1String("host") && target.state == QLatin1String("ready"))
            hosts << target.name; // one that did not answer is not asked twice
    refreshHostLists(instances, hosts, 8000);

    // Automatic follows the action's Run on, else this computer's "Run AI nodes on" (#941): say where, when it is not left to the run.
    const QString applies = effectiveRunOn({}, bound.document.graph.runOn);
    QJsonArray places;
    QStringList lines;
    for (const RunTarget &target : std::as_const(targets)) {
        QJsonObject place{{"name", target.name}, {"kind", target.kind}, {"state", target.state}, {"billed", target.kind == QLatin1String("runpod")}};
        if (target.kind == QLatin1String("auto") && !applies.isEmpty()) {
            place.insert("default", applies);
            place.insert("default_by", bound.document.graph.runOn.isEmpty() ? QStringLiteral("computer") : QStringLiteral("action"));
        }
        const Candidate *candidate = nullptr;
        for (const Candidate &each : candidates)
            if (each.instance.name == target.name)
                candidate = &each;
        // This computer with no Fugue helper: nothing here runs a stage, so Automatic goes to the place a Run on names, else to one that can
        // (owner's test, 2026-12-08).
        if (target.kind == QLatin1String("local") && !localHelper)
            place.insert("reason", noHelperText());
        if (target.kind == QLatin1String("auto") && !localHelper) {
            const QString where = applies.isEmpty()                   ? QStringLiteral(" Automatic runs AI work on a host or service that can.")
                                  : applies == QLatin1String("local") ? QString()
                                                                      : QStringLiteral(" Automatic runs AI work on %1.").arg(applies);
            place.insert("reason", noHelperText() + where);
        }
        if (candidate && target.state != QLatin1String("ready")) {
            place.insert("reason", target.state == QLatin1String("not_running")
                                       ? QStringLiteral("%1 has no pod up. Start it first (`fugue runpod start`); it bills while it is up.").arg(target.name)
                                       : candidate->description.ok() ? QString() : candidate->description.error().message);
        }
        if (candidate && placementOf(candidate->instance) == Placement::OffMachine) {
            // Off this computer and the person's own network (a cloud service, a RunPod pod, an SSH host out there), judged as the run's consent
            // check judges it: the pictures and words go there, and the person's kept yes (remote-consent.json) or this run's --allow-remote lets them.
            place.insert("off_machine", true);
            place.insert("allowed", RemoteConsent().isAllowed(candidate->instance));
        }
        const bool away = target.kind == QLatin1String("host") || target.kind == QLatin1String("runpod");
        if (away && target.state == QLatin1String("ready"))
            place.insert("models", modelsAt(bound, target.name, context));
        // What it would cost there: the action's workflow with the run's values, placed as the run would be, checked and priced as `fugue validate` does.
        Document placed = bound.document;
        if (target.kind == QLatin1String("cloud"))
            placed.graph.provider = target.name;
        else if (!target.name.isEmpty())
            placed.graph.runOn = target.name;
        if (target.state == QLatin1String("ready") || target.kind == QLatin1String("auto") || target.kind == QLatin1String("local")) {
            const Validation validation = validateDocument(placed, context, bound.file);
            if (validation.cost.hasEstimate()) {
                place.insert("cost", validation.cost.toJson());
                const BudgetVerdict verdict = budgetVerdict(validation.cost, context, {}, BudgetWay::Settings);
                if (!verdict.figures.isEmpty())
                    place.insert("budget", verdict.toJson());
            }
        }
        places.append(place);
        lines << QStringLiteral("%1  %2  %3").arg(target.name.isEmpty() ? QStringLiteral("(automatic)") : target.name, target.kind, target.state);
    }
    return Reply::success(QJsonObject{{"action", chosen->id}, {"places", places}}, lines.join('\n'));
}

} // namespace fugue::cli
