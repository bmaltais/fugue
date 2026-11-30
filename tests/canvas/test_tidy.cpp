// Tidy (#839), the pure layout: nodes with their real sizes, links, pinned nodes, Frames, a gap and a mirror in, positions
// out. No model and no window; the model's step (one undo, the setting) is in test_canvas_edits.

#include <QtTest>

#include <random>

#include "canvas/tidy.h"

using namespace fugue::tidy;

namespace {

constexpr qreal kGap = 24;

struct Scene {
    QList<Node> nodes;
    QList<Link> links;
    QList<Frame> frames;
    Options options;

    void node(const QString &id, qreal x, qreal y, qreal w = 200, qreal h = 120, bool pinned = false) {
        nodes.append({id, QRectF(x, y, w, h), pinned});
    }
    void link(const QString &from, const QString &to, qreal fromDy = -1, qreal toDy = -1) { links.append({from, to, fromDy, toDy}); }

    QRectF at(const QString &id) const {
        for (const Node &n : nodes)
            if (n.id == id)
                return n.rect;
        return {};
    }

    // The scene after tidying: nodes and frames moved as the result says.
    Scene after(const Result &r) const {
        Scene out = *this;
        for (Node &n : out.nodes)
            if (r.moves.contains(n.id))
                n.rect.moveTopLeft(r.moves.value(n.id));
        for (Frame &f : out.frames)
            if (r.frames.contains(f.id))
                f.rect = r.frames.value(f.id);
        return out;
    }
    Result run() const { return tidy(nodes, links, frames, options); }
};

bool overlap(const QRectF &a, const QRectF &b) { return a.adjusted(0.5, 0.5, -0.5, -0.5).intersects(b); }

// Nothing overlaps another node, and every wire runs forward (right to left when mirrored) by at least the gap.
void checkLayout(const Scene &scene, const QSet<QString> &skipWires = {}) {
    for (int i = 0; i < scene.nodes.size(); ++i)
        for (int j = i + 1; j < scene.nodes.size(); ++j)
            QVERIFY2(!overlap(scene.nodes[i].rect, scene.nodes[j].rect),
                     qPrintable(scene.nodes[i].id + " overlaps " + scene.nodes[j].id));
    for (const Link &l : scene.links) {
        if (l.from == l.to || skipWires.contains(l.from + ">" + l.to))
            continue;
        const QRectF a = scene.at(l.from), b = scene.at(l.to);
        const qreal room = scene.options.mirrored ? a.left() - b.right() : b.left() - a.right();
        QVERIFY2(room >= scene.options.gap - 1, qPrintable(l.from + " feeds " + l.to + ", room " + QString::number(room)));
    }
}

} // namespace

class TestTidy : public QObject {
    Q_OBJECT

private slots:
    // The text to image graph of the issue, with an Enhance Prompt branch, thrown in a heap.
    void aBranchingChainFlowsLeftToRight() {
        Scene s;
        s.node("save", 0, 0, 260, 300);
        s.node("sample", 40, 500, 240, 260);
        s.node("enhance", 300, 20, 220, 150);
        s.node("prompt", 100, 300, 220, 110);
        s.node("model", 500, 400, 230, 90);
        s.node("negative", 20, 640, 220, 110);
        s.link("prompt", "enhance");
        s.link("enhance", "sample", 40, 70);
        s.link("negative", "sample", 40, 110);
        s.link("model", "sample", 40, 30);
        s.link("sample", "save", 50, 60);
        const Scene t = s.after(s.run());
        checkLayout(t);
        QVERIFY(t.at("prompt").left() < t.at("enhance").left());
        QVERIFY(t.at("enhance").left() < t.at("sample").left());
        QVERIFY(t.at("sample").left() < t.at("save").left());
        // The three feeds of Sample share a column.
        QCOMPARE(t.at("model").left(), t.at("enhance").left());
        QCOMPARE(t.at("negative").left(), t.at("enhance").left());
        // The inputs sit in the order of the rows they feed.
        QVERIFY(t.at("model").top() < t.at("negative").top());
        QVERIFY(t.at("enhance").top() < t.at("negative").top());
    }

    void aChainRunsLevelAcrossItsPorts() {
        Scene s;
        s.node("a", 300, 300, 200, 100);
        s.node("b", 0, 0, 200, 100);
        s.link("a", "b", 30, 70);
        const Scene t = s.after(s.run());
        // a's port row (30 down) meets b's (70 down).
        QCOMPARE(t.at("a").top() + 30, t.at("b").top() + 70);
        checkLayout(t);
    }

    void aDiamondHasTheMergeLastAndNothingOverlaps() {
        Scene s;
        s.node("m", 400, 0);
        s.node("l", 0, 0, 180, 90);
        s.node("r", 0, 0, 260, 200);
        s.node("top", 0, 0);
        s.link("top", "l");
        s.link("top", "r");
        s.link("l", "m", -1, 30);
        s.link("r", "m", -1, 90);
        const Scene t = s.after(s.run());
        checkLayout(t);
        QVERIFY(t.at("m").left() > t.at("r").right());
    }

