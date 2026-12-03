// Resizing a Frame (spec 5.1, docs/canvas-look.md 10): the model's resize (an edge or a corner, one undo step, the least size, what the Frame
// keeps holding, which nodes it holds afterwards) and the gesture that starts it (the hit band, what wins a press), with no window.

#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>
#include <QUndoStack>

#include "canvas/canvas_gesture.h"
#include "canvas/canvas_model.h"
#include "canvas/tidy.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "workflow/content_hash.h"

using namespace fugue;

namespace {

// Two Text nodes a and b in the Frame f1, a third c to its right (outside it), and an empty Frame f2 far below.
// The Frame lists no node: what it holds is what lies in it.
const char *graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "b": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "snow"}},
    "c": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "night"}}
  }},
  "layout": {"nodes": {"a": {"pos": [150, 120]}, "b": {"pos": [150, 420]}, "c": {"pos": [700, 200]}},
             "frames": [{"id": "f1", "title": "Inputs", "rect": [100, 40, 400, 600], "nodes": []},
                        {"id": "f2", "title": "Empty", "rect": [100, 1000, 300, 200], "nodes": []}]}
})";

QRectF frameRect(const CanvasModel &canvas, const QString &id) {
    for (const QVariant &value : canvas.frames()) {
        const QVariantMap frame = value.toMap();
        if (frame.value("id").toString() == id)
            return {frame.value("x").toReal(), frame.value("y").toReal(), frame.value("width").toReal(), frame.value("height").toReal()};
    }
    return {};
}

QStringList frameNodes(const CanvasModel &canvas, const QString &id) {
    QStringList nodes;
    for (const QJsonValue &value : canvas.document().layout.value("frames").toArray())
        if (value.toObject().value("id").toString() == id)
            for (const QJsonValue &node : value.toObject().value("nodes").toArray())
                nodes << node.toString();
    nodes.sort();
    return nodes;
}

struct Fixture {
    Registry registry;
    CanvasModel canvas{&registry};
    CanvasGesture &g;

    Fixture() : g(*canvas.gesture()) {
        nodes::addBuiltinNodeTypes(registry);
        const Result<Document> loaded = Document::load(QByteArray(graph));
        if (!loaded.ok())
            qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
        canvas.setDocument(loaded.value());
        g.setNavigation("legacy");
        g.setZoom(1);
        g.setTier(0);
        g.setFrameBand(canvas.headerHeight());
    }

    void resize(const QString &frame, const QString &edge, qreal dx, qreal dy) {
        canvas.beginFrameResize(frame, edge);
        canvas.resizeBy(dx / 2, dy / 2);
        canvas.resizeBy(dx, dy);
        canvas.endResize();
    }
    // The Frame holds a node: its reserved bounds, with the room the layout check wants below and right, are inside it.
    bool holds(const QString &frame, const QString &node) const {
        const QRectF room = canvas.reservedRect(node).adjusted(0, 0, tidy::kMinPad, tidy::kMinPad);
        return frameRect(canvas, frame).contains(room);
    }
    qreal hit() const { return qMax(2 * canvas.unit(), 8.0); } // the band at zoom 1
    void press(const QPointF &p) {
        if (g.admit(Qt::LeftButton, Qt::LeftButton))
            g.press(p, p, Qt::LeftButton, 0, 10, false);
    }
    void move(const QPointF &p) { g.move(p, p, 10); }
    void release(const QPointF &p) { g.release(p, p, Qt::LeftButton, 0, 10); }
};

} // namespace

