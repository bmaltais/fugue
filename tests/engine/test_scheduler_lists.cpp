// Lists and mapping in the scheduler (spec 2.7, 9.2, 9.4, 10.1, #785): a node whose input takes one value and gets a
// list runs once per item, each item with its own cache record.
//
// Seams: runGraph() and Run on fake kernels (scheduler_support.h), observed through the events, run.json, the outcome
// and which kernels were called; checkGraph() for what validate reports.

#include <QtTest>

#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

QJsonObject node(const Ran &ran, const QString &id) { return ran.state.value("nodes").toObject().value(id).toObject(); }

QStringList itemStates(const QJsonObject &record) {
    QStringList states;
    for (const QJsonValue &item : record.value("items").toArray())
        states << item.toObject().value("state").toString();
    return states;
}

QList<QJsonObject> eventsOf(const QList<QJsonObject> &events, const QString &name, const QString &id) {
    QList<QJsonObject> found;
    for (const QJsonObject &event : events)
        if (event.value("event").toString() == name && event.value("node").toString() == id)
            found.append(event);
    return found;
}

QStringList texts(const Value &list) {
    QStringList out;
    for (const Value &item : list.items())
        out << item.text();
    return out;
}

Value list(const QStringList &names) {
    QList<Value> items;
    for (const QString &name : names)
        items.append(Value(name));
    return Value::list(items);
}

// What the fake `fugue/many` hands out, changed between runs by a test.
struct Source {
    QStringList items{"a", "b", "c"};
};

// Registers fugue/many (a list of texts), fugue/up (one text in, one out), fugue/pair and a sink that records.
std::shared_ptr<Source> setUp(World &world) {
    auto source = std::make_shared<Source>();
    world.type("fugue/many", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [source](const NodeContext &) -> Result<Values> { return Values{{"items", list(source->items)}}; });
    world.type("fugue/up",
               "'inputs': [{'name': 'text', 'type': 'text', 'label': 'Text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
               [](const NodeContext &context) -> Result<Values> {
                   context.progress(0.5, "half", "");
                   return Values{{"text", "UP:" + context.input("text").text()}};
               });
    world.type("fugue/pair",
               "'inputs': [{'name': 'a', 'type': 'text', 'label': 'A'}, {'name': 'b', 'type': 'text', 'label': 'B'}],"
               " 'outputs': [{'name': 'text', 'type': 'text'}]",
               [](const NodeContext &context) -> Result<Values> {
                   return Values{{"text", context.input("a").text() + "+" + context.input("b").text()}};
               });
    return source;
}

const char *manyUpSave = "{'m': {'type': 'fugue/many'},"
                         " 'u': {'type': 'fugue/up', 'inputs': {'text': {'from': 'm.items'}}},"
                         " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'u.text'}}}}";

} // namespace

class TestSchedulerLists : public QObject {
    Q_OBJECT

private slots:
    void aListIntoASingleInputRunsTheNodePerItem() {
        World world;
        setUp(world);
        const Ran ran = world.run(world.graph(manyUpSave));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("u"), 3);
        QCOMPARE(texts(ran.outcome.outputs.value("u").value("text")), QStringList({"UP:a", "UP:b", "UP:c"}));

