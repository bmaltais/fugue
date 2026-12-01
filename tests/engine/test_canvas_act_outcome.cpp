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

ActOutcome outcomeFor(const QString &canvas, const QString &growRevision = {}) {
    ActionGraph graph;
    graph.writes << "write";
    graph.news << "new";
    ActPlan plan;
    plan.canvas = canvas;
    plan.grew = !growRevision.isEmpty();
    plan.growRevision = growRevision;
    return ActOutcome(graph, plan, "Fill");
}

MaskPaint filled(int width, int height) {
    MaskPaint mask(width, height);
    mask.fill();
    return mask;
}

QJsonObject selected(const char *kind, const QString &hash, const QString &node = "select") {
    return {{"event", kind}, {"node", node}, {"outputs", QJsonObject{{"selection", hash}}}};
}

// A select action whose words go to `find` (which may be a group) and are read by `segment`.
ActOutcome selects(const QString &words) {
    ActionGraph graph;
    graph.selects << "select";
    graph.words << "find";
    graph.afterWords = {"segment", "select"};
    ActPlan plan;
    plan.words = words;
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
        const QString hash = CanvasStore::forSession().storeSelection(filled(16, 16)).value();
        ActOutcome outcome = selects("mug");
        outcome.note("r", selected("node.done", hash));
        outcome.note("r", selected("node.done", "sha256:" + QString(64, 'e'), "other")); // not this action's node
        const ActOutcome::RunEnd end = outcome.endRun("r", "ok");
        QVERIFY(!end.error);
        QCOMPARE(end.selection, hash);
        // A frozen Select stores nothing: one still there is the answer, one that is gone is an error, as no answer at all is.
        outcome.note("frozen", selected("node.cached", hash));
        QCOMPARE(outcome.endRun("frozen", "ok").selection, hash);
        outcome.note("gone", selected("node.cached", "sha256:" + QString(64, 'd')));
        const ActOutcome::RunEnd gone = outcome.endRun("gone", "ok");
        QVERIFY(gone.selection.isEmpty());
        QCOMPARE(gone.error->code, QString("canvas_not_found"));
        QVERIFY(outcome.endRun("silent", "ok").error);
        // A run that did not end ok has none.
        outcome.note("stopped", selected("node.done", hash));
        QVERIFY(outcome.endRun("stopped", "cancelled").selection.isEmpty());
        // Another action's run says nothing of a selection.
        ActOutcome fill = outcomeFor(makeCanvas());
        fill.note("r", selected("node.done", hash));
        QVERIFY(fill.endRun("r", "ok").selection.isEmpty());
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

    // The same error in an action that makes a picture keeps its own sentence.
    void aFillKeepsTheNodesOwnError() {
        ActOutcome outcome = outcomeFor(makeCanvas());
        Error error = makeError("node_failed", "Nothing to segment. (prompt_missing)");
        error.node = "segment";
        outcome.note("r", {{"event", "node.error"}, {"error", error.toJson()}});
        QCOMPARE(outcome.endRun("r", "failed").error->message, error.message);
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
