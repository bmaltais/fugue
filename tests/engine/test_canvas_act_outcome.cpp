// What one Generate came to (#231, #337): what lands from a run's events, what a failed or cancelled run leaves, and when Expand's
// growth is taken back. Seam: engine/canvas_act_outcome.h with the session's canvas store in the test's own home; the task bar and
// `fugue canvas act` only show this answer.

#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>

#include <vector>

#include "engine/canvas_act_outcome.h"
#include "engine/canvas_store.h"
#include "engine/paint_document.h"

using namespace fugue;
using namespace fugue::canvas;
using namespace fugue::mask;

namespace {

QString makeCanvas() {
    PaintDocument document(64, 64);
    document.addLayer(LayerKind::Paint, "Base");
    document.fillRect(0, 0, 64, 64);
    return CanvasStore::forSession().create("outcome", document, "test")->id;
}

QString head(const QString &canvas) { return CanvasStore::forSession().info(canvas)->head; }

// A layer on the head, as a Write lands it: the new revision.
QString land(const QString &canvas) {
    CanvasStore store = CanvasStore::forSession();
    const MaskPaint picture(8, 8, std::vector<uint8_t>(8 * 8 * 4, 255), 4);
    return store.pasteLayer(canvas, head(canvas), picture, 16, 16, -1, "Fill", "test")->revision.id;
}

QString grow(const QString &canvas) {
    return CanvasStore::forSession().resize(canvas, head(canvas), IRect{0, 0, 80, 64}, edgefill::Mode::Edge, 0, "action:test")->revision.id;
}

QJsonObject result(const char *kind, const char *node, const QString &canvas, const QString &revision) {
    const QJsonObject meta{{"canvas", canvas}, {"revision", revision}};
    return {{"event", kind}, {"node", node}, {"outputs", QJsonObject{{"canvas", QJsonObject{{"meta", meta}}}}}};
}

// The same Expand's second round: the first round grew the canvas to 80 x 64 and its Write landed, this round grew it to 96 x 64 and failed.
// The chain is every revision the growth made; the base is the head before the first round.
ActOutcome secondRound(const QString &canvas, const QString &base, const QStringList &chain) {
    ActionGraph graph;
    graph.region = "region";
    graph.sources << "region";
    graph.writes << "write";
    ActPlan plan;
    plan.canvas = canvas;
    plan.revision = chain.last();
    plan.width = 96;
    plan.height = 64;
    plan.grew = true;
    plan.growRevision = chain.last();
    plan.round = 2;
    plan.rounds = 2;
    plan.base = base;
    plan.chain = chain;
    return ActOutcome(graph, plan, "Expand");
}

// The first of two rounds of an Expand: it grew the canvas to 80 x 64, and a round is left after it.
ActOutcome firstRound(const QString &canvas, const QString &base, const QString &grown) {
    ActionGraph graph;
    graph.region = "region";
    graph.sources << "region";
    graph.writes << "write";
    ActPlan plan;
    plan.canvas = canvas;
    plan.revision = grown;
    plan.width = 80;
    plan.height = 64;
    plan.grew = true;
    plan.growRevision = grown;
    plan.rounds = 2;
    plan.base = base;
    plan.chain = {grown};
    plan.later = {Margins{0, 0, 16, 0}};
    return ActOutcome(graph, plan, "Expand");
}

// The run reads the canvas's head as it is now (64 x 64, or 80 x 64 once Expand grew it).
ActOutcome outcomeFor(const QString &canvas, const QString &growRevision = {}) {
    ActionGraph graph;
    graph.region = "region";
    graph.sources << "region";
    graph.writes << "write";
    graph.news << "new";
    ActPlan plan;
    plan.canvas = canvas;
    plan.revision = head(canvas);
    plan.width = growRevision.isEmpty() ? 64 : 80;
    plan.height = 64;
    plan.grew = !growRevision.isEmpty();
    plan.growRevision = growRevision;
    if (plan.grew) {
        plan.base = CanvasStore::forSession().revision(canvas, growRevision)->parent; // the head before the growth
        plan.chain << growRevision;
    }
    return ActOutcome(graph, plan, "Fill");
}

MaskPaint filled(int width, int height) {
    MaskPaint mask(width, height);
    mask.fill();
    return mask;
}

QJsonObject selected(const QString &canvas, const QString &hash, int size = 64, const QString &node = "select") {
    const QJsonObject meta{{"canvas", canvas}, {"revision", head(canvas)}};
    return {{"event", "node.done"}, {"node", node}, {"outputs", QJsonObject{{"canvas", QJsonObject{{"meta", meta}}}, {"selection", hash}, {"width", size}, {"height", size}}}};
}

// A select action on `canvas` whose words go to `find` (which may be a group) and are read by `segment`.
ActOutcome selects(const QString &words, const QString &canvas = {}, bool inArea = false, Aim aim = Aim::Words) {
    ActionGraph graph;
    graph.region = "region";
    graph.sources << "region";
    graph.selects << "select";
    graph.words << "find";
    graph.afterWords = {"segment", "select"};
    ActPlan plan;
    plan.canvas = canvas;
    plan.revision = canvas.isEmpty() ? QString() : head(canvas);
    plan.width = plan.height = 64;
    plan.words = words;
    plan.inArea = inArea;
    plan.aim = aim;
    return ActOutcome(graph, plan, "Select");
}

} // namespace

