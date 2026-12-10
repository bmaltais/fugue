// How long a run takes, from the runs before it (#603, engine/run_times.h): the store of each node's times, the key the check
// and the run both make of a node, and the estimate of a check.
//
// Seam: runGraph() and checkGraph() through the scheduler's fake world (a fake clock that a kernel moves on, so a node's
// "time" is exact and nothing sleeps), and RunTimes in a temporary folder. No GPU, no helper.

#include <QJsonArray>
#include <QtTest>

#include "engine/run_times.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

// a -> b -> s: `b` is the slow one, `extra` seconds on top of the fake clock's one.
const char *chain = "{'a': {'type': 'fugue/text', 'inputs': {'text': '%1'}},"
                    " 'b': {'type': 'fugue/slow', 'inputs': {'text': {'from': 'a.text'}}},"
                    " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'b.text'}}}}";

double secondsOf(const Ran &ran) {
    double total = 0;
    for (const QJsonObject &event : ran.events)
        if (event.value("event").toString() == QLatin1String("node.done"))
            total += event.value("seconds").toDouble();
    return total;
}

class Times {
public:
    Times() {
        world.type("fugue/slow", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [this](const NodeContext &context) -> Result<Values> {
                       world.clock.advance(extra);
                       return Values{{"text", context.input("text")}};
                   });
        store = std::make_unique<RunTimes>(world.dir.filePath("run_times.json"));
    }
    CompiledGraph graph(const QString &text) { return world.graph(QString::fromLatin1(chain).arg(text).toUtf8()); }
    RunEnvironment environment() {
        RunEnvironment env = world.environment();
        env.times = store.get();
        return env;
    }
    Ran run(const CompiledGraph &graph) {
        const RunFolder folder = world.folder();
        Ran ran;
        ran.outcome = runGraph(graph, folder, environment(), {});
        ran.events = folder.events();
        ran.state = folder.state();
        return ran;
    }
    RunTimeEstimate estimate(const CompiledGraph &graph) {
        const GraphCheck check = checkGraph(graph, environment(), {});
        return estimateRunTime(graph, check, world.registry, *store);
    }
    World world;
    std::unique_ptr<RunTimes> store;
    int extra = 39;
};

} // namespace

class TestRunTimes : public QObject {
    Q_OBJECT

private slots:
    void nothingIsKnownBeforeTheFirstRun() {
        Times times;
        const RunTimeEstimate estimate = times.estimate(times.graph("one"));
        QCOMPARE(estimate.nodes, 3);
        QCOMPARE(estimate.known, 0);
        QVERIFY(!estimate.hasEstimate()); // nothing to say, rather than a guess
    }

    // The done-when: a second run of the same graph is estimated within 20% of the first run's time.
    void aSecondRunIsEstimatedFromTheFirst() {
        Times times;
        const Ran first = times.run(times.graph("one"));
        QCOMPARE(first.outcome.status, RunStatus::Ok);
        const double took = secondsOf(first);
        QVERIFY2(took >= 40, qPrintable(QString::number(took)));
        // Another text: the same nodes would run again.
        const RunTimeEstimate estimate = times.estimate(times.graph("two"));
        QCOMPARE(estimate.nodes, 3);
        QCOMPARE(estimate.known, 3);
        QVERIFY(!estimate.atLeast());
        QVERIFY2(std::abs(estimate.seconds - took) <= 0.2 * took, qPrintable(QString("%1 vs %2").arg(estimate.seconds).arg(took)));
        QCOMPARE(estimate.line(), QString("about 40 s"));
        // Each node's own share, for its card's footer (#758): the slow one takes nearly all of it.
        QCOMPARE(estimate.perNode.size(), 3);
        QVERIFY(estimate.perNode.value("b") >= 39);
        QCOMPARE(estimate.toJson().value("node_seconds").toObject().value("b").toDouble(), estimate.perNode.value("b"));
        // And it holds: the second run really takes that long.
        const Ran second = times.run(times.graph("two"));
        QVERIFY(std::abs(estimate.seconds - secondsOf(second)) <= 0.2 * secondsOf(second));
    }

