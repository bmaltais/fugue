// `fugue workflow freeze|unfreeze` and `fugue cache frozen|release` (spec 10.4, 10.6, 13.1, #845). What a freeze is and who holds one
// is engine/freeze.h; this reads the options, edits the file and prints.

#include <algorithm>

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>

#include "cli/commands.h"
#include "cli/compile_step.h"
#include "engine/freeze.h"
#include "engine/model_download.h"
#include "engine/paths.h"
#include "engine/result_cache.h"

namespace fugue::cli {

namespace {

QString shortKey(const QString &key) { return key.left(7 + 12); } // "sha256:" and 12 hex digits

Error unknownNode(const Document &document, const QString &node) {
    Error error = makeError("usage", QStringLiteral("The workflow has no node \"%1\".").arg(node));
    error.valid = QJsonArray::fromStringList(document.graph.nodes.keys());
    return error;
}

// The node of a path id: `g7/first` is in the definition of the group that `g7` is an instance of.
Node *nodeAt(Document &document, const QString &path) {
    Nodes *level = &document.graph.nodes;
    const QStringList steps = path.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < steps.size(); ++i) {
        const auto group = document.groups.find(level->value(steps.at(i)).type);
        if (group == document.groups.end())
            return nullptr;
        level = &group->nodes;
    }
    const auto found = level->find(steps.last());
    return found == level->end() ? nullptr : &*found;
}

} // namespace

Reply workflowFreeze(const Command &command, Context &context) {
    const QString path = command.positionals.at(0);
    const QString node = command.positionals.at(1);
    const Result<Document> loaded = Document::loadFile(path);
    if (!loaded)
        return Reply::failure(loaded.errors());
    Document document = *loaded;
    const QString file = QFileInfo(path).absoluteFilePath();
    ResultCache cache(ResultCache::defaultRoot());
    const Node was = document.graph.nodes.value(node);
    // A freeze that stands is left alone; one whose result is gone takes the new result.
    const bool already = frozenIsThere(was.frozen, recordType(was, &context.registry), cache);
    FreezeChoice choice{was.frozen, {}, {}, {}};
    QString from;
    if (!already) {
        const QString shown = lastRunKey(context.runsRoot, file, node);
        // The check is asked only when no run ended the node (a node whose seed is drawn at the run has no key there).
        const QString checked = shown.isEmpty() ? validateDocument(document, context, file).keys.value(node) : QString();
        choice = chooseFreeze({&document, node, shown, checked}, &context.registry, cache);
        from = shown.isEmpty() ? QStringLiteral("check") : QStringLiteral("last_run");
    }
    if (!choice.ok()) {
        if (choice.code == QLatin1String("usage"))
            return Reply::failure(unknownNode(document, node));
        Error error = makeError(choice.code, QStringLiteral("%1: %2").arg(node, choice.text()));
        if (choice.code == QLatin1String("freeze_no_result"))
            error.hint = QStringLiteral("Run the workflow (`fugue run <file> --wait`), then freeze the node.");
        return Reply::failure(error);
    }
    const QString key = choice.key;
    // Nothing is let go here: the file may be open with changes of its own.
    // Held first, then written: a holder whose file does not name the key is harmless, a file that nothing holds for is open to eviction
    // until its next run.
    if (!cache.hold(key, fileHolder(file)))
        return Reply::failure(makeError("freeze_no_result", QStringLiteral("%1: the result is gone from the cache.").arg(node),
                                        "Run the workflow, then freeze the node."));
    if (!already) {
        document.graph.nodes[node].frozen = key;
        if (const Errors saved = document.saveFile(path); !saved.isEmpty())
            return Reply::failure(saved);
    }
    QString text = QStringLiteral("%1 was already frozen to %2.").arg(node, shortKey(key));
    if (!already)
        text = QStringLiteral("Froze %1 to %2, the result of its %3.").arg(node, shortKey(key), from == QLatin1String("check") ? from : QStringLiteral("last run"));
    if (!already && !was.frozen.isEmpty())
        text += QStringLiteral(" It replaces %1, which is not in the cache.").arg(shortKey(was.frozen));
    return Reply::success(QJsonObject{{"file", file}, {"node", node}, {"key", key}, {"frozen", true}, {"was_frozen", already}, {"from", from}}, text);
}

Reply workflowUnfreeze(const Command &command, Context &) {
    const QString path = command.positionals.at(0);
    const QString node = command.positionals.at(1);
    const Result<Document> loaded = Document::loadFile(path);
    if (!loaded)
        return Reply::failure(loaded.errors());
    Document document = *loaded;
    Node *found = nodeAt(document, node);
    if (!found)
        return Reply::failure(unknownNode(document, node));
    const QString key = found->frozen;
    const QString file = QFileInfo(path).absoluteFilePath();
    if (key.isEmpty())
        return Reply::success(QJsonObject{{"file", file}, {"node", node}, {"frozen", false}, {"was_frozen", false}},
                              QStringLiteral("%1 is not frozen.").arg(node));
    found->frozen.clear();
    if (const Errors saved = document.saveFile(path); !saved.isEmpty())
        return Reply::failure(saved);
    ResultCache cache(ResultCache::defaultRoot());
    settleHolder(cache, fileHolder(file), frozenKeys(document));
    const bool kept = cache.isFrozen(key);
    return Reply::success(QJsonObject{{"file", file}, {"node", node}, {"key", key}, {"frozen", false}, {"was_frozen", true}, {"still_held", kept}},
                          kept ? QStringLiteral("Unfroze %1. Its result stays kept, because another node or workflow holds it (`fugue cache frozen`).").arg(node)
                               : QStringLiteral("Unfroze %1. Its result is an ordinary one again.").arg(node));
}