class TestCanvasActOutcome : public QObject {
    Q_OBJECT

private slots:
    void anOkRunPlacesItsCachedWriteAgain() {
        const QString canvas = makeCanvas(), before = head(canvas), landed = land(canvas);
        QVERIFY(CanvasStore::forSession().undo(canvas, landed)->moved);
        ActOutcome outcome = outcomeFor(canvas);
        QCOMPARE(outcome.note("r", result("node.cached", "write", canvas, landed)), landed);
        QCOMPARE(head(canvas), before); // nothing moves before the run has ended ok
        const ActOutcome::RunEnd end = outcome.endRun("r", "ok");
        QVERIFY(!end.error);
        QCOMPARE(head(canvas), landed);
        // Still on the head: nothing new can come of the same prompt, seed and selection, and the notice says why.
        outcome.note("again", result("node.cached", "write", canvas, landed));
        QVERIFY(outcome.endRun("again", "ok").notice.contains("Fill"));
    }

    void aRunThatDidNotEndOkLandsNothing_data() {
        QTest::addColumn<QString>("status");
        QTest::addColumn<QString>("code");
        QTest::newRow("failed") << "failed" << "real_error";
        QTest::newRow("cancelled") << "cancelled" << "";
    }
    void aRunThatDidNotEndOkLandsNothing() {
        QFETCH(QString, status);
        QFETCH(QString, code);
        const QString canvas = makeCanvas(), before = head(canvas), landed = land(canvas);
        QVERIFY(CanvasStore::forSession().undo(canvas, landed)->moved);
        ActOutcome outcome = outcomeFor(canvas);
        outcome.note("r", result("node.cached", "write", canvas, landed));
        outcome.note("r", result("node.done", "new", "canvas-made", {}));
        Error warning = makeError("a_warning", "Only a warning.");
        warning.severity = Error::Severity::Warning;
        outcome.note("r", {{"event", "run.done"}, {"errors", toJson(Errors{warning, makeError("real_error", "It broke.")})}});
        const ActOutcome::RunEnd end = outcome.endRun("r", status);
        QCOMPARE(head(canvas), before);
        QVERIFY(end.made.isEmpty());
        QCOMPARE(end.error ? end.error->code : QString(), code);
    }

    void aCachedWriteThatCannotBePlacedIsAnError() {
        const QString canvas = makeCanvas(), landed = land(canvas);
        QVERIFY(CanvasStore::forSession().undo(canvas, landed)->moved);
        const QString grown = grow(canvas); // the canvas has another size now
        ActOutcome outcome = outcomeFor(canvas);
        outcome.note("r", result("node.cached", "write", canvas, landed));
        const ActOutcome::RunEnd end = outcome.endRun("r", "ok");
        QVERIFY(end.error);
        QCOMPARE(end.error->code, QString("canvas_conflict"));
        QCOMPARE(head(canvas), grown);
    }

