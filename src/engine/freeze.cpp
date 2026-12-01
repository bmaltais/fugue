#include "engine/freeze.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <memory>
#include <sys/stat.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonObject>
#include <QMutex>
#include <QStorageInfo>

#include "engine/canvas_action.h"
#include "engine/file_roots.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/run_folder.h"

namespace fugue {

namespace {

const QLatin1String untitledPrefix("untitled:");

// The words are English and listed for the translators (en.json); the window shows them through translate("Freeze", ...).
FreezeChoice refuse(const char *code, const char *words, const QString &host = {}) {
    return FreezeChoice{{}, QString::fromLatin1(code), QString::fromUtf8(words), host};
}

bool isCanvasNode(const QString &type) {
    return type == QLatin1String(canvas::regionType) || type == QLatin1String(canvas::writeType) ||
           type == QLatin1String(canvas::newType) || type == QLatin1String(canvas::selectType);
}

} // namespace

QString recordType(const Node &node, const Registry *registry) {
    const NodeType *type = registry ? registry->nodeType(node.type) : nullptr;
    return type ? type->id : node.type;
}

FreezeChoice chooseFreeze(const FreezeAsk &ask, const Registry *registry, const ResultCache &cache) {
    const Document &document = *ask.document;
    if (ask.node.contains(QLatin1Char('/')))
        return refuse("freeze_inside_group", QT_TRANSLATE_NOOP("Freeze", "It is inside a group: every copy of the group would give the one frozen result."));
    const auto found = document.graph.nodes.constFind(ask.node);
    if (found == document.graph.nodes.constEnd())
        return refuse("usage", QT_TRANSLATE_NOOP("Freeze", "There is no such node in this workflow."));
    const Node &node = *found;
    if (document.group(node.type))
        return refuse("freeze_group", QT_TRANSLATE_NOOP("Freeze", "A group cannot be frozen, and neither can the nodes in it."));
    if (node.mode != NodeMode::Normal)
        return refuse("freeze_not_shown", QT_TRANSLATE_NOOP("Freeze", "It is bypassed or muted, so it shows no result. Turn that off first."));
    if (isCanvasNode(node.type))
        return refuse("freeze_canvas_node", QT_TRANSLATE_NOOP("Freeze", "It works on the canvas shown at each run, so an old result would be the wrong one."));
    if (const NodeType *type = registry ? registry->nodeType(node.type) : nullptr; type && (type->sink || type->outputs.isEmpty()))
        return refuse("freeze_no_outputs", QT_TRANSLATE_NOOP("Freeze", "It shows, saves or asks at each run, so there is nothing to keep. Freeze the node before it."));
    // A result that is shown and gone is not replaced by another one the check would make.
    const QString key = !ask.shownKey.isEmpty() ? ask.shownKey : ask.checkKey;
    const std::optional<CacheEntry> entry = ResultCache::isKey(key) ? cache.entryOf(key) : std::nullopt;
    if (!entry || entry->type != recordType(node, registry))
        return refuse("freeze_no_result", QT_TRANSLATE_NOOP("Freeze", "Run it first: there is no result to freeze."));
    if (!entry->keptOn.isEmpty())
        return refuse("freeze_on_host", QT_TRANSLATE_NOOP("Freeze", "Its result is on %1, which may remove it to make room. Freeze a node after it."), entry->keptOn);
    return FreezeChoice{key, {}, {}, {}};
}

bool frozenIsThere(const QString &frozen, const QString &type, const ResultCache &cache) {
    const std::optional<CacheEntry> entry = ResultCache::isKey(frozen) ? cache.entryOf(frozen) : std::nullopt;
    return entry && entry->type == type;
}

QString lastRunKey(const QString &runsRoot, const QString &workflow, const QString &node) {
    if (workflow.isEmpty())
        return {};
    const QString file = canonicalPath(workflow);
    // Run ids sort by start time (newRunId): the newest first.
    const QStringList ids = QDir(runsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    constexpr int looked = 200;
    int seen = 0;
    for (auto id = ids.crbegin(); id != ids.crend() && seen < looked; ++id, ++seen) {
        const Result<RunFolder> folder = RunFolder::open(runsRoot, *id);
        if (!folder)
            continue;
        const QJsonObject state = folder->state();
        const QString path = state.value("workflow").toObject().value("path").toString();
        if (path.isEmpty() || (path != workflow && canonicalPath(path) != file))
            continue;
        const QJsonObject ended = state.value("nodes").toObject().value(node).toObject();
        const QString how = ended.value("state").toString();
        if (how == QLatin1String("cached") || how == QLatin1String("frozen"))
            return ended.value("key").toString();
    }
    return {};
}

QSet<QString> frozenKeys(const Document &document) {
    QSet<QString> keys;
    const auto add = [&keys](const Nodes &nodes) {
        for (const Node &node : nodes)
            if (!node.frozen.isEmpty())
                keys.insert(node.frozen);
    };
    add(document.graph.nodes);
    for (const GroupDefinition &group : document.groups)
        add(group.nodes);
    return keys;
}

// --- who holds it ---

namespace {
using MountLookup = std::function<QString(const QString &)>;
QMutex mountMutex;
std::shared_ptr<const MountLookup> mountLookup;

// Where the drive the file is on is mounted: a file that is gone while its drive is not mounted is not known to be gone.
QString mountOf(const QString &path) {
    std::shared_ptr<const MountLookup> lookup;
    {
        const QMutexLocker lock(&mountMutex);
        lookup = mountLookup;
    }
    return lookup ? (*lookup)(path) : QStorageInfo(nearestExistingFolder(QFileInfo(path).path())).rootPath();
}
} // namespace

void setMountLookup(std::function<QString(const QString &path)> lookup) {
    const QMutexLocker lock(&mountMutex);
    mountLookup = lookup ? std::make_shared<const MountLookup>(std::move(lookup)) : nullptr;
}

Holder fileHolder(const QString &path) {
    const QString canonical = canonicalPath(path);
    const QString file = canonical.isEmpty() ? QFileInfo(path).absoluteFilePath() : canonical;
    const QString mount = mountOf(file);
    return Holder{file, QFileInfo::exists(file) ? mount : QString(), false};
}

Holder untitledHolder(const QString &tab) { return Holder{untitledPrefix + tab, QString::number(QCoreApplication::applicationPid()), true}; }

QSet<QString> settleHolder(ResultCache &cache, const Holder &holder, const QSet<QString> &keys) {
    QSet<QString> failed;
    for (const QString &key : keys)
        if (!cache.hold(key, holder))
            failed.insert(key);
    letGoExcept(cache, holder, keys);
    return failed;
}

void letGoExcept(ResultCache &cache, const Holder &holder, const QSet<QString> &keys) {
    for (const QString &key : cache.frozen())
        if (!keys.contains(key))
            cache.letGo(key, holder.id);
}

void moveHolder(ResultCache &cache, const Holder &was, const Holder &now) {
    for (const QString &key : cache.frozen()) {
        const QList<Holder> holders = cache.holders(key);
        if (std::none_of(holders.cbegin(), holders.cend(), [&](const Holder &each) { return each.id == was.id; }))
            continue;
        if (cache.hold(key, now))
            cache.letGo(key, was.id);
    }
}

// --- the cache view ---

QString holderStateName(HolderState state) {
    switch (state) {
    case HolderState::Holds:
        return QStringLiteral("holds");
    case HolderState::NotHeld:
        return QStringLiteral("not_held");
    case HolderState::FileGone:
        return QStringLiteral("file_gone");
    case HolderState::Unknown:
        break;
    }
    return QStringLiteral("unknown");
}

namespace {

// What is known of a file that may hold keys: its keys, or why they are not known.
struct Looked {
    HolderState state = HolderState::Unknown; // Holds here means read: `keys` says what it holds
    QSet<QString> keys;
};

Looked lookAt(const QString &path, const QString &mount) {
    constexpr qint64 largest = 64LL * 1024 * 1024; // far over any workflow: not read into memory to be told it is none
    struct stat info = {};
    if (::stat(QFile::encodeName(path).constData(), &info) != 0)
        return {(errno == ENOENT || errno == ENOTDIR) && !mount.isEmpty() && mountOf(path) == mount ? HolderState::FileGone : HolderState::Unknown, {}};
    if (!S_ISREG(info.st_mode) || info.st_size > largest)
        return {};
    const Result<Document> document = Document::loadFile(path);
    return document ? Looked{HolderState::Holds, frozenKeys(*document)} : Looked{};
}

bool processLives(const QString &pid) {
    bool ok = false;
    const qint64 id = pid.toLongLong(&ok);
    return !ok || id <= 0 || ::kill(pid_t(id), 0) == 0 || errno != ESRCH;
}

} // namespace

bool FrozenResult::releasable() const {
    return !open && !unsavedUnread && std::none_of(holders.cbegin(), holders.cend(), [](const FrozenHolder &each) {
        return each.state == HolderState::Holds || each.state == HolderState::Unknown;
    });
}

QList<FrozenResult> frozenResults(const ResultCache &cache, const QSet<QString> &open, const QString &recoveryDir, const std::atomic<bool> *stop) {
    QSet<QString> unsaved = open;
    bool unread = false;
    QList<FrozenResult> list;
    const QStringList keys = cache.frozen();
    if (keys.isEmpty())
        return list;
    for (const QFileInfo &copy : QDir(recoveryDir).entryInfoList({QStringLiteral("*.fugue")}, QDir::Files))
        if (const Looked looked = lookAt(copy.absoluteFilePath(), {}); looked.state == HolderState::Holds)
            unsaved.unite(looked.keys);
        else // one that went meanwhile is none
            unread = unread || QFileInfo::exists(copy.absoluteFilePath());
    QHash<QString, Looked> files; // each file is read once
    for (const QString &key : keys) {
        FrozenResult result;
        result.key = key;
        result.unsavedUnread = unread;
        result.open = unsaved.contains(key);
        const std::optional<CacheEntry> entry = cache.entryOf(key);
        result.hasRecord = entry.has_value();
        if (entry) {
            result.type = entry->type;
            result.size = entry->size;
            result.lastUsed = entry->lastUsed;
        }
        for (const Holder &holder : cache.holders(key)) {
            if (stop && *stop)
                return {};
            FrozenHolder each{holder, HolderState::Unknown};
            if (holder.id.startsWith(untitledPrefix)) {
                // This window's own open documents are in `open`; another Fugue's are not known here.
                if (holder.note == QString::number(QCoreApplication::applicationPid()) || !processLives(holder.note))
                    each.state = HolderState::FileGone;
            } else if (holder.id.startsWith(QLatin1Char('/'))) {
                if (!files.contains(holder.id))
                    files.insert(holder.id, lookAt(holder.id, holder.note));
                const Looked &looked = *files.constFind(holder.id);
                each.state = looked.state == HolderState::Holds && !looked.keys.contains(key) ? HolderState::NotHeld : looked.state;
            }
            result.holders.append(each);
        }
        list.append(result);
    }
    return list;
}

void releaseFrozen(ResultCache &cache, const FrozenResult &result) {
    for (const FrozenHolder &each : result.holders)
        cache.letGo(result.key, each.holder.id);
}

} // namespace fugue
