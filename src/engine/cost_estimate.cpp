#include "engine/cost_estimate.h"

#include <QJsonArray>
#include <QSize>

#include <algorithm>

#include "engine/compiler.h"
#include "engine/picture_fit.h"
#include "engine/provider.h"
#include "engine/registry.h"
#include "engine/run_times.h"
#include "engine/scheduler.h"

namespace fugue {

namespace {

using i128 = __int128;

// The model an instance offered under this name; the one with a price (or a refused one) wins over a copy without.
const OfferedModel *findModel(const Description &description, const QString &name) {
    const OfferedModel *found = nullptr;
    for (const CapabilityOffer &offer : description.capabilities)
        for (const OfferedModel &model : offer.models)
            if (model.handle.value(QStringLiteral("name")).toString() == name && (!found || model.price || !model.priceRefused.isEmpty()))
                found = &model;
    return found;
}

// A service that states prices: some model of it has one (or was given one that was refused).
bool statesPrices(const Description &description) {
    for (const CapabilityOffer &offer : description.capabilities)
        for (const OfferedModel &model : offer.models)
            if (model.price || !model.priceRefused.isEmpty())
                return true;
    return false;
}

// One megapixel term for a picture of `pixels`: the first megapixel at `first` (else the amount), the rest at the amount, a
// partial megapixel pro rata; billed a whole megapixel at a time when the vendor rounds up or does not say. Whole nano-dollars,
// half up, from one integer division.
NanoUsd megapixelCost(const PriceTerm &term, qint64 pixels) {
    if (pixels <= 0)
        return 0;
    const qint64 mp = kPriceMegapixel;
    const qint64 billed = term.round == PriceTerm::Round::None ? pixels : (pixels + mp - 1) / mp * mp;
    const i128 first = term.first.value_or(term.amount);
    const i128 numerator = first * std::min(billed, mp) + i128(term.amount) * std::max<qint64>(billed - mp, 0);
    return NanoUsd((numerator + mp / 2) / mp);
}

qint64 pixelsOf(const QSize &size) { return qint64(size.width()) * size.height(); }

std::optional<QSize> sizeOf(const GraphCheck &check, const PortRef &from) {
    const auto node = check.sizes.constFind(from.node);
    if (node == check.sizes.cend())
        return std::nullopt;
    const auto size = node->constFind(from.port);
    return size == node->cend() || size->isEmpty() ? std::nullopt : std::optional<QSize>(*size);
}

// The pictures a node sends: each as its size when known. `countKnown` is false when a list input is fed by a list whose length only
// a run knows.
struct Pictures {
    QList<std::optional<QSize>> sizes;
    bool countKnown = true;
};

void addPictures(const InputValue &value, bool list, const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, Pictures &out) {
    switch (value.kind()) {
    case InputValue::Kind::Link: {
        const PortRef from = value.from();
        const auto source = graph.nodes.constFind(from.node);
        const NodeType *sourceType = source == graph.nodes.cend() ? nullptr : registry.nodeType(source->type);
        const OutputSpec *output = sourceType ? sourceType->output(from.port) : nullptr;
        if (list && output && output->type.list)
            out.countKnown = false;
        out.sizes.append(sizeOf(check, from));
        return;
    }
    case InputValue::Kind::List:
        for (const InputValue &item : value.items())
            addPictures(item, false, graph, check, registry, out);
        return;
    case InputValue::Kind::Literal:
    case InputValue::Kind::Auto:
    case InputValue::Kind::Resource:
        if (!value.isEmpty())
            out.sizes.append(std::nullopt); // a picture written in the file: its size is not read here
        return;
    }
}

Pictures picturesOf(const CompiledGraph &graph, const QString &path, const GraphCheck &check, const Registry &registry) {
    Pictures pictures;
    const CompiledNode &node = graph.nodes.value(path);
    const NodeType *type = registry.nodeType(node.type);
    if (!type)
        return pictures;
    for (const InputSpec &spec : type->inputs)
        if (spec.type.type.id == QLatin1String("image") && spec.role != QLatin1String("mask") && node.inputs.contains(spec.name))
            addPictures(node.inputs.value(spec.name), spec.type.list, graph, check, registry, pictures);
    return pictures;
}

std::optional<int> writtenInteger(const CompiledNode &node, const QString &name) {
    const InputValue value = node.inputs.value(name);
    if (value.kind() == InputValue::Kind::Literal && value.literal().isDouble() && !value.isEmpty())
        return int(value.literal().toDouble());
    return std::nullopt;
}

// Whether the node edits pictures (Edit Image): its size is the first reference's, never its own sides.
bool editsPictures(const NodeType &type) {
    const QJsonArray capabilities = type.capabilities.toArray();
    return capabilities.contains(QStringLiteral("image.edit"));
}

// A side written on the node (a number, nothing written or a link), or the model's default side: `known` is false when the side comes
// by a link, which a run alone settles.
struct Side {
    bool known = true;
    int length = 0; // 0: none
};
Side sideOf(const CompiledNode &node, const QString &name, const OfferedModel &model, bool withDefault) {
    if (node.inputs.contains(name)) {
        if (const std::optional<int> written = writtenInteger(node, name))
            return {true, std::max(0, *written)};
        return {node.inputs.value(name).isEmpty(), 0}; // written by a link or an auto value: not known before the run
    }
    return {true, withDefault ? std::max(0, model.defaults.value(name).toInt()) : 0};
}

// The size the node asks the service for, which the service makes (see the header): the check's prediction, which is request()'s own
// (ImageKernel::outputSizes, engine/picture_fit.h); an Edit Image whose references are linked one by one, which the check gives a
// node no size of, from the first reference's size by the same rule; else the sides written, with a start image only those (it is fitted
// to them), without one the model's own defaults for a side not written; else the size the vendor makes when sent none (`unset_size`,
// where its page names it).
std::optional<QSize> outputSize(const CompiledNode &node, const QString &path, const GraphCheck &check, const OfferedModel &model, bool edit,
                                const Pictures &pictures) {
    std::optional<QSize> size = sizeOf(check, PortRef{path, QStringLiteral("image")});
    if (!size && edit) {
        if (!pictures.sizes.isEmpty() && pictures.sizes.first())
            size = ownSentSize(*pictures.sizes.first(), std::nullopt);
    } else if (!size) {
        const bool pictured = !pictures.sizes.isEmpty() || !pictures.countKnown;
        const Side width = sideOf(node, QStringLiteral("width"), model, !pictured);
        const Side height = sideOf(node, QStringLiteral("height"), model, !pictured);
        if (!width.known || !height.known)
            return std::nullopt;
        if (width.length > 0 && height.length > 0)
            size = QSize(width.length, height.length);
        else if (!pictured && model.price && model.price->unsetSize)
            size = model.price->unsetSize->size; // a side not sent is no size: the vendor's own applies
    }
    if (size && model.price && model.price->outputSides)
        size = QSize(std::clamp(size->width(), model.price->outputSides->first, model.price->outputSides->second),
                     std::clamp(size->height(), model.price->outputSides->first, model.price->outputSides->second));
    return size;
}

// The size each input picture is sent at (the price's `input_max_side` applied to what the node makes of it): a reference at its own
// size (a start image's source is fitted to the size the node asks for), within the side a provider holds it to. Not known: nothing.
QList<std::optional<QSize>> sentPictures(const Pictures &pictures, bool edit, const std::optional<QSize> &asked, const Price &price) {
    QList<std::optional<QSize>> sent;
    for (const std::optional<QSize> &source : pictures.sizes) {
        std::optional<QSize> at = edit ? (source ? ownSentSize(*source, std::nullopt) : std::nullopt) : asked;
        if (at && price.inputMaxSide)
            at = withinSide(*at, *price.inputMaxSide);
        sent.append(at);
    }
    return sent;
}

std::optional<int> stepsOf(const CompiledNode &node, const OfferedModel &model) {
    if (const std::optional<int> written = writtenInteger(node, QStringLiteral("steps")); written && *written > 0)
        return written;
    if (node.inputs.contains(QStringLiteral("steps")))
        return std::nullopt; // set by a link: not known before the run
    const int steps = model.defaults.value(QStringLiteral("steps")).toInt();
    return steps > 0 ? std::optional<int>(steps) : std::nullopt;
}

struct ItemCost {
    std::optional<NanoUsd> nano; // nothing: some term could not be worked out
    bool inputsUnpriced = false;
};

// What one item of the node costs.
ItemCost costOfItem(const Price &price, const std::optional<QSize> &size, const std::optional<int> &steps, const Pictures &pictures,
                    const QList<std::optional<QSize>> &sent) {
    ItemCost cost;
    NanoUsd total = 0;
    bool inputTerm = false;
    for (const PriceTerm &term : price.terms) {
        switch (term.per) {
        case PriceTerm::Per::Image: {
            const std::optional<NanoUsd> amount = imageAmount(term, size);
            if (!amount)
                return cost;
            total += *amount;
            break;
        }
        case PriceTerm::Per::OutputMp:
            if (!size)
                return cost;
            total += megapixelCost(term, pixelsOf(*size));
            break;
        case PriceTerm::Per::StepMp:
            if (!size || !steps)
                return cost;
            total += megapixelCost(term, pixelsOf(*size)) * *steps;
            break;
        case PriceTerm::Per::InputMp:
            inputTerm = true;
            for (const std::optional<QSize> &picture : sent) {
                if (picture)
                    total += megapixelCost(term, pixelsOf(*picture));
                else
                    cost.inputsUnpriced = true;
            }
            if (!pictures.countKnown)
                cost.inputsUnpriced = true;
            break;
        }
    }
    // A picture goes in and the terms do not say what it costs.
    if (price.inputUnpriced && !inputTerm && (!pictures.sizes.isEmpty() || !pictures.countKnown))
        cost.inputsUnpriced = true;
    cost.nano = total;
    return cost;
}

// "$0.042" from nano-dollars: four decimals (the prices have that many), cents from ten dollars up.
QString roughAmount(NanoUsd nano) {
    const NanoUsd unit = nano >= 10 * kNanoPerUsd ? kNanoPerUsd / 100 : kNanoPerUsd / 10000;
    const NanoUsd rounded = (nano + unit / 2) / unit * unit;
    if (rounded == 0 && nano > 0)
        return QStringLiteral("under $0.0001");
    return amountText(rounded);
}

} // namespace

CostEstimate estimateCost(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry,
                          const QMap<QString, Description> &described) {
    CostEstimate estimate;
    const ItemCounts counts = countItems(graph, check, registry);
    for (const QString &path : graph.order()) {
        const NodeState state = check.states.value(path);
        if (state != NodeState::Stale && state != NodeState::Cached)
            continue; // a frozen, skipped or failed node makes no job
        const auto route = check.routes.constFind(path);
        if (route == check.routes.cend())
            continue;
        const auto place = described.constFind(route->instance);
        if (place == described.cend() || !statesPrices(*place))
            continue; // this computer, a host, a service that gives no prices
        if (state == NodeState::Cached) {
            ++estimate.cached;
            continue;
        }
        ++estimate.nodes;
        const OfferedModel *model = route->model.isEmpty() ? nullptr : findModel(*place, route->model);
        if (!model || !model->price) {
            estimate.unknown << path;
            if (model && !model->priceRefused.isEmpty())
                estimate.refused.insert(path, model->priceRefused);
            continue;
        }
        const CompiledNode &node = graph.nodes.value(path);
        const Pictures pictures = picturesOf(graph, path, check, registry);
        const NodeType *type = registry.nodeType(node.type);
        const bool edit = type && editsPictures(*type);
        const std::optional<QSize> asked = outputSize(node, path, check, *model, edit, pictures);
        const ItemCost cost = costOfItem(*model->price, asked, stepsOf(node, *model), pictures, sentPictures(pictures, edit, asked, *model->price));
        if (!cost.nano) {
            estimate.unknown << path;
            continue;
        }
        ++estimate.known;
        const std::optional<int> items = counts.toRun.value(path);
        if (!items)
            estimate.uncounted << path;
        if (cost.inputsUnpriced)
            estimate.inputsUnpriced << path;
        estimate.approximate = estimate.approximate || model->price->approximate;
        estimate.nano += *cost.nano * items.value_or(1);
        estimate.perNode.insert(path, *cost.nano * items.value_or(1));
    }
    return estimate;
}

QJsonObject CostEstimate::toJson() const {
    QJsonObject each, why;
    for (auto it = perNode.cbegin(); it != perNode.cend(); ++it)
        each.insert(it.key(), double(it.value()) / double(kNanoPerUsd));
    for (auto it = refused.cbegin(); it != refused.cend(); ++it)
        why.insert(it.key(), it.value());
    return QJsonObject{{"usd", double(nano) / double(kNanoPerUsd)},
                       {"nodes", nodes},
                       {"known", known},
                       {"cached", cached},
                       {"at_least", atLeast()},
                       {"approximate", approximate},
                       {"unknown", QJsonArray::fromStringList(unknown)},
                       {"uncounted", QJsonArray::fromStringList(uncounted)},
                       {"inputs_unpriced", QJsonArray::fromStringList(inputsUnpriced)},
                       {"refused", why},
                       {"node_usd", each}};
}

QString CostEstimate::line() const {
    if (nodes == 0)
        return QStringLiteral("nothing to pay: every paid node is cached");
    if (known == 0)
        return QStringLiteral("unknown: %1 cannot be priced").arg(unknown.size() == 1 ? QStringLiteral("1 node") : QStringLiteral("%1 nodes").arg(unknown.size()));
    if (atLeast())
        return QStringLiteral("at least ") + roughAmount(nano);
    return (approximate ? QStringLiteral("about ") : QString()) + roughAmount(nano);
}

} // namespace fugue