    // A select action (#238): an ok run ends with the hash its Canvas Select stored.
    void anOkSelectEndsWithItsSelection() {
        const QString canvas = makeCanvas(), hash = CanvasStore::forSession().storeSelection(filled(64, 64)).value();
        ActOutcome outcome = selects("mug", canvas);
        outcome.note("r", selected(canvas, hash));
        outcome.note("r", selected(canvas, "sha256:" + QString(64, 'e'), 64, "other")); // not this action's node
        const ActOutcome::RunEnd end = outcome.endRun("r", "ok");
        QVERIFY(!end.error);
        QCOMPARE(end.selection, hash);
        QVERIFY(outcome.endRun("silent", "ok").error); // no answer at all
        // A run that did not end ok has none.
        outcome.note("stopped", selected(canvas, hash));
        QVERIFY(outcome.endRun("stopped", "cancelled").selection.isEmpty());
        // Another action's run says nothing of a selection.
        ActOutcome fill = outcomeFor(canvas);
        fill.note("r", selected(canvas, hash));
        QVERIFY(fill.endRun("r", "ok").selection.isEmpty());
    }

    // What the run answered is checked: the canvas, the revision, the size, one selection, and that it is stored whole.
    void aSelectOfSomethingElseIsNotAResult() {
        CanvasStore store = CanvasStore::forSession();
        const QString canvas = makeCanvas(), other = makeCanvas(), hash = store.storeSelection(filled(64, 64)).value();
        const auto ends = [&](const QJsonObject &event) {
            ActOutcome outcome = selects("mug", canvas);
            outcome.note("r", event);
            const ActOutcome::RunEnd end = outcome.endRun("r", "ok");
            return end.selection.isEmpty() && end.error ? end.error->code : QString("accepted");
        };
        QCOMPARE(ends(selected(canvas, hash)), QString("accepted"));
        QCOMPARE(ends(selected(other, hash)), QString("action_invalid"));
        const QJsonObject before = selected(canvas, hash);
        const QString moved = land(canvas); // the plan is of the new head now
        QCOMPARE(ends(before), QString("action_invalid"));
        QCOMPARE(ends(selected(canvas, hash)), QString("accepted"));
        QVERIFY(!moved.isEmpty());
        QCOMPARE(ends(selected(canvas, hash, 32)), QString("action_invalid"));
        QCOMPARE(ends(selected(canvas, store.storeSelection(filled(32, 64)).value())), QString("action_invalid")); // a stored one of another size
        QCOMPARE(ends(selected(canvas, "sha256:" + QString(64, 'd'))), QString("canvas_not_found"));
        QJsonObject two = selected(canvas, hash);
        QJsonObject outputs = two.value("outputs").toObject();
        outputs.insert("canvas", QJsonArray{outputs.value("canvas"), outputs.value("canvas")});
        outputs.insert("selection", QJsonArray{hash, hash});
        two.insert("outputs", outputs);
        QCOMPARE(ends(two), QString("node_failed"));
        // Read by a Region of another canvas, whatever the Select says.
        ActOutcome outcome = selects("mug", canvas);
        outcome.note("r", result("node.done", "region", other, head(other)));
        outcome.note("r", selected(canvas, hash));
        QCOMPARE(outcome.endRun("r", "ok").error->code, QString("action_invalid"));
    }

