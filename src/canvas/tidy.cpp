#include "canvas/tidy.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

namespace fugue::tidy {

namespace {

constexpr qreal kInf = std::numeric_limits<qreal>::infinity();
constexpr qreal kMinPad = 8;  // the room a Frame keeps around its nodes at least
constexpr qreal kClear = 8;   // the room beside an obstacle at least; above and below it is the gap
constexpr int kSweeps = 8;    // down and up passes that order the columns
constexpr int kAttempts = 6;  // times a connected set is moved down past the ones before it
constexpr int kFitRounds = 4; // rounds that find the Frames whose nodes do not fit

// What is placed: a node, or a Frame's block of nodes. A fixed one is only there for its wires; a
// fixed one that `pulls` (a selected node that stays) is part of what is laid out, and the wires to
// it run level, while one that is not selected only says on which side of it a node belongs.
struct Unit {
    qreal w = 0, h = 0;
    qreal x = 0, y = 0; // where it is now (top left)
    bool fixed = false;
    bool pulls = false;
    qreal left = 0, right = 0; // of a fixed one: the Frame that stays it is in, which nothing else comes into
};

// A wire between two units; the offsets are the port rows' heights below each unit's top.
struct Edge {
    int a = 0, b = 0;
    qreal aDy = 0, bDy = 0;
};

// The units of the top level, of a Frame that stays (its region bounds them) or of a Frame's block.
// Units and edges are in an order that comes from the ids.
struct Level {
    std::vector<Unit> units;
    std::vector<Edge> edges;
    std::vector<QRectF> obstacles;
    std::optional<QRectF> region;
    qreal gap = 24, columnGap = kColumnGap;
    bool anchored = true; // the set's first unit stays near its place, else the sets stack from the top left
};

qreal whole(qreal v) { return std::round(v); }
int logOf(size_t n) { return 1 + int(std::log2(double(n) + 1)); }

// Whether `b` comes too near `a`: closer than kClear beside it and the gap above or below it.
bool crowds(const QRectF &a, const QRectF &b, qreal gap) {
    return a.left() < b.right() + kClear && b.left() < a.right() + kClear && a.top() < b.bottom() + gap
           && b.top() < a.bottom() + gap;
}

// Positions along x: each v at least dist past each u before it, inside hard bounds that must hold
// and soft ones that hold where they can.
struct Line {
    struct Step {
        int u, v;
        qreal dist;
    };
    std::vector<Step> steps; // ordered by u, every u before its v
    std::vector<qreal> hardLo, hardHi, softLo;
    std::vector<std::pair<int, qreal>> caps; // a point, and where it may be at most (soft)
    std::vector<int> order; // the points, every step running forward
    std::vector<bool> tight; // out: where the bounds leave no room

    explicit Line(size_t n) : hardLo(n, -kInf), hardHi(n, kInf), softLo(n, -kInf), tight(n, false) {}

    // Where each point goes with point `first` as near `prefer` as the bounds let it be (`prefer` is from the start
    // of the line when `fromStart`). Nothing when the hard bounds cannot hold, or a soft one when not `forced`; when
    // forced, the caps that cannot hold are dropped and the rest hold.
    std::optional<std::vector<qreal>> solve(int first, qreal prefer, bool fromStart, bool forced, qint64 &work) {
        const size_t n = hardLo.size();
        work += qint64(6 * (n + steps.size() + caps.size()));
        std::vector<std::vector<int>> out(n), in(n);
        for (size_t s = 0; s < steps.size(); ++s) {
            out[size_t(steps[s].u)].push_back(int(s));
            in[size_t(steps[s].v)].push_back(int(s));
        }
        const auto forward = [&](std::vector<qreal> &at) {
            for (int u : order)
                for (int s : out[size_t(u)])
                    at[size_t(steps[size_t(s)].v)] = std::max(at[size_t(steps[size_t(s)].v)], at[size_t(u)] + steps[size_t(s)].dist);
        };
        const auto backward = [&](std::vector<qreal> &at) {
            for (auto v = order.rbegin(); v != order.rend(); ++v)
                for (int s : in[size_t(*v)])
                    at[size_t(steps[size_t(s)].u)] = std::min(at[size_t(steps[size_t(s)].u)], at[size_t(*v)] - steps[size_t(s)].dist);
        };
        std::vector<qreal> most = hardHi, least = hardLo;
        forward(least);
        backward(most);
        bool fits = true, loose = true;
        for (size_t i = 0; i < n; ++i) {
            tight[i] = least[i] > most[i];
            fits = fits && !tight[i];
        }
        if (!fits)
            return std::nullopt;
        std::vector<qreal> lo(n), hi = most;
        for (size_t i = 0; i < n; ++i)
            lo[i] = std::max(least[i], std::min(softLo[i], most[i]));
        forward(lo);
        for (const auto &[i, cap] : caps)
            hi[size_t(i)] = std::min(hi[size_t(i)], std::max(cap, least[size_t(i)]));
        backward(hi);
        for (size_t i = 0; i < n; ++i) {
            tight[i] = lo[i] > hi[i];
            loose = loose && !tight[i];
        }
        if (!loose) {
            if (!forced)
                return std::nullopt;
            hi = most;
            for (const auto &[i, cap] : caps)
                if (lo[size_t(i)] <= cap)
                    hi[size_t(i)] = std::min(hi[size_t(i)], cap);
            backward(hi);
        }
        // How far along each point is when nothing bounds it. One with nothing before it sits next to what
        // reads it, not at the far left.
        std::vector<qreal> along(n, 0);
        forward(along);
        for (size_t i = 0; i < n; ++i)
            if (in[i].empty() && !out[i].empty()) {
                qreal next = kInf;
                for (int s : out[i])
                    next = std::min(next, along[size_t(steps[size_t(s)].v)] - steps[size_t(s)].dist);
                along[i] = next;
            }
        const size_t f = size_t(first);
        const qreal wish = fromStart ? prefer + along[f] : prefer;
        qreal base = std::max(std::min(wish, hi[f]), lo[f]) - along[f];
        for (size_t i = 0; i < n; ++i)
            base = std::min(base, hi[i] - along[i]);
        std::vector<qreal> at(n);
        for (size_t i = 0; i < n; ++i)
            at[i] = std::max(lo[i], base + along[i]);
        return at;
    }
};

// One connected set of a level's units, and the fixed ones that pull on it.
class Set {
public:
    Set(const Level &level, std::vector<int> members, qint64 &work) : m_level(level), m_work(work), m_members(std::move(members)) {
        const size_t n = level.units.size();
        m_in.resize(n);
        m_out.resize(n);
        m_x.assign(n, 0);
        m_y.assign(n, 0);
        m_rank.assign(n, 0);
        std::vector<bool> here(n, false);
        for (int u : m_members) {
            here[size_t(u)] = true;
            if (unit(u).fixed) {
                m_x[size_t(u)] = unit(u).x;
                m_y[size_t(u)] = unit(u).y;
            } else {
                m_moving.push_back(u);
            }
        }
        for (const Edge &e : level.edges) {
            if (here[size_t(e.a)] && here[size_t(e.b)])
                m_edges.push_back(e);
            else if (here[size_t(e.a)] && unit(e.b).fixed && !unit(e.a).fixed)
                m_sides.push_back(e);
            else if (here[size_t(e.b)] && unit(e.a).fixed && !unit(e.b).fixed)
                m_sides.push_back(e);
        }
        for (const Edge &e : m_edges)
            m_pulled = m_pulled || unit(e.a).fixed || unit(e.b).fixed;
        m_work += qint64(n + level.edges.size());
        keepAcyclic();
        rank();
        pickFirst();
    }

