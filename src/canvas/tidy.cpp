#include "canvas/tidy.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <vector>

namespace fugue::tidy {

namespace {

constexpr qreal kMinPad = 8;  // the room a Frame keeps around its nodes at least
constexpr int kMaxRounds = 40; // times a column order is revised: it settles in a few, the cap is for the odd ring
constexpr int kPasses = 120;    // times the whole layout is run again from its own answer, at most
constexpr int kSweeps = 30;    // down and up passes that set the heights of one order

// What is laid out: a node, or a Frame's block of nodes. x, y: where it is now (top left).
struct Unit {
    QString key;
    qreal w = 0, h = 0;
    bool fixed = false;
    qreal x = 0, y = 0;
};

// A wire between two units; the offsets are the port rows' heights below each unit's top.
struct Edge {
    int a = 0, b = 0;
    qreal aDy = 0, bDy = 0;
};

qreal whole(qreal v) { return std::round(v); }

bool before(const Unit &p, const Unit &q) {
    if (p.x != q.x)
        return p.x < q.x;
    if (p.y != q.y)
        return p.y < q.y;
    return p.key < q.key;
}

// The top left of every unit. Fixed units keep theirs. Columns by longest path from the first
// step, ordered by sweeping each column towards the middle of what it is wired to.
class Placer {
public:
    Placer(std::vector<Unit> units, std::vector<Edge> edges, qreal gap)
        : m_units(std::move(units)), m_edges(std::move(edges)), m_gap(gap) {}

    std::vector<QPointF> run() {
        const int n = int(m_units.size());
        m_x.assign(n, 0);
        m_y.assign(n, 0);
        for (int i = 0; i < n; ++i) {
            m_x[i] = m_units[i].x;
            m_y[i] = m_units[i].y;
        }
        keepAcyclic();
        rank();
        placeColumns();
        orderColumns();
        std::vector<QPointF> out;
        for (int i = 0; i < n; ++i)
            out.emplace_back(m_x[i], m_y[i]);
        return out;
    }

private:
    std::vector<Unit> m_units;
    std::vector<Edge> m_edges;
    qreal m_gap;
    std::vector<qreal> m_x, m_y;
    std::vector<std::vector<int>> m_sets; // connected sets that float: wired to nothing fixed
    std::vector<int> m_anchors;           // per set, the unit that keeps its height
    std::vector<bool> m_kept;           // per edge: not a back edge
    std::vector<std::vector<int>> m_in, m_out; // kept edges by unit
    std::vector<int> m_rank;
    std::map<int, std::vector<int>> m_columns; // rank to its movable units, top to bottom

    bool fixed(int i) const { return m_units[size_t(i)].fixed; }

    // Depth first from the units in reading order; a wire into a unit still being visited closes a
    // cycle and is left out. Also gives the reverse postorder the ranks are made in.
    void keepAcyclic() {
        const int n = int(m_units.size());
        std::vector<int> start(n);
        for (int i = 0; i < n; ++i)
            start[i] = i;
        std::sort(start.begin(), start.end(), [&](int p, int q) { return before(m_units[p], m_units[q]); });
        std::vector<std::vector<int>> out(n);
        for (int e = 0; e < int(m_edges.size()); ++e)
            out[m_edges[e].a].push_back(e);
        for (auto &list : out)
            std::sort(list.begin(), list.end(), [&](int p, int q) {
                const int b1 = m_edges[p].b, b2 = m_edges[q].b;
                return b1 != b2 ? before(m_units[b1], m_units[b2]) : p < q;
            });
        m_kept.assign(m_edges.size(), true);
        std::vector<int> state(n, 0); // 0 new, 1 on the path, 2 done
        m_order.clear();
        for (int root : start) {
            if (state[root])
                continue;
            std::vector<std::pair<int, size_t>> path{{root, 0}};
            state[root] = 1;
            while (!path.empty()) {
                auto &[u, next] = path.back();
                if (next == out[u].size()) {
                    state[u] = 2;
                    m_order.push_back(u);
                    path.pop_back();
                    continue;
                }
                const int e = out[u][next++];
                const int v = m_edges[e].b;
                if (state[v] == 1) {
                    m_kept[e] = false;
                } else if (state[v] == 0) {
                    state[v] = 1;
                    path.emplace_back(v, 0);
                }
            }
        }
        std::reverse(m_order.begin(), m_order.end());
        m_in.assign(n, {});
        m_out.assign(n, {});
        for (int e = 0; e < int(m_edges.size()); ++e)
            if (m_kept[e]) {
                m_out[m_edges[e].a].push_back(e);
                m_in[m_edges[e].b].push_back(e);
            }
    }
    std::vector<int> m_order; // the units, every kept wire running forward