    // The same run again is served from the cache: nothing would run, which takes no time.
    void aCachedRerunIsAboutZero() {
        Times times;
        times.run(times.graph("one"));
        const RunTimeEstimate estimate = times.estimate(times.graph("one"));
        QCOMPARE(estimate.nodes, 0);
        QVERIFY(estimate.hasEstimate());
        QCOMPARE(estimate.seconds, 0.0);
        QVERIFY(estimate.line().startsWith("nothing to run"));
        QVERIFY(estimate.perNode.value("b") >= 39); // what the cached slow node took, for its footer (#758)
    }

    // Only the nodes that would run count: the first node changes none of what the slow node reads, so a cached `a` adds nothing.
    void onlyTheNodesThatWouldRunAreCounted() {
        Times times;
        const CompiledGraph graph = times.graph("one");
        times.run(graph);
        // The slow node's own cached result is dropped by a changed input, so b and s run; a is cached.
        const RunTimeEstimate estimate = times.estimate(times.world.graph(QByteArray("{'a': {'type': 'fugue/text', 'inputs': {'text': 'one'}},"
                                                                                  " 'b': {'type': 'fugue/slow', 'inputs': {'text': {'from': 'a.text'}}},"
                                                                                  " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'b.text'}}},"
                                                                                  " 'x': {'type': 'fugue/text', 'inputs': {'text': 'new'}},"
                                                                                  " 't': {'type': 'fugue/save', 'inputs': {'value': {'from': 'x.text'}}}}")));
        QCOMPARE(estimate.nodes, 2); // x and its save would run; a, b and s are cached
        QCOMPARE(estimate.known, 2); // each has the history of its type
        QVERIFY(estimate.seconds < 5);
    }

    // A node that would run and has never run leaves the estimate "at least" the others.
    void aNodeWithoutHistoryMakesItAtLeast() {
        Times times;
        times.run(times.graph("one"));
        const CompiledGraph graph = times.world.graph(QByteArray("{'a': {'type': 'fugue/text', 'inputs': {'text': 'two'}},"
                                                                " 'b': {'type': 'fugue/join', 'inputs': {'a': {'from': 'a.text'}, 'b': 'x'}},"
                                                                " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'b.text'}}}}"));
        const RunTimeEstimate estimate = times.estimate(graph);
        QCOMPARE(estimate.nodes, 3);
        QCOMPARE(estimate.known, 2); // fugue/text and fugue/save ran; fugue/join never
        QVERIFY(estimate.atLeast());
        QCOMPARE(estimate.unknown, QStringList{"b"});
        QVERIFY(!estimate.perNode.contains("b")); // its footer says no time rather than a guess
        QCOMPARE(estimate.line().left(8), QString("at least"));
        QVERIFY(!estimate.line().contains("about"));
    }

