// What a run will cost, before it (#403, engine/cost_estimate.h): the prices of the four paid services as the providers ship them,
// applied to a real check of a graph routed to a fake instance that offers those models. Each case is worked out by hand from
// the vendors' prices (docs/spec.md 8.12 lists them with their sources); the sums are whole nano-dollars.
//
// Seam: checkGraph() through the scheduler's fake world (its states, routes and described are the real ones; a size that nothing
// predicts is written in the graph, and a cached node is the check's state set by hand), then estimateCost(). No network.

#include <QJsonArray>
#include <QtTest>

#include "engine/cloudflare_provider.h"
#include "engine/cost_estimate.h"
#include "engine/fal_provider.h"
#include "engine/gemini_provider.h"
#include "engine/replicate_provider.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

template <typename Model> OfferedModel offered(const Model &model, const QJsonObject &defaults) {
    OfferedModel offer = offeredModel(model.id);
    offer.price = model.price.price;
    offer.defaults = defaults;
    return offer;
}

Description pricedDescription() {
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

const char *kCloudflare9b = "@cf/black-forest-labs/flux-2-klein-9b";

class Bench {
public:
    Bench() {
        world.type("fugue/paid",
                   "'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'model', 'type': 'fugue/image-model', 'optional': true},"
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

} // namespace

class TestCostEstimate : public QObject {
    Q_OBJECT

private slots:
    // Cloudflare FLUX.2 klein 9B at 2 megapixels (2048 x 1024): $0.015 for the first megapixel and $0.002 for the second, not $0.030
    // (developers.cloudflare.com/workers-ai/platform/pricing, read 2026-12-01). The vendor does not say how it rounds: "about".
    void cloudflareKlein9bAtTwoMegapixelsIsFifteenThousandthsPlusTwo() {
        Bench bench;
        const CostEstimate estimate = bench.cost(Bench::node("g", kCloudflare9b, "'width': 2048, 'height': 1024"));
        QCOMPARE(estimate.nano, NanoUsd(17000000)); // $0.017
        QCOMPARE(estimate.nodes, 1);
        QCOMPARE(estimate.known, 1);
        QVERIFY(estimate.approximate);
        QVERIFY(!estimate.atLeast());
        QCOMPARE(estimate.line(), QStringLiteral("about $0.017"));
        QCOMPARE(estimate.toJson().value("usd").toDouble(), 0.017);
        QCOMPARE(estimate.toJson().value("node_usd").toObject().value("g").toDouble(), 0.017);
        // One megapixel is the first megapixel alone; a picture sent in adds $0.002 per megapixel of it (a 1024 x 1024 reference).
        QCOMPARE(bench.cost(Bench::node("g", kCloudflare9b, "'width': 1024, 'height': 1024")).nano, NanoUsd(15000000));
        const CostEstimate edited = bench.cost(Bench::node("g", kCloudflare9b, "'width': 1024, 'height': 1024, 'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},",
                                               [](GraphCheck &check) { check.sizes["p"] = PictureSizes{{"pic", QSize(1024, 1024)}}; });
        QCOMPARE(edited.nano, NanoUsd(17000000)); // 15 + 2
        QVERIFY(!edited.atLeast());
        // A start image is cut to the size the node asks for before it is sent, so its own size is not needed: 1024 x 1024 goes to
        // Cloudflare within 511 x 511 (about a quarter of a megapixel, billed as one).
        const CostEstimate unread = bench.cost(Bench::node("g", kCloudflare9b, "'width': 1024, 'height': 1024, 'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},");
        QCOMPARE(unread.nano, NanoUsd(17000000));
        QVERIFY(unread.inputsUnpriced.isEmpty());
        QCOMPARE(unread.line(), QStringLiteral("about $0.017"));
    }

    // Gemini bills a picture by its size tier (ai.google.dev/gemini-api/docs/pricing, 2026-12-01): Nano Banana 2.1 at 4K is $0.113, not
    // the $0.034 of 1K; Pro at 2K is $0.134 and at 4K $0.24. The size picks the tier as the request does (the longer side).
    void geminiPicksItsTierFromTheSize() {
        Bench bench;
        const CostEstimate fourK = bench.cost(Bench::node("g", "gemini-nano-banana-2.1", "'width': 4096, 'height': 2304"));
        QCOMPARE(fourK.nano, NanoUsd(113000000));
        QVERIFY(!fourK.approximate);
        QCOMPARE(fourK.line(), QStringLiteral("$0.113"));
        QCOMPARE(bench.cost(Bench::node("g", "gemini-nano-banana-2.1", "'width': 1024, 'height': 1024")).nano, NanoUsd(33600000));
        QCOMPARE(bench.cost(Bench::node("g", "gemini-3-pro-image", "'width': 2048, 'height': 2048")).nano, NanoUsd(134000000));
        QCOMPARE(bench.cost(Bench::node("g", "gemini-3-pro-image", "'width': 4096, 'height': 4096")).nano, NanoUsd(240000000));
        // A model with one size needs none written; a model with several and no size written cannot be priced.
        QCOMPARE(bench.cost(Bench::node("g", "gemini-3.1-flash-lite-image")).nano, NanoUsd(34000000));
        const CostEstimate noSize = bench.cost(Bench::node("g", "gemini-3-pro-image"));
        QCOMPARE(noSize.nano, NanoUsd(134000000)); // Gemini 3 image models make 1K by default (unset_size)
        QCOMPARE(noSize.line(), QStringLiteral("$0.134"));
        // A model whose page names no default (Nano Banana 2.1) cannot be priced with no size written.
        const CostEstimate noDefault = bench.cost(Bench::node("g", "gemini-nano-banana-2.1"));
        QCOMPARE(noDefault.unknown, QStringList{"g"});
        QCOMPARE(noDefault.nano, NanoUsd(0));
        QCOMPARE(noDefault.line(), QStringLiteral("unknown: 1 node cannot be priced")); // never "$0"
        // A picture goes in and Google bills its tokens on top: at least.
        const CostEstimate edit = bench.cost(Bench::node("g", "gemini-3-pro-image", "'width': 2048, 'height': 2048, 'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},");
        QCOMPARE(edit.nano, NanoUsd(134000000));
        QCOMPARE(edit.inputsUnpriced, QStringList{"g"});
        QCOMPARE(edit.line(), QStringLiteral("at least $0.134"));
    }

    // fal bills "by rounding up to the nearest megapixel" (fal.ai/models/fal-ai/flux/dev, 2026-12-01): 1024 x 1536 is 1.5 megapixels
    // and costs two, a 1280 x 720 picture is under one and costs one.
    void falRoundsTheMegapixelsUpPerPicture() {
        Bench bench;
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1536")).nano, NanoUsd(50000000));
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024")).nano, NanoUsd(25000000));
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1280, 'height': 720")).nano, NanoUsd(25000000));
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1536")).line(), QStringLiteral("about $0.05")); // fal.ai does not say what a megapixel is
        // A fixed price per edit needs no size.
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux-pro/kontext")).nano, NanoUsd(40000000));
        // No size written: fal.ai's own default applies, landscape_4_3 (1024 x 768, under a megapixel: one).
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev")).nano, NanoUsd(25000000));
        // A side written alone is no size sent either.
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 2048")).nano, NanoUsd(25000000));
        // The vendor does not state its rounding for z-image: rounded up and said to be about.
        const CostEstimate zImage = bench.cost(Bench::node("g", "fal-ai/z-image/turbo", "'width': 1024, 'height': 1536"));
        QCOMPARE(zImage.nano, NanoUsd(10000000));
        QCOMPARE(zImage.line(), QStringLiteral("about $0.01"));
    }

    // Replicate's FLUX schnell is $3.00 per thousand output images (replicate.com/pricing, 2026-12-01): $0.003 a picture, whatever its size.
    void replicateBillsAnOutputImage() {
        Bench bench;
        const CostEstimate estimate = bench.cost(Bench::node("g", "black-forest-labs/flux-schnell"));
        QCOMPARE(estimate.nano, NanoUsd(3000000));
        QVERIFY(!estimate.approximate);
        QCOMPARE(estimate.line(), QStringLiteral("$0.003"));
        // A price the vendor's page did not confirm is shipped as it was and says "about".
        const CostEstimate unconfirmed = bench.cost(Bench::node("g", "qwen/qwen-image"));
        QCOMPARE(unconfirmed.nano, NanoUsd(25000000));
        QCOMPARE(unconfirmed.line(), QStringLiteral("about $0.025"));
    }

    // Cloudflare's FLUX.2 dev is billed by the megapixel for each step: 1 megapixel at the model's 25 steps, then at the 10 written.
    void cloudflareBillsEachStepOfAMegapixel() {
        Bench bench;
        const char *dev = "@cf/black-forest-labs/flux-2-dev";
        QCOMPARE(bench.cost(Bench::node("g", dev, "'width': 1024, 'height': 1024")).nano, NanoUsd(25 * 1600000)); // $0.04
        QCOMPARE(bench.cost(Bench::node("g", dev, "'width': 1024, 'height': 1024, 'steps': 10")).nano, NanoUsd(10 * 1600000));
        QCOMPARE(bench.cost(Bench::node("g", dev, "'width': 1024, 'height': 1024, 'steps': {'from': 'n.seed'}") + "'n': {'type': 'fugue/seeded', 'inputs': {'seed': 5}},").unknown, QStringList{"g"});
    }

    // A mapped node costs per item: the check's plan says how many of its items would run (the cached ones cost nothing).
    void aMappedNodeCostsItsItemsThatWouldRun() {
        Bench bench;
        const auto plan = [](GraphCheck &check) {
            check.itemTotals["g"] = 4;
            check.items["g"] = 3; // one of the four is cached
        };
        const CostEstimate estimate = bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024"), plan);
        QCOMPARE(estimate.nano, NanoUsd(3 * 25000000));
        QVERIFY(!estimate.atLeast());
        QCOMPARE(estimate.toJson().value("node_usd").toObject().value("g").toDouble(), 0.075);
        // A list whose length only a run knows is counted as one item, and the total says "at least".
        const CostEstimate listed = bench.cost(QByteArray("'m': {'type': 'fugue/captions'},"
                                                           " 'g': {'type': 'fugue/paid', 'inputs': {'prompt': {'from': 'm.items'}, 'model': {'resource': 'fugue/image-model', 'name': 'fal-ai/flux/dev'},"
                                                           " 'width': 1024, 'height': 1024}}, 'sg': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.image'}}},"));
        QCOMPARE(listed.nano, NanoUsd(25000000));
        QCOMPARE(listed.uncounted, QStringList{"g"});
        QVERIFY(listed.atLeast());
        QCOMPARE(listed.line(), QStringLiteral("at least $0.025"));
    }

    // A node served from the cache, or frozen, costs nothing; with only those the answer is that there is nothing to pay.
    void aCachedOrFrozenNodeCostsNothing() {
        Bench bench;
        const QByteArray two = Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024") + Bench::node("h", "fal-ai/flux/dev", "'width': 1024, 'height': 1024");
        const CostEstimate half = bench.cost(two, [](GraphCheck &check) { check.states["g"] = NodeState::Cached; });
        QCOMPARE(half.nano, NanoUsd(25000000)); // h only
        QCOMPARE(half.cached, 1);
        QCOMPARE(half.nodes, 1);
        const CostEstimate all = bench.cost(two, [](GraphCheck &check) {
            check.states["g"] = NodeState::Cached;
            check.states["h"] = NodeState::Cached;
        });
        QCOMPARE(all.nano, NanoUsd(0));
        QVERIFY(all.hasEstimate());
        QVERIFY(!all.atLeast());
        QCOMPARE(all.line(), QStringLiteral("nothing to pay: every paid node is cached"));
        const CostEstimate frozen = bench.cost(two, [](GraphCheck &check) {
            check.states["g"] = NodeState::Frozen;
            check.states["h"] = NodeState::Frozen;
        });
        QVERIFY(!frozen.hasEstimate());
        QCOMPARE(frozen.nano, NanoUsd(0));
    }

    // A model with no price (one the person added) is unknown, never free: the total is "at least" what the priced nodes make.
    void aNodeWithoutAPriceMakesTheTotalAtLeast() {
        Bench bench;
        const CostEstimate estimate = bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024") + Bench::node("h", "my-org/my-model"));
        QCOMPARE(estimate.nodes, 2);
        QCOMPARE(estimate.known, 1);
        QCOMPARE(estimate.unknown, QStringList{"h"});
        QCOMPARE(estimate.nano, NanoUsd(25000000));
        QVERIFY(estimate.atLeast());
        QCOMPARE(estimate.line(), QStringLiteral("at least $0.025"));
        QVERIFY(estimate.toJson().value("at_least").toBool());
        QVERIFY(estimate.refused.isEmpty()); // it was never given one
        // Alone it says it does not know.
        const CostEstimate alone = bench.cost(Bench::node("h", "my-org/my-model"));
        QCOMPARE(alone.nano, NanoUsd(0));
        QCOMPARE(alone.known, 0);
        QCOMPARE(alone.line(), QStringLiteral("unknown: 1 node cannot be priced"));
    }

    // A price a module gave that is malformed was refused when its describe was read: the model has none, and the words follow it to the node.
    void aMalformedPriceIsRefusedAndTheNodeIsUnknownNotFree() {
        Bench bench;
        const CostEstimate estimate = bench.cost(Bench::node("g", "acme/broken", "'width': 1024, 'height': 1024"));
        QCOMPARE(estimate.unknown, QStringList{"g"});
        QVERIFY(estimate.refused.value("g").contains("it is not a number"));
        QCOMPARE(estimate.toJson().value("refused").toObject().value("g").toString(), estimate.refused.value("g"));
        QVERIFY(estimate.atLeast());
        QCOMPARE(estimate.line(), QStringLiteral("unknown: 1 node cannot be priced"));
    }

    // An instance that states no prices (this computer's own helper, a host) costs nothing here and is not counted.
    void anInstanceWithoutPricesIsNotCounted() {
        Bench bench;
        bench.cloud->setDescription(imageDescription({"fal-ai/flux/dev"}));
        const CostEstimate estimate = bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024"));
        QVERIFY(!estimate.hasEstimate());
        QCOMPARE(estimate.nodes, 0);
    }

    // The default size of a model that has one prices a node that wrote none, unless a picture goes in (then it is the picture's).
    void aModelsDefaultSizePricesAnUnwrittenSize() {
        Bench bench;
        OfferedModel model = offeredModel("fal-ai/flux/dev");
        model.price = *falShippedModels().at(1).price.price;
        model.defaults = QJsonObject{{"width", 1024}, {"height", 1536}};
        Description description = imageDescription({});
        description.capabilities.first().models.append(model);
        bench.cloud->setDescription(description);
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev")).nano, NanoUsd(50000000));
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},").unknown, QStringList{"g"});
    }
};

QTEST_GUILESS_MAIN(TestCostEstimate)
#include "test_cost_estimate.moc"
