// `fugue cache status` and `fugue cache clear` (spec 13.1, 10.6, #141): what Fugue keeps under
// ~/.cache/fugue, and clearing it. The work is the cache manager's (engine/cache_manager.h);
// this reads the options and prints.

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>

#include <limits>

#include "cli/commands.h"
#include "engine/cache_manager.h"
#include "engine/canvas_store.h"
#include "engine/model_download.h"
#include "engine/queue.h"

namespace fugue::cli {

namespace {

CacheFolders folders(const Context &context) {
    CacheFolders result = CacheFolders::standard();
    if (!context.runsRoot.isEmpty())
        result.runs = context.runsRoot;
    if (!context.queueDir.isEmpty())
        result.queue = context.queueDir;
    if (!context.lockPath.isEmpty())
        result.lock = context.lockPath;
    return result;
}

// "30d", "12h", "90m", "2w", or a bare number of days.
std::optional<qint64> parseAge(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral("^(\\d+)([smhdw]?)$"));
    const QRegularExpressionMatch match = pattern.match(text.trimmed());
    if (!match.hasMatch())
        return std::nullopt;
    const qint64 count = match.captured(1).toLongLong();
    const QString unit = match.captured(2);
    const qint64 seconds = unit == "s" ? 1 : unit == "m" ? 60 : unit == "h" ? 3600 : unit == "w" ? 7 * 86400 : 86400;
    if (count <= 0 || count > (std::numeric_limits<qint64>::max() / 4) / seconds)
        return std::nullopt;
    return count * seconds;
}

QString day(const QDateTime &time) {
    return time.isValid() ? time.toLocalTime().toString(QStringLiteral("yyyy-MM-dd")) : QStringLiteral("-");
}

QString kindLine(const KindUsage &usage) {
    QString line = QStringLiteral("%1  %2").arg(cacheKindName(usage.kind), -10).arg(sizeText(usage.bytes), 9);
    switch (usage.kind) {
    case CacheKind::Results:
        line += QStringLiteral("  %1 results in %2 files").arg(usage.items).arg(usage.files);
        line += usage.limit > 0 ? QStringLiteral(", limit %1").arg(sizeText(usage.limit)) : QStringLiteral(", no limit");
        break;
    case CacheKind::Thumbnails:
        line += QStringLiteral("  %1 files").arg(usage.files);
        line += usage.limit > 0 ? QStringLiteral(", limit %1").arg(sizeText(usage.limit)) : QStringLiteral(", no limit");
        break;
    case CacheKind::Runs:
        line += QStringLiteral("  %1 runs, %2 files, the newest %3 kept").arg(usage.items).arg(usage.files).arg(usage.limit);
        break;
    }
    if (usage.items > 0)
        line += QStringLiteral(", oldest %1").arg(day(usage.oldest));
    if (usage.protectedItems > 0)
        line += QStringLiteral(", %1 %2")
                    .arg(usage.protectedItems)
                    .arg(usage.kind == CacheKind::Results ? QStringLiteral("frozen") : QStringLiteral("going or queued"));
    return line;
}

// `--kind canvas` (spec 14.5): the pictures no canvas names, taken back by CanvasStore::sweep. Not a cache kind: nothing here can be
// made again, so it is never part of `all` and never the default, and the cache manager does not know it. The age is at least an hour
// (CanvasStore::minSweepAgeSeconds, which the store enforces); the default is a day.
constexpr qint64 canvasDefaultAgeSeconds = 86400;

// "1d", "12h", "90m" or "45s": an age as `--older-than` is written.
QString ageText(qint64 seconds) {
    if (seconds % 86400 == 0)
        return QStringLiteral("%1d").arg(seconds / 86400);
    if (seconds % 3600 == 0)
        return QStringLiteral("%1h").arg(seconds / 3600);
    if (seconds % 60 == 0)
        return QStringLiteral("%1m").arg(seconds / 60);
    return QStringLiteral("%1s").arg(seconds);
}

// A size where sizeText (whole megabytes, at least 1 MB) says nothing for a small one: "0 B", "812 B", "11.6 KB", "9.3 MB".
QString fileSize(qint64 bytes) {
    if (bytes < 1000)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1000000)
        return QStringLiteral("%1 KB").arg(double(bytes) / 1e3, 0, 'f', 1);
    if (bytes < 1000000000)
        return QStringLiteral("%1 MB").arg(double(bytes) / 1e6, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(double(bytes) / 1e9, 0, 'f', 2);
}

QString canvasLine(const canvas::SweepReport &report) {
    QString line = QStringLiteral("%1 canvas: %2 removed, %3").arg(report.dryRun ? QStringLiteral("Would clear") : QStringLiteral("Cleared")).arg(report.files.size()).arg(fileSize(report.bytes()));
    if (report.young > 0)
        line += QStringLiteral(", %1 kept (newer than %2)").arg(report.young).arg(ageText(report.olderThanSeconds));
    line += QStringLiteral("; %1 pictures in use (canvases read: %2, revisions: %3)").arg(report.named).arg(report.canvases).arg(report.revisions);
    if (report.putBack > 0)
        line += QStringLiteral("; %1 set aside by an earlier sweep put back").arg(report.putBack);
    if (report.dryRun)
        for (const canvas::SweptFile &file : report.files)
            line += QStringLiteral("\n  %1  %2").arg(file.path, fileSize(file.bytes));
    return line;
}

} // namespace