    void rank() {
        m_rank.assign(m_units.size(), 0);
        for (int u : m_order)
            for (int e : m_out[u])
                m_rank[m_edges[e].b] = std::max(m_rank[m_edges[e].b], m_rank[u] + 1);
        // A first step with nothing before it sits next to what reads it, not at the far left.
        for (int u : m_order)
            if (m_in[u].empty() && !m_out[u].empty() && !fixed(u)) {
                int next = std::numeric_limits<int>::max();
                for (int e : m_out[u])
                    next = std::min(next, m_rank[m_edges[e].b]);
                m_rank[u] = next - 1;
            }
        m_columns.clear();
        for (int u : m_order)
            if (!fixed(u))
                m_columns[m_rank[u]].push_back(u);
        for (auto &[r, list] : m_columns)
            std::sort(list.begin(), list.end(), [&](int p, int q) {
                const Unit &a = m_units[p], &b = m_units[q];
                return a.y != b.y ? a.y < b.y : (a.x != b.x ? a.x < b.x : a.key < b.key);
            });
    }

    // Each column's left edge: past the one before it, and past the pinned nodes that feed it. When a
    // pinned node reads from a column, the whole layout moves left until the column fits before it.
    void placeColumns() {
        if (m_columns.empty())
            return;
        qreal x0 = std::numeric_limits<qreal>::max();
        for (const auto &[r, list] : m_columns)
            for (int u : list)
                x0 = std::min(x0, m_units[u].x);
        std::map<int, qreal> left;
        std::set<int> free; // the columns that follow x0: none before them was held by a fixed node
        for (int pass = 0; pass < 8; ++pass) {
            left.clear();
            free.clear();
            bool follows = true;
            qreal cursor = x0;
            for (const auto &[r, list] : m_columns) {
                qreal x = cursor, width = 0;
                for (int u : list) {
                    width = std::max(width, m_units[u].w);
                    for (int e : m_in[u])
                        if (fixed(m_edges[e].a)) {
                            const Unit &p = m_units[m_edges[e].a];
                            x = std::max(x, p.x + p.w + m_gap);
                        }
                }
                x = std::ceil(x);
                follows = follows && x <= std::ceil(cursor);
                if (follows)
                    free.insert(r);
                left[r] = x;
                cursor = std::ceil(x + width + m_gap);
            }
            // A pinned node that reads from a column needs the column before it: the layout moves left.
            qreal deficit = 0;
            for (const auto &[r, list] : m_columns)
                if (free.count(r))
                    for (int u : list)
                        for (int e : m_out[u])
                            if (fixed(m_edges[e].b))
                                deficit = std::max(deficit, left[r] + m_units[u].w + m_gap - m_units[m_edges[e].b].x);
            if (deficit <= 0)
                break;
            x0 -= std::ceil(deficit);
        }
        for (const auto &[r, list] : m_columns)
            for (int u : list)
                m_x[u] = left[r];
    }

