#pragma once

// Freeze (spec 10.4): a person keeps the result a node shows. The node stores the key of that result (`frozen`, 4.2)
// and the cache holds a marker for the key (ResultCache::freeze), so the result is never evicted or cleared and the
// scheduler serves it whatever changes upstream. This file is the one place that decides what a freeze is and how the
// document and the markers stay together; the window (canvas_runs.cpp) and the CLI (`fugue workflow freeze`) call it.
//
// What is frozen (chooseFreeze). The result the node shows: the key its last run ended with (a randomized seed, or a node
// with `deterministic: false`, has a key only there), when the cache still has that record; else the key of the check
// (GraphCheck::keys) when the cache has it; else a refusal in words, "Run it first". A node whose shown result is stale
// may be frozen: that is the point. Refused with a code and words (FreezeWhy), nothing written:
//   - a node inside a group definition (path id with a `/`), and a group instance: one definition would serve one result to
//     every copy of the group. A document that already carries `frozen` there keeps working as it does;
//   - a bypassed or muted node: it shows no result, and a frozen key on it is not served (the compiler leaves the node
//     out), so the freeze would do nothing visible. Turn the mode off first;
//   - a node that makes no output (Save Image, Preview): there is nothing to keep, and a frozen sink would skip its write;
//   - a Canvas Region, Write, New or Select: a run binds them to the shown canvas, so an old result is the wrong one
//     (canvas_action.h refuses a document that freezes them as well).
//
// The markers follow the document by this table (frozenChange + settleFrozen). A marker is a lease the documents hold; every
// step is idempotent (ResultCache::freeze and unfreeze change nothing a second time), so a repeated or interrupted step ends in
// the same state. A marker left behind is allowed (the cache view lists it and releases it); a result lost to a missing
// marker is not.
//
//   What happens                                         Document                         Marker
//   Freeze, redo of Freeze                               the node holds K                 made (when the record exists)
//   Undo of Unfreeze, undo of Delete, paste, clone       a node holds K                   made
//   Unfreeze, redo of Unfreeze, undo of Freeze           the node stops holding K         released, unless another node of the
//                                                                                         document, of another open document or of
//                                                                                         a workflow file the record's used_by names
//                                                                                         still holds K
//   Delete of the node, Clear workflow, closing          the node is gone                 kept: nothing says the person is done
//                                                                                         with the result (`fugue cache frozen`
//                                                                                         lists it, `fugue cache release` frees it)
//   Two nodes, or two workflows, hold one K              both name K                      one marker: released with the last holder
//   A real run serves K (the scheduler)                  a hand-written or received       made, so the document is protected from
//                                                        `frozen` K                       its first run
//   A dry check, opening a file                          any                              nothing written
//   The record under K is gone                           the node holds K                 none made; the run warns frozen_result_missing
//
// One case loses a result: an Unfreeze that was not saved, whose file on disk still names K, then the file is reopened
// without saving and K was evicted before its next run. The person had unfrozen it; the open document is the truth.
//
// Nothing here may fail an edit: the window calls settleFrozen after the document changed and ignores a marker that cannot
// be written.

#include <QDateTime>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <variant>

#include "engine/document.h"

namespace fugue {

class Registry;
class ResultCache;

enum class FreezeWhy {
    UnknownNode,   // `usage`: the document has no such node
    InsideGroup,   // `freeze_inside_group`
    GroupInstance, // `freeze_group`
    NotShown,      // `freeze_not_shown`: bypassed or muted
    NoOutputs,     // `freeze_no_outputs`
    CanvasNode,    // `freeze_canvas_node`
    NoResult,      // `freeze_no_result`: no key whose record the cache has
};
// The code of the CLI's error and `--json`.
QString freezeCode(FreezeWhy why);

struct FreezeRefusal {
    FreezeWhy why = FreezeWhy::NoResult;
    QString words; // English; the window translates it (context "Freeze"), the CLI prints it
};

// The key to freeze, or why not.
class FreezeChoice {
public:
    static FreezeChoice key(QString key) { return FreezeChoice(std::move(key)); }
    static FreezeChoice refused(FreezeWhy why);

    bool ok() const { return std::holds_alternative<QString>(m_value); }
    const QString &key() const { return std::get<QString>(m_value); }           // only when ok()
    const FreezeRefusal &refusal() const { return std::get<FreezeRefusal>(m_value); } // only when !ok()

private:
    explicit FreezeChoice(QString key) : m_value(std::move(key)) {}
    explicit FreezeChoice(FreezeRefusal refusal) : m_value(std::move(refusal)) {}
    std::variant<QString, FreezeRefusal> m_value;
};

struct FreezeAsk {
    const Document *document = nullptr; // the whole workflow
    QString node;      // the node's path id: `g7/first` is inside a group
    QString shownKey;  // the key its last run ended with, or empty
    QString checkKey;  // the key the check made for it (GraphCheck::keys), or empty
};

// Only decides; nothing is written.
// `registry` tells which node types make no output; null knows no types (the check of outputs is left out).
FreezeChoice chooseFreeze(const FreezeAsk &ask, const Registry *registry, const ResultCache &cache);

// The key of the node's result in the newest run of `workflow` whose run record names one and whose record the cache has, else
// empty. For a file: the window has the last run in memory.
QString lastRunKey(const QString &runsRoot, const QString &workflow, const QString &node, const ResultCache &cache);

// Every key a node of the document holds, the nodes of group definitions too.
QSet<QString> frozenKeys(const Document &document);

// What an edit did to the keys the document holds (the table above).
struct FrozenChange {
    QStringList joined;   // keys a node holds now and did not before (a new node, a changed one): make their markers
    QStringList released; // keys a node that is still there stopped holding, and none holds now: release their markers
    bool isEmpty() const { return joined.isEmpty() && released.isEmpty(); }
};
FrozenChange frozenChange(const Document &before, const Document &after);

// Whether a workflow file other than `except` that the record under `key` names (used_by) holds `key` on a node.
bool heldByAnotherFile(const ResultCache &cache, const QString &key, const QString &except);

// Makes the markers say what the change says. `heldElsewhere(key)` tells whether something outside the changed document (another
// open document) holds the key: a released key it holds keeps its marker; a workflow file the record names is looked at here
// (`file` is the changed document's own, which does not count). Never fails: a marker that cannot be written is left.
void settleFrozen(ResultCache &cache, const FrozenChange &change, const QString &file,
                  const std::function<bool(const QString &key)> &heldElsewhere = {});

// The cache view (10.4 "lists frozen results so one left by a deleted workflow can be released"): each marker, with what its record says
// and whether the workflows that made or served it still hold it.
enum class FrozenHolder {
    Holds,    // the workflow file names the key on a node
    NotHeld,  // the file is there and does not
    FileGone, // the file is not there any more
};
struct FrozenUser {
    QString workflow;
    QString node;
    FrozenHolder holder = FrozenHolder::NotHeld;
};
struct FrozenResult {
    QString key;
    QString type;            // empty when the record is gone
    qint64 size = 0;
    QDateTime lastUsed;
    bool hasRecord = true;   // false: a marker whose record is gone (it protects nothing)
    QList<FrozenUser> users; // each workflow and node the record names
    bool heldByAFile() const;
};
QList<FrozenResult> frozenResults(const ResultCache &cache);

// Sets (or, with an empty key, clears) the `frozen` of the top-level node `id` of `document`. False when there is no such node.
bool setFrozen(Document &document, const QString &id, const QString &key);

} // namespace fugue