    bool pulled() const { return m_pulled; }
    const std::vector<int> &moving() const { return m_moving; }
    QPointF at(int u) const { return QPointF(m_x[size_t(u)], m_y[size_t(u)]); }
    QRectF rect(int u) const { return QRectF(at(u), QSizeF(unit(u).w, unit(u).h)); }
    qreal top() const { return m_y[size_t(m_first)]; }
    QRectF bounds() const {
        QRectF all = rect(m_moving.front());
        for (int u : m_moving)
            all = all.united(rect(u));
        return all;
    }

    // Left edges, and the heights the wires want. False when it is too wide for the region.
    bool shape() {
        m_wide = true;
        bool fits = columnsAcross();
        if (!fits) {
            m_wide = false; // beside the node itself then, above or below its Frame
            fits = columnsAcross() || unitsAcross();
        }
        if (!fits)
            return false;
        sweep();
        m_sweptY = m_y;
        m_sweptColumns = m_columns;
        return true;
    }

    // The height the first unit asks for.
    qreal wish() const {
        if (m_pulled && firstIsPulled())
            return whole(wanted(m_first, 0, true));
        if (!m_level.anchored)
            return m_level.region ? std::ceil(m_level.region->top()) : 0;
        return whole(unit(m_first).y);
    }

    // The first unit where it can be nearest to `wish`, and every other around it, clear of the obstacles. False when the
    // region has no room.
    bool place(qreal wish, const std::vector<QRectF> &more = {}) {
        std::vector<QRectF> taken = m_level.obstacles;
        taken.insert(taken.end(), more.begin(), more.end());
        const std::optional<qreal> held = clearHeight(m_first, wish, taken);
        if (!held)
            return false;
        m_y = m_sweptY; // the same from the same wish, whatever was tried before
        m_columns = m_sweptColumns;
        const qreal shift = *held - m_y[size_t(m_first)];
        for (int u : m_moving)
            m_y[size_t(u)] += shift;
        std::vector<int> around; // the columns, the first unit's and then outward
        const int from = m_column[size_t(m_first)], count = int(m_columns.size());
        for (int c = from; c < count; ++c)
            around.push_back(c);
        for (int c = from - 1; c >= 0; --c)
            around.push_back(c);
        // Twice for the heights, then once for good: a wire from a column not placed yet asks for where that one was.
        for (int pass = 0; pass < 3; ++pass) {
            const bool last = pass == 2;
            if (last)
                taken.push_back(QRectF(m_x[size_t(m_first)], *held, unit(m_first).w, unit(m_first).h));
            for (int c : around) {
                align(m_columns[size_t(c)], c == from ? 0 : c > from ? -1 : 1, *held);
                if (!last)
                    continue;
                for (int u : m_columns[size_t(c)]) {
                    if (u == m_first)
                        continue;
                    const std::optional<qreal> y = clearHeight(u, whole(m_y[size_t(u)]), taken);
                    if (!y)
                        return false;
                    m_y[size_t(u)] = *y;
                    taken.push_back(rect(u));
                }
            }
        }
        return true;
    }

private:
    const Level &m_level;
    qint64 &m_work;
    std::vector<int> m_members, m_moving;
    std::vector<Edge> m_edges; // between members, the fixed ones that pull included
    std::vector<Edge> m_sides; // to a fixed unit that is not a member: only which side of it
    bool m_pulled = false;
    bool m_wide = true; // whether a wire to a node in a Frame that stays keeps clear of the Frame
    std::vector<bool> m_kept;                  // per edge: not a back edge
    std::vector<std::vector<int>> m_in, m_out; // kept edges by unit
    std::vector<int> m_order;                  // the members, every kept edge running forward
    std::vector<int> m_rank;
    std::vector<std::vector<int>> m_columns; // the units that move, by rank, each top to bottom
    std::vector<int> m_column; // per unit
    int m_first = -1;
    std::vector<qreal> m_x, m_y;
    std::vector<qreal> m_sweptY; // what the sweeps left
    std::vector<std::vector<int>> m_sweptColumns;

    const Unit &unit(int u) const { return m_level.units[size_t(u)]; }
    bool firstIsPulled() const { return pullsOn(m_first) > 0; }
    int pullsOn(int u) const {
        int count = 0;
        for (const Edge &e : m_edges)
            count += (e.a == u && unit(e.b).fixed) || (e.b == u && unit(e.a).fixed);
        return count;
    }

    // Depth first, from the units nothing feeds and then the rest; an edge into a unit still being
    // visited closes a cycle and is left out.
    void keepAcyclic() {
        const size_t n = m_level.units.size();
        std::vector<std::vector<int>> out(n);
        std::vector<int> feeds(n, 0);
        for (size_t e = 0; e < m_edges.size(); ++e) {
            out[size_t(m_edges[e].a)].push_back(int(e));
            ++feeds[size_t(m_edges[e].b)];
        }
        std::vector<int> roots;
        for (int u : m_members)
            if (feeds[size_t(u)] == 0)
                roots.push_back(u);
        for (int u : m_members)
            if (feeds[size_t(u)] > 0)
                roots.push_back(u);
        m_kept.assign(m_edges.size(), true);
        std::vector<int> state(n, 0); // 0 new, 1 on the path, 2 done
        for (int root : roots) {
            if (state[size_t(root)])
                continue;
            std::vector<std::pair<int, size_t>> path{{root, 0}};
            state[size_t(root)] = 1;
            while (!path.empty()) {
                ++m_work;
                const int u = path.back().first;
                if (path.back().second == out[size_t(u)].size()) {
                    state[size_t(u)] = 2;
                    m_order.push_back(u);
                    path.pop_back();
                    continue;
                }
                const int e = out[size_t(u)][path.back().second++];
                const int v = m_edges[size_t(e)].b;
                if (state[size_t(v)] == 1) {
                    m_kept[size_t(e)] = false;
                } else if (state[size_t(v)] == 0) {
                    state[size_t(v)] = 1;
                    path.emplace_back(v, 0);
                }
            }
        }
        std::reverse(m_order.begin(), m_order.end());
        for (size_t e = 0; e < m_edges.size(); ++e)
            if (m_kept[e]) {
                m_out[size_t(m_edges[e].a)].push_back(int(e));
                m_in[size_t(m_edges[e].b)].push_back(int(e));
            }
        for (auto &list : m_in) // in the order of the rows they enter
            std::stable_sort(list.begin(), list.end(), [&](int p, int q) { return m_edges[size_t(p)].bDy < m_edges[size_t(q)].bDy; });
    }

