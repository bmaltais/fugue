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
        QVERIFY(estimate.line().startsWith("at least"));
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
        QVERIFY2(base.contains("512x512") && base.contains("a.safetensors") && base.endsWith("|20"), qPrintable(base));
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
        RunTimes times(dir.filePath("run_times.json"));
        for (int i = 0; i < RunTimes::kKeys + 5; ++i)
            times.record(QString("k%1").arg(i), 1);
        QVERIFY(!times.expected("k0")); // the oldest went
        QVERIFY(times.expected(QString("k%1").arg(RunTimes::kKeys + 4)));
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