    // A node on a place has its own history: the same node routed elsewhere is not the one that was timed.
    void theKeyNamesTheTypeThePlaceTheModelsTheSizeAndTheSteps() {
        World world;
        world.type("fugue/sampler",
                   "'inputs': [{'name': 'latent', 'type': 'fugue/latent', 'optional': true}, {'name': 'model', 'type': 'fugue/lora', 'optional': true},"
                   " {'name': 'steps', 'type': 'number'}, {'name': 'width', 'type': 'number', 'optional': true}, {'name': 'height', 'type': 'number', 'optional': true}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"text", "x"}}; });
        const auto key = [&](int steps, int width, const QString &model, const QString &place) {
            const QByteArray nodes = QString("{'n': {'type': 'fugue/sampler', 'inputs': {'steps': %1, 'width': %2, 'height': 512,"
                                             " 'model': {'resource': 'fugue/lora', 'name': '%3'}}},"
                                             " 'k': {'type': 'fugue/save', 'inputs': {'value': {'from': 'n.text'}}}}")
                                         .arg(steps).arg(width).arg(model).toUtf8();
            const CompiledGraph graph = world.graph(nodes);
            return runTimeKey(graph, "n", world.registry, place);
        };
        const QString base = key(20, 512, "a.safetensors", "");
        QVERIFY(base.startsWith("fugue/sampler|"));
        QCOMPARE(key(20, 512, "a.safetensors", ""), base);
        QVERIFY(key(30, 512, "a.safetensors", "") != base);
        QVERIFY(key(20, 768, "a.safetensors", "") != base);
        QVERIFY(key(20, 512, "b.safetensors", "") != base);
        QVERIFY(key(20, 512, "a.safetensors", "gx10") != base);
        QVERIFY2(base.contains("512x512") && base.contains("a.safetensors") && base.contains("|20|"), qPrintable(base));
    }

    void theStoreKeepsTheMedianOfTheLastFewAndIsSharedByFile() {
        QTemporaryDir dir;
        const QString path = dir.filePath("run_times.json");
        RunTimes times(path);
        QVERIFY(!times.expected("k"));
        for (double seconds : {10.0, 12.0, 100.0}) // a cold start does not set it
            times.record("k", seconds);
        QCOMPARE(*times.expected("k"), 12.0);
        // Another process's store reads the same file, and its record does not drop ours.
        RunTimes other(path);
        QCOMPARE(*other.expected("k"), 12.0);
        other.record("j", 3);
        QVERIFY(times.expected("j"));
        QCOMPARE(*times.expected("k"), 12.0);
        for (int i = 0; i < 10; ++i)
            times.record("k", 20); // only the last kKept count
        QCOMPARE(*times.expected("k"), 20.0);
        times.record("k", -1); // nonsense is not kept
        times.record("", 5);
        QCOMPARE(*times.expected("k"), 20.0);
    }

    void theStoreKeepsAtMostKKeys() {
        QTemporaryDir dir;
        RunTimes times(dir.filePath("run_times.json"), 3);
        for (int i = 0; i < 5; ++i)
            times.record(QString("k%1").arg(i), 1);
        QVERIFY(!times.expected("k0")); // the oldest went
        QVERIFY(!times.expected("k1"));
        QVERIFY(times.expected("k2") && times.expected("k4"));
        QCOMPARE(RunTimes(dir.filePath("none.json")).expected("k"), std::nullopt);
    }

    // The times of a run are written once at its end, with other writers' merged in.
    void aRunWritesOnceAndKeepsWhatAnotherWriterAdded() {
        QTemporaryDir dir;
        const QString path = dir.filePath("run_times.json");
        RunTimes mine(path), theirs(path);
        mine.recordAll({{"a", 1.0}, {"b", 2.0}});
        theirs.recordAll({{"c", 3.0}});
        mine.recordAll({{"a", 5.0}}); // mine had not read "c": the merge keeps it
        QVERIFY(RunTimes(path).expected("c"));
        QCOMPARE(*RunTimes(path).expected("a"), 3.0);
        QVERIFY(!QFileInfo::exists(path + ".lock")); // the lock is let go
    }

    // A node that runs once for each item gives one item's time; the estimate multiplies by the items the check says would run.
    void aMappedNodeIsTimedPerItemAndOnlyTheItemsThatRanCount() {
        Times times;
        times.extra = 9; // an item takes 10 s
        times.world.type("fugue/up", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                         [&times](const NodeContext &context) -> Result<Values> {
                             times.world.clock.advance(times.extra);
                             return Values{{"text", context.input("text")}};
                         });
        times.world.type("fugue/other", "'inputs': [{'name': 'n', 'type': 'text', 'default': 'x'}], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                         [](const NodeContext &) -> Result<Values> {
                             QList<Value> items;
                             for (const char *name : {"a", "b", "c", "d", "e", "f", "g", "h"})
                                 items.append(Value(QString(name)));
                             return Values{{"items", Value::list(items)}};
                         });
        const CompiledGraph graph = times.world.graph(QByteArray("{'m': {'type': 'fugue/other'},"
                                                                " 'u': {'type': 'fugue/up', 'inputs': {'text': {'from': 'm.items'}}},"
                                                                " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'u.text'}}}}"));
        const Ran first = times.run(graph); // 8 items
        const QString key = runTimeKey(graph, "u", times.world.registry, "");
        QCOMPARE(*times.store->expected(key), 10.0); // one item's time, not 80
        // One item's record is gone: 7 are cached, 1 runs, and the estimate is that one's time (plus the save's), not eight times it.
        const QString item = first.state.value("nodes").toObject().value("u").toObject().value("items").toArray().at(3).toObject().value("key").toString();
        QVERIFY(QFile::remove(QDir(times.world.cache->root()).filePath("keys/" + item.mid(7) + ".json")));
        const GraphCheck check = checkGraph(graph, times.environment(), {});
        QCOMPARE(check.states.value("u"), NodeState::Stale);
        QCOMPARE(check.items.value("u"), 1);
        const RunTimeEstimate estimate = estimateRunTime(graph, check, times.world.registry, *times.store);
        const double save = *times.store->expected(runTimeKey(graph, "s", times.world.registry, ""));
        QCOMPARE(estimate.seconds, 10.0 + save); // the save maps over u's items, of which 1 would run: the check cannot plan it, the limit holds
        QVERIFY(!estimate.atLeast());
        // And the run that does it records one item's time again (it divides by the 1 that ran, not the 8).
        times.run(graph);
        QCOMPARE(*times.store->expected(key), 10.0);
        // Cached, its footer's time is its items' (#758): one item's time times the eight, as a node that would run is counted.
        const GraphCheck cached = checkGraph(graph, times.environment(), {});
        QCOMPARE(cached.states.value("u"), NodeState::Cached);
        QCOMPARE(estimateRunTime(graph, cached, times.world.registry, *times.store).perNode.value("u"), 80.0);
    }

