// Freeze (spec 10.4, #845): what a freeze keeps, what it refuses, and how the document and the cache's markers stay together
// (engine/freeze.h has the table). Run through the scheduler's fake world: a randomized node, upstream edits, eviction.

#include <QtTest>

#include "engine/freeze.h"
#include "engine/result_cache.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

// A node that depends on a seed it draws: a run of `auto: random` gives a new answer each time.
const char *dicey = "'inputs': [{'name': 'text', 'type': 'text'},"
                    " {'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 99999}],"
                    "'outputs': [{'name': 'text', 'type': 'text'}]";

// a (text) -> d (dicey, random seed) -> j (join) -> s (save)
QByteArray chain(const QString &text, const QString &frozen = {}) {
    QByteArray nodes = "{'a': {'type': 'fugue/text', 'inputs': {'text': '" + text.toUtf8() + "'}},"
                       " 'd': {'type': 'fugue/dicey', 'inputs': {'text': {'from': 'a.text'}, 'seed': {'auto': 'random'}}";
    if (!frozen.isEmpty())
        nodes += ", 'frozen': '" + frozen.toUtf8() + "'";
    nodes += "}, 'j': {'type': 'fugue/join', 'inputs': {'a': {'from': 'd.text'}, 'b': '!'}},"
             " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'j.text'}}}}";
    return nodes;
}

Document documentOf(const QByteArray &nodes) {
    QJsonObject object = json(nodes);
    for (auto it = object.begin(); it != object.end(); ++it) {
        QJsonObject node = it.value().toObject();
        node.insert("version", "1.0.0");
        it.value() = node;
    }
    const Result<Document> document = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", object}}}});
    if (!document)
        qFatal("bad test document");
    return *document;
}

} // namespace

class TestFreeze : public QObject {
    Q_OBJECT

    // The world's dicey type, and a node that writes a blob (a result the size limit can evict).
    static void addTypes(World &world) {
        world.type("fugue/dicey", dicey, [](const NodeContext &context) -> Result<Values> {
            return Values{{"text", QStringLiteral("%1 #%2").arg(context.input("text").text()).arg(qint64(context.input("seed").number()))}};
        });
    }

    // The document the person has after Freeze: the node holds `key`, the marker is made as the window does.
    static Document frozenAt(World &world, const Document &before, const QString &node, const QString &key) {
        Document after = before;
        setFrozen(after, node, key);
        settleFrozen(*world.cache, frozenChange(before, after), {});
        return after;
    }

private slots:
    // --- what is frozen ---

    void aFrozenRandomNodeServesTheResultItShowedWhateverChanges() {
        World world;
        addTypes(world);
        const Ran first = world.run(world.graph(chain("fox")));
        const QString shown = first.outcome.keys.value("d");
        QCOMPARE(first.outcome.outputs.value("d").value("text").text(), QStringLiteral("fox #1000"));

        // The window knows the key its last run ended with; a check cannot make one for a node whose seed is drawn at the run.
        const CompiledGraph graph = world.graph(chain("fox"));
        QVERIFY(!checkGraph(graph, world.environment(), {}).keys.contains("d"));
        const Document document = documentOf(chain("fox"));
        const FreezeChoice choice = chooseFreeze({&document, "d", shown, {}}, &world.registry, *world.cache);
        QVERIFY(choice.ok());
        QCOMPARE(choice.key(), shown);
        frozenAt(world, document, "d", choice.key());
        QVERIFY(world.cache->isFrozen(shown));

        // Upstream changes, and a node without the freeze would draw a new seed: the frozen one serves the old result,
        // and what follows it runs on that.
        const Ran again = world.run(world.graph(chain("owl", shown)));
        QCOMPARE(again.outcome.states.value("d"), NodeState::Frozen);
        QCOMPARE(again.outcome.outputs.value("j").value("text").text(), QStringLiteral("fox #1000!"));
        QCOMPARE(again.outcome.keys.value("j"), first.outcome.keys.value("j")); // it read the frozen result, so it was a hit too
        QCOMPARE(again.outcome.ran, QStringList{"a"});
        const Ran loose = world.run(world.graph(chain("owl")));
        QVERIFY(loose.outcome.outputs.value("d").value("text").text().startsWith("owl #"));
    }