    void twoComponentsDoNotOverlap() {
        Scene s;
        s.node("a1", 0, 0);
        s.node("a2", 0, 0);
        s.node("b1", 0, 0);
        s.node("b2", 0, 0);
        s.link("a1", "a2");
        s.link("b1", "b2");
        checkLayout(s.after(s.run()));
    }

    void unlinkedNodesStayAndOthersAvoidThem() {
        Scene s;
        s.node("a", 0, 0);
        s.node("b", 100, 100);
        s.node("loner", 250, 0, 200, 300);
        s.link("a", "b");
        const Result r = s.run();
        QVERIFY(!r.moves.contains("loner"));
        checkLayout(s.after(r));
    }

    void aPinnedNodeStaysAndTheOthersFlowAroundIt() {
        Scene s;
        s.node("a", 900, 300);
        s.node("p", 400, 100, 220, 400, true);
        s.node("b", 0, 600);
        s.node("c", 0, 0);
        s.link("a", "p");
        s.link("p", "b");
        s.link("a", "c");
        const Result r = s.run();
        QVERIFY(!r.moves.contains("p"));
        const Scene t = s.after(r);
        checkLayout(t);
        QVERIFY(t.at("a").right() + kGap <= t.at("p").left()); // the layout moved left to make room before it
        QVERIFY(t.at("b").left() >= t.at("p").right() + kGap);
    }

    void listInputsKeepTheOrderOfTheirRows() {
        Scene s;
        s.node("img", 0, 0, 220, 300);
        for (const char *name : {"c", "a", "b"})
            s.node(name, 0, name[0] == 'c' ? 0 : name[0] == 'a' ? 130 : 260, 200, 100);
        // The rows of the list input, top to bottom: a, b, c.
        s.link("a", "img", -1, 60);
        s.link("b", "img", -1, 120);
        s.link("c", "img", -1, 180);
        const Scene t = s.after(s.run());
        checkLayout(t);
        QVERIFY(t.at("a").top() < t.at("b").top());
        QVERIFY(t.at("b").top() < t.at("c").top());
    }

    void aCycleEndsInsteadOfHanging() {
        Scene s;
        s.node("a", 0, 0);
        s.node("b", 300, 0);
        s.node("c", 600, 0);
        s.link("a", "b");
        s.link("b", "c");
        s.link("c", "a");
        s.link("a", "a"); // a wire into itself is no wire
        const Scene t = s.after(s.run());
        checkLayout(t, {"c>a"});
        const Result again = t.run();
        QVERIFY(again.moves.isEmpty());
    }

    void nodesOfAFrameStayInsideItAndItGrowsWithThem() {
        Scene s;
        s.node("in", 0, 0);
        s.node("x", 120, 400, 200, 100);
        s.node("y", 130, 200, 200, 100);
        s.node("out", 700, 0);
        s.frames.append({"f1", QRectF(100, 150, 300, 400), {"x", "y"}});
        s.link("in", "x");
        s.link("x", "y");
        s.link("y", "out");
        const Result r = s.run();
        QVERIFY(r.frames.contains("f1"));
        const Scene t = s.after(r);
        checkLayout(t);
        const QRectF frame = t.frames[0].rect;
        QVERIFY(frame.contains(t.at("x")));
        QVERIFY(frame.contains(t.at("y")));
        QVERIFY(!frame.intersects(t.at("in")));
        QVERIFY(!frame.intersects(t.at("out")));
        QVERIFY(t.at("x").right() < t.at("y").left()); // inside the frame the flow is the same
    }

    // A Frame none of the selected nodes is in is left as it is, and the nodes that move keep out of it, so tidying again
    // does not take them for its members.
    void aFrameOfOtherNodesIsKeptClearOf() {
        Scene s;
        s.node("a", 900, 700);
        s.node("b", -700, 0);
        s.frames.append({"other", QRectF(100, 0, 500, 600), {"x", "y"}});
        s.link("a", "b");
        const Result r = s.run();
        QVERIFY(r.frames.isEmpty());
        const Scene t = s.after(r);
        checkLayout(t);
        QVERIFY(!t.frames[0].rect.intersects(t.at("a")));
        QVERIFY(!t.frames[0].rect.intersects(t.at("b")));
        QVERIFY(t.run().moves.isEmpty());
    }

    void aFrameWithAPinnedMemberIsNotMovedAsABlock() {
        Scene s;
        s.node("x", 120, 400, 200, 100);
        s.node("y", 130, 200, 200, 100, true);
        s.node("z", 700, 0);
        s.frames.append({"f1", QRectF(100, 150, 300, 400), {"x", "y"}});
        s.link("x", "y");
        s.link("y", "z");
        const Scene t = s.after(s.run());
        checkLayout(t);
        QVERIFY(t.frames[0].rect.contains(t.at("x")));
        QVERIFY(t.frames[0].rect.contains(t.at("y")));
    }

    void theGapIsWhatTheCallerSets() {
        Scene s;
        s.node("a", 0, 0);
        s.node("b", 0, 0);
        s.link("a", "b");
        s.options.gap = 60;
        const Scene t = s.after(s.run());
        QCOMPARE(t.at("b").left() - t.at("a").right(), 60.0);
    }