    void aSelectThatFoundNothingSaysSoInPlainWords_data() {
        QTest::addColumn<QString>("words");
        QTest::addColumn<QString>("node");
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("message");
        QTest::addColumn<QString>("said");
        const QString nothing = "Nothing to segment. Give at least one Include point, or a Box. (prompt_missing)";
        QTest::newRow("no box") << "mug" << "segment" << "node_failed" << nothing << "Nothing matched “mug”. Try fewer words.";
        QTest::newRow("inside the group the words went to") << "mug" << "find/segment" << "node_failed" << nothing << "Nothing matched “mug”. Try fewer words.";
        QTest::newRow("an empty mask") << "mug" << "select" << "selection_nothing" << "The mask selects nothing." << "Nothing matched “mug”. Try fewer words.";
        QTest::newRow("an empty subject") << "" << "select" << "selection_nothing" << "The mask selects nothing." << "No clear subject found.";
        QTest::newRow("markup stays as typed, on one line") << "<b>a</b>\n\x1b[31m%1" << "segment" << "node_failed" << nothing
                                                           << "Nothing matched “<b>a</b> [31m%1”. Try fewer words.";
        QTest::newRow("long words are cut") << QString(5000, 'a') << "segment" << "node_failed" << nothing
                                            << QString("Nothing matched “%1…”. Try fewer words.").arg(QString(59, 'a'));
        // Not that: a node before the words, the one they go to, no words at all, another error.
        QTest::newRow("a node of its own") << "mug" << "elsewhere" << "node_failed" << nothing << nothing;
        QTest::newRow("the words' own node") << "mug" << "find" << "node_failed" << nothing << nothing;
        QTest::newRow("no words") << "" << "segment" << "node_failed" << nothing << nothing;
        QTest::newRow("another failure") << "mug" << "segment" << "node_failed" << "It broke. (model_invalid)" << "It broke. (model_invalid)";
        QTest::newRow("the code named in another error's words") << "mug" << "segment" << "node_failed" << "Not a (prompt_missing) at all. (model_invalid)"
                                                                 << "Not a (prompt_missing) at all. (model_invalid)";
    }
    void aSelectThatFoundNothingSaysSoInPlainWords() {
        QFETCH(QString, words);
        QFETCH(QString, node);
        QFETCH(QString, code);
        QFETCH(QString, message);
        QFETCH(QString, said);
        ActOutcome outcome = selects(words);
        Error error = makeError(code, message);
        error.node = node;
        outcome.note("r", {{"event", "node.error"}, {"node", node}, {"error", error.toJson()}});
        const ActOutcome::RunEnd end = outcome.endRun("r", "failed");
        QVERIFY(end.error);
        QCOMPARE(end.error->message, said);
        QCOMPARE(end.error->code, said == message ? code : QString("selection_nothing"));
        QCOMPARE(end.error->hint, said == message ? QString() : message);
    }

    // A run that looked only in an area says so, and that the whole picture is another try (#238 slice 2); the words alone stay as they were.
    void nothingMatchedInAnAreaSaysSoAndOnlyWithWords_data() {
        QTest::addColumn<QString>("words");
        QTest::addColumn<bool>("inArea");
        QTest::addColumn<QString>("node");
        QTest::addColumn<QString>("said");
        const QString inArea = "Nothing matched “mug” in the area. Try fewer words, or look in the whole picture.";
        QTest::newRow("no box, in an area") << "mug" << true << "segment" << inArea;
        QTest::newRow("an empty mask, in an area") << "mug" << true << "select" << inArea;
        QTest::newRow("no words, in an area") << "" << true << "select" << "No clear subject found.";
        QTest::newRow("long words, in an area") << QString(5000, 'a') << true << "segment"
                                                << QString("Nothing matched “%1…” in the area. Try fewer words, or look in the whole picture.").arg(QString(59, 'a'));
    }
    void nothingMatchedInAnAreaSaysSoAndOnlyWithWords() {
        QFETCH(QString, words);
        QFETCH(bool, inArea);
        QFETCH(QString, node);
        QFETCH(QString, said);
        ActOutcome outcome = selects(words, {}, inArea);
        Error error = makeError(node == "select" ? "selection_nothing" : "node_failed", node == "select" ? "The mask selects nothing." : "Nothing to segment. (prompt_missing)");
        error.node = node;
        outcome.note("r", {{"event", "node.error"}, {"node", node}, {"error", error.toJson()}});
        const ActOutcome::RunEnd end = outcome.endRun("r", "failed");
        QVERIFY(end.error);
        QCOMPARE(end.error->code, QString("selection_nothing"));
        QCOMPARE(end.error->message, said);
        QCOMPARE(end.error->hint, error.message); // the node's own sentence stays as the hint
    }

