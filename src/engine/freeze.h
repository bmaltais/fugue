#pragma once

// Freeze (spec 10.4): a person keeps the result a node shows. The node stores the key of that result (`frozen`, 4.2) and the
// document holds the key in the cache (ResultCache::hold), so the result is never evicted or cleared and the scheduler serves it
// whatever changes upstream. This file is the one place that decides what a freeze is and who holds one; the window
// (canvas_runs.cpp) and the CLI (cli/freeze.cpp) call it. Spec 10.4 has the rules: what is frozen, what is refused, and the table of
// when a document takes hold of a key and when it lets go.

#include <QDateTime>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>

#include "engine/document.h"
#include "engine/result_cache.h"

namespace fugue {

class Registry;

// --- what is frozen ---

// The key to freeze, or why not: a code (`--json`, spec 13.3) and English words, which the window translates (context "Freeze").
struct FreezeChoice {
    QString key;
    QString code;  // empty: the key is good
    QString words; // may hold %1, for `host`
    QString host;

    bool ok() const { return code.isEmpty(); }
    QString text() const { return host.isEmpty() ? words : words.arg(host); }
};

struct FreezeAsk {
    const Document *document = nullptr; // the whole workflow
    QString node;      // the node's path id: `g7/first` is inside a group
    QString shownKey;  // the key its last run ended with, or empty
    QString checkKey;  // the key the check made for it (GraphCheck::keys), or empty; only asked when there is no shown key
};

// Only decides; nothing is written.
// `registry` tells which node types are sinks or make no output; null knows no types.
FreezeChoice chooseFreeze(const FreezeAsk &ask, const Registry *registry, const ResultCache &cache);

// Whether `frozen` names a result the cache has and that is of the node's type: what a run serves.
bool frozenIsThere(const QString &frozen, const QString &type, const ResultCache &cache);
// The type id the cache records a node's results under (an alias is the type it names).
QString recordType(const Node &node, const Registry *registry);

// The key of the node's result in the newest run of `workflow` that ended the node (done, cached or frozen), else empty; a run that
// waits, was cancelled before it, or ran another part says nothing about it. For a file: the window has the last run in memory.
QString lastRunKey(const QString &runsRoot, const QString &workflow, const QString &node);

// Every key a node of the document holds, the nodes of group definitions too.
QSet<QString> frozenKeys(const Document &document);

// --- who holds it ---

// A saved workflow: its canonical path, and where its drive is mounted (empty when the file is not there, and then nothing is known of it
// once it is gone). Reads the file system: at open, save and rename, or off the window's thread.
Holder fileHolder(const QString &path);
Holder untitledHolder(const QString &tab);     // an open document never saved: the tab's id, in this process

// Where the drive a file is on is mounted, read from the file system; a test puts its own in place (a drive that is away, or that
// stalls), and an empty one puts the file system's back.
void setMountLookup(std::function<QString(const QString &path)> lookup);

// A document was saved as `holder`: it holds `keys` and nothing else. The keys it could not take hold of.
QSet<QString> settleHolder(ResultCache &cache, const Holder &holder, const QSet<QString> &keys);
void letGoExcept(ResultCache &cache, const Holder &holder, const QSet<QString> &keys);
// Fugue renamed a workflow file: the new path holds what the old one did. One that cannot be held stays the old one's.
void moveHolder(ResultCache &cache, const Holder &was, const Holder &now);

// --- the cache view (reads the holders' files: on a worker thread only) ---

enum class HolderState {
    Holds,    // the file names the key on a node
    NotHeld,  // the file is there and does not
    FileGone, // the file is not there any more; an untitled document whose Fugue has ended
    Unknown,  // it cannot be told: unreadable, not a workflow this Fugue reads, its drive not mounted, or open in another Fugue
};
QString holderStateName(HolderState state); // `holds`, `not_held`, `file_gone`, `unknown`

struct FrozenHolder {
    Holder holder;
    HolderState state = HolderState::Unknown;
};
struct FrozenResult {
    QString key;
    QString type;          // empty when the record is gone
    qint64 size = 0;
    QDateTime lastUsed;
    bool hasRecord = true; // false: it protects nothing
    bool open = false;     // an open document, or a recovery copy of one, has the key
    bool unsavedUnread = false; // a recovery copy cannot be read: it may have any key
    QList<FrozenHolder> holders;

    // Nothing that could be told of still holds it.
    bool releasable() const;
};
// `open`: the keys of the documents open in this window. `recoveryDir`: the copies kept of unsaved work (11.3), whose keys count as open.
// `stop` ends the look before the next holder, with nothing.
QList<FrozenResult> frozenResults(const ResultCache &cache, const QSet<QString> &open, const QString &recoveryDir,
                                  const std::atomic<bool> *stop = nullptr);
// Lets go for the holders that were looked at; one that came since keeps the result.
void releaseFrozen(ResultCache &cache, const FrozenResult &result);

} // namespace fugue