    void rank() {
        for (int u : m_order)
            for (int e : m_out[size_t(u)]) {
                int &r = m_rank[size_t(m_edges[size_t(e)].b)];
                r = std::max(r, m_rank[size_t(u)] + 1);
            }
        for (int u : m_order)
            if (m_in[size_t(u)].empty() && !m_out[size_t(u)].empty() && !unit(u).fixed) {
                int next = std::numeric_limits<int>::max();
                for (int e : m_out[size_t(u)])
                    next = std::min(next, m_rank[size_t(m_edges[size_t(e)].b)]);
                m_rank[size_t(u)] = next - 1;
            }
        // The order the wires come in when they are followed back from the last steps, row by row.
        std::vector<int> seen(m_level.units.size(), -1);
        int count = 0;
        for (int sink : m_order) {
            if (!m_out[size_t(sink)].empty() || seen[size_t(sink)] >= 0)
                continue;
            std::vector<std::pair<int, size_t>> path{{sink, 0}};
            seen[size_t(sink)] = count++;
            while (!path.empty()) {
                ++m_work;
                const int u = path.back().first;
                if (path.back().second == m_in[size_t(u)].size()) {
                    path.pop_back();
                    continue;
                }
                const int v = m_edges[size_t(m_in[size_t(u)][path.back().second++])].a;
                if (seen[size_t(v)] < 0) {
                    seen[size_t(v)] = count++;
                    path.emplace_back(v, 0);
                }
            }
        }
        std::map<int, std::vector<int>> byRank;
        for (int u : m_moving)
            byRank[m_rank[size_t(u)]].push_back(u);
        m_column.assign(m_level.units.size(), -1);
        for (auto &[r, list] : byRank) {
            std::sort(list.begin(), list.end(), [&](int p, int q) { return seen[size_t(p)] < seen[size_t(q)]; });
            for (int u : list)
                m_column[size_t(u)] = int(m_columns.size());
            m_columns.push_back(list);
        }
    }

    // The unit that holds the set in place: the one with the most wires, to what pulls when something does.
    void pickFirst() {
        std::vector<int> wires(m_level.units.size(), 0);
        for (const Edge &e : m_edges) {
            if (!m_pulled || unit(e.b).fixed)
                ++wires[size_t(e.a)];
            if (!m_pulled || unit(e.a).fixed)
                ++wires[size_t(e.b)];
        }
        for (int u : m_moving)
            if (m_first < 0 || std::make_tuple(-wires[size_t(u)], m_rank[size_t(u)], u)
                                   < std::make_tuple(-wires[size_t(m_first)], m_rank[size_t(m_first)], m_first))
                m_first = u;
    }

    qreal leftOf(int u) const { return m_wide ? unit(u).left : unit(u).x; }
    qreal rightOf(int u) const { return m_wide ? unit(u).right : unit(u).x + unit(u).w; }
    // Where the fixed units a unit is wired to let it be.
    void sides(int u, qreal room, const std::vector<std::vector<int>> &byUnit, qreal &lo, std::vector<qreal> &caps) const {
        for (int s : byUnit[size_t(u)]) {
            const Edge &e = s >= 0 ? m_sides[size_t(s)] : m_edges[size_t(-s - 1)];
            if (e.b == u)
                lo = std::max(lo, std::ceil(rightOf(e.a) + room));
            else
                caps.push_back(std::floor(leftOf(e.b) - room - unit(u).w));
        }
    }
    // Per unit that moves, its edges to fixed units: i is m_sides[i], -i - 1 is m_edges[i].
    std::vector<std::vector<int>> fixedEdges() const {
        std::vector<std::vector<int>> by(m_level.units.size());
        for (size_t s = 0; s < m_sides.size(); ++s)
            by[size_t(unit(m_sides[s].a).fixed ? m_sides[s].b : m_sides[s].a)].push_back(int(s));
        for (size_t e = 0; e < m_edges.size(); ++e)
            if (m_kept[e] && unit(m_edges[e].a).fixed != unit(m_edges[e].b).fixed)
                by[size_t(unit(m_edges[e].a).fixed ? m_edges[e].b : m_edges[e].a)].push_back(-int(e) - 1);
        return by;
    }
    qreal wishAcross() const {
        qreal lo = -kInf, hi = kInf;
        for (const Edge &e : m_edges) {
            if (e.b == m_first && unit(e.a).fixed)
                lo = std::max(lo, std::ceil(rightOf(e.a) + m_level.columnGap));
            if (e.a == m_first && unit(e.b).fixed)
                hi = std::min(hi, std::floor(leftOf(e.b) - m_level.columnGap - unit(m_first).w));
        }
        if (lo > -kInf)
            return lo;
        if (hi < kInf)
            return hi;
        if (!m_level.anchored)
            return m_level.region ? std::ceil(m_level.region->left()) : 0;
        return whole(unit(m_first).x);
    }
    bool fromStart() const { return !m_level.anchored && !firstIsPulled(); }
    qreal regionLeft() const { return m_level.region ? std::ceil(m_level.region->left()) : -kInf; }
    qreal regionRight() const { return m_level.region ? std::floor(m_level.region->right()) : kInf; }

    // The columns side by side, each as wide as its widest unit. Not when the fixed units leave no room for that.
    bool columnsAcross() {
        Line line(m_columns.size());
        const auto by = fixedEdges();
        std::vector<qreal> width(m_columns.size(), 0);
        for (size_t c = 0; c < m_columns.size(); ++c) {
            line.order.push_back(int(c));
            for (int u : m_columns[c]) {
                width[c] = std::max(width[c], unit(u).w);
                std::vector<qreal> caps;
                sides(u, m_level.columnGap, by, line.softLo[c], caps);
                for (qreal cap : caps)
                    line.caps.emplace_back(int(c), cap);
            }
            line.hardLo[c] = regionLeft();
            line.hardHi[c] = regionRight() - width[c];
            if (c > 0)
                line.steps.push_back({int(c) - 1, int(c), width[c - 1] + m_level.columnGap});
        }
        const auto at = line.solve(m_column[size_t(m_first)], wishAcross(), fromStart(), false, m_work);
        if (!at)
            return false;
        for (int u : m_moving)
            m_x[size_t(u)] = (*at)[size_t(m_column[size_t(u)])];
        return true;
    }