    // A right-to-left layout is the mirror image: the first step on the right.
    void mirroredFlowsFromTheRight() {
        Scene s;
        s.node("a", 0, 0);
        s.node("b", 0, 300, 180, 80);
        s.node("c", 0, 600);
        s.link("a", "b");
        s.link("b", "c");
        s.options.mirrored = true;
        const Scene t = s.after(s.run());
        checkLayout(t);
        QVERIFY(t.at("a").left() > t.at("b").left());
        QVERIFY(t.at("b").left() > t.at("c").left());
        // The left edge of the selection is the one that stays put... the right edge, here.
        QCOMPARE(t.at("a").right(), s.at("a").right());
    }

    void sizesComeFromTheNodesNotFromConstants() {
        // The same graph at a larger font: the columns are as wide as the widest node, the rows as tall.
        for (const qreal scale : {1.0, 1.3}) {
            Scene s;
            s.node("a", 0, 0, 200 * scale, 100 * scale);
            s.node("b", 0, 0, 260 * scale, 140 * scale);
            s.node("c", 0, 0, 220 * scale, 90 * scale);
            s.node("d", 0, 0, 200 * scale, 100 * scale);
            s.link("a", "c");
            s.link("b", "c");
            s.link("c", "d");
            checkLayout(s.after(s.run()));
        }
    }

    void nothingToDoMovesNothing() {
        Scene s;
        QVERIFY(s.run().moves.isEmpty());
        s.node("a", 0, 0);
        s.node("b", 500, 0);
        QVERIFY(s.run().moves.isEmpty()); // no links
        s.link("a", "ghost");
        QVERIFY(s.run().moves.isEmpty()); // a link to a node that is not selected
    }

    // Random graphs, with pinned nodes, Frames and cycles: no overlaps, wires forward, the same input
    // the same output, and tidying the result again moves nothing.
    void randomGraphsKeepTheRules() {
        for (unsigned seed = 1; seed <= 300; ++seed) {
            std::mt19937 rng(seed);
            const auto pick = [&](int n) { return int(rng() % unsigned(n)); };
            Scene s;
            const int n = 2 + pick(14);
            for (int i = 0; i < n; ++i) {
                const int x = pick(1500), y = pick(1500), w = 120 + pick(200), h = 60 + pick(220); // in this order
                s.node(QString("n%1").arg(i), x, y, w, h, pick(7) == 0);
            }
            const bool cycles = seed % 3 == 0;
            for (int k = 0, m = pick(2 * n); k < m; ++k) {
                int a = pick(n), b = pick(n);
                if (a == b || (!cycles && a > b))
                    std::swap(a, b);
                if (a == b)
                    continue;
                const int from = pick(60), to = pick(60);
                s.link(QString("n%1").arg(a), QString("n%1").arg(b), from, to);
            }
            if (seed % 4 == 0 && n > 4)
                s.frames.append({"f", QRectF(0, 0, 1700, 1700), {"n1", "n2", "n3"}});
            if (seed % 6 == 1)
                s.frames.append({"g", QRectF(pick(800), pick(800), 300, 200), {"gone"}});
            s.options.mirrored = seed % 5 == 0;
            s.options.gap = seed % 7 == 0 ? 40 : kGap;
            const Result first = s.run();
            QCOMPARE(first.moves, s.run().moves);
            QCOMPARE(first.frames, s.run().frames);
            const Scene t = s.after(first);
            // Overlaps among nodes that moved or stayed; a pinned node a mover cannot leave room beside is the one exception.
            for (int i = 0; i < t.nodes.size(); ++i)
                for (int j = i + 1; j < t.nodes.size(); ++j) {
                    const bool fixedBoth = (s.nodes[i].pinned || !first.moves.contains(s.nodes[i].id))
                                           && (s.nodes[j].pinned || !first.moves.contains(s.nodes[j].id));
                    if (!fixedBoth)
                        QVERIFY2(!overlap(t.nodes[i].rect, t.nodes[j].rect),
                                 qPrintable(QString("seed %1: %2 overlaps %3").arg(seed).arg(t.nodes[i].id, t.nodes[j].id)));
                }
            if (!cycles) {
                bool pinned = false;
                for (const Node &node : s.nodes)
                    pinned = pinned || node.pinned;
                if (!pinned)
                    for (const Link &l : t.links) {
                        const QRectF a = t.at(l.from), b = t.at(l.to);
                        const qreal room = t.options.mirrored ? a.left() - b.right() : b.left() - a.right();
                        QVERIFY2(room >= t.options.gap - 1, qPrintable(QString("seed %1: %2 feeds %3").arg(seed).arg(l.from, l.to)));
                    }
            }
            const Result again = t.run();
            QVERIFY2(again.moves.isEmpty(), qPrintable(QString("seed %1 moves again: %2 nodes").arg(seed).arg(again.moves.size())));
            QVERIFY2(again.frames.isEmpty(), qPrintable(QString("seed %1 moves a frame again").arg(seed)));
        }
    }
};

QTEST_GUILESS_MAIN(TestTidy)
#include "test_tidy.moc"
