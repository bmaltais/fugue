#include "engine/freeze.h"

#include <algorithm>

#include <QDir>
#include <QHash>
#include <QFileInfo>
#include <QJsonObject>

#include "engine/canvas_action.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"

namespace fugue {

namespace {

// The words are English and listed for the translators (en.json); the window shows them through translate("Freeze", ...).
const char *wordsOf(FreezeWhy why) {
    switch (why) {
    case FreezeWhy::UnknownNode:
        return QT_TRANSLATE_NOOP("Freeze", "There is no such node in this workflow.");
    case FreezeWhy::InsideGroup:
        return QT_TRANSLATE_NOOP("Freeze", "It is inside a group: every copy of the group would give the one frozen result.");
    case FreezeWhy::GroupInstance:
        return QT_TRANSLATE_NOOP("Freeze", "A group cannot be frozen, and neither can the nodes in it.");
    case FreezeWhy::NotShown:
        return QT_TRANSLATE_NOOP("Freeze", "It is bypassed or muted, so it shows no result. Turn that off first.");
    case FreezeWhy::NoOutputs:
        return QT_TRANSLATE_NOOP("Freeze", "It makes nothing to keep: it only shows or saves.");
    case FreezeWhy::CanvasNode:
        return QT_TRANSLATE_NOOP("Freeze", "It works on the canvas shown at each run, so an old result would be the wrong one.");
    case FreezeWhy::NoResult:
        return QT_TRANSLATE_NOOP("Freeze", "Run it first: there is no result to freeze.");
    }
    return "";
}

bool isCanvasNode(const QString &type) {
    return type == QLatin1String(canvas::regionType) || type == QLatin1String(canvas::writeType) ||
           type == QLatin1String(canvas::newType) || type == QLatin1String(canvas::selectType);
}

// Each node of the document by where it is: a top-level id, or "<group>/<inner id>" for a node of a group's definition.
QMap<QString, QString> heldByNode(const Document &document) {
    QMap<QString, QString> held;
    for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it)
        held.insert(it.key(), it->frozen);
    for (auto group = document.groups.cbegin(); group != document.groups.cend(); ++group)
        for (auto it = group->nodes.cbegin(); it != group->nodes.cend(); ++it)
            held.insert(group.key() + QLatin1Char('/') + it.key(), it->frozen);
    return held;
}

} // namespace

QString freezeCode(FreezeWhy why) {
    switch (why) {
    case FreezeWhy::UnknownNode:
        return QStringLiteral("usage");
    case FreezeWhy::InsideGroup:
        return QStringLiteral("freeze_inside_group");
    case FreezeWhy::GroupInstance:
        return QStringLiteral("freeze_group");
    case FreezeWhy::NotShown:
        return QStringLiteral("freeze_not_shown");
    case FreezeWhy::NoOutputs:
        return QStringLiteral("freeze_no_outputs");
    case FreezeWhy::CanvasNode:
        return QStringLiteral("freeze_canvas_node");
    case FreezeWhy::NoResult:
        return QStringLiteral("freeze_no_result");
    }
    return {};
}

FreezeChoice FreezeChoice::refused(FreezeWhy why) {
    return FreezeChoice(FreezeRefusal{why, QString::fromUtf8(wordsOf(why))});
}

FreezeChoice chooseFreeze(const FreezeAsk &ask, const Registry *registry, const ResultCache &cache) {
    const Document &document = *ask.document;
    if (ask.node.contains(QLatin1Char('/')))
        return FreezeChoice::refused(FreezeWhy::InsideGroup);
    const auto found = document.graph.nodes.constFind(ask.node);
    if (found == document.graph.nodes.constEnd())
        return FreezeChoice::refused(FreezeWhy::UnknownNode);
    const Node &node = *found;
    if (document.group(node.type))
        return FreezeChoice::refused(FreezeWhy::GroupInstance);
    if (node.mode != NodeMode::Normal)
        return FreezeChoice::refused(FreezeWhy::NotShown);
    if (isCanvasNode(node.type))
        return FreezeChoice::refused(FreezeWhy::CanvasNode);
    if (const NodeType *type = registry ? registry->nodeType(node.type) : nullptr; type && type->outputs.isEmpty())
        return FreezeChoice::refused(FreezeWhy::NoOutputs);
    for (const QString &key : {ask.shownKey, ask.checkKey})
        if (!key.isEmpty() && cache.contains(key))
            return FreezeChoice::key(key);
    return FreezeChoice::refused(FreezeWhy::NoResult);
}

