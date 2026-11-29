// Pause and Choose Images (#784, spec 14.1, 9.2): the run ends at the node (a skip with `waiting_for_you`, not a failure), Continue runs
// again with the answer stored in the node and everything before it from the cache, and a randomized seed upstream keeps the value it
// resolved to in the run that paused. The real manifests and kernels on the scheduler's fake world; Continue is compiled the way the
// canvas starts it (CanvasRuns::startRun): `from` the node, the seeds held and the answer written as overrides.

#include <QFile>
#include <QtTest>

#include <vips/vips8>

#include "../engine/scheduler_support.h"
#include "engine/vips.h"
#include "nodes/kernels.h"

using namespace fugue;
using namespace fugue::test;

namespace {

void addManifest(World &world, const QString &name) {
    QFile file(QStringLiteral(":/fugue/nodes/%1/node.json").arg(name));
    if (!file.open(QIODevice::ReadOnly))
        qFatal("the %s manifest is not in the resources", qPrintable(name));
    const Errors errors = world.registry.addManifest(QJsonDocument::fromJson(file.readAll()).object());
    if (hasErrors(errors))
        qFatal("bad %s manifest: %s", qPrintable(name), qPrintable(World::dump(errors)));
}

void addTypes(World &world) {
    addManifest(world, QStringLiteral("pause"));
    addManifest(world, QStringLiteral("choose-images"));
    nodes::addPauseKernels(world.kernels);
    // Four pictures, each a different gray: seed, seed + 1, ... So a new seed is new pictures.
    world.type("fugue/pics",
               "'inputs': [{'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999}],"
               "'outputs': [{'name': 'images', 'type': 'image', 'list': true}, {'name': 'seed', 'type': 'number'}]",
               [](const NodeContext &context) -> Result<Values> {
                   QList<Value> pictures;
                   for (int i = 0; i < 4; ++i) {
                       const auto made = MediaHandle::fromImage(
                           (vips::VImage::black(8, 6) + double((qint64(context.input("seed").number()) + i) % 256)).cast(VIPS_FORMAT_UCHAR));
                       if (!made)
                           return made.error();
                       pictures.append(Value(made.value()));
                   }
                   return Values{{"images", Value::list(pictures)}, {"seed", context.input("seed")}};
               });
    world.type("fugue/eye", "'inputs': [{'name': 'image', 'type': 'image'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
               [](const NodeContext &context) -> Result<Values> {
                   return Values{{"text", Value(context.input("image").media().hash().left(8))}};
               });
}

const QByteArray kChoose =
    "{'pics': {'type': 'fugue/pics', 'inputs': {'seed': {'auto': 'random'}}},"
    " 'choose': {'type': 'fugue/choose-images', 'inputs': {'images': {'from': 'pics.images'}}},"
    " 'eye': {'type': 'fugue/eye', 'inputs': {'image': {'from': 'choose.images'}}},"
    " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'eye.text'}}}}";

const QByteArray kPause =
    "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
    " 'pause': {'type': 'fugue/pause', 'inputs': {'value': {'from': 'src.text'}}},"
    " 'tail': {'type': 'fugue/join', 'inputs': {'a': {'from': 'pause.value'}, 'b': '!'}},"
    " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'tail.text'}}}}";

CompiledGraph compileWith(World &world, const QByteArray &graph, const CompileOptions &options = {}, const QJsonObject &patch = {}) {
    QJsonObject nodes = json(graph);
    for (auto it = nodes.begin(); it != nodes.end(); ++it) {
        QJsonObject node = it.value().toObject();
        node.insert("version", "1.0.0");
        const QJsonObject extra = patch.value(it.key()).toObject();
        for (auto field = extra.begin(); field != extra.end(); ++field) {
            if (field.key() == QLatin1String("inputs")) {
                QJsonObject inputs = node.value("inputs").toObject();
                const QJsonObject more = field.value().toObject();
                for (auto input = more.begin(); input != more.end(); ++input)
                    inputs.insert(input.key(), input.value());
                node.insert("inputs", inputs);
            } else {
                node.insert(field.key(), field.value());
            }
        }
        it.value() = node;
    }
    const Result<Document> document = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}});
    if (!document)
        qFatal("test document is invalid: %s", qPrintable(World::dump(document.errors())));
    const Compilation compiled = compile(*document, world.registry, options);
    if (!compiled.ok())
        qFatal("test graph does not compile: %s", qPrintable(World::dump(compiled.errors())));
    return *compiled;
}