    // A click (#238 slice 4) has no words to name: nothing at the point says where to click again, and nothing else is a "nothing found".
    void nothingUnderAClickSaysSo() {
        ActOutcome outcome = selects("", {}, false, Aim::Points);
        Error empty = makeError("selection_nothing", "The mask selects nothing.");
        empty.node = "select";
        outcome.note("r", {{"event", "node.error"}, {"node", "select"}, {"error", empty.toJson()}});
        const ActOutcome::RunEnd end = outcome.endRun("r", "failed");
        QVERIFY(end.error);
        QCOMPARE(end.error->code, QString("selection_nothing"));
        QCOMPARE(end.error->message, QString("Nothing found there. Click nearer the middle of the object."));
        QCOMPARE(end.error->hint, empty.message);
        // A drag names its box, not a click, and the same error of a drag with points beside it too.
        ActOutcome dragged = selects("", {}, false, Aim::Box);
        dragged.note("r", {{"event", "node.error"}, {"node", "select"}, {"error", empty.toJson()}});
        QCOMPARE(dragged.endRun("r", "failed").error->message, QString("Nothing found in that box. Drag it closer around the object."));
        // Another failure of a click keeps its own sentence.
        ActOutcome other = selects("", {}, false, Aim::Points);
        Error broke = makeError("node_failed", "It broke. (model_invalid)");
        broke.node = "segment";
        other.note("r", {{"event", "node.error"}, {"node", "segment"}, {"error", broke.toJson()}});
        QCOMPARE(other.endRun("r", "failed").error->message, broke.message);
    }

    // Points in Region's `points_outside` reaches a person in words of their own, not as the node's sentence.
    void pointsOutsideSaysItInPlainWords() {
        Error error = makeError("points_outside", "No include point lies in the Region's box (0,0 to 64,64 of the canvas).");
        error.node = "points";
        QCOMPARE(plainWords(error, "Select object"), QString("That is outside the picture area this action reads."));
    }

    // The same error in an action that makes a picture keeps its own sentence.
    void aFillKeepsTheNodesOwnError() {
        ActOutcome outcome = outcomeFor(makeCanvas());
        Error error = makeError("node_failed", "Nothing to segment. (prompt_missing)");
        error.node = "segment";
        outcome.note("r", {{"event", "node.error"}, {"error", error.toJson()}});
        QCOMPARE(outcome.endRun("r", "failed").error->message, error.message);
    }

    // A model a host lacked is said of that host, never of this computer (owner's test, 2026-12-08: Automatic sent Fill to gx10, which lacked a
    // file, and the panel said "No model on this computer"). node.error's `host` names where the node ran; with none it ran here.
    void aHostsMissingModelNamesTheHost() {
        Error missing = makeError("model_missing", "the model file \"qwen3/Qwen3-4B-Q8_0.gguf\" is not under /home/x/fugue-models");
        missing.node = "sampler";
        ActOutcome there = outcomeFor(makeCanvas());
        there.note("r", {{"event", "node.error"}, {"node", "sampler"}, {"host", "gx10"}, {"error", missing.toJson()}});
        const Error said = *there.endRun("r", "failed").error;
        QCOMPARE(said.message, QString("gx10 does not have a model Fill needs."));
        QCOMPARE(said.code, QString("model_missing"));
        QCOMPARE(said.hint, missing.message);
        ActOutcome here = outcomeFor(makeCanvas());
        here.note("r", {{"event", "node.error"}, {"node", "sampler"}, {"error", missing.toJson()}});
        QCOMPARE(here.endRun("r", "failed").error->message, QString("No model on this computer can run Fill."));
        QCOMPARE(plainWords(makeError("provider_unreachable", "x"), "Fill", "gx10"), QString("gx10 cannot run Fill now."));
    }