    // A list from a node that has not run has a length only a run knows: the estimate is at least one item's.
    void aListOfUnknownLengthMakesItAtLeast() {
        Times times;
        times.world.type("fugue/many", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                         [](const NodeContext &) -> Result<Values> { return Values{{"items", Value::list({Value("a"), Value("b")})}}; });
        times.world.type("fugue/up", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                         [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("text")}}; });
        const CompiledGraph graph = times.world.graph(QByteArray("{'m': {'type': 'fugue/many'},"
                                                                " 'u': {'type': 'fugue/up', 'inputs': {'text': {'from': 'm.items'}}},"
                                                                " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'u.text'}}}}"));
        times.run(graph);
        const RunTimeEstimate estimate = times.estimate(graph);
        QCOMPARE(estimate.known, estimate.nodes);
        QCOMPARE(estimate.uncounted, (QStringList{"u", "s"})); // and what is fed by it is not counted either
        QVERIFY(estimate.atLeast());
    }

    // Each item runs the node linked to it once per item of what it was given: when that is known before the run (a Count, a single value),
    // so is the estimate; a list whose length only a run knows stays "at least".
    void eachItemCountsTheItemsItIsGiven() {
        Times times;
        times.world.type("fugue/samp",
                         "'inputs': [{'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999},"
                         " {'name': 'count', 'type': 'number', 'integer': true, 'default': 1, 'min': 1, 'max': 16, 'count_of': 'seed'}],"
                         "'outputs': [{'name': 'text', 'type': 'text'}]",
                         [&times](const NodeContext &) -> Result<Values> {
                             times.world.clock.advance(9);
                             return Values{{"text", "x"}};
                         });
        times.world.type("fugue/each", "'inputs': [{'name': 'list', 'type': 'any', 'takes_list': true}],"
                                       " 'outputs': [{'name': 'items', 'type': 'any', 'follows': ['list'], 'each_item': true}]",
                         [](const NodeContext &context) -> Result<Values> { return Values{{"items", context.input("list")}}; });
        times.world.type("fugue/gatherer", "'inputs': [{'name': 'texts', 'type': 'text', 'list': true}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                         [&times](const NodeContext &context) -> Result<Values> {
                             times.world.clock.advance(4);
                             return Values{{"text", context.input("texts").items().first()}};
                         });
        times.world.type("fugue/many", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                         [](const NodeContext &) -> Result<Values> { return Values{{"items", Value::list({Value("a"), Value("b")})}}; });
        const CompiledGraph four = times.world.graph(QByteArray("{'k': {'type': 'fugue/samp', 'inputs': {'seed': {'auto': 'random'}, 'count': 4}},"
                                                                " 'e': {'type': 'fugue/each', 'inputs': {'list': {'from': 'k.text'}}},"
                                                                " 'g': {'type': 'fugue/gatherer', 'inputs': {'texts': {'from': 'e.items'}}},"
                                                                " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}"));
        times.run(four);
        const RunTimes &store = *times.store;
        const GraphCheck check = checkGraph(four, times.environment(), {});
        const RunTimeEstimate estimate = estimateRunTime(four, check, times.world.registry, store);
        const double gather = *store.expected(runTimeKey(four, "g", times.world.registry, ""));
        QVERIFY(!estimate.atLeast());
        QCOMPARE(gather, 5.0);
        QVERIFY(!estimate.uncounted.contains("g"));
        QCOMPARE(estimate.perNode.value("g"), 4 * gather);

        const CompiledGraph unknown = times.world.graph(QByteArray("{'m': {'type': 'fugue/many'},"
                                                                  " 'e': {'type': 'fugue/each', 'inputs': {'list': {'from': 'm.items'}}},"
                                                                  " 'g': {'type': 'fugue/gatherer', 'inputs': {'texts': {'from': 'e.items'}}},"
                                                                  " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}"));
        times.run(unknown);
        QVERIFY(times.estimate(unknown).atLeast());
    }

    // A written Count is counted though the check cannot plan (a randomized seed is the default), and the nodes after a mapped node take its items.
    void aCountAndTheNodesAfterItAreMultiplied() {
        Times times;
        times.world.type("fugue/samp",
                         "'inputs': [{'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999},"
                         " {'name': 'count', 'type': 'number', 'integer': true, 'default': 1, 'min': 1, 'max': 16, 'count_of': 'seed'}],"
                         "'outputs': [{'name': 'text', 'type': 'text'}]",
                         [&times](const NodeContext &) -> Result<Values> {
                             times.world.clock.advance(9);
                             return Values{{"text", "x"}};
                         });
        times.world.type("fugue/dec", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                         [&times](const NodeContext &context) -> Result<Values> {
                             times.world.clock.advance(4);
                             return Values{{"text", context.input("text")}};
                         });
        const CompiledGraph graph = times.world.graph(QByteArray("{'k': {'type': 'fugue/samp', 'inputs': {'seed': {'auto': 'random'}, 'count': 4}},"
                                                                " 'd': {'type': 'fugue/dec', 'inputs': {'text': {'from': 'k.text'}}},"
                                                                " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'd.text'}}}}"));
        times.run(graph);
        const RunTimes &store = *times.store;
        QCOMPARE(*store.expected(runTimeKey(graph, "k", times.world.registry, "")), 10.0); // per item
        QCOMPARE(*store.expected(runTimeKey(graph, "d", times.world.registry, "")), 5.0);
        const GraphCheck check = checkGraph(graph, times.environment(), {});
        QVERIFY(!check.items.contains("k")); // the check could not plan it
        const RunTimeEstimate estimate = estimateRunTime(graph, check, times.world.registry, store);
        const double save = *store.expected(runTimeKey(graph, "s", times.world.registry, ""));
        QCOMPARE(estimate.seconds, 4 * 10.0 + 4 * 5.0 + 4 * save); // the sampler x4, the decode x4, the save x4
        QVERIFY(!estimate.atLeast());
    }

    // Nothing to run is "cached" only when the cache has nodes: an empty graph, or one with every node bypassed, says nothing.
    void anEmptyOrBypassedGraphHasNoEstimate() {
        Times times;
        QVERIFY(!times.estimate(times.world.graph(QByteArray("{}"))).hasEstimate());
        const CompiledGraph bypassed = times.world.graph(QByteArray("{'a': {'type': 'fugue/text', 'mode': 'bypass', 'inputs': {'text': 'x'}},"
                                                                  " 's': {'type': 'fugue/save', 'mode': 'bypass', 'inputs': {'value': {'from': 'a.text'}}}}"));
        QVERIFY(!times.estimate(bypassed).hasEstimate());
    }

    void aTimeIsRoundedAsFarAsTheEstimateIsGood() {
        QCOMPARE(roughDuration(0.4), QString("under 1 s"));
        QCOMPARE(roughDuration(4.2), QString("4 s"));
        QCOMPARE(roughDuration(41), QString("40 s"));
        QCOMPARE(roughDuration(61), QString("1 min"));
        QCOMPARE(roughDuration(125), QString("2 min"));
        QCOMPARE(roughDuration(1000), QString("15 min"));
        QCOMPARE(roughDuration(4800), QString("1 h 20 min"));
    }
};

QTEST_GUILESS_MAIN(TestRunTimes)
#include "test_run_times.moc"