    // Each unit as far along as its own wires ask. Where the fixed units are too near one another for
    // the columns' gap, what is between them comes closer, to nothing at last.
    bool unitsAcross() {
        std::map<int, int> point;
        std::vector<int> units;
        for (int u : m_order)
            if (!unit(u).fixed) {
                point[u] = int(units.size());
                units.push_back(u);
            }
        const auto by = fixedEdges();
        std::vector<bool> tight(units.size(), false);
        for (const qreal room : {m_level.columnGap, kClear, qreal(0)}) {
            Line line(units.size());
            for (size_t i = 0; i < units.size(); ++i) {
                line.order.push_back(int(i));
                line.hardLo[i] = regionLeft();
                line.hardHi[i] = regionRight() - unit(units[i]).w;
                std::vector<qreal> caps;
                sides(units[i], tight[i] ? room : m_level.columnGap, by, line.softLo[i], caps);
                for (qreal cap : caps)
                    line.caps.emplace_back(int(i), cap);
            }
            for (size_t e = 0; e < m_edges.size(); ++e) {
                const Edge &edge = m_edges[e];
                if (!m_kept[e] || unit(edge.a).fixed || unit(edge.b).fixed)
                    continue;
                const int a = point[edge.a], b = point[edge.b];
                line.steps.push_back({a, b, unit(edge.a).w + (tight[size_t(a)] && tight[size_t(b)] ? room : m_level.columnGap)});
            }
            const auto at = line.solve(point[m_first], wishAcross(), fromStart(), room == 0, m_work);
            if (at) {
                for (size_t i = 0; i < units.size(); ++i)
                    m_x[size_t(units[i])] = (*at)[i];
                return true;
            }
            if (room == m_level.columnGap)
                tight = line.tight;
        }
        return false;
    }

    // The height a unit's top wants so its wires run level: the mean over those in (-1), out (1) or
    // both (0), those to what pulls always, else over those the other way.
    qreal wanted(int u, int way, bool onlyPulls = false) const { return heights(u, way, onlyPulls).top; }
    struct Heights {
        qreal top;   // the unit's, for level wires
        qreal wires; // where the wires come from: what a column is ordered by, so fewer of them cross
    };
    Heights heights(int u, int way, bool onlyPulls = false) const {
        qreal sum = 0, other = 0, from = 0, otherFrom = 0;
        int count = 0, others = 0;
        for (int e : m_in[size_t(u)]) {
            const Edge &edge = m_edges[size_t(e)];
            const qreal y = m_y[size_t(edge.a)] + edge.aDy;
            if (unit(edge.a).fixed || (way <= 0 && !onlyPulls))
                sum += y - edge.bDy, from += y, ++count;
            else
                other += y - edge.bDy, otherFrom += y, ++others;
        }
        for (int e : m_out[size_t(u)]) {
            const Edge &edge = m_edges[size_t(e)];
            const qreal y = m_y[size_t(edge.b)] + edge.bDy;
            if (unit(edge.b).fixed || (way >= 0 && !onlyPulls))
                sum += y - edge.aDy, from += y, ++count;
            else
                other += y - edge.aDy, otherFrom += y, ++others;
        }
        m_work += count + others + 1;
        if (count)
            return {sum / count, from / count};
        if (others)
            return {other / others, otherFrom / others};
        return {m_y[size_t(u)], m_y[size_t(u)]};
    }

    // Orders a column by the heights its units want and puts them there without overlap: neighbours that would
    // collide share the middle of their wishes (the least squares answer, found by merging blocks). `held` is the first
    // unit's height, which it keeps.
    void align(std::vector<int> &column, int way, std::optional<qreal> held) {
        constexpr qreal kHeld = 1e9; // weighs more than any column
        std::vector<std::pair<Heights, int>> want;
        for (int u : column) {
            want.emplace_back(heights(u, way), u);
            if (held && u == m_first)
                want.back().first.top = *held;
        }
        std::stable_sort(want.begin(), want.end(), [](const auto &p, const auto &q) {
            return p.first.wires != q.first.wires ? p.first.wires < q.first.wires : p.first.top < q.first.top;
        });
        m_work += qint64(column.size()) * logOf(column.size());
        struct Block {
            qreal sum, weight; // of the wishes less each unit's distance from the block's first
            int count;
        };
        std::vector<Block> blocks;
        std::vector<qreal> offset;
        qreal run = 0;
        for (const auto &[heights, u] : want) {
            const qreal y = heights.top;
            offset.push_back(run);
            const qreal weight = held && u == m_first ? kHeld : 1;
            blocks.push_back({(y - run) * weight, weight, 1});
            run += unit(u).h + m_level.gap;
            while (blocks.size() > 1) {
                const Block top = blocks.back(), &below = blocks[blocks.size() - 2];
                if (below.sum / below.weight <= top.sum / top.weight)
                    break;
                blocks.pop_back();
                blocks.back() = {blocks.back().sum + top.sum, blocks.back().weight + top.weight, blocks.back().count + top.count};
            }
        }
        size_t k = 0;
        for (const Block &block : blocks)
            for (int i = 0; i < block.count; ++i, ++k) {
                column[k] = want[k].second;
                m_y[size_t(column[k])] = block.sum / block.weight + offset[k];
            }
        if (held && m_column[size_t(m_first)] == m_column[size_t(column.front())])
            m_y[size_t(m_first)] = *held;
    }

    // The order of every column, and heights: from the order the wires are followed in, down and up a set number of times.
    void sweep() {
        for (const auto &column : m_columns) {
            qreal total = 0;
            for (int u : column)
                total += unit(u).h + m_level.gap;
            qreal y = (m_pulled ? wish() : 0) - total / 2;
            for (int u : column) {
                m_y[size_t(u)] = y;
                y += unit(u).h + m_level.gap;
            }
        }
        for (int round = 0; round < kSweeps; ++round) {
            for (auto column = m_columns.rbegin(); column != m_columns.rend(); ++column)
                align(*column, 1, std::nullopt);
            for (auto &column : m_columns)
                align(column, -1, std::nullopt);
        }
    }

