#pragma once

// The result cache on disk (spec 10): what each node produced, by cache key,
// so a node whose key is unchanged does not run again.
//
// Under the root (~/.cache/fugue/results/):
//   keys/<hex>.json     one record per key: the node type, its outputs (plain
//                       values, and media or data handles by content hash),
//                       sizes, the last-used time and `used_by`
//   blobs/<hex>.<ext>   the files, once per content hash, read-only
//   frozen/<hex>/       one small file per holder of a frozen result (10.4), named by the sha256 of who holds it
// <hex> is the key or content hash without its "sha256:" prefix.
//
// A key is made by cacheKey() from the parts 10.1 lists; the scheduler gathers
// them. The cache itself never looks inside a key.
//
// Not thread-safe: use one ResultCache from one thread. Records are replaced
// atomically, so another process reading the store sees whole files.

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

#include "engine/clock.h"
#include "engine/result.h"
#include "engine/value.h"
#include "engine/version.h"

namespace fugue {

class FileHashes;
class RwLock;

// The parts of a node's cache key (10.1).
struct KeyParts {
    QString type;    // the installed node type id
    Version version; // and its version
    QString pack;    // the pack id it came from
    QString packVersion; // empty until packs carry versions (M3)
    // Every input by name, as Value::identity(): a literal's value, the content
    // of an upstream output, a resource handle's identity hash. A file an
    // input names by path is {"file": <content hash>}.
    QJsonObject inputs;
    // Provider nodes only: the engine id and the identity of the model resolved.
    QString engine;
    QString model;
    // What else the kernel says decides the answer (ProviderKernel::keyExtra, NodeKernel::keyExtra).
    QString extra;
    // Only for a node type with `deterministic: false`: the run id.
    QString run;
};

// "sha256:<hex>" of the canonical JSON of the parts.
QString cacheKey(const KeyParts &parts);

// Who produced or reused a result: a workflow file and a node path id.
struct UsedBy {
    QString workflow; // absolute path, or empty for a graph run without a file
    QString node;

    bool operator==(const UsedBy &o) const { return workflow == o.workflow && node == o.node; }
};

// One record, for the cache views (`fugue cache status`, 10.3's size view).
struct CacheEntry {
    QString key;
    QString type;       // node type id
    qint64 size = 0;    // bytes of the blobs it refers to
    QDateTime lastUsed; // UTC
    QList<UsedBy> usedBy;
    bool frozen = false;
    QString keptOn; // the paired host some of its files stay on (engine/remote_data.h), else empty
};

// Who holds a frozen result (10.4): a workflow file or an open document that was never saved. `id` says who; `note` is what the cache
// view needs to judge it later (engine/freeze.h makes both).
struct Holder {
    QString id;
    QString note;
    bool renews = false; // the note says who holds it now (a process), so a later hold writes it again; else the first one stands
};

class ResultCache {
public:
    static constexpr qint64 defaultLimit = 10LL * 1000 * 1000 * 1000; // 10 GB (10.5)
    static constexpr qint64 gracePeriodSeconds = 7 * 24 * 3600;       // 7 days (10.5)

    struct Options {
        qint64 limitBytes = defaultLimit;
        // The time source for last-used times and grace periods; the system
        // clock when unset. Tests pass a fake one.
        Clock clock;
        // For a test: called just before a file is moved into blobs/ as a new blob, so it can make another
        // store's blob appear at that moment.
        std::function<void(const QString &blob)> beforeBlobMove;
        // For a test: called in lookup() after the record was read and its files found, before its use is written back, so another run
        // (or a drop of host files) can act in that gap.
        std::function<void(const QString &key)> beforeLookupWrite;
    };

    // $XDG_CACHE_HOME/fugue/results (~/.cache/fugue/results).
    static QString defaultRoot();

    explicit ResultCache(QString root);
    ResultCache(QString root, Options options);

    QString root() const { return m_root; }
    // The size limit evict() keeps to; 0 or less is no limit. The settings can change it between
    // runs (spec 10.5, cache_results_gb).
    void setLimit(qint64 bytes) { m_options.limitBytes = bytes; }
    qint64 limit() const { return m_options.limitBytes; }

    // Records a finished node's outputs under `key` and returns them as they
    // are to be passed on. Each media or data file that lies inside `nodeDir`
    // is moved into blobs/ and a hard link is left in its place (9.7); the
    // value returned carries the store's path. A file anywhere else (a
    // user's file, a file a Save node wrote, a store blob passed through) is
    // left alone and recorded by path and hash. Media handles must have a
    // file and a hash already (MediaHandle::saved).
    // `madeWith` marks a result made with a host's file that was not verified (#814, host_models.h hostFileMark): dropMadeWith() finds it.
    Result<Values> store(const QString &key, const QString &nodeType, const Values &outputs,
                         const QString &nodeDir, const UsedBy &by, FileHashes &hashes, const QStringList &madeWith = {});
    // Removes every record made with the marked host file (it turned out not to be the workflow's, #814). A frozen one is kept, marked and
    // counted: a freeze is the person's, and Fugue never removes a frozen result (10.4); it goes with its last holder. The mark stays dropped (a tombstone,
    // dropped/<hash of the mark>, for kDroppedDays), so a record stored with it afterwards (a node that ended after the host's hash came
    // back) is removed as it is written.
    struct Dropped {
        QStringList keys;
        int frozenKept = 0;
    };
    Dropped dropMadeWith(const QString &mark);
    bool isDropped(const QString &mark) const;
    static constexpr int kDroppedDays = 30; // as long as Fugue keeps a use that waits for its hash (HostModelCache)

