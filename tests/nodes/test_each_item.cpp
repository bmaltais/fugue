// Each item (spec 2.7, 14.2): the real manifest and kernel on the scheduler's fake world. The node after it runs once per item, even
// into an input that takes a whole list (`list: true` or `takes_list`); the mark goes no further than that node.

#include <QFile>
#include <QMutex>
#include <QtTest>

#include "../engine/scheduler_support.h"
#include "nodes/kernels.h"

using namespace fugue;
using namespace fugue::test;

namespace {

Value list(const QStringList &names) {
    QList<Value> items;
    for (const QString &name : names)
        items.append(Value(name));
    return Value::list(items);
}

QStringList texts(const Value &value) {
    QStringList out;
    for (const Value &item : value.isList() ? value.items() : QList<Value>{value})
        out << item.text();
    return out;
}

// What the fake readers saw of their whole-list input, one entry per run: "<kind>:<items joined>".
struct Seen {
    QMutex mutex;
    QStringList runs;
    void add(const QString &line) {
        QMutexLocker lock(&mutex);
        runs << line;
    }
};

struct Setup {
    std::shared_ptr<Seen> seen = std::make_shared<Seen>();
    std::shared_ptr<QStringList> items = std::make_shared<QStringList>(QStringList{"a", "b", "c"});
};

Setup addTypes(World &world) {
    QFile file(QStringLiteral(":/fugue/nodes/each-item/node.json"));
    if (!file.open(QIODevice::ReadOnly))
        qFatal("the Each item manifest is not in the resources");
    const Errors errors = world.registry.addManifest(QJsonDocument::fromJson(file.readAll()).object());
    if (hasErrors(errors))
        qFatal("bad Each item manifest: %s", qPrintable(World::dump(errors)));
    nodes::addSwitchKernels(world.kernels);
    Setup setup;
    const auto items = setup.items;
    world.type("fugue/names", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [items](const NodeContext &) -> Result<Values> { return Values{{"items", list(*items)}}; });
    world.type("fugue/pair-names", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [](const NodeContext &) -> Result<Values> { return Values{{"items", list({"x", "y", "z"})}}; });
    world.type("fugue/two-names", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [](const NodeContext &) -> Result<Values> { return Values{{"items", list({"x", "y"})}}; });
    world.type("fugue/one-name", "'inputs': [], 'outputs': [{'name': 'text', 'type': 'text'}]",
               [](const NodeContext &) -> Result<Values> { return Values{{"text", "solo"}}; });
    // A list input: Text Encode's references, Image Grid's images.
    const auto seen = setup.seen;
    world.type("fugue/gather",
               "'inputs': [{'name': 'texts', 'type': 'text', 'list': true, 'min_items': 1}, {'name': 'tag', 'type': 'text', 'default': ''}],"
               " 'outputs': [{'name': 'text', 'type': 'text'}]",
               [seen](const NodeContext &context) -> Result<Values> {
                   const QStringList got = texts(context.input("texts"));
                   seen->add((context.input("texts").isList() ? "list:" : "single:") + got.join(","));
                   return Values{{"text", got.join("+") + context.input("tag").text()}};
               });
    // A list input again, this one told it is not marked: what the first made, whole.
    world.type("fugue/gather2",
               "'inputs': [{'name': 'texts', 'type': 'text', 'list': true, 'min_items': 1}], 'outputs': [{'name': 'text', 'type': 'text'}]",
               [seen](const NodeContext &context) -> Result<Values> {
                   const QStringList got = texts(context.input("texts"));
                   seen->add("second:" + got.join(","));
                   return Values{{"text", got.join("|")}};
               });
    // An input that takes a list as it is (a Switch side).
    world.type("fugue/whole",
               "'inputs': [{'name': 'value', 'type': 'any', 'takes_list': true}], 'outputs': [{'name': 'text', 'type': 'text'}]",
               [seen](const NodeContext &context) -> Result<Values> {
                   const QStringList got = texts(context.input("value"));
                   seen->add("whole:" + got.join(","));
                   return Values{{"text", got.join("+")}};
               });
    world.type("fugue/lazy-side",
               "'inputs': [{'name': 'side', 'type': 'any', 'takes_list': true, 'lazy': true, 'optional': true}],"
               " 'outputs': [{'name': 'text', 'type': 'text', 'optional': true}]",
               [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("side")}}; });
    return setup;
}

QByteArray gatherGraph(const QByteArray &gatherInputs = {}) {
    return "{'m': {'type': 'fugue/names'},"
           " 'e': {'type': 'fugue/each-item', 'inputs': {'list': {'from': 'm.items'}}},"
           " 'g': {'type': 'fugue/gather', 'inputs': {'texts': {'from': 'e.items'}" + gatherInputs + "}},"
           " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}";
}

QStringList sorted(QStringList list) {
    list.sort();
    return list;
}

} // namespace

