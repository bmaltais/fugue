// Freeze (spec 10.4, #845): what a freeze keeps, what it refuses, and who holds it (the table of spec 10.4). Run through the scheduler's fake world: a randomized node, upstream edits, eviction.

#include <QtTest>

#include "engine/freeze.h"
#include "engine/result_cache.h"
#include "engine/file_hashes.h"
#include "engine/run_folder.h"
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

    static Document frozenAt(const Document &before, const QString &node, const QString &key) {
        Document after = before;
        after.graph.nodes[node].frozen = key;
        return after;
    }
    static QString code(const FreezeChoice &choice) { return choice.ok() ? QString("ok") : choice.code; }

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
        QCOMPARE(choice.key, shown);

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
        QCOMPARE(choice.key, checked);
    }

    void aKeyTheCacheLacksIsNoResult() {
        World world;
        addTypes(world);
        const Document document = documentOf(chain("fox"));
        const QString missing = "sha256:" + QString(64, 'a');
        for (const QString &key : {QString(), missing}) {
            const FreezeChoice choice = chooseFreeze({&document, "a", key, key}, &world.registry, *world.cache);
            QCOMPARE(choice.code, QStringLiteral("freeze_no_result"));
            QVERIFY(choice.words.startsWith("Run it first"));
        }
    }

    void refusalsSayWhy() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(chain("fox")));
        const QString key = ran.outcome.keys.value("d");
        const auto refusal = [&](const Document &document, const QString &node) {
            return code(chooseFreeze({&document, node, key, {}}, &world.registry, *world.cache));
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
        QVERIFY(world.cache->hold(real, {"me", {}})); // makes the folder a path can climb out of
        QFile outside(world.dir.filePath("outside"));
        QVERIFY(outside.open(QIODevice::WriteOnly));
        outside.close();
        // A received document names whatever it likes.
        const QString climbing = "../../outside";
        QVERIFY(!ResultCache::isKey(climbing));
        QVERIFY(!world.cache->hold(climbing, {"me", {}}));
        world.cache->letGo(climbing, "me");
        QVERIFY(QFile::exists(world.dir.filePath("outside")));
        QVERIFY(!world.cache->isFrozen(climbing));

        // Another way to the same record is not the record's key: the run does not serve it as a frozen result.
        const QString around = "../keys/" + real.mid(7);
        QVERIFY(world.cache->contains(around)); // the path leads to the real record
        const Ran ran = world.run(world.graph(chain("owl", around)));
        QCOMPARE(ran.outcome.states.value("d"), NodeState::Cached);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("frozen_result_missing"));
    }

    void aResultOfAnotherNodeTypeIsNeitherFrozenNorServed() {
        World world;
        addTypes(world);
        const QString join = world.run(world.graph(chain("fox"))).outcome.keys.value("j");
        const Document document = documentOf(chain("fox"));
        QVERIFY(!chooseFreeze({&document, "d", join, {}}, &world.registry, *world.cache).ok());
        const Ran ran = world.run(world.graph(chain("owl", join))); // a hand-written key of another node's result
        QVERIFY(ran.outcome.states.value("d") != NodeState::Frozen);
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("frozen_result_missing"));
    }

    void aShownResultThatIsGoneIsNotReplacedByTheChecks() {
        World world;
        addTypes(world);
        const QString here = world.run(world.graph(chain("fox"))).outcome.keys.value("d");
        const Document document = documentOf(chain("fox"));
        QVERIFY(!chooseFreeze({&document, "d", "sha256:" + QString(64, 'a'), here}, &world.registry, *world.cache).ok());
    }

    void aKeyWithALineEndIsNoKey() { QVERIFY(!ResultCache::isKey("sha256:" + QString(64, 'a') + "\n")); }

    // --- what a freeze protects ---

    // A file of a frozen result that is away for a while (a drive not mounted) is a miss of that run; the record stays.
    void aFrozenRecordWhoseFileIsMissingStays() {
        World world;
        addTypes(world);
        FileHashes &hashes = *world.hashes;
        const QString away = world.dir.filePath("away.bin");
        const auto write = [&] {
            QFile file(away);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("content");
        };
        write();
        const QString key = "sha256:" + QString(64, 'd');
        QVERIFY(world.cache->store(key, "fugue/render", {{"latent", QJsonObject{{"data", "fugue/latent"}, {"path", away}}}}, world.dir.filePath("nodes"), {}, hashes).ok());
        QVERIFY(world.cache->hold(key, {"me", {}}));
        QVERIFY(QFile::remove(away));
        QVERIFY(!world.cache->lookup(key, {}, hashes));
        world.cache->collectGarbage();
        write();
        QVERIFY(world.cache->lookup(key, {}, hashes));
    }

    // 8.7, #814: a frozen result made with a wrong host file is kept while it is frozen, and goes with the freeze.
    void aDroppedResultGoesWhenItsLastHolderDoes() {
        World world;
        const QString key = "sha256:" + QString(64, 'e'), again = "sha256:" + QString(64, 'f');
        const auto store = [&](const QString &each) {
            return world.cache->store(each, "fugue/text", {{"text", Value(QString("x"))}}, world.dir.path(), {}, *world.hashes, {"mark"}).ok();
        };
        for (const QString &each : {key, again}) {
            QVERIFY(store(each));
            QVERIFY(world.cache->hold(each, {"me", {}}));
        }
        QCOMPARE(world.cache->dropMadeWith("mark").frozenKept, 2);
        QVERIFY(world.cache->contains(key));
        QVERIFY(store(again)); // written again since
        world.cache->letGo(again, "me");
        QVERIFY(!world.cache->contains(again));
        // Let go long after: the mark's own tombstone is gone by then (kDroppedDays).
        QVERIFY(QDir(world.dir.filePath("results/dropped")).removeRecursively());
        world.cache->letGo(key, "me");
        QVERIFY(!world.cache->contains(key));
    }

    void aFrozenResultSurvivesEvictAndClearUntilItIsLetGo() {
        World world;
        addTypes(world);
        const QByteArray nodes = "{'a': {'type': 'fugue/text', 'inputs': {'text': 'fox'}},"
                                 " 'r': {'type': 'fugue/render', 'inputs': {'text': {'from': 'a.text'}}},"
                                 " 'p': {'type': 'fugue/read', 'inputs': {'latent': {'from': 'r.latent'}}},"
                                 " 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'p.text'}}}}";
        const QString key = world.run(world.graph(nodes)).outcome.keys.value("r");
        const Holder file = fileHolder(world.dir.filePath("flow.fugue"));
        settleHolder(*world.cache, file, {key});

        world.cache->setLimit(1); // one byte: every result with a blob is over the limit
        world.cache->evict();
        world.cache->clear();
        QVERIFY2(world.cache->contains(key), "a frozen result is kept");
        QVERIFY(world.cache->size() > 0);

        settleHolder(*world.cache, file, {});
        QVERIFY(!world.cache->isFrozen(key));
        world.cache->evict();
        QVERIFY2(!world.cache->contains(key), "once let go it is an ordinary result again");
    }

    // --- who holds it (the table of spec 10.4) ---

    void eachHolderHoldsAloneAndTheLastOneLetsTheResultGo() {
        World world;
        addTypes(world);
        const Ran ran = world.run(world.graph(chain("fox")));
        const QString key = ran.outcome.keys.value("a"), other = ran.outcome.keys.value("j");
        const Holder first = fileHolder(world.dir.filePath("first.fugue")), second = untitledHolder("tab");
        QVERIFY(world.cache->hold(key, first));
        QVERIFY(world.cache->hold(key, first)); // again: the same
        QVERIFY(world.cache->hold(key, second));
        QCOMPARE(world.cache->holders(key).size(), 2);
        settleHolder(*world.cache, first, {other}); // saved with another key: it holds that one and no more
        QCOMPARE(world.cache->frozen().size(), 2);
        QCOMPARE(world.cache->holders(key).first().id, second.id);
        world.cache->letGo(key, "nobody");
        QVERIFY(world.cache->isFrozen(key));
        world.cache->letGo(key, second.id);
        QCOMPARE(world.cache->frozen(), QStringList{other});
        // A path and a link to it are one file, so one holder.
        QVERIFY(QFile::link(world.dir.path(), world.dir.filePath("link")));
        QCOMPARE(fileHolder(world.dir.filePath("link/first.fugue")).id, first.id);
        // Renamed by Fugue: the new path holds it.
        moveHolder(*world.cache, first, fileHolder(world.dir.filePath("renamed.fugue")));
        QCOMPARE(world.cache->holders(other).first().id, fileHolder(world.dir.filePath("renamed.fugue")).id);
        QCOMPARE(world.cache->holders(other).size(), 1);
        // A writer that died, or a file of somebody else, is no holder.
        const QString folder = world.dir.filePath("results/frozen/" + key.mid(7));
        QVERIFY(QDir().mkpath(folder));
        QFile stray(folder + "/part");
        QVERIFY(stray.open(QIODevice::WriteOnly));
        QVERIFY(!world.cache->isFrozen(key));
    }

    // The cache view offers what nothing holds; what cannot be told counts as held.
    void whatHoldsAFrozenResultIsJudgedByWhatCanBeRead() {
        World world;
        addTypes(world);
        const QString key = world.run(world.graph(chain("fox"))).outcome.keys.value("a");
        const QString path = world.dir.filePath("flow.fugue"), recovery = world.dir.filePath("recovery");
        const Document plain = documentOf(chain("fox")), held = frozenAt(plain, "a", key);
        const auto state = [&](const QSet<QString> &open = {}) {
            const QList<FrozenResult> all = frozenResults(*world.cache, open, recovery);
            if (all.size() != 1 || all.first().holders.size() != 1)
                return QString("?");
            return holderStateName(all.first().holders.first().state) + (all.first().releasable() ? " free" : "");
        };
        QVERIFY(held.saveFile(path).isEmpty());
        QVERIFY(world.cache->hold(key, fileHolder(path)));
        QCOMPARE(state(), QString("holds"));
        QVERIFY(plain.saveFile(path).isEmpty());
        QCOMPARE(state(), QString("not_held free"));
        QCOMPARE(state({key}), QString("not_held")); // an open document has it, not saved yet
        QVERIFY(QDir().mkpath(recovery));
        QVERIFY(held.saveFile(recovery + "/tab.fugue").isEmpty());
        QCOMPARE(state(), QString("not_held")); // unsaved work a crash left has it
        QVERIFY(QFile::remove(recovery + "/tab.fugue"));

        QFile copy(recovery + "/torn.fugue"); // unsaved work that cannot be read: what it holds is not known
        QVERIFY(copy.open(QIODevice::WriteOnly));
        copy.write("{ not json");
        copy.close();
        QCOMPARE(state(), QString("not_held"));
        QVERIFY(copy.remove());

        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{ not json");
        file.close();
        QCOMPARE(state(), QString("unknown"));
        QVERIFY(file.remove());
        QCOMPARE(state(), QString("file_gone free"));
        QVERIFY(QDir().mkdir(path)); // not a regular file
        QCOMPARE(state(), QString("unknown"));
        QVERIFY(QDir().rmdir(path));

        // An untitled document: this process's own are in `open`, a Fugue that has ended holds nothing, one that runs may.
        world.cache->letGo(key, fileHolder(path).id);
        QVERIFY(world.cache->hold(key, untitledHolder("tab")));
        QCOMPARE(state(), QString("file_gone free"));
        QVERIFY(world.cache->hold(key, Holder{untitledHolder("tab").id, "1", true})); // another process, which lives
        QCOMPARE(state(), QString("unknown"));
        QVERIFY(QDir(world.dir.filePath("results/frozen/" + key.mid(7))).removeRecursively());
        QFile torn(world.dir.filePath("results/frozen/" + key.mid(7) + "/" + QString(64, 'b')));
        QVERIFY(QDir().mkpath(QFileInfo(torn).path()) && torn.open(QIODevice::WriteOnly)); // a holder cut short by a power loss
        QCOMPARE(state(), QString("unknown"));
        // Released by the person: exactly the holders that were looked at.
        releaseFrozen(*world.cache, frozenResults(*world.cache, {}, recovery).first());
        QVERIFY(!world.cache->isFrozen(key));
        QVERIFY(world.cache->contains(key));
    }

    // A drive that is away: its files are not known to be gone, also after the document that is still open holds again.
    void aFileOnADriveThatIsAwayIsNotGone() {
        World world;
        addTypes(world);
        const QString key = world.run(world.graph(chain("fox"))).outcome.keys.value("a");
        const QString drive = world.dir.filePath("drive"), path = drive + "/flow.fugue";
        setMountLookup([drive](const QString &) { return QFileInfo::exists(drive) ? drive : QString("/"); });
        const auto back = qScopeGuard([] { setMountLookup({}); });
        const auto state = [&] {
            const FrozenResult result = frozenResults(*world.cache, {}, {}).value(0);
            return holderStateName(result.holders.value(0).state) + (result.releasable() ? " free" : "");
        };
        QVERIFY(QDir().mkpath(drive));
        QVERIFY(frozenAt(documentOf(chain("fox")), "a", key).saveFile(path).isEmpty());
        QVERIFY(world.cache->hold(key, fileHolder(path)));
        QCOMPARE(state(), QString("holds"));
        QVERIFY(QDir(drive).removeRecursively()); // unmounted
        QCOMPARE(state(), QString("unknown"));
        QVERIFY(world.cache->hold(key, fileHolder(path))); // a run or a tab shown meanwhile
        QCOMPARE(state(), QString("unknown"));
        QVERIFY(QDir().mkpath(drive)); // mounted again, without the file: it is gone
        QCOMPARE(state(), QString("file_gone free"));

        // First held while the drive is away: nothing is known of it.
        world.cache->letGo(key, fileHolder(path).id);
        QVERIFY(QDir(drive).removeRecursively());
        QVERIFY(world.cache->hold(key, fileHolder(path)));
        QCOMPARE(state(), QString("unknown"));
    }

    void aHolderIsLetGoOnlyWhenTheNewOneHolds() {
        World world;
        addTypes(world);
        const QString key = world.run(world.graph(chain("fox"))).outcome.keys.value("a");
        const QString from = world.dir.filePath("from.fugue"), to = world.dir.filePath("to.fugue");
        QVERIFY(world.cache->hold(key, fileHolder(from)));
        QVERIFY(QFile::remove(world.dir.filePath("results/keys/" + key.mid(7) + ".json"))); // nothing can hold it now
        moveHolder(*world.cache, fileHolder(from), fileHolder(to));
        QCOMPARE(world.cache->holders(key).value(0).id, fileHolder(from).id);
    }

    void aHandWrittenFrozenIsHeldFromARealRunOnNotFromACheck() {
        World world;
        addTypes(world);
        const QString key = world.run(world.graph(chain("fox"))).outcome.keys.value("d");
        QVERIFY(!world.cache->isFrozen(key)); // written by hand or received: the file names it, nothing holds it

        const CompiledGraph graph = world.graph(chain("owl", key));
        const GraphCheck check = checkGraph(graph, world.environment(), {});
        QCOMPARE(check.states.value("d"), NodeState::Frozen);
        QVERIFY2(!world.cache->isFrozen(key), "a check writes nothing");

        RunOptions options;
        options.workflow = world.dir.filePath("received.fugue");
        QCOMPARE(world.run(graph, options).outcome.states.value("d"), NodeState::Frozen);
        QCOMPARE(world.cache->holders(key).value(0).id, fileHolder(options.workflow).id);
    }

    // A mapped node (2.7): its own key, the whole list, whatever reaches it now.
    void aMappedNodeIsFrozenWhole() {
        World world;
        addTypes(world);
        QStringList items{"a", "b"};
        world.type("fugue/many", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                   [&items](const NodeContext &) -> Result<Values> {
                       QList<Value> list;
                       for (const QString &item : items)
                           list.append(Value(item));
                       return Values{{"items", Value::list(list)}};
                   });
        const auto graph = [](const QString &frozen) {
            return QByteArray("{'m': {'type': 'fugue/many'}, 'j': {'type': 'fugue/join', 'inputs': {'a': {'from': 'm.items'}, 'b': '!'}") +
                   (frozen.isEmpty() ? QByteArray() : QByteArray(", 'frozen': '") + frozen.toUtf8() + "'") +
                   "}, 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'j.text'}}}}";
        };
        const Ran first = world.run(world.graph(graph({})));
        const Document document = documentOf(graph({}));
        const FreezeChoice choice = chooseFreeze({&document, "j", first.outcome.keys.value("j"), {}}, &world.registry, *world.cache);
        QVERIFY2(choice.ok(), qPrintable(choice.text()));
        items = {"c"};
        const Ran again = world.run(world.graph(graph(choice.key)));
        QCOMPARE(again.outcome.states.value("j"), NodeState::Frozen);
        const QList<Value> served = again.outcome.outputs.value("j").value("text").items();
        QCOMPARE(served.size(), 2);
        QCOMPARE(served.last().text(), QString("b!"));
    }

    void aFrozenResultThatIsGoneOrIsNoKeyWarnsAndTheNodeRuns() {
        World world;
        addTypes(world);
        // Gone from the cache, and a hand-written key that names nothing of the store: both are a missing result.
        for (const QString &key : {"sha256:" + QString(64, 'b'), QString("nonsense")}) {
            const Ran ran = world.run(world.graph(chain("fox", key)));
            QCOMPARE(ran.outcome.states.value("d"), NodeState::Cached);
            QVERIFY(!world.cache->isFrozen(key)); // no record, nothing held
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
        QCOMPARE(lastRunKey(runs, options.workflow, "d" ), second.outcome.keys.value("d"));
        QCOMPARE(lastRunKey(runs, world.dir.filePath("other.fugue"), "d"), QString());
        QCOMPARE(lastRunKey(runs, options.workflow, "nope"), QString());

        // A newer run that did not end the node (it waits in the queue, or it ran only another part) does not hide it.
        RunFolder waiting = world.folder();
        waiting.writeState(QJsonObject{{"status", "queued"}, {"workflow", QJsonObject{{"path", options.workflow}}}});
        RunFolder part = world.folder();
        part.writeState(QJsonObject{{"status", "ok"}, {"workflow", QJsonObject{{"path", options.workflow}}},
                                    {"nodes", QJsonObject{{"a", QJsonObject{{"state", "cached"}, {"key", "sha256:" + QString(64, 'a')}}},
                                                          {"d", QJsonObject{{"state", "skipped"}, {"key", "sha256:" + QString(64, 'a')}}}}}});
        QCOMPARE(lastRunKey(runs, options.workflow, "d" ), second.outcome.keys.value("d"));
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
