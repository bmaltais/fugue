// Lists and mapping (spec 2.7): which runs a node makes, and how their outputs join.

#include <QtTest>

#include "engine/list_map.h"

using namespace fugue;

namespace {

Value texts(const QStringList &names) {
    QList<Value> items;
    for (const QString &name : names)
        items.append(Value(name));
    return Value::list(items);
}

MapRequest sampler() {
    MapRequest request;
    request.title = QStringLiteral("Sampler");
    request.inputs = {{"latent", "Latent", "latents"}, {"conditioning", "Conditioning", "conditionings"}};
    return request;
}

} // namespace

class TestListMap : public QObject {
    Q_OBJECT

private slots:
    void nothingMapsGivesOneCall() {
        MapRequest request = sampler();
        request.values = {{"latent", Value("a")}, {"steps", Value(20)}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QCOMPARE(plan->calls.size(), 1);
        QVERIFY(!plan->mapped());
        QCOMPARE(plan->calls.first().values.value("latent").text(), QStringLiteral("a"));
        QVERIFY(!plan->calls.first().seed);
    }

    void equalListsZip() {
        MapRequest request = sampler();
        request.values = {{"latent", texts({"l0", "l1", "l2"})}, {"conditioning", texts({"c0", "c1", "c2"})}, {"steps", Value(20)}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QVERIFY(plan->mapped());
        QCOMPARE(plan->calls.size(), 3);
        QCOMPARE(plan->over, QStringList({"latent", "conditioning"}));
        QCOMPARE(plan->calls.at(1).values.value("latent").text(), QStringLiteral("l1"));
        QCOMPARE(plan->calls.at(1).values.value("conditioning").text(), QStringLiteral("c1"));
        QCOMPARE(plan->calls.at(1).values.value("steps").number(), 20.0);
        QCOMPARE(plan->calls.at(2).from.value("latent"), 2);
        QCOMPARE(plan->calls.at(2).index, 2);
    }

    void aSingleValueGoesToEveryRun() {
        MapRequest request = sampler();
        request.values = {{"latent", texts({"l0", "l1"})}, {"conditioning", Value("c")}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QCOMPARE(plan->calls.size(), 2);
        QCOMPARE(plan->calls.at(0).values.value("conditioning").text(), QStringLiteral("c"));
        QCOMPARE(plan->calls.at(1).values.value("conditioning").text(), QStringLiteral("c"));
        QVERIFY(!plan->calls.at(1).from.contains("conditioning"));
    }

    void aOneItemListIsAValue() {
        MapRequest request = sampler();
        request.values = {{"latent", texts({"l0", "l1"})}, {"conditioning", texts({"c"})}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QCOMPARE(plan->calls.size(), 2);
        QVERIFY(!plan->calls.at(0).values.value("conditioning").isList());
        QCOMPARE(plan->over, QStringList({"latent"}));

        request.values = {{"latent", texts({"l0"})}};
        const Result<MapPlan> single = planMapping(request);
        QVERIFY(single.ok());
        QVERIFY(!single->mapped());
        QCOMPARE(single->calls.first().values.value("latent").text(), QStringLiteral("l0"));
    }

    void otherLengthsMismatch() {
        MapRequest request = sampler();
        request.values = {{"latent", texts({"a", "b", "c", "d"})}, {"conditioning", texts({"x", "y", "z"})}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(!plan.ok());
        QCOMPARE(plan.error().code, QStringLiteral("list_length_mismatch"));
        QCOMPARE(plan.error().message,
                 QStringLiteral("Sampler gets 4 latents on Latent and 3 conditionings on Conditioning. "
                                "Lists linked into one node must have the same number of items, or one."));
        QCOMPARE(plan.error().input, QStringLiteral("conditioning"));
    }

    void anEmptyListSkips() {
        MapRequest request = sampler();
        request.values = {{"latent", Value::list({})}, {"conditioning", texts({"x", "y"})}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QVERIFY(plan->skipEmpty);
        QVERIFY(plan->calls.isEmpty());
    }

    void aLazyNodeIsNeverMapped() {
        MapRequest request = sampler();
        request.title = QStringLiteral("If/Else Switch");
        request.hasLazyInput = true;
        request.values = {{"latent", texts({"a", "b"})}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(!plan.ok());
        QCOMPARE(plan.error().code, QStringLiteral("list_not_mapped"));
        QVERIFY(plan.error().message.startsWith(QStringLiteral("If/Else Switch chooses one side for the whole run")));

        request.values = {{"latent", texts({"a"})}}; // one item is a value: fine
        QVERIFY(planMapping(request).ok());
    }

    void countMakesCallsAtSuccessiveSeeds() {
        MapRequest request = sampler();
        request.count = MapCount{"count", "seed", 0, 100};
        request.values = {{"latent", Value("l")}, {"seed", Value(41)}, {"count", Value(3)}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QVERIFY(plan->mapped());
        QCOMPARE(plan->calls.size(), 3);
        QCOMPARE(plan->count, 3);
        QCOMPARE(*plan->calls.at(0).seed, qint64(41));
        QCOMPARE(*plan->calls.at(2).seed, qint64(43));
        QCOMPARE(qint64(plan->calls.at(1).values.value("seed").number()), qint64(42));
        QVERIFY(!plan->calls.at(0).values.contains("count")); // Count reaches no call
    }

    void aListOfSeedsCountsUpFromEachItemsOwnSeed() {
        MapRequest request = sampler();
        request.count = MapCount{"count", "seed", 0, 100};
        request.inputs.append({"seed", "Seed", "seeds"});
        request.values = {{"seed", Value::list({Value(10), Value(20), Value(30)})}, {"count", Value(1)}};
        Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QCOMPARE(plan->calls.size(), 3);
        QCOMPARE(*plan->calls.at(1).seed, qint64(20));
        request.values.insert("count", Value(2));
        plan = planMapping(request);
        QVERIFY(plan.ok());
        QList<qint64> seeds;
        for (const MapCall &call : plan->calls)
            seeds << *call.seed;
        QCOMPARE(seeds, (QList<qint64>{10, 11, 20, 21, 30, 31}));
    }

    void countOneIsNotMapped() {
        MapRequest request = sampler();
        request.count = MapCount{"count", "seed", 0, 100};
        request.values = {{"seed", Value(7)}, {"count", Value(1)}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QVERIFY(!plan->mapped());
        QCOMPARE(*plan->calls.first().seed, qint64(7));
    }

    void countTimesListsIsPromptMajor() {
        MapRequest request = sampler();
        request.count = MapCount{"count", "seed", 0, 100};
        request.values = {{"conditioning", texts({"p", "q"})}, {"seed", Value(10)}, {"count", Value(4)}};
        const Result<MapPlan> plan = planMapping(request);
        QVERIFY(plan.ok());
        QCOMPARE(plan->calls.size(), 8);
        QCOMPARE(plan->runs, 2);
        for (int k = 0; k < 8; ++k) {
            const MapCall &call = plan->calls.at(k);
            QCOMPARE(call.index, k);
            QCOMPARE(call.values.value("conditioning").text(), QString(k < 4 ? "p" : "q"));
            QCOMPARE(*call.seed, qint64(10 + k % 4)); // both prompts start from the same seed
        }
    }

    void seedWrapsPastMax() {
        QCOMPARE(wrapSeed(98, 0, 0, 100), qint64(98));
        QCOMPARE(wrapSeed(98, 3, 0, 100), qint64(0));
        QCOMPARE(wrapSeed(100, 1, 0, 100), qint64(0));
        QCOMPARE(wrapSeed(5, 7, 1, 5), qint64(2));
        QCOMPARE(wrapSeed(INT64_MAX, 2, 0, INT64_MAX), qint64(1));
    }

    void theItemLimit() {
        MapRequest request = sampler();
        request.count = MapCount{"count", "seed", 0, 1000};
        QList<Value> many;
        for (int i = 0; i < 17; ++i)
            many.append(Value(i));
        request.values = {{"latent", Value::list(many)}, {"seed", Value(0)}, {"count", Value(16)}};
        const Result<MapPlan> over = planMapping(request); // 272
        QVERIFY(!over.ok());
        QCOMPARE(over.error().code, QStringLiteral("value_out_of_range"));
        QVERIFY(over.error().message.contains("272"));

        many.removeLast();
        request.values.insert("latent", Value::list(many)); // 256 exactly
        const Result<MapPlan> edge = planMapping(request);
        QVERIFY(edge.ok());
        QCOMPARE(edge->calls.size(), 256);
    }

    void outputsJoinInCallOrder() {
        const QList<Values> calls = {{{"image", Value("a")}}, {{"image", Value::list({Value("b"), Value("c")})}}, {{"image", Value("d")}}};
        const Result<Values> merged = mergeOutputs("Sampler", calls, {"image"});
        QVERIFY(merged.ok());
        QVERIFY(merged.warnings().isEmpty());
        QCOMPARE(merged->value("image").items().size(), 4); // lists stay flat
        QCOMPARE(merged->value("image").items().at(2).text(), QStringLiteral("c"));
    }

    void oneItemIsAValueAndNoneIsEmpty() {
        QCOMPARE(mergeOutputs("S", {{{"o", Value("a")}}}, {"o"})->value("o").text(), QStringLiteral("a"));
        QVERIFY(!mergeOutputs("S", {{{"o", Value::list({Value("a")})}}}, {"o"})->value("o").isList());
        const Result<Values> none = mergeOutputs("S", {Values(), Values()}, {"o"});
        QVERIFY(none.ok());
        QVERIFY(none->value("o").isEmpty());
        QVERIFY(none.warnings().isEmpty()); // empty in every run: no warning
    }

    void emptyItemsAreDroppedAndWarned() {
        const QList<Values> calls = {{{"o", Value("a")}}, Values(), {{"o", Value("c")}}, Values()};
        const Result<Values> merged = mergeOutputs("Mask", calls, {"o"});
        QVERIFY(merged.ok());
        QCOMPARE(merged->value("o").items().size(), 2);
        QCOMPARE(merged.warnings().size(), 1);
        QCOMPARE(merged.warnings().first().code, QStringLiteral("list_items_dropped"));
        QCOMPARE(merged.warnings().first().severity, Error::Severity::Warning);
        QVERIFY(merged.warnings().first().message.contains("item 2, 4 of 4"));
    }
};

QTEST_GUILESS_MAIN(TestListMap)
#include "test_list_map.moc"
