#include "cli/runs.h"
#include "engine/model_use.h"
#include "cli/use_on_disk.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QThread>

#include <atomic>
#include <csignal>
#include <unistd.h>

#include "cli/compile_step.h"
#include "cli/process.h"
#include "cli/run_text.h"
#include "engine/queue.h"
#include "engine/run_lane.h"
#include "engine/run_lane_choice.h"
#include "engine/rw_lock.h"
#include "engine/document.h"
#include "engine/input_binding.h"
#include "engine/json.h"
#include "engine/host_models.h"
#include "engine/prompt_styles.h"
#include "engine/remote_consent.h"
#include "engine/run_targets.h"
#include "engine/sweep.h"

namespace fugue::cli {

namespace {

std::atomic<bool> g_cancel{false};

void onSignal(int) { g_cancel.store(true); }

} // namespace

// --set <node>.<input>=<value>: the value is JSON when it parses as one (a number, true,
// "text"), else plain text (parseSetValue). The input then holds that literal, replacing a link.
Errors applySetOverrides(Document &document, const QStringList &overrides) {
    Errors errors;
    const Document before = document;
    QList<PortRef> changed;
    QSet<QString> given;
    for (const QString &text : overrides) {
        const int dot = text.indexOf('.');
        const int equals = text.indexOf('=');
        const QString node = text.left(dot);
        const QString input = text.mid(dot + 1, equals - dot - 1);
        const auto found = document.graph.nodes.find(node);
        if (found == document.graph.nodes.end()) {
            Error error = makeError("usage", QStringLiteral("--set names node \"%1\", which the workflow does not have.").arg(node),
                                    "Use the node's id as `fugue workflow describe` shows it.");
            for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it)
                error.valid.append(it.key());
            errors << error;
            continue;
        }
        setNodeInput(*found, input, parseSetValue(text.mid(equals + 1)));
        changed << PortRef{node, input};
        given.insert(changed.last().toString());
    }
    // A style set here takes the boxes still holding the one before.
    errors += followStyles(before, document, changed, given, StyleChange::Set);
    return errors;
}

namespace {

Error workerGone() {
    return makeError("internal", "The run's worker is gone.", "Start the run again with `fugue run`.");
}

} // namespace

void endDeadRuns(const Context &context, const RunLane &lane, Lock &lock) {
    for (const QString &gone : lane.queue().discardDead(lock)) {
        const Result<RunFolder> folder = RunFolder::open(context.runsRoot, gone);
        if (folder && !isTerminal(folder->status()))
            folder->finish(RunStatus::Failed, {workerGone()}, utcNow());
    }
}

void endDeadRuns(const Context &context) {
    for (const RunLane &lane : runLanes(context.queueDir, context.lockPath)) {
        Lock lock(lane.lockPath);
        endDeadRuns(context, lane, lock);
    }
}

