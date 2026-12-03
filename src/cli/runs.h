#pragma once

// Starting, queueing, running and cancelling runs across processes (spec 9.8).
//
// `fugue run` compiles, creates the run folder, writes the queue entry and starts a
// detached worker (`fugue __worker <run id>`, the same binary) that waits its turn
// and then runs the graph with runGraph(). Everything the worker needs is in the run
// folder: compiled.json and run.json (the workflow path).
//
// Who writes a run's run.json and its run.done, so that no two processes ever do:
//   - `fugue run` writes the first run.json (status queued) before it starts the worker,
//     and nothing after, unless the worker could not be started.
//   - While the run waits, nobody writes. Whoever takes its entry out of the queue ends it:
//     a cancel, or a process that found the entry's worker dead (Queue::remove(seen) lets
//     exactly one process have it).
//   - The worker owns the run from the moment it activates its entry: the scheduler
//     writes run.json (with the worker's pid) and run.done.
//   - If the worker died while active, the process that takes the engine lock and
//     removes the dead entry ends the run as failed.
// The worker's pid while it waits is in its queue entry only.

#include <optional>

#include "cli/commands.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/queue.h"
#include "engine/run_lane.h"
#include "engine/run_folder.h"

namespace fugue::cli {

// `fugue run`: returns {"run", "status": "queued"} at once, or with --wait streams
// events until run.done and exits 1 unless the run ended ok.
Reply startRun(const Command &command, Context &context);

// `fugue run <file> --sweep <node>.<input>=v1,v2 [--sweep ...] --to <node> --wait` (cli/sweep.cpp, #552): one run per cell, then one
// run that lays the pictures out as a sheet. Reached from startRun.
Reply sweepRun(const Command &command, Context &context);

// `--set <node>.<input>=<value>` applied to `document` (the form was checked by the argument parser): `usage` for a node it lacks.
Errors applySetOverrides(Document &document, const QStringList &overrides);

// The steps of `fugue run` after the compile: the run folder, the queue entry and a detached worker. `document` is the
// workflow as compiled (empty for a compiled graph), `file` the path the run is recorded under. Returns the queued run's
// folder, or why it could not start. `notes` are warnings the run says of itself (kept in run.json, given to the worker: they end in
// run.done's errors, each on its node). `alsoRead` are files this run may read besides the file roots (13.6): the sweep's sheet reads its cells' pictures, wherever the output folder is. The canvas batch (cli/canvas_batch.cpp) starts each picture's run this way.
// `laneAllowed` (`fugue run` only): the run is queued in the lane of the one RunPod instance or paired helper all its nodes are placed on
// (run_lane_choice.h), else in the local queue; every other start (canvas actions, a sweep's cells, an app) is local. The lane's name is
// in run.json as `lane`. "Run first" goes ahead of the waiting runs of that lane.
// `overBudget` (`--over-budget`): the instances this run may take past their monthly budget (#403 part 4), kept in the run folder for the worker.
Result<RunFolder> startCompiledRun(const Compilation &compilation, const QJsonObject &document, const QString &file, bool first, Context &context,
                                   const QJsonObject &allowRemote = {},
                                   const QStringList &alsoRead = {}, const Errors &notes = {}, bool laneAllowed = false,
                                   const QStringList &overBudget = {});

// `fugue runs cancel`: removes a waiting run's entry, or signals the worker.
Reply cancelRun(const Command &command, Context &context);
// The same, from what the queue held when it was read: `seen` is the run's entry then, if
// it had one. The queue may have moved on since, so a waiting entry is removed by its
// exact file; when that file is gone the worker has activated it, and is signalled.
Reply cancelRun(const RunFolder &folder, const std::optional<QueueEntry> &seen, const Context &context);

// The hidden `__worker <run id>` command: waits for the run's turn, runs it, and gives
// the process exit code as the reply's.
Reply runWorker(const Command &command, Context &context);

// Ends, as failed, every run whose worker died (9.8), in every lane (run_lane.h): the dead entries leave the queue
// (Queue::discardDead) and each of their runs gets its status, `ended` and run.done. Each lane's lock is taken for the look and let go.
void endDeadRuns(const Context &context);
// The same for the one lane `lane`, whose lock `lock` the caller may hold (a worker holds its lane's for its run); it is left as it was.
void endDeadRuns(const Context &context, const RunLane &lane, Lock &lock);
// Removes what killed processes left of answers being written (RunFolder::livePath): ends their dead runs, and removes the live.jsonl of
// every run that is not in the queue. Called when a window or a run's worker starts.
void sweepLive(const Context &context);

// Writes events as JSON lines as they arrive until run.done; returns its status once the run's worker has exited too (its last writes
// come after run.done). With `sayWaiting` (`fugue run --wait`, not `runs events --follow`) it says once, after about a second, that the
// run waits for another (#625).
RunStatus streamEvents(const RunFolder &folder, Context &context, bool sayWaiting = false);
// Tests: how long a run waits before it says so (0: a second), and before it says so with nobody to name (0: five seconds).
void setRunWaitingTimingForTest(int announceAfterMs, int announceUnnamedAfterMs);

} // namespace fugue::cli
