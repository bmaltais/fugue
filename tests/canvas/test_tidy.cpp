// Tidy (#839), the pure layout: nodes with their real sizes, links, pinned and unselected nodes, Frames, a gap and a mirror
// in, positions out. No model and no window; the model's step (one undo, the setting) is in test_canvas_edits.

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
        nodes.append({id, QRectF(x, y, w, h), pinned, true});
    }
    void unselected(const QString &id, qreal x, qreal y, qreal w = 200, qreal h = 120) {
        nodes.append({id, QRectF(x, y, w, h), false, false});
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

    QSet<QString> held(const QRectF &frame) const {
        QSet<QString> in;
        for (const Node &n : nodes)
            if (frame.contains(n.rect.center()))
                in.insert(n.id);
        return in;
    }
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
        QVERIFY2(room >= std::max(scene.options.gap, kColumnGap) - 1, qPrintable(l.from + " feeds " + l.to + ", room " + QString::number(room)));
    }
}

// The bound on the work.
qint64 mostSteps(const Scene &s) {
    const qint64 size = s.nodes.size() + s.frames.size();
    return 40 * size * (size + s.links.size());
}

Scene randomScene(unsigned seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](int n) { return int(rng() % unsigned(n)); };
    Scene s;
    const int n = 2 + pick(seed % 10 == 0 ? 60 : 16), span = 600 + pick(2500);
    const int pins = seed % 2 ? 7 : 1000, strangers = seed % 3 ? 5 : 1000;
    for (int i = 0; i < n; ++i) {
        const qreal x = pick(span), y = pick(span);
        qreal w = 120 + pick(200), h = 60 + pick(220);
        if (seed % 8 == 0)
            w += 0.1 * pick(10), h += 0.1 * pick(10);
        s.node(QString("n%1").arg(i), x, y, w, h, pick(pins) == 0);
        s.nodes.last().selected = pick(strangers) != 0;
    }
    const bool cycles = seed % 5 == 0;
    for (int k = 0, m = pick(2 * n); k < m; ++k) {
        int a = pick(n), b = pick(n);
        if (!cycles && a > b)
            std::swap(a, b);
        const int from = pick(60), to = pick(60);
        if (a != b)
            s.link(QString("n%1").arg(a), QString("n%1").arg(b), from, to);
    }
    const int frames = seed % 4 == 3 ? 0 : pick(5);
    for (int f = 0; f < frames; ++f) {
        const int x = pick(span) - 100, y = pick(span) - 100, w = 200 + pick(span / 2), h = 150 + pick(span / 2);
        s.frames.append({QString("f%1").arg(f), QRectF(x, y, w, h)});
        if (pick(3) == 0) // one inside it
            s.frames.append({QString("g%1").arg(f), QRectF(x + w / 8.0, y + h / 8.0, w / 2.0, h / 2.0).toRect().toRectF()});
    }
    s.options.mirrored = seed % 5 == 1;
    s.options.gap = seed % 7 == 0 ? 40 : seed % 7 == 1 ? 120 : kGap;
    return s;
}