// The hashes the waiting node reported, as node.waiting says them.
QStringList heldBy(const Ran &ran, const QString &node) {
    for (const QJsonObject &event : ran.events)
        if (event.value("event").toString() == QLatin1String("node.waiting") && event.value("node").toString() == node) {
            QStringList held;
            for (const QJsonValue &hash : event.value("held").toArray())
                held << hash.toString();
            return held;
        }
    return {};
}

QString picksText(const QStringList &hashes) {
    QJsonArray array;
    for (const QString &hash : hashes)
        array.append(hash);
    return QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact));
}

// Continue as the canvas starts it: run from the node, the seeds upstream held at what the paused run used, the answer written.
CompileOptions continueOptions(const QString &node, const QList<InputOverride> &given) {
    CompileOptions options;
    options.from = node;
    options.overrides = given;
    return options;
}

InputOverride literal(const QString &node, const QString &input, const QJsonValue &value) {
    return InputOverride{node, input, InputValue::literal(value)};
}

} // namespace

class TestPauseChoose : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QVERIFY(initVips()); }

    void aPauseEndsTheRunWithoutFailingAndSkipsWhatFollows() {
        World world;
        addTypes(world);
        const Ran ran = world.run(compileWith(world, kPause));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.state.value("status").toString(), QStringLiteral("ok"));
        QCOMPARE(ran.outcome.states.value("pause"), NodeState::Skipped);
        QCOMPARE(ran.outcome.waiting, QStringList{QStringLiteral("pause")});
        for (const char *node : {"tail", "out"}) {
            QCOMPARE(ran.outcome.states.value(node), NodeState::Skipped);
            QCOMPARE(traceOf(ran.events, {node}), QStringList{QStringLiteral("node.skipped %1 waiting_for_you").arg(node)});
        }
        QCOMPARE(world.calls.count("tail"), 0);
        QCOMPARE(ran.state.value("nodes").toObject().value("pause").toObject().value("reason").toString(), QStringLiteral("waiting_for_you"));
        QCOMPARE(heldBy(ran, "pause").size(), 1);
        QCOMPARE(trace(ran.events).last(), QStringLiteral("run.done ok"));
        // The node shows what it holds.
        QCOMPARE(ran.state.value("nodes").toObject().value("pause").toObject().value("shown").toObject().value("value").toString(), QStringLiteral("x"));
    }

    void otherBranchesFinishWhileAPauseWaits() {
        World world;
        addTypes(world);
        const QByteArray graph =
            "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
            " 'pause': {'type': 'fugue/pause', 'inputs': {'value': {'from': 'src.text'}}},"
            " 'tail': {'type': 'fugue/join', 'inputs': {'a': {'from': 'pause.value'}, 'b': '!'}},"
            " 'other': {'type': 'fugue/join', 'inputs': {'a': {'from': 'src.text'}, 'b': '?'}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'tail.text'}}},"
            " 'out2': {'type': 'fugue/save', 'inputs': {'value': {'from': 'other.text'}}}}";
        const Ran ran = world.run(compileWith(world, graph));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.states.value("out2"), NodeState::Cached);
        QCOMPARE(ran.outcome.states.value("out"), NodeState::Skipped);
    }

    void continueRunsOnlyWhatFollowsWithTheUpstreamFromTheCache() {
        World world;
        addTypes(world);
        const Ran paused = world.run(compileWith(world, kPause));
        QCOMPARE(world.calls.count("src"), 1);
        const QString hash = heldBy(paused, "pause").value(0);
        QVERIFY(!hash.isEmpty());
        const Ran resumed = world.run(compileWith(world, kPause, continueOptions("pause", {literal("pause", "approved", hash), literal("pause", "resume", "stored")})));
        QCOMPARE(resumed.outcome.status, RunStatus::Ok);
        QCOMPARE(resumed.outcome.outputs.value("tail").value("text").text(), QStringLiteral("x!"));
        QCOMPARE(resumed.outcome.states.value("out"), NodeState::Cached);
        QVERIFY(resumed.outcome.waiting.isEmpty());
        QCOMPARE(world.calls.count("src"), 1); // from the cache
        QCOMPARE(world.calls.count("tail"), 1);
        QVERIFY(traceOf(resumed.events, {"src"}).contains(QStringLiteral("node.cached src")));
    }

    void continueWithAnApprovalOfAnotherValuePausesAgain() {
        World world;
        addTypes(world);
        const Ran ran = world.run(compileWith(world, kPause, continueOptions("pause", {literal("pause", "approved", "not-the-hash"), literal("pause", "resume", "stored")})));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.waiting, QStringList{QStringLiteral("pause")});
        QCOMPARE(world.calls.count("tail"), 0);
    }

    // The key test: Continue must not make new pictures. The seed the run that paused drew is held for the run that continues.
    void aRandomSeedUpstreamKeepsItsValueAcrossContinue() {
        World world;
        addTypes(world);
        const Ran paused = world.run(compileWith(world, kChoose));
        QCOMPARE(paused.outcome.status, RunStatus::Ok);
        const qint64 seed = paused.state.value("auto").toObject().value("pics").toObject().value("seed").toInteger();
        QCOMPARE(seed, qint64(1000));
        const QStringList held = heldBy(paused, "choose");
        QCOMPARE(held.size(), 4);
        QCOMPARE(world.calls.count("pics"), 1);

        // Held: the seed is the one used, so the pictures are a cache hit and the picks match.
        const Ran resumed = world.run(compileWith(world, kChoose,
            continueOptions("choose", {literal("pics", "seed", double(seed)), literal("choose", "picks", picksText({held.at(1), held.at(3)})),
                                       literal("choose", "resume", "stored")})));
        QCOMPARE(resumed.outcome.status, RunStatus::Ok);
        QVERIFY(resumed.outcome.waiting.isEmpty());
        QCOMPARE(world.calls.count("pics"), 1); // no new pictures
        QCOMPARE(world.calls.count("eye"), 2);
        QCOMPARE(resumed.state.value("auto").toObject().value("pics").toObject().value("seed").toInteger(), seed);

        // Not held (what would happen if Continue were a plain run): a new seed, new pictures, picks that match nothing: it pauses again.
        World other;
        addTypes(other);
        other.run(compileWith(other, kChoose));
        other.nextSeed = 5000; // the next random seed: pictures that share none with the first four
        const Ran plain = other.run(compileWith(other, kChoose, {}, {{"choose", QJsonObject{{"inputs", QJsonObject{{"picks", picksText({held.at(1), held.at(3)})}, {"resume", "stored"}}}}}}));
        QCOMPARE(other.calls.count("pics"), 2);
        QCOMPARE(plain.outcome.waiting, QStringList{QStringLiteral("choose")});
        QCOMPARE(other.calls.count("eye"), 0);
    }

    void aBatchOfFourPickedTwoMapsTheDownstreamOverTwo() {
        World world;
        addTypes(world);
        const Ran paused = world.run(compileWith(world, kChoose));
        const QStringList held = heldBy(paused, "choose");
        const Ran resumed = world.run(compileWith(world, kChoose,
            continueOptions("choose", {literal("pics", "seed", 1000), literal("choose", "picks", picksText({held.at(0), held.at(2)})), literal("choose", "resume", "stored")})));
        QCOMPARE(world.calls.count("eye"), 2);
        QCOMPARE(resumed.outcome.outputs.value("choose").value("images").items().size(), qsizetype(2));
        QCOMPARE(resumed.outcome.outputs.value("eye").value("text").items().size(), qsizetype(2));
    }

    void onePickIsASingleImageNotAListOfOne() {
        World world;
        addTypes(world);
        const Ran paused = world.run(compileWith(world, kChoose));
        const QStringList held = heldBy(paused, "choose");
        const Ran resumed = world.run(compileWith(world, kChoose,
            continueOptions("choose", {literal("pics", "seed", 1000), literal("choose", "picks", picksText({held.at(3)})), literal("choose", "resume", "stored")})));
        // A list of one item is a single value for what reads it (2.7): the node after it is not mapped.
        QCOMPARE(world.calls.count("eye"), 1);
        QVERIFY(!resumed.outcome.outputs.value("eye").value("text").isList());
        QCOMPARE(resumed.outcome.outputs.value("choose").value("images").items().size(), qsizetype(1));
    }

    void picksAreContentHashesNotPositions() {
        World world;
        addTypes(world);
        const QStringList held = heldBy(world.run(compileWith(world, kChoose)), "choose");
        const QJsonObject picked{{"choose", QJsonObject{{"inputs", QJsonObject{{"picks", picksText({held.at(1), held.at(2)})}, {"mode", "Keep last pick"}}}}}};
        const QJsonObject seeded{{"pics", QJsonObject{{"inputs", QJsonObject{{"seed", 1000}}}}}};
        const auto both = [&](const QJsonObject &a, const QJsonObject &b) {
            QJsonObject merged = a;
            for (auto it = b.begin(); it != b.end(); ++it)
                merged.insert(it.key(), it.value());
            return merged;
        };
        // The same pictures again (the fixed seed that made them): the stored picks are still there, so Keep last pick passes without pausing.
        const Ran same = world.run(compileWith(world, kChoose, {}, both(picked, seeded)));
        QVERIFY(same.outcome.waiting.isEmpty());
        QCOMPARE(same.outcome.outputs.value("choose").value("images").items().size(), qsizetype(2));
        // The pictures shifted by one (seed 1001): the two picked ones are now at positions 0 and 1, and are still the picked ones, by content.
        const QJsonObject shifted{{"pics", QJsonObject{{"inputs", QJsonObject{{"seed", 1001}}}}}};
        const Ran moved = world.run(compileWith(world, kChoose, {}, both(picked, shifted)));
        QVERIFY(moved.outcome.waiting.isEmpty());
        QCOMPARE(moved.outcome.outputs.value("choose").value("images").items().size(), qsizetype(2));
        QCOMPARE(moved.outcome.outputs.value("choose").value("images").items().first().media().hash(),
                 same.outcome.outputs.value("choose").value("images").items().first().media().hash());
        // Entirely different pictures: the picks are stale and the node pauses again.
        const QJsonObject changed{{"pics", QJsonObject{{"inputs", QJsonObject{{"seed", 5000}}}}}};
        const Ran stale = world.run(compileWith(world, kChoose, {}, both(picked, changed)));
        QCOMPARE(stale.outcome.waiting, QStringList{QStringLiteral("choose")});
    }

    void alwaysPauseStopsEvenWithStoredPicksUntilContinue() {
        World world;
        addTypes(world);
        const QStringList held = heldBy(world.run(compileWith(world, kChoose)), "choose");
        const QJsonObject patch{{"choose", QJsonObject{{"inputs", QJsonObject{{"picks", picksText({held.at(0)})}}}}},
                                {"pics", QJsonObject{{"inputs", QJsonObject{{"seed", 1000}}}}}};
        const Ran again = world.run(compileWith(world, kChoose, {}, patch));
        QCOMPARE(again.outcome.waiting, QStringList{QStringLiteral("choose")});
        QCOMPARE(heldBy(again, "choose"), held); // the picks are shown again: same hashes
    }

    void keepLastApprovalPassesAValueThatIsStillApproved() {
        World world;
        addTypes(world);
        const QString hash = heldBy(world.run(compileWith(world, kPause)), "pause").value(0);
        const Ran kept = world.run(compileWith(world, kPause, {}, {{"pause", QJsonObject{{"inputs", QJsonObject{{"approved", hash}, {"mode", "Keep last approval"}}}}}}));
        QVERIFY(kept.outcome.waiting.isEmpty());
        QCOMPARE(kept.outcome.outputs.value("tail").value("text").text(), QStringLiteral("x!"));
        // The value changed: the approval is stale.
        const Ran stale = world.run(compileWith(world, QByteArray(kPause).replace("'text': 'x'", "'text': 'y'"), {},
                                                {{"pause", QJsonObject{{"inputs", QJsonObject{{"approved", hash}, {"mode", "Keep last approval"}}}}}}));
        QCOMPARE(stale.outcome.waiting, QStringList{QStringLiteral("pause")});
    }

    void bypassedPassesTheInputOn() {
        World world;
        addTypes(world);
        const Ran pause = world.run(compileWith(world, kPause, {}, {{"pause", QJsonObject{{"mode", "bypass"}}}}));
        QVERIFY(pause.outcome.waiting.isEmpty());
        QCOMPARE(pause.outcome.outputs.value("tail").value("text").text(), QStringLiteral("x!"));
        const Ran choose = world.run(compileWith(world, kChoose, {}, {{"choose", QJsonObject{{"mode", "bypass"}}}}));
        QVERIFY(choose.outcome.waiting.isEmpty());
        QCOMPARE(world.calls.count("eye"), 4); // every picture goes on
    }

    void aCommandLineFailsWithNeedsPersonOrPassesEverythingOn() {
        World world;
        addTypes(world);
        CompileOptions fail;
        fail.pauses = QStringLiteral("fail");
        const Ran failed = world.run(compileWith(world, kPause, fail));
        QCOMPARE(failed.outcome.status, RunStatus::Failed);
        QCOMPARE(failed.outcome.errors.first().code, QStringLiteral("needs_person"));
        QCOMPARE(failed.outcome.errors.first().node, QStringLiteral("pause"));
        QVERIFY(failed.outcome.waiting.isEmpty());
        QCOMPARE(failed.outcome.states.value("tail"), NodeState::Skipped);
        QCOMPARE(traceOf(failed.events, {"tail"}), QStringList{QStringLiteral("node.skipped tail upstream_failed")});

        CompileOptions all;
        all.pauses = QStringLiteral("continue");
        const Ran passed = world.run(compileWith(world, kPause, all));
        QCOMPARE(passed.outcome.status, RunStatus::Ok);
        QCOMPARE(passed.outcome.outputs.value("tail").value("text").text(), QStringLiteral("x!"));
        const Ran every = world.run(compileWith(world, kChoose, all));
        QCOMPARE(every.outcome.status, RunStatus::Ok);
        QCOMPARE(world.calls.count("eye"), 4);

        // A Choose Images that has a valid stored pick does not need a person: the command line passes it as the window would.
        const QStringList held = heldBy(world.run(compileWith(world, kChoose)), "choose");
        CompileOptions failing;
        failing.pauses = QStringLiteral("fail");
        const Ran kept = world.run(compileWith(world, kChoose, failing,
            {{"choose", QJsonObject{{"inputs", QJsonObject{{"picks", picksText({held.at(0)})}, {"mode", "Keep last pick"}}}}},
             {"pics", QJsonObject{{"inputs", QJsonObject{{"seed", 1000}}}}}}));
        QCOMPARE(kept.outcome.status, RunStatus::Ok);
    }

    // Two pauses in a row: Continue on the second keeps the first's stored answer, so the run finishes, and Run from here after an
    // Always-pause node passes it, while a plain run still stops there.
    void twoPausesInARowFinishAfterTwoContinues() {
        World world;
        addTypes(world);
        const QByteArray graph =
            "{'src': {'type': 'fugue/text', 'inputs': {'text': 'x'}},"
            " 'one': {'type': 'fugue/pause', 'inputs': {'value': {'from': 'src.text'}}},"
            " 'two': {'type': 'fugue/pause', 'inputs': {'value': {'from': 'one.value'}}},"
            " 'tail': {'type': 'fugue/join', 'inputs': {'a': {'from': 'two.value'}, 'b': '!'}},"
            " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'tail.text'}}}}";
        const Ran first = world.run(compileWith(world, graph));
        QCOMPARE(first.outcome.waiting, QStringList{QStringLiteral("one")});
        const QString hash = heldBy(first, "one").value(0);
        // The canvas wrote the first answer in the node; Continue runs from it.
        const QJsonObject answered{{"one", QJsonObject{{"inputs", QJsonObject{{"approved", hash}}}}}};
        const Ran second = world.run(compileWith(world, graph, continueOptions("one", {literal("one", "resume", "stored")}), answered));
        QCOMPARE(second.outcome.waiting, QStringList{QStringLiteral("two")});
        // Continue on the second: the first, upstream, uses its answer without being told.
        const Ran third = world.run(compileWith(world, graph, continueOptions("two", {literal("two", "approved", hash), literal("two", "resume", "stored")}), answered));
        QVERIFY(third.outcome.waiting.isEmpty());
        QCOMPARE(third.outcome.outputs.value("tail").value("text").text(), QStringLiteral("x!"));
        // Run from here after an Always-pause node: the node before it is not asked again.
        const Ran from = world.run(compileWith(world, graph, continueOptions("tail", {}), {{"one", QJsonObject{{"inputs", QJsonObject{{"approved", hash}}}}},
                                                                                            {"two", QJsonObject{{"inputs", QJsonObject{{"approved", hash}}}}}}));
        QVERIFY(from.outcome.waiting.isEmpty());
        // A plain run stops at the first Always-pause node whatever is stored.
        const Ran plain = world.run(compileWith(world, graph, {}, {{"one", QJsonObject{{"inputs", QJsonObject{{"approved", hash}}}}},
                                                                    {"two", QJsonObject{{"inputs", QJsonObject{{"approved", hash}}}}}}));
        QCOMPARE(plain.outcome.waiting, QStringList{QStringLiteral("one")});
    }

    // The waiting event carries what the run drew before the node, also from a node with no seed output (a Sampler), and run.json does
    // not record the node's own answer.
    void theWaitingEventCarriesWhatWasDrawnAndRunJsonLeavesOutTheAnswer() {
        World world;
        addTypes(world);
        world.type("fugue/blind",
                   "'inputs': [{'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999}],"
                   "'outputs': [{'name': 'images', 'type': 'image', 'list': true}]",
                   [](const NodeContext &context) -> Result<Values> {
                       const auto made = MediaHandle::fromImage((vips::VImage::black(8, 6) + double(qint64(context.input("seed").number()) % 256)).cast(VIPS_FORMAT_UCHAR));
                       if (!made)
                           return made.error();
                       return Values{{"images", Value::list({Value(made.value())})}};
                   });
        const QByteArray graph =
            "{'b': {'type': 'fugue/blind', 'inputs': {'seed': {'auto': 'random'}}},"
            " 'choose': {'type': 'fugue/choose-images', 'inputs': {'images': {'from': 'b.images'}}}}";
        const Ran ran = world.run(compileWith(world, graph));
        QJsonObject auto_;
        for (const QJsonObject &event : ran.events)
            if (event.value("event").toString() == QLatin1String("node.waiting"))
                auto_ = event.value("auto").toObject();
        QCOMPARE(auto_.value("b").toObject().value("seed").toInteger(), qint64(1000));
        const Ran again = world.run(compileWith(world, graph, continueOptions("choose", {literal("choose", "resume", "stored"), literal("choose", "picks", "[]")})));
        QVERIFY(!again.state.value("auto").toObject().contains("choose"));
    }

    // The internal inputs and `shows` are for built-in nodes: a pack's manifest that uses them is refused, so the compiler never gives
    // a pack node a `resume`.
    void aPackManifestCannotUseInternalInputsOrShows() {
        World world;
        const QByteArray internal = "{'manifest': 1, 'id': 'acme/ask', 'version': '1.0.0', 'name': 'Ask', 'runtime': {'kind': 'builtin'},"
                                    " 'inputs': [{'name': 'resume', 'type': 'text', 'default': '', 'internal': true}], 'outputs': []}";
        QVERIFY(hasErrors(world.registry.addManifest(json(internal))));
        const QByteArray shows = "{'manifest': 1, 'id': 'acme/see', 'version': '1.0.0', 'name': 'See', 'runtime': {'kind': 'builtin'}, 'sink': true,"
                                 " 'shows': ['a'], 'inputs': [{'name': 'a', 'type': 'text'}], 'outputs': []}";
        QVERIFY(hasErrors(world.registry.addManifest(json(shows))));
    }

    void theCompilerKeepsTheDocumentAndGivesTheAnswerToTheKeyOnly() {
        World world;
        addTypes(world);
        const CompiledGraph waits = compileWith(world, kPause);
        CompileOptions options;
        options.pauses = QStringLiteral("continue");
        const CompiledGraph passes = compileWith(world, kPause, options);
        QVERIFY(!waits.nodes.value("pause").inputs.contains("resume"));
        QCOMPARE(passes.nodes.value("pause").inputs.value("resume").literal().toString(), QStringLiteral("continue"));
        QVERIFY(passes.nodes.value("pause").overridden.contains("resume"));
    }
};

QTEST_GUILESS_MAIN(TestPauseChoose)
#include "test_pause_choose.moc"