    // The height nearest to `y` at which the unit is clear of what is taken and inside the region.
    std::optional<qreal> clearHeight(int u, qreal y, const std::vector<QRectF> &taken) {
        const qreal x = m_x[size_t(u)], w = unit(u).w, h = unit(u).h;
        std::vector<std::pair<qreal, qreal>> blocked; // open, of the unit's top
        for (const QRectF &r : taken)
            if (x < r.right() + kClear && r.left() < x + w + kClear)
                blocked.emplace_back(r.top() - m_level.gap - h, r.bottom() + m_level.gap);
        m_work += qint64(taken.size()) + qint64(blocked.size()) * logOf(blocked.size());
        if (m_level.region) {
            blocked.emplace_back(-kInf, m_level.region->top());
            blocked.emplace_back(m_level.region->bottom() - h, kInf);
        }
        std::sort(blocked.begin(), blocked.end());
        qreal up = y, down = y, from = -kInf, to = -kInf;
        const auto check = [&] {
            if (from < y && y < to) {
                up = std::floor(from);
                down = std::ceil(to);
            }
        };
        bool any = false;
        for (const auto &[a, b] : blocked) {
            if (any && a < to) {
                to = std::max(to, b);
                continue;
            }
            // A room of less than a unit between two blocks holds no whole height.
            if (any && std::ceil(to) > std::floor(a)) {
                to = std::max(to, b);
                continue;
            }
            if (any)
                check();
            any = true;
            from = a;
            to = b;
        }
        if (any)
            check();
        if (up == -kInf && down == kInf)
            return std::nullopt;
        return up == -kInf || (down != kInf && down - y <= y - up) ? down : up;
    }
};

// The top left of every unit of the level; a fixed one keeps its own. Nothing when the units do not fit the region.
std::optional<std::vector<QPointF>> layOut(const Level &level, qint64 &work) {
    const size_t n = level.units.size();
    std::vector<int> parent(n);
    for (size_t i = 0; i < n; ++i)
        parent[i] = int(i);
    const auto find = [&](int i) {
        while (parent[size_t(i)] != i)
            i = parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
        return i;
    };
    const auto joins = [&](int u) { return !level.units[size_t(u)].fixed || level.units[size_t(u)].pulls; };
    for (const Edge &e : level.edges)
        if (joins(e.a) && joins(e.b)) {
            const int a = find(e.a), b = find(e.b);
            parent[size_t(std::max(a, b))] = std::min(a, b);
        }
    std::map<int, std::vector<int>> lists;
    for (size_t i = 0; i < n; ++i)
        if (joins(int(i)))
            lists[find(int(i))].push_back(int(i));
    std::vector<Set> sets;
    for (auto &[root, list] : lists)
        if (std::any_of(list.begin(), list.end(), [&](int u) { return !level.units[size_t(u)].fixed; }))
            sets.emplace_back(level, list, work);
    // Those held by a fixed node first, then the largest.
    std::vector<size_t> order(sets.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t p, size_t q) {
        return std::make_tuple(!sets[p].pulled(), -qint64(sets[p].moving().size()))
               < std::make_tuple(!sets[q].pulled(), -qint64(sets[q].moving().size()));
    });

    std::vector<QPointF> out;
    for (const Unit &u : level.units)
        out.emplace_back(u.x, u.y);
    std::vector<QRectF> placed, bounds; // every unit placed, and each set's bounds
    for (size_t i : order) {
        Set &set = sets[i];
        if (!set.shape())
            return std::nullopt;
        if (set.pulled()) {
            if (!set.place(set.wish(), placed))
                return std::nullopt;
        } else {
            // Sets do not run through one another: one that would goes down until it is past the others.
            qreal wish = set.wish();
            for (int attempt = 0;; ++attempt) {
                if (!set.place(wish))
                    return std::nullopt;
                qreal down = 0, low = -kInf;
                const QRectF mine = set.bounds();
                for (const QRectF &other : bounds) {
                    low = std::max(low, other.bottom());
                    if (crowds(mine, other, level.gap))
                        down = std::max(down, other.bottom() + level.gap - mine.top());
                }
                work += qint64(bounds.size());
                if (down <= 0)
                    break;
                wish = std::ceil(set.top() + down);
                if (attempt < kAttempts)
                    continue;
                if (level.region)
                    return std::nullopt;
                if (attempt > kAttempts) {
                    set.place(set.wish(), placed);
                    break;
                }
                // Below everything there is room for its whole height, however its wires step.
                for (const QRectF &r : level.obstacles)
                    low = std::max(low, r.bottom());
                wish = std::ceil(low + level.gap);
                for (int u : set.moving())
                    wish += 2 * std::ceil(level.units[size_t(u)].h + level.gap);
            }
        }
        for (int u : set.moving()) {
            out[size_t(u)] = set.at(u);
            placed.push_back(set.rect(u));
        }
        bounds.push_back(set.bounds());
    }
    return out;
}

struct Wire {
    int from = 0, to = 0;
    qreal fromDy = 0, toDy = 0;
};

// Several wires between the same two units count once, at the mean of their rows: two wishes for one
// pair that disagree are one wish.
class Edges {
public:
    void add(int a, int b, qreal aDy, qreal bDy) {
        if (a == b)
            return;
        Edge &e = m_sum[{a, b}];
        e.aDy += aDy;
        e.bDy += bDy;
        ++m_count[{a, b}];
    }
    std::vector<Edge> list() const {
        std::vector<Edge> out;
        for (const auto &[ends, e] : m_sum) {
            const int n = m_count.at(ends);
            out.push_back({ends.first, ends.second, whole(e.aDy / n), whole(e.bDy / n)});
        }
        return out;
    }

private:
    std::map<std::pair<int, int>, Edge> m_sum;
    std::map<std::pair<int, int>, int> m_count;
};

class Tidy {
public:
    Tidy(const QList<Node> &nodes, const QList<Link> &links, const QList<Frame> &frames, const Options &options)
        : m_options(options), m_gap(std::ceil(std::max<qreal>(0, options.gap))) {
        readNodes(nodes);
        readLinks(links);
        readFrames(frames);
    }

    Result run() {
        Result result;
        findMembers();
        if (std::any_of(m_nodes.begin(), m_nodes.end(), [](const Item &node) { return !node.fixed; })) {
            buildTree();
            findPlaces();
            for (size_t k = m_order.size(); k-- > 0;) // the innermost first
                if (frame(k).block)
                    layOutBlock(m_order[k]);
            layOutInFixedFrames();
            layOutTop();
            report(result);
        }
        result.steps = m_work;
        return result;
    }

private:
    struct Item { // a node
        QString id;
        QRectF real; // as given, mirrored when the layout is
        QRectF box;  // whole numbers wide and high
        bool selected = true, fixed = false;
        int parent = -1;  // the innermost Frame
        QPointF offset;   // in the block it is laid out in
        QRectF now;
    };
    struct Hold { // a Frame
        QString id;
        QRectF rect;
        std::vector<quint64> has; // the nodes in it, a bit each
        int count = 0;
        int parent = -1;
        bool block = false, stays = false; // laid out as one; a Frame that stays as it is whose nodes stay too
        int home = -1;                     // the innermost Frame around it that stays, itself included
        int from = 0, to = 0;              // the Frames in it, itself included, are numbered from..to
        std::vector<int> nodes, frames;    // directly in it
        struct Inner {
            int a, b; // two units directly in it
            Wire wire;
        };
        std::vector<Inner> wires;
        QSizeF size;
        QPointF offset; // in the block it is laid out in
        QRectF now;
    };
    // A unit of a level: a node, or a Frame's block (~index).
    static int ofFrame(int f) { return -f - 1; }