void sweepLive(const Context &context) {
    endDeadRuns(context);
    const QSet<QString> queued = queuedRuns(context.queueDir);
    for (const QString &id : QDir(context.runsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const Result<RunFolder> folder = RunFolder::open(context.runsRoot, id);
        if (folder && QFile::exists(folder->livePath()) && !queued.contains(id)) // a run that goes is in a queue until it has ended
            QFile::remove(folder->livePath());
    }
}

namespace {

// Says that the run is waiting its turn (#625): its queue entry is not active, so another run, of this root or of
// another, has the engine or the GPU. It is the run of its own lane that is named (a lane waits for nothing of the others): the pid is
// the active run's in `lane`, else the process that holds either of the lane's locks (not
// `ownWorker`: the run's own worker briefly holds the engine lock while it tries for the GPU's). False, and nothing said,
// when nobody can be named and no other entry is active: the run may only be starting, so it is looked at again,
// unless `force` (its entry has been waiting a while): then it says so without a pid (#636).
bool announceWaiting(const RunFolder &folder, qint64 ownWorker, const RunLane &lane, Context &context, bool force) {
    qint64 pid = 0;
    bool otherActive = false;
    for (const QueueEntry &entry : lane.queue().entries())
        if (entry.active && entry.run != folder.id()) {
            otherActive = true;
            if (pid == 0 && entry.pid > 0)
                pid = entry.pid;
        }
    for (const QString &path : {lane.lockPath, lane.crossRootLock})
        if (pid == 0 && !path.isEmpty())
            pid = Lock::holderPid(path, ownWorker);
    if (pid == 0 && !otherActive && !force)
        return false;
    if (context.json) {
        QJsonObject event{{"event", "waiting"}, {"run", folder.id()}};
        if (pid > 0)
            event.insert("pid", double(pid));
        context.line(compactJson(event));
    } else {
        context.log(pid > 0 ? QStringLiteral("Waiting for another Fugue run to finish (pid %1)…").arg(pid)
                            : QStringLiteral("Waiting for another Fugue run to finish…"));
    }
    return true;
}

} // namespace

namespace {
std::atomic<int> g_announceAfterMs{1000};
std::atomic<int> g_announceUnnamedAfterMs{5000};
} // namespace

void setRunWaitingTimingForTest(int announceAfterMs, int announceUnnamedAfterMs) {
    g_announceAfterMs = announceAfterMs > 0 ? announceAfterMs : 1000;
    g_announceUnnamedAfterMs = announceUnnamedAfterMs > 0 ? announceUnnamedAfterMs : 5000;
}

namespace {
// The run has ended, but its worker still makes its last writes after run.done: the file-hash memo, its queue entry, an eviction of the
// result store. Whoever waits for the run's end waits for those too, so what it does next (another run, a `cache clear`, removing the
// folders) meets nothing still being written. A run that never had a worker has no pid, and a reused pid is no worker of this run.
// The worker still tidies for a few ms after the run's status is final (hash save, queue entry, cache
// eviction); a caller that acts on the run's folders at once must not race it. Its late work is bounded
// (the hash lock gives up after 10 s), so a worker still here after 30 s is stuck: say so and answer.
RunStatus afterWorker(const RunFolder &folder, Context &context, RunStatus status) {
    const qint64 pid = qint64(folder.state().value("pid").toDouble());
    QElapsedTimer waited;
    waited.start();
    while (isRunWorker(pid, folder.id())) {
        if (waited.elapsed() > 30000) {
            if (context.log)
                context.log(QStringLiteral("The run %1 has ended, but its worker (process %2) is still running after 30 s.")
                                .arg(folder.id())
                                .arg(pid));
            break;
        }
        QThread::msleep(20);
    }
    return status;
}
} // namespace

RunStatus streamEvents(const RunFolder &folder, Context &context, bool sayWaiting) {
    QElapsedTimer waited;
    waited.start();
    bool announced = !sayWaiting;
    int printed = 0;
    int settling = 0;
    int orphaned = 0;
    RunText text(folder, context, isatty(STDOUT_FILENO) && isatty(STDERR_FILENO));
    for (int pass = 0;; ++pass) {
        text.read();
        const QList<QJsonObject> events = folder.events();
        for (; printed < events.size(); ++printed)
            if (text.event(events.at(printed)))
                context.line(terminalSafe(compactJson(events.at(printed))));
        text.show();
        for (auto it = events.crbegin(); it != events.crend(); ++it)
            if (it->value("event").toString() == "run.done")
                return afterWorker(folder, context, parseRunStatus(it->value("status").toString()));
        const RunStatus state = parseRunStatus(folder.state().value("status").toString());
        // run.json is written just before run.done, so the event is given a moment to
        // arrive; after that its writer is gone and the state is the answer.
        if (isTerminal(state) && ++settling > 20)
            return afterWorker(folder, context, state);
        // A worker that died leaves no run.done (9.8): twice a second, look for runs
        // whose worker is gone and end them, this one included.
        if (pass % 10 == 0) {
            endDeadRuns(context);
            // Not ended, not in a queue and no worker: whoever took its entry ends it at
            // once, so seeing this twice means nobody will (a starter or canceller that
            // was killed half way).
            const qint64 pid = qint64(folder.state().value("pid").toDouble());
            const bool orphan = !isTerminal(folder.status())
                                && !findRun(context.queueDir, context.lockPath, folder.id()) && !isRunWorker(pid, folder.id());
            orphaned = orphan ? orphaned + 1 : 0;
            if (orphaned >= 2)
                folder.finish(RunStatus::Failed, {workerGone()}, utcNow());
        }
        if (!announced && waited.elapsed() >= g_announceAfterMs) {
            if (const std::optional<LaneEntry> mine = findRun(context.queueDir, context.lockPath, folder.id())) {
                if (mine->entry.active)
                    announced = true; // started: not looked at again
                else
                    announced = announceWaiting(folder, mine->entry.pid, mine->lane, context, waited.elapsed() >= g_announceUnnamedAfterMs);
            }
        }
        QThread::msleep(50);
    }
}

namespace {

// What `fugue run <file>` is to run: the file compiled, or the file itself when it
// already is a compiled graph (4.8). `document` is the workflow as compiled (after
// `--set`), empty for a compiled graph.
struct Plan {
    Plan(Compilation compiled, QJsonObject workflow, Errors warnings = {})
        : compilation(std::move(compiled)), document(std::move(workflow)), notes(std::move(warnings)) {}
    Compilation compilation;
    QJsonObject document;
    Errors notes; // warnings: a missing model whose same weights are on disk (#605)
};

Plan graphToRun(const Command &command, Context &context) {
    const QString file = command.positionals.at(0);
    const Result<QJsonObject> json = readJsonObject(file);
    if (json && json->contains("fugue-compiled")) {
        // Nothing is compiled, so what changes a compile has nothing to act on.
        for (const char *option : {"set", "to", "provider", "on", "use-on-disk"})
            if (command.has(option))
                return {makeError("usage", QStringLiteral("--%1 cannot be used with a compiled graph.").arg(option),
                                  "Run the workflow file itself with this option."), {}};
        const Errors providerProblems = registerProviders(context.registry);
        if (hasErrors(providerProblems))
            return {Compilation(providerProblems), {}};
        const Result<CompiledGraph> graph = CompiledGraph::fromJson(*json);
        const Errors problems = providerProblems + graph.problems();
        return {graph ? Compilation(graph.value(), problems) : Compilation(problems), {}};
    }
    // Not a compiled graph: a workflow document, whose loader reports what is wrong
    // with the file in a workflow's terms.
    Result<Document> document = Document::loadFile(file);
    if (!document)
        return {Compilation(document.errors()), {}};
    const Errors setErrors = applySetOverrides(*document, command.options.value("set"));
    if (!setErrors.isEmpty())
        return {Compilation(setErrors), {}};
    // The files on disk of the models it names that are not (#605): used for this run when asked, else said.
    Errors notes;
    if (const Errors conflict = onDiskFlagConflict(command); !conflict.isEmpty())
        return {Compilation(conflict), {}};
    if (usesOnDisk(command))
        *document = useOnDisk(*document, context);
    else
        notes = onDiskNotes(*document, context);
    return {compileDocument(*document, context.registry, {command.value("to"), command.value("provider"), command.value("on"), command.pauses()}),
            document->toJson(), notes};
}

} // namespace

Result<RunFolder> startCompiledRun(const Compilation &compilation, const QJsonObject &document, const QString &file, bool first, Context &context,
                                   const QJsonObject &allowRemote, const QStringList &alsoRead, const Errors &notes, bool laneAllowed,
                                   const QStringList &overBudget) {
    const Result<RunFolder> folder = RunFolder::create(context.runsRoot);
    if (!folder)
        return folder.errors();
    const QString workflow = QFileInfo(file).absoluteFilePath();
    // The worker reads both back. Without workflow.json the run would save its images
    // without their workflow (11.7), so a failed write ends the run before it starts.
    Errors written;
    if (!folder->writeCompiled(compilation->toJson()))
        written.append(makeError("permission_denied", "The compiled graph could not be written to " + folder->path() + "."));
    if (!document.isEmpty())
        written += folder->writeWorkflow(document);
    // The worker is not started here, so "the current directory" of 13.6 is recorded now.
    FileRoots roots = FileRoots::defaults(QDir::currentPath(), workflow);
    for (const QString &path : alsoRead)
        roots.read << canonicalPath(path);
    written += folder->writeRoots(roots);
    if (!allowRemote.isEmpty())
        written += folder->writeRemoteAllowed(allowRemote);
    if (!overBudget.isEmpty())
        written += folder->writeOverBudget(overBudget);
    if (hasErrors(written)) {
        folder->finish(RunStatus::Failed, written, utcNow());
        return written;
    }
    // The lane (run_lane.h): the one instance every node that may run is placed on, else the local queue. Nothing is asked of a host.
    RunLane lane = localLane(context.queueDir, context.lockPath);
    if (laneAllowed)
        if (const QString instance = laneInstanceFor(*compilation, context.registry, context.kernels, registeredInstances(context.registry)); !instance.isEmpty())
            lane = instanceLane(instance, context.queueDir, context.lockPath);
    folder->queued(workflow);
    { // before the queue entry: the worker reads the notes when it starts, and a caller reads the lane
        QJsonObject state = folder->state();
        if (!notes.isEmpty())
            state.insert("notes", toJson(notes));
        state.insert("lane", lane.name());
        folder->writeState(state);
    }

    const Queue queue = lane.queue();
    if (!ensureLane(lane) || !queue.enqueue(folder->id(), workflow, first)) {
        folder->finish(RunStatus::Failed, {}, utcNow());
        return makeError("internal", "The run queue could not be written.", "Check " + lane.queueDir);
    }
    QProcess worker;
    worker.setProgram(QCoreApplication::applicationFilePath());
    worker.setArguments({"__worker", folder->id()});
    worker.setStandardInputFile(QProcess::nullDevice());
    worker.setStandardOutputFile(QProcess::nullDevice());
    worker.setStandardErrorFile(QProcess::nullDevice());
    if (!worker.startDetached()) {
        queue.remove(folder->id());
        const Error error = makeError("internal", "The run worker could not be started.", worker.errorString());
        folder->finish(RunStatus::Failed, {error}, utcNow());
        return error;
    }
    // The worker records its own pid, in its queue entry and later in run.json; both
    // belong to it from here on (runs.h). Recording it from here would name a process
    // that may not have its command line yet (isRunWorker).
    return folder;
}

Reply startRun(const Command &command, Context &context) {
    if (command.has("sweep")) {
        if (command.has("fetch-missing") || command.has("use-host-files") || command.has("upload-missing"))
            return Reply::failure(makeError("usage", QStringLiteral("--%1 does not go with --sweep.").arg(command.has("fetch-missing") ? "fetch-missing" : command.has("upload-missing") ? "upload-missing" : "use-host-files"),
                                            "Get the models onto the host first (`fugue model get <workflow> --on <host>`)."));
        return sweepRun(command, context);
    }
    const QString file = command.positionals.at(0);
    const Plan plan = graphToRun(command, context);
    const Compilation &compilation = plan.compilation;
    if (!compilation.ok())
        return Reply::failure(compilation.errors());
    // Nothing is sent off this machine unless allowed (8.2, #404): refused here, with a code, before a worker is started.
    const Result<QJsonObject> allowRemote = allowRemoteFingerprints(command.options.value("allow-remote"), context);
    if (!allowRemote)
        return Reply::failure(allowRemote.errors());
    const Result<QStringList> overBudget = overBudgetNames(command.options.value("over-budget"), context);
    if (!overBudget)
        return Reply::failure(overBudget.errors());
    FetchMissing fetchMissing;
    fetchMissing.offered = true;
    fetchMissing.allowed = command.has("fetch-missing");
    fetchMissing.uploadAllowed = command.has("upload-missing");
    fetchMissing.useHostFiles = command.has("use-host-files");
    Errors hostNotes; // what the run says on its nodes of the host files it reads by name (#814)
    fetchMissing.notes = &hostNotes;
    Uses replacements;
    fetchMissing.replacements = &replacements;
    // The figure is only said in `run --json` (the text stays the run id, and `--wait` streams): it is asked for there alone, so a run that
    // needs no check for consent makes none for it otherwise (#403).
    CostEstimate estimate;
    if (command.json && !command.has("wait"))
        fetchMissing.cost = &estimate;
    // The month's budget of each paid service the run uses (#403 part 4): decided with the estimate, before the consent, any download or upload and
    // the run folder; the worker keeps to it again at each node.
    BudgetCheck budgetCheck{BudgetLeave::both(*overBudget), BudgetWay::Flag, {}};
    if (anyBudget(registeredInstances(context.registry)))
        fetchMissing.budget = &budgetCheck;
    fetchMissing.documentModels = plan.document.value("requires").toObject().value("models").toArray(); // the sources the workflow records
    if (const Errors refused = remoteConsentProblems(*compilation, context, file, *allowRemote, fetchMissing); !refused.isEmpty())
        return Reply::failure(refused);
    const BudgetVerdict &budget = budgetCheck.verdict;
    Compilation ran = compilation;
    QJsonObject ranDocument = plan.document;
    if (!replacements.isEmpty()) {
        // A host gets the workflow's own file where this computer uses the person's: the run reads the workflow's (the file on disk is not changed).
        Result<Document> swapped = Document::fromJson(plan.document);
        if (!swapped)
            return Reply::failure(swapped.errors());
        const Document changed = withUses(*swapped, replacements);
        ran = compileDocument(changed, context.registry, {command.value("to"), command.value("provider"), command.value("on"), command.pauses()});
        if (!ran.ok())
            return Reply::failure(ran.errors());
        ranDocument = changed.toJson();
    }
    const Result<RunFolder> folder = startCompiledRun(ran, ranDocument, file, command.has("first"), context, *allowRemote, {}, hostNotes, true, *overBudget);
    if (!folder)
        return Reply::failure(folder.errors());

    if (command.has("wait")) {
        for (const Error &note : plan.notes + budget.warnings)
            context.log(note.message + QLatin1Char(' ') + note.hint);
        Reply reply;
        reply.streamed = true;
        reply.exitCode = streamEvents(*folder, context, true) == RunStatus::Ok ? 0 : 1;
        return reply;
    }
    QJsonObject queued{{"run", folder->id()}, {"status", runStatusName(RunStatus::Queued)}, {"lane", folder->state().value("lane").toString()}};
    if (command.json && estimate.hasEstimate()) // what the run will cost, before it does; the record after it is run.json's `cost` (spec 8.12). The text stays the run id alone: scripts capture it.
        queued.insert("cost", estimate.toJson());
    if (!budget.figures.isEmpty()) // what is left of each budget the run touches, with this run's estimate
        queued.insert("budget", budget.toJson());
    Reply reply = Reply::success(queued, folder->id());
    reply.errors = plan.notes + hostNotes + budget.warnings; // warnings only
    return reply;
}

Reply cancelRun(const Command &command, Context &context) {
    const Result<RunFolder> folder = RunFolder::open(context.runsRoot, command.positionals.at(0));
    if (!folder)
        return Reply::failure(folder.errors());
    const std::optional<LaneEntry> found = findRun(context.queueDir, context.lockPath, folder->id());
    return cancelRun(*folder, found ? std::optional<QueueEntry>(found->entry) : std::nullopt, context);
}

Reply cancelRun(const RunFolder &folder, const std::optional<QueueEntry> &seen, const Context &context) {
    const QString id = folder.id();
    const auto ended = [&](RunStatus status) {
        return Reply::success(QJsonObject{{"id", id}, {"status", runStatusName(status)}, {"cancelled", false}},
                              QStringLiteral("%1 had already ended (%2).").arg(id, runStatusName(status)));
    };
    RunStatus status = folder.status();
    if (isTerminal(status))
        return ended(status);
    // The run is in one lane for its whole life, wherever `seen` was read: its entry is taken out of that lane's queue.
    const std::optional<LaneEntry> there = findRun(context.queueDir, context.lockPath, id);
    std::optional<QueueEntry> entry = seen;
    if (entry && !entry->active) {
        // Waiting: take its entry out. Getting the file is what makes the run ours to end;
        // its worker finds the entry gone and exits.
        if (there && there->lane.queue().remove(*entry)) {
            folder.finish(RunStatus::Cancelled, {}, utcNow());
            return Reply::success(QJsonObject{{"id", id}, {"status", runStatusName(RunStatus::Cancelled)}, {"cancelled", true}},
                                  QStringLiteral("Cancelled %1.").arg(id));
        }
        // The file is gone: its worker activated it meanwhile, or someone else removed it.
        const std::optional<LaneEntry> now = findRun(context.queueDir, context.lockPath, id);
        entry = now ? std::optional<QueueEntry>(now->entry) : std::nullopt;
    }
    // The window's own run: no signal reaches it, so it is asked through the run folder,
    // while that window lives (its pid and start time); a gone one's run is ended below.
    if (entry && entry->inProcess && entry->pid > 0 && processStartTime(entry->pid) == entry->processStart
        && folder.requestCancel())
        return Reply::success(QJsonObject{{"id", id}, {"status", "cancelling"}, {"cancelled", true}},
                              QStringLiteral("Cancelling %1.").arg(id));
    // Active (or about to be): the worker ends the run when it is told to. Only a process
    // that really is this run's worker is signalled; a pid may have been reused.
    const qint64 pid = entry && entry->pid > 0 ? entry->pid : qint64(folder.state().value("pid").toDouble());
    if (signalRunWorker(pid, id, SIGTERM))
        // Not a run status: the worker has been told, and the run is cancelled once it ends.
        return Reply::success(QJsonObject{{"id", id}, {"status", "cancelling"}, {"cancelled", true}},
                              QStringLiteral("Cancelling %1.").arg(id));
    // No worker to signal. If it died, its entry is dead and the run is ended as failed.
    endDeadRuns(context);
    status = folder.status();
    if (isTerminal(status) && status != RunStatus::Failed)
        return ended(status); // it ended by itself meanwhile
    if (!isTerminal(status)) {
        if (findRun(context.queueDir, context.lockPath, id))
            return Reply::failure(makeError("internal", QStringLiteral("The worker of %1 could not be signalled.").arg(id),
                                            "Try again in a moment."));
        folder.finish(RunStatus::Failed, {workerGone()}, utcNow()); // no entry and no worker: nothing will end it
    }
    return Reply::failure(makeError("internal", QStringLiteral("The worker of %1 is gone; the run is marked failed.").arg(id),
                                    "Start the run again with `fugue run`."));
}

namespace {

int work(const QString &runId, Context &context) {
    const Result<RunFolder> folder = RunFolder::open(context.runsRoot, runId);
    if (!folder)
        return 1;
    struct sigaction action {};
    action.sa_handler = onSignal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);

    // The lane the starter put the run in (run_lane.h): its queue and its lock are this run's turn. An entry nowhere is a run that
    // was cancelled before its worker came.
    const std::optional<LaneEntry> placed = findRun(context.queueDir, context.lockPath, runId);
    if (!placed)
        return 1;
    const RunLane lane = placed->lane;
    const Queue queue = lane.queue();
    if (!lane.isLocal() && lane.instance.isEmpty()) {
        // The lane's name is gone (its lane.json was removed): the run cannot be told where it may go, and never runs on the local GPU by mistake.
        queue.remove(runId);
        folder->finish(RunStatus::Failed, {makeError("internal", "The lane of this run has lost its name, so the run cannot go anywhere.", "Start the run again with `fugue run`.")}, utcNow());
        return 1;
    }
    Lock lock = lane.makeLock();
    // The result store's lock (rw_lock.h), shared for the run's life, taken after the engine lock (the order there says).
    const QString resultsRoot = ResultCache::defaultRoot();
    RwLock store(RwLock::storePathFor(resultsRoot));
    queue.setPid(runId, qint64(::getpid())); // before anything that ends dead runs: a slow start is not a worker that never came
    sweepLive(context);

    // Wait for my turn: my entry first in the queue, and the lock.
    for (;;) {
        QueueEntry mine;
        if (!queue.find(runId, &mine))
            return 1; // cancelled while waiting; whoever removed the entry ends the run
        if (g_cancel.load()) {
            // Told to stop while waiting. The run is mine to end only if I am the one
            // who takes its entry out.
            if (queue.remove(mine))
                folder->finish(RunStatus::Cancelled, {}, utcNow());
            return 1;
        }
        endDeadRuns(context, lane, lock);
        const QList<QueueEntry> entries = queue.entries();
        if (!entries.isEmpty() && entries.first().run == runId && lock.tryAcquire()) {
            // The cleaning that wants the store alone comes first, then the shared hold, once and without waiting: a clear
            // that holds the store lets go of the engine lock only after it, so the lock goes back and the next pass tries again.
            collectGarbageIfDue(context, resultsRoot);
            // A lane's run adds to a store that is waiting for an eviction only when the eviction was done: a store far over its limit
            // that a refused run left behind (`evict.due`) is evicted now, once and alone, and only a refusal holds this run back.
            const bool settled = lane.isLocal() || settleEvictionDue(resultsRoot);
            if (settled && store.tryShared() && queue.activate(runId))
                break;
            if (!store.sharedHeld())
                lock.release();
        }
        QThread::msleep(50);
    }

    // providers.json is read now, when the run's turn has come: it may have changed, or
    // broken, since `fugue run` compiled. A file that cannot be used fails the run with
    // the reason; an instance that cannot be made is a warning of the run.
    const Errors providerProblems = registerProviders(context.registry);
    // A lane's run was queued for an instance as the providers were then: asked again now that they are read again, so a name that has
    // become this computer's, or another kind of instance, ends the run before it can use this GPU without the engine lock.
    if (!lane.isLocal() && !hasErrors(providerProblems))
        if (const std::optional<Error> gone = laneInstanceError(lane.instance, registeredInstances(context.registry))) {
            folder->finish(RunStatus::Failed, {*gone}, utcNow());
            queue.remove(runId);
            return 1;
        }
    const Result<CompiledGraph> graph = hasErrors(providerProblems) ? Result<CompiledGraph>(providerProblems)
                                                                    : CompiledGraph::fromJson(folder->compiled());
    if (!graph) {
        folder->finish(RunStatus::Failed, graph.errors(), utcNow());
        queue.remove(runId);
        return 1;
    }
    Process process(context);
    RunOptions options;
    options.warnings = providerProblems;
    options.onlyInstance = lane.instance; // empty for the local lane
    for (const QJsonValue &note : folder->state().value("notes").toArray()) // what `fugue run` found the run says of itself (startCompiledRun)
        options.warnings << Error::fromJson(note.toObject());
    options.workflow = folder->state().value("workflow").toObject().value("path").toString();
    options.document = folder->workflow();
    options.roots = folder->roots();
    {
        const QList<ProviderInstance> instances = registeredInstances(context.registry);
        options.remoteAllowed = RemoteConsent().allowedNames(instances);
        options.remoteAllowed += RemoteConsent::matching(folder->remoteAllowed(), instances);
        for (const QString &name : folder->overBudget()) { // `--over-budget` is a yes to both kinds
            options.overBudget.insert(name);
            options.unpricedBudget.insert(name);
        }
    }
    // An SSH host's helper lives only as long as this process's session (8.7): the files a run reads there by name and size are asked to be
    // hashed from here too, so the host hashes them while the job runs (`fugue run`'s own ask ended with its process). #814
    // Not from a lane's run: it never uses an ssh host, and the ask would start a session, so a second helper, on a host nobody wanted.
    if (lane.isLocal())
        for (const ProviderInstance &instance : registeredInstances(context.registry)) {
            if (!instance.enabled || instance.type != QLatin1String("ssh"))
                continue;
            QStringList names;
            for (const UnverifiedUse &use : HostModelCache::shared().unverified(instance))
                if (!names.contains(use.name))
                    names << use.name;
            if (!names.isEmpty())
                requestHostHashes(instance, names);
        }
    const RunOutcome outcome = runGraph(*graph, *folder, process.environment, options, &g_cancel);
    queue.remove(runId);
    process.cache.evictAtRunEnd(store); // lets the shared hold go, then evicts if no other run holds the store
    return outcome.status == RunStatus::Ok ? 0 : 1;
}

} // namespace

Reply runWorker(const Command &command, Context &context) {
    Reply reply;
    reply.streamed = true;
    reply.exitCode = work(command.positionals.at(0), context);
    return reply;
}

} // namespace fugue::cli