class TestFrameResize : public QObject {
    Q_OBJECT

private slots:
    void anEdgeMovesOnlyItself_data() {
        QTest::addColumn<QString>("edge");
        QTest::addColumn<QRectF>("expected");
        // f1 is [100, 40, 400, 600]; the drag is (+30, +20) for every edge.
        QTest::newRow("east") << "e" << QRectF(100, 40, 430, 600);
        QTest::newRow("south") << "s" << QRectF(100, 40, 400, 620);
        QTest::newRow("west") << "w" << QRectF(130, 40, 370, 600);
        QTest::newRow("north") << "n" << QRectF(100, 60, 400, 580);
        QTest::newRow("south-east") << "se" << QRectF(100, 40, 430, 620);
        QTest::newRow("north-west") << "nw" << QRectF(130, 60, 370, 580);
        QTest::newRow("north-east") << "ne" << QRectF(100, 60, 430, 580);
        QTest::newRow("south-west") << "sw" << QRectF(130, 40, 370, 620);
    }
    void anEdgeMovesOnlyItself() {
        QFETCH(QString, edge);
        QFETCH(QRectF, expected);
        Fixture f;
        f.resize("f1", edge, 30, 20);
        QCOMPARE(frameRect(f.canvas, "f1"), expected);
        QCOMPARE(frameRect(f.canvas, "f2"), QRectF(100, 1000, 300, 200));
    }