class TestEachItem : public QObject {
    Q_OBJECT

private slots:
    // Without it, the three names reach the list input in one run.
    void aListIntoAListInputIsOneRun() {
        World world;
        const Setup setup = addTypes(world);
        const Ran ran = world.run(world.graph(
            "{'m': {'type': 'fugue/names'}, 'g': {'type': 'fugue/gather', 'inputs': {'texts': {'from': 'm.items'}}},"
            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("g"), 1);
        QCOMPARE(setup.seen->runs, QStringList{"list:a,b,c"});
    }

    void eachItemRunsAListInputOncePerItem() {
        World world;
        const Setup setup = addTypes(world);
        const Ran ran = world.run(world.graph(gatherGraph()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("g"), 3);
        QCOMPARE(sorted(setup.seen->runs), (QStringList{"list:a", "list:b", "list:c"})); // each run: a list of one item
        QCOMPARE(texts(ran.outcome.outputs.value("g").value("text")), (QStringList{"a", "b", "c"}));
        const QJsonObject record = ran.state.value("nodes").toObject().value("g").toObject();
        QCOMPARE(record.value("items").toArray().size(), 3);
        QCOMPARE(record.value("mapped").toObject().value("over").toArray(), QJsonArray{"texts"});
    }

    void anInputThatTakesAListAsItIsRunsOncePerItem() {
        World world;
        const Setup setup = addTypes(world);
        const Ran ran = world.run(world.graph(
            "{'m': {'type': 'fugue/names'}, 'e': {'type': 'fugue/each-item', 'inputs': {'list': {'from': 'm.items'}}},"
            " 'w': {'type': 'fugue/whole', 'inputs': {'value': {'from': 'e.items'}}},"
            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'w.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("w"), 3);
        QCOMPARE(sorted(setup.seen->runs), (QStringList{"whole:a", "whole:b", "whole:c"})); // each run: one item
        QCOMPARE(texts(ran.outcome.outputs.value("w").value("text")), (QStringList{"a", "b", "c"}));
    }

    void anotherMappedInputIsZippedWithIt() {
        World world;
        const Setup setup = addTypes(world);
        world.type("fugue/names2", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"items", list({"1", "2", "3"})}}; });
        const Ran ran = world.run(world.graph(gatherGraph(", 'tag': {'from': 'n.items'}").replace("{'m':", "{'n': {'type': 'fugue/names2'}, 'm':")));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("g"), 3);
        QCOMPARE(texts(ran.outcome.outputs.value("g").value("text")), (QStringList{"a1", "b2", "c3"}));
        QCOMPARE(ran.state.value("nodes").toObject().value("g").toObject().value("mapped").toObject().value("over").toArray().size(), 2);
    }