Reply cacheStatus(const Command &, Context &context) {
    const CacheStatus status = CacheManager(folders(context)).status(CachePolicy::current());
    QStringList lines;
    for (const KindUsage &usage : status.kinds)
        lines << kindLine(usage);
    lines << QStringLiteral("total       %1").arg(sizeText(status.totalBytes()), 9);
    if (!status.workflows.isEmpty()) {
        lines << QString() << QStringLiteral("Results by workflow (one used by several counts for each):");
        for (const WorkflowUsage &workflow : status.workflows) {
            lines << QStringLiteral("  %1  %2, %3 results")
                         .arg(workflow.workflow.isEmpty() ? QStringLiteral("(no file)") : workflow.workflow,
                              sizeText(workflow.bytes))
                         .arg(workflow.entries);
            for (const NodeUsage &node : workflow.nodes)
                lines << QStringLiteral("    %1  %2, %3 results").arg(node.node, sizeText(node.bytes)).arg(node.entries);
        }
    }
    return Reply::success(status.toJson(), lines.join('\n'));
}

Reply cacheClear(const Command &command, Context &context) {
    ClearRequest request;
    bool sweepCanvas = false, otherKinds = false;
    for (const QString &name : command.options.value("kind")) {
        if (name == QLatin1String("canvas")) {
            sweepCanvas = true;
            continue;
        }
        otherKinds = true;
        if (name == QLatin1String("all")) {
            request.kinds = allCacheKinds();
            continue;
        }
        const std::optional<CacheKind> kind = parseCacheKind(name);
        if (!kind) {
            Error error = makeError("usage", QStringLiteral("\"%1\" is not a kind of cache.").arg(name),
                                    "Use results, thumbnails, runs, all or canvas (the pictures no canvas names; never part of all); with no --kind, results.");
            error.valid = QJsonArray{"results", "thumbnails", "runs", "all", "canvas"};
            return Reply::failure(error);
        }
        if (!request.kinds.contains(*kind))
            request.kinds.append(*kind);
    }
    if (sweepCanvas && (command.has("workflow") || command.has("node")))
        return Reply::failure(makeError("usage", "--workflow and --node narrow results and runs; the canvas store is swept whole.",
                                        "Leave them out with --kind canvas, or clear the canvas pictures in a command of its own."));
    if (command.has("workflow")) {
        // The result cache and run.json hold the workflow's absolute path.
        const QFileInfo info(command.value("workflow"));
        request.workflow = info.absoluteFilePath();
    }
    request.node = command.value("node");
    if (command.has("older-than")) {
        const std::optional<qint64> age = parseAge(command.value("older-than"));
        if (!age)
            return Reply::failure(makeError("usage",
                                            QStringLiteral("\"%1\" is not an age.").arg(command.value("older-than")),
                                            "Use a number with s, m, h, d or w, such as 30d or 12h."));
        request.olderThanSeconds = *age;
    }
    request.dryRun = command.has("dry-run");

    Errors warnings;
    QStringList lines;
    QJsonObject canvasJson;
    // The canvas pictures first: a sweep that cannot be sure what a canvas names stops the command before anything else is cleared.
    if (sweepCanvas) {
        // What keeps a revision that is being written safe is the store's own (an age of at least an hour, and a writer touching what it
        // reuses: CanvasStore::sweep), not this lock: only the local lane's run worker holds the engine lock, and a window edit, an import,
        // `canvas new` and a remote run never do. The real sweep still leaves the pictures alone while a local run goes, as results are.
        canvas::CanvasStore store = canvas::CanvasStore::forSession();
        const QString lockPath = folders(context).lock;
        Lock lock(lockPath);
        const auto busy = [&warnings](const QString &message, const QString &hint) {
            Error error = makeError("cache_busy", message, hint);
            error.severity = Error::Severity::Warning;
            warnings << error;
        };
        if (!request.dryRun && !lockPath.isEmpty() && !lock.tryAcquire()) {
            // A sweep holds the engine lock as it goes, so the one that is in the way may be another sweep.
            if (store.sweepGoing())
                busy(QStringLiteral("The canvas pictures were left alone: a sweep is already going."), QStringLiteral("Clear them when it has ended."));
            else
                busy(QStringLiteral("The canvas pictures were left alone: a run is going."), QStringLiteral("Clear them when the run has ended."));
        } else {
            const Result<canvas::SweepReport> swept = store.sweep(request.olderThanSeconds > 0 ? request.olderThanSeconds : canvasDefaultAgeSeconds, request.dryRun);
            if (!swept && swept.error().code == QLatin1String("cache_busy")) {
                busy(QStringLiteral("The canvas pictures were left alone: a sweep is already going."), QStringLiteral("Clear them when it has ended."));
            } else if (!swept) {
                return Reply::failure(swept.errors());
            } else {
                warnings << swept->problems;
                lines << canvasLine(swept.value());
                canvasJson = swept->toJson();
            }
        }
    }

    ClearReport report;
    report.dryRun = request.dryRun;
    if (otherKinds || !sweepCanvas) {
        const Result<ClearReport> done = CacheManager(folders(context)).clear(request);
        if (!done)
            return Reply::failure(done.errors());
        report = done.value();
    }

    QStringList kindLines;
    for (const KindOutcome &outcome : report.kinds) {
        if (!outcome.skipped.isEmpty()) {
            Error warning = makeError("cache_busy",
                                      QStringLiteral("The %1 were left alone: %2.").arg(cacheKindName(outcome.kind), outcome.skipped),
                                      "Clear them when the run has ended.");
            warning.severity = Error::Severity::Warning;
            warnings << warning;
            continue;
        }
        QString line = QStringLiteral("%1 %2: %3 removed, %4")
                           .arg(report.dryRun ? QStringLiteral("Would clear") : QStringLiteral("Cleared"),
                                cacheKindName(outcome.kind))
                           .arg(outcome.removed)
                           .arg(sizeText(outcome.bytes));
        if (outcome.kept > 0)
            line += QStringLiteral(", %1 kept (%2)")
                        .arg(outcome.kept)
                        .arg(outcome.kind == CacheKind::Results ? QStringLiteral("frozen") : QStringLiteral("going or queued"));
        kindLines << line;
    }
    lines = kindLines + lines;
    QJsonObject data = report.toJson();
    if (!canvasJson.isEmpty()) {
        QJsonArray kinds = data.value("kinds").toArray();
        kinds.append(canvasJson);
        data.insert("kinds", kinds);
        data.insert("bytes", report.bytes() + canvasJson.value("bytes").toInteger());
        data.insert("removed", report.removed() + canvasJson.value("removed").toInt());
    }
    Reply reply = Reply::success(data, lines.join('\n'));
    reply.errors = warnings;
    return reply;
}

} // namespace fugue::cli