    // Top to bottom without overlap, as near as it can to the heights wanted: the order is the order of
    // the wishes; neighbours that would collide share the middle of their wishes (the least squares
    // answer, found by merging blocks), so a pair that both want the same height sit either side of it
    // and a column does not drift down on every sweep. A fixed node in the way is stepped over.
    void pack(const std::vector<int> &column, const std::vector<qreal> &want, bool snap = false) {
        struct Block {
            qreal sum; // of the wishes less each node's distance from the block's first
            int count;
        };
        std::vector<qreal> offset(column.size());
        qreal run = 0;
        for (size_t k = 0; k < column.size(); ++k) {
            offset[k] = run;
            run += m_units[size_t(column[k])].h + m_gap;
        }
        std::vector<Block> blocks;
        for (size_t k = 0; k < column.size(); ++k) {
            blocks.push_back({want[size_t(column[k])] - offset[k], 1});
            while (blocks.size() > 1) {
                const Block &top = blocks.back(), &below = blocks[blocks.size() - 2];
                if (below.sum / below.count <= top.sum / top.count)
                    break;
                Block merged{below.sum + top.sum, below.count + top.count};
                blocks.pop_back();
                blocks.back() = merged;
            }
        }
        qreal floor = std::numeric_limits<qreal>::lowest();
        size_t at = 0;
        for (size_t b = 0; b < blocks.size(); ++b) {
            const qreal base = blocks[b].sum / blocks[b].count;
            for (int k = 0; k < blocks[b].count; ++k, ++at) {
                const int u = column[at];
                qreal y = std::max(snap ? whole(base + offset[at]) : base + offset[at], floor);
                for (bool moved = true; moved;) {
                    moved = false;
                    for (int f = 0; f < int(m_units.size()); ++f) {
                        if (!fixed(f))
                            continue;
                        const Unit &o = m_units[size_t(f)];
                        const bool across = m_x[u] < o.x + o.w + m_gap && o.x < m_x[u] + m_units[size_t(u)].w + m_gap;
                        if (across && y < o.y + o.h + m_gap && o.y < y + m_units[size_t(u)].h + m_gap) {
                            y = std::ceil(o.y + o.h + m_gap); // whole, so the node stays on the grid
                            moved = true;
                        }
                    }
                }
                m_y[u] = y;
                floor = snap ? std::ceil(y + m_units[size_t(u)].h + m_gap) : y + m_units[size_t(u)].h + m_gap;
            }
        }
    }

    // The height a unit's top wants so its wires, in and out, run level: the mean over them.
    qreal wanted(int u) const {
        const size_t count = m_in[u].size() + m_out[u].size();
        if (count == 0)
            return m_y[u];
        qreal sum = 0;
        for (int e : m_in[u])
            sum += m_y[m_edges[e].a] + m_edges[e].aDy - m_edges[e].bDy;
        for (int e : m_out[u])
            sum += m_y[m_edges[e].b] + m_edges[e].bDy - m_edges[e].aDy;
        return sum / qreal(count);
    }

    // The heights of a column order: from where the nodes are, swept down and up a fixed number of
    // times. A layout that already is one (its own answer) is left as it is.
    void heights() {
        std::vector<qreal> want(m_units.size());
        for (size_t i = 0; i < m_units.size(); ++i)
            m_y[i] = m_units[i].y;
        for (int round = 0; round < kSweeps; ++round) {
            for (auto it = m_columns.begin(); it != m_columns.end(); ++it) {
                for (int u : it->second)
                    want[u] = wanted(u);
                pack(it->second, want);
            }
            for (auto it = m_columns.rbegin(); it != m_columns.rend(); ++it) {
                for (int u : it->second)
                    want[u] = wanted(u);
                pack(it->second, want);
            }
        }
        // The wishes fix the heights of a connected set only relative to each other: its first node, by
        // name, keeps its height and the rest is laid out around it (the same node on every run). A set
        // wired to a fixed node is held by it already.
        for (size_t c = 0; c < m_anchors.size(); ++c) {
            const qreal shift = m_units[size_t(m_anchors[c])].y - m_y[size_t(m_anchors[c])];
            for (int u : m_sets[c])
                m_y[u] += shift;
        }
    }