    const Options m_options;
    const qreal m_gap;
    qint64 m_work = 0;
    std::vector<Item> m_nodes;
    std::vector<Hold> m_frames;
    std::vector<Wire> m_wires;
    std::vector<int> m_order; // the Frames, every one after those it is in
    // The unit each node is part of and the level that unit is in: a Frame that stays, or the top (-1).
    struct Place {
        int unit, level;
    };
    std::vector<Place> m_place;

    Hold &frame(size_t k) { return m_frames[size_t(m_order[k])]; }
    QRectF flipped(const QRectF &r) const { return m_options.mirrored ? QRectF(-r.right(), r.top(), r.width(), r.height()) : r; }

    void readNodes(const QList<Node> &input) {
        std::map<QString, const Node *> byId;
        for (const Node &node : input)
            if (!node.rect.isNull())
                byId.emplace(node.id, &node);
        for (const auto &[id, node] : byId) {
            Item item;
            item.id = id;
            item.real = flipped(node->rect);
            item.box = flipped(QRectF(node->rect.topLeft(), QSizeF(std::ceil(node->rect.width()), std::ceil(node->rect.height()))));
            item.selected = node->selected;
            item.fixed = node->pinned || !node->selected;
            item.now = item.box;
            m_nodes.push_back(item);
        }
    }

    void readLinks(const QList<Link> &input) {
        const auto index = [&](const QString &id) {
            const auto at = std::lower_bound(m_nodes.begin(), m_nodes.end(), id, [](const Item &n, const QString &i) { return n.id < i; });
            return at != m_nodes.end() && at->id == id ? int(at - m_nodes.begin()) : -1;
        };
        std::vector<bool> linked(m_nodes.size(), false);
        for (const Link &link : input) {
            const int a = index(link.from), b = index(link.to);
            if (a < 0 || b < 0 || a == b)
                continue;
            const auto row = [](qreal dy, const QRectF &box) { return dy < 0 ? box.height() / 2 : std::min(dy, box.height()); };
            m_wires.push_back({a, b, row(link.fromDy, m_nodes[size_t(a)].box), row(link.toDy, m_nodes[size_t(b)].box)});
            if (m_nodes[size_t(a)].selected && m_nodes[size_t(b)].selected)
                linked[size_t(a)] = linked[size_t(b)] = true;
        }
        std::sort(m_wires.begin(), m_wires.end(), [](const Wire &p, const Wire &q) {
            return std::tie(p.from, p.to, p.fromDy, p.toDy) < std::tie(q.from, q.to, q.fromDy, q.toDy);
        });
        for (size_t i = 0; i < m_nodes.size(); ++i)
            m_nodes[i].fixed = m_nodes[i].fixed || !linked[i];
        m_work += qint64(m_wires.size()) * logOf(m_wires.size());
    }

    void readFrames(const QList<Frame> &input) {
        for (const Frame &f : input) {
            Hold hold;
            hold.id = f.id;
            hold.rect = hold.now = flipped(f.rect);
            m_frames.push_back(hold);
        }
        std::stable_sort(m_frames.begin(), m_frames.end(), [](const Hold &p, const Hold &q) { return p.id < q.id; });
    }

    static bool within(const Hold &inner, const Hold &outer) {
        for (size_t w = 0; w < inner.has.size(); ++w)
            if (inner.has[w] & ~outer.has[w])
                return false;
        return true;
    }
    static bool meet(const Hold &p, const Hold &q) {
        for (size_t w = 0; w < p.has.size(); ++w)
            if (p.has[w] & q.has[w])
                return true;
        return false;
    }

    // Which nodes each Frame holds: those whose middle lies in it. Frames that cross hold what they
    // hold: it stays.
    void findMembers() {
        for (Hold &f : m_frames) {
            f.has.assign(m_nodes.size() / 64 + 1, 0);
            for (size_t i = 0; i < m_nodes.size(); ++i)
                if (f.rect.contains(m_nodes[i].real.center())) {
                    f.has[i / 64] |= quint64(1) << (i % 64);
                    ++f.count;
                }
            m_work += qint64(m_nodes.size());
        }
        for (size_t p = 0; p < m_frames.size(); ++p)
            for (size_t q = p + 1; q < m_frames.size(); ++q) {
                const Hold &a = m_frames[p], &b = m_frames[q];
                m_work += qint64(a.has.size());
                if (!meet(a, b) || within(a, b) || within(b, a))
                    continue;
                for (size_t i = 0; i < m_nodes.size(); ++i)
                    if ((a.has[i / 64] | b.has[i / 64]) >> (i % 64) & 1)
                        m_nodes[i].fixed = true;
            }
    }

    void buildTree() {
        const auto area = [](const QRectF &r) { return r.width() * r.height(); };
        for (size_t f = 0; f < m_frames.size(); ++f)
            m_order.push_back(int(f));
        std::stable_sort(m_order.begin(), m_order.end(), [&](int p, int q) {
            const Hold &a = m_frames[size_t(p)], &b = m_frames[size_t(q)];
            return a.count != b.count ? a.count > b.count : area(a.rect) > area(b.rect);
        });
        for (size_t k = 0; k < m_order.size(); ++k) {
            Hold &f = frame(k);
            for (size_t o = 0; o < k; ++o) {
                const Hold &outer = frame(o);
                // An empty Frame is in the smallest one its rectangle is in.
                const bool in = f.count > 0 ? within(f, outer) : outer.rect.contains(f.rect);
                if (in && (f.parent < 0 || f.count > 0 || area(outer.rect) <= area(m_frames[size_t(f.parent)].rect)))
                    f.parent = m_order[o];
            }
            m_work += qint64(k * f.has.size());
            bool moves = f.count > 0 || (f.parent >= 0 && m_frames[size_t(f.parent)].block);
            for (size_t i = 0; i < m_nodes.size(); ++i)
                if (f.has[i / 64] >> (i % 64) & 1) {
                    moves = moves && !m_nodes[i].fixed;
                    m_nodes[i].parent = m_order[k];
                }
            f.block = moves;
            if (f.parent >= 0)
                m_frames[size_t(f.parent)].frames.push_back(m_order[k]);
        }
        for (Hold &f : m_frames)
            std::sort(f.frames.begin(), f.frames.end()); // by their ids, not by the sizes they happen to have
        for (size_t i = 0; i < m_nodes.size(); ++i)
            if (m_nodes[i].parent >= 0)
                m_frames[size_t(m_nodes[i].parent)].nodes.push_back(int(i));
    }

