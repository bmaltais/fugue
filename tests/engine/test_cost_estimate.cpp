// What a run will cost, before it (#403, engine/cost_estimate.h): the prices of the four paid services as the providers ship them,
// applied to a real check of a graph routed to a fake instance that offers those models. Each case is worked out by hand from
// the vendors' prices (docs/spec.md 8.12 lists them with their sources); the sums are whole nano-dollars.
//
// Seam: checkGraph() through the scheduler's fake world (its states, routes and described are the real ones; a size that nothing
// predicts is written in the graph, and a cached node is the check's state set by hand), then estimateCost(). No network.

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include <limits>

#include "cost_support.h"

using namespace fugue;
using namespace fugue::test;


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
        QCOMPARE(fourK.line(), QStringLiteral("at least $0.113")); // Google bills the prompt's tokens too
        QCOMPARE(bench.cost(Bench::node("g", "gemini-nano-banana-2.1", "'width': 1024, 'height': 1024")).nano, NanoUsd(33600000));
        QCOMPARE(bench.cost(Bench::node("g", "gemini-3-pro-image", "'width': 2048, 'height': 2048")).nano, NanoUsd(134000000));
        QCOMPARE(bench.cost(Bench::node("g", "gemini-3-pro-image", "'width': 4096, 'height': 4096")).nano, NanoUsd(240000000));
        // A model with one size needs none written; a model with several and no size written cannot be priced.
        QCOMPARE(bench.cost(Bench::node("g", "gemini-3.1-flash-lite-image")).nano, NanoUsd(34000000));
        const CostEstimate noSize = bench.cost(Bench::node("g", "gemini-3-pro-image"));
        QCOMPARE(noSize.nano, NanoUsd(134000000)); // Gemini 3 image models make 1K by default (unset_size)
        QCOMPARE(noSize.line(), QStringLiteral("at least $0.134"));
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
    void anInstanceThatIsThisComputersIsNotCounted() {
        for (const char *own : {"omarchy", "fugue-helper", "ssh", "runpod", "http"}) {
            Bench bench(QString::fromLatin1(own)); // whatever it says of itself, even prices
            const CostEstimate estimate = bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024"));
            QVERIFY2(!estimate.hasEstimate(), own);
            QCOMPARE(estimate.nodes, 0);
        }
    }

    // A provider module off this machine is a service that may bill: with no price at all its nodes are unknown (never skipped, as free), and with a
    // price for some of its models, the others are. One that runs here and states no price is free and not counted (test_run_cost has the record's
    // side of it); one that runs here and states a price is. This computer's own types stay out (above).
    void aModuleThatGivesNoPriceMakesItsNodesUnknown() {
        Bench bench("acme-images");
        bench.world.providers.last().instance.address = QStringLiteral("https://images.example.com/v1");
        bench.cloud->setDescription(imageDescription({"acme/model"}));
        const CostEstimate none = bench.cost(Bench::node("g", "acme/model", "'width': 1024, 'height': 1024"));
        QCOMPARE(none.nodes, 1);
        QCOMPARE(none.unknown, QStringList{"g"});
        QCOMPARE(none.line(), QStringLiteral("unknown: 1 node cannot be priced"));
        // One that has a price is priced.
        bench.cloud->setDescription(pricedDescription());
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024")).nano, NanoUsd(25000000));
        // The same module here, with no price: free, nothing to pay and nothing unknown.
        bench.world.providers.last().instance.address.clear();
        bench.cloud->setDescription(imageDescription({"acme/model"}));
        const CostEstimate free = bench.cost(Bench::node("g", "acme/model", "'width': 1024, 'height': 1024"));
        QVERIFY(!free.hasEstimate());
        QCOMPARE(free.nodes, 0);
        QVERIFY(free.unknown.isEmpty());
        // With a price it bills, here or not.
        bench.cloud->setDescription(pricedDescription());
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024")).nano, NanoUsd(25000000));
    }

    // What each paid service alone would charge (the Run on list, #403 part 3): the estimate keeps which instance each counted node goes to, and `ofService`
    // is the sum of its nodes with their own qualifiers; the JSON carries one entry a service, in graph order, with the figure's words.
    void eachServiceHasItsOwnFigureAndQualifiers() {
        Bench bench;
        auto other = bench.world.provider("other", {});
        bench.world.providers.last().instance.type = QStringLiteral("replicate");
        other->setDescription(pricedDescription());
        bench.cloud->setDescription(pricedDescription());
        // Bench's own service is "cloud" (fal.ai's model, confirmed? no: fal's megapixel is not stated, so "about"); pin the second node to "other".
        const CostEstimate estimate = bench.cost(Bench::node("a", "fal-ai/flux/dev", "'width': 1024, 'height': 1024") + Bench::node("b", "my-org/my-model") +
                                                 Bench::node("c", "fal-ai/flux/dev", "'width': 1024, 'height': 1024"),
                                                 [](GraphCheck &check) { check.routes["c"].instance = QStringLiteral("other"); });
        QCOMPARE(estimate.services, (QStringList{"cloud", "other"}));
        QCOMPARE(estimate.instanceOf.value("b"), QStringLiteral("cloud"));
        const CostEstimate mine = estimate.ofService("cloud"), theirs = estimate.ofService("other");
        QCOMPARE(mine.nodes, 2); // a and b
        QCOMPARE(mine.known, 1); // b has no price
        QCOMPARE(mine.unknown, QStringList{"b"});
        QCOMPARE(mine.kind(), QStringLiteral("at_least"));
        QCOMPARE(mine.nano, NanoUsd(25000000));
        QCOMPARE(theirs.nodes, 1);
        QCOMPARE(theirs.known, 1);
        QVERIFY(theirs.unknown.isEmpty());
        QVERIFY(!theirs.atLeast()); // the other service's figure is not made partial by the first one's node
        QCOMPARE(theirs.nano, NanoUsd(25000000));
        QCOMPARE(mine.nano + theirs.nano, estimate.nano);
        const QJsonArray services = estimate.toJson().value("services").toArray();
        QCOMPARE(services.size(), 2);
        QCOMPARE(services.at(0).toObject().value("name").toString(), QStringLiteral("cloud"));
        QCOMPARE(services.at(0).toObject().value("kind").toString(), QStringLiteral("at_least"));
        QCOMPARE(services.at(0).toObject().value("amount").toString(), mine.amount());
        QCOMPARE(services.at(1).toObject().value("amount").toString(), theirs.amount());
        QCOMPARE(estimate.toJson().value("kind").toString(), QStringLiteral("at_least"));
        QCOMPARE(estimate.toJson().value("amount").toString(), estimate.amount());
        // Nothing paid would run: no kind to word, no figure.
        const CostEstimate none = bench.cost(Bench::node("a", "fal-ai/flux/dev", "'width': 1024, 'height': 1024"), [](GraphCheck &check) { check.states["a"] = NodeState::Cached; });
        QCOMPARE(none.kind(), QStringLiteral("none"));
        QVERIFY(none.amount().isEmpty());
        QVERIFY(none.services.isEmpty());
    }

    // A service's sum that does not fit is held at the greatest figure, which is lower than what it adds up to: it says "at least", though the whole run's
    // own flags (made while it added in graph order) do not name its nodes.
    void aServiceSumThatIsHeldSaysAtLeast() {
        CostEstimate estimate;
        const NanoUsd big = std::numeric_limits<NanoUsd>::max() - 5;
        estimate.services = QStringList{"cloud"};
        estimate.nodes = 2;
        estimate.known = 2;
        for (const QString &path : {QStringLiteral("a"), QStringLiteral("b")}) {
            estimate.instanceOf.insert(path, QStringLiteral("cloud"));
            estimate.perNode.insert(path, big);
        }
        estimate.nano = big;
        QVERIFY(!estimate.atLeast());
        const CostEstimate own = estimate.ofService("cloud");
        QCOMPARE(own.nano, std::numeric_limits<NanoUsd>::max());
        QVERIFY(own.atLeast());
        QCOMPARE(own.kind(), QStringLiteral("at_least"));
        QCOMPARE(own.partial.size(), 1);
    }

    // A model of the same name under another capability is no model of the node: its price is not this node's.
    void aModelIsFoundByTheCapabilityOfTheNodeAsWellAsItsName() {
        Bench bench;
        Description description = imageDescription({"acme/model"}); // image.generate: no price
        CapabilityOffer other;
        other.capability = QStringLiteral("text.generate");
        OfferedModel priced = offeredModel(QStringLiteral("acme/model"));
        priced.price = *falShippedModels().at(1).price.price;
        other.models.append(priced);
        description.capabilities.append(other);
        bench.cloud->setDescription(description);
        const CostEstimate estimate = bench.cost(Bench::node("g", "acme/model", "'width': 1024, 'height': 1024"));
        QCOMPARE(estimate.unknown, QStringList{"g"});
        QCOMPARE(estimate.nano, NanoUsd(0));
    }

    // A mapped node whose pictures come one by one from a node of three items: the check has the size of the first item's picture and no
    // other, so the first item is priced and the others are not known (they add nothing, and the figure says "at least"), never three times the
    // first. The size the node's own kernel once predicted from the first item (sizes["g"]) is not used either.
    void aMappedNodeIsPricedOnlyWhereItsItemsAreKnown() {
        Bench bench;
        const QByteArray graph = Bench::node("g", "fal-ai/flux/dev", "'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},";
        const auto three = [](GraphCheck &check) {
            check.sizes["p"] = PictureSizes{{"pic", QSize(1000, 600)}}; // the first item's: fitted to 1344 x 768, under a megapixel
            check.sizes["g"] = PictureSizes{{"image", QSize(1344, 768)}}; // what Generate Image's kernel said of the first item
            check.itemTotals["p"] = 3;
        };
        const CostEstimate estimate = bench.cost(graph, three);
        QCOMPARE(estimate.nano, NanoUsd(25000000)); // one item, $0.025: not 3 x
        QCOMPARE(estimate.partial, QStringList{"g"});
        QVERIFY(estimate.atLeast());
        QCOMPARE(estimate.line(), QStringLiteral("at least $0.025"));
        // The same picture from a node of one item is every item's: priced once, exact.
        const CostEstimate one = bench.cost(graph, [](GraphCheck &check) { check.sizes["p"] = PictureSizes{{"pic", QSize(1000, 600)}}; });
        QCOMPARE(one.nano, NanoUsd(25000000));
        QVERIFY(one.partial.isEmpty());
        // A price that needs no size is every item's, mapped or not: $0.04 each.
        const CostEstimate flat = bench.cost(Bench::node("g", "fal-ai/flux-pro/kontext", "'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},", three);
        QCOMPARE(flat.nano, NanoUsd(3 * 40000000));
        QVERIFY(flat.partial.isEmpty());
    }

    // A figure rounds the way that keeps it on the safe side: up when it is exact or about, down when it is "at least".
    void aFigureNeverRoundsToTheWrongSideOfTheBill() {
        Bench bench;
        const char *schnell = "@cf/black-forest-labs/flux-1-schnell";
        // Four 512 tiles at $0.0000528 and 4 steps at $0.0001056: $0.0006336, which is $0.0007 and not $0.0006.
        const CostEstimate about = bench.cost(Bench::node("g", schnell));
        QCOMPARE(about.nano, NanoUsd(633600));
        QCOMPARE(about.line(), QStringLiteral("about $0.0007"));
        // Another node that cannot be priced makes it a floor: $0.0006.
        const CostEstimate least = bench.cost(Bench::node("g", schnell) + Bench::node("h", "my-org/my-model"));
        QCOMPARE(least.line(), QStringLiteral("at least $0.0006"));
    }

    // Cloudflare bills FLUX.1 schnell by the step: the steps written are the steps billed, 4 when none is, and a count that comes by a link is not known.
    void cloudflareSchnellIsBilledByTheStepsSent() {
        Bench bench;
        const char *schnell = "@cf/black-forest-labs/flux-1-schnell";
        QCOMPARE(bench.cost(Bench::node("g", schnell, "'steps': 8")).nano, NanoUsd(211200 + 8 * 105600));
        QCOMPARE(bench.cost(Bench::node("g", schnell, "'steps': 1")).nano, NanoUsd(211200 + 105600));
        QCOMPARE(bench.cost(Bench::node("g", schnell, "'steps': {'from': 'n.seed'}") + "'n': {'type': 'fugue/seeded', 'inputs': {'seed': 5}},").unknown, QStringList{"g"});
    }

    // Replicate sends klein a count of megapixels, the nearest it offers to the size asked for, and bills those: 1500 x 1500 (2.25 MP) is 2, 3000 x 3000
    // (8.6 MP) is 4. With a picture in, no count is sent and the vendor's own size applies: not known.
    void replicateKleinIsBilledByTheMegapixelsSent() {
        Bench bench;
        const char *klein = "black-forest-labs/flux-2-klein-4b";
        QCOMPARE(bench.cost(Bench::node("g", klein, "'width': 1500, 'height': 1500")).nano, NanoUsd(2000000));
        QCOMPARE(bench.cost(Bench::node("g", klein, "'width': 3000, 'height': 3000")).nano, NanoUsd(4000000));
        QCOMPARE(bench.cost(Bench::node("g", klein, "'width': 512, 'height': 512")).nano, NanoUsd(1000000)); // a quarter, billed as one (the vendor's rounding is not stated)
        const CostEstimate pictured = bench.cost(Bench::node("g", klein, "'width': 1024, 'height': 1024, 'image': {'from': 'p.pic'}") + "'p': {'type': 'fugue/photo'},");
        QCOMPARE(pictured.unknown, QStringList{"g"});
    }

    // What a hostile description says (a price at the limit, sizes and steps near 2^31, a thousand million items) is a node that cannot be priced, never a
    // number that wrapped; a figure past what 64 bits hold stops at the top and says "at least".
    void aHostileDescriptionIsUnknownNeverAWrappedNumber() {
        Bench bench;
        const Result<Price> priced = parsePrice(QJsonDocument::fromJson(R"({"terms": [{"per": "step_mp", "amount_usd": 1000}, {"per": "output_mp", "amount_usd": 1000}]})").object(), "hostile");
        QVERIFY(priced.ok());
        Description description;
        CapabilityOffer offer;
        offer.capability = QStringLiteral("image.generate");
        OfferedModel big = offeredModel(QStringLiteral("acme/big"));
        big.price = priced.value();
        big.defaults = QJsonObject{{"width", 2147483647}, {"height", 2147483647}, {"steps", 2147483647}};
        offer.models.append(big);
        OfferedModel limit = offeredModel(QStringLiteral("acme/limit"));
        limit.price = priced.value();
        limit.defaults = QJsonObject{{"width", 65536}, {"height", 65536}, {"steps", 10000}};
        offer.models.append(limit);
        description.capabilities.append(offer);
        bench.cloud->setDescription(description);
        const CostEstimate beyond = bench.cost(Bench::node("g", "acme/big"));
        QCOMPARE(beyond.unknown, QStringList{"g"});
        QCOMPARE(beyond.nano, NanoUsd(0));
        // At the bounds: 4096 MP x 10000 steps x $1000 does not fit in 64 bits; it stops at the top, and it says so.
        const CostEstimate atLimit = bench.cost(Bench::node("g", "acme/limit"));
        QCOMPARE(atLimit.nano, std::numeric_limits<NanoUsd>::max());
        QVERIFY(atLimit.atLeast());
        // A written side or step count beyond the bounds, and a count of items that no run makes.
        bench.cloud->setDescription(pricedDescription());
        const CostEstimate beyondSide = bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 100000, 'height': 1024"));
        QCOMPARE(beyondSide.nodes, 1);
        QCOMPARE(beyondSide.unknown, QStringList{"g"});
        QCOMPARE(bench.cost(Bench::node("g", "@cf/black-forest-labs/flux-1-schnell", "'steps': 100000")).unknown, QStringList{"g"});
        QCOMPARE(bench.cost(Bench::node("g", "fal-ai/flux/dev", "'width': 1024, 'height': 1024"), [](GraphCheck &check) { check.itemTotals["g"] = 2000000000; check.items["g"] = 2000000000; }).unknown,
                 QStringList{"g"});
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
