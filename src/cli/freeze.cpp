// `fugue workflow freeze|unfreeze` and `fugue cache frozen|release` (spec 10.4, 10.6, 13.1, #845). What a freeze is and how the markers
// follow the file is engine/freeze.h; this reads the options, edits the file and prints.

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>

#include "cli/commands.h"
#include "cli/compile_step.h"
#include "engine/freeze.h"
#include "engine/model_download.h"
#include "engine/result_cache.h"

namespace fugue::cli {

namespace {

QString shortKey(const QString &key) { return key.left(7 + 12); } // "sha256:" and 12 hex digits

Reply writeFailed(const Errors &errors) { return Reply::failure(errors); }

} // namespace

Reply workflowFreeze(const Command &command, Context &context) {
    const QString path = command.positionals.at(0);
    const QString node = command.positionals.at(1);
    Result<Document> loaded = Document::loadFile(path);
    if (!loaded)
        return Reply::failure(loaded.errors());
    Document document = *loaded;
    if (!document.graph.nodes.contains(node) && !node.contains(QLatin1Char('/'))) {
        Error error = makeError("usage", QStringLiteral("The workflow has no node \"%1\".").arg(node));
        for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it)
            error.valid.append(it.key());
        return Reply::failure(error);
    }
    const QString file = QFileInfo(path).absoluteFilePath();
    ResultCache cache(ResultCache::defaultRoot());
    // The result its last run shows; the check's key only when no run names one (a node whose seed is drawn at the run has none).
    QString shown = lastRunKey(context.runsRoot, file, node, cache);
    QString checked;
    if (shown.isEmpty())
        checked = validateDocument(document, context, file).keys.value(node);
    const FreezeChoice choice = chooseFreeze({&document, node, shown, checked}, &context.registry, cache);
    if (!choice.ok()) {
        Error error = makeError(freezeCode(choice.refusal().why), QStringLiteral("%1: %2").arg(node, choice.refusal().words));
        if (choice.refusal().why == FreezeWhy::NoResult)
            error.hint = QStringLiteral("Run the workflow (`fugue run <file> --wait`), then freeze the node.");
        return Reply::failure(error);
    }
    const QString key = choice.key();
    const bool already = document.graph.nodes.value(node).frozen == key;
    Document after = document;
    setFrozen(after, node, key);
    // The marker first, then the file: a marker alone is harmless, a file with no marker is open to eviction until its next run.
    if (!cache.freeze(key))
        return Reply::failure(makeError("freeze_no_result", QStringLiteral("%1: the result is gone from the cache.").arg(node),
                                        "Run the workflow, then freeze the node."));
    if (!already)
        if (const Errors saved = after.saveFile(path); !saved.isEmpty())
            return writeFailed(saved);
    const QString from = key == shown ? QStringLiteral("last_run") : QStringLiteral("check");
    return Reply::success(QJsonObject{{"file", file}, {"node", node}, {"key", key}, {"frozen", true}, {"was_frozen", already}, {"from", from}},
                          already ? QStringLiteral("%1 was already frozen to %2.").arg(node, shortKey(key))
                                  : QStringLiteral("Froze %1 to %2, the result of its %3.")
                                        .arg(node, shortKey(key), from == QLatin1String("last_run") ? QStringLiteral("last run") : QStringLiteral("check")));
}

Reply workflowUnfreeze(const Command &command, Context &) {
    const QString path = command.positionals.at(0);
    const QString node = command.positionals.at(1);
    Result<Document> loaded = Document::loadFile(path);
    if (!loaded)
        return Reply::failure(loaded.errors());
    Document document = *loaded;
    const auto found = document.graph.nodes.constFind(node);
    if (found == document.graph.nodes.constEnd()) {
        Error error = makeError("usage", QStringLiteral("The workflow has no node \"%1\".").arg(node));
        for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it)
            error.valid.append(it.key());
        return Reply::failure(error);
    }
    const QString key = found->frozen;
    const QString file = QFileInfo(path).absoluteFilePath();
    if (key.isEmpty())
        return Reply::success(QJsonObject{{"file", file}, {"node", node}, {"frozen", false}, {"was_frozen", false}},
                              QStringLiteral("%1 is not frozen.").arg(node));
    Document after = document;
    setFrozen(after, node, QString());
    if (const Errors saved = after.saveFile(path); !saved.isEmpty())
        return writeFailed(saved);
    // The file no longer holds the key; the marker goes unless another node of the file or another workflow still holds it.
    ResultCache cache(ResultCache::defaultRoot());
    settleFrozen(cache, frozenChange(document, after), file);
    const bool kept = cache.isFrozen(key);
    return Reply::success(QJsonObject{{"file", file}, {"node", node}, {"key", key}, {"frozen", false}, {"was_frozen", true}, {"marker_kept", kept}},
                          kept ? QStringLiteral("Unfroze %1. Its result stays kept, because another node or workflow still holds it.").arg(node)
                               : QStringLiteral("Unfroze %1. Its result is an ordinary one again.").arg(node));
}

