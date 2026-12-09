// Pick from List (spec 14.2): the real manifest and kernel on the scheduler's fake world. One item of a list by its index, a negative
// index from the end, an index outside the list an error that says the count, and the output has the type of the list.

#include <QFile>
#include <QtTest>

#include "../engine/scheduler_support.h"
#include "nodes/kernels.h"

using namespace fugue;
using namespace fugue::test;

namespace {

void addTypes(World &world) {
    QFile file(QStringLiteral(":/fugue/nodes/pick-from-list/node.json"));
    if (!file.open(QIODevice::ReadOnly))
        qFatal("the Pick from List manifest is not in the resources");
    const Errors errors = world.registry.addManifest(QJsonDocument::fromJson(file.readAll()).object());
    if (hasErrors(errors))
        qFatal("bad Pick from List manifest: %s", qPrintable(World::dump(errors)));
    nodes::addSwitchKernels(world.kernels);
    world.type("fugue/names", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
               [](const NodeContext &) -> Result<Values> {
                   return Values{{"items", Value::list({Value("a"), Value("b"), Value("c")})}};
               });
    world.type("fugue/indexes", "'inputs': [], 'outputs': [{'name': 'items', 'type': 'number', 'list': true}]",
               [](const NodeContext &) -> Result<Values> { return Values{{"items", Value::list({Value(2.0), Value(0.0)})}}; });
    world.type("fugue/number", "'inputs': [{'name': 'value', 'type': 'number'}], 'outputs': [{'name': 'value', 'type': 'number'}]",
               [](const NodeContext &context) -> Result<Values> { return Values{{"value", context.input("value")}}; });
}

// The three names through a Pick from List at `index` (a JSON value, or a link), into a Join and a Save.
QByteArray graphFor(const QByteArray &index) {
    return "{'names': {'type': 'fugue/names'},"
           " 'pick': {'type': 'fugue/pick-from-list', 'inputs': {'list': {'from': 'names.items'}, 'index': " + index + "}},"
           " 'join': {'type': 'fugue/join', 'inputs': {'a': {'from': 'pick.item'}, 'b': '!'}},"
           " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'join.text'}}}}";
}

} // namespace

class TestPickFromList : public QObject {
    Q_OBJECT

private slots:
    void anIndexPicksAnItemFromTheStartOrTheEnd_data() {
        QTest::addColumn<QByteArray>("index");
        QTest::addColumn<QString>("text");
        QTest::newRow("first") << QByteArray("0") << "a!";
        QTest::newRow("second") << QByteArray("1") << "b!";
        QTest::newRow("last") << QByteArray("-1") << "c!";
        QTest::newRow("first from the end") << QByteArray("-3") << "a!";
    }

    void anIndexPicksAnItemFromTheStartOrTheEnd() {
        QFETCH(QByteArray, index);
        QFETCH(QString, text);
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(graphFor(index)));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.outputs.value("join").value("text").text(), text);
        QCOMPARE(ran.outcome.states.value("pick"), NodeState::Cached); // one run of the node, not one per item
    }

    void anIndexOutsideTheListFailsAndSaysTheCount_data() {
        QTest::addColumn<QByteArray>("index");
        QTest::newRow("past the end") << QByteArray("3");
        QTest::newRow("before the start") << QByteArray("-4");
    }

    void anIndexOutsideTheListFailsAndSaysTheCount() {
        QFETCH(QByteArray, index);
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(graphFor(index)));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(traceOf(ran.events, {"pick"}), (QStringList{"node.running pick", "node.error pick value_out_of_range"}));
        QVERIFY(ran.outcome.errors.first().message.contains(QStringLiteral("3 items")));
    }

    void aSingleValueIsAListOfOne() {
        World world;
        addTypes(world);
        const QByteArray graph =
            "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
            " 'pick': {'type': 'fugue/pick-from-list', 'inputs': {'list': {'from': 'src.text'}, 'index': -1}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'pick.item'}}}}";
        const Ran ran = world.run(world.graph(graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.outputs.value("pick").value("item").text(), QStringLiteral("x"));
    }

    // The list is taken whole, so a list of indexes is what maps the node: one pick each, as a list.
    void aListOfIndexesPicksOneItemEach() {
        World world;
        addTypes(world);
        const QByteArray graph =
            "{'names': {'type': 'fugue/names'}, 'at': {'type': 'fugue/indexes'},"
            " 'pick': {'type': 'fugue/pick-from-list', 'inputs': {'list': {'from': 'names.items'}, 'index': {'from': 'at.items'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'pick.item'}}}}";
        const Ran ran = world.run(world.graph(graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        const QList<Value> items = ran.outcome.outputs.value("pick").value("item").items();
        QCOMPARE(items.size(), 2);
        QCOMPARE(items.at(0).text(), QStringLiteral("c"));
        QCOMPARE(items.at(1).text(), QStringLiteral("a"));
    }

    void theOutputTakesTheTypeOfTheList() {
        World world;
        addTypes(world);
        const QByteArray bad =
            "{'names': {'type': 'fugue/names'},"
            " 'pick': {'type': 'fugue/pick-from-list', 'inputs': {'list': {'from': 'names.items'}}},"
            " 'n': {'type': 'fugue/number', 'inputs': {'value': {'from': 'pick.item'}}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'n.value'}}}}";
        QJsonObject nodes = json(bad);
        for (auto it = nodes.begin(); it != nodes.end(); ++it) {
            QJsonObject node = it.value().toObject();
            node.insert("version", "1.0.0");
            it.value() = node;
        }
        const Result<Document> document = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}});
        QVERIFY(document.ok());
        const Compilation made = compile(*document, world.registry);
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().code, QStringLiteral("type_mismatch"));
    }
};

QTEST_GUILESS_MAIN(TestPickFromList)
#include "test_pick_from_list.moc"