    void theChecksKeyIsFrozenWhenTheNodeHasNotRunHere() {
        World world;
        addTypes(world);
        const QByteArray fixedSeed = "{'a': {'type': 'fugue/text', 'inputs': {'text': 'fox'}},"
                                     " 'j': {'type': 'fugue/join', 'inputs': {'a': {'from': 'a.text'}, 'b': '!'}},"
                                     " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'j.text'}}}}";
        world.run(world.graph(fixedSeed));
        const QString checked = checkGraph(world.graph(fixedSeed), world.environment(), {}).keys.value("j");
        QVERIFY(!checked.isEmpty());
        const Document document = documentOf(fixedSeed);
        const FreezeChoice choice = chooseFreeze({&document, "j", {}, checked}, &world.registry, *world.cache);
        QVERIFY(choice.ok());
        QCOMPARE(choice.key(), checked);
        // The shown result wins when the cache has it: a check made of other values does not replace it.
        const QString shown = world.run(world.graph(chain("fox"))).outcome.keys.value("d");
        QCOMPARE(chooseFreeze({&document, "j", shown, checked}, &world.registry, *world.cache).key(), shown);
    }

    void aKeyTheCacheLacksIsNoResult() {
        World world;
        addTypes(world);
        const Document document = documentOf(chain("fox"));
        const QString missing = "sha256:" + QString(64, 'a');
        for (const QString &key : {QString(), missing}) {
            const FreezeChoice choice = chooseFreeze({&document, "a", key, key}, &world.registry, *world.cache);
            QVERIFY(!choice.ok());
            QCOMPARE(freezeCode(choice.refusal().why), QStringLiteral("freeze_no_result"));
            QVERIFY(choice.refusal().words.startsWith("Run it first"));
        }
    }

