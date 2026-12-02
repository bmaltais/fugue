// CanvasStore::sweep (spec 14.5): the mark of everything a canvas names, then the removal of what nothing does. The store is the one
// owner of the format, so what names what (a commit names a tree and its parent, a tree names tiles) is read here with the store's
// own readers: revision(), tree(), tileHashesOf() and selectionRecord(), never a second parser.

#include "canvas_store.h"

#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "engine/canvas_sweep.h"
#include "engine/hash.h"

namespace fugue::canvas {

// What the mark found: every tree and tile some canvas (or stored selection) names.
struct CanvasStore::LiveObjects {
    QSet<QString> trees;
    QSet<QString> tiles;
    int canvases = 0;
    int revisions = 0;
    int selections = 0;
};

namespace {

// The sweep stops, and removes nothing, when it cannot tell what a canvas names.
Error stopped(const QString &what, const Errors &why = {}) {
    QString message = QStringLiteral("Nothing was removed: %1 cannot be read.").arg(what);
    if (!why.isEmpty() && !why.first().message.isEmpty())
        message += QLatin1Char(' ') + why.first().message;
    return makeError(QStringLiteral("canvas_corrupt"), message,
                     QStringLiteral("A sweep removes only what no canvas names, so it stops when it cannot tell. Restore the file from a backup, or remove that canvas "
                                    "(`fugue canvas rm <id>`), or move the folder out of the store, then run it again."));
}

QString withoutRoot(const QString &path, const QString &root) { return path.startsWith(root + QLatin1Char('/')) ? path.mid(root.size() + 1) : path; }

struct FileState {
    enum Kind { Missing, Regular, Folder, Other, Failed } kind = Missing;
    qint64 bytes = 0;
    qint64 modifiedMs = 0;
};

// stat (through a link, as the store's readers go) or lstat (a link is Other: it is never removed or followed).
FileState stateOf(const QString &path, bool followLinks) {
    struct stat info {};
    const QByteArray name = QFile::encodeName(path);
    if ((followLinks ? ::stat(name.constData(), &info) : ::lstat(name.constData(), &info)) != 0) {
        FileState state;
        state.kind = errno == ENOENT || errno == ENOTDIR ? FileState::Missing : FileState::Failed;
        return state;
    }
    FileState state;
    state.kind = S_ISREG(info.st_mode) ? FileState::Regular : S_ISDIR(info.st_mode) ? FileState::Folder : FileState::Other;
    state.bytes = qint64(info.st_size);
    state.modifiedMs = qint64(info.st_mtim.tv_sec) * 1000 + info.st_mtim.tv_nsec / 1000000;
    return state;
}

enum class Listing { Ok, Missing, Failed };

// The names in a folder. Missing says there is no such folder; Failed that it could not be listed (which, for the mark, must
// not read as an empty folder).
Listing listFolder(const QString &path, QStringList *names) {
    DIR *dir = ::opendir(QFile::encodeName(path).constData());
    if (!dir)
        return errno == ENOENT ? Listing::Missing : Listing::Failed;
    Listing listing = Listing::Ok;
    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(dir);
        if (!entry) {
            if (errno != 0)
                listing = Listing::Failed;
            break;
        }
        const QString name = QFile::decodeName(entry->d_name);
        if (name != QLatin1String(".") && name != QLatin1String(".."))
            names->append(name);
    }
    ::closedir(dir);
    return listing;
}

bool endsWith(const QString &name, const char *suffix) { return name.endsWith(QLatin1String(suffix)); }

constexpr const char setAsideSuffix[] = ".sweep";

} // namespace

Removal removeIfStillOld(const QString &path, qint64 cutoffMs, qint64 *bytes) {
    const QByteArray from = QFile::encodeName(path);
    const QByteArray aside = from + setAsideSuffix;
    const FileState seen = stateOf(path, false);
    if (seen.kind != FileState::Regular) // a link or a folder is never renamed, let alone removed
        return seen.kind == FileState::Missing ? Removal::Gone : Removal::Failed;
    if (::rename(from.constData(), aside.constData()) != 0)
        return errno == ENOENT ? Removal::Gone : Removal::Failed;
    const FileState state = stateOf(QFile::decodeName(aside), false);
    if (state.kind == FileState::Regular && state.modifiedMs < cutoffMs) {
        *bytes = state.bytes;
        return ::unlink(aside.constData()) == 0 ? Removal::Removed : Removal::Failed;
    }
    return ::rename(aside.constData(), from.constData()) == 0 ? Removal::Touched : Removal::Failed;
}

