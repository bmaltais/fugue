// Route (spec 14.1): the inverse of the Switch. The real manifest and kernel on the scheduler's fake world: the chosen output
// carries the value, the other is empty and what only it feeds is skipped (upstream_empty, 3.3), not failed.

#include <QFile>
#include <QtTest>

#include "../engine/scheduler_support.h"
#include "nodes/kernels.h"

using namespace fugue;
using namespace fugue::test;

namespace {

void addTypes(World &world) {
    QFile file(QStringLiteral(":/fugue/nodes/route/node.json"));
    if (!file.open(QIODevice::ReadOnly))
        qFatal("the Route manifest is not in the resources");
    const Errors errors = world.registry.addManifest(QJsonDocument::fromJson(file.readAll()).object());
    if (hasErrors(errors))
        qFatal("bad Route manifest: %s", qPrintable(World::dump(errors)));
    nodes::addSwitchKernels(world.kernels);
    world.type("fugue/number", "'inputs': [{'name': 'value', 'type': 'number'}], 'outputs': [{'name': 'value', 'type': 'number'}]",
               [](const NodeContext &context) -> Result<Values> { return Values{{"value", context.input("value")}}; });
    world.type("fugue/names", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [](const NodeContext &) -> Result<Values> { return Values{{"items", Value::list({Value("a"), Value("b")})}}; });
    world.type("fugue/takes-list", "'inputs': [{'name': 'items', 'type': 'text', 'list': true}], 'outputs': [{'name': 'n', 'type': 'number'}]",
               [](const NodeContext &context) -> Result<Values> {
                   return Values{{"n", Value(double(context.input("items").items().size()))}};
               });
}

// Text "x" routed on `condition`; each side feeds a Join and a Save.
QByteArray graphFor(const QString &condition, const QString &more = {}) {
    return "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
           " 'r': {'type': 'fugue/route', 'inputs': {'value': {'from': 'src.text'}, 'condition': " + condition.toUtf8() + "}},"
           " 'yes': {'type': 'fugue/join', 'inputs': {'a': {'from': 'r.if_true'}, 'b': '!'}},"
           " 'no': {'type': 'fugue/join', 'inputs': {'a': {'from': 'r.if_false'}, 'b': '?'}},"
           " 'out_yes': {'type': 'fugue/save', 'inputs': {'value': {'from': 'yes.text'}}},"
           " 'out_no': {'type': 'fugue/save', 'inputs': {'value': {'from': 'no.text'}}}" + (more.isEmpty() ? "" : "," + more.toUtf8()) + "}";
}

Compilation compileOf(World &world, const QByteArray &graph) {
    QJsonObject nodes = json(graph);
    for (auto it = nodes.begin(); it != nodes.end(); ++it) {
        QJsonObject node = it.value().toObject();
        node.insert("version", "1.0.0");
        it.value() = node;
    }
    const Result<Document> document = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}});
    if (!document)
        qFatal("test document is invalid");
    return compile(*document, world.registry);
}

} // namespace