    // The outputs recorded under `key`, or nothing. A record whose file is
    // gone or no longer has the recorded content is a miss, and is removed unless it is frozen.
    // lookup() also marks the result used now, by `by`; peek() changes nothing.
    std::optional<Values> lookup(const QString &key, const UsedBy &by, FileHashes &hashes);
    std::optional<Values> peek(const QString &key, FileHashes &hashes) const;
    bool contains(const QString &key) const;

    // Freeze (10.4): a result somebody holds is never evicted, cleared or collected. Each holder has a file of its own, so adding and
    // removing one is idempotent and never races with another holder; the last one to go takes the folder with it. engine/freeze.h says who
    // holds, and when.
    // A key that is not "sha256:" and 64 hex digits (a hand-written `frozen`) is no key: nothing is read or written about it, so a
    // document can never name a file outside the store. A plain file at frozen/<hex> is no holder.
    static bool isKey(const QString &key);
    // False when there is no record for the key, or the file cannot be written. A holder that is there already keeps its note (Holder::renews).
    bool hold(const QString &key, const Holder &holder);
    // A result made with a host's file that turned out wrong (dropMadeWith) goes when its last holder does.
    void letGo(const QString &key, const QString &holderId);
    QList<Holder> holders(const QString &key) const; // by file name; an unreadable one is "?" and its file's name
    bool isFrozen(const QString &key) const;
    QStringList frozen() const; // keys somebody holds, sorted; includes those whose record is gone
    // The record under `key` as entries() lists it; none when there is no record.
    std::optional<CacheEntry> entryOf(const QString &key) const;

    // Every record, least recently used first.
    QList<CacheEntry> entries() const;
    // Bytes of all blobs, and how many files they are.
    qint64 size() const;
    int blobCount() const;

    // Over the size limit, removes the least recently used records that are
    // not frozen, and the blobs nothing refers to any more, until the store
    // fits (10.5). Returns the keys removed.
    QStringList evict();
    // The eviction at a run's end (10.5), for the caller that started the run. Eviction removes files a run on
    // another lane may be reading, so it waits for the last run to end: `store` (the caller's hold of the store,
    // rw_lock.h) is let go first, then taken alone, once. Taken: evict(), and `evict.due` goes. Refused: nothing
    // is removed (the store may stay over its limit until the last run ends), and a store over twice its limit
    // leaves the file `evict.due` beside the store's lock, for what decides whether another run may start. A store whose lock cannot
    // be had at all (rw_lock.h, Alone::Cannot) is refused too, and leaves no marker (it would never be settled).
    // Returns the keys removed.
    QStringList evictAtRunEnd(RwLock &store);
    // What a run in an instance's lane meets before it starts (run_lane.h): the marker of a store left over its limit. With no marker: true, and
    // nothing is touched. With one: takes the store alone, once (rw_lock.h), evicts to the limit, removes the marker and lets go: true. Another
    // holds the store: false, nothing is changed, and the run waits and asks again; a marker a refused run wrote after the last run evicted
    // is settled the same way, whatever the size now. A store that cannot be locked at all: the marker goes, nothing is evicted, and true
    // (no run waits for a lock nobody can take).
    bool settleEvictDue();
    // The marker file: `<the folder holding the results folder>/evict.due`. It goes wherever the store is brought under its limit
    // (evict, clearing, garbage collection); one that stays (a refused run wrote it after the last run had evicted) is settled by
    // the next run that meets it (evictAtRunEnd takes the store alone, tries once, and removes it).
    QString evictDuePath() const;

    // Clear all, one workflow's results, or one node's (10.5). A result
    // another workflow or node also uses only loses its `used_by` line.
    // Frozen results are kept. Returns the keys removed.
    QStringList clear(const QString &workflow = {}, const QString &node = {});

    // The same with one more filter, and a dry run: what `fugue cache clear` and the Cache page
    // ask. A record is a candidate when `usedBefore` is unset or it was last used before it.
    struct ClearFilter {
        QString workflow;
        QString node;
        QDateTime usedBefore;
    };
    struct Cleared {
        QStringList keys;  // the records removed (or, in a dry run, that would be), sorted
        qint64 bytes = 0;  // the blobs that go with them: those no other record refers to
    };
    Cleared clearMatching(const ClearFilter &filter, bool dryRun);

    // Garbage collection (10.5): removes key records whose files are gone,
    // and blobs no record refers to that are older than the grace period.
    void collectGarbage();

private:
    struct Record;
    CacheEntry describe(const Record &record) const;
    QString keyPath(const QString &key) const;
    QString frozenDir(const QString &key) const;
    QString blobsDir() const;
    QDateTime now() const;
    std::optional<Record> read(const QString &key) const;
    bool write(const Record &record) const;
    QList<Record> records() const;
    // Asks at the last moment: a result frozen since the caller looked stays. False when it did.
    bool removeUnlessFrozen(const QString &key) const;
    void removeUnreferencedBlobs(const QDateTime &olderThan) const;
    // Removes `evict.due` when the store fits its limit (or has none): evict, a clear and garbage collection all call it.
    void forgetEvictDueIfFits() const;
    std::optional<Values> resolve(const Record &record, FileHashes &hashes) const;

    QString m_root;
    Options m_options;
};

} // namespace fugue