// What a tidied scene must keep, worked out from the two scenes alone; the first rule broken, or nothing.
QString rulesBroken(const Scene &s, const Result &r) {
    const Scene t = s.after(r);
    const int n = int(s.nodes.size());
    QHash<QString, int> index;
    QList<bool> fixed(n, true);
    for (int i = 0; i < n; ++i)
        index[s.nodes[i].id] = i;
    for (const Link &l : s.links) {
        const int a = index[l.from], b = index[l.to];
        if (s.nodes[a].selected && s.nodes[b].selected)
            fixed[a] = fixed[b] = false;
    }
    for (int i = 0; i < n; ++i) {
        fixed[i] = fixed[i] || s.nodes[i].pinned || !s.nodes[i].selected;
        if (fixed[i] && r.moves.contains(s.nodes[i].id))
            return s.nodes[i].id + " is fixed and moved";
    }
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j)
            if (overlap(t.nodes[i].rect, t.nodes[j].rect) && !overlap(s.nodes[i].rect, s.nodes[j].rect))
                return t.nodes[i].id + " came to overlap " + t.nodes[j].id;
    QList<QSet<QString>> held;
    for (int f = 0; f < s.frames.size(); ++f) {
        held.append(s.held(s.frames[f].rect));
        if (t.held(t.frames[f].rect) != held[f])
            return "frame " + s.frames[f].id + " does not hold what it held";
    }
    // Frames that cross keep what they hold where it is; a Frame with nothing fixed in it moves as one.
    for (int f = 0; f < held.size(); ++f)
        for (int g = 0; g < f; ++g)
            if (held[f].intersects(held[g]) && !held[f].contains(held[g]) && !held[g].contains(held[f]))
                for (const QString &id : held[f] | held[g]) {
                    fixed[index[id]] = true;
                    if (r.moves.contains(id))
                        return id + " is in two Frames that cross, and moved";
                }
    QList<bool> block(held.size());
    for (int f = 0; f < held.size(); ++f) {
        block[f] = !held[f].isEmpty();
        for (const QString &id : held[f])
            block[f] = block[f] && !fixed[index[id]];
        if (!block[f] && r.frames.contains(s.frames[f].id) && !held[f].isEmpty())
            return "frame " + s.frames[f].id + " has a fixed node and moved";
    }
    // The Frame that stays a node is in (-1 when none), and whether what moves in that one was laid out.
    QList<int> home(n, -1);
    QSet<int> laidOut;
    for (int i = 0; i < n; ++i)
        for (int f = 0; f < held.size(); ++f)
            if (!block[f] && held[f].contains(s.nodes[i].id) && (home[i] < 0 || held[f].size() < held[home[i]].size()))
                home[i] = f;
    for (int i = 0; i < n; ++i)
        if (r.moves.contains(s.nodes[i].id))
            laidOut.insert(home[i]);
    // Each level: the nodes of one block, less what is in a block in it, with those blocks as one; and the top (-1).
    for (int level = -1; level < held.size(); ++level) {
        if (level >= 0 && !block[level])
            continue;
        QList<int> unit(n, -1); // a node, or n + its block
        for (int i = 0; i < n; ++i) {
            const QString &id = s.nodes[i].id;
            if (level >= 0 && !held[level].contains(id))
                continue;
            unit[i] = i;
            for (int f = 0; f < held.size() && (level >= 0 || home[i] < 0); ++f)
                if (block[f] && held[f].contains(id) && (level < 0 || (held[level].contains(held[f]) && held[f] != held[level]))
                    && (unit[i] < n || held[f].size() > held[unit[i] - n].size()))
                    unit[i] = n + f;
        }
        const int units = n + int(held.size());
        QList<QSet<int>> reach(units);
        for (const Link &l : s.links) {
            const int a = unit[index[l.from]], b = unit[index[l.to]];
            if (a >= 0 && b >= 0 && a != b)
                reach[a].insert(b);
        }
        for (int k = 0; k < units; ++k)
            for (int a = 0; a < units; ++a)
                if (reach[a].contains(k))
                    reach[a] |= reach[k];
        bool cyclic = false;
        for (int u = 0; u < units; ++u)
            cyclic = cyclic || reach[u].contains(u);
        const auto box = [&](int u) {
            const QRectF q = u < n ? t.nodes[u].rect : t.frames[u - n].rect;
            return t.options.mirrored ? QRectF(-q.right(), q.top(), q.width(), q.height()) : q;
        };
        const auto free = [&](int i) { return unit[i] >= 0 && !fixed[i] && (level >= 0 || home[i] < 0); };
        // How far left each unit that moves can be, for what is fixed before it.
        QHash<int, qreal> least;
        for (int pass = 0; pass < n && !cyclic && level < 0; ++pass)
            for (const Link &l : s.links) {
                const int i = index[l.from], j = index[l.to], a = unit[i], b = unit[j];
                if (a == b || !free(j) || (free(i) && !least.contains(a)))
                    continue;
                const qreal lo = (free(i) ? least[a] : box(a).left()) + box(a).width();
                least[b] = std::max(least.value(b, lo), lo);
            }
        for (const Link &l : s.links) {
            const int i = index[l.from], j = index[l.to], a = unit[i], b = unit[j];
            if (a < 0 || b < 0 || a == b || reach[b].contains(a))
                continue;
            const QString name = l.from + " feeds " + l.to;
            const qreal room = box(b).left() - box(a).right();
            if (home[i] >= 0 && home[i] == home[j] && !laidOut.contains(home[i]))
                continue; // they did not fit, or were tidy already
            if (free(i) && free(j)) {
                if (room < (level < 0 ? -1 : kColumnGap - 1))
                    return name + QString(" and runs back, room %1").arg(room);
            } else if (level < 0 && home[i] == home[j] && home[i] >= 0 && !fixed[i] && !fixed[j]) {
                bool blocks = false; // they may make a way around of what is none
                for (int f = 0; f < held.size(); ++f)
                    blocks = blocks || (block[f] && held[home[i]].contains(held[f]));
                if (room < -1 && !blocks)
                    return name + QString(" in a Frame that stays, and runs back, room %1").arg(room);
            } else if (level < 0 && (free(i) || free(j)) && !cyclic) {
                // Only the way around is forced, when what is fixed before it leaves no room.
                const bool forced = free(i) && least.contains(a) && least[a] + box(a).width() > box(b).left() - 2;
                if (room < -1 && !forced)
                    return name + QString(" (one fixed) and runs back, room %1").arg(room);
            }
        }
    }
    return {};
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
        QVERIFY(t.at("a").right() + kColumnGap <= t.at("p").left());
        QVERIFY(t.at("b").left() >= t.at("p").right() + kColumnGap);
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
        s.frames.append({"f1", QRectF(100, 150, 300, 400)});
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
        s.frames.append({"other", QRectF(100, 0, 500, 600)});
        s.link("a", "b");
        const Result r = s.run();
        QVERIFY(r.frames.isEmpty());
        const Scene t = s.after(r);
        checkLayout(t);
        QVERIFY(!t.frames[0].rect.intersects(t.at("a")));
        QVERIFY(!t.frames[0].rect.intersects(t.at("b")));
        QVERIFY(t.run().moves.isEmpty());
    }

    // A Frame with a node that does not move stays as it is, whatever keeps the node: a pin, no link (a note), or not being
    // selected. Its other nodes are laid out inside it and no other node comes into it.
    void aFrameWithAFixedNodeStaysAndItsOthersAreLaidOutInIt_data() {
        QTest::addColumn<QString>("kind");
        for (const char *kind : {"pinned", "note", "unselected"})
            QTest::newRow(kind) << kind;
    }
    void aFrameWithAFixedNodeStaysAndItsOthersAreLaidOutInIt() {
        QFETCH(QString, kind);
        Scene s;
        s.node("x", 560, 600, 200, 100);
        s.node("y", 130, 400, 200, 100);
        s.node("z", 250, 700);
        if (kind == "unselected")
            s.unselected("k", 400, 200, 200, 100);
        else
            s.node("k", 400, 200, 200, 100, kind == "pinned");
        s.frames.append({"f", QRectF(100, 100, 700, 800)});
        s.link("x", "y");
        s.link("y", "z");
        if (kind != "note")
            s.link("k", "y");
        s.node("far", 2000, 0);
        s.link("z", "far");
        s.nodes[2].rect.moveTopLeft({900, 300}); // z is outside
        const Result r = s.run();
        QVERIFY(r.frames.isEmpty());
        QVERIFY(!r.moves.contains("k"));
        const Scene t = s.after(r);
        QCOMPARE(t.held(t.frames[0].rect), s.held(s.frames[0].rect));
        for (const char *id : {"x", "y"})
            QVERIFY(t.frames[0].rect.contains(t.at(id)));
        QVERIFY(t.at("x").right() < t.at("y").left());
        QVERIFY(!t.at("z").intersects(t.frames[0].rect));
        QVERIFY(t.at("z").left() >= t.at("y").right()); // and beside the Frame
        QVERIFY(t.run().moves.isEmpty());
    }

    // What does not fit in the room a Frame that stays has, stays.
    void nodesThatDoNotFitInAFrameThatStaysAreLeft() {
        Scene s;
        s.node("x", 120, 400, 200, 100);
        s.node("y", 130, 200, 200, 100, true);
        s.node("z", 700, 0);
        s.frames.append({"f", QRectF(100, 150, 300, 400)});
        s.link("x", "y");
        s.node("w", 150, 270, 200, 260); // over x
        s.link("w", "x");
        s.link("y", "z");
        const Result r = s.run();
        QVERIFY(!r.moves.contains("x") && !r.moves.contains("w"));
        const Scene t = s.after(r);
        QCOMPARE(t.held(t.frames[0].rect), s.held(s.frames[0].rect));
        QVERIFY(t.run().moves.isEmpty());
    }

    // Who is in a Frame is where the nodes are, not a list: a node dragged out is not pulled back, one dragged in comes along.
    void aNodeDraggedOutOfAFrameIsNotInIt() {
        Scene s;
        s.node("a", 120, 160);
        s.node("b", 130, 400);
        s.node("out", 1200, 900); // once in it
        s.frames.append({"f", QRectF(100, 100, 260, 500)});
        s.link("a", "b");
        s.link("b", "out");
        const Scene t = s.after(s.run());
        checkLayout(t);
        QCOMPARE(t.held(t.frames[0].rect), QSet<QString>({"a", "b"}));
    }

    // The nodes that are not selected are in the way, pinned or not, even when nothing links them.
    void unselectedNodesAreInTheWay() {
        Scene s;
        s.node("a", 0, 0);
        s.node("b", 50, 400);
        s.unselected("wall", 250, -300, 300, 800); // where b would go
        s.unselected("pin", 250, 520, 300, 100);
        s.nodes.last().pinned = true;
        s.link("a", "b");
        const Result r = s.run();
        QVERIFY(!r.moves.contains("wall") && !r.moves.contains("pin"));
        const Scene t = s.after(r);
        checkLayout(t);
        QVERIFY(t.run().moves.isEmpty());
    }

    // One set of links among unselected nodes: what feeds a moved node is left of it, without being what it follows.
    void aWireFromAnUnselectedNodeStillRunsForward() {
        Scene s;
        s.unselected("feed", 900, 0);
        s.node("a", 0, 0);
        s.node("b", 300, 0);
        s.link("feed", "a");
        s.link("a", "b");
        const Scene t = s.after(s.run());
        checkLayout(t);
        s.unselected("read", 5000, 2000);
        s.link("b", "read");
        s.nodes[1].rect.moveTopLeft({2000, 700});
        s.nodes[2].rect.moveTopLeft({2000, 700});
        const Scene u = s.after(s.run());
        checkLayout(u);
        QCOMPARE(u.at("b").top(), u.at("a").top());
        QVERIFY(std::abs(u.at("a").top() - 700) <= 400); // it stays about where it was
    }

    // A Frame in a Frame: both keep exactly what they hold, the inner one inside the outer.
    void nestedFramesKeepWhatTheyHold() {
        Scene s;
        s.node("a", 600, 600);
        s.node("b", 620, 500);
        s.node("c", 200, 200);
        s.node("d", 2000, 0);
        s.link("a", "b");
        s.link("b", "c");
        s.link("c", "d");
        s.frames.append({"in", QRectF(580, 440, 300, 400)});
        s.frames.append({"out", QRectF(100, 100, 1000, 900)});
        const Scene t = s.after(s.run());
        checkLayout(t);
        QCOMPARE(t.held(t.frames[0].rect), QSet<QString>({"a", "b"}));
        QCOMPARE(t.held(t.frames[1].rect), QSet<QString>({"a", "b", "c"}));
        QVERIFY(t.frames[1].rect.contains(t.frames[0].rect));
        QVERIFY(t.run().frames.isEmpty());
    }

    // Two Frames that lie over one another with no node in both come apart; with a node in both they stay, with what they hold.
    void overlappingFramesKeepWhatTheyHold() {
        Scene s;
        s.node("a", 0, 0);
        s.node("b", 350, 300);
        s.node("c", 900, 0);
        s.frames.append({"f", QRectF(-50, -50, 400, 400)});
        s.frames.append({"g", QRectF(300, 200, 400, 400)});
        s.link("a", "b");
        s.link("b", "c");
        Scene t = s.after(s.run());
        checkLayout(t);
        QVERIFY(!t.frames[0].rect.intersects(t.frames[1].rect));
        QCOMPARE(t.held(t.frames[0].rect), QSet<QString>({"a"}));
        QCOMPARE(t.held(t.frames[1].rect), QSet<QString>({"b"}));

        s.node("both", 290, 210, 80, 60);
        s.link("both", "a");
        const Result r = s.run();
        QVERIFY(r.frames.isEmpty());
        for (const char *id : {"a", "b", "both"})
            QVERIFY(!r.moves.contains(id));
        t = s.after(r);
        for (int f = 0; f < 2; ++f)
            QCOMPARE(t.held(t.frames[f].rect), s.held(s.frames[f].rect));
    }

    // The rows take the gap as it is; the columns no less than kColumnGap, which is what wires need to be read.
    void theGapIsWhatTheCallerSets() {
        for (const qreal gap : {24.0, 60.0, 150.0}) {
            Scene s;
            s.node("a", 0, 0);
            s.node("b", 0, 0);
            s.node("c", 0, 0);
            s.link("a", "c", 60, 60);
            s.link("b", "c", 60, 60);
            s.options.gap = gap;
            const Scene t = s.after(s.run());
            QCOMPARE(t.at("c").left() - t.at("a").right(), std::max(gap, 96.0));
            QCOMPARE(std::abs(t.at("b").top() - t.at("a").top()) - 120, gap);
        }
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
        QCOMPARE(t.at("b").topLeft(), s.at("b").topLeft()); // the one with the most wires stays put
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

    // Random graphs with everything in them: pinned and unselected nodes, notes, Frames (nested, crossing, empty), cycles, both
    // directions, several gaps. Nothing overlaps that did not, nothing fixed moves, every Frame holds exactly the nodes it held,
    // every wire that can run forward does, the order of the input does not matter, and tidying again changes nothing.
    void randomGraphsKeepTheRules() {
        const char *more = std::getenv("FUGUE_TIDY_SEEDS");
        const unsigned seeds = more ? unsigned(std::atoi(more)) : 2000;
        for (unsigned seed = 1; seed <= seeds; ++seed) {
            const Scene s = randomScene(seed);
            const Result first = s.run();
            const QString wrong = rulesBroken(s, first);
            QVERIFY2(wrong.isEmpty(), qPrintable(QString("seed %1: %2").arg(seed).arg(wrong)));
            QVERIFY2(first.steps <= mostSteps(s), qPrintable(QString("seed %1: %2 steps").arg(seed).arg(first.steps)));
            Scene shuffled = s;
            std::mt19937 rng(seed);
            std::shuffle(shuffled.nodes.begin(), shuffled.nodes.end(), rng);
            std::shuffle(shuffled.links.begin(), shuffled.links.end(), rng);
            std::shuffle(shuffled.frames.begin(), shuffled.frames.end(), rng);
            const Result other = shuffled.run();
            QCOMPARE(other.moves, first.moves);
            QCOMPARE(other.frames, first.frames);
            const Result again = s.after(first).run();
            QVERIFY2(again.moves.isEmpty() && again.frames.isEmpty(),
                     qPrintable(QString("seed %1 changes again: %2 nodes, %3 frames").arg(seed).arg(again.moves.size()).arg(again.frames.size())));
        }
    }

    // The work has a hard bound: so many steps per node, wire and Frame, whatever the graph. Counted, not timed.
    void theWorkIsBounded_data() {
        QTest::addColumn<QString>("shape");
        for (const char *shape : {"chain", "ladder", "dense", "random", "loose pairs", "cycles", "pinned", "heap", "frames", "full frames", "nested", "nested, staying", "cluttered"})
            QTest::newRow(shape) << shape;
    }
    void theWorkIsBounded() {
        QFETCH(QString, shape);
        for (const int n : {20, 100, 300}) {
            std::mt19937 rng(7);
            const auto pick = [&](int m) { return int(rng() % unsigned(m)); };
            Scene s;
            const auto id = [](int i) { return QString("n%1").arg(i); };
            const auto wire = [&](int a, int b) {
                if (a != b)
                    s.link(id(a), id(b), pick(100), pick(100));
            };
            for (int i = 0; i < n; ++i) {
                const int span = shape == "heap" ? 1 : 3000, x = pick(span), y = pick(span), w = 120 + pick(200), h = 60 + pick(220);
                s.node(id(i), x, y, w, h, shape == "pinned" && i % 3 == 0);
                s.nodes.last().selected = shape != "cluttered" || i % 2 == 0;
            }
            for (int i = 0; i < n; ++i) {
                if (shape == "chain")
                    wire(i, (i + 1) % n);
                else if (shape == "ladder" && i + 3 < n)
                    wire(i, i + 2), wire(i, i + 3);
                else if ((shape == "loose pairs" || shape == "heap") && i % 2 == 0)
                    wire(i, (i + 1) % n);
                else if (shape == "dense")
                    for (int k = 0; k < 10; ++k)
                        wire(std::min(i, (i * 7 + k * 13) % n), std::max(i, (i * 7 + k * 13) % n));
                else if (shape == "cycles")
                    wire(pick(n), pick(n)), wire(pick(n), pick(n));
                else if (shape != "chain" && shape != "ladder" && shape != "loose pairs" && shape != "heap")
                    wire(pick(i + 1), i), wire(pick(i + 1), i);
            }
            if (shape.startsWith("nested")) // more Frames than nodes
                for (int f = 0; f < 2 * n; ++f)
                    s.frames.append({QString("f%1").arg(f), QRectF(0, 0, 3300, 3300).adjusted(f, f, -f, -f)});
            if (shape == "nested, staying")
                s.node("note", 1600, 1600);
            else if (shape.contains("frames"))
                for (int f = 0; f < n / 5; ++f) {
                    const int x = pick(3000), y = pick(3000);
                    const int side = shape == "frames" ? 300 + pick(900) : 150 + pick(200);
                    s.frames.append({QString("f%1").arg(f), QRectF(x, y, side, side)});
                }
            if (shape == "full frames")
                for (int i = 0; i < n; i += 2)
                    s.nodes[i].pinned = true;
            const Result r = s.run();
            const qint64 bound = mostSteps(s);
            QVERIFY(r.steps > 0);
            QVERIFY2(r.steps <= bound, qPrintable(QString("%1 nodes: %2 steps, the bound is %3").arg(n).arg(r.steps).arg(bound)));
            if (qEnvironmentVariableIsSet("FUGUE_TIDY_TIMES")) {
                QElapsedTimer timer;
                timer.start();
                for (int k = 0; k < 10; ++k)
                    s.run();
                qInfo("%s, %d nodes: %lld steps, the bound is %lld, %.1f ms", qPrintable(shape), n, r.steps, bound, double(timer.nsecsElapsed()) / 1e7);
            }
        }
    }
};

QTEST_GUILESS_MAIN(TestTidy)
#include "test_tidy.moc"
