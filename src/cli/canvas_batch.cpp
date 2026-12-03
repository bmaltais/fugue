// `fugue canvas batch <action> <in-folder> <out-folder>` (#250): a canvas action over a folder of pictures. The loop, the
// naming and the export are engine/canvas_batch.h's; this reads the arguments, starts each picture's run the way `fugue
// run` does (a detached worker that waits for its turn on the one GPU) and waits for it, and prints one line per picture.

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QThread>

#include <atomic>
#include <csignal>

#include "cli/commands.h"
#include "cli/canvas_run.h"
#include "cli/compile_step.h"
#include "cli/runs.h"
#include "cli/use_on_disk.h"
#include "engine/canvas_batch.h"
#include "engine/json.h"
#include "engine/pack_manager.h"
#include "engine/queue.h"
#include "engine/run_folder.h"

namespace fugue::cli {

namespace {

std::atomic<bool> g_stop{false};

// The first signal asks to stop; a second one means the wait is too long for the person, and ends the process as the signal would.
void onSignal(int number) {
    if (g_stop.exchange(true)) {
        // A pack's setup runs in a group of its own, which the terminal's signal does not reach: end it with us.
        if (const qint64 group = runningSetupGroup().load(); group > 1)
            ::kill(pid_t(-group), SIGKILL);
        ::signal(number, SIG_DFL);
        ::raise(number);
    }
}

Error usageProblem(const QString &message, const QString &hint = {}) { return makeError(QStringLiteral("usage"), message, hint); }

// The first error of a run.done event, in words.
QString runMessage(const QJsonObject &done) {
    for (const QJsonValue &value : done.value("errors").toArray()) {
        const Error error = Error::fromJson(value.toObject());
        if (error.severity == Error::Severity::Error)
            return error.message;
    }
    return QStringLiteral("The action did not finish.");
}

QString humanLine(const QJsonObject &event) {
    const QString kind = event.value("event").toString();
    if (kind == QLatin1String("batch.started"))
        return QStringLiteral("%1 pictures.").arg(event.value("total").toInt());
    if (kind == QLatin1String("item.started"))
        return QStringLiteral("[%1/%2] %3 ...").arg(event.value("index").toInt() + 1).arg(event.value("total").toInt()).arg(QFileInfo(event.value("file").toString()).fileName());
    if (kind == QLatin1String("item.done")) {
        const QString status = event.value("status").toString();
        return QStringLiteral("[%1/%2] %3: %4").arg(event.value("index").toInt() + 1).arg(event.value("total").toInt())
            .arg(QFileInfo(event.value("file").toString()).fileName(),
                 status == QLatin1String("ok") ? QStringLiteral("ok, wrote %1").arg(event.value("output").toString())
                                               : QStringLiteral("%1: %2").arg(status, event.value("error").toString()));
    }
    return QStringLiteral("Done: %1 ok, %2 failed, %3 cancelled.").arg(event.value("ok").toInt()).arg(event.value("failed").toInt()).arg(event.value("cancelled").toInt());
}

} // namespace

void installStopHandlers() {
    struct sigaction handler {};
    handler.sa_handler = onSignal;
    sigemptyset(&handler.sa_mask);
    sigaction(SIGINT, &handler, nullptr);
    sigaction(SIGTERM, &handler, nullptr);
}

bool stopRequested() { return g_stop.load(); }

Result<RunFolder> startBoundRun(const Document &bound, const QString &workflow, Context &context, const QJsonObject &allowRemote,
                                const CompileSettings &settings, const QStringList &alsoRead, const QStringList &overBudget, BudgetWay way,
                                const HostOptions &host) {
    Compilation compilation = compileDocument(bound, context.registry, settings);
    if (!compilation.ok())
        return compilation.errors();
    FetchMissing fetchMissing;
    BudgetCheck budget{BudgetLeave::both(overBudget), way, {}};
    if (anyBudget(registeredInstances(context.registry)))
        fetchMissing.budget = &budget; // a monthly budget is decided first, with the estimate (#403 part 4)
    // Download on run (spec 8.3), as `fugue run` does it: the refusal for a host that lacks models names the flags, and with one the host fetches.
    Errors hostNotes;
    Uses replacements;
    if (host.offered()) {
        fetchMissing.offered = true;
        fetchMissing.allowed = host.fetchMissing;
        fetchMissing.uploadAllowed = host.uploadMissing;
        fetchMissing.useHostFiles = host.useHostFiles;
        fetchMissing.notes = &hostNotes;
        fetchMissing.replacements = &replacements;
        fetchMissing.documentModels = bound.recordedModels();
    }
    if (const Errors refused = remoteConsentProblems(*compilation, context, workflow, allowRemote, fetchMissing); !refused.isEmpty())
        return refused;
    for (const Error &warning : budget.verdict.warnings)
        context.log(warning.message);
    for (const Error &note : hostNotes)
        context.log(note.message + QLatin1Char(' ') + note.hint);
    QJsonObject ranDocument = bound.toJson();
    if (!replacements.isEmpty()) {
        // A host gets the workflow's own file where this computer uses the person's: the run reads the workflow's.
        const Document changed = withUses(bound, replacements);
        compilation = compileDocument(changed, context.registry, settings);
        if (!compilation.ok())
            return compilation.errors();
        ranDocument = changed.toJson();
    }
    return startCompiledRun(compilation, ranDocument, workflow, false, context, allowRemote, alsoRead, hostNotes, false, overBudget);
}

canvas::BatchRunResult waitForRun(const RunFolder &folder, Context &context, const std::function<void(const QJsonObject &)> &onEvent) {
    bool cancelling = false;
    int orphaned = 0;
    qsizetype seen = 0;
    for (int pass = 0;; ++pass) {
        const QList<QJsonObject> events = folder.events();
        if (onEvent) {
            for (; seen < events.size(); ++seen)
                onEvent(events.at(seen));
        }
        for (auto it = events.crbegin(); it != events.crend(); ++it)
            if (it->value("event").toString() == "run.done") {
                const RunStatus status = parseRunStatus(it->value("status").toString());
                if (status == RunStatus::Ok)
                    return {QStringLiteral("ok"), {}, {}};
                if (status == RunStatus::Cancelled)
                    return {QStringLiteral("cancelled"), {}, QStringLiteral("Cancelled.")};
                const QString code = Error::fromJson(it->value("errors").toArray().at(0).toObject()).code;
                return {QStringLiteral("failed"), code, runMessage(*it)};
            }
        if (g_stop.load() && !cancelling) {
            cancelling = true;
            const std::optional<LaneEntry> entry = findRun(context.queueDir, context.lockPath, folder.id());
            cancelRun(folder, entry ? std::optional<QueueEntry>(entry->entry) : std::nullopt, context);
        }
        // A worker that died leaves no run.done (9.8): the same look as `fugue run --wait` takes.
        if (pass % 10 == 0) {
            endDeadRuns(context);
            const qint64 pid = qint64(folder.state().value("pid").toDouble());
            const bool orphan = !isTerminal(folder.status()) && !findRun(context.queueDir, context.lockPath, folder.id()) && !isRunWorker(pid, folder.id());
            orphaned = orphan ? orphaned + 1 : 0;
            if (orphaned >= 2)
                folder.finish(RunStatus::Failed, {makeError("internal", "The run's worker is gone.")}, utcNow());
        }
        if (isTerminal(folder.status()) && pass > 40 && folder.events().isEmpty())
            return {QStringLiteral("failed"), QStringLiteral("internal"), QStringLiteral("The run ended without a result.")};
        QThread::msleep(50);
    }
}

namespace {

canvas::BatchRunResult runOne(const Document &bound, const QString &workflow, Context &context) {
    const Result<RunFolder> folder = startBoundRun(bound, workflow, context);
    if (!folder)
        return {QStringLiteral("failed"), folder.errors().first().code, folder.errors().first().message};
    return waitForRun(*folder, context);
}

} // namespace

Reply canvasBatch(const Command &command, Context &context) {
    canvas::BatchSpec spec;
    const Result<canvas::BatchAction> action =
        canvas::loadBatchAction(command.positionals.at(0), {QStringLiteral(":/fugue/actions")}, context.registry);
    if (!action)
        return Reply::failure(action.errors());
    spec.action = action.value();
    spec.inFolder = command.positionals.at(1);
    spec.outFolder = command.positionals.at(2);
    if (command.has("prompt"))
        spec.prompt = command.value("prompt");
    if (command.has("seed")) {
        bool ok = false;
        const qint64 seed = command.value("seed").toLongLong(&ok);
        if (!ok || seed < 0)
            return Reply::failure(usageProblem(QStringLiteral("--seed is a whole number of 0 or more."), command.value("seed")));
        spec.seed = seed;
    }
    spec.keepCanvases = command.has("keep");
    const Result<canvas::PictureExport> picture = pictureOptions(command, command.has("format") ? QStringLiteral("picture") : QStringLiteral("picture.png"));
    if (!picture)
        return Reply::failure(picture.errors());
    spec.picture = picture.value();

    if (const Errors conflict = onDiskFlagConflict(command); !conflict.isEmpty())
        return Reply::failure(conflict);
    installStopHandlers();
    std::optional<Uses> uses; // found, and read, once: at the first picture, when nothing else refuses the batch

    bool streaming = false;
    canvas::BatchHooks hooks;
    hooks.cancelled = [] { return g_stop.load(); };
    hooks.event = [&](const QJsonObject &event) {
        streaming = true;
        context.line(command.json ? compactJson(event) : humanLine(event).toUtf8());
    };
    const Result<canvas::BatchReport> report = canvas::runBatch(
        spec, [&](const Document &bound, const QString &workflow) -> canvas::BatchRunResult {
            if (!uses) {
                uses = usesOnDisk(command) ? usesWhenAllCovered(bound, context) : Uses();
                if (stopRequested())
                    return {QStringLiteral("cancelled"), {}, QStringLiteral("Cancelled.")};
            }
            return runOne(withUses(bound, *uses), workflow, context);
        }, hooks);
    if (!report)
        return Reply::failure(report.errors());
    Reply reply;
    reply.streamed = streaming;
    reply.exitCode = report->failed() + report->cancelled() > 0 ? 1 : 0;
    if (command.json)
        context.line(compactJson(QJsonObject{{"event", "batch.report"}, {"report", report->toJson()}}));
    return reply;
}

} // namespace fugue::cli