    // Each column in the order its nodes' wires want: by the mean height they ask for, from all sides.
    bool reorder() {
        bool changed = false;
        std::vector<qreal> want(m_units.size());
        for (auto &[r, list] : m_columns) {
            for (int u : list)
                want[u] = wanted(u);
            const std::vector<int> was = list;
            std::stable_sort(list.begin(), list.end(), [&](int p, int q) { return want[p] < want[q]; });
            changed = changed || list != was;
        }
        return changed;
    }

    // The connected sets of the units that move, each with the unit that keeps its height.
    void findSets() {
        const int n = int(m_units.size());
        std::vector<int> parent(n);
        for (int i = 0; i < n; ++i)
            parent[i] = i;
        const auto find = [&](int i) {
            while (parent[i] != i)
                i = parent[i] = parent[parent[i]];
            return i;
        };
        std::vector<bool> held(n, false);
        for (const Edge &e : m_edges) {
            if (fixed(e.a) != fixed(e.b))
                held[fixed(e.a) ? e.b : e.a] = true;
            else if (!fixed(e.a))
                parent[find(e.a)] = find(e.b);
        }
        std::map<int, std::vector<int>> sets;
        for (const auto &[r, list] : m_columns)
            for (int u : list)
                sets[find(u)].push_back(u);
        m_sets.clear();
        m_anchors.clear();
        for (auto &[root, list] : sets) {
            const bool free = std::none_of(list.begin(), list.end(), [&](int u) { return held[u]; });
            if (!free)
                continue;
            int first = list.front();
            for (int u : list)
                if (m_units[size_t(u)].key < m_units[size_t(first)].key)
                    first = u;
            m_sets.push_back(list);
            m_anchors.push_back(first);
        }
    }

    void orderColumns() {
        findSets();
        // Until the order stops changing. A ring of wishes that never settles is cut off at the cap.
        bool settled = false;
        for (int round = 0; round < kMaxRounds && !settled; ++round) {
            heights();
            settled = !reorder();
        }
        if (!settled)
            heights(); // the heights of the order the cap left
        snap();
    }