    void aWholeDragIsOneUndoStepAndRedoReturnsIt() {
        Fixture f;
        const int before = f.canvas.undoStack()->count();
        const QString saved = contentHash(f.canvas.document());
        f.canvas.beginFrameResize("f1", "se");
        for (int i = 1; i <= 10; ++i)
            f.canvas.resizeBy(i * 5, i * 3);
        f.canvas.endResize();
        QCOMPARE(f.canvas.undoStack()->count(), before + 1);
        QCOMPARE(f.canvas.undoStack()->undoText(), QStringLiteral("Resize Frame"));
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 450, 630));
        QVERIFY(contentHash(f.canvas.document()) != saved); // the document is changed (unsaved)
        f.canvas.undo();
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 400, 600));
        QCOMPARE(contentHash(f.canvas.document()), saved); // and undone, it is the saved one again
        f.canvas.redo();
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 450, 630));
    }

    void aPressAndReleaseWithoutTravelIsNoEdit() {
        Fixture f;
        const int before = f.canvas.undoStack()->count();
        f.canvas.beginFrameResize("f1", "e");
        f.canvas.resizeBy(40, 0);
        f.canvas.resizeBy(0, 0);
        f.canvas.endResize();
        QCOMPARE(f.canvas.undoStack()->count(), before);
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 400, 600));
        QVERIFY(frameNodes(f.canvas, "f1").isEmpty()); // the stored list was not rewritten either
    }

    void anEdgeStopsWhereTheNodesWouldStickOut_data() {
        QTest::addColumn<QString>("edge");
        QTest::newRow("east") << "e";
        QTest::newRow("south") << "s";
        QTest::newRow("west") << "w";
        QTest::newRow("north") << "n";
        QTest::newRow("south-east") << "se";
        QTest::newRow("north-west") << "nw";
    }
    void anEdgeStopsWhereTheNodesWouldStickOut() {
        QFETCH(QString, edge);
        Fixture f;
        f.resize("f1", edge, edge.contains('w') ? 5000 : -5000, edge.contains('n') ? 5000 : -5000); // a shrink, far past the limit
        QVERIFY(f.holds("f1", "a"));
        QVERIFY(f.holds("f1", "b"));
        // Dragged to the limit, the room is the padding: 8 right and below (the layout check's), the header above.
        const QRectF rect = frameRect(f.canvas, "f1");
        const QRectF a = f.canvas.reservedRect("a"), b = f.canvas.reservedRect("b");
        const QRectF held = a.united(b);
        if (edge.contains('e'))
            QCOMPARE(rect.right(), std::ceil(held.right() + tidy::kMinPad));
        if (edge.contains('s'))
            QCOMPARE(rect.bottom(), std::ceil(held.bottom() + tidy::kMinPad));
        if (edge.contains('w'))
            QCOMPARE(rect.left(), std::floor(held.left() - tidy::kMinPad));
        if (edge.contains('n'))
            QCOMPARE(rect.top(), std::floor(held.top() - f.canvas.headerHeight()));
        QCOMPARE(f.canvas.layoutProblems().size(), 0);
    }

    void aFrameMoveCarriesTheNotesInItAndOneUndoRestoresThem() {
        Fixture f;
        Document doc = f.canvas.document();
        doc.layout.insert("comments", QJsonArray{
            QJsonObject{{"id", "c1"}, {"text", "in"}, {"pos", QJsonArray{300, 60}}, {"size", QJsonArray{200, 0}}},
            QJsonObject{{"id", "c2"}, {"text", "out"}, {"pos", QJsonArray{900, 60}}, {"size", QJsonArray{200, 0}}}});
        f.canvas.setDocument(doc);
        const auto notePos = [&](const QString &id) { return f.canvas.noteRect(id).topLeft(); };
        const int before = f.canvas.undoStack()->count();
        f.canvas.beginFrameMove("f1");
        f.canvas.moveBy(10, 5);
        f.canvas.moveBy(40, 25);
        f.canvas.endMove();
        QCOMPARE(f.canvas.undoStack()->count(), before + 1);
        QCOMPARE(notePos("c1"), QPointF(340, 85));
        QCOMPARE(notePos("c2"), QPointF(900, 60));
        QCOMPARE(frameRect(f.canvas, "f1").topLeft(), QPointF(140, 65));
        QCOMPARE(f.canvas.selectedNote(), QString());
        f.canvas.undo();
        QCOMPARE(notePos("c1"), QPointF(300, 60));
        QCOMPARE(notePos("c2"), QPointF(900, 60));
    }

    void aShrinkStopsAtANoteAndMovesNone() {
        Fixture f;
        Document doc = f.canvas.document();
        doc.layout.insert("comments", QJsonArray{
            QJsonObject{{"id", "c1"}, {"text", "in"}, {"pos", QJsonArray{150, 560}}, {"size", QJsonArray{200, 0}}}});
        f.canvas.setDocument(doc);
        f.resize("f1", "s", 0, -5000);
        const QRectF note = f.canvas.noteRect("c1");
        QCOMPARE(note.topLeft(), QPointF(150, 560));
        QVERIFY(frameRect(f.canvas, "f1").bottom() >= note.bottom() + tidy::kMinPad);
    }

    void aFrameWithNothingInItStopsAtItsLeastSize() {
        Fixture f;
        f.resize("f2", "se", -5000, -5000);
        QCOMPARE(frameRect(f.canvas, "f2").topLeft(), QPointF(100, 1000));
        const QRectF small = frameRect(f.canvas, "f2");
        QVERIFY(small.width() > 0 && small.height() > 0);
        QVERIFY(small.width() < 300 && small.height() < 200);
        f.resize("f2", "nw", 5000, 5000); // the far corner stays
        QCOMPARE(frameRect(f.canvas, "f2").bottomRight(), small.bottomRight());
        QCOMPARE(frameRect(f.canvas, "f2").size(), small.size());
    }

    void aFrameInsideAFrameKeepsItsRoom() {
        Fixture f;
        // f3 sits inside f1: shrinking f1 stops at it, with the padding.
        Document doc = f.canvas.document();
        QJsonArray frames = doc.layout.value("frames").toArray();
        frames.append(QJsonObject{{"id", "f3"}, {"title", "Inner"}, {"rect", QJsonArray{120, 540, 200, 80}}, {"nodes", QJsonArray()}});
        doc.layout.insert("frames", frames);
        f.canvas.setDocument(doc);
        f.resize("f1", "s", 0, -5000);
        QCOMPARE(frameRect(f.canvas, "f1").bottom(), 620 + tidy::kMinPad);
        QVERIFY(frameRect(f.canvas, "f1").contains(frameRect(f.canvas, "f3")));
    }

    void aFrameAlreadyTighterThanTheLimitMayGrowButNotShrinkFurther() {
        Fixture f;
        const QRectF b = f.canvas.reservedRect("b");
        // Its bottom edge is 2 units under b's reserved bounds, closer than the padding.
        Document doc = f.canvas.document();
        QJsonArray frames = doc.layout.value("frames").toArray();
        QJsonObject frame = frames.at(0).toObject();
        frame.insert("rect", QJsonArray{100, 40, 400, qRound(b.bottom() + 2 - 40)});
        frames.replace(0, frame);
        doc.layout.insert("frames", frames);
        f.canvas.setDocument(doc);
        const qreal bottom = frameRect(f.canvas, "f1").bottom();
        f.resize("f1", "s", 0, -50);
        QCOMPARE(frameRect(f.canvas, "f1").bottom(), bottom); // no jump to the padding, no further in
        f.resize("f1", "s", 0, 50);
        QCOMPARE(frameRect(f.canvas, "f1").bottom(), bottom + 50);
    }

    void aFrameAlreadyTightOnItsWestAndNorthSidesIsTheSame() {
        Fixture f;
        const QRectF a = f.canvas.reservedRect("a");
        Document doc = f.canvas.document();
        QJsonArray frames = doc.layout.value("frames").toArray();
        QJsonObject frame = frames.at(0).toObject();
        frame.insert("rect", QJsonArray{qRound(a.left() - 2), qRound(a.top() - 2), 400, 600}); // under the padding, and the header
        frames.replace(0, frame);
        doc.layout.insert("frames", frames);
        f.canvas.setDocument(doc);
        const QRectF start = frameRect(f.canvas, "f1");
        f.resize("f1", "nw", 50, 50);
        QCOMPARE(frameRect(f.canvas, "f1").topLeft(), start.topLeft());
        f.resize("f1", "nw", -50, -50);
        QCOMPARE(frameRect(f.canvas, "f1").topLeft(), start.topLeft() - QPointF(50, 50));
    }

    void aNodeTheFrameGrowsOverJoinsItAndTheListFollowsPosition() {
        Fixture f;
        f.resize("f1", "e", 600, 0); // over c, whose middle is then inside
        QCOMPARE(frameNodes(f.canvas, "f1"), (QStringList{"a", "b", "c"}));
        // It cannot be taken off it by shrinking: the resize starts from what it holds now.
        f.resize("f1", "e", -5000, 0);
        QCOMPARE(frameNodes(f.canvas, "f1"), (QStringList{"a", "b", "c"}));
        QVERIFY(f.holds("f1", "c"));
    }

    void aNodeLeftOutsideInTheSameDragIsNotHeld() {
        Fixture f;
        f.canvas.beginFrameResize("f1", "e");
        f.canvas.resizeBy(600, 0); // over c...
        f.canvas.resizeBy(100, 0); // ...and back before the end
        f.canvas.endResize();
        QCOMPARE(frameNodes(f.canvas, "f1"), (QStringList{"a", "b"}));
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 500, 600));
    }

    void aResizeOfAFrameLeavesTheNodesWhereTheyAre() {
        Fixture f;
        const QPointF a = f.canvas.position("a"), b = f.canvas.position("b"), c = f.canvas.position("c");
        f.resize("f1", "nw", -200, -100);
        f.resize("f1", "se", 700, 300);
        QCOMPARE(f.canvas.position("a"), a);
        QCOMPARE(f.canvas.position("b"), b);
        QCOMPARE(f.canvas.position("c"), c);
    }

    void aGestureOnAnEdgeResizesAndOneInTheMiddleDoesNot() {
        Fixture f;
        const QPointF east(500, 330); // f1's right edge, clear of a, b and c
        f.press(east);
        QCOMPARE(f.g.current(), QStringLiteral("resize"));
        QCOMPARE(f.g.resizeCorner(), QStringLiteral("e"));
        f.move(east + QPointF(20, 0));
        f.move(east + QPointF(60, 5));
        f.release(east + QPointF(60, 5));
        QCOMPARE(f.g.current(), QString());
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 460, 600)); // a drag along an edge moves only that edge
        f.canvas.undo();
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 400, 600));

        f.press(QPointF(400, 330)); // the middle of the Frame, over no node: the canvas, as before
        QCOMPARE(f.g.current(), QStringLiteral("pan"));
        f.release(QPointF(400, 330));
    }

    void aCornerGestureResizesBothWays() {
        Fixture f;
        const QPointF corner(500, 640);
        f.press(corner - QPointF(2, 2));
        QCOMPARE(f.g.resizeCorner(), QStringLiteral("se"));
        f.move(corner + QPointF(40, 30));
        f.release(corner + QPointF(40, 30));
        QCOMPARE(frameRect(f.canvas, "f1").size(), QSizeF(442, 632));
    }

    void theHitBandIsEightScreenPixelsWideAndTheTitleStillMoves() {
        Fixture f;
        const qreal half = f.hit() / 2;
        // A press just inside the band, then just outside it, on the right edge at the zoom 1.
        f.press(QPointF(500 - half + 0.5, 330));
        QCOMPARE(f.g.current(), QStringLiteral("resize"));
        f.release(QPointF(500 - half + 0.5, 330));
        f.press(QPointF(500 - half - 3, 330));
        QCOMPARE(f.g.current(), QStringLiteral("pan"));
        f.release(QPointF(500 - half - 3, 330));
        // Zoomed out to half, the band is still 8 screen px: 16 world units, 8 each side.
        f.g.setZoom(0.5);
        f.press(QPointF(500 + 7, 330));
        QCOMPARE(f.g.current(), QStringLiteral("resize"));
        f.release(QPointF(500 + 7, 330));
        f.g.setZoom(1);
        // The title band, a little under the top edge, still moves the Frame with what it holds.
        f.press(QPointF(300, 40 + f.hit() + 3));
        QCOMPARE(f.g.current(), QStringLiteral("move"));
        f.release(QPointF(300, 40 + f.hit() + 3));
    }

    void aNodeOverTheEdgeWinsThePress() {
        Fixture f;
        // c lies across f1's east edge once the Frame is made to cut through it.
        f.canvas.beginMove("c");
        f.canvas.moveBy(-280, 0);
        f.canvas.endMove();
        const QRectF c = f.canvas.nodeRect("c");
        QVERIFY(c.contains(QPointF(500, c.center().y())));
        f.press(QPointF(500, c.center().y()));
        QCOMPARE(f.g.current(), QStringLiteral("move"));
        f.release(QPointF(500, c.center().y()));
    }

    void aFrameIsResizedAtAnyZoomAsItIsMoved() {
        Fixture f;
        f.g.setTier(2);
        f.g.setZoom(0.2);
        f.press(QPointF(500, 330));
        QCOMPARE(f.g.current(), QStringLiteral("resize"));
        f.move(QPointF(540, 330));
        f.release(QPointF(540, 330));
        QCOMPARE(frameRect(f.canvas, "f1"), QRectF(100, 40, 440, 600));
    }

    void theTopmostFrameWins() {
        Fixture f;
        const QVariantMap hit = f.canvas.frameEdgeAt(500, 330, 8);
        QCOMPARE(hit.value("frame").toString(), QStringLiteral("f1"));
        QCOMPARE(hit.value("edge").toString(), QStringLiteral("e"));
        QVERIFY(f.canvas.frameEdgeAt(300, 330, 8).isEmpty()); // inside, away from any edge
        QVERIFY(f.canvas.frameEdgeAt(600, 330, 8).isEmpty()); // outside
        QCOMPARE(f.canvas.frameEdgeAt(100, 40, 8).value("edge").toString(), QStringLiteral("nw"));
        QCOMPARE(f.canvas.frameEdgeAt(300, 40, 8).value("edge").toString(), QStringLiteral("n"));
        QCOMPARE(f.canvas.frameEdgeAt(500, 640, 8).value("edge").toString(), QStringLiteral("se"));
    }
};

QTEST_MAIN(TestFrameResize)
#include "test_frame_resize.moc"