qint64 SweepReport::bytes() const {
    qint64 total = 0;
    for (const SweptFile &file : files)
        total += file.bytes;
    return total;
}

int SweepReport::blobs() const {
    return int(std::count_if(files.begin(), files.end(), [](const SweptFile &file) { return file.path.startsWith(QLatin1String("blobs/")); }));
}

int SweepReport::treeFiles() const {
    return int(std::count_if(files.begin(), files.end(), [](const SweptFile &file) { return file.path.startsWith(QLatin1String("trees/")); }));
}

QJsonObject SweepReport::toJson() const {
    QJsonArray list;
    for (const SweptFile &file : files)
        list.append(QJsonObject{{"path", file.path}, {"bytes", file.bytes}});
    return QJsonObject{{"kind", "canvas"},
                       {"dry_run", dryRun},
                       {"older_than_seconds", olderThanSeconds},
                       {"removed", int(files.size())},
                       {"bytes", bytes()},
                       {"blobs", blobs()},
                       {"trees", treeFiles()},
                       {"kept", young},
                       {"kept_bytes", youngBytes},
                       {"in_use", named},
                       {"canvases", canvases},
                       {"revisions", revisions},
                       {"selections", selections},
                       {"files", list}};
}

// The mark. Every folder of canvases/ that holds a canvas.json is a canvas (as the store defines it: remove() takes that file first,
// a new canvas writes it before any revision and an import last), and then the whole of it must read: its head, every file of
// commits/ (not only the head's history: candidates, dropped, undone and lost revisions are kept too), each commit's parent and tree.
Result<CanvasStore::LiveObjects> CanvasStore::liveObjects() const {
    LiveObjects live;
    const QString canvasesDir = m_root + QStringLiteral("/canvases");
    QStringList canvasNames;
    switch (listFolder(canvasesDir, &canvasNames)) {
    case Listing::Failed:
        return Result<LiveObjects>(stopped(QStringLiteral("the folder %1").arg(canvasesDir)));
    case Listing::Missing: {
        // No canvas folder at all, yet pictures: the store is not what it should be (a folder lost or not mounted), and every
        // picture would read as unused. (Empty blobs/<aa> folders, which a sweep leaves, are not pictures.)
        bool pictures = false, unreadable = false;
        QStringList treeFiles, shards;
        unreadable = listFolder(m_root + QStringLiteral("/trees"), &treeFiles) == Listing::Failed;
        pictures = std::any_of(treeFiles.begin(), treeFiles.end(), [](const QString &name) { return endsWith(name, ".json"); });
        unreadable = unreadable || listFolder(m_root + QStringLiteral("/blobs"), &shards) == Listing::Failed;
        for (const QString &shard : shards) {
            QStringList files;
            unreadable = unreadable || listFolder(m_root + QStringLiteral("/blobs/") + shard, &files) == Listing::Failed;
            pictures = pictures || std::any_of(files.begin(), files.end(), [](const QString &name) { return endsWith(name, ".png"); });
        }
        if (unreadable || pictures)
            return Result<LiveObjects>(stopped(QStringLiteral("the folder %1 (the store has pictures but no canvases folder)").arg(canvasesDir)));
        break;
    }
    case Listing::Ok:
        break;
    }
    std::sort(canvasNames.begin(), canvasNames.end());
    for (const QString &name : canvasNames) {
        const QString dir = canvasesDir + QLatin1Char('/') + name;
        const FileState folder = stateOf(dir, true);
        if (folder.kind == FileState::Missing)
            continue; // went while we listed
        if (folder.kind == FileState::Failed)
            return Result<LiveObjects>(stopped(QStringLiteral("the folder %1").arg(dir)));
        if (folder.kind != FileState::Folder)
            continue;
        const FileState marker = stateOf(dir + QStringLiteral("/canvas.json"), true);
        if (marker.kind == FileState::Failed)
            return Result<LiveObjects>(stopped(QStringLiteral("%1/canvas.json").arg(dir)));
        if (marker.kind == FileState::Missing)
            continue; // not a canvas: a removal that was cut short, or one that is being made
        if (!isCanvasId(name))
            return Result<LiveObjects>(stopped(QStringLiteral("the folder %1, which holds a canvas.json but is not named as a canvas id").arg(dir)));
        const Result<CanvasInfo> canvas = info(name);
        if (!canvas)
            return Result<LiveObjects>(stopped(QStringLiteral("canvas %1").arg(name), canvas.errors()));
        ++live.canvases;
        if (!canvas->head.isEmpty()) {
            const Result<Revision> head = revision(name, canvas->head);
            if (!head)
                return Result<LiveObjects>(stopped(QStringLiteral("the head %1 of canvas %2").arg(canvas->head, name), head.errors()));
        }
        QStringList commitNames;
        if (listFolder(dir + QStringLiteral("/commits"), &commitNames) == Listing::Failed)
            return Result<LiveObjects>(stopped(QStringLiteral("the revisions of canvas %1").arg(name)));
        std::sort(commitNames.begin(), commitNames.end());
        for (const QString &file : commitNames) {
            if (!endsWith(file, ".json"))
                continue; // a partial file of a write that is going
            const QString id = QStringLiteral("sha256:") + file.chopped(5);
            if (!isSha256(id))
                return Result<LiveObjects>(stopped(QStringLiteral("%1/commits/%2, which is not named as a revision").arg(dir, file)));
            const Result<Revision> found = revision(name, id);
            if (!found)
                return Result<LiveObjects>(stopped(QStringLiteral("the revision %1 of canvas %2").arg(id, name), found.errors()));
            ++live.revisions;
            if (!found->parent.isEmpty()) {
                const Result<Revision> parent = revision(name, found->parent);
                if (!parent)
                    return Result<LiveObjects>(stopped(QStringLiteral("the revision %1 of canvas %2 (the parent of %3)").arg(found->parent, name, id), parent.errors()));
            }
            if (live.trees.contains(found->tree))
                continue;
            const Result<Tree> stored = tree(found->tree);
            if (!stored)
                return Result<LiveObjects>(stopped(QStringLiteral("the tree %1 (of revision %2 of canvas %3)").arg(found->tree, id, name), stored.errors()));
            live.trees.insert(found->tree);
            for (const QString &hash : tileHashesOf(stored.value()))
                live.tiles.insert(hash);
        }
    }
    // Selections: a workflow's Canvas Region names one, not a canvas, so every stored one is kept, with its tiles.
    QStringList selectionNames;
    if (listFolder(m_root + QStringLiteral("/selections"), &selectionNames) == Listing::Failed)
        return Result<LiveObjects>(stopped(QStringLiteral("the folder %1/selections").arg(m_root)));
    std::sort(selectionNames.begin(), selectionNames.end());
    for (const QString &file : selectionNames) {
        if (!endsWith(file, ".json"))
            continue;
        const QString hash = QStringLiteral("sha256:") + file.chopped(5);
        if (!isSha256(hash))
            continue;
        const Result<SelectionRecord> record = selectionRecord(hash);
        if (!record)
            return Result<LiveObjects>(stopped(QStringLiteral("the selection %1").arg(hash), record.errors()));
        ++live.selections;
        for (const auto &entry : record->tiles)
            live.tiles.insert(entry.second);
    }
    return live;
}