    // The second guard of "the shown canvas is the run's": what the run answered is of another canvas, revision or size, so nothing of it
    // counts, whatever got the workflow that far.
    void aRunThatWorkedElsewhereIsNotAResult_data() {
        QTest::addColumn<QString>("node");
        QTest::addColumn<QString>("what");
        for (const char *what : {"canvas", "revision", "a list"})
            QTest::newRow(qPrintable(QString("Region: ") + what)) << "region" << what;
        for (const char *what : {"canvas", "revision", "size", "a list"})
            QTest::newRow(qPrintable(QString("Write: ") + what)) << "write" << what;
        for (const char *what : {"the shown canvas", "no canvas"})
            QTest::newRow(qPrintable(QString("New: ") + what)) << "new" << what;
    }
    void aRunThatWorkedElsewhereIsNotAResult() {
        QFETCH(QString, node);
        QFETCH(QString, what);
        const QString canvas = makeCanvas(), other = makeCanvas(), before = head(canvas);
        ActOutcome outcome = outcomeFor(canvas);
        QString landedCanvas = canvas, landed = node == "write" ? land(canvas) : before;
        if (what == "canvas") {
            landedCanvas = other;
            landed = head(other);
        } else if (what == "revision") {
            landed = node == "write" ? "sha256:" + QString(64, '1') : land(canvas);
        } else if (what == "size") {
            landed = grow(canvas);
        } else if (what == "no canvas") {
            landedCanvas = "canvas-000000000000";
        }
        QJsonObject event = result("node.done", qPrintable(node), landedCanvas, landed);
        if (what == "a list") {
            const QJsonValue good = event.value("outputs").toObject().value("canvas");
            const QJsonValue bad = result("node.done", qPrintable(node), other, head(other)).value("outputs").toObject().value("canvas");
            event.insert("outputs", QJsonObject{{"canvas", QJsonArray{good, bad}}});
        }
        outcome.note("r", event);
        const ActOutcome::RunEnd end = outcome.endRun("r", "ok");
        QVERIFY(end.error);
        QCOMPARE(end.error->code, QString(node == "write" && what == "revision" ? "canvas_not_found" : "action_invalid"));
        QVERIFY(end.made.isEmpty());
    }

    // A cached Write of another canvas is not placed there again.
    void aCachedWriteOfAnotherCanvasIsNotPlaced() {
        const QString canvas = makeCanvas(), other = makeCanvas(), before = head(other), landed = land(other);
        QVERIFY(CanvasStore::forSession().undo(other, landed)->moved);
        ActOutcome outcome = outcomeFor(canvas);
        QCOMPARE(outcome.note("r", result("node.cached", "write", other, landed)), QString());
        QCOMPARE(outcome.endRun("r", "ok").error->code, QString("action_invalid"));
        QCOMPARE(head(other), before);
    }

    // A Write over a list of pictures lands one layer each; all of them are of the shown canvas.
    void aWriteOverAListIsFine() {
        const QString canvas = makeCanvas();
        ActOutcome outcome = outcomeFor(canvas);
        const QJsonValue one = result("node.done", "write", canvas, land(canvas)).value("outputs").toObject().value("canvas");
        const QString last = land(canvas);
        const QJsonValue two = result("node.done", "write", canvas, last).value("outputs").toObject().value("canvas");
        QCOMPARE(outcome.note("r", {{"event", "node.done"}, {"node", "write"}, {"outputs", QJsonObject{{"canvas", QJsonArray{one, two}}}}}), last);
        QVERIFY(!outcome.endRun("r", "ok").error);
    }

    void aFailedExpandTakesItsGrowthBack() {
        const QString canvas = makeCanvas(), before = head(canvas);
        ActOutcome outcome = outcomeFor(canvas, grow(canvas));
        outcome.endRun("r", "failed");
        QVERIFY(outcome.finish().contains("did not finish"));
        QCOMPARE(head(canvas), before);
        QVERIFY(outcome.finish().isEmpty()); // once
    }

    void aVariationThatLandedKeepsTheGrowth() {
        const QString canvas = makeCanvas();
        ActOutcome outcome = outcomeFor(canvas, grow(canvas));
        const QString landed = land(canvas);
        outcome.endRun("first", "ok");
        outcome.endRun("second", "cancelled");
        QVERIFY(outcome.finish().isEmpty());
        QCOMPARE(head(canvas), landed);
    }

    // A growth in rounds is one growth: a later round that fails takes back the rounds before it too, the canvas as it was at the start.
    void aFailedLaterRoundTakesTheWholeGrowthBack() {
        CanvasStore store = CanvasStore::forSession();
        const QString canvas = makeCanvas(), before = head(canvas);
        const QString first = grow(canvas), landed = land(canvas);
        const QString second = store.resize(canvas, head(canvas), IRect{0, 0, 96, 64}, edgefill::Mode::Edge, 0, "action:test")->revision.id;
        ActOutcome outcome = secondRound(canvas, before, {first, landed, second});
        outcome.endRun("r", "cancelled");
        QVERIFY(outcome.finish().contains("was cancelled"));
        QCOMPARE(head(canvas), before);
        QCOMPARE(store.tree(store.revision(canvas, head(canvas))->tree)->width, 64);
        // Redo brings the rounds back, one step each.
        QVERIFY(store.redo(canvas, head(canvas))->moved);
        QCOMPARE(head(canvas), first);
    }