        // One node.item per item, in order, before the node's own end; the node's bar covers every item (j + p) / M.
        const QList<QJsonObject> items = eventsOf(ran.events, "node.item", "u");
        QCOMPARE(items.size(), 3);
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(items.at(i).value("item").toInt(), i);
            QCOMPARE(items.at(i).value("items").toInt(), 3);
            QVERIFY(!items.at(i).value("cached").toBool());
            QVERIFY(items.at(i).contains("seconds"));
        }
        QCOMPARE(items.at(1).value("outputs").toObject().value("text").toString(), QStringLiteral("UP:b"));
        const QStringList trace = ::fugue::test::trace(ran.events);
        QVERIFY(trace.indexOf("node.item u") > trace.indexOf("node.running u"));
        QVERIFY(trace.lastIndexOf("node.item u") < trace.indexOf("node.done u"));
        QVERIFY(trace.indexOf("node.done u") < trace.indexOf("node.running s")); // what reads it waits for every item
        const QList<QJsonObject> bars = eventsOf(ran.events, "node.progress", "u");
        QCOMPARE(bars.size(), 3);
        QCOMPARE(bars.at(1).value("item").toInt(), 1);
        QCOMPARE(bars.at(1).value("items").toInt(), 3);
        QCOMPARE(bars.at(1).value("value").toDouble(), 0.5); // (1 + 0.5) / 3

        // run.json: the mapped node's items, each with its key; the node key is the hash of those.
        const QJsonObject record = node(ran, "u");
        QCOMPARE(record.value("items").toArray().size(), 3);
        QCOMPARE(itemStates(record), QStringList({"done", "done", "done"}));
        QCOMPARE(record.value("mapped").toObject().value("over").toArray().at(0).toString(), QStringLiteral("text"));
        QVERIFY(!record.value("mapped").toObject().contains("count"));
        QCOMPARE(record.value("items").toArray().at(2).toObject().value("from").toObject().value("text").toInt(), 2);
        QCOMPARE(record.value("key").toString(), ran.outcome.keys.value("u"));
        QVERIFY(!node(ran, "m").contains("items"));

        // The sink mapped over the list shows lists.
        QCOMPARE(eventsOf(ran.events, "node.done", "s").first().value("shown").toObject().value("value").toArray().size(), 3);
    }

    void aSecondRunServesEveryItemFromTheCache() {
        World world;
        setUp(world);
        const CompiledGraph graph = world.graph(manyUpSave);
        const Ran first = world.run(graph);
        const Ran second = world.run(graph);
        QCOMPARE(world.calls.count("u"), 3);
        QCOMPARE(eventsOf(second.events, "node.cached", "u").size(), 1);
        QVERIFY(eventsOf(second.events, "node.done", "u").isEmpty());
        const QList<QJsonObject> items = eventsOf(second.events, "node.item", "u");
        QCOMPARE(items.size(), 3);
        QVERIFY(items.first().value("cached").toBool());
        QCOMPARE(itemStates(node(second, "u")), QStringList({"cached", "cached", "cached"}));
        QCOMPARE(second.outcome.keys.value("u"), first.outcome.keys.value("u"));
        QCOMPARE(texts(second.outcome.outputs.value("u").value("text")), QStringList({"UP:a", "UP:b", "UP:c"}));
    }

    void oneChangedItemRunsOnlyThatItem() {
        World world;
        const auto source = setUp(world);
        const CompiledGraph graph = world.graph(manyUpSave);
        world.run(graph);
        source->items = {"a", "X", "c"};
        const Ran second = world.run(graph);
        QCOMPARE(world.calls.count("u"), 4);
        QCOMPARE(itemStates(node(second, "u")), QStringList({"cached", "done", "cached"}));
        QCOMPARE(eventsOf(second.events, "node.done", "u").size(), 1);
        // Cached items are told first (9.4), then the one that ran.
        const QList<QJsonObject> items = eventsOf(second.events, "node.item", "u");
        QCOMPARE(items.at(0).value("item").toInt(), 0);
        QCOMPARE(items.at(1).value("item").toInt(), 2);
        QCOMPARE(items.at(2).value("item").toInt(), 1);
        QCOMPARE(texts(second.outcome.outputs.value("u").value("text")), QStringList({"UP:a", "UP:X", "UP:c"}));
    }

    void anItemIsTheKeyOfTheSingleNode() {
        World world;
        const auto source = setUp(world);
        const Ran many = world.run(world.graph(manyUpSave));
        source->items = {"b"}; // a list of one is a single value: the node is not mapped
        const Ran single = world.run(world.graph(manyUpSave));
        QCOMPARE(world.calls.count("u"), 3); // item b was a hit
        QVERIFY(!node(single, "u").contains("items"));
        QCOMPARE(single.outcome.outputs.value("u").value("text").text(), QStringLiteral("UP:b"));
        QCOMPARE(node(many, "u").value("items").toArray().at(1).toObject().value("key").toString(), single.outcome.keys.value("u"));
    }

    void equalListsZipAndASingleValueGoesToEveryRun() {
        World world;
        setUp(world);
        world.type("fugue/many2", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"items", list({"x", "y", "z"})}}; });
        const Ran zipped = world.run(world.graph("{'m': {'type': 'fugue/many'}, 'n': {'type': 'fugue/many2'},"
                                                 " 'p': {'type': 'fugue/pair', 'inputs': {'a': {'from': 'm.items'}, 'b': {'from': 'n.items'}}},"
                                                 " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'p.text'}}}}"));
        QCOMPARE(texts(zipped.outcome.outputs.value("p").value("text")), QStringList({"a+x", "b+y", "c+z"}));
        QCOMPARE(zipped.state.value("nodes").toObject().value("p").toObject().value("mapped").toObject().value("over").toArray().size(), 2);

        const Ran broadcast = world.run(world.graph("{'m': {'type': 'fugue/many'},"
                                                    " 'p': {'type': 'fugue/pair', 'inputs': {'a': {'from': 'm.items'}, 'b': '!'}},"
                                                    " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'p.text'}}}}"));
        QCOMPARE(texts(broadcast.outcome.outputs.value("p").value("text")), QStringList({"a+!", "b+!", "c+!"}));
    }

    void listsOfOtherLengthsFailTheNode() {
        World world;
        const auto source = setUp(world);
        world.type("fugue/two", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"items", list({"x", "y"})}}; });
        const Ran ran = world.run(world.graph("{'m': {'type': 'fugue/many'}, 'n': {'type': 'fugue/two'},"
                                              " 'p': {'type': 'fugue/pair', 'inputs': {'a': {'from': 'm.items'}, 'b': {'from': 'n.items'}}},"
                                              " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'p.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("list_length_mismatch"));
        QCOMPARE(ran.outcome.errors.first().node, QStringLiteral("p"));
        QCOMPARE(ran.outcome.errors.first().message,
                 QStringLiteral("Fake gets 3 texts on A and 2 texts on B. Lists linked into one node must have the same number of items, or one."));
        QCOMPARE(ran.outcome.states.value("s"), NodeState::Skipped);
        QCOMPARE(world.calls.count("p"), 0);
    }

    void anEmptyListSkipsTheNode() {
        World world;
        const auto source = setUp(world);
        source->items = {};
        const Ran ran = world.run(world.graph(manyUpSave));
        QCOMPARE(ran.outcome.states.value("u"), NodeState::Skipped);
        QCOMPARE(node(ran, "u").value("reason").toString(), QStringLiteral("upstream_empty"));
        QCOMPARE(world.calls.count("u"), 0);
    }

    void aFailedItemStopsTheNodeAndTheFinishedItemsStayCached() {
        World world;
        setUp(world);
        auto broken = std::make_shared<bool>(true);
        world.kernel("fugue/up", [broken](const NodeContext &context) -> Result<Values> {
            if (*broken && context.input("text").text() == QLatin1String("b"))
                return makeError("node_failed", "No b today.");
            return Values{{"text", "UP:" + context.input("text").text()}};
        });
        const CompiledGraph graph = world.graph(manyUpSave);
        const Ran failed = world.run(graph);
        QCOMPARE(failed.outcome.status, RunStatus::Failed);
        const Error error = failed.outcome.errors.first();
        QCOMPARE(error.code, QStringLiteral("node_failed"));
        QCOMPARE(error.item, 1);
        QVERIFY(error.message.startsWith("Item 2 of 3: "));
        QCOMPARE(failed.state.value("nodes").toObject().value("u").toObject().value("error").toObject().value("item").toInt(), 1);
        QCOMPARE(itemStates(node(failed, "u")), QStringList({"done", "error", "not_run"}));
        QCOMPARE(world.calls.count("u"), 2); // the third never ran
        QCOMPARE(failed.outcome.states.value("s"), NodeState::Skipped);

        *broken = false;
        const Ran again = world.run(graph);
        QCOMPARE(again.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("u"), 4); // b (again) and c; a was kept
        QCOMPARE(itemStates(node(again, "u")), QStringList({"cached", "done", "done"}));
    }

    void aCancelBetweenItemsKeepsWhatEnded() {
        World world;
        setUp(world);
        const CompiledGraph graph = world.graph(manyUpSave);
        const RunFolder folder = world.folder();
        Run run(graph, folder, world.environment());
        connect(&run, &Run::emitted, this, [&](const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("node.item") && event.value("item").toInt() == 1)
                run.cancel();
        });
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Cancelled);
        QCOMPARE(world.calls.count("u"), 2);
        QCOMPARE(run.outcome().states.value("u"), NodeState::Skipped);
        QCOMPARE(itemStates(folder.state().value("nodes").toObject().value("u").toObject()), QStringList({"done", "done", "not_run"}));

        const Ran again = world.run(graph);
        QCOMPARE(again.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("u"), 3);
        QCOMPARE(itemStates(node(again, "u")), QStringList({"cached", "cached", "done"}));
    }

    void aMappedGpuNodeHoldsTheLaneForAllItems() {
        World world;
        setUp(world);
        world.type("fugue/gpu-up",
                   "'needs': {'gpu': {'api': 'any'}}, 'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("text")}}; });
        const Ran ran = world.run(world.graph("{'m': {'type': 'fugue/many'},"
                                              " 'g': {'type': 'fugue/gpu-up', 'inputs': {'text': {'from': 'm.items'}}},"
                                              " 'h': {'type': 'fugue/gpu', 'inputs': {'text': 'solo'}},"
                                              " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}},"
                                              " 't': {'type': 'fugue/save', 'inputs': {'value': {'from': 'h.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        const QStringList order = world.calls.all();
        const int g = order.indexOf("g");
        const int h = order.indexOf("h");
        QVERIFY(g >= 0 && h >= 0);
        // h never runs between two items of g.
        QVERIFY(h < g || h > order.lastIndexOf("g"));
        QCOMPARE(order.count("g"), 3);
    }

    void eachItemHasAFolderOfItsOwn() {
        World world;
        setUp(world);
        world.type("fugue/stamp", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]",
                   [](const NodeContext &context) -> Result<Values> {
                       const QString path = context.workDir + "/latent.bin";
                       QFile file(path);
                       if (!file.open(QIODevice::WriteOnly))
                           return makeError("node_failed", "Cannot write " + path);
                       file.write(context.input("text").text().toUtf8());
                       file.close();
                       return Values{{"latent", QJsonObject{{"data", "fugue/latent"}, {"path", path}}}};
                   });
        const Ran ran = world.run(world.graph("{'m': {'type': 'fugue/many'}, 'k': {'type': 'fugue/stamp', 'inputs': {'text': {'from': 'm.items'}}},"
                                              " 'r': {'type': 'fugue/read', 'inputs': {'latent': {'from': 'k.latent'}}},"
                                              " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'r.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(ran.outcome.outputs.value("r").value("text")), QStringList({"a", "b", "c"})); // three files, not one overwritten
    }

    void aNodeThatIsNotDeterministicKeysEachItemByItsIndex() {
        World world;
        const auto source = setUp(world);
        source->items = {"same", "same"};
        const Ran ran = world.run(world.graph("{'m': {'type': 'fugue/many'}, 'd': {'type': 'fugue/dice', 'inputs': {'text': {'from': 'm.items'}}},"
                                              " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'd.text'}}}}"));
        const QJsonArray items = node(ran, "d").value("items").toArray();
        QCOMPARE(items.size(), 2);
        QVERIFY(items.at(0).toObject().value("key") != items.at(1).toObject().value("key"));
    }

    void aFrozenMappedNodeServesItsWholeList() {
        World world;
        const auto source = setUp(world);
        const Ran first = world.run(world.graph(manyUpSave));
        source->items = {"p", "q"};
        QJsonObject nodes = json(manyUpSave);
        QJsonObject u = nodes.value("u").toObject();
        u.insert("frozen", first.outcome.keys.value("u"));
        nodes.insert("u", u);
        const Ran frozen = world.run(world.graph(nodes));
        QCOMPARE(frozen.outcome.states.value("u"), NodeState::Frozen);
        QCOMPARE(texts(frozen.outcome.outputs.value("u").value("text")), QStringList({"UP:a", "UP:b", "UP:c"}));
        QCOMPARE(world.calls.count("u"), 3);
    }

    void aProviderNodeFedAListFailsClearlyForNow() {
        World world;
        setUp(world);
        world.provider("local", {"m1"});
        const Ran ran = world.run(world.graph("{'m': {'type': 'fugue/many'},"
                                              " 'g': {'type': 'fugue/generate', 'inputs': {'prompt': {'from': 'm.items'}}},"
                                              " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("list_not_mapped"));
        QCOMPARE(ran.outcome.errors.first().node, QStringLiteral("g"));
    }

    void validateReportsCachedOnlyWhenEveryItemIs() {
        World world;
        setUp(world);
        auto items = std::make_shared<QStringList>(QStringList{"a", "zz"});
        world.type("fugue/other",
                   "'inputs': [{'name': 'n', 'type': 'text', 'default': 'x'}], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                   [items](const NodeContext &) -> Result<Values> { return Values{{"items", list(*items)}}; });
        const auto graph = [&](const char *n) {
            return world.graph(QByteArray("{'m': {'type': 'fugue/other', 'inputs': {'n': '") + n + "'}},"
                               " 'u': {'type': 'fugue/up', 'inputs': {'text': {'from': 'm.items'}}},"
                               " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'u.text'}}}}");
        };
        QCOMPARE(checkGraph(graph("x"), world.environment()).states.value("u"), NodeState::Stale);
        const Ran ran = world.run(graph("x"));
        const GraphCheck same = checkGraph(graph("x"), world.environment());
        QCOMPARE(same.states.value("u"), NodeState::Cached);
        QCOMPARE(same.keys.value("u"), ran.outcome.keys.value("u"));
        QCOMPARE(same.states.value("s"), NodeState::Cached);
        QVERIFY(same.warnings.isEmpty());
        QCOMPARE(checkGraph(graph("y"), world.environment()).states.value("u"), NodeState::Stale); // m would run: its list is not known

        // One item missing from the cache makes the node stale, whichever item it is: make it by running a run that stops there.
        world.cache->clear(QString(), QStringLiteral("u"));
        QCOMPARE(checkGraph(graph("x"), world.environment()).states.value("u"), NodeState::Stale);
    }

    void aListIntoASingleInputCompilesButNotIntoALazyNode() {
        World world;
        setUp(world);
        world.type("fugue/pick",
                   "'inputs': [{'name': 'cond', 'type': 'boolean', 'default': true}, {'name': 'side', 'type': 'text', 'lazy': true, 'optional': true}],"
                   " 'outputs': [{'name': 'text', 'type': 'text', 'optional': true}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("side")}}; });
        // The link is fine for a node that maps (compile does not throw).
        world.graph(manyUpSave);

        const Document document = *Document::fromJson(json(
            "{'fugue': 1, 'graph': {'nodes': {'m': {'type': 'fugue/many', 'version': '1.0.0', 'inputs': {}},"
            " 'p': {'type': 'fugue/pick', 'version': '1.0.0', 'inputs': {'side': {'from': 'm.items'}}}}}}"));
        const Compilation compiled = compile(document, world.registry);
        QVERIFY(!compiled.ok());
        QCOMPARE(compiled.errors().first().code, QStringLiteral("list_not_mapped"));
        QCOMPARE(compiled.errors().first().input, QStringLiteral("side"));
    }
};

QTEST_GUILESS_MAIN(TestSchedulerLists)
#include "test_scheduler_lists.moc"
