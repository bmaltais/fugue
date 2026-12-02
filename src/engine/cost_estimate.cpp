#include "engine/cost_estimate.h"

#include <QJsonArray>
#include <QSize>

#include <algorithm>
#include <cmath>
#include <limits>

#include "engine/compiler.h"
#include "engine/list_map.h"
#include "engine/media.h"
#include "engine/picture_fit.h"
#include "engine/provider.h"
#include "engine/registry.h"
#include "engine/remote_consent.h"
#include "engine/run_times.h"
#include "engine/scheduler.h"
#include "engine/value.h"

namespace fugue {

namespace {

using i128 = __int128;

// What a hostile or mistaken description or graph may say is bounded before it is multiplied: a side above kMostSide, a step count above
// kMostSteps or more items than a node may make (kMaxMappedItems) is not a size, steps or items to price, and the node is unknown. Sums are
// made in 128 bits (a term of 8 at $1000 a unit, 4096 megapixels, 10000 steps and 256 items is 10^24 nano-dollars) and held at the top of
// the 64 bits a figure is kept in.
constexpr int kMostSide = 65536;
constexpr int kMostSteps = 10000;

NanoUsd held(i128 nano) { return nano > std::numeric_limits<NanoUsd>::max() ? std::numeric_limits<NanoUsd>::max() : NanoUsd(nano); }

bool sane(const QSize &size) { return size.width() >= 1 && size.height() >= 1 && size.width() <= kMostSide && size.height() <= kMostSide; }

std::optional<QSize> saneOr(const std::optional<QSize> &size) { return size && sane(*size) ? size : std::nullopt; }

// The model an instance offered under this name for one of the node's capabilities; the one with a price (or a refused one) wins over a
// copy without. Another capability's model of the same name is no model of this node.
const OfferedModel *findModel(const Description &description, const QJsonArray &capabilities, const QString &name) {
    const OfferedModel *found = nullptr;
    for (const CapabilityOffer &offer : description.capabilities) {
        if (!capabilities.contains(offer.capability))
            continue;
        for (const OfferedModel &model : offer.models)
            if (model.handle.value(QStringLiteral("name")).toString() == name && (!found || model.price || !model.priceRefused.isEmpty()))
                found = &model;
    }
    return found;
}

// One megapixel term for a picture of `pixels`: the first megapixel at `first` (else the amount), the rest at the amount, a
// partial megapixel pro rata; billed a whole megapixel at a time when the vendor rounds up or does not say. Whole nano-dollars,
// rounded up, from one integer division.
i128 megapixelCost(const PriceTerm &term, qint64 pixels) {
    if (pixels <= 0)
        return 0;
    const i128 mp = kPriceMegapixel;
    const i128 billed = term.round == PriceTerm::Round::None ? i128(pixels) : (i128(pixels) + mp - 1) / mp * mp;
    const i128 first = term.first.value_or(term.amount);
    const i128 numerator = first * std::min(billed, mp) + i128(term.amount) * std::max<i128>(billed - mp, 0);
    return (numerator + mp - 1) / mp;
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

// Whether what a link brings is more than one thing for the node's items: it comes from a list, or from a node that makes several items
// (or whose items are not counted). The check's size of it is the first item's alone, so it is no size of the others.
bool manyItems(const InputValue &link, const CompiledGraph &graph, const ItemCounts &counts, const Registry &registry) {
    const PortRef from = link.from();
    const auto source = graph.nodes.constFind(from.node);
    const NodeType *sourceType = source == graph.nodes.cend() ? nullptr : registry.nodeType(source->type);
    const OutputSpec *output = sourceType ? sourceType->output(from.port) : nullptr;
    const std::optional<int> above = counts.total.value(from.node, 1);
    return !above || *above != 1 || (output && output->type.list);
}

// `first`: the pictures of the node's first item. What a link brings that is more than one thing for the node's items has the check's size
// for the first item alone; the others' sizes are not known.
void addPictures(const InputValue &value, const InputSpec &spec, bool inList, bool first, const CompiledGraph &graph, const GraphCheck &check,
                 const ItemCounts &counts, const Registry &registry, Pictures &out) {
    switch (value.kind()) {
    case InputValue::Kind::Link: {
        const bool many = manyItems(value, graph, counts, registry);
        if (many && spec.type.list && !inList)
            out.countKnown = false; // a list input fed by a list, or by a node of several items: its length is not known
        out.sizes.append(many && !(first && !spec.type.list) ? std::nullopt : saneOr(sizeOf(check, value.from())));
        return;
    }
    case InputValue::Kind::List:
        for (const InputValue &item : value.items())
            addPictures(item, spec, true, first, graph, check, counts, registry, out);
        return;
    case InputValue::Kind::Literal:
    case InputValue::Kind::Auto:
    case InputValue::Kind::Resource:
        if (!value.isEmpty())
            out.sizes.append(std::nullopt); // a picture written in the file: its size is not read here
        return;
    }
}

Pictures picturesOf(const CompiledNode &node, const NodeType &type, bool first, const CompiledGraph &graph, const GraphCheck &check,
                    const ItemCounts &counts, const Registry &registry) {
    Pictures pictures;
    for (const InputSpec &spec : type.inputs)
        if (spec.type.type.id == QLatin1String("image") && spec.role != QLatin1String("mask") && node.inputs.contains(spec.name))
            addPictures(node.inputs.value(spec.name), spec, false, first, graph, check, counts, registry, pictures);
    return pictures;
}

// A number written on a node: nothing written, a number, or one that a run alone settles (a link, an auto value) or that is out of bounds.
// (A list on a number is refused when the graph compiles: an input takes one value from a link, and a list comes by a link.)
struct Written {
    enum class How { Absent, Known, Unknown } how = How::Absent;
    double number = 0;
};

Written writtenOf(const InputValue &value, int most) {
    if (value.isEmpty())
        return {};
    if (value.kind() != InputValue::Kind::Literal || !value.literal().isDouble())
        return {Written::How::Unknown, 0};
    const double number = value.literal().toDouble();
    if (!std::isfinite(number) || number > most || number < -most)
        return {Written::How::Unknown, 0};
    return {Written::How::Known, std::trunc(number)};
}

// The side of the model's default: what request() sends for a side not written.
Written defaultOf(const OfferedModel &model, const QString &name, int most) {
    const double number = model.defaults.value(name).toDouble();
    if (!std::isfinite(number) || number > most)
        return {Written::How::Unknown, 0};
    return {Written::How::Known, std::trunc(number)};
}

// Whether the node edits pictures (Edit Image): its size is the first reference's, never its own sides.
bool editsPictures(const NodeType &type) { return type.capabilities.toArray().contains(QStringLiteral("image.edit")); }

// The size the node asks the service for, as request() sends it (engine/picture_fit.h is the rule they share), worked out from the node's
// written values and the sizes of its linked pictures, reading no file: Edit Image's is the first reference's own; Generate Image with a start
// image fits it to the sides written (the picture's own shape for a side not written), and without one is the sides written, or the model's
// defaults for the sides not written, or the size the vendor makes when sent none (`unset_size`, where its page names it). A size that only a
// run, or a file, settles is nothing.
std::optional<QSize> askedSize(const Written &width, const Written &height, bool edit, const Pictures &pictures, const OfferedModel &model) {
    const bool pictured = !pictures.sizes.isEmpty() || !pictures.countKnown;
    if (edit) {
        if (pictures.sizes.isEmpty() || !pictures.sizes.first())
            return std::nullopt;
        return saneOr(ownSentSize(*pictures.sizes.first(), std::nullopt));
    }
    if (width.how == Written::How::Unknown || height.how == Written::How::Unknown)
        return std::nullopt;
    const auto side = [](const Written &written) { return written.how == Written::How::Known ? std::optional<int>(std::max(0, int(written.number))) : std::nullopt; };
    if (pictured) {
        const std::optional<int> w = side(width), h = side(height);
        if (w == 0 || h == 0)
            return std::nullopt; // no size is a side of nothing
        if (w && h)
            return saneOr(QSize(*w, *h)); // the picture is cut to it: its own size is not needed
        if (pictures.sizes.isEmpty() || !pictures.sizes.first())
            return std::nullopt;
        const std::optional<QSize> own = w || h ? std::nullopt : ownSentSize(*pictures.sizes.first(), std::nullopt);
        if (!w && !h && !own)
            return std::nullopt;
        return saneOr(startImageSize(w, h, *pictures.sizes.first(), own));
    }
    // A side not written is the model's default; a default of nothing is no side (the server's own applies).
    const Written w = width.how == Written::How::Absent ? defaultOf(model, QStringLiteral("width"), kMostSide) : width;
    const Written h = height.how == Written::How::Absent ? defaultOf(model, QStringLiteral("height"), kMostSide) : height;
    if (w.how == Written::How::Unknown || h.how == Written::How::Unknown)
        return std::nullopt;
    if (w.number >= 1 && h.number >= 1)
        return saneOr(QSize(int(w.number), int(h.number)));
    if (model.price && model.price->unsetSize)
        return saneOr(model.price->unsetSize->size); // a side not sent is no size: the vendor's own applies
    return std::nullopt;
}

// What the service makes of the size asked for, as the provider sends it: held to the sides it takes (Cloudflare), and the megapixels it
// bills from (the pixels), which a provider that sends a count of megapixels sets to the nearest it offers (Replicate). Nothing when the
// price needs a size and the service's own is not known.
struct Made {
    std::optional<QSize> size;
    std::optional<qint64> pixels;
};
Made madeOf(const std::optional<QSize> &asked, const Pictures &pictures, const Price &price) {
    Made made;
    if (!asked)
        return made;
    QSize size = *asked;
    if (price.outputSides)
        size = QSize(std::clamp(size.width(), price.outputSides->first, price.outputSides->second),
                     std::clamp(size.height(), price.outputSides->first, price.outputSides->second));
    made.size = size;
    made.pixels = pixelsOf(size);
    if (!price.outputMegapixels.isEmpty()) {
        if (!pictures.sizes.isEmpty() || !pictures.countKnown) {
            made.size = std::nullopt; // a picture sets the shape and no megapixels are sent: the vendor's own size applies
            made.pixels = std::nullopt;
            return made;
        }
        const double want = std::log(double(pixelsOf(size)) / 1e6); // as the provider picks it (nearestMegapixels)
        double distance = 1e9;
        for (const double value : price.outputMegapixels) {
            const double d = std::abs(std::log(value) - want);
            if (d < distance) {
                distance = d;
                made.pixels = qint64(std::llround(value * double(kPriceMegapixel)));
            }
        }
    }
    return made;
}

// The size each input picture is sent at (the price's `input_max_side` applied to what the node makes of it): a reference at its own
// size (a start image's source is fitted to the size the node asks for), within the side a provider holds it to. Not known: nothing.
QList<std::optional<QSize>> sentPictures(const Pictures &pictures, bool edit, const std::optional<QSize> &asked, const Price &price) {
    QList<std::optional<QSize>> sent;
    for (const std::optional<QSize> &source : pictures.sizes) {
        std::optional<QSize> at = edit ? (source ? saneOr(ownSentSize(*source, std::nullopt)) : std::nullopt) : asked;
        if (at && price.inputMaxSide)
            at = withinSide(*at, *price.inputMaxSide);
        sent.append(at);
    }
    return sent;
}

struct ItemCost {
    std::optional<i128> nano; // nothing: some term could not be worked out
    bool inputsUnpriced = false;
};

// What one item of the node costs.
ItemCost costOfItem(const Price &price, const Made &made, const std::optional<int> &steps, const Pictures &pictures,
                    const QList<std::optional<QSize>> &sent) {
    ItemCost cost;
    i128 total = 0;
    bool inputTerm = false;
    for (const PriceTerm &term : price.terms) {
        switch (term.per) {
        case PriceTerm::Per::Image: {
            const std::optional<NanoUsd> amount = imageAmount(term, made.size);
            if (!amount)
                return cost;
            total += *amount;
            break;
        }
        case PriceTerm::Per::Step:
            if (!steps)
                return cost;
            total += i128(term.amount) * *steps;
            break;
        case PriceTerm::Per::OutputMp:
            if (!made.pixels)
                return cost;
            total += megapixelCost(term, *made.pixels);
            break;
        case PriceTerm::Per::StepMp:
            if (!made.pixels || !steps)
                return cost;
            total += megapixelCost(term, *made.pixels) * *steps;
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
    // A picture goes in and the terms do not say what it costs; the prompt is billed and the terms do not count it.
    if (price.inputUnpriced && !inputTerm && (!pictures.sizes.isEmpty() || !pictures.countKnown))
        cost.inputsUnpriced = true;
    if (price.promptUnpriced)
        cost.inputsUnpriced = true;
    cost.nano = total;
    return cost;
}

} // namespace

static bool statesAPrice(const Description &description) {
    for (const CapabilityOffer &offer : description.capabilities)
        for (const OfferedModel &model : offer.models)
            if (model.price || !model.priceRefused.isEmpty())
                return true;
    return false;
}

bool mayBillPerJob(const ProviderInstance &instance) {
    static const QStringList own{QStringLiteral("omarchy"), QStringLiteral("http"), QStringLiteral("fugue-helper"), QStringLiteral("ssh"), QStringLiteral("runpod")};
    return !own.contains(instance.type);
}

bool billsPerJob(const ProviderInstance &instance, const Description *description) {
    if (!mayBillPerJob(instance))
        return false;
    return placementOf(instance) == Placement::OffMachine || (description && statesAPrice(*description));
}

QString roughAmount(NanoUsd nano, bool up) {
    const NanoUsd unit = nano >= 10 * kNanoPerUsd ? kNanoPerUsd / 100 : kNanoPerUsd / 10000;
    const NanoUsd rounded = (up ? (nano + unit - 1) / unit : nano / unit) * unit;
    return amountText(rounded);
}

JobCost costOfJob(const Price &price, const QJsonObject &defaults, const QJsonObject &used) {
    const auto whole = [](const QJsonValue &value, int most) -> std::optional<int> {
        const double number = value.toDouble(-1);
        return value.isDouble() && std::isfinite(number) && number >= 1 && number <= most ? std::optional<int>(int(number)) : std::nullopt;
    };
    Made made;
    const std::optional<int> width = whole(used.value(QStringLiteral("width")), kMostSide), height = whole(used.value(QStringLiteral("height")), kMostSide);
    if (width && height)
        made.size = QSize(*width, *height);
    else if (price.unsetSize)
        made.size = saneOr(price.unsetSize->size); // the picture's size was not said and none was sent: the vendor's own
    if (made.size)
        made.pixels = pixelsOf(*made.size);
    const double megapixels = used.value(QStringLiteral("megapixels")).toDouble();
    if (!price.outputMegapixels.isEmpty() && std::isfinite(megapixels) && megapixels > 0 && megapixels <= kMostSide)
        made.pixels = qint64(std::llround(megapixels * double(kPriceMegapixel)));
    std::optional<int> steps = whole(used.value(QStringLiteral("steps")), kMostSteps);
    if (!steps && !used.contains(QStringLiteral("steps")))
        steps = whole(defaults.value(QStringLiteral("steps")), kMostSteps);
    Pictures pictures;
    QList<std::optional<QSize>> sent;
    for (const QJsonValue &entry : used.value(QStringLiteral("input_pictures")).toArray()) {
        const std::optional<int> w = whole(entry.toObject().value(QStringLiteral("width")), kMostSide), h = whole(entry.toObject().value(QStringLiteral("height")), kMostSide);
        sent.append(w && h ? std::optional<QSize>(QSize(*w, *h)) : std::nullopt);
    }
    pictures.sizes = sent;
    const ItemCost cost = costOfItem(price, made, steps, pictures, sent);
    JobCost job;
    if (cost.nano)
        job.nano = held(*cost.nano);
    job.inputsUnpriced = cost.nano && cost.inputsUnpriced;
    job.approximate = price.approximate;
    return job;
}

namespace {

// A number the node has now: nothing (not set), a number, or something that is no number or out of bounds.
Written writtenValue(const QMap<QString, Value> &inputs, const QString &name, int most) {
    const auto found = inputs.constFind(name);
    if (found == inputs.cend() || found->isEmpty())
        return {};
    if (found->kind() != Value::Kind::Json || !found->json().isDouble())
        return {Written::How::Unknown, 0};
    const double number = found->number();
    if (!std::isfinite(number) || number > most || number < -most)
        return {Written::How::Unknown, 0};
    return {Written::How::Known, std::trunc(number)};
}

void addPicture(const Value &value, Pictures &out) {
    if (value.isList()) {
        for (const Value &item : value.items())
            addPicture(item, out);
    } else if (value.isMedia()) {
        out.sizes.append(value.media().width() > 0 && value.media().height() > 0 ? saneOr(QSize(value.media().width(), value.media().height())) : std::nullopt);
    } else if (!value.isEmpty()) {
        out.sizes.append(std::nullopt);
    }
}

} // namespace

JobCost costOfNodeItem(const OfferedModel &model, const NodeType &type, const QMap<QString, Value> &inputs) {
    JobCost job;
    if (!model.price)
        return job;
    const Price &price = *model.price;
    Pictures pictures;
    for (const InputSpec &spec : type.inputs)
        if (spec.type.type.id == QLatin1String("image") && spec.role != QLatin1String("mask") && inputs.contains(spec.name))
            addPicture(inputs.value(spec.name), pictures);
    const bool edit = editsPictures(type);
    const Written width = writtenValue(inputs, QStringLiteral("width"), kMostSide);
    const Written height = writtenValue(inputs, QStringLiteral("height"), kMostSide);
    Written steps = writtenValue(inputs, QStringLiteral("steps"), kMostSteps);
    if (steps.how == Written::How::Absent)
        steps = defaultOf(model, QStringLiteral("steps"), kMostSteps);
    const std::optional<int> stepCount = steps.how == Written::How::Known && steps.number > 0 ? std::optional<int>(int(steps.number)) : std::nullopt;
    const std::optional<QSize> asked = askedSize(width, height, edit, pictures, model);
    const ItemCost cost = costOfItem(price, madeOf(asked, pictures, price), stepCount, pictures, sentPictures(pictures, edit, asked, price));
    if (cost.nano)
        job.nano = held(*cost.nano);
    job.inputsUnpriced = cost.nano && cost.inputsUnpriced;
    job.approximate = price.approximate;
    return job;
}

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
        const ProviderInstance *instance = nullptr;
        for (const ProviderEntry &entry : registry.providers())
            if (entry.instance.name == route->instance)
                instance = &entry.instance;
        const auto place = described.constFind(route->instance);
        if (!instance || !billsPerJob(*instance, place == described.cend() ? nullptr : &*place))
            continue; // this computer, a host, a helper, RunPod
        if (state == NodeState::Cached) {
            ++estimate.cached;
            continue;
        }
        ++estimate.nodes;
        estimate.instanceOf.insert(path, route->instance);
        if (!estimate.services.contains(route->instance))
            estimate.services << route->instance;
        const CompiledNode &node = graph.nodes.value(path);
        const NodeType *type = registry.nodeType(node.type);
        const OfferedModel *model = !type || place == described.cend() || route->model.isEmpty() ? nullptr : findModel(*place, type->capabilities.toArray(), route->model);
        if (!model || !model->price) {
            estimate.unknown << path;
            if (model && !model->priceRefused.isEmpty())
                estimate.refused.insert(path, model->priceRefused);
            continue;
        }
        const Price &price = *model->price;
        // The items the node has, and how many of them would run (the others are cached): a number only the run knows is counted as one.
        const std::optional<int> total = counts.total.value(path);
        const std::optional<int> toRun = counts.toRun.value(path);
        const int items = std::max(1, total.value_or(toRun.value_or(1)));
        if (items > kMaxMappedItems) {
            estimate.unknown << path;
            continue;
        }
        const bool edit = editsPictures(*type);
        const Pictures firstPictures = picturesOf(node, *type, true, graph, check, counts, registry);
        const Pictures laterPictures = items > 1 ? picturesOf(node, *type, false, graph, check, counts, registry) : firstPictures;
        const Written width = writtenOf(node.inputs.value(QStringLiteral("width")), kMostSide);
        const Written height = writtenOf(node.inputs.value(QStringLiteral("height")), kMostSide);
        Written steps = writtenOf(node.inputs.value(QStringLiteral("steps")), kMostSteps);
        if (steps.how == Written::How::Absent)
            steps = defaultOf(*model, QStringLiteral("steps"), kMostSteps);
        const std::optional<int> stepCount = steps.how == Written::How::Known && steps.number > 0 ? std::optional<int>(int(steps.number)) : std::nullopt;
        QList<i128> known; // what each item costs where its inputs are known
        int unpriced = 0;  // the items where they are not
        bool inputsUnpriced = false;
        ItemCost later; // the items after the first cost the same, whatever their number
        bool laterDone = false;
        for (int item = 0; item < items; ++item) {
            const Pictures &pictures = item == 0 ? firstPictures : laterPictures;
            ItemCost cost;
            if (item > 0 && laterDone) {
                cost = later;
            } else {
                const std::optional<QSize> asked = askedSize(width, height, edit, pictures, *model);
                cost = costOfItem(price, madeOf(asked, pictures, price), stepCount, pictures, sentPictures(pictures, edit, asked, price));
                if (item > 0) {
                    later = cost;
                    laterDone = true;
                }
            }
            if (cost.nano)
                known << *cost.nano;
            else
                ++unpriced;
            inputsUnpriced = inputsUnpriced || (cost.nano && cost.inputsUnpriced);
        }
        if (known.isEmpty()) {
            estimate.unknown << path;
            continue;
        }
        ++estimate.known;
        if (!toRun)
            estimate.uncounted << path;
        if (inputsUnpriced)
            estimate.inputsUnpriced << path;
        // What would run: the cheapest of the items when the plan does not say which (an unpriced item counts as nothing), so the figure is a floor.
        const int running = std::clamp(toRun.value_or(1), 1, items);
        std::sort(known.begin(), known.end());
        const int fromKnown = std::max(0, running - unpriced);
        i128 sum = 0;
        for (int i = 0; i < fromKnown && i < known.size(); ++i)
            sum += known.at(i);
        const bool even = known.first() == known.last();
        if (unpriced > 0 || (running < items && !even))
            estimate.partial << path;
        if (even && unpriced == 0)
            sum = known.first() * running;
        // Past what 64 bits hold the figure stops at the top, and says it is a floor.
        if (i128(estimate.nano) + sum > std::numeric_limits<NanoUsd>::max() && !estimate.partial.contains(path))
            estimate.partial << path;
        estimate.approximate = estimate.approximate || price.approximate;
        if (price.approximate)
            estimate.approximateIn << path;
        estimate.nano = held(i128(estimate.nano) + sum);
        estimate.perNode.insert(path, held(sum));
    }
    return estimate;
}

CostEstimate CostEstimate::ofService(const QString &instance) const {
    CostEstimate own;
    const auto here = [&](const QString &path) { return instanceOf.value(path) == instance; };
    const auto keep = [&](const QStringList &paths) {
        QStringList kept;
        for (const QString &path : paths)
            if (here(path))
                kept << path;
        return kept;
    };
    for (auto it = instanceOf.cbegin(); it != instanceOf.cend(); ++it)
        if (it.value() == instance) {
            ++own.nodes;
            own.instanceOf.insert(it.key(), it.value());
        }
    own.partial = keep(partial);
    for (auto it = perNode.cbegin(); it != perNode.cend(); ++it)
        if (here(it.key())) {
            ++own.known;
            own.perNode.insert(it.key(), it.value());
            if (own.nano > std::numeric_limits<NanoUsd>::max() - it.value()) {
                own.nano = std::numeric_limits<NanoUsd>::max(); // held, as the whole sum is: not lower than the bill, so it says "at least"
                if (!own.partial.contains(it.key()))
                    own.partial << it.key();
            } else {
                own.nano += it.value();
            }
        }
    own.services = QStringList{instance};
    own.unknown = keep(unknown);
    own.uncounted = keep(uncounted);
    own.inputsUnpriced = keep(inputsUnpriced);
    own.approximateIn = keep(approximateIn);
    own.approximate = !own.approximateIn.isEmpty();
    for (auto it = refused.cbegin(); it != refused.cend(); ++it)
        if (here(it.key()))
            own.refused.insert(it.key(), it.value());
    return own;
}

QString CostEstimate::kind() const {
    if (nodes == 0)
        return QStringLiteral("none");
    if (known == 0)
        return QStringLiteral("unknown");
    return atLeast() ? QStringLiteral("at_least") : approximate ? QStringLiteral("about") : QStringLiteral("exact");
}

QString CostEstimate::amount() const {
    const QString how = kind();
    return how == QLatin1String("none") || how == QLatin1String("unknown") ? QString() : roughAmount(nano, how != QLatin1String("at_least"));
}

QJsonObject CostEstimate::toJson() const {
    QJsonObject each, why;
    for (auto it = perNode.cbegin(); it != perNode.cend(); ++it)
        each.insert(it.key(), double(it.value()) / double(kNanoPerUsd));
    for (auto it = refused.cbegin(); it != refused.cend(); ++it)
        why.insert(it.key(), it.value());
    QJsonArray perService;
    for (const QString &name : services) {
        const CostEstimate own = ofService(name);
        perService.append(QJsonObject{{"name", name},
                                      {"usd", double(own.nano) / double(kNanoPerUsd)},
                                      {"kind", own.kind()},
                                      {"amount", own.amount()},
                                      {"nodes", own.nodes},
                                      {"known", own.known},
                                      {"at_least", own.atLeast()},
                                      {"approximate", own.approximate}});
    }
    return QJsonObject{{"usd", double(nano) / double(kNanoPerUsd)},
                       {"kind", kind()},
                       {"amount", amount()},
                       {"nodes", nodes},
                       {"known", known},
                       {"cached", cached},
                       {"at_least", atLeast()},
                       {"approximate", approximate},
                       {"unknown", QJsonArray::fromStringList(unknown)},
                       {"uncounted", QJsonArray::fromStringList(uncounted)},
                       {"partial", QJsonArray::fromStringList(partial)},
                       {"inputs_unpriced", QJsonArray::fromStringList(inputsUnpriced)},
                       {"refused", why},
                       {"node_usd", each},
                       {"services", perService}};
}

QString CostEstimate::line() const {
    const QString how = kind();
    if (how == QLatin1String("none"))
        return QStringLiteral("nothing to pay: every paid node is cached");
    if (how == QLatin1String("unknown"))
        return QStringLiteral("unknown: %1 cannot be priced").arg(unknown.size() == 1 ? QStringLiteral("1 node") : QStringLiteral("%1 nodes").arg(unknown.size()));
    if (how == QLatin1String("at_least"))
        return QStringLiteral("at least ") + amount();
    return (how == QLatin1String("about") ? QStringLiteral("about ") : QString()) + amount();
}

} // namespace fugue