    // Numbers the Frames inside out, so that being in one is a comparison, and finds every node's place and
    // the Frame's block each wire is inside of.
    void findPlaces() {
        std::vector<std::pair<int, size_t>> path;
        int count = 0;
        for (int root : m_order) {
            if (m_frames[size_t(root)].parent >= 0)
                continue;
            path.emplace_back(root, 0);
            m_frames[size_t(root)].from = count++;
            while (!path.empty()) {
                Hold &f = m_frames[size_t(path.back().first)];
                if (path.back().second == f.frames.size()) {
                    f.to = count;
                    path.pop_back();
                    continue;
                }
                const int g = f.frames[path.back().second++];
                m_frames[size_t(g)].from = count++;
                path.emplace_back(g, 0);
            }
        }
        for (int f : m_order) {
            Hold &hold = m_frames[size_t(f)];
            hold.home = !hold.block ? f : hold.parent < 0 ? -1 : m_frames[size_t(hold.parent)].home;
        }
        for (size_t i = 0; i < m_nodes.size(); ++i) {
            Place at{int(i), m_nodes[i].parent};
            for (; at.level >= 0 && m_frames[size_t(at.level)].block; ++m_work)
                at = {ofFrame(at.level), m_frames[size_t(at.level)].parent};
            m_place.push_back(at);
        }
        for (const Wire &w : m_wires) {
            int a = w.from, b = w.to, f = m_nodes[size_t(w.from)].parent, g = m_nodes[size_t(w.to)].parent;
            for (; f >= 0 && !(g >= 0 && holds(f, g)); ++m_work) {
                a = ofFrame(f);
                f = m_frames[size_t(f)].parent;
            }
            for (; f >= 0 && g != f; ++m_work) {
                b = ofFrame(g);
                g = m_frames[size_t(g)].parent;
            }
            if (f >= 0 && m_frames[size_t(f)].block)
                m_frames[size_t(f)].wires.push_back({a, b, w});
        }
        m_work += qint64(m_frames.size() + m_nodes.size() + m_wires.size());
    }
    bool holds(int outer, int f) const { // outer is f or a Frame f is in
        return f >= 0 && m_frames[size_t(outer)].from <= m_frames[size_t(f)].from && m_frames[size_t(f)].from < m_frames[size_t(outer)].to;
    }
    // A node's place in the block of a level's unit (its own when it is the unit).
    QPointF offsetIn(int node, int unit) {
        QPointF sum;
        for (int at = node; at != unit; ++m_work, at = ofFrame(at >= 0 ? m_nodes[size_t(at)].parent : m_frames[size_t(-at - 1)].parent))
            sum += at >= 0 ? m_nodes[size_t(at)].offset : m_frames[size_t(-at - 1)].offset;
        return sum;
    }
    Unit unitOf(int unit) const {
        if (unit >= 0) {
            const QRectF &r = m_nodes[size_t(unit)].box;
            return {r.width(), r.height(), r.x(), r.y()};
        }
        const Hold &f = m_frames[size_t(-unit - 1)];
        return {f.size.width(), f.size.height(), f.rect.x(), f.rect.y()};
    }
    Level newLevel() const {
        Level level;
        level.gap = m_gap;
        level.columnGap = std::max(m_gap, kColumnGap);
        return level;
    }

    // A block from the inside: its nodes and the blocks in it, and the room it keeps around them.
    void layOutBlock(int index) {
        Hold &f = m_frames[size_t(index)];
        Level level = newLevel();
        level.anchored = false;
        std::vector<int> units = f.nodes;
        for (int g : f.frames)
            units.push_back(ofFrame(g));
        std::map<int, int> at;
        QRectF held;
        for (int u : units) {
            at[u] = int(level.units.size());
            level.units.push_back(unitOf(u));
            const QRectF r = u >= 0 ? m_nodes[size_t(u)].box : m_frames[size_t(-u - 1)].rect;
            held = at[u] == 0 ? r : held.united(r);
        }
        if (units.empty()) {
            f.size = QSizeF(std::ceil(f.rect.width()), std::ceil(f.rect.height()));
            return;
        }
        Edges edges;
        for (const auto &[a, b, w] : f.wires)
            edges.add(at[a], at[b], w.fromDy + offsetIn(w.from, a).y(), w.toDy + offsetIn(w.to, b).y());
        level.edges = edges.list();
        const auto room = [&](qreal had) { return whole(std::clamp(had, kMinPad, std::max(kMinPad, m_options.maxPadding))); };
        const qreal left = room(held.left() - f.rect.left()), top = room(held.top() - f.rect.top());
        const qreal right = room(f.rect.right() - held.right()), bottom = room(f.rect.bottom() - held.bottom());
        const std::vector<QPointF> placed = *layOut(level, m_work); // no region: it always fits
        QRectF used;
        for (size_t k = 0; k < units.size(); ++k) {
            const QRectF r(placed[k], QSizeF(level.units[k].w, level.units[k].h));
            used = k == 0 ? r : used.united(r);
        }
        for (size_t k = 0; k < units.size(); ++k)
            (units[k] >= 0 ? m_nodes[size_t(units[k])].offset : m_frames[size_t(-units[k] - 1)].offset) =
                placed[k] - used.topLeft() + QPointF(left, top);
        f.size = QSizeF(left + used.width() + right, top + used.height() + bottom);
    }
    // The boxes nothing may land on, for the units of a level: the nodes that are fixed, the Frames
    // that stay (but for those the level is in), and what stays in a Frame where it does not fit.
    std::vector<QRectF> obstaclesOf(int level) {
        std::vector<QRectF> out;
        for (const Item &node : m_nodes)
            if (node.fixed)
                out.push_back(node.box);
        for (size_t f = 0; f < m_frames.size(); ++f)
            if (!m_frames[f].block && !holds(int(f), level))
                out.push_back(m_frames[f].rect);
        for (size_t f = 0; f < m_frames.size(); ++f)
            if (m_frames[f].block && !holds(int(f), level) && staysPut(int(f)))
                out.push_back(m_frames[f].rect);
        for (size_t i = 0; i < m_nodes.size(); ++i)
            if (!m_nodes[i].fixed && staysPut(m_nodes[i].parent))
                out.push_back(m_nodes[i].box);
        m_work += qint64(m_nodes.size() + m_frames.size());
        return out;
    }
    // Whether what moves in Frame f is in a Frame where it does not fit.
    bool staysPut(int f) const {
        const int home = f < 0 ? -1 : m_frames[size_t(f)].home;
        return home >= 0 && m_frames[size_t(home)].stays;
    }