    // Whole numbers, as positions are saved, still with the gap between neighbours.
    void snap() {
        std::vector<qreal> want(m_units.size());
        for (auto &[r, list] : m_columns) {
            for (int u : list)
                want[u] = m_y[u];
            pack(list, want, true);
        }
    }
};

struct Bounds {
    QRectF rect;
    bool any = false;
    void add(const QRectF &r) {
        rect = any ? rect.united(r) : r;
        any = true;
    }
};

QRectF mirroredRect(const QRectF &r) { return QRectF(-r.right(), r.top(), r.width(), r.height()); }

// How much room a Frame keeps around what it holds: what it had, and at least kMinPad.
struct Padding {
    qreal left = kMinPad, top = kMinPad, right = kMinPad, bottom = kMinPad;
    QRectF grow(const QRectF &inner) const { return inner.adjusted(-left, -top, right, bottom); }
};

Padding paddingOf(const QRectF &frame, const QRectF &held, qreal most) {
    const auto room = [most](qreal had) { return std::clamp(had, kMinPad, std::max(kMinPad, most)); };
    return {room(held.left() - frame.left()), room(held.top() - frame.top()), room(frame.right() - held.right()),
            room(frame.bottom() - held.bottom())};
}

} // namespace

namespace {

// One pass of the layout, from where the nodes are.
Result tidyOnce(const QList<Node> &input, const QList<Link> &inputLinks, const QList<Frame> &inputFrames,
                const Options &options) {
    Result result;
    const qreal gap = std::max<qreal>(0, options.gap);
    const bool mirrored = options.mirrored;

    // Work left to right: a right-to-left layout is the mirror image, turned back at the end.
    std::vector<Node> nodes;
    std::map<QString, int> index;
    for (const Node &node : input) {
        if (index.count(node.id) || node.rect.isNull())
            continue;
        index[node.id] = int(nodes.size());
        nodes.push_back({node.id, mirrored ? mirroredRect(node.rect) : node.rect, node.pinned});
    }
    std::vector<Frame> frames;
    for (const Frame &frame : inputFrames)
        frames.push_back({frame.id, mirrored ? mirroredRect(frame.rect) : frame.rect, frame.nodes});

    struct Wire {
        int from, to;
        qreal fromDy, toDy;
    };
    std::vector<Wire> wires;
    std::vector<bool> linked(nodes.size(), false);
    for (const Link &link : inputLinks) {
        const auto a = index.find(link.from), b = index.find(link.to);
        if (a == index.end() || b == index.end() || a->second == b->second)
            continue;
        const QRectF &ra = nodes[size_t(a->second)].rect, &rb = nodes[size_t(b->second)].rect;
        wires.push_back({a->second, b->second, link.fromDy < 0 ? ra.height() / 2 : link.fromDy,
                         link.toDy < 0 ? rb.height() / 2 : link.toDy});
        linked[size_t(a->second)] = linked[size_t(b->second)] = true;
    }
    const int count = int(nodes.size());
    // A pinned node, or one with nothing linked to it in the selection, stays.
    std::vector<bool> fixed(count);
    bool anyMoves = false;
    for (int i = 0; i < count; ++i) {
        fixed[i] = nodes[size_t(i)].pinned || !linked[size_t(i)];
        anyMoves = anyMoves || !fixed[i];
    }
    if (!anyMoves)
        return result;

    // Which Frame holds each node: the smallest that lists it or has its middle inside.
    const auto area = [](const QRectF &r) { return r.width() * r.height(); };
    std::vector<int> holder(count, -1);
    for (int i = 0; i < count; ++i)
        for (int f = 0; f < int(frames.size()); ++f) {
            const Frame &frame = frames[size_t(f)];
            const bool holds = frame.nodes.contains(nodes[size_t(i)].id) || frame.rect.contains(nodes[size_t(i)].rect.center());
            if (!holds)
                continue;
            if (holder[i] < 0 || area(frame.rect) < area(frames[size_t(holder[i])].rect)
                || (area(frame.rect) == area(frames[size_t(holder[i])].rect) && frame.id < frames[size_t(holder[i])].id))
                holder[i] = f;
        }
    // A Frame with another Frame inside it is only grown to hold it. A leaf Frame whose nodes all
    // move is one block: laid out inside, then placed as a whole, so its nodes stay in it.
    const int frameCount = int(frames.size());
    std::vector<bool> leaf(frameCount, true);
    for (int f = 0; f < frameCount; ++f)
        for (int g = 0; g < frameCount; ++g)
            if (f != g && frames[size_t(f)].rect.contains(frames[size_t(g)].rect)
                && !(frames[size_t(f)].rect == frames[size_t(g)].rect && f < g))
                leaf[size_t(f)] = false;
    std::vector<Padding> padding(frameCount);
    std::vector<std::vector<int>> members(frameCount);
    for (int i = 0; i < count; ++i)
        if (holder[i] >= 0)
            members[size_t(holder[i])].push_back(i);
    std::vector<bool> block(frameCount, false);
    for (int f = 0; f < frameCount; ++f) {
        if (!leaf[size_t(f)] || members[size_t(f)].empty())
            continue;
        Bounds held;
        bool allMove = true;
        for (int i : members[size_t(f)]) {
            held.add(nodes[size_t(i)].rect);
            allMove = allMove && !fixed[i];
        }
        padding[size_t(f)] = paddingOf(frames[size_t(f)].rect, held.rect, options.maxPadding);
        block[size_t(f)] = allMove;
    }

    // The units: a block per Frame that moves as one, else a unit per node.
    std::vector<Unit> units;
    std::vector<int> unitOf(count, -1);
    std::vector<QPointF> offset(count); // a block member's place in its block
    for (int f = 0; f < frameCount; ++f) {
        if (!block[size_t(f)])
            continue;
        // Inside the block the members are laid out the same way, from the corner of their own bounds.
        std::vector<int> inner;
        for (int i : members[size_t(f)])
            inner.push_back(i);
        Bounds held;
        for (int i : inner)
            held.add(nodes[size_t(i)].rect);
        std::vector<Unit> innerUnits;
        std::map<int, int> innerIndex;
        for (int i : inner) {
            const QRectF &r = nodes[size_t(i)].rect;
            innerIndex[i] = int(innerUnits.size());
            innerUnits.push_back({nodes[size_t(i)].id, r.width(), r.height(), false, r.x() - held.rect.x(), r.y() - held.rect.y()});
        }
        std::vector<Edge> innerEdges;
        for (const Wire &w : wires)
            if (innerIndex.count(w.from) && innerIndex.count(w.to))
                innerEdges.push_back({innerIndex[w.from], innerIndex[w.to], std::round(w.fromDy), std::round(w.toDy)});
        const std::vector<QPointF> at = Placer(innerUnits, innerEdges, gap).run();
        QRectF used;
        for (size_t k = 0; k < at.size(); ++k) {
            const QRectF r(at[k], QSizeF(innerUnits[k].w, innerUnits[k].h));
            used = k == 0 ? r : used.united(r);
        }
        const Padding &pad = padding[size_t(f)];
        const QRectF whole = pad.grow(QRectF(QPointF(0, 0), used.size()));
        Unit unit;
        unit.key = frames[size_t(f)].id;
        unit.w = whole.width();
        unit.h = whole.height();
        unit.x = frames[size_t(f)].rect.x();
        unit.y = frames[size_t(f)].rect.y();
        for (size_t k = 0; k < inner.size(); ++k) {
            unitOf[size_t(inner[k])] = int(units.size());
            offset[size_t(inner[k])] = at[k] - used.topLeft() + QPointF(pad.left, pad.top);
        }
        units.push_back(unit);
    }
    for (int i = 0; i < count; ++i) {
        if (unitOf[size_t(i)] >= 0)
            continue;
        const Node &node = nodes[size_t(i)];
        unitOf[size_t(i)] = int(units.size());
        units.push_back({node.id, node.rect.width(), node.rect.height(), bool(fixed[size_t(i)]), node.rect.x(), node.rect.y()});
    }
    // A Frame with none of the selected nodes in it stays as it is: what moves keeps clear of it, so a node
    // never lands in a Frame it is not part of.
    for (int f = 0; f < frameCount; ++f)
        if (leaf[size_t(f)] && members[size_t(f)].empty()) {
            const QRectF &r = frames[size_t(f)].rect;
            units.push_back({frames[size_t(f)].id, r.width(), r.height(), true, r.x(), r.y()});
        }
    // Wires between the same two units (a list input fed twice by one node) count once, at the mean of
    // their rows: two wishes for one pair that disagree only make the sweeps go round.
    std::map<std::pair<int, int>, std::vector<Edge>> pairs;
    for (const Wire &w : wires) {
        const int a = unitOf[size_t(w.from)], b = unitOf[size_t(w.to)];
        if (a != b)
            pairs[{a, b}].push_back({a, b, w.fromDy + offset[size_t(w.from)].y(), w.toDy + offset[size_t(w.to)].y()});
    }
    std::vector<Edge> edges;
    for (const auto &[ends, list] : pairs) {
        Edge mean{ends.first, ends.second, 0, 0};
        for (const Edge &e : list) {
            mean.aDy += e.aDy / qreal(list.size());
            mean.bDy += e.bDy / qreal(list.size());
        }
        mean.aDy = std::round(mean.aDy);
        mean.bDy = std::round(mean.bDy);
        edges.push_back(mean);
    }
    const std::vector<QPointF> placed = Placer(units, edges, gap).run();

    // Back to nodes, and to the mirror when it is one.
    std::vector<QRectF> now(count);
    for (int i = 0; i < count; ++i) {
        const QRectF &was = nodes[size_t(i)].rect;
        const int unit = unitOf[size_t(i)];
        now[size_t(i)] = units[size_t(unit)].fixed ? was : QRectF(placed[size_t(unit)] + offset[size_t(i)], was.size());
    }
    const auto back = [&](const QRectF &r) { return mirrored ? mirroredRect(r) : r; };
    for (int i = 0; i < count; ++i) {
        const QPointF to = back(now[size_t(i)]).topLeft();
        const QPointF was = back(nodes[size_t(i)].rect).topLeft();
        if (!nodes[size_t(i)].pinned && (whole(to.x()) != whole(was.x()) || whole(to.y()) != whole(was.y())))
            result.moves.insert(nodes[size_t(i)].id, QPointF(whole(to.x()), whole(to.y())));
    }

    // Frames: rebuilt around their nodes (and the Frames inside them), smallest first, with the room they had.
    std::vector<int> order(frameCount);
    for (int f = 0; f < frameCount; ++f)
        order[size_t(f)] = f;
    std::stable_sort(order.begin(), order.end(), [&](int p, int q) { return area(frames[size_t(p)].rect) < area(frames[size_t(q)].rect); });
    std::vector<QRectF> frameNow(frameCount);
    std::vector<bool> changed(frameCount, false);
    for (int f = 0; f < frameCount; ++f)
        frameNow[size_t(f)] = frames[size_t(f)].rect;
    for (int f : order) {
        Bounds oldHeld, newHeld;
        for (int i : members[size_t(f)]) {
            oldHeld.add(nodes[size_t(i)].rect);
            newHeld.add(now[size_t(i)]);
        }
        bool touched = !members[size_t(f)].empty();
        for (int g = 0; g < frameCount; ++g)
            if (g != f && !leaf[size_t(f)] && frames[size_t(f)].rect.contains(frames[size_t(g)].rect)
                && !(frames[size_t(f)].rect == frames[size_t(g)].rect && f < g) && changed[size_t(g)]) {
                // Only the nearest outer Frame of g holds it, but any outer one must still hold it.
                oldHeld.add(frames[size_t(g)].rect);
                newHeld.add(frameNow[size_t(g)]);
                touched = true;
            }
        if (!touched || !oldHeld.any)
            continue;
        const QRectF grown = paddingOf(frames[size_t(f)].rect, oldHeld.rect, options.maxPadding).grow(newHeld.rect);
        const QRectF rect(std::floor(grown.left()), std::floor(grown.top()), std::ceil(grown.width()), std::ceil(grown.height()));
        frameNow[size_t(f)] = rect;
        if (rect != frames[size_t(f)].rect) {
            changed[size_t(f)] = true;
            const QRectF out = back(rect);
            result.frames.insert(frames[size_t(f)].id, QRectF(whole(out.x()), whole(out.y()), whole(out.width()), whole(out.height())));
        }
    }
    return result;
}

} // namespace

Result tidy(const QList<Node> &nodes, const QList<Link> &links, const QList<Frame> &frames, const Options &options) {
    // A pinned node in the way, or wires that ask for different heights, can make the first answer
    // one a second pass would still adjust. Pass again from the answer until nothing moves, so what
    // is returned is a layout that tidying leaves alone. A ring that never settles stops at the cap.
    QList<Node> now = nodes;
    QList<Frame> room = frames;
    for (int pass = 0; pass < kPasses; ++pass) {
        const Result next = tidyOnce(now, links, room, options);
        if (next.moves.isEmpty() && next.frames.isEmpty())
            break;
        for (Node &node : now)
            if (next.moves.contains(node.id))
                node.rect.moveTopLeft(next.moves.value(node.id));
        for (Frame &frame : room)
            if (next.frames.contains(frame.id))
                frame.rect = next.frames.value(frame.id);
    }
    Result result;
    for (int i = 0; i < now.size(); ++i)
        if (!now[i].pinned && now[i].rect.topLeft() != nodes[i].rect.topLeft())
            result.moves.insert(now[i].id, now[i].rect.topLeft());
    for (int i = 0; i < room.size(); ++i)
        if (room[i].rect != frames[i].rect)
            result.frames.insert(room[i].id, room[i].rect);
    return result;
}

} // namespace fugue::tidy