class TestRoute : public QObject {
    Q_OBJECT

private slots:
    void theTrueSideRunsAndTheFalseSideIsSkippedNotFailed() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(graphFor("true")));
        QCOMPARE(ran.outcome.status, RunStatus::Ok); // a sink on the unchosen side does not fail the run
        QCOMPARE(ran.state.value("status").toString(), QStringLiteral("ok"));
        QCOMPARE(ran.outcome.outputs.value("yes").value("text").text(), QStringLiteral("x!"));
        QCOMPARE(ran.outcome.states.value("out_yes"), NodeState::Cached);
        for (const char *node : {"no", "out_no"}) {
            QCOMPARE(ran.outcome.states.value(node), NodeState::Skipped);
            QCOMPARE(world.calls.count(node), 0);
            QCOMPARE(traceOf(ran.events, {node}), QStringList{QStringLiteral("node.skipped %1 upstream_empty").arg(node)});
        }
        QVERIFY(!ran.outcome.outputs.value("r").contains("if_false"));
        QCOMPARE(ran.outcome.outputs.value("r").value("if_true").text(), QStringLiteral("x"));
    }

    void theFalseSideRunsAndTheTrueSideIsSkipped() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(graphFor("false")));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.outputs.value("no").value("text").text(), QStringLiteral("x?"));
        for (const char *node : {"yes", "out_yes"}) {
            QCOMPARE(ran.outcome.states.value(node), NodeState::Skipped);
            QCOMPARE(traceOf(ran.events, {node}), QStringList{QStringLiteral("node.skipped %1 upstream_empty").arg(node)});
        }
        QCOMPARE(ran.outcome.states.value("out_no"), NodeState::Cached);
    }

    // The condition comes from a node that runs first (the value is asked for once it is known); nothing linked on the chosen side
    // is no error: the node just has nowhere to send the value.
    void aConditionFromAnotherNodeAndAnUnlinkedChosenSideAreNotErrors() {
        World world;
        addTypes(world);
        world.type("fugue/flag", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'flag', 'type': 'boolean'}]",
                   [](const NodeContext &context) -> Result<Values> {
                       return Values{{"flag", Value(context.input("text").text() == QLatin1String("yes"))}};
                   });
        const QByteArray graph =
            "{'t': {'type': 'fugue/text', 'inputs': {'text': 'yes'}}, 'flag': {'type': 'fugue/flag', 'inputs': {'text': {'from': 't.text'}}},"
            " 'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
            " 'r': {'type': 'fugue/route', 'inputs': {'value': {'from': 'src.text'}, 'condition': {'from': 'flag.flag'}}},"
            " 'no': {'type': 'fugue/join', 'inputs': {'a': {'from': 'r.if_false'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'no.text'}}}}";
        const Ran ran = world.run(world.graph(graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.states.value("r"), NodeState::Cached);
        QCOMPARE(ran.outcome.states.value("out"), NodeState::Skipped);
    }

    void anyTypePassesThroughUnchanged() {
        World world;
        addTypes(world);
        // A number, and a data value (the fake latent file: a kind that is more than JSON text).
        const QByteArray graph =
            "{'n': {'type': 'fugue/number', 'inputs': {'value': 42}},"
            " 'rn': {'type': 'fugue/route', 'inputs': {'value': {'from': 'n.value'}, 'condition': true}},"
            " 'nn': {'type': 'fugue/number', 'inputs': {'value': {'from': 'rn.if_true'}}},"
            " 'tx': {'type': 'fugue/text', 'inputs': {'text': 'img'}},"
            " 'render': {'type': 'fugue/render', 'inputs': {'text': {'from': 'tx.text'}}},"
            " 'rl': {'type': 'fugue/route', 'inputs': {'value': {'from': 'render.latent'}, 'condition': false}},"
            " 'back': {'type': 'fugue/read', 'inputs': {'latent': {'from': 'rl.if_false'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'back.text'}}},"
            " 'out2': {'type': 'fugue/save', 'inputs': {'value': {'from': 'nn.value'}}}}";
        const Ran ran = world.run(world.graph(graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.outputs.value("nn").value("value").number(), 42.0);
        QCOMPARE(ran.outcome.outputs.value("back").value("text").text(), QStringLiteral("img"));
        QCOMPARE(ran.outcome.outputs.value("rl").value("if_false").json(), ran.outcome.outputs.value("render").value("latent").json());
    }

    void aListPassesWholeAndOnlyTheChosenPathGetsIt() {
        World world;
        addTypes(world);
        const QByteArray graph =
            "{'names': {'type': 'fugue/names'},"
            " 'r': {'type': 'fugue/route', 'inputs': {'value': {'from': 'names.items'}, 'condition': true}},"
            " 'count': {'type': 'fugue/takes-list', 'inputs': {'items': {'from': 'r.if_true'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'count.n'}}}}";
        const Ran ran = world.run(world.graph(graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.states.value("r"), NodeState::Cached); // one run of the node, not one per item
        QCOMPARE(ran.outcome.outputs.value("r").value("if_true").items().size(), 2);
        QCOMPARE(ran.outcome.outputs.value("count").value("n").number(), 2.0);
    }

    // A route decision is for the whole value: a list of conditions does not map the node.
    void aListOfConditionsIsAnError() {
        World world;
        addTypes(world);
        world.type("fugue/flags", "'inputs': [], 'outputs': [{'name': 'flags', 'type': 'boolean', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"flags", Value::list({Value(true), Value(false)})}}; });
        const QByteArray graph =
            "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}}, 'f': {'type': 'fugue/flags'},"
            " 'r': {'type': 'fugue/route', 'inputs': {'value': {'from': 'src.text'}, 'condition': {'from': 'f.flags'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'r.if_true'}}}}";
        const Compilation made = compileOf(world, graph);
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("list_not_mapped"));
    }

    void bypassedItPassesTheValueOn() {
        World world;
        addTypes(world);
        QByteArray graph = graphFor("false");
        graph.replace("'r': {'type': 'fugue/route',", "'r': {'type': 'fugue/route', 'mode': 'bypass',");
        const Ran ran = world.run(world.graph(graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.outputs.value("yes").value("text").text(), QStringLiteral("x!")); // the first path, whatever the condition says
        QCOMPARE(ran.outcome.outputs.value("no").value("text").text(), QStringLiteral("x?"));  // and the second: bypass fills every output of its type
    }

    // Validate before a run does not know the condition: every node shows as it would run, never skipped. After a run it knows.
    void theCheckShowsEveryNodeStaleThenTheUnchosenPathSkipped() {
        World world;
        addTypes(world);
        const CompiledGraph graph = world.graph(graphFor("true"));
        GraphCheck check = checkGraph(graph, world.environment());
        for (const char *node : {"r", "yes", "no", "out_yes", "out_no"})
            QCOMPARE(check.states.value(node), NodeState::Stale);
        QCOMPARE(world.calls.total(), 0);
        world.run(graph);
        check = checkGraph(graph, world.environment());
        QCOMPARE(check.states.value("r"), NodeState::Cached);
        QCOMPARE(check.states.value("out_yes"), NodeState::Cached);
        // The condition is known now (it is in the key the run made), so the check shows the unchosen path as a run would: skipped.
        for (const char *node : {"no", "out_no"})
            QCOMPARE(check.states.value(node), NodeState::Skipped);
        QCOMPARE(check.states.value("yes"), NodeState::Cached);
    }

    void theOutputsTakeTheTypeOfTheValue() {
        World world;
        addTypes(world);
        QVERIFY2(compileOf(world, graphFor("true")).ok(), "a text through a Route feeds a text input on both paths");
        const QByteArray bad =
            "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
            " 'r': {'type': 'fugue/route', 'inputs': {'value': {'from': 'src.text'}, 'condition': true}},"
            " 'n': {'type': 'fugue/number', 'inputs': {'value': {'from': 'r.if_false'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'n.value'}}}}";
        const Compilation made = compileOf(world, bad);
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("type_mismatch"));
        // No value linked: no type yet.
        const QByteArray none =
            "{'r': {'type': 'fugue/route', 'inputs': {'condition': true}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'r.if_true'}}}}";
        QVERIFY(!compileOf(world, none).ok());
    }
};

QTEST_GUILESS_MAIN(TestRoute)
#include "test_route.moc"