namespace {

QString stateWords(HolderState state) {
    switch (state) {
    case HolderState::Holds:
        return QStringLiteral("holds it");
    case HolderState::NotHeld:
        return QStringLiteral("does not hold it");
    case HolderState::FileGone:
        return QStringLiteral("is gone");
    case HolderState::Unknown:
        break;
    }
    return QStringLiteral("cannot be read now");
}

QList<FrozenResult> frozenNow(const ResultCache &cache) { return frozenResults(cache, {}, stateDir() + QStringLiteral("/recovery")); }

// The one frozen result named in full or by the start of its hex digits (at least 8).
const FrozenResult *resultNamed(const QList<FrozenResult> &all, const QString &text) {
    const QString wanted = text.startsWith(QLatin1String("sha256:")) ? text.mid(7) : text;
    const FrozenResult *found = nullptr;
    for (const FrozenResult &each : all)
        if (wanted.size() >= 8 && each.key.mid(7).startsWith(wanted)) {
            if (found)
                return nullptr;
            found = &each;
        }
    return found;
}

} // namespace

Reply cacheFrozen(const Command &, Context &) {
    const ResultCache cache(ResultCache::defaultRoot());
    QJsonArray list;
    QStringList lines;
    for (const FrozenResult &result : frozenNow(cache)) {
        QJsonArray holders;
        for (const FrozenHolder &each : result.holders)
            holders.append(QJsonObject{{"holder", each.holder.id}, {"state", holderStateName(each.state)}});
        QJsonObject entry{{"key", result.key}, {"record", result.hasRecord}, {"open", result.open}, {"releasable", result.releasable()}, {"holders", holders}};
        QString line = shortKey(result.key) + QStringLiteral("  no record (it protects nothing)");
        if (result.hasRecord) {
            entry.insert("type", result.type);
            entry.insert("bytes", double(result.size));
            entry.insert("last_used", result.lastUsed.toString(Qt::ISODate));
            line = QStringLiteral("%1  %2  %3").arg(shortKey(result.key), result.type, sizeText(result.size));
        }
        list.append(entry);
        if (result.releasable())
            line += QStringLiteral("  held by nothing: `fugue cache release %1` frees it").arg(result.key.mid(7, 12));
        lines << line;
        if (result.open)
            lines << QStringLiteral("    unsaved work (a recovery copy) holds it");
        if (result.unsavedUnread)
            lines << QStringLiteral("    unsaved work (a recovery copy) cannot be read, and may hold it");
        for (const FrozenHolder &each : result.holders)
            lines << QStringLiteral("    %1 %2").arg(each.holder.id, stateWords(each.state));
    }
    return Reply::success(QJsonObject{{"frozen", list}},
                          lines.isEmpty() ? QStringLiteral("No frozen results.") : lines.join('\n'));
}

Reply cacheRelease(const Command &command, Context &) {
    ResultCache cache(ResultCache::defaultRoot());
    const QList<FrozenResult> all = frozenNow(cache);
    const FrozenResult *result = resultNamed(all, command.positionals.at(0));
    if (!result) {
        Error error = makeError("usage", QStringLiteral("\"%1\" names no frozen result, or more than one.").arg(command.positionals.at(0)),
                                "Use the key or its first 8 or more hex digits, as `fugue cache frozen` lists them.");
        for (const FrozenResult &each : all)
            error.valid.append(each.key);
        return Reply::failure(error);
    }
    if (!result->releasable() && !command.has("force")) {
        QStringList holders;
        if (result->open)
            holders << QStringLiteral("unsaved work holds it");
        if (result->unsavedUnread)
            holders << QStringLiteral("unsaved work (a recovery copy) cannot be read");
        for (const FrozenHolder &each : result->holders)
            if (each.state == HolderState::Holds || each.state == HolderState::Unknown)
                holders << each.holder.id + QLatin1Char(' ') + stateWords(each.state);
        return Reply::failure(makeError("freeze_held", QStringLiteral("%1 is still held: %2.").arg(shortKey(result->key), holders.join(QStringLiteral("; "))),
                                        "Unfreeze it there (`fugue workflow unfreeze <file> <node>`), or add --force: the workflows then run the node again, with "
                                        "a warning, once the result is evicted or cleared."));
    }
    const bool dry = command.has("dry-run");
    if (!dry)
        releaseFrozen(cache, *result);
    const bool released = !dry && !cache.isFrozen(result->key);
    const QString text = dry ? QStringLiteral("Would release") : released ? QStringLiteral("Released") : QStringLiteral("A new holder came for");
    return Reply::success(QJsonObject{{"key", result->key}, {"released", released}, {"dry_run", dry}},
                          text + QLatin1Char(' ') + shortKey(result->key) +
                              (dry || released ? QStringLiteral(": it is an ordinary result again, which an eviction or Clear may remove.") : QStringLiteral(": it stays frozen.")));
}

} // namespace fugue::cli