QString lastRunKey(const QString &runsRoot, const QString &workflow, const QString &node, const ResultCache &cache) {
    if (workflow.isEmpty())
        return {};
    // Run ids sort by start time (newRunId): the newest first, and only the newest run of this workflow counts.
    QStringList ids = QDir(runsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    constexpr int looked = 200;
    int seen = 0;
    for (auto id = ids.crbegin(); id != ids.crend() && seen < looked; ++id, ++seen) {
        const Result<RunFolder> folder = RunFolder::open(runsRoot, *id);
        if (!folder)
            continue;
        const QJsonObject state = folder->state();
        if (state.value("workflow").toObject().value("path").toString() != workflow)
            continue;
        const QString key = state.value("nodes").toObject().value(node).toObject().value("key").toString();
        return !key.isEmpty() && cache.contains(key) ? key : QString();
    }
    return {};
}

QSet<QString> frozenKeys(const Document &document) {
    QSet<QString> keys;
    const QMap<QString, QString> held = heldByNode(document);
    for (const QString &key : held)
        if (!key.isEmpty())
            keys.insert(key);
    return keys;
}

FrozenChange frozenChange(const Document &before, const Document &after) {
    const QMap<QString, QString> was = heldByNode(before);
    const QMap<QString, QString> now = heldByNode(after);
    const QSet<QString> keptNow = frozenKeys(after);
    FrozenChange change;
    // A node that holds a key now and did not before (frozen, pasted, back from a delete or an undo): its key gets its marker, also
    // when another node held the key, whose marker a hand-written document may lack.
    for (auto it = now.cbegin(); it != now.cend(); ++it)
        if (!it.value().isEmpty() && was.value(it.key()) != it.value() && !change.joined.contains(it.value()))
            change.joined << it.value();
    // A key is let go when a node that is still there stops holding it; a node that is gone keeps the key's marker.
    for (auto it = was.cbegin(); it != was.cend(); ++it) {
        if (it.value().isEmpty() || keptNow.contains(it.value()) || !now.contains(it.key()))
            continue;
        if (!change.released.contains(it.value()))
            change.released << it.value();
    }
    change.joined.sort();
    change.released.sort();
    return change;
}

bool heldByAnotherFile(const ResultCache &cache, const QString &key, const QString &except) {
    const QString own = except.isEmpty() ? QString() : QFileInfo(except).absoluteFilePath();
    QSet<QString> looked;
    for (const UsedBy &user : cache.usersOf(key)) {
        if (user.workflow.isEmpty() || user.workflow == own || looked.contains(user.workflow))
            continue;
        looked.insert(user.workflow);
        const Result<Document> document = Document::loadFile(user.workflow);
        if (document && frozenKeys(*document).contains(key))
            return true;
    }
    return false;
}

void settleFrozen(ResultCache &cache, const FrozenChange &change, const QString &file,
                  const std::function<bool(const QString &key)> &heldElsewhere) {
    for (const QString &key : change.joined)
        cache.freeze(key); // no record, no marker: the run warns instead
    for (const QString &key : change.released) {
        if (heldElsewhere && heldElsewhere(key))
            continue;
        if (!heldByAnotherFile(cache, key, file))
            cache.unfreeze(key);
    }
}

bool FrozenResult::heldByAFile() const {
    return std::any_of(users.cbegin(), users.cend(), [](const FrozenUser &user) { return user.holder == FrozenHolder::Holds; });
}

QList<FrozenResult> frozenResults(const ResultCache &cache) {
    QList<FrozenResult> list;
    QHash<QString, QSet<QString>> held; // workflow file -> the keys it holds (a file is read once)
    for (const QString &key : cache.frozen()) {
        FrozenResult result;
        result.key = key;
        const std::optional<CacheEntry> entry = cache.entryOf(key);
        result.hasRecord = entry.has_value();
        if (entry) {
            result.type = entry->type;
            result.size = entry->size;
            result.lastUsed = entry->lastUsed;
            for (const UsedBy &user : entry->usedBy) {
                if (user.workflow.isEmpty())
                    continue;
                FrozenUser each{user.workflow, user.node, FrozenHolder::FileGone};
                if (QFileInfo::exists(user.workflow)) {
                    if (!held.contains(user.workflow)) {
                        const Result<Document> document = Document::loadFile(user.workflow);
                        held.insert(user.workflow, document ? frozenKeys(*document) : QSet<QString>());
                    }
                    each.holder = held.value(user.workflow).contains(key) ? FrozenHolder::Holds : FrozenHolder::NotHeld;
                }
                result.users.append(each);
            }
        }
        list.append(result);
    }
    return list;
}

bool setFrozen(Document &document, const QString &id, const QString &key) {
    const auto found = document.graph.nodes.find(id);
    if (found == document.graph.nodes.end())
        return false;
    found->frozen = key;
    return true;
}

} // namespace fugue
