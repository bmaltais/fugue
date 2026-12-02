#pragma once

// The paid services of #403 in a fake world: an instance of a paid type offering every shipped model of the four tables with its price
// (`pricedDescription`), a node type that routes to it (`fugue/paid`), and a checked graph's estimate (`Bench::cost`). Shared by the estimate's
// tests (before a run) and the record's (after it).

#include <QJsonArray>

#include <functional>

#include "engine/cloudflare_provider.h"
#include "engine/cost_estimate.h"
#include "engine/fal_provider.h"
#include "engine/gemini_provider.h"
#include "engine/replicate_provider.h"
#include "scheduler_support.h"

namespace fugue::test {


template <typename Model> inline OfferedModel offered(const Model &model, const QJsonObject &defaults) {
    OfferedModel offer = offeredModel(model.id);
    offer.price = model.price.price;
    offer.defaults = defaults;
    return offer;
}

inline Description pricedDescription() {
    Description description;
    description.engine = QStringLiteral("cloud");
    CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    for (const FalModel &model : falShippedModels())
        offer.models.append(offered(model, model.defaults));
    for (const ReplicateModel &model : replicateShippedModels())
        offer.models.append(offered(model, model.defaults));
    for (const CloudflareModel &model : cloudflareShippedModels())
        offer.models.append(offered(model, model.defaults));
    for (const GeminiModel &model : geminiShippedModels())
        offer.models.append(offered(model, {}));
    offer.models.append(offeredModel(QStringLiteral("my-org/my-model"))); // one the person added: no price
    OfferedModel broken = offeredModel(QStringLiteral("acme/broken"));
    broken.priceRefused = QStringLiteral("The price of acme/broken is not usable: the amount of term 1: it is not a number.");
    offer.models.append(broken);
    description.capabilities.append(offer);
    return description;
}

inline const char *kCloudflare9b = "@cf/black-forest-labs/flux-2-klein-9b";

class Bench {
public:
    // `type` is the instance's provider type: a service on the internet by default (the world's own are omarchy, this computer's).
    explicit Bench(const QString &type = QStringLiteral("fal")) {
        world.type("fugue/paid",
                   "'capabilities': ['image.generate'], 'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'model', 'type': 'fugue/image-model', 'optional': true},"
                   " {'name': 'width', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'height', 'type': 'number', 'optional': true, 'integer': true},"
                   " {'name': 'steps', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'image', 'type': 'image', 'optional': true},"
                   " {'name': 'images', 'type': 'image', 'list': true, 'optional': true}],"
                   "'outputs': [{'name': 'image', 'type': 'image'}, {'name': 'text', 'type': 'text'}]",
                   nullptr);
        world.kernels.add("fugue/paid", std::make_shared<FakeGenerateKernel>());
        const auto none = [](const NodeContext &) -> Result<Values> { return Values{}; };
        world.type("fugue/photo", "'inputs': [], 'outputs': [{'name': 'pic', 'type': 'image'}]", none);
        world.type("fugue/captions", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]", none);
        cloud = world.provider("cloud", {});
        world.providers.last().instance.type = type;
        cloud->setDescription(pricedDescription());
    }

    // A paid node `g` on `model` with `extra` inputs ("'width': 2048, ..."), a sink after it, and what else the graph holds.
    static QByteArray node(const QString &id, const QString &model, const QString &extra = {}) {
        return QStringLiteral("'%1': {'type': 'fugue/paid', 'inputs': {'prompt': 'x', 'model': {'resource': 'fugue/image-model', 'name': '%2'}%3}},"
                              " 's%1': {'type': 'fugue/save', 'inputs': {'value': {'from': '%1.image'}}},")
            .arg(id, model, extra.isEmpty() ? QString() : QStringLiteral(", ") + extra)
            .toUtf8();
    }

    // Checks the graph (`nodes` without its braces), lets `edit` change the check, and estimates.
    CostEstimate cost(QByteArray nodes, const std::function<void(GraphCheck &)> &edit = {}) {
        nodes.chop(1); // the last comma
        graph = world.graph("{" + nodes + "}");
        check = checkGraph(graph, world.environment(), {});
        if (edit)
            edit(check);
        return estimateCost(graph, check, world.registry, check.described);
    }

    World world;
    std::shared_ptr<FakeProvider> cloud;
    CompiledGraph graph;
    GraphCheck check;
};


} // namespace fugue::test
