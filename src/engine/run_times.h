#pragma once

// How long a run will take, from the runs before it (#603, spec 8.11). Known before a run, from what the check (checkGraph)
// already knows: which nodes would run (the stale ones; a cached node costs nothing), and where each is routed.
//
// Each node that ends (node.done) gives its time to a RunTimes store under a key: the node's type, the place it ran (the
// provider instance that served it; empty for this computer's own kernels), its model files (each by resource and name),
// the size written on it or on the latent it reads, its frames and its steps. The key reads only the graph and the route,
// so the check and the run make the same one; a size or a step that comes by a link from another node's result is not
// known before the run, and the key leaves it out on both sides. The prediction of #601 is not in the key: a run does not
// make it, and a run's recorded key must be the one the check makes.
//
// The store keeps the last few times of each key (kKept) in `run_times.json` of the state folder, which every Fugue
// process shares: a record reads the file again before it writes, and a lookup reads it only when it changed since. What
// a key is expected to take is the median of those, so one slow run (a cold model load) does not set it.
//
// The estimate is the sum of the expected times of the nodes that would run. It does not model overlap between nodes on
// several places (they would take less, never more), and a node with no history leaves it "at least" what the others add.
// A run that would run nothing (every node cached) is estimated at once: it takes no time worth saying.

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QMutex>
#include <QPair>
#include <QString>
#include <QStringList>

#include <optional>

namespace fugue {

struct CompiledGraph;
struct GraphCheck;
class Registry;

class RunTimes {
public:
    explicit RunTimes(QString path = defaultPath(), int keys = kKeys);
    static QString defaultPath();

    // Keeps each (key, seconds) as the latest time of its key, in one read-merge-write of the file. At most `keys` keys: the oldest go.
    void recordAll(const QList<QPair<QString, double>> &samples);
    void record(const QString &key, double seconds) { recordAll({{key, seconds}}); }
    // The median of the last kKept times; nothing when there is none.
    std::optional<double> expected(const QString &key) const;
    // The numbers kept of a key, the newest last; none when there are none, or the file cannot be read.
    QList<double> kept(const QString &key) const;

    static constexpr int kKept = 5;
    static constexpr int kKeys = 500;

private:
    const QJsonObject &read() const; // under m_mutex

    QString m_path;
    int m_keys;
    mutable QMutex m_mutex;
    mutable QJsonObject m_read;
    mutable QDateTime m_readTime;
    mutable qint64 m_readSize = -1;
};

// What names one node's work, for RunTimes. `place` is the provider instance the node is routed to ("" for none).
QString runTimeKey(const CompiledGraph &graph, const QString &path, const Registry &registry, const QString &place);

// A text model's speed (tokens per second) at a place, and how many tokens a node type's answers have: kept in the same store (a key's
// numbers, whatever they count), from each finished answer (#837). A text node with no time of its own yet is expected to take the
// tokens its type writes (at most its Longest answer) at the speed of the model it is routed to.
// The names in a key have their `|` escaped, so two pairs of names never share one; a key over 1 KB is empty, which keeps and finds nothing.
QString textRateKey(const QString &place, const QString &model);
// What the model's answers there were like with thinking asked for or not (#837): 1 for one with unmarked thinking in it, 0 for one with none
// (ProviderKernel::thoughtUnmarked). What a run may show of the next one while it is written (ProviderKernel::writing).
QString textThinkingKey(const QString &place, const QString &model, bool thinking);
QString textTokensKey(const QString &type);

struct RunTimeEstimate {
    double seconds = 0;   // the expected times of the nodes that would run and have a history, added (each times its items)
    int nodes = 0;        // the nodes that would run
    int known = 0;        // of those, the ones with a history
    int cached = 0;       // the nodes served from the cache
    QStringList unknown;  // the path ids of the nodes with no history
    QStringList uncounted; // the path ids of the nodes whose number of items is not known before the run (counted as one)
    // Each node with a history, for its card's footer (#758): one that would run, its expected time (times its items); a cached one, what its
    // work takes (not added to `seconds`).
    QMap<QString, double> perNode;

    // Something to say: some node would run and one has a history, or nothing would run because the cache has the nodes (not
    // because there is none, or none is run: no sink, all bypassed, frozen, failed).
    bool hasEstimate() const { return nodes == 0 ? cached > 0 : known > 0; }
    // `seconds` is at least what it says: a node has no history, or its items are not counted.
    bool atLeast() const { return known < nodes || !uncounted.isEmpty(); }

    // {"seconds", "nodes", "known", "at_least", "unknown": [path ids], "uncounted": [path ids], "node_seconds": {path id: seconds}}
    QJsonObject toJson() const;
    // "about 40 s" / "at least 40 s" / "nothing to run: every node is cached", for the command line.
    QString line() const;
};

// How many items each node has in all (a list it maps over, times its Count), and how many of them would run (the check's plan: the
// cached ones are not counted), by path id; nothing for a node whose count only a run knows. What the time and the cost estimates both
// multiply by. A node with no entry counts as one item.
struct ItemCounts {
    QMap<QString, std::optional<int>> total;
    QMap<QString, std::optional<int>> toRun;
};
ItemCounts countItems(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry);

// The estimate of a check. `times` reads the histories.
RunTimeEstimate estimateRunTime(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, const RunTimes &times);

// A time as a person reads it, rounded as far as the estimate is good: "under 1 s", "40 s", "2 min", "1 h 20 min".
QString roughDuration(double seconds);

} // namespace fugue
