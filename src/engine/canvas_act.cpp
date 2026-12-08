#include "engine/canvas_act.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QSet>

#include <algorithm>
#include <cmath>

#include "engine/canvas_layer_ops.h"
#include "engine/canvas_router.h"
#include "engine/canvas_store.h"
#include "engine/mask_paint.h"
#include "engine/new_canvas.h"
#include "engine/edge_fill.h"
#include "engine/registry.h"

namespace fugue::canvas {

namespace {

Error refused(const QString &message, const QString &hint = {}) { return makeError(QStringLiteral("act_refused"), message, hint); }

// The rectangle held inside the canvas.
RouteRect clamped(const RouteRect &r, int width, int height) {
    const int left = std::clamp(r.x, 0, width), top = std::clamp(r.y, 0, height);
    const int right = std::clamp(r.x + r.width, 0, width), bottom = std::clamp(r.y + r.height, 0, height);
    return {left, top, right - left, bottom - top};
}

} // namespace

QVariantList packNeeds(const Document &document, const QList<CarriedPack> &carried, const Registry &registry) {
    QVariantList needs;
    for (const QString &pack : packsNeeded(document, registry)) {
        const auto folder = std::find_if(carried.cbegin(), carried.cend(), [&](const CarriedPack &c) { return c.id == pack; });
        const QJsonObject recorded = document.requirements.value(QStringLiteral("packs")).toObject().value(pack).toObject();
        QString source, ref, name = recorded.value(QStringLiteral("name")).toString();
        if (folder != carried.cend()) {
            source = folder->folder;
            if (!folder->name.isEmpty())
                name = folder->name;
        } else if (registry.packVersion(pack).isEmpty()) {
            source = recorded.value(QStringLiteral("source")).toString();
            ref = recorded.value(QStringLiteral("ref")).toString();
        }
        needs << QVariantMap{{"id", pack}, {"name", packTitle(pack, name)}, {"source", source}, {"ref", ref}};
    }
    return needs;
}

QList<ActionEntry> collectActions(const QList<ActionSource> &sources, const Registry &registry) {
    QList<ActionEntry> entries;
    QSet<QString> seen;
    for (const ActionSource &source : sources) {
        if (seen.contains(source.id))
            continue;
        QFile file(source.file);
        const Result<Document> loaded = file.open(QIODevice::ReadOnly) ? Document::load(file.readAll())
                                                                      : Result<Document>(makeError("file_not_found", source.file));
        if (!loaded)
            continue; // not a workflow: not an action either
        ActionEntry entry;
        entry.id = source.id;
        entry.file = source.file;
        entry.library = source.library;
        entry.document = loaded.value();
        entry.carried = source.carried;
        entry.own = source.own;
        entry.needPacks = packNeeds(entry.document, source.carried, registry);
        const Result<std::optional<Action>> action = actionOf(entry.document);
        if (action && !action->has_value())
            continue; // a plain workflow: it never hides an action of the same id
        seen.insert(entry.id);
        if (!action) {
            entry.broken = action.error().code == QLatin1String("unsupported_format_version") ? QCoreApplication::translate("CanvasActions", "Needs a newer Fugue.") : action.error().message;
        } else {
            entry.action = **action;
            // The inputs that point into a node of a pack that is not installed wait for the pack: the action is listed with the
            // offer to install it, not as broken.
            Action visible = **action;
            if (!entry.needPacks.isEmpty())
                visible.inputs.removeIf([&](const ActionInput &input) {
                    return std::any_of(input.targets.cbegin(), input.targets.cend(), [&](const PortRef &target) {
                        const auto node = entry.document.graph.nodes.constFind(target.node);
                        return node != entry.document.graph.nodes.cend() && !entry.document.groups.contains(node->type) &&
                               !registry.nodeType(node->type);
                    });
                });
            const Result<ActionGraph> graph = checkAction(visible, entry.document, registry);
            if (graph) {
                entry.graph = graph.value();
                for (const Error &warning : graph.warnings())
                    entry.warned << warning.message;
            } else {
                entry.broken = graph.error().message;
            }
        }
        entries << entry;
    }
    return entries;
}

std::optional<Error> notRunnable(const ActionEntry &entry) {
    if (!entry.broken.isEmpty() || !entry.action)
        return makeError(QStringLiteral("action_invalid"), entry.broken);
    if (!entry.needPacks.isEmpty()) {
        const QString pack = entry.needPacks.first().toMap().value("name").toString();
        return makeError(QStringLiteral("pack_missing"), QCoreApplication::translate("CanvasActions", "%1 needs the %2 pack, which is not installed here. Install it first.").arg(entry.action->name, pack));
    }
    return std::nullopt;
}

std::optional<Error> makesSelectionSo(const ActionGraph &graph, const QString &actionName, PictureOnly what) {
    if (!graph.makesSelection())
        return std::nullopt;
    switch (what) {
    case PictureOnly::Count:
        return refused(QCoreApplication::translate("CanvasActions", "%1 makes a selection, one at a time. Set Count to 1.").arg(actionName), QStringLiteral("Give --count 1."));
    case PictureOnly::Live:
        return refused(QCoreApplication::translate("CanvasActions", "%1 makes a selection, so there is no picture to preview.").arg(actionName));
    case PictureOnly::Batch:
        break;
    }
    return makeError(QStringLiteral("action_invalid"), QCoreApplication::translate("CanvasActions", "%1 makes a selection, so it cannot run over a folder.").arg(actionName));
}

bool inPopover(const ActionInput &input) {
    return input.role != QLatin1String("prompt") && input.role != QLatin1String("seed") && input.role != QLatin1String("layer") && !isClickRole(input.role);
}

Document withValues(const ActionEntry &entry, const QJsonObject &values) {
    Document document = entry.document;
    if (!entry.action)
        return document;
    // The stages the values switch off are bypassed, as bindAction does: a stage that is off needs none of its models.
    QMap<QString, QJsonValue> byKey;
    for (auto it = values.begin(); it != values.end(); ++it)
        byKey.insert(it.key(), it.value());
    bindModes(document, entry.action->inputs, byKey);
    for (const ActionInput &input : entry.action->inputs) {
        // What a run would use: the given value, else the block's default (else the file's own, which stays).
        QJsonValue value = values.contains(input.key()) ? values.value(input.key()) : input.defaultValue;
        if (isSwitch(input))
            value = switchIsOn(input, entry.document, value); // on or off, whichever words gave it, as bindAction puts it in the targets
        if (input.choiceValues || !inPopover(input) || value.isUndefined())
            continue;
        for (const PortRef &target : input.targets)
            if (document.graph.nodes.contains(target.node))
                document.graph.nodes[target.node].inputs.insert(target.port, InputValue::fromJson(value));
    }
    return document;
}

bool cannotRunNow(const QString &code) {
    static const QStringList codes{"capability_unavailable", "model_not_running", "model_missing", "provider_unreachable",
                                   "unknown_provider"};
    return codes.contains(code);
}

QString plainWords(const Error &error, const QString &actionName, const QString &host) {
    if (error.code == QLatin1String("mask_empty"))
        return QCoreApplication::translate("CanvasActions", "The selection is empty. Draw one, then Generate.");
    if (cannotRunNow(error.code) && !host.isEmpty()) // where it ran, never "this computer" (owner's test, 2026-12-08)
        return error.code == QLatin1String("model_missing") ? QCoreApplication::translate("CanvasActions", "%1 does not have a model %2 needs.").arg(host, actionName)
                                                            : QCoreApplication::translate("CanvasActions", "%1 cannot run %2 now.").arg(host, actionName);
    if (cannotRunNow(error.code))
        return QCoreApplication::translate("CanvasActions", "No model on this computer can run %1.").arg(actionName);
    if (error.code == QLatin1String("pack_untrusted"))
        return QCoreApplication::translate("CanvasActions", "%1 uses a pack that is installed but not allowed to run. Allow it in Settings > Packs, then run it again.").arg(actionName);
    if (error.code == QLatin1String("out_of_memory"))
        return QCoreApplication::translate("CanvasActions", "Not enough GPU memory. Try a smaller selection.");
    if (error.code == QLatin1String("input_invalid") && error.message.contains(QLatin1String(" is locked: ")))
        return QCoreApplication::translate("CanvasActions", "The layer is locked, so %1 cannot change its mask. Unlock it in the Layers panel, then try again.").arg(actionName);
    if (error.code == QLatin1String("points_outside"))
        return QCoreApplication::translate("CanvasActions", "That is outside the picture area this action reads.");
    if (error.code == QLatin1String("stitch_mismatch"))
        return QCoreApplication::translate("CanvasActions", "The action's workflow returned a picture of another shape.");
    if (error.code == QLatin1String("canvas_conflict") || error.code == QLatin1String("canvas_head_moved"))
        return QCoreApplication::translate("CanvasActions", "The canvas changed size while this ran, so nothing was written. Run again.");
    return error.message;
}

Result<PlacedAgain> placeWriteAgain(const QString &canvas, const QString &revision) {
    CanvasStore store = CanvasStore::forSession();
    for (int attempt = 0; attempt < 4; ++attempt) {
        const Result<Accepted> placed = store.accept(canvas, revision);
        if (placed && placed->moved)
            return PlacedAgain{true, {}};
        if (placed)
            continue; // the head moved meanwhile: try again on the new one
        if (placed.error().code == QLatin1String("canvas_not_candidate")) {
            // Still on the head: the cache was right, and nothing new can come of the same prompt, seed and selection.
            QString layer;
            if (const Result<Revision> found = store.revision(canvas, revision))
                if (const Result<Tree> tree = store.tree(found->tree); tree && !tree->layers.empty())
                    layer = tree->layers.back().name;
            return PlacedAgain{false, layer};
        }
        return placed.errors();
    }
    return PlacedAgain{false, {}};
}

Result<Shown> shownOf(const QString &canvasId, const QString &ref) {
    const CanvasStore store = CanvasStore::forSession();
    const Result<QString> full = store.resolve(canvasId, ref.isEmpty() ? QStringLiteral("head") : ref);
    if (!full)
        return full.errors();
    const Result<Revision> revision = store.revision(canvasId, full.value());
    if (!revision)
        return revision.errors();
    const Result<Tree> tree = store.tree(revision->tree);
    if (!tree)
        return tree.errors();
    return Shown{full.value(), tree->width, tree->height};
}

bool takeBackGrowth(const ActPlan &plan) {
    if (!plan.grew || plan.chain.isEmpty())
        return false;
    CanvasStore store = CanvasStore::forSession();
    const Result<CanvasInfo> info = store.info(plan.canvas);
    if (!info)
        return false;
    // Only when every revision from the head back to the base is one the growth made: a variation that landed on the last round, or a
    // person's edit (also one a round's Write was put on top of), is not ours to undo. Checked whole before anything moves.
    qsizetype steps = 0;
    for (QString at = info->head; at != plan.base; ++steps) {
        if (!plan.chain.contains(at) || steps > plan.chain.size())
            return false;
        const Result<Revision> revision = store.revision(plan.canvas, at);
        if (!revision)
            return false;
        at = revision->parent;
    }
    QString head = info->head;
    // undo() is a compare-and-swap on the head: it moves only when the head is still `head`. One step for each revision of the growth.
    for (qsizetype step = 0; step < steps; ++step) {
        const Result<HeadMove> undone = store.undo(plan.canvas, head);
        if (!undone || !undone->moved)
            return false;
        head = undone->head;
    }
    return steps > 0 && head == plan.base;
}

QString growthTakenBack(const QString &actionName, bool cancelled) {
    return cancelled ? QCoreApplication::translate("CanvasActions", "The canvas is back to its size: %1 was cancelled.").arg(actionName)
                     : QCoreApplication::translate("CanvasActions", "The canvas is back to its size: %1 did not finish.").arg(actionName);
}

Result<ActPlan> planAct(const ActionEntry &entry, const ActRequest &request) {
    if (const std::optional<Error> why = notRunnable(entry))
        return *why;
    const Action &action = *entry.action;
    const QString id = entry.id;
    const Result<Shown> shown = shownOf(request.canvas, request.revision);
    if (!shown)
        return shown.errors();
    if (request.count > 1)
        if (const std::optional<Error> why = makesSelectionSo(entry.graph, action.name, PictureOnly::Count))
            return *why;
    const QString prompt = request.prompt.trimmed();
    std::optional<RouteRect> rect = request.rect;

    RouteInput in;
    in.canvasWidth = shown->width;
    in.canvasHeight = shown->height;
    in.selection = rect;
    in.hasPrompt = !prompt.isEmpty();
    Route routed = routeAction(in);

    // An action on the canvas bounds (Expand) ignores the selection: it grows the canvas by the side and the amount asked for.
    const bool bounds = action.selection == QLatin1String("bounds");
    // `none` (Upscale) takes the whole picture: a rectangle or a painted selection is left out, not read.
    const bool whole = action.selection == QLatin1String("none");
    if (whole)
        rect.reset();
    // Expand's rounds: the growth asked for, cut so that no side grows by more than about half in one round; this call plans the first.
    std::optional<RouteRect> grown;
    QList<Margins> rounds;
    if (bounds) {
        if (request.carry) {
            rounds = request.carry->rounds;
        } else {
            const Result<Margins> total = expandMargins(request.expand, shown->width, shown->height);
            if (!total)
                return total.errors();
            rounds = expandRounds(total.value(), shown->width, shown->height);
            const RouteRect all = grownBounds(total.value(), shown->width, shown->height);
            if (const QString why = mask::canvasSizeProblem(all.width, all.height); !why.isEmpty())
                return refused(QCoreApplication::translate("CanvasActions", "The canvas would be %1 x %2 px. %3").arg(all.width).arg(all.height).arg(why), QStringLiteral("Grow it by less."));
        }
        if (rounds.isEmpty())
            return refused(QCoreApplication::translate("CanvasActions", "There is nothing to grow: every margin is 0."));
        grown = grownBounds(rounds.first(), shown->width, shown->height);
        rect.reset();
    }
    if (rect) {
        rect = clamped(*rect, shown->width, shown->height);
        in.selection = rect;
        routed = routeAction(in);
    }
    if (action.selection == QLatin1String("required") && !rect && request.selection.isEmpty() && !bounds)
        return refused(QCoreApplication::translate("CanvasActions", "Select an area first."), QStringLiteral("Give --rect x,y,w,h or --selection <mask.png>."));
    // The router decides for pictures (what a fill needs around it, what is too small to redraw): a select action only needs an area,
    // and its Region keeps the workflow's own padding and scale.
    const bool selects = entry.graph.makesSelection();
    const double selected = rect ? double(rect->width) * rect->height : 0;
    if (rect && !selects && routed.action == RouteAction::None && selected >= RouteTuning{}.minSelectedPixels) // not empty: the router says why not
        return refused(QString::fromStdString(routed.reasons.front()), QStringLiteral("Give --prompt <text>."));
    if (rect && (selects ? selected < 1 : routed.action == RouteAction::None))
        return makeError(QStringLiteral("mask_empty"), QCoreApplication::translate("CanvasActions", "The selection is empty. Draw one, then Generate."));
    if (action.needsPrompt() && prompt.isEmpty())
        return refused(entry.graph.makesSelection() ? QCoreApplication::translate("CanvasActions", "Type what to select.")
                                                    : QCoreApplication::translate("CanvasActions", "Type what to put in the selection, then Generate."),
                       QStringLiteral("Give --prompt <text>."));
    // A click's points and a drag's box (#238): those of an action that takes a click are checked against the canvas now; any other is not given them.
    std::optional<PointPrompt> points;
    if (entry.graph.takesClick()) {
        const Result<PointPrompt> made = PointPrompt::make(request.include, request.box, QSize(shown->width, shown->height));
        if (!made)
            return made.errors();
        points = made.value();
    } else if (!request.include.isEmpty() || request.box) {
        return refused(QCoreApplication::translate("CanvasActions", "%1 takes no points: nothing in it reads a click.").arg(action.name),
                       QStringLiteral("Leave --point and --box out."));
    }
    for (const NodeSet &set : request.nodeSets) {
        if (!entry.document.graph.nodes.contains(set.node))
            return refused(QStringLiteral("%1 has no node %2.").arg(action.name, set.node));
        if (belongsToRun(entry.graph, entry.document, {set.node, set.input}))
            return refused(set.node == entry.graph.points
                               ? QCoreApplication::translate("CanvasActions", "%1 cannot be set: %2 fills it in from the click.").arg(set.node + QLatin1Char('.') + set.input, action.name)
                               : QCoreApplication::translate("CanvasActions", "%1 cannot be set: the canvas and the selection %2 runs on fill it in.").arg(set.node + QLatin1Char('.') + set.input, action.name),
                           set.node == entry.graph.points ? QStringLiteral("Give --point x,y or --box x1,y1,x2,y2.")
                                                          : QStringLiteral("Give --rect or --selection, and the canvas as the command's first word."));
    }
    ActionBinding binding;
    binding.canvas = request.canvas;
    binding.revision = shown->revision;
    binding.rect = rect;
    binding.selection = bounds || whole ? QString() : request.selection; // Expand's ring of several sides is set below
    binding.layer = request.layer.trimmed();
    binding.points = points;
    // An action with a layer role works on the current layer (Remove background: its mask): that layer's name goes into every target
    // of the role (Canvas Region's Layer, Canvas Write's Onto), and Region keeps its own padding and scale: the layer whole, as it is.
    const bool onLayer = action.input(QStringLiteral("layer")) != nullptr;
    if (onLayer) {
        const QString current = request.currentLayer.trimmed();
        if (current.isEmpty())
            return refused(QCoreApplication::translate("CanvasActions", "Select a layer first: click one in the Layers panel."), QStringLiteral("Give --layer <name|position>."));
        binding.layer.clear();
        binding.values.insert(QStringLiteral("layer"), current);
    }
    // A Write onto the layer's own pixels (#314): the layer must be one with pixels, said now and not after the sampler ran, and variations
    // would race (all start from this revision; the first one lands, the others find the layer changed), so Count stays 1.
    bool onPixels = false;
    if (onLayer)
        for (const PortRef &target : action.input(QStringLiteral("layer"))->targets)
            onPixels = onPixels || (target.port == QLatin1String("onto_pixels") && entry.document.graph.nodes.value(target.node).type == QLatin1String("fugue/canvas-write"));
    if (onPixels) {
        if (request.count > 1)
            return refused(QCoreApplication::translate("CanvasActions", "%1 changes the layer's own pixels, so it makes one result at a time. Set Count to 1.").arg(action.name), QStringLiteral("Give --count 1."));
        const Result<Tree> tree = CanvasStore::forSession().loadTree(request.canvas, shown->revision);
        if (!tree)
            return tree.errors();
        const std::vector<LayerFace> faces = layerFaces(tree.value());
        const int at = topLayerNamed(faces, request.currentLayer.trimmed());
        if (at < 0)
            return makeError(QStringLiteral("input_invalid"), QCoreApplication::translate("CanvasActions", "The canvas has no layer named \"%1\" at this revision.").arg(request.currentLayer.trimmed().left(60)));
        if (const QString why = noPixelsReason(faces[size_t(at)]); !why.isEmpty())
            return makeError(QStringLiteral("input_invalid"), why);
    }
    // An action that does not read the picture under the selection (Create layer: a new picture in the selection's box, else the whole picture)
    // wants the selection as it is, as a select action does: its Region keeps the workflow's own padding and scale.
    if (routed.action != RouteAction::None && !onLayer && !selects && readsTheArea(entry.document, entry.graph.region)) {
        binding.padding = routed.padding;
        binding.scale = routed.scale;
    }
    // Remove continues its surroundings, so it wants the router's Remove margin even when a prompt routed the pick elsewhere.
    if (id == QLatin1String("remove") && !bounds)
        binding.padding = std::max(binding.padding.value_or(0), RouteTuning{}.removeMinPadding);
    // The last check: the caller may read files for it, which a run refused for anything else never needs. A later round of a growth is
    // given the files of the first.
    Uses uses;
    if (request.carry) {
        uses = request.carry->uses;
    } else if (request.models) {
        const Result<Uses> found = request.models();
        if (!found)
            return found.errors();
        uses = found.value();
    }

    ActPlan plan;
    plan.canvas = request.canvas;
    plan.width = shown->width;
    plan.height = shown->height;
    plan.uses = uses;
    if (bounds) {
        // The canvas grows first (one revision, undone in one step, with the new area pre-filled as a layer), then the
        // action's Region reads the grown canvas: the new strip plus the overlap, with the router's context beside it.
        RouteInput grow;
        grow.canvasWidth = shown->width;
        grow.canvasHeight = shown->height;
        grow.resize = grown;
        grow.hasPrompt = !prompt.isEmpty();
        const Route expanded = routeAction(grow);
        // Several sides: what is redrawn is the ring of new border (and a little of the old picture), not the rectangle that holds it,
        // which would take in all of the old picture. It is a mask selection of the grown canvas, made before anything is changed.
        QString ring;
        if (expanded.strips.size() > 1) {
            mask::MaskPaint painted(grown->width, grown->height);
            for (const RouteRect &strip : expanded.strips)
                painted.fillRect(strip.x, strip.y, strip.width, strip.height);
            const Result<QString> stored = CanvasStore::forSession().storeSelection(painted);
            if (!stored)
                return stored.errors();
            ring = stored.value();
        }
        const Result<Commit> done = CanvasStore::forSession().resize(
            request.canvas, shown->revision, mask::IRect{grown->x, grown->y, grown->width, grown->height}, edgefill::Mode::EdgeBlur,
            edgefill::defaultBlur, QStringLiteral("action:%1").arg(id));
        if (!done)
            return done.errors();
        if (!done->move.moved)
            return makeError(QStringLiteral("canvas_head_moved"), QCoreApplication::translate("CanvasActions", "%1 works on the latest version of the canvas.").arg(action.name));
        binding.revision = done->revision.id;
        binding.rect = expanded.fill;
        binding.padding = expanded.padding;
        binding.scale = expanded.scale;
        binding.selection = ring;
        plan.grew = true;
        plan.growRevision = done->revision.id;
        plan.later = rounds.mid(1);
        plan.rounds = request.carry ? request.carry->of : int(rounds.size());
        plan.round = request.carry ? request.carry->round : 1;
        plan.base = request.carry ? request.carry->base : shown->revision;
        if (request.carry)
            plan.chain = request.carry->chain;
        plan.chain << done->revision.id;
        plan.width = grown->width;
        plan.height = grown->height;
    }
    plan.revision = binding.revision;
    plan.rect = binding.rect;
    plan.inArea = action.selection == QLatin1String("optional") && (binding.rect.has_value() || !binding.selection.isEmpty());
    plan.aim = !points ? Aim::Words : points->box() ? Aim::Box : Aim::Points;
    if (action.input(QStringLiteral("prompt")))
        binding.values.insert(QStringLiteral("prompt"), prompt);
    for (auto it = request.values.begin(); it != request.values.end(); ++it)
        binding.values.insert(it.key(), it.value());
    // N runs of the same head and selection (an action with no seed role would repeat itself: one).
    // Count N: the last round makes the variations; the rounds before it make one picture each.
    const int total = action.input(QStringLiteral("seed")) && plan.later.isEmpty() ? std::clamp(request.count, 1, maxActVariations) : 1;
    for (int n = 0; n < total; ++n) {
        if (action.input(QStringLiteral("seed")))
            binding.values.insert(QStringLiteral("seed"), request.seed ? QJsonValue(*request.seed + n)
                                                                       : QJsonValue(qint64(QRandomGenerator::global()->generate())));
        binding.suffix = total > 1 ? QCoreApplication::translate("CanvasActions", "(%1 of %2)").arg(n + 1).arg(total) : QString();
        binding.hidden = n > 0;
        Result<Document> bound = bindAction(entry.document, action, entry.graph, binding);
        if (!bound) {
            takeBackGrowth(plan); // nothing was queued: the strip the canvas grew by would stay empty
            return bound.errors();
        }
        *bound = withUses(*bound, uses); // after the binding, which writes a block's default over the node
        for (const NodeSet &set : request.nodeSets)
            bound->graph.nodes[set.node].inputs.insert(set.input, InputValue::fromJson(set.value));
        // A --set of a Write's Blend moves the Region's room with it (#882), unless a --set names the room itself.
        if (std::none_of(request.nodeSets.cbegin(), request.nodeSets.cend(),
                         [&](const NodeSet &set) { return set.node == entry.graph.region && set.input == QLatin1String("blend_room"); }))
            fitRegionRoom(*bound, entry.graph);
        plan.runs << bound.value();
    }
    if (const ActionInput *words = action.input(QStringLiteral("prompt")); words && entry.graph.makesSelection() && !words->targets.isEmpty()) {
        const PortRef &target = words->targets.first();
        plan.words = plan.runs.first().graph.nodes.value(target.node).inputs.value(target.port).literal().toString().trimmed();
    }
    return plan;
}

Result<ActPlan> planNextRound(const ActionEntry &entry, const ActRequest &request, const ActPlan &done, const QString &written) {
    const QString name = entry.action ? entry.action->name : entry.id;
    if (done.later.isEmpty())
        return makeError(QStringLiteral("action_invalid"), QCoreApplication::translate("CanvasActions", "%1 has no round left.").arg(name));
    CanvasStore store = CanvasStore::forSession();
    const Result<CanvasInfo> info = store.info(done.canvas);
    if (!info)
        return info.errors();
    // The round's Write, as its run reported it, is the head and a child of the round's own growth. Else it landed nothing, or the canvas
    // changed meanwhile (a person's edit is never taken for the round's Write: it is not what the Write reported).
    ActPlan so = done;
    const bool nothing = written.isEmpty() || written == done.growRevision;
    if (!nothing)
        so.chain << written;
    const Result<Revision> landed = store.revision(done.canvas, info->head);
    if (nothing || info->head != written || !landed || landed->parent != done.growRevision) {
        takeBackGrowth(so); // when nothing but the growth is on the canvas, it goes back to what it was; a person's change stays
        return nothing ? makeError(QStringLiteral("action_invalid"), QCoreApplication::translate("CanvasActions", "%1 did not add anything to the canvas.").arg(name))
                       : makeError(QStringLiteral("canvas_head_moved"), QCoreApplication::translate("CanvasActions", "The canvas changed while %1 was working.").arg(name));
    }
    ActRequest next = request;
    next.revision = written;
    next.rect.reset();
    next.selection.clear();
    next.models = nullptr;
    next.carry = ActRequest::ExpandCarry{done.later, done.base, so.chain, done.uses, done.round + 1, done.rounds};
    Result<ActPlan> planned = planAct(entry, next);
    if (!planned)
        takeBackGrowth(so); // nothing of this round was queued: the rounds before it go back too
    return planned;
}

} // namespace fugue::canvas