    // The level of a Frame that stays, or of the top.
    Level levelOf(int index, std::vector<int> &units, bool anchored) {
        Level level = newLevel();
        level.anchored = anchored;
        level.obstacles = obstaclesOf(index);
        if (index >= 0) {
            QRectF region = m_frames[size_t(index)].rect;
            for (int up = m_frames[size_t(index)].parent; up >= 0; up = m_frames[size_t(up)].parent)
                region = region.intersected(m_frames[size_t(up)].rect);
            level.region = region.adjusted(kMinPad, std::max(kMinPad, m_options.maxPadding), -kMinPad, -kMinPad);
            std::vector<QRectF> near;
            for (const QRectF &r : level.obstacles)
                if (crowds(r, region, m_gap))
                    near.push_back(r);
            level.obstacles = near;
        }
        std::map<int, int> at; // a moving unit, by its own number; a fixed node after all of those
        std::vector<int> list;
        if (index >= 0) {
            list = m_frames[size_t(index)].nodes;
        } else {
            for (size_t i = 0; i < m_nodes.size(); ++i)
                if (m_nodes[i].parent < 0)
                    list.push_back(int(i));
        }
        for (int i : list)
            if (!m_nodes[size_t(i)].fixed)
                units.push_back(i);
        for (size_t f = 0; f < m_frames.size(); ++f)
            if (m_frames[f].block && m_frames[f].parent == index)
                units.push_back(ofFrame(int(f)));
        for (int u : units) {
            at[u] = int(level.units.size());
            level.units.push_back(unitOf(u));
        }
        std::map<int, int> fixedAt;
        const auto still = [&](int node) {
            const auto found = fixedAt.find(node);
            if (found != fixedAt.end())
                return found->second;
            const Item &item = m_nodes[size_t(node)];
            fixedAt[node] = int(level.units.size());
            QRectF room = item.now; // with the outermost Frame around it that the level is not in
            for (int up = item.parent; up >= 0 && !holds(up, index); up = m_frames[size_t(up)].parent, ++m_work)
                room = item.now.united(m_frames[size_t(up)].rect);
            level.units.push_back({item.now.width(), item.now.height(), item.now.x(), item.now.y(), true, item.selected,
                                   room.left(), room.right()});
            return fixedAt[node];
        };
        Edges edges;
        for (const Wire &w : m_wires) {
            const Place a = m_place[size_t(w.from)], b = m_place[size_t(w.to)];
            const bool aMoves = !m_nodes[size_t(w.from)].fixed && a.level == index;
            const bool bMoves = !m_nodes[size_t(w.to)].fixed && b.level == index;
            if (!aMoves && !bMoves)
                continue;
            // A Frame that stays does not look at what may still move elsewhere.
            const auto settled = [&](int node) { return index < 0 || m_nodes[size_t(node)].fixed || staysPut(m_nodes[size_t(node)].parent); };
            if ((!aMoves && !settled(w.from)) || (!bMoves && !settled(w.to)))
                continue;
            const int ua = aMoves ? at[a.unit] : still(w.from), ub = bMoves ? at[b.unit] : still(w.to);
            edges.add(ua, ub, w.fromDy + (aMoves ? offsetIn(w.from, a.unit).y() : 0), w.toDy + (bMoves ? offsetIn(w.to, b.unit).y() : 0));
        }
        m_work += qint64(m_wires.size());
        level.edges = edges.list();
        return level;
    }

    void put(const std::vector<int> &units, const std::vector<QPointF> &placed) {
        for (size_t k = 0; k < units.size(); ++k)
            putUnit(units[k], placed[k]);
    }
    void putUnit(int unit, QPointF to) {
        if (unit >= 0) {
            m_nodes[size_t(unit)].now.moveTopLeft(to);
            return;
        }
        Hold &f = m_frames[size_t(-unit - 1)];
        f.now = QRectF(to, f.size);
        for (int i : f.nodes)
            putUnit(i, to + m_nodes[size_t(i)].offset);
        for (int g : f.frames)
            putUnit(ofFrame(g), to + m_frames[size_t(g)].offset);
    }

    // The nodes that move inside a Frame that does not. Which Frames have room is found first, from
    // what never moves, so it is the same the next time; then each is laid out near where its nodes are.
    void layOutInFixedFrames() {
        std::vector<int> todo;
        for (size_t f = 0; f < m_frames.size(); ++f) {
            const Hold &hold = m_frames[f];
            if (hold.block)
                continue;
            const bool any = std::any_of(hold.nodes.begin(), hold.nodes.end(), [&](int i) { return !m_nodes[size_t(i)].fixed; })
                             || std::any_of(hold.frames.begin(), hold.frames.end(), [&](int g) { return m_frames[size_t(g)].block; });
            if (any)
                todo.push_back(int(f));
        }
        for (int round = 0;; ++round) {
            std::vector<int> full;
            for (int f : todo) {
                std::vector<int> units;
                if (round == kFitRounds || !layOut(levelOf(f, units, false), m_work))
                    full.push_back(f);
            }
            for (int f : full) {
                m_frames[size_t(f)].stays = true;
                todo.erase(std::find(todo.begin(), todo.end(), f));
            }
            if (full.empty() || todo.empty())
                break;
        }
        for (int f : todo) {
            std::vector<int> units;
            const Level near = levelOf(f, units, true);
            std::optional<std::vector<QPointF>> placed = layOut(near, m_work);
            if (!placed) {
                Level far = near;
                far.anchored = false;
                placed = layOut(far, m_work);
            }
            put(units, *placed);
        }
    }

    void layOutTop() {
        std::vector<int> units;
        const Level level = levelOf(-1, units, true);
        put(units, *layOut(level, m_work)); // no region: it always fits
    }

    void report(Result &result) const {
        for (const Item &node : m_nodes) {
            const QPointF to = flipped(node.now).topLeft(), was = flipped(node.box).topLeft();
            if (!node.fixed && (whole(to.x()) != whole(was.x()) || whole(to.y()) != whole(was.y())))
                result.moves.insert(node.id, QPointF(whole(to.x()), whole(to.y())));
        }
        for (const Hold &f : m_frames)
            if (f.block && f.now != f.rect)
                result.frames.insert(f.id, flipped(f.now));
    }
};

} // namespace

Result tidy(const QList<Node> &nodes, const QList<Link> &links, const QList<Frame> &frames, const Options &options) {
    return Tidy(nodes, links, frames, options).run();
}

} // namespace fugue::tidy