Result<SweepReport> CanvasStore::sweep(qint64 olderThanSeconds, bool dryRun) {
    if (olderThanSeconds < 1)
        return Result<SweepReport>(makeError(QStringLiteral("input_invalid"), QStringLiteral("A sweep needs an age of at least one second."),
                                             QStringLiteral("Files younger than the age are never removed, which is what keeps a revision that is being written; use 1d or more.")));
    // Taken before anything is read: whatever is written after this is younger than the cutoff.
    const qint64 cutoffMs = QDateTime::currentMSecsSinceEpoch() - olderThanSeconds * 1000;
    const Result<LiveObjects> marked = liveObjects();
    if (!marked)
        return Result<SweepReport>(marked.errors());
    const LiveObjects &live = marked.value();

    SweepReport report;
    report.dryRun = dryRun;
    report.olderThanSeconds = olderThanSeconds;
    report.canvases = live.canvases;
    report.revisions = live.revisions;
    report.trees = int(live.trees.size());
    report.tiles = int(live.tiles.size());
    report.selections = live.selections;

    const auto problem = [&report](const QString &what) {
        Error warning = makeError(QStringLiteral("canvas_sweep_incomplete"), what);
        warning.severity = Error::Severity::Warning;
        report.problems << warning;
    };

    // Judges one file of blobs/ or trees/. `expected` is where the store keeps the object `hash` names.
    const auto judge = [&](const QString &path, const QString &hash, const QString &expected, const QSet<QString> &keep) {
        const FileState state = stateOf(path, false);
        if (state.kind != FileState::Regular)
            return; // a link, a folder, something that went: never touched
        const bool leftover = path != expected;
        if (leftover && path != expected + QString::fromLatin1(setAsideSuffix))
            return; // not where the store keeps it
        if (leftover && stateOf(expected, false).kind != FileState::Missing && keep.contains(hash))
            return;
        if (keep.contains(hash)) {
            if (!leftover) {
                ++report.named;
                return;
            }
            // A file set aside by a sweep that stopped half way, of an object that is in use and is not there now: put back.
            if (dryRun)
                return problem(QStringLiteral("%1 was set aside by an earlier sweep; a real sweep puts it back.").arg(withoutRoot(path, m_root)));
            if (::rename(QFile::encodeName(path).constData(), QFile::encodeName(expected).constData()) != 0)
                problem(QStringLiteral("%1 was set aside by an earlier sweep and could not be put back.").arg(withoutRoot(path, m_root)));
            else
                ++report.named;
            return;
        }
        if (!(state.modifiedMs < cutoffMs)) {
            ++report.young;
            report.youngBytes += state.bytes;
            return;
        }
        const QString relative = withoutRoot(path, m_root);
        if (dryRun) {
            report.files.push_back({relative, state.bytes});
            return;
        }
        qint64 bytes = 0;
        // A leftover is not an object's name any writer looks at, so it needs no set-aside of its own.
        Removal removal = Removal::Failed;
        if (leftover) {
            bytes = state.bytes;
            removal = ::unlink(QFile::encodeName(path).constData()) == 0 ? Removal::Removed : Removal::Failed;
        } else {
            removal = removeIfStillOld(path, cutoffMs, &bytes);
        }
        switch (removal) {
        case Removal::Removed:
            report.files.push_back({relative, bytes});
            break;
        case Removal::Touched:
            ++report.young;
            report.youngBytes += state.bytes;
            break;
        case Removal::Gone:
            break;
        case Removal::Failed:
            problem(QStringLiteral("%1 could not be removed.").arg(relative));
            break;
        }
    };

    // trees/<hex>.json
    {
        QStringList names;
        const QString folder = m_root + QStringLiteral("/trees");
        if (listFolder(folder, &names) == Listing::Failed)
            problem(QStringLiteral("The folder trees/ could not be listed."));
        std::sort(names.begin(), names.end());
        for (const QString &name : names) {
            const QString plain = endsWith(name, setAsideSuffix) ? name.chopped(int(std::strlen(setAsideSuffix))) : name;
            if (!endsWith(plain, ".json"))
                continue;
            const QString hash = QStringLiteral("sha256:") + plain.chopped(5);
            if (isSha256(hash))
                judge(folder + QLatin1Char('/') + name, hash, treePath(hash), live.trees);
        }
    }
    // blobs/<aa>/<hex>.png
    {
        QStringList shards;
        const QString folder = m_root + QStringLiteral("/blobs");
        if (listFolder(folder, &shards) == Listing::Failed)
            problem(QStringLiteral("The folder blobs/ could not be listed."));
        std::sort(shards.begin(), shards.end());
        for (const QString &shard : shards) {
            if (shard.size() != 2 || stateOf(folder + QLatin1Char('/') + shard, false).kind != FileState::Folder)
                continue;
            QStringList names;
            if (listFolder(folder + QLatin1Char('/') + shard, &names) == Listing::Failed)
                problem(QStringLiteral("The folder blobs/%1 could not be listed.").arg(shard));
            std::sort(names.begin(), names.end());
            for (const QString &name : names) {
                const QString plain = endsWith(name, setAsideSuffix) ? name.chopped(int(std::strlen(setAsideSuffix))) : name;
                if (!endsWith(plain, ".png"))
                    continue;
                const QString hash = QStringLiteral("sha256:") + plain.chopped(4);
                if (isSha256(hash))
                    judge(folder + QLatin1Char('/') + shard + QLatin1Char('/') + name, hash, blobPath(hash), live.tiles);
            }
        }
    }
    return report;
}

} // namespace fugue::canvas
