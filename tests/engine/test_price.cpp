// What a paid service charges for a model (#403, engine/price.h): a price is parsed once where a model list is read, an illegal one is
// refused in words (the model is then offered with no price, which is unknown, never zero), money is whole nano-dollars, and a
// model's title is made from its terms.
//
// Seam: parsePrice and parseDescription, and the four shipped tables as the providers read them. No network.

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include "engine/cloudflare_provider.h"
#include "engine/fal_provider.h"
#include "engine/gemini_provider.h"
#include "engine/price.h"
#include "engine/replicate_provider.h"

using namespace fugue;

namespace {

QJsonObject json(const QByteArray &text) {
    QByteArray bytes(text);
    bytes.replace('\'', '"');
    return QJsonDocument::fromJson(bytes).object();
}

QJsonValue priceOf(const QByteArray &terms, const QByteArray &rest = {}) { return json("{'terms': " + terms + (rest.isEmpty() ? "" : ", " + rest) + "}"); }

template <typename Model> QString textOf(const QList<Model> &models, const QString &id) {
    for (const Model &model : models)
        if (model.id == id)
            return model.price.price ? model.price.price->text() : QString();
    return QStringLiteral("(no such model)");
}

} // namespace

class TestPrice : public QObject {
    Q_OBJECT

private slots:
    // Money is an integer: 0.1 + 0.2 is exactly 0.3, which a double sum is not.
    void amountsAreWholeNanoDollars() {
        const Result<Price> price = parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0.1}, {'per': 'image', 'amount_usd': 0.2}]"), "toy");
        QVERIFY2(price.ok(), qPrintable(price.error().message));
        QCOMPARE(price->terms.at(0).amount, NanoUsd(100000000));
        QCOMPARE(price->terms.at(0).amount + price->terms.at(1).amount, NanoUsd(300000000));
        QCOMPARE(amountText(price->terms.at(0).amount + price->terms.at(1).amount), QStringLiteral("$0.30"));
        QCOMPARE(amountText(52800), QStringLiteral("$0.0000528")); // a fraction of a thousandth of a dollar keeps its digits
        QCOMPARE(amountText(12500000000), QStringLiteral("$12.50"));
        QCOMPARE(parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0.000236}]"), "toy")->terms.first().amount, NanoUsd(236000));
    }

    // A price that is not well formed is refused in words naming the model, with nothing repaired.
    void anIllegalPriceIsRefusedInWords() {
        struct Bad {
            QByteArray price;
            QString says;
        };
        const QList<Bad> bad{
            {"[]", "it is not an object"},
            {"{'terms': []}", "it has no terms"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'cost': 1}", "\"cost\" is not a field"},
            {"{'terms': [{'per': 'kilo', 'amount_usd': 0.04}]}", "per \"kilo\""},
            {"{'terms': [{'per': 'image'}]}", "it is missing"},
            {"{'terms': [{'per': 'image', 'amount_usd': '0.04'}]}", "it is not a number"},
            {"{'terms': [{'per': 'image', 'amount_usd': -0.01}]}", "between 0 and 1000"},
            {"{'terms': [{'per': 'image', 'amount_usd': 5000}]}", "between 0 and 1000"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.0000000001}]}", "more than 9 decimals"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04, 'tiers': [{'size': '1K', 'amount_usd': 0.04}]}]}", "both an amount and tiers"},
            {"{'terms': [{'per': 'output_mp', 'tiers': [{'size': '1K', 'amount_usd': 0.04}]}]}", "only an image term takes"},
            {"{'terms': [{'per': 'image', 'tiers': [{'size': '1K', 'amount_usd': 0.04}, {'size': '1024', 'amount_usd': 0.05}]}]}", "not a size or is repeated"},
            {"{'terms': [{'per': 'image', 'tiers': [{'size': 'big', 'amount_usd': 0.04}]}]}", "not a size or is repeated"},
            {"{'terms': [{'per': 'image', 'first': 0.1, 'amount_usd': 0.04}]}", "only an output_mp or input_mp term takes"},
            {"{'terms': [{'per': 'image', 'round': 'up', 'amount_usd': 0.04}]}", "only a megapixel term takes"},
            {"{'terms': [{'per': 'output_mp', 'round': 'sideways', 'amount_usd': 0.04}]}", "none of up, none, unknown"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'approximate': 'yes'}", "not true or false"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'checked': 'yesterday'}", "not a date"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'source': 7}", "not text"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'unset_size': {'width': 1024, 'height': 768}}", "the page that names them"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'unset_size': {'width': 0, 'height': 768, 'source': 'https://x.test'}}", "of 1 to 65536"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'unset_size': {'width': 1, 'height': 2, 'source': 'https://x.test', 'depth': 3}}", "no field \"depth\""},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'input_max_side': 511.5}", "whole number of pixels"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'input_max_side': 0}", "whole number of pixels"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'output_sides': {'min': 2000, 'max': 256}}", "\"output_sides\""},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'output_sides': {'min': 256}}", "\"output_sides\""},
            {"{'terms': [{'per': 'step', 'amount_usd': 0.04, 'round': 'up'}]}", "only a megapixel term takes"},
            {"{'terms': [{'per': 'step', 'amount_usd': 0.04, 'first': 0.1}]}", "only an output_mp or input_mp term takes"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'prompt_unpriced': 'yes'}", "not true or false"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'output_megapixels': []}", "\"output_megapixels\""},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'output_megapixels': [1, 0]}", "not a number above 0"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'output_megapixels': [1, 'two']}", "not a number above 0"},
            {"{'terms': [{'per': 'image', 'amount_usd': 0.04}], 'output_megapixels': [1, 100000]}", "not a number above 0"},
        };
        for (const Bad &entry : bad) {
            QByteArray text = entry.price;
            text.replace('\'', '"');
            const Result<Price> price = parsePrice(QJsonDocument::fromJson("[" + text + "]").array().first(), QStringLiteral("fal.ai toy"));
            QVERIFY2(!price.ok(), entry.price.constData());
            QCOMPARE(price.error().code, QStringLiteral("price_invalid"));
            QVERIFY2(price.error().message.contains("fal.ai toy"), qPrintable(price.error().message)); // names the model
            QVERIFY2(price.error().message.contains(entry.says), qPrintable(entry.says + " in " + price.error().message));
        }
        QVERIFY(parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0}]"), "free").ok()); // an explicit zero is a price: free
    }

    // What the vendor does with the sizes a node sends: the size it makes when sent none, the side the pictures it is sent are held
    // within, the range of the output's sides. Each is read, written back as it was read and refused when it is not usable.
    void aPriceCarriesWhatTheVendorDoesWithTheSizes() {
        const Result<Price> price = parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0.04}]",
                                                       "'unset_size': {'width': 1024, 'height': 768, 'source': 'https://fal.ai/models/x/api'},"
                                                       " 'input_max_side': 511, 'output_sides': {'min': 256, 'max': 1920}"),
                                               "toy");
        QVERIFY2(price.ok(), qPrintable(price.error().message));
        QCOMPARE(price->unsetSize->size, QSize(1024, 768));
        QCOMPARE(price->unsetSize->source, QStringLiteral("https://fal.ai/models/x/api"));
        QCOMPARE(*price->inputMaxSide, 511);
        QCOMPARE(*price->outputSides, (std::pair<int, int>(256, 1920)));
        const Result<Price> again = parsePrice(price->toJson(), "toy");
        QVERIFY(again.ok());
        QCOMPARE(again->toJson(), price->toJson());
        QVERIFY(!parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0.04}]"), "toy")->unsetSize); // none: unknown, never a guess
    }

    // What the vendor bills beside the terms, and the megapixels a provider sends: read, written back as read, and in the title only as the terms.
    void aPriceCarriesWhatItDoesNotCountAndTheMegapixelsSent() {
        const Result<Price> price = parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0.0002112}, {'per': 'step', 'amount_usd': 0.0001056}]",
                                                       "'prompt_unpriced': true, 'output_megapixels': [0.25, 1, 4], 'approximate': true"),
                                               "toy");
        QVERIFY2(price.ok(), qPrintable(price.error().message));
        QVERIFY(price->promptUnpriced);
        QCOMPARE(price->outputMegapixels, (QList<double>{0.25, 1, 4}));
        QCOMPARE(price->terms.at(1).per, PriceTerm::Per::Step);
        QCOMPARE(price->terms.at(1).amount, NanoUsd(105600));
        QCOMPARE(price->text(), QStringLiteral("~$0.0002112/image, $0.0001056/step"));
        QCOMPARE(parsePrice(price->toJson(), "toy")->toJson(), price->toJson());
        QVERIFY(!parsePrice(priceOf("[{'per': 'image', 'amount_usd': 0.04}]"), "toy")->promptUnpriced);
    }

    // A picture sent within a side keeps its aspect, is never enlarged, and has at least a pixel: a few of the sizes Cloudflare is sent.
    void aPictureWithinASideKeepsItsAspect() {
        QCOMPARE(withinSide(QSize(1024, 768), 511), QSize(511, 383));
        QCOMPARE(withinSide(QSize(768, 1024), 511), QSize(383, 511));
        QCOMPARE(withinSide(QSize(1344, 768), 511), QSize(511, 292));
        QCOMPARE(withinSide(QSize(700, 1400), 511), QSize(256, 511)); // 255.5 is rounded up
        QCOMPARE(withinSide(QSize(300, 200), 511), QSize(300, 200));
        QCOMPARE(withinSide(QSize(512, 512), 511), QSize(511, 511));
        QCOMPARE(withinSide(QSize(1, 1000), 511), QSize(1, 511));
    }

    // A module's describe: an absent price is unknown, a refused one says why and is unknown too, a good one is carried.
    void aModulesDescribeCarriesItsPricesAndRefusesBadOnes() {
        const QJsonObject reply = json(
            "{'engine': 'toy', 'capabilities': {'image.generate': {'models': ["
            " {'name': 'priced', 'price': {'terms': [{'per': 'image', 'amount_usd': 0.02}], 'checked': '2026-12-01', 'source': 'https://example.test/p'}},"
            " {'name': 'bare'},"
            " {'name': 'broken', 'price': {'terms': [{'per': 'image', 'amount_usd': -1}]}}]}}}");
        const Description described = parseDescription(reply, "toy", {});
        const QList<OfferedModel> models = described.offer("image.generate")->models;
        QCOMPARE(models.size(), 3);
        QVERIFY(models.at(0).price);
        QCOMPARE(models.at(0).price->terms.first().amount, NanoUsd(20000000));
        QCOMPARE(models.at(0).price->checked, QDate(2026, 12, 1));
        QCOMPARE(models.at(0).price->source, QStringLiteral("https://example.test/p"));
        QVERIFY(!models.at(1).price); // no price: unknown, not zero
        QVERIFY(models.at(1).priceRefused.isEmpty());
        QVERIFY(!models.at(2).price); // refused
        QVERIFY2(models.at(2).priceRefused.contains("between 0 and 1000"), qPrintable(models.at(2).priceRefused));
    }

    // The title is the terms in words.
    void aTitleIsMadeFromTheTerms() {
        const auto text = [](const QByteArray &terms, const QByteArray &rest = {}) { return parsePrice(priceOf(terms, rest), "toy")->text(); };
        QCOMPARE(text("[{'per': 'image', 'amount_usd': 0.04}]"), QStringLiteral("$0.04/image"));
        QCOMPARE(text("[{'per': 'output_mp', 'amount_usd': 0.003, 'round': 'up'}]"), QStringLiteral("$0.003/MP"));
        QCOMPARE(text("[{'per': 'step_mp', 'amount_usd': 0.0016}]", "'approximate': true"), QStringLiteral("~$0.0016/MP/step"));
        QCOMPARE(text("[{'per': 'output_mp', 'amount_usd': 0.002, 'first': 0.015}, {'per': 'input_mp', 'amount_usd': 0.002}]"),
                 QStringLiteral("$0.015 first MP, $0.002/MP after, $0.002/input MP"));
        QCOMPARE(text("[{'per': 'image', 'tiers': [{'size': '1K', 'amount_usd': 0.034}]}]"), QStringLiteral("$0.034/1K image"));
        QCOMPARE(text("[{'per': 'image', 'tiers': [{'size': '1K', 'amount_usd': 0.134}, {'size': '2K', 'amount_usd': 0.134}, {'size': '4K', 'amount_usd': 0.24}]}]"),
                 QStringLiteral("$0.134/1K or 2K, $0.24/4K image"));
    }

    // The tier a picture is billed in is the nearest to its longer side, as Gemini picks its imageSize; one tier needs no size.
    void aTierIsPickedByTheLongerSide() {
        const PriceTerm term = parsePrice(priceOf("[{'per': 'image', 'tiers': [{'size': '512', 'amount_usd': 0.045}, {'size': '1K', 'amount_usd': 0.067},"
                                                  " {'size': '2K', 'amount_usd': 0.101}, {'size': '4K', 'amount_usd': 0.151}]}]"),
                                          "toy")
                                .value()
                                .terms.first();
        QCOMPARE(*imageAmount(term, QSize(2048, 1024)), NanoUsd(101000000));
        QCOMPARE(*imageAmount(term, QSize(1024, 1024)), NanoUsd(67000000));
        QCOMPARE(*imageAmount(term, QSize(3000, 2000)), NanoUsd(151000000)); // 3000 is nearer 4K than 2K on a log scale
        QCOMPARE(*imageAmount(term, QSize(512, 512)), NanoUsd(45000000));
        QVERIFY(!imageAmount(term, std::nullopt)); // several tiers and no size: not known
        const PriceTerm one = parsePrice(priceOf("[{'per': 'image', 'tiers': [{'size': '1K', 'amount_usd': 0.034}]}]"), "toy")->terms.first();
        QCOMPARE(*imageAmount(one, std::nullopt), NanoUsd(34000000));
    }

    // Every shipped table gives every model a price that parses, with the date it was read and where.
    void everyShippedModelHasAPriceThatParses() {
        int models = 0;
        const auto check = [&models](const PriceField &field, const QString &id) {
            ++models;
            QVERIFY2(field.refused.isEmpty(), qPrintable(id + ": " + field.refused));
            QVERIFY2(field.price, qPrintable(id + " has no price"));
            QVERIFY2(field.price->checked.isValid() && field.price->source.startsWith("https://"), qPrintable(id));
            QVERIFY2(!field.price->terms.isEmpty(), qPrintable(id));
        };
        for (const FalModel &model : falShippedModels())
            check(model.price, model.id);
        for (const ReplicateModel &model : replicateShippedModels())
            check(model.price, model.id);
        for (const CloudflareModel &model : cloudflareShippedModels())
            check(model.price, model.id);
        for (const GeminiModel &model : geminiShippedModels())
            check(model.price, model.id);
        QCOMPARE(models, 9 + 6 + 4 + 5);
    }

    // The shipped tables say what the providers really do: the side Cloudflare holds a width and a height to is the range its
    // provider clamps to, and every vendor default names the page it comes from.
    void theShippedSizeRulesAreTheProvidersOwn() {
        int named = 0;
        for (const CloudflareModel &model : cloudflareShippedModels()) {
            if (model.size) {
                QVERIFY2(model.price.price->outputSides, qPrintable(model.id));
                QCOMPARE(*model.price.price->outputSides, (std::pair<int, int>(model.sizeMin, model.sizeMax)));
            }
            if (model.images > 0)
                QCOMPARE(model.price.price->inputMaxSide, std::optional<int>(511));
            else
                QVERIFY(!model.price.price->inputMaxSide);
        }
        const auto sourced = [&named](const std::optional<Price> &price) {
            if (price && price->unsetSize) {
                ++named;
                QVERIFY(price->unsetSize->source.startsWith("https://"));
            }
        };
        for (const FalModel &model : falShippedModels())
            sourced(model.price.price);
        for (const GeminiModel &model : geminiShippedModels())
            sourced(model.price.price);
        QCOMPARE(named, 6 + 3); // the six fal.ai models that make a picture from words, the three Gemini 3 ones
    }

    // Replicate's output_megapixels is the model's own megapixel_values (the provider sends the nearest of them), so the megapixels billed are the ones sent;
    // every Gemini model says its prompt is billed beside the picture; a Cloudflare model whose steps are billed has them as a term.
    void theShippedPricesSayWhatTheProvidersSend() {
        int counted = 0;
        for (const ReplicateModel &model : replicateShippedModels()) {
            const QList<double> sent = model.price.price->outputMegapixels;
            if (sent.isEmpty())
                continue;
            ++counted;
            QList<double> own;
            for (const QString &value : model.megapixelValues)
                own << value.toDouble();
            QCOMPARE(sent, own);
            QCOMPARE(model.price.price->terms.first().per, PriceTerm::Per::OutputMp); // a per-image price needs none of it
        }
        QCOMPARE(counted, 1);
        for (const GeminiModel &model : geminiShippedModels())
            QVERIFY2(model.price.price->promptUnpriced, qPrintable(model.id));
    }

    // A Gemini price with tiers has the model's own imageSize values, so the tier the node's size picks is the one Gemini is asked for.
    void geminiTiersAreTheImageSizesTheModelTakes() {
        for (const GeminiModel &model : geminiShippedModels()) {
            QStringList tiers;
            for (const PriceTier &tier : model.price.price->terms.first().tiers)
                tiers << tier.size;
            if (model.sizes.isEmpty())
                QVERIFY(tiers.size() <= 1); // a model with no sizes makes one size (1K): one tier, or one flat price
            else
                QCOMPARE(tiers, model.sizes);
        }
    }

    // The titles the shipped prices make (the ones that changed from the old strings are named in the pull request).
    void theShippedTitlesAreMadeFromTheirPrices() {
        const auto fal = falShippedModels();
        QCOMPARE(textOf(fal, "fal-ai/flux/schnell"), QStringLiteral("~$0.003/MP")); // no fal.ai page says what a megapixel is
        QCOMPARE(textOf(fal, "fal-ai/flux-pro/kontext"), QStringLiteral("$0.04/image"));
        QCOMPARE(textOf(fal, "fal-ai/flux-pro/v1/fill"), QStringLiteral("~$0.05/MP"));
        QCOMPARE(textOf(fal, "fal-ai/flux-2/klein/4b"), QStringLiteral("~$0.005/MP")); // the vendor does not say how it rounds
        const auto replicate = replicateShippedModels();
        QCOMPARE(textOf(replicate, "black-forest-labs/flux-schnell"), QStringLiteral("$0.003/image"));
        QCOMPARE(textOf(replicate, "black-forest-labs/flux-fill-dev"), QStringLiteral("~$0.04/image")); // not read from a vendor page
        const auto cloudflare = cloudflareShippedModels();
        QCOMPARE(textOf(cloudflare, "@cf/black-forest-labs/flux-1-schnell"), QStringLiteral("~$0.0002112/image, $0.0001056/step"));
        QCOMPARE(textOf(cloudflare, "@cf/black-forest-labs/flux-2-klein-9b"), QStringLiteral("~$0.015 first MP, $0.002/MP after, $0.002/input MP"));
        const auto gemini = geminiShippedModels();
        QCOMPARE(textOf(gemini, "gemini-nano-banana-2.1"), QStringLiteral("$0.0336/1K, $0.0504/2K, $0.113/4K image"));
        QCOMPARE(textOf(gemini, "gemini-3-pro-image"), QStringLiteral("$0.134/1K or 2K, $0.24/4K image"));
        QCOMPARE(textOf(gemini, "gemini-3.1-flash-lite-image"), QStringLiteral("$0.034/1K image"));
        QCOMPARE(textOf(gemini, "gemini-2.5-flash-image"), QStringLiteral("$0.039/image"));
    }
};

QTEST_GUILESS_MAIN(TestPrice)
#include "test_price.moc"
