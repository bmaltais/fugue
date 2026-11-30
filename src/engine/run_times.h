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
#include <QMutex>
#include <QString>
#include <QStringList>

#include <optional>

namespace fugue {

struct CompiledGraph;
struct GraphCheck;
class Registry;

class RunTimes {
public:
    explicit RunTimes(QString path = defaultPath());
    static QString defaultPath();

    // Keeps `seconds` as the latest time of `key`. At most kKeys keys: the oldest go.
    void record(const QString &key, double seconds);
    // The median of the last kKept times; nothing when there is none.
    std::optional<double> expected(const QString &key) const;

    static constexpr int kKept = 5;
    static constexpr int kKeys = 500;

private:
    const QJsonObject &read() const; // under m_mutex

    QString m_path;
    mutable QMutex m_mutex;
    mutable QJsonObject m_read;
    mutable QDateTime m_readTime;
    mutable qint64 m_readSize = -1;
};

// What names one node's work, for RunTimes. `place` is the provider instance the node is routed to ("" for none).
QString runTimeKey(const CompiledGraph &graph, const QString &path, const Registry &registry, const QString &place);

struct RunTimeEstimate {
    double seconds = 0;   // the expected times of the nodes that would run and have a history, added
    int nodes = 0;        // the nodes that would run
    int known = 0;        // of those, the ones with a history
    QStringList unknown;  // the path ids of the others

    // Nothing to say: some node would run and none has a history.
    bool hasEstimate() const { return nodes == 0 || known > 0; }
    // Some node that would run has no history: `seconds` is at least what it says.
    bool atLeast() const { return known < nodes; }

    // {"seconds", "nodes", "known", "at_least", "unknown": [path ids]}
    QJsonObject toJson() const;
    // "about 40 s" / "at least about 40 s" / "nothing to run: every node is cached", for the command line.
    QString line() const;
};

// The estimate of a check. `times` reads the histories.
RunTimeEstimate estimateRunTime(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, const RunTimes &times);

// A time as a person reads it, rounded as far as the estimate is good: "under 1 s", "40 s", "2 min", "1 h 20 min".
QString roughDuration(double seconds);

} // namespace fugue