    void refusalsSayWhy() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(chain("fox")));
        const QString key = ran.outcome.keys.value("d");
        const auto refusal = [&](const Document &document, const QString &node) {
            const FreezeChoice choice = chooseFreeze({&document, node, key, {}}, &world.registry, *world.cache);
            return choice.ok() ? QString("ok") : freezeCode(choice.refusal().why);
        };
        const Document document = documentOf(chain("fox"));
        QCOMPARE(refusal(document, "d"), QString("ok"));
        QCOMPARE(refusal(document, "nope"), QString("usage"));
        QCOMPARE(refusal(document, "g1/d"), QString("freeze_inside_group"));
        QCOMPARE(refusal(document, "s"), QString("freeze_no_outputs")); // Save: nothing to keep

        Document bypassed = document;
        bypassed.graph.nodes["d"].mode = NodeMode::Bypass;
        QCOMPARE(refusal(bypassed, "d"), QString("freeze_not_shown"));
        bypassed.graph.nodes["d"].mode = NodeMode::Mute;
        QCOMPARE(refusal(bypassed, "d"), QString("freeze_not_shown"));

        Document canvas = document;
        Node region;
        region.type = "fugue/canvas-region";
        canvas.graph.nodes.insert("r", region);
        QCOMPARE(refusal(canvas, "r"), QString("freeze_canvas_node"));

        Document grouped = document;
        GroupDefinition definition;
        definition.name = "G";
        grouped.groups.insert("g1", definition);
        Node instance;
        instance.type = "g1";
        grouped.graph.nodes.insert("i", instance);
        QCOMPARE(refusal(grouped, "i"), QString("freeze_group"));
    }

    void aKeyThatIsNoKeyNamesNoFileOfTheStore() {
        World world;
        addTypes(world);
        const QString real = world.run(world.graph(chain("fox"))).outcome.keys.value("d");
        QVERIFY(world.cache->freeze(real)); // makes the folder a path can climb out of
        QFile outside(world.dir.filePath("outside"));
        QVERIFY(outside.open(QIODevice::WriteOnly));
        outside.close();
        // A received document names whatever it likes.
        const QString climbing = "../../outside";
        QVERIFY(!ResultCache::isKey(climbing));
        QVERIFY(!world.cache->freeze(climbing));
        world.cache->unfreeze(climbing);
        QVERIFY(QFile::exists(world.dir.filePath("outside")));
        QVERIFY(!world.cache->isFrozen(climbing));

        // Another way to the same record is not the record's key: the run does not serve it as a frozen result.
        const QString around = "../keys/" + real.mid(7);
        QVERIFY(world.cache->contains(around)); // the path leads to the real record
        const Ran ran = world.run(world.graph(chain("owl", around)));
        QCOMPARE(ran.outcome.states.value("d"), NodeState::Cached);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("frozen_result_missing"));
    }

    // --- what a freeze protects ---

    void aFrozenResultSurvivesEvictAndClearUntilItIsUnfrozen() {
        World world;
        addTypes(world);
        const QByteArray nodes = "{'a': {'type': 'fugue/text', 'inputs': {'text': 'fox'}},"
                                 " 'r': {'type': 'fugue/render', 'inputs': {'text': {'from': 'a.text'}}},"
                                 " 'p': {'type': 'fugue/read', 'inputs': {'latent': {'from': 'r.latent'}}},"
                                 " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'p.text'}}}}";
        const Document before = documentOf(nodes);
        const QString key = world.run(world.graph(nodes)).outcome.keys.value("r");
        QVERIFY(world.cache->contains(key));
        const Document frozen = frozenAt(world, before, "r", key);

        world.cache->setLimit(1); // one byte: every result with a blob is over the limit
        world.cache->evict();
        world.cache->clear();
        QVERIFY2(world.cache->contains(key), "a frozen result is kept");
        QVERIFY(world.cache->size() > 0);

        Document thawed = frozen;
        setFrozen(thawed, "r", {});
        settleFrozen(*world.cache, frozenChange(frozen, thawed), {});
        QVERIFY(!world.cache->isFrozen(key));
        world.cache->evict();
        QVERIFY2(!world.cache->contains(key), "once unfrozen it is an ordinary result again");
    }

    // --- the document and the markers (the table in freeze.h) ---

    void theMarkersFollowTheDocument() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(chain("fox")));
        const QString key = ran.outcome.keys.value("a");
        const QString other = ran.outcome.keys.value("j");
        const Document plain = documentOf(chain("fox"));

        // Freeze: made. Undo of Freeze: released. Redo: made.
        Document frozen = plain;
        setFrozen(frozen, "a", key);
        QCOMPARE(frozenChange(plain, frozen).joined, QStringList{key});
        settleFrozen(*world.cache, frozenChange(plain, frozen), {});
        QVERIFY(world.cache->isFrozen(key));
        settleFrozen(*world.cache, frozenChange(frozen, plain), {});
        QVERIFY(!world.cache->isFrozen(key));
        settleFrozen(*world.cache, frozenChange(plain, frozen), {});
        QVERIFY(world.cache->isFrozen(key));
        // Done again, it is the same: idempotent.
        settleFrozen(*world.cache, frozenChange(plain, frozen), {});
        QVERIFY(world.cache->isFrozen(key));

        // Delete of the frozen node: the key is kept (nothing says the person is done), and its undo makes it again.
        Document deleted = frozen;
        deleted.graph.nodes.remove("a");
        QVERIFY(frozenChange(frozen, deleted).isEmpty());
        settleFrozen(*world.cache, frozenChange(frozen, deleted), {});
        QVERIFY(world.cache->isFrozen(key));
        QCOMPARE(frozenChange(deleted, frozen).joined, QStringList{key});

        // Paste of a frozen node: two nodes hold one key. Unfreezing one keeps the marker; the last one releases it.
        Document pasted = frozen;
        Node copy = frozen.graph.nodes.value("a");
        pasted.graph.nodes.insert("a2", copy);
        QVERIFY(frozenChange(frozen, pasted).released.isEmpty());
        Document oneThawed = pasted;
        setFrozen(oneThawed, "a", {});
        QCOMPARE(frozenChange(pasted, oneThawed).released, QStringList());
        settleFrozen(*world.cache, frozenChange(pasted, oneThawed), {});
        QVERIFY2(world.cache->isFrozen(key), "the other node still holds it");
        Document bothThawed = oneThawed;
        setFrozen(bothThawed, "a2", {});
        QCOMPARE(frozenChange(oneThawed, bothThawed).released, QStringList{key});
        settleFrozen(*world.cache, frozenChange(oneThawed, bothThawed), {});
        QVERIFY(!world.cache->isFrozen(key));

        // A key of another open document keeps the marker too.
        Document held = plain;
        setFrozen(held, "j", other);
        settleFrozen(*world.cache, frozenChange(plain, held), {});
        settleFrozen(*world.cache, frozenChange(held, plain), {}, [&](const QString &k) { return k == other; });
        QVERIFY(world.cache->isFrozen(other));
        settleFrozen(*world.cache, frozenChange(held, plain), {});
        QVERIFY(!world.cache->isFrozen(other));
    }

    void aWorkflowFileThatHoldsTheKeyKeepsItsMarker() {
        World world;
        addTypes(world);
        RunOptions options;
        options.workflow = world.dir.filePath("first.fugue");
        const QString key = world.run(world.graph(chain("fox")), options).outcome.keys.value("a");
        // The first workflow's file holds the key, and the record names it as a user.
        Document held = documentOf(chain("fox"));
        setFrozen(held, "a", key);
        QVERIFY(held.saveFile(options.workflow).isEmpty());
        QVERIFY(world.cache->freeze(key));

        // A copy ("Save as") held it too; unfreezing it there leaves the marker, as the first file still needs it.
        Document thawed = held;
        setFrozen(thawed, "a", {});
        settleFrozen(*world.cache, frozenChange(held, thawed), world.dir.filePath("copy.fugue"));
        QVERIFY(world.cache->isFrozen(key));
        // A file does not count against itself: when it is the one that lets go, nothing else holds the key.
        settleFrozen(*world.cache, frozenChange(held, thawed), options.workflow);
        QVERIFY(!world.cache->isFrozen(key));
    }

    void aHandWrittenFrozenGetsItsMarkerOnARealRunNotOnACheck() {
        World world;
        addTypes(world);
        const QString key = world.run(world.graph(chain("fox"))).outcome.keys.value("d");
        QVERIFY(!world.cache->isFrozen(key)); // written by hand or received: the file names it, nothing protects it

        const CompiledGraph graph = world.graph(chain("owl", key));
        const GraphCheck check = checkGraph(graph, world.environment(), {});
        QCOMPARE(check.states.value("d"), NodeState::Frozen);
        QVERIFY2(!world.cache->isFrozen(key), "a check writes nothing");

        const Ran ran = world.run(graph);
        QCOMPARE(ran.outcome.states.value("d"), NodeState::Frozen);
        QVERIFY2(world.cache->isFrozen(key), "a run that serves it protects it");
    }

    void aFrozenResultThatIsGoneOrIsNoKeyWarnsAndTheNodeRuns() {
        World world;
        addTypes(world);
        // Gone from the cache, and a hand-written key that names nothing of the store: both are a missing result.
        for (const QString &key : {"sha256:" + QString(64, 'b'), QString("nonsense")}) {
            const Ran ran = world.run(world.graph(chain("fox", key)));
            QCOMPARE(ran.outcome.states.value("d"), NodeState::Cached);
            QVERIFY(!world.cache->isFrozen(key)); // no record, no marker
            QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("frozen_result_missing"));
            QVERIFY(ran.outcome.errors.first().hint.contains("Freeze it again"));
        }
    }

    // --- where the key comes from ---

    void theRunsOwnRecordNamesTheKey() {
        World world;
        addTypes(world);
        RunOptions options;
        options.workflow = world.dir.filePath("fox.fugue");
        const Ran first = world.run(world.graph(chain("fox")), options);
        QCOMPARE(eventOf(first.events, "node.done", "d").value("key").toString(), first.outcome.keys.value("d"));
        const Ran second = world.run(world.graph(chain("owl")), options);
        const QString runs = world.dir.filePath("runs");
        // The newest run of the workflow is the one whose result is shown.
        QCOMPARE(lastRunKey(runs, options.workflow, "d", *world.cache), second.outcome.keys.value("d"));
        QCOMPARE(lastRunKey(runs, world.dir.filePath("other.fugue"), "d", *world.cache), QString());
        QCOMPARE(lastRunKey(runs, options.workflow, "nope", *world.cache), QString());
    }

private:
    static QJsonObject eventOf(const QList<QJsonObject> &events, const QString &name, const QString &node) {
        for (const QJsonObject &event : events)
            if (event.value("event").toString() == name && event.value("node").toString() == node)
                return event;
        return {};
    }
};

QTEST_GUILESS_MAIN(TestFreeze)
#include "test_freeze.moc"