    void aSingleValueGoesToEveryRun() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(gatherGraph(", 'tag': '!'")));
        QCOMPARE(texts(ran.outcome.outputs.value("g").value("text")), (QStringList{"a!", "b!", "c!"}));
    }

    void listsOfOtherLengthsFailTheNode() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(gatherGraph(", 'tag': {'from': 'q.items'}").replace("{'m':", "{'q': {'type': 'fugue/two-names'}, 'm':")));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("list_length_mismatch"));
        QCOMPARE(ran.outcome.errors.first().node, QStringLiteral("g"));
        QCOMPARE(world.calls.count("g"), 0);
    }

    void theMarkStopsAtTheNextNode() {
        World world;
        const Setup setup = addTypes(world);
        const Ran ran = world.run(world.graph(
            "{'m': {'type': 'fugue/names'}, 'e': {'type': 'fugue/each-item', 'inputs': {'list': {'from': 'm.items'}}},"
            " 'g': {'type': 'fugue/gather', 'inputs': {'texts': {'from': 'e.items'}}},"
            " 'h': {'type': 'fugue/gather2', 'inputs': {'texts': {'from': 'g.text'}}},"
            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'h.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("g"), 3);
        QCOMPARE(world.calls.count("h"), 1); // an ordinary list of three: one run
        QCOMPARE(setup.seen->runs.last(), QStringLiteral("second:a,b,c"));
        QCOMPARE(ran.outcome.outputs.value("h").value("text").text(), QStringLiteral("a|b|c"));
    }

    void eachItemOfASingleValueChangesNothing() {
        World world;
        const Setup setup = addTypes(world);
        const Ran ran = world.run(world.graph(
            "{'m': {'type': 'fugue/one-name'}, 'e': {'type': 'fugue/each-item', 'inputs': {'list': {'from': 'm.text'}}},"
            " 'g': {'type': 'fugue/gather', 'inputs': {'texts': {'from': 'e.items'}}},"
            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("g"), 1);
        QCOMPARE(setup.seen->runs, QStringList{"list:solo"});
    }

    void aListOfOneItemRunsOnceAsAListOfOne() {
        World world;
        const Setup setup = addTypes(world);
        *setup.items = {"only"};
        const Ran ran = world.run(world.graph(gatherGraph()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(setup.seen->runs, QStringList{"list:only"});
    }

    void eachRunHasItsOwnCacheRecord() {
        World world;
        const Setup setup = addTypes(world);
        const CompiledGraph graph = world.graph(gatherGraph());
        world.run(graph);
        QCOMPARE(world.calls.count("g"), 3);
        const Ran second = world.run(graph);
        QCOMPARE(world.calls.count("g"), 3); // every item a hit
        QCOMPARE(second.outcome.states.value("g"), NodeState::Cached);
        *setup.items = {"a", "X", "c"};
        const Ran third = world.run(graph);
        QCOMPARE(world.calls.count("g"), 4); // only the changed item ran
        QCOMPARE(texts(third.outcome.outputs.value("g").value("text")), (QStringList{"a", "X", "c"}));
    }

    // An item's key is the key of the node linked to that item alone: a run of the same node fed one item without Each item hits it.
    void anItemIsAHitForTheNodeFedThatItemAlone() {
        World world;
        const Setup setup = addTypes(world);
        world.run(world.graph(gatherGraph()));
        QCOMPARE(world.calls.count("g"), 3);
        *setup.items = {"b"};
        const Ran single = world.run(world.graph(gatherGraph()));
        QCOMPARE(world.calls.count("g"), 3);
        QCOMPARE(single.outcome.outputs.value("g").value("text").text(), QStringLiteral("b"));
    }

    void anEmptyListSkipsTheNode() {
        World world;
        const Setup setup = addTypes(world);
        *setup.items = {};
        const Ran ran = world.run(world.graph(gatherGraph()));
        QCOMPARE(ran.outcome.states.value("g"), NodeState::Skipped);
        QCOMPARE(world.calls.count("g"), 0);
    }

    // A list input's item limits (Image Grid's 64) hold for each run, which gets one item.
    void theItemLimitOfTheInputAppliesToEachRun() {
        World world;
        const Setup setup = addTypes(world);
        world.type("fugue/capped",
                   "'inputs': [{'name': 'texts', 'type': 'text', 'list': true, 'max_items': 2}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"text", context.input("texts").items().first()}}; });
        *setup.items = {"a", "b", "c", "d"};
        const Ran ran = world.run(world.graph(
            "{'m': {'type': 'fugue/names'}, 'e': {'type': 'fugue/each-item', 'inputs': {'list': {'from': 'm.items'}}},"
            " 'k': {'type': 'fugue/capped', 'inputs': {'texts': {'from': 'e.items'}}},"
            " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'k.text'}}}}"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("k"), 4);
    }

    void onlyABuiltInNodeMayMarkItsOutput() {
        World world;
        const Errors errors = world.registry.addManifest(json(
            "{'manifest': 1, 'id': 'io.example/each', 'version': '1.0.0', 'name': 'Each', 'runtime': {'kind': 'builtin'},"
            " 'inputs': [{'name': 'texts', 'type': 'text', 'list': true}],"
            " 'outputs': [{'name': 'texts', 'type': 'text', 'list': true, 'each_item': true}]}"));
        QVERIFY(hasErrors(errors));
        QVERIFY(World::dump(errors).contains(QStringLiteral("each_item")));
    }

    void aNodeThatChoosesOneSideCannotRunPerItem() {
        World world;
        addTypes(world);
        const Document marked = *Document::fromJson(json(
            "{'fugue': 1, 'graph': {'nodes': {'m': {'type': 'fugue/names', 'version': '1.0.0', 'inputs': {}},"
            " 'e': {'type': 'fugue/each-item', 'version': '1.0.0', 'inputs': {'list': {'from': 'm.items'}}},"
            " 'p': {'type': 'fugue/lazy-side', 'version': '1.0.0', 'inputs': {'side': {'from': 'e.items'}}}}}}"));
        const Compilation compiled = compile(marked, world.registry);
        QVERIFY(!compiled.ok());
        QCOMPARE(compiled.errors().first().code, QStringLiteral("list_not_mapped"));
        QCOMPARE(compiled.errors().first().input, QStringLiteral("side"));

        // The same list straight in is the whole list on a side, and fine; so is Each item of a single value.
        const Document plain = *Document::fromJson(json(
            "{'fugue': 1, 'graph': {'nodes': {'m': {'type': 'fugue/names', 'version': '1.0.0', 'inputs': {}},"
            " 'p': {'type': 'fugue/lazy-side', 'version': '1.0.0', 'inputs': {'side': {'from': 'm.items'}}}}}}"));
        QVERIFY(compile(plain, world.registry).ok());
        const Document single = *Document::fromJson(json(
            "{'fugue': 1, 'graph': {'nodes': {'m': {'type': 'fugue/one-name', 'version': '1.0.0', 'inputs': {}},"
            " 'e': {'type': 'fugue/each-item', 'version': '1.0.0', 'inputs': {'list': {'from': 'm.text'}}},"
            " 'p': {'type': 'fugue/lazy-side', 'version': '1.0.0', 'inputs': {'side': {'from': 'e.items'}}}}}}"));
        QVERIFY(compile(single, world.registry).ok());
    }
};

QTEST_GUILESS_MAIN(TestEachItem)
#include "test_each_item.moc"