    void aLaterRoundDoesNotTakeBackAnEditMadeMeanwhile() {
        const QString canvas = makeCanvas(), before = head(canvas);
        const QString first = grow(canvas), landed = land(canvas);
        ActOutcome outcome = secondRound(canvas, before, {first, landed, landed});
        const QString edited = land(canvas); // a person's change on top of the round's Write
        outcome.endRun("r", "failed");
        QVERIFY(outcome.finish().isEmpty());
        QCOMPARE(head(canvas), edited);
    }

    void aVariationThatLandedOnTheLastRoundKeepsEveryRound() {
        CanvasStore store = CanvasStore::forSession();
        const QString canvas = makeCanvas(), before = head(canvas);
        const QString first = grow(canvas), landed = land(canvas);
        const QString second = store.resize(canvas, head(canvas), IRect{0, 0, 96, 64}, edgefill::Mode::Edge, 0, "action:test")->revision.id;
        ActOutcome outcome = secondRound(canvas, before, {first, landed, second});
        const QString variation = land(canvas); // the last round's first variation
        outcome.endRun("first", "ok");
        outcome.endRun("second", "failed");
        QVERIFY(outcome.finish().isEmpty());
        QCOMPARE(head(canvas), variation);
    }

    // A round with a round after it whose run ends cancelled or failed after its Write landed: that Write is part of the growth, which goes
    // back whole, never half grown.
    void aRoundThatEndsAfterItsWriteLandedTakesTheWholeGrowthBack() {
        const QString canvas = makeCanvas(), before = head(canvas);
        ActOutcome outcome = firstRound(canvas, before, grow(canvas));
        const QString written = land(canvas);
        QCOMPARE(outcome.note("r", result("node.done", "write", canvas, written)), written);
        QCOMPARE(outcome.landed(), written);
        outcome.endRun("r", "cancelled");
        QVERIFY(outcome.finish().contains("was cancelled"));
        QCOMPARE(head(canvas), before);
        QCOMPARE(outcome.landed(), written); // still there for planNextRound after finish()
    }

    // A person's edit under the round's Write (the Write was put on top of it): nothing is taken back, not even the Write above the edit.
    void aRoundsWriteOnAPersonsEditTakesNothingBack() {
        const QString canvas = makeCanvas(), before = head(canvas);
        ActOutcome outcome = firstRound(canvas, before, grow(canvas));
        const QString edited = land(canvas), written = land(canvas);
        outcome.note("r", result("node.done", "write", canvas, written));
        outcome.endRun("r", "failed");
        QVERIFY(outcome.finish().isEmpty());
        QCOMPARE(head(canvas), written);
        QCOMPARE(CanvasStore::forSession().revision(canvas, written)->parent, edited);
    }

    // An ok run whose result is not placed (it wrote another canvas) has added nothing: the strip it grew goes back.
    void anOkExpandWhoseResultIsNotPlacedTakesTheGrowthBack() {
        const QString canvas = makeCanvas(), before = head(canvas), other = makeCanvas();
        ActOutcome outcome = outcomeFor(canvas, grow(canvas));
        outcome.note("r", result("node.done", "write", other, head(other)));
        QVERIFY(outcome.endRun("r", "ok").error);
        QVERIFY(outcome.finish().contains("did not finish"));
        QCOMPARE(head(canvas), before);
    }

    void anOkExpandKeepsTheGrowth() {
        const QString canvas = makeCanvas(), grown = grow(canvas);
        ActOutcome outcome = outcomeFor(canvas, grown);
        outcome.endRun("r", "ok");
        QVERIFY(outcome.finish().isEmpty());
        QCOMPARE(head(canvas), grown);
    }
};

QTEST_GUILESS_MAIN(TestCanvasActOutcome)
#include "test_canvas_act_outcome.moc"