namespace {

QString holderWord(FrozenHolder holder) {
    switch (holder) {
    case FrozenHolder::Holds:
        return QStringLiteral("holds it");
    case FrozenHolder::NotHeld:
        return QStringLiteral("does not hold it");
    case FrozenHolder::FileGone:
        return QStringLiteral("file gone");
    }
    return {};
}

QString holderCode(FrozenHolder holder) {
    switch (holder) {
    case FrozenHolder::Holds:
        return QStringLiteral("holds");
    case FrozenHolder::NotHeld:
        return QStringLiteral("not_held");
    case FrozenHolder::FileGone:
        return QStringLiteral("file_gone");
    }
    return {};
}

// A marker named in full or by the start of its hex digits (at least 8), when exactly one matches.
QString markerNamed(const ResultCache &cache, const QString &text) {
    const QString wanted = text.startsWith(QLatin1String("sha256:")) ? text.mid(7) : text;
    QStringList found;
    for (const QString &key : cache.frozen())
        if (wanted.size() >= 8 && key.mid(7).startsWith(wanted))
            found << key;
    return found.size() == 1 ? found.first() : QString();
}

} // namespace

Reply cacheFrozen(const Command &, Context &) {
    const ResultCache cache(ResultCache::defaultRoot());
    QJsonArray list;
    QStringList lines;
    for (const FrozenResult &result : frozenResults(cache)) {
        QJsonArray users;
        for (const FrozenUser &user : result.users)
            users.append(QJsonObject{{"workflow", user.workflow}, {"node", user.node}, {"holder", holderCode(user.holder)}});
        QJsonObject entry{{"key", result.key}, {"record", result.hasRecord}, {"held_by_a_file", result.heldByAFile()}, {"used_by", users}};
        if (result.hasRecord) {
            entry.insert("type", result.type);
            entry.insert("bytes", double(result.size));
            entry.insert("last_used", result.lastUsed.toString(Qt::ISODate));
        }
        list.append(entry);
        QString line = QStringLiteral("%1  %2").arg(shortKey(result.key),
                                                     result.hasRecord ? QStringLiteral("%1  %2").arg(result.type, sizeText(result.size))
                                                                      : QStringLiteral("no record (it protects nothing)"));
        if (result.hasRecord && !result.heldByAFile())
            line += QStringLiteral("  held by no workflow: `fugue cache release %1` frees it").arg(result.key.mid(7, 12));
        lines << line;
        for (const FrozenUser &user : result.users)
            lines << QStringLiteral("    %1 %2: %3").arg(user.workflow, user.node, holderWord(user.holder));
    }
    return Reply::success(QJsonObject{{"frozen", list}},
                          lines.isEmpty() ? QStringLiteral("No frozen results.") : lines.join('\n'));
}

Reply cacheRelease(const Command &command, Context &) {
    ResultCache cache(ResultCache::defaultRoot());
    const QString key = markerNamed(cache, command.positionals.at(0));
    if (key.isEmpty()) {
        Error error = makeError("usage", QStringLiteral("\"%1\" names no frozen result, or more than one.").arg(command.positionals.at(0)),
                                "Use the key or its first 8 or more hex digits, as `fugue cache frozen` lists them.");
        for (const QString &each : cache.frozen())
            error.valid.append(each);
        return Reply::failure(error);
    }
    int holders = 0;
    for (const FrozenResult &result : frozenResults(cache))
        if (result.key == key)
            for (const FrozenUser &user : result.users)
                holders += user.holder == FrozenHolder::Holds ? 1 : 0;
    const bool dry = command.has("dry-run");
    if (!dry)
        cache.unfreeze(key);
    QString text = QStringLiteral("%1 %2: it is an ordinary result again, which an eviction or Clear may remove.")
                       .arg(dry ? QStringLiteral("Would release") : QStringLiteral("Released"), shortKey(key));
    if (holders > 0)
        text += QStringLiteral(" %1 workflow node(s) still name it and run normally, with a warning, if it goes.").arg(holders);
    return Reply::success(QJsonObject{{"key", key}, {"released", !dry}, {"dry_run", dry}, {"held_by_nodes", holders}}, text);
}

} // namespace fugue::cli
