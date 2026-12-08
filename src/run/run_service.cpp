#include "run/run_service.h"

#include "engine/picture_identity.h"
#include <algorithm>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QMetaObject>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <QPointer>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <memory>
#include <utility>

#include "cli/process.h"
#include "cli/runs.h"
#include "engine/compile_for_run.h"
#include "engine/compiler.h"
#include "engine/trust_store.h"
#include "engine/file_hashes.h"
#include "engine/gpu_estimate.h"
#include "engine/gpu_peaks.h"
#include "engine/helper_provider.h"
#include "engine/host_models.h"
#include "engine/model_use.h"
#include "engine/onnx_addon.h"
#include "engine/paths.h"
#include "engine/budget_check.h"
#include "engine/cost_estimate.h"
#include "engine/spend_ledger.h"
#include "engine/run_times.h"
#include "engine/cache_manager.h"
#include "engine/queue.h"
#include "engine/remote_consent.h"
#include "cli/compile_step.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"
#include "engine/run_lane.h"
#include "engine/run_lane_choice.h"
#include "engine/run_targets.h"
#include "engine/rw_lock.h"
#include "engine/scheduler.h"

namespace fugue {

namespace {

constexpr int kThumbnailWidth = 512;
// How long a closing window waits for its active run to end after cancelling it.
constexpr int kShutdownWaitMs = 5000;

QDateTime now() { return QDateTime::currentDateTimeUtc(); }

// A copy of the image at `path`, at most kThumbnailWidth wide, made once per content.
QJsonObject thumbnailOf(const QJsonObject &handle, const QString &dir) {
    const QString path = handle.value("path").toString();
    if (path.isEmpty())
        return {};
    QString key = pictureIdentity(handle.value("hash").toString());
    if (key.isEmpty()) {
        const QFileInfo info(path);
        key = QString::fromLatin1(
            QCryptographicHash::hash((path + QString::number(info.lastModified().toMSecsSinceEpoch()) + ':'
                                      + QString::number(info.size()))
                                         .toUtf8(),
                                     QCryptographicHash::Sha256)
                .toHex());
    }
    const QString file = dir + '/' + key + QStringLiteral("-%1.png").arg(kThumbnailWidth);
    QImageReader reader(path);
    reader.setAutoTransform(true);
    QSize size = reader.size();
    // The size as seen: the reader's is the stored one, also under an EXIF quarter turn (the scaled size below is stored too).
    const QSize seen = reader.transformation().testFlag(QImageIOHandler::TransformationRotate90) ? size.transposed() : size;
    int width = handle.value("width").toInt(seen.width());
    int height = handle.value("height").toInt(seen.height());
    if (width <= 0 || height <= 0)
        return {};
    if (QFile existing(file); existing.exists()) {
        // In use again: kept from pruning for another 7 days.
        if (existing.open(QIODevice::ReadWrite))
            existing.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
    } else {
        if (size.isValid() && size.width() > kThumbnailWidth)
            reader.setScaledSize(QSize(kThumbnailWidth, qMax(1, size.height() * kThumbnailWidth / size.width())));
        const QImage image = reader.read();
        if (image.isNull() || !QDir().mkpath(dir))
            return {};
        // Written under a name of its own and renamed, so a reader never sees half a file, and two threads that make the same
        // thumbnail (each lane has its own) never write one file.
        const QString part = file + QLatin1Char('.') + QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".part");
        if (!image.save(part, "PNG") || !QFile::rename(part, file)) {
            QFile::remove(part);
            if (!QFileInfo::exists(file))
                return {};
        }
    }
    // "source" is the full image, the one Open, Copy and Save Image act on.
    return {{"url", QUrl::fromLocalFile(file).toString()}, {"width", width}, {"height", height}, {"source", path}};
}

// What stands in for a thumbnail of a video or audio result: a label, a video's shape, and the file
// for the player on the node (a first frame would need ffmpeg per result; the player shows it).
QJsonObject mediaLabel(const QJsonObject &handle) {
    const QString type = handle.value("type").toString();
    if (type != QLatin1String("video") && type != QLatin1String("audio"))
        return {};
    const int seconds = qRound(handle.value("duration").toDouble());
    const QString length = QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
    // `mediaPath` is the file itself, which the node's player plays (a thumbnail's `source` is for pictures).
    QJsonObject label{{"label", (type == QLatin1String("video") ? RunService::tr("Video") : RunService::tr("Audio"))
                                    + QStringLiteral(" \u00b7 ") + length},
                      {"type", type},
                      {"mediaPath", handle.value("path").toString()},
                      {"duration", handle.value("duration").toDouble()}};
    if (type == QLatin1String("video")) {
        label.insert("width", handle.value("width").toInt());
        label.insert("height", handle.value("height").toInt());
        // Video Frame's face counts the frames as its kernel does (engine/frame_pick.h), from the same probe.
        label.insert("frames", handle.value("frames").toInteger());
        label.insert("fps", handle.value("fps").toDouble());
    }
    return label;
}

bool isImage(const QJsonValue &value) {
    return value.isObject() && value.toObject().value("type") == QLatin1String("image")
           && value.toObject().contains("path");
}

} // namespace

QJsonObject runThumbnailOf(const QJsonObject &handle, const QString &dir) { return thumbnailOf(handle, dir); }

// Lives on the run thread; every method runs there.
class RunThread : public QObject {
    Q_OBJECT

    struct Parked {
        QString id;
        RunRequest request;
        bool consented = false; // the person said yes to what it sends (answerRemote) while a check was under way
    };

public:
    // `instance` empty: the local lane's thread; else the thread of that instance's lane (run_lane.h), which is given runs that have been
    // through the local thread's questions (startInLane) and never checks.
    explicit RunThread(RunSetup setup, QString instance = {}) : m_setup(std::move(setup)), m_instance(std::move(instance)) {
        m_gate->owner = this;
        // What ends a run of this thread's own frees its tab's next run (a run of another lane tells the local thread through noteEvent).
        connect(this, &RunThread::event, this, &RunThread::noteEvent, Qt::DirectConnection);
    }

    ~RunThread() override { closeGate(); }

    void closeGate() {
        std::lock_guard<std::mutex> lock(m_gate->mutex);
        m_gate->owner = nullptr;
    }

    void init() {
        const bool local = m_instance.isEmpty();
        if (m_setup.addNodeTypes) {
            m_setup.addNodeTypes(m_context.registry);
            if (local) // a lane thread never compiles
                m_setup.addNodeTypes(m_compileRegistry);
        }
        if (m_setup.addKernels)
            m_setup.addKernels(m_context.kernels);
        if (!m_setup.registerProviders)
            m_setup.registerProviders = cli::registerProviders;
        m_context.runsRoot = m_setup.runsRoot.isEmpty() ? RunFolder::defaultRoot() : m_setup.runsRoot;
        m_context.queueDir = m_setup.queueDir.isEmpty() ? Queue::defaultDir() : m_setup.queueDir;
        m_context.lockPath = m_setup.lockPath.isEmpty() ? Queue::defaultLockPath() : m_setup.lockPath;
        m_process = std::make_unique<cli::Process>(
            m_context, m_setup.cacheRoot.isEmpty() ? ResultCache::defaultRoot() : m_setup.cacheRoot,
            m_setup.hashesPath.isEmpty() ? FileHashes::defaultPath() : m_setup.hashesPath);
        m_process->environment.models = &m_models;
        m_lane = local ? localLane(m_context.queueDir, m_context.lockPath) : instanceLane(m_instance, m_context.queueDir, m_context.lockPath);
        if (local)
            cli::sweepLive(m_context); // every lane's: the local thread is made first and lives as long as the window
        m_thumbnails = m_setup.thumbnailDir.isEmpty() ? thumbnailsDir() : m_setup.thumbnailDir;
        m_lock = std::make_unique<Lock>(m_lane.lockPath, m_lane.crossRootLock);
        m_store = std::make_unique<RwLock>(RwLock::storePathFor(m_process->cache.root()));
        m_poll = new QTimer(this);
        m_poll->setInterval(50);
        connect(m_poll, &QTimer::timeout, this, &RunThread::poll);
    }

    // Called while the thread still runs, maybe inside checkGraph's own event loop: ends the
    // runs, and leaves what a check may still be using to teardown().
    void shutdown() {
        m_quitting = true;
        m_poll->stop();
        if (m_checkAbort)
            m_checkAbort->abort(); // a check under way (askRemote's) ends at once and the run it was for is not queued
        for (const Asking &asking : std::as_const(m_askings))
            for (const Parked &run : asking.runs)
                emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
        m_askings.clear();
        for (const BudgetAsking &asking : std::as_const(m_budgetAskings))
            for (const Parked &run : asking.runs)
                emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
        m_budgetAskings.clear();
        for (Downloading &down : m_downloads) {
            for (const Parked &run : std::as_const(down.runs))
                emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
            down.runs.clear();
            down.stop->store(true);
        }
        for (const Downloading &down : std::as_const(m_downloads))
            if (down.worker) // the fetch asks its host to stop and ends within a poll; one that does not is left: it owns what it uses
                down.worker->waitDone(m_setup.downloadStopWaitMs);
        m_downloads.clear();
        closeGate(); // a fetch that ends later has nobody to tell
        for (const Parked &parked : std::as_const(m_parked))
            emit event(parked.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
        m_parked.clear();
        for (const Deferred &deferred : std::as_const(m_deferred)) // held back for an earlier run of their tab: never queued
            emit event(deferred.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
        m_deferred.clear();
        for (const Waiting &waiting : std::as_const(m_waiting))
            if (queue().remove(waiting.folder.id()))
                waiting.folder.finish(RunStatus::Cancelled, {}, now());
        m_waiting.clear();
        if (m_setup.duringShutdown)
            m_setup.duringShutdown();
        if (m_active)
            endActiveRun();
        m_store.reset();
        m_lock.reset();
    }

    // The active run, cancelled as the window closes: given kShutdownWaitMs to end as a run
    // does (its provider jobs cancelled, run.done written, the file-hash memo saved), else
    // deleted (which waits for its kernels) and ended here, so its folder never stays
    // "running" with no one left to end it.
    void endActiveRun() {
        if (!m_active->isFinished()) {
            QEventLoop loop;
            connect(m_active.get(), &Run::finished, &loop, &QEventLoop::quit);
            QTimer::singleShot(kShutdownWaitMs, &loop, &QEventLoop::quit);
            m_active->cancel();
            if (!m_active->isFinished())
                loop.exec();
        }
        const bool finished = m_active->isFinished();
        m_active.reset();
        if (!finished) {
            if (m_activeFolder && !isTerminal(m_activeFolder->status()))
                m_activeFolder->finish(RunStatus::Cancelled, {}, now());
            m_process->hashes.save();
        }
        queue().remove(m_activeId);
        m_process->cache.evictAtRunEnd(*m_store); // as the run's end does (begin)
    }

    // On the run thread once its event loop has ended (QThread::finished), so no check is
    // under way: the providers go with the thread they belong to.
    void teardown() {
        m_context.registry.setProviders({});
        m_compileRegistry.setProviders({});
        m_process.reset();
    }

    // The runs of one tab (RunRequest::serial), in the order they were started: where each is (its lane, once it is known) until it ends.
    struct Flight {
        QString id;
        QString serial;
        bool classified = false;
        QString lane; // the instance whose lane it is in; empty: the local lane
    };
    struct Deferred {
        QString id;
        RunRequest request;
        Compilation compilation;
        QString lane;
    };

    // `consented`: the person has said yes to what the run sends off this machine (answerRemote), so it is not asked again.
    void start(const QString &id, const RunRequest &asked, bool consented = false) {
        Q_ASSERT(m_lane.isLocal()); // a lane thread is given runs that went through all this (startInLane)
        if (m_quitting)
            return;
        noteArrival(id, asked);
        // checkGraph waits on providers with an event loop of its own, which delivers what is
        // queued here meanwhile: a start then waits for the check to end (compiling would
        // replace the providers the check is using), which it ends at once. A check waits
        // on describe() (a paired host: up to its transfer timeout); a run does not.
        if (m_checking) {
            m_parked.append({id, asked, consented}); // a yes given meanwhile is not asked for again
            if (m_checkAbort)
                m_checkAbort->abort();
            return;
        }
        RunRequest request = asked;
        if (const auto answer = m_batchBudgets.constFind(request.batch); answer != m_batchBudgets.cend()) { // an earlier run of its click was decided: so is this one
            if (answer->cancelled) {
                emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                return;
            }
            for (const QString &name : answer->over)
                if (!request.overBudget.contains(name))
                    request.overBudget << name;
            for (const QString &name : answer->unpriced)
                if (!request.unpricedBudget.contains(name))
                    request.unpricedBudget << name;
        }
        const Compilation compilation = compileRequest(request);
        if (!compilation.ok()) {
            emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)},
                            {"errors", toJson(compilation.errors())}});
            return;
        }
        if (!consented) {
            const Consent consent = askRemote(id, request, compilation.value());
            if (m_quitting || consent != Consent::Go)
                return; // asked (it waits), or the check was cut short (it is started again first), or the window is closing
        }
        admit(id, request, compilation);
    }

    // --- lanes (spec 9.2, 9.8) ---

    // How the local thread hands a run to a lane's thread (made by the window's RunService, on its own thread): the lane's instance and
    // what is to be done there. Set before the thread starts.
    std::function<void(const QString &run, const QString &instance, const std::function<void(RunThread *)> &deliver)> m_handOver;

    // The run has been through its questions. Which lane it goes in (the CLI's classifier, asked now and never again: a run is in one
    // lane for its whole life), and whether an earlier run of its tab holds it back; then it is queued, here or in its lane.
    void admit(const QString &id, const RunRequest &request, const Compilation &compilation) {
        QString lane;
        if (request.lanes && !request.live)
            lane = laneInstanceFor(compilation.value(), m_compileRegistry, m_context.kernels, cli::registeredInstances(m_compileRegistry));
        if (Flight *flight = flightOf(id)) {
            flight->classified = true;
            flight->lane = lane;
        }
        m_deferred.append(Deferred{id, request, compilation, lane});
        releaseDeferred();
        // Still held back for an earlier run of its tab: it has no queue entry, so the window is told, for its Queue area.
        for (const Deferred &held : std::as_const(m_deferred))
            if (held.id == id)
                emit event(id, {{"event", "run.held"}, {"workflow", request.workflow}, {"lane", lane}});
    }

    // "Run first" of a run that is held back: it goes ahead of the waiting runs of its lane once it is let go.
    void runFirst(const QString &id) {
        for (Deferred &held : m_deferred)
            if (held.id == id)
                held.request.first = true;
    }

    // Every deferred run that no earlier run of its tab holds back goes, in the order the runs were started.
    void releaseDeferred() {
        for (bool again = true; again && !m_quitting;) {
            again = false;
            int best = -1, bestAt = 0;
            for (int i = 0; i < m_deferred.size(); ++i) {
                const int at = flightIndex(m_deferred.at(i).id);
                if (at >= 0 && blocked(at))
                    continue;
                if (best < 0 || at < bestAt) {
                    best = i;
                    bestAt = at;
                }
            }
            if (best < 0)
                break;
            const Deferred ready = m_deferred.takeAt(best);
            go(ready);
            again = !m_deferred.isEmpty();
        }
    }

    void go(const Deferred &run) {
        const Errors notes = m_notes.take(run.id);
        if (run.lane.isEmpty()) {
            enqueue(run.id, run.request, run.compilation, notes);
            return;
        }
        if (!m_handOver) {
            emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)},
                                {"errors", toJson(Errors{makeError("internal", "There is no lane for this run.")})}});
            return;
        }
        m_handOver(run.id, run.lane, [id = run.id, request = run.request, compilation = run.compilation, notes](RunThread *lane) {
            lane->startInLane(id, request, compilation, notes);
        });
    }

    // A lane's thread is given the run: the same steps as a local one's, in the lane's queue and under its lock.
    void startInLane(const QString &id, const RunRequest &request, const Compilation &compilation, const Errors &notes) {
        Q_ASSERT(!m_lane.isLocal());
        if (m_quitting) {
            emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
            return;
        }
        enqueue(id, request, compilation, notes);
    }

    void noteArrival(const QString &id, const RunRequest &request) {
        if (request.serial.isEmpty() || flightIndex(id) >= 0)
            return;
        Flight flight;
        flight.id = id;
        flight.serial = request.serial;
        m_flights.append(flight);
    }
    int flightIndex(const QString &id) const {
        for (int i = 0; i < m_flights.size(); ++i)
            if (m_flights.at(i).id == id)
                return i;
        return -1;
    }
    Flight *flightOf(const QString &id) {
        const int at = flightIndex(id);
        return at < 0 ? nullptr : &m_flights[at];
    }
    // Whether an earlier run of the same tab is in another lane, or not placed in one yet: then this one waits for it to end. A run with
    // no tab (a canvas action) is never held back.
    bool blocked(int at) const {
        const Flight &run = m_flights.at(at);
        for (int i = 0; i < at; ++i) {
            const Flight &before = m_flights.at(i);
            if (before.serial == run.serial && (!before.classified || before.lane != run.lane))
                return true;
        }
        return false;
    }
    // Any run's end, this thread's or a lane's (RunService connects the lane threads' events here): its tab's next run may go.
    void noteEvent(const QString &run, const QJsonObject &event) {
        if (event.value("event").toString() != QLatin1String("run.done"))
            return;
        const int at = flightIndex(run);
        if (at < 0)
            return;
        m_flights.removeAt(at);
        if (!m_deferred.isEmpty() && !m_quitting)
            QTimer::singleShot(0, this, [this] { releaseDeferred(); });
    }

    // A run's folder and its entry in its lane's queue, then it waits for its turn (poll). `notes`: what it says of itself when it starts.
    void enqueue(const QString &id, const RunRequest &request, const Compilation &compilation, const Errors &notes) {
        const Result<RunFolder> folder = RunFolder::create(m_context.runsRoot, id);
        if (!folder) {
            emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)},
                            {"errors", toJson(folder.errors())}});
            return;
        }
        Errors written;
        if (!folder->writeCompiled(compilation->toJson()))
            written << makeError("permission_denied", "The compiled graph could not be written to " + folder->path() + ".");
        written += folder->writeWorkflow(request.document.toJson());
        if (m_setup.roots)
            written += folder->writeRoots(*m_setup.roots);
        if (!hasErrors(written) && (!ensureLane(m_lane) || !queue().enqueueForThisProcess(id, request.workflow, request.first)))
            written << makeError("internal", "The run queue could not be written.", "Check " + m_lane.queueDir);
        if (hasErrors(written)) {
            queue().remove(id);
            emit event(id, folder->finish(RunStatus::Failed, written, now()));
            return;
        }
        folder->queued(request.workflow);
        emit event(id, {{"event", "run.queued"}});
        Waiting waiting{folder.value(), compilation.value(), {}, request.noPictures};
        waiting.options.workflow = request.workflow;
        waiting.options.document = request.document.toJson();
        waiting.options.roots = m_setup.roots;
        waiting.options.overBudget = QSet<QString>(request.overBudget.cbegin(), request.overBudget.cend());
        waiting.options.unpricedBudget = QSet<QString>(request.unpricedBudget.cbegin(), request.unpricedBudget.cend());
        waiting.options.spendPath = m_setup.spendPath;
        waiting.options.warnings = compilation.problems() + notes;
        m_waiting.append(waiting);
        m_poll->start();
        poll();
    }

    enum class Consent { Go, Asked, Again, Refused };

    // Before a run is queued: when some instance is off-machine, looks at the graph as the run would (a check) and, when it
    // would send data to one the person has not allowed, keeps the request and asks (remoteConsentNeeded). Asked: the run waits
    // for answerRemote and is the same run (its id) afterwards; a run of the same batch that needs the same answer joins the
    // question instead of asking again. Again: another start or a run's turn cut the check short, so the request goes back to
    // the front of the parked ones and is checked again; it is never queued unasked.
    // The monthly budget (#403 part 4) is the first question: decided with the estimate, before the consent and before any model is looked for, planned
    // for download or sent, so a run the person turns down for its budget has moved nothing. A run they say "Run anyway" to starts again, and its
    // other questions follow.
    Consent askRemote(const QString &id, const RunRequest &request, const CompiledGraph &graph) {
        Q_ASSERT(m_lane.isLocal()); // a lane thread never checks
        const QList<ProviderInstance> instances = cli::registeredInstances(m_compileRegistry);
        const bool budgeted = !request.live && cli::anyBudget(instances);
        // A node a person placed (a pin, or the workflow's Run on) is checked too: a target that is gone refuses the run here, before it queues (#405).
        // A live preview never waits for it: a target that is down fails the run at its node, with the reason.
        if (!anyOffMachine(instances) && (request.live || !placedElsewhere(graph, instances)) && !budgeted)
            return Consent::Go;
        RemoteConsent consent(consentPath());
        consent.prune(instances);
        RunEnvironment environment = m_process->environment;
        environment.registry = &m_compileRegistry;
        RunOptions options;
        options.workflow = request.workflow;
        options.document = request.document.toJson();
        options.roots = m_setup.roots;
        CheckAbort abort;
        m_checking = true;
        m_checkAbort = &abort;
        m_checkingRun = id;
        const GraphCheck check = checkGraph(graph, environment, options, &abort);
        // What the month's budget has to say of the run: from the estimate, as soon as the check is made.
        BudgetNeed budget;
        if (budgeted && !check.aborted && !m_quitting && !m_batchBudgets.contains(request.batch)) {
            budget = budgetNeed(graph, check, request, instances);
            if (budget.none()) // the runs of its click that are checked after this one need not look again: the month then holds this click's first runs
                rememberBatch(request.batch, {});
        }
        // The models a placed node needs are looked up in its host's list, asked once when it is unknown: still part of the check, so
        // a start that comes meanwhile waits for it as it does for checkGraph.
        Errors refused;
        QList<HostModelNeed> lacking; // models the hosts lack: offered for download, not refused (spec 8.3)
        if (!check.aborted && !m_quitting)
            refused = request.live ? placementRefusals(check)
                                   : preRunRefusals(graph, check, m_compileRegistry, instances, m_setup.hostHas, {}, &abort, nullptr, &lacking);
        // Where the models the hosts lack come from: still part of the check, because it may hash a file here for a minute, and a Cancel or a quit
        // must stop that (the hash polls the events and the abort), as they stop checkGraph's wait.
        HostDownloadPlan downloads;
        if (!lacking.isEmpty() && refused.isEmpty() && budget.none() && !abort.wasAborted() && !m_quitting) { // a run that waits on its budget plans nothing
            SourceLookup lookup = m_setup.sourceLookup ? m_setup.sourceLookup(&m_compileRegistry, request.document.recordedModels())
                                                       : defaultSourceLookup(&m_compileRegistry, request.document.recordedModels(), &m_process->hashes);
            lookup.readers = modelReaders(graph, m_compileRegistry, check.pins, check.states); // a file replaces another only where every reader of it runs
            if (lookup.localHash) {
                FileHashes *hashes = &m_process->hashes;
                lookup.localHash = [this, &abort, hashes](const QString &path) {
                    QElapsedTimer sinceEvents;
                    sinceEvents.start();
                    return hashes->hash(path, [&](qint64, qint64) {
                        if (sinceEvents.elapsed() >= 50) { // the Cancel or the quit that is waiting is delivered, and ends it
                            sinceEvents.restart();
                            QCoreApplication::processEvents();
                        }
                        return !abort.wasAborted() && !m_quitting;
                    });
                };
            }
            downloads = planHostDownloads(lacking, lookup);
            trustHostFiles(downloads, instances); // the host files the person said to always use are not asked about again (#997)
            m_process->hashes.save(); // what the plan hashed is kept even if this run is never started or is refused
        }
        const bool abortedMeanwhile = abort.wasAborted(); // a Cancel or another Run ended the check, or the wait for a host's list
        m_checkingRun.clear();
        m_checkAbort = nullptr;
        m_checking = false;
        const bool cancelledMeanwhile = m_cancelledInCheck.remove(id);
        if (m_quitting || cancelledMeanwhile) {
            // The window closed, or the person cancelled this very run, while its check was under way: it ends as cancelled (no folder
            // was made for it), which is what shutdown() says for the runs that waited.
            emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
            if (!m_quitting)
                QTimer::singleShot(0, this, [this] { settleAfterCheck(); });
            return Consent::Asked;
        }
        // What arrived during the check starts after this run, one by one from the event loop, never nested in this call.
        QTimer::singleShot(0, this, [this] { settleAfterCheck(); });
        // A host's file read by name and size that the check's lists showed hashed to another file (#814): said on this run's nodes that read it.
        const auto hexOf = [](const QString &hash) { return hash.section(QLatin1Char(':'), -1).toLower(); }; // as byHash compares
        for (const SettledUse &settled : drainSettled())
            for (const HostModelNeed &need : std::as_const(lacking))
                if (!settled.matches && need.host == settled.host
                    && hexOf(need.handle.value(QStringLiteral("hash")).toString()) == hexOf(settled.use.expects)) {
                    Error note = makeError(QStringLiteral("model_hash_differs"), differsNote(settled));
                    note.severity = Error::Severity::Warning;
                    note.node = need.node;
                    m_notes[id] << note;
                }
        if (check.aborted || abortedMeanwhile) {
            m_parked.prepend({id, request});
            return Consent::Again;
        }
        if (!refused.isEmpty()) {
            emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)}, {"errors", toJson(refused)}});
            return Consent::Refused;
        }
        if (!budget.refused.isEmpty()) { // the ledger that keeps the month cannot be used: no paid job is started on a guess
            emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)}, {"errors", toJson(budget.refused)}});
            return Consent::Refused;
        }
        if (!budget.asks.isEmpty())
            return askBudget(id, request, budget.asks);
        QSet<QString> runs;
        for (auto it = check.states.cbegin(); it != check.states.cend(); ++it)
            if (it.value() == NodeState::Stale)
                runs.insert(it.key());
        const QList<RemoteUse> uses = notAllowed(remoteUses(check.routes, runs, instances), consent.allowedNames(instances));
        if (uses.isEmpty()) {
            if (downloads.isEmpty())
                return Consent::Go;
            if (!downloads.needsDownload()) { // the hosts have the workflow's own files already: the run only reads them there
                start(id, rewritten(id, request, downloads), true);
                return Consent::Asked;
            }
            askDownloads({{id, request}}, downloads, instances);
            return Consent::Asked;
        }
        QStringList names;
        QJsonObject fingerprints;
        QJsonArray services;
        for (const RemoteUse &use : uses) {
            names << use.instance;
            fingerprints.insert(use.instance, use.fingerprint);
            services.append(QJsonObject{{"instance", use.instance}, {"host", use.host}, {"sends", QJsonArray::fromStringList(use.sends)},
                                        {"text", sendsText(use.sends)}});
        }
        for (Asking &asking : m_askings) {
            if (asking.fingerprints == fingerprints) { // the same question is up: this run is covered by its answer
                asking.runs.append({id, request});
                for (const HostDownload &item : downloads.items) { // what this run needs on a host joins the list its yes leads to
                    const QString mine = item.key();
                    if (std::none_of(asking.downloads.items.cbegin(), asking.downloads.items.cend(),
                                     [&](const HostDownload &have) { return have.key() == mine; }))
                        asking.downloads.items.append(item);
                }
                if (unionOfSends(asking.services, services)) { // it may send kinds of data the first run's words do not list
                    asking.revision++; // an answer to the question as it was shown is no answer to this one
                    emit remoteConsentNeeded(asking.runs.first().id, asking.services, asking.revision); // the open question says them now
                }
                return Consent::Asked;
            }
        }
        m_askings.append(Asking{{{id, request}}, fingerprints, services, 1, downloads, instances});
        emit remoteConsentNeeded(id, services, m_askings.last().revision);
        return Consent::Asked;
    }

    SpendLedger spendLedger() const { return m_setup.spendPath.isEmpty() ? SpendLedger() : SpendLedger(m_setup.spendPath); }

    // What the monthly budget needs of the person for a run (#403 part 4, engine/budget_check.h), from its estimate and the ledger: `asks` are the
    // figures of the services the run would take past their budget, or send a node nobody can price to, that the request does not already cover
    // (`asks_over`, `asks_unpriced` say which); `refused` is the ledger that does not read, which no yes covers here (`--over-budget` does at the
    // command line). The runs of a batch are alike, so its figure is the batch's: the estimate as many times as it has runs (the ledger holds
    // nothing for them yet, so each would otherwise be looked at alone).
    struct BudgetNeed {
        QList<BudgetFigure> asks;
        Errors refused;
        bool none() const { return asks.isEmpty() && refused.isEmpty(); }
    };
    BudgetNeed budgetNeed(const CompiledGraph &graph, const GraphCheck &check, const RunRequest &request, const QList<ProviderInstance> &instances) {
        BudgetNeed need;
        const CostEstimate estimate = estimateCost(graph, check, m_compileRegistry, check.described);
        const SpendLedger ledger = spendLedger();
        const QList<BudgetFigure> figures = budgetFigures(estimate, instances, ledger, std::max(1, request.batchRuns));
        const BudgetLeave leave{QSet<QString>(request.overBudget.cbegin(), request.overBudget.cend()),
                                QSet<QString>(request.unpricedBudget.cbegin(), request.unpricedBudget.cend())};
        if (const QString problem = figures.isEmpty() ? QString() : ledger.problem(); !problem.isEmpty()) {
            need.refused = budgetRefusals(figures, leave, estimate, BudgetWay::Settings, problem); // no month is kept: nothing to ask about
            return need;
        }
        for (BudgetFigure figure : figures)
            if ((figure.over() && !leave.over.contains(figure.instance)) || (figure.unpriced && !leave.unpriced.contains(figure.instance))) {
                figure.asksOver = figure.over() && !leave.over.contains(figure.instance);
                figure.asksUnpriced = figure.unpriced && !leave.unpriced.contains(figure.instance);
                need.asks.append(figure);
            }
        return need;
    }

    // What was decided of the month's budget for the runs of one click of Run (a batch id), for the runs of it that are checked later: the first run
    // looked at the batch's figure (the estimate times its runs), so a later one that looked again would count the jobs the click's own earlier runs
    // already hold and ask a question the click does not need, and a no would be asked again. `cancelled`: the person said no; else the instances
    // the person said yes for (a click that fits has none). The node's hold, at its turn, stays the real limit.
    struct BatchBudget {
        bool cancelled = false;
        QStringList over;
        QStringList unpriced;
    };
    QHash<QString, BatchBudget> m_batchBudgets;
    void rememberBatch(const QString &batch, const BatchBudget &answer) {
        if (batch.isEmpty())
            return;
        if (m_batchBudgets.size() >= 32 && !m_batchBudgets.contains(batch))
            m_batchBudgets.clear(); // the runs of a click are checked within moments of each other: an old click's answer is never read again
        m_batchBudgets.insert(batch, answer);
    }

    // Asks the person, or joins the question of the run's batch: the runs of one Run click are alike, so the one yes covers them all. A run
    // that is not of a batch (nothing in `request.batch`) is a question of its own. A run that joins and needs more than the question shows (the
    // month moved meanwhile) widens it, and the question is a new revision: a yes to the old one starts nothing and asks again.
    Consent askBudget(const QString &id, const RunRequest &request, const QList<BudgetFigure> &asks) {
        if (!request.batch.isEmpty()) {
            for (BudgetAsking &asking : m_budgetAskings) {
                if (asking.batch != request.batch)
                    continue;
                asking.runs.append({id, request});
                if (widen(asking.figures, asks)) {
                    asking.revision = ++m_budgetRevision;
                    emit budgetQuestionNeeded(asking.runs.first().id, budgetServices(asking.figures), asking.revision);
                }
                return Consent::Asked;
            }
        }
        m_budgetAskings.append(BudgetAsking{request.batch, {{id, request}}, asks, ++m_budgetRevision});
        emit budgetQuestionNeeded(id, budgetServices(asks), m_budgetAskings.last().revision);
        return Consent::Asked;
    }

    static QJsonArray budgetServices(const QList<BudgetFigure> &figures) {
        QJsonArray services;
        for (const BudgetFigure &figure : figures)
            services.append(figure.toJson());
        return services;
    }

    // Takes into `have` what `more` asks that it does not: a service not in it, a bigger estimate or month taken, a kind asked. True when it changed.
    static bool widen(QList<BudgetFigure> &have, const QList<BudgetFigure> &more) {
        bool changed = false;
        for (const BudgetFigure &added : more) {
            const auto found = std::find_if(have.begin(), have.end(), [&](const BudgetFigure &each) { return each.instance == added.instance; });
            if (found == have.end()) {
                have.append(added);
                changed = true;
                continue;
            }
            BudgetFigure wider = *found; // each field keeps the larger of the two: the question never says less than a run needs
            wider.estimate = std::max(wider.estimate, added.estimate);
            if (added.spend.taken() > wider.spend.taken())
                wider.spend = added.spend;
            wider.atLeast = wider.atLeast || added.atLeast;
            wider.approximate = wider.approximate || added.approximate;
            wider.nodes = std::max(wider.nodes, added.nodes);
            wider.runs = std::max(wider.runs, added.runs);
            wider.unpriced = wider.unpriced || added.unpriced;
            wider.asksOver = wider.asksOver || added.asksOver;
            wider.asksUnpriced = wider.asksUnpriced || added.asksUnpriced;
            if (wider.estimate != found->estimate || wider.spend.taken() != found->spend.taken() || wider.asksOver != found->asksOver ||
                wider.asksUnpriced != found->asksUnpriced) {
                *found = wider;
                changed = true;
            }
        }
        return changed;
    }

    // The person's answer: yes lets every run of the question go past what it asked, for that run alone, in the order they were started; no ends
    // them as cancelled. `revision` is the question's as the person saw it: a yes to an older one (a run joined and widened it after it was shown)
    // starts nothing and asks again as it is now. A no is always honoured.
    void answerBudget(const QString &id, bool allow, int revision) {
        for (int i = 0; i < m_budgetAskings.size(); ++i) {
            const bool mine = std::any_of(m_budgetAskings.at(i).runs.cbegin(), m_budgetAskings.at(i).runs.cend(), [&](const Parked &run) { return run.id == id; });
            if (!mine)
                continue;
            if (allow && m_budgetAskings.at(i).revision != revision) {
                const BudgetAsking &now = m_budgetAskings.at(i);
                emit budgetQuestionNeeded(now.runs.first().id, budgetServices(now.figures), now.revision);
                return;
            }
            const BudgetAsking asking = m_budgetAskings.takeAt(i);
            BatchBudget answer; // the runs of its click that are checked after this are decided the same way
            answer.cancelled = !allow;
            for (const BudgetFigure &figure : asking.figures) {
                if (allow && figure.asksOver)
                    answer.over << figure.instance;
                if (allow && figure.asksUnpriced)
                    answer.unpriced << figure.instance;
            }
            rememberBatch(asking.batch, answer);
            QList<Parked> runs = asking.runs;
            std::stable_sort(runs.begin(), runs.end(), [](const Parked &a, const Parked &b) { return a.id < b.id; });
            for (Parked &run : runs) {
                if (!allow) {
                    emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                    continue;
                }
                for (const BudgetFigure &figure : asking.figures) { // only the kinds that were asked
                    if (figure.asksOver && !run.request.overBudget.contains(figure.instance))
                        run.request.overBudget << figure.instance;
                    if (figure.asksUnpriced && !run.request.unpricedBudget.contains(figure.instance))
                        run.request.unpricedBudget << figure.instance;
                }
                start(run.id, run.request);
            }
            return;
        }
    }

    // Adds to `have` the kinds of data `more` sends to each service (same instances), in the order first met, and says its text again.
    // True when anything was added.
    static bool unionOfSends(QJsonArray &have, const QJsonArray &more) {
        bool changed = false;
        for (const QJsonValue &added : more) {
            const QString instance = added.toObject().value("instance").toString();
            for (int i = 0; i < have.size(); ++i) {
                QJsonObject service = have.at(i).toObject();
                if (service.value("instance").toString() != instance)
                    continue;
                QStringList sends;
                for (const QJsonValue &kind : service.value("sends").toArray())
                    sends << kind.toString();
                const qsizetype before = sends.size();
                for (const QJsonValue &kind : added.toObject().value("sends").toArray())
                    if (!sends.contains(kind.toString()))
                        sends << kind.toString();
                if (sends.size() == before)
                    break;
                static const QStringList kinds{"pictures", "masks", "audio", "video", "prompts"}; // the order sendsOf lists them in
                std::stable_sort(sends.begin(), sends.end(), [](const QString &x, const QString &y) { return kinds.indexOf(x) < kinds.indexOf(y); });
                service.insert("sends", QJsonArray::fromStringList(sends));
                service.insert("text", sendsText(sends));
                have.replace(i, service);
                changed = true;
                break;
            }
        }
        return changed;
    }

    QString consentPath() const { return m_setup.consentPath.isEmpty() ? RemoteConsent::defaultPath() : m_setup.consentPath; }

    int deferredRuns() const { return int(m_deferred.size()); }

    // How many runs wait on an off-machine question or a monthly budget's now (tests: every run has joined before the answer).
    int askedRuns() const {
        int count = 0;
        for (const Asking &asking : m_askings)
            count += int(asking.runs.size());
        for (const BudgetAsking &asking : m_budgetAskings)
            count += int(asking.runs.size());
        return count;
    }

    // The person's answer: yes keeps what was shown (the fingerprints kept with the question, not what the registry holds now) and
    // starts every run of the question in order; no ends them as cancelled. A yes that cannot be kept fails the runs and says so.
    // `revision` is the question's as the person saw it: a yes for an older one (a run joined and added data after it was shown) starts
    // nothing, keeps nothing and asks again with the question as it is now. A no is always honoured.
    void answerRemote(const QString &id, bool allow, int revision) {
        int found = -1;
        for (int i = 0; i < m_askings.size() && found < 0; ++i)
            for (const Parked &run : m_askings.at(i).runs)
                if (run.id == id)
                    found = i;
        if (found < 0)
            return;
        if (allow && m_askings.at(found).revision != revision) {
            const Asking &now = m_askings.at(found);
            emit remoteConsentNeeded(now.runs.first().id, now.services, now.revision);
            return;
        }
        const Asking asking = m_askings.takeAt(found);
        if (!allow) {
            for (const Parked &run : asking.runs)
                emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
            return;
        }
        RemoteConsent consent(consentPath());
        Errors failed;
        for (auto it = asking.fingerprints.begin(); it != asking.fingerprints.end(); ++it)
            failed += consent.allow(it.key(), it.value().toString());
        if (hasErrors(failed)) {
            for (const Parked &run : asking.runs)
                emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)}, {"errors", toJson(failed)}});
            return;
        }
        // In the order the runs were clicked (their ids sort that way), not the order they reached the question: a run whose check was
        // cut short joins after the ones that arrived meanwhile.
        QList<Parked> runs = asking.runs;
        std::stable_sort(runs.begin(), runs.end(), [](const Parked &a, const Parked &b) { return a.id < b.id; });
        if (asking.downloads.needsDownload()) { // the hosts lack models too: the second question, then the runs
            askDownloads(runs, asking.downloads, asking.instances);
            return;
        }
        for (const Parked &run : std::as_const(runs))
            start(run.id, rewritten(run.id, run.request, asking.downloads), true);
    }

    // The request as it runs on the hosts: where the person's file stands in for the workflow's own, which a host gets by its hash, the run
    // reads the workflow's own. The workflow on screen and the runs on this machine keep the person's file (spec 8.3).
    // Each file replaced is said once in the run's notices.
    // A host's file of the workflow's file's name stands in for it the same way (#814): the run reads it by name and size, each node that reads
    // it says so, and the host is asked to hash it (verifyOnHosts).
    RunRequest rewritten(const QString &id, RunRequest request, const HostDownloadPlan &plan) {
        verifyOnHosts(id, plan);
        const Uses uses = plan.uses();
        if (uses.isEmpty())
            return request;
        request.document = withUses(request.document, uses);
        for (const HostDownload &item : plan.items) {
            if (item.replaces.isEmpty())
                continue;
            if (item.byName || item.sameName) {
                for (const QString &node : item.nodes.split(QStringLiteral(", "), Qt::SkipEmptyParts)) {
                    Error note = makeError(item.byName ? QStringLiteral("model_unverified_on_host") : QStringLiteral("model_other_size_on_host"), unverifiedNote(item));
                    note.severity = Error::Severity::Warning;
                    note.node = node;
                    m_notes[id] << note;
                }
                continue;
            }
            Error note = makeError(QStringLiteral("model_replaced_on_host"), replacementNote(item));
            note.severity = Error::Severity::Warning;
            m_notes[id] << note;
        }
        return request;
    }

    HostModelCache &hostModels() { return m_setup.hostModels ? *m_setup.hostModels : HostModelCache::shared(); }

    // The files of `plan` the hosts have by name and size and not hashed (#814): each one the run reads in place of the workflow's is kept as
    // waiting for its hash (its results are marked with it), and every host is asked to hash them now and then again every verifyIntervalMs,
    // in the background, until the lists have the hashes. A hash that differs is said on the nodes of the runs that read the file.
    void verifyOnHosts(const QString &id, const HostDownloadPlan &plan) {
        const QList<HostDownload> unverified = plan.unverified();
        if (unverified.isEmpty())
            return;
        const QList<ProviderInstance> instances = cli::registeredInstances(m_compileRegistry);
        QMap<QString, QStringList> names;
        for (const HostDownload &item : unverified) {
            const auto instance = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == item.host; });
            if (instance == instances.cend())
                continue;
            if (!names[item.host].contains(item.hostFile))
                names[item.host] << item.hostFile;
            if (!m_verifyHosts.contains(item.host))
                m_verifyHosts.insert(item.host, VerifyHost{*instance, false});
            if (item.replacement.isEmpty())
                continue; // the run sends the hash: the host checks the file before it loads it, and no result is made with it unverified
            UnverifiedUse use;
            use.name = item.hostFile;
            use.size = item.hostSize;
            use.expects = item.replaces;
            use.model = item.model;
            use.nodes = item.nodes.split(QStringLiteral(", "), Qt::SkipEmptyParts);
            hostModels().addUnverified(*instance, use);
            m_verifyRuns[use.mark(item.host)].append({id, use.nodes});
        }
        for (auto host = names.cbegin(); host != names.cend(); ++host)
            askToHash(host.key(), host.value());
        if (!m_verifyTimer) {
            m_verifyTimer = new QTimer(this);
            connect(m_verifyTimer, &QTimer::timeout, this, [this] { verifyTick(); });
        }
        m_verifySince.start();
        m_verifyTimer->start(std::max(100, m_setup.verifyIntervalMs));
    }

    void askToHash(const QString &host, const QStringList &names) {
        auto found = m_verifyHosts.find(host);
        if (found == m_verifyHosts.end() || found->asking || names.isEmpty())
            return;
        found->asking = true;
        const QPointer<RunThread> self(this);
        const auto done = [self, host](bool) {
            if (!self)
                return;
            if (auto again = self->m_verifyHosts.find(host); again != self->m_verifyHosts.end())
                again->asking = false;
            self->drainSettled();
        };
        if (m_setup.askToHash)
            m_setup.askToHash(found->instance, names, done);
        else
            requestHostHashes(found->instance, names, done, {}, &hostModels());
    }

    // Asks each host again for the files still waiting for its hash; stops when none waits, or after two hours (a host that never hashes
    // them: the next run's check, or `fugue model list --refresh`, settles them).
    void verifyTick() {
        if (m_quitting || m_verifySince.elapsed() > 2 * 3600 * 1000) {
            m_verifyTimer->stop();
            return;
        }
        for (auto host = m_verifyHosts.begin(); host != m_verifyHosts.end();) {
            QStringList names;
            for (const UnverifiedUse &use : hostModels().unverified(host->instance))
                if (!names.contains(use.name))
                    names << use.name;
            const bool waits = std::any_of(m_verifyRuns.keyBegin(), m_verifyRuns.keyEnd(),
                                           [&](const QString &mark) { return mark.startsWith(host.key() + QLatin1Char('\n')); });
            if (names.isEmpty() || !waits) {
                host = m_verifyHosts.erase(host);
                continue;
            }
            const QString name = host.key();
            ++host;
            askToHash(name, names);
        }
        if (m_verifyHosts.isEmpty())
            m_verifyTimer->stop();
    }

    // What the kept lists settled since the last call (HostModelCache::takeSettled): a file whose hash differs is said on the nodes of the runs
    // of this session that read it, as a late warning (`run.warnings`). Returns them for the check of the run under way.
    QList<SettledUse> drainSettled() {
        const QList<SettledUse> settled = hostModels().takeSettled();
        for (const SettledUse &done : settled) {
            const QList<VerifyRun> runs = m_verifyRuns.take(done.use.mark(done.host));
            if (done.matches)
                continue;
            for (const VerifyRun &run : runs) {
                QJsonArray errors;
                for (const QString &node : run.nodes) {
                    Error warning = makeError(QStringLiteral("model_hash_differs"), differsNote(done));
                    warning.severity = Error::Severity::Warning;
                    warning.node = node;
                    errors.append(warning.toJson());
                }
                const QJsonObject late{{"event", "run.warnings"}, {"errors", errors}};
                // Kept with the run (its events), so a window opened later shows it too (replay).
                if (const Result<RunFolder> folder = RunFolder::open(m_context.runsRoot, run.id))
                    folder->appendEvent(late);
                emit event(run.id, late);
            }
        }
        return settled;
    }

    // The question about the models a host lacks (spec 8.3, download on run): the runs of one batch with the same list share it. Nothing is
    // sent to a host before the yes; a plan with a model that has no source is only shown, and its run ends when it is cancelled.
    void askDownloads(const QList<Parked> &runs, const HostDownloadPlan &plan, const QList<ProviderInstance> &instances) {
        for (Downloading &down : m_downloads)
            if (down.plan.key() == plan.key() && !down.stop->load()) {
                down.runs += runs;
                return;
            }
        Downloading down;
        down.serial = ++m_downloadSerial;
        down.runs = runs;
        down.plan = plan;
        down.instances = instances;
        down.stop = std::make_shared<std::atomic<bool>>(false);
        m_downloads.append(down);
        emit hostDownloadsNeeded(runs.first().id, plan.toJson(), down.revision);
    }

    int downloadingRuns() const {
        int count = 0;
        for (const Downloading &down : m_downloads)
            count += int(down.runs.size());
        return count;
    }

    // No ends the runs of the question (and stops the fetches under way, which leaves the hosts' parts removed); yes starts the fetches on
    // a thread of their own, so the run thread stays free for Cancel and for other runs.
    // The person's answer to addonQuestionNeeded: every node of the run that waited on it goes on (yes: the install starts) or fails (no).
    void answerAddon(const QString &id, bool allow) {
        const QList<std::function<void(bool)>> answers = m_addonAnswers.take(id);
        m_addonHosts.remove(id);
        m_addonNeeded.remove(id);
        for (const auto &answer : answers)
            answer(allow);
    }

    // "Always use <host>'s copy of this file" (#997): the host's own files of the workflow's names that the person said yes to for good.
    void trustHostFiles(HostDownloadPlan &plan, const QList<ProviderInstance> &instances) const {
        const RemoteConsent consent(consentPath());
        plan.markTrusted([&](const HostDownload &item) {
            const auto host = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == item.host; });
            return host != instances.cend() && consent.hostFileAllowed(*host, item.trustKey(), item.hostHash);
        });
    }

    // The yes with "Always use" ticked: every host file the question offered is kept for its host, with the remembered consents. A store that
    // cannot be written is said in the run's output (a warning), not only logged: the question will be asked again.
    void rememberHostFiles(const QString &id, const HostDownloadPlan &plan, const QList<ProviderInstance> &instances) {
        RemoteConsent consent(consentPath());
        for (const ProviderInstance &host : instances) {
            QMap<QString, QString> keys;
            for (const HostDownload &item : plan.items)
                if (item.trustable() && !item.present && item.host == host.name)
                    keys.insert(item.trustKey(), item.hostHash);
            if (const Errors failed = consent.allowHostFiles(host, keys); !failed.isEmpty()) {
                Error note = makeError(QStringLiteral("always_use_not_kept"),
                                       QStringLiteral("Could not keep \"Always use %1's copy\": %2 It will be asked again next time.").arg(host.name, failed.first().message));
                note.severity = Error::Severity::Warning;
                m_notes[id] << note;
            }
        }
    }

    void answerHostDownloads(const QString &id, bool allow, int revision, bool remember = false) {
        int found = -1;
        for (int i = 0; i < m_downloads.size() && found < 0; ++i)
            for (const Parked &run : m_downloads.at(i).runs)
                if (run.id == id)
                    found = i;
        if (found < 0)
            return;
        Downloading &down = m_downloads[found];
        if (!allow) {
            for (const Parked &run : std::as_const(down.runs))
                emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
            down.runs.clear();
            down.stop->store(true);
            if (!down.worker) // nothing started: nothing to wait for
                m_downloads.removeAt(found);
            return;
        }
        // A yes is for the question as it was shown, and only the lead run's: a list that changed since (a version chosen) asks again.
        if (down.started || !down.plan.allDownloadable() || down.runs.first().id != id)
            return;
        if (down.revision != revision) {
            emit hostDownloadsNeeded(id, down.plan.toJson(), down.revision);
            return;
        }
        if (remember)
            rememberHostFiles(id, down.plan, down.instances);
        if (down.plan.toFetch().isEmpty() && down.plan.toUpload().isEmpty()) { // only host files of the workflow's names to use (#814): nothing to fetch, the runs start
            const Downloading answered = m_downloads.takeAt(found);
            QList<Parked> runs = answered.runs;
            std::stable_sort(runs.begin(), runs.end(), [](const Parked &a, const Parked &b) { return a.id < b.id; });
            for (const Parked &run : std::as_const(runs))
                start(run.id, rewritten(run.id, run.request, answered.plan), true);
            return;
        }
        down.started = true;
        const int serial = down.serial;
        const HostDownloadPlan plan = down.plan;
        const QList<ProviderInstance> instances = down.instances;
        const std::shared_ptr<std::atomic<bool>> stop = down.stop;
        QList<QString> runIds;
        for (const Parked &run : std::as_const(down.runs))
            runIds << run.id;
        const HostDownload first = plan.toFetch().isEmpty() ? plan.toUpload().first() : plan.toFetch().first();
        emit event(down.runs.first().id, {{"event", "run.downloading"}, {"index", 0}, {"count", int(plan.toFetch().size() + plan.toUpload().size())},
                                          {"stage", plan.toFetch().isEmpty() ? "uploading" : "fetching"},
                                          {"model", first.model}, {"host", first.host}, {"received", 0}, {"total", double(first.size)}});
        // The thread owns what it uses: a copy of the plan, the instances, the fetch, its own file-hash store and the gate it posts through,
        // so one that ends after this object is gone (a host that does not answer while the window quits) touches nothing freed.
        const auto gate = m_gate;
        const FetchHostFn fetch = m_setup.fetchOnHost;
        const UploadHostFn upload = m_setup.uploadOnHost;
        const auto hashes = std::make_shared<FileHashes>(m_setup.hashesPath.isEmpty() ? FileHashes::defaultPath() : m_setup.hashesPath);
        const auto post = [gate](const std::function<void(RunThread *)> &call) {
            std::lock_guard<std::mutex> lock(gate->mutex);
            if (RunThread *owner = gate->owner)
                QMetaObject::invokeMethod(owner, [owner, call] { call(owner); }, Qt::QueuedConnection);
        };
        const auto worker = std::make_shared<FetchThread>();
        // A plain thread, detached: it owns (by copy or shared_ptr) all it uses, so one that outlives this object (a host that does not answer
        // while the window quits) touches nothing freed, and there is no QThread object to leak or to destroy while it runs.
        std::thread([worker, post, serial, plan, instances, stop, fetch, upload, hashes] {
            QElapsedTimer sinceTold;
            QString lastStage;
            int lastIndex = -1;
            const auto progress = [&](const DownloadProgress &p) {
                // Every step of the list is told; the bytes of a file at most ten times a second.
                if (p.index == lastIndex && p.stage == lastStage && sinceTold.isValid() && sinceTold.elapsed() < 100)
                    return;
                lastIndex = p.index;
                lastStage = p.stage;
                sinceTold.start();
                post([serial, p](RunThread *self) { self->onDownloadProgress(serial, p); });
            };
            const Errors errors = runHostDownloads(plan, instances, *hashes, progress, [stop] { return stop->load(); }, fetch, upload);
            post([serial, errors](RunThread *self) { self->downloadsDone(serial, errors); });
            worker->finish();
        }).detach();
        down.worker = worker;
    }

    void chooseHostDownloadVariant(const QString &id, int item, int variant) {
        for (Downloading &down : m_downloads)
            for (const Parked &run : down.runs)
                if (run.id == id) {
                    if (down.started || !down.plan.choose(item, variant))
                        return;
                    ++down.revision;
                    emit hostDownloadsNeeded(down.runs.first().id, down.plan.toJson(), down.revision);
                    return;
                }
    }

    void onDownloadProgress(int serial, const DownloadProgress &p) {
        for (const Downloading &down : std::as_const(m_downloads))
            if (down.serial == serial)
                for (const Parked &run : down.runs)
                    emit event(run.id, {{"event", "run.downloading"}, {"index", p.index}, {"count", p.count}, {"stage", p.stage}, {"model", p.model},
                                        {"host", p.host}, {"received", double(p.received)}, {"total", double(p.total)}});
    }

    // The fetches ended: every file is on its host (the runs start, in the order they were clicked), or one failed or was stopped.
    void downloadsDone(int serial, const Errors &errors) {
        for (int i = 0; i < m_downloads.size(); ++i) {
            if (m_downloads.at(i).serial != serial)
                continue;
            const Downloading down = m_downloads.takeAt(i);
            if (m_quitting)
                return;
            const bool stopped = down.stop->load();
            if (down.runs.isEmpty() || stopped) { // cancelled: the runs have ended already
                for (const Parked &run : down.runs)
                    emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                return;
            }
            if (hasErrors(errors)) {
                for (const Parked &run : down.runs)
                    emit event(run.id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Failed)}, {"errors", toJson(errors)}});
                return;
            }
            QList<Parked> runs = down.runs;
            std::stable_sort(runs.begin(), runs.end(), [](const Parked &a, const Parked &b) { return a.id < b.id; });
            for (const Parked &run : std::as_const(runs))
                start(run.id, rewritten(run.id, run.request, down.plan), true);
            return;
        }
    }

    void cancel(const QString &id) {
        if (m_checking && m_checkingRun == id) { // its own check is under way: it ends the run when it returns
            m_cancelledInCheck.insert(id);
            if (m_checkAbort)
                m_checkAbort->abort();
            return;
        }
        for (int i = 0; i < m_downloads.size(); ++i) {
            Downloading &down = m_downloads[i];
            for (int j = 0; j < down.runs.size(); ++j) {
                if (down.runs.at(j).id != id)
                    continue;
                const bool lead = j == 0;
                down.runs.removeAt(j);
                emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                if (down.runs.isEmpty()) { // the last one out stops the fetches
                    down.stop->store(true);
                    if (!down.worker)
                        m_downloads.removeAt(i);
                } else if (lead && !down.started) { // the question is the next run's now
                    emit hostDownloadsNeeded(down.runs.first().id, down.plan.toJson(), down.revision);
                }
                return;
            }
        }
        for (int i = 0; i < m_askings.size(); ++i) {
            Asking &asking = m_askings[i];
            for (int j = 0; j < asking.runs.size(); ++j) {
                if (asking.runs.at(j).id != id)
                    continue;
                const bool lead = j == 0;
                asking.runs.removeAt(j);
                const Asking left = asking;
                if (left.runs.isEmpty())
                    m_askings.removeAt(i);
                emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                if (lead && !left.runs.isEmpty()) // the question is the next run's now
                    emit remoteConsentNeeded(left.runs.first().id, left.services, left.revision);
                return;
            }
        }
        for (int i = 0; i < m_budgetAskings.size(); ++i) {
            BudgetAsking &asking = m_budgetAskings[i];
            for (int j = 0; j < asking.runs.size(); ++j) {
                if (asking.runs.at(j).id != id)
                    continue;
                asking.runs.removeAt(j);
                const BudgetAsking left = asking;
                if (left.runs.isEmpty())
                    m_budgetAskings.removeAt(i);
                emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                if (j == 0 && !left.runs.isEmpty()) // the question is the next run's now
                    emit budgetQuestionNeeded(left.runs.first().id, budgetServices(left.figures), left.revision);
                return;
            }
        }
        for (int i = 0; i < m_parked.size(); ++i) {
            if (m_parked.at(i).id == id) {
                m_parked.removeAt(i);
                emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                return;
            }
        }
        for (int i = 0; i < m_deferred.size(); ++i) { // held back for an earlier run of its tab: it was never queued
            if (m_deferred.at(i).id == id) {
                m_deferred.removeAt(i);
                emit event(id, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
                return;
            }
        }
        if (m_active && m_activeId == id) {
            m_active->cancel();
            return;
        }
        for (int i = 0; i < m_waiting.size(); ++i) {
            if (m_waiting.at(i).folder.id() != id)
                continue;
            const RunFolder folder = m_waiting.takeAt(i).folder;
            QueueEntry entry;
            // Whoever takes the entry out ends the run; when someone else did, they did.
            if (queue().find(id, &entry) && queue().remove(entry))
                emit event(id, folder.finish(RunStatus::Cancelled, {}, now()));
            else
                emit event(id, ended(folder));
            return;
        }
    }

    // A thumbnail of an input file (Load Image before it runs): what the run could read only. A video (Load Video's) is probed
    // as the node's run probes it, without hashing the whole file (the label has no hash), and answered as a video result's label is (mediaLabel).
    void previewFile(const QString &token, const QString &path, bool video) {
        if (m_quitting)
            return;
        // CanvasRuns has taken a relative path from the workflow's folder; one still relative
        // (an unsaved workflow's) names nothing yet.
        QString file = expandHome(path);
        if (!QDir::isAbsolutePath(file)) {
            emit filePreviewed(token, path, {{"missing", true}});
            return;
        }
        if (m_setup.roots) {
            const Result<QString> allowed = m_setup.roots->checkRead(file, QStringLiteral("file"));
            if (!allowed) {
                emit filePreviewed(token, path, {{"missing", true}});
                return;
            }
            file = allowed.value();
        }
        const QFileInfo info(file);
        QJsonObject t;
        if (info.isFile() && info.isReadable() && !video)
            t = thumbnailOf(QJsonObject{{"path", info.absoluteFilePath()}}, m_thumbnails);
        else if (info.isFile() && info.isReadable())
            if (const Result<MediaHandle> probed = MediaHandle::describe(MediaType::Video, info.absoluteFilePath()))
                t = mediaLabel(probed->toJson());
        emit filePreviewed(token, path, t.isEmpty() ? QJsonObject{{"missing", true}} : t);
    }

    // A finished run's results again, from its run folder: its node.done, node.cached, node.skipped and
    // node.error events and its run.done, with the thumbnails made as a live run's are (the queue
    // panel's history, "show its results"). No node.running or node.progress: nothing is going.
    void replay(const QString &id) {
        if (m_quitting)
            return;
        const Result<RunFolder> folder = RunFolder::open(m_context.runsRoot, id);
        if (!folder)
            return;
        static const QStringList kinds{"node.done", "node.cached", "node.waiting", "node.skipped", "node.error", "run.done", "run.warnings"};
        const QJsonObject nodes = folder->state().value("nodes").toObject();
        for (QJsonObject e : folder->events()) {
            const QString kind = e.value("event").toString();
            if (!kinds.contains(kind))
                continue;
            // A run of an older Fugue names the keys in run.json only.
            if ((kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) && !e.contains("key"))
                if (const QJsonValue key = nodes.value(e.value("node").toString()).toObject().value("key"); key.isString())
                    e.insert("key", key);
            emit event(id, withThumbnails(e));
        }
    }

    // Called from the window's thread, not queued: the count must be up when this returns, so a run
    // whose start is already under way on this thread (compiled, not yet begun) sees the reload at
    // its turn and fails as changed, instead of the reload waiting in the queue behind it (#223).
    void reloadNodeTypes() { m_typesWanted.fetch_add(1); }

    void check(const RunRequest &request, int ticket) {
        Q_ASSERT(m_lane.isLocal()); // a lane thread never checks
        if (!m_lane.isLocal())
            return;
        m_check = request;
        m_checkTicket = ticket;
        if (!m_active && !m_checking)
            QTimer::singleShot(0, this, &RunThread::checkNow);
    }

signals:
    void event(const QString &run, const QJsonObject &event);
    void checked(int ticket, const QJsonObject &nodes, const QJsonArray &problems, const QJsonArray &checkErrors, const QJsonObject &gpu, const QJsonObject &runTime,
                 const QJsonObject &cost);
    void filePreviewed(const QString &token, const QString &path, const QJsonObject &thumbnail);
    // A run would send data to off-machine services the person has not allowed (8.2, #404): `services` is
    // [{"instance", "host", "sends": [..], "text"}]. The run waits for answerRemote.
    void remoteConsentNeeded(const QString &run, const QJsonArray &services, int revision);
    void budgetQuestionNeeded(const QString &run, const QJsonArray &services, int revision);
    void hostDownloadsNeeded(const QString &run, const QJsonObject &plan, int revision);
    void addonQuestionNeeded(const QString &run, const QString &text, int revision);

private:
    struct Waiting {
        RunFolder folder;
        CompiledGraph graph;
        RunOptions options;
        QSet<QString> noPictures; // path ids whose thumbnails are not made (RunRequest::noPictures)
    };

    Queue queue() const { return m_lane.queue(); }

    // The nodes of a waiting run whose type is gone, is at another version than it was compiled
    // to, or comes from a pack that is not trusted at the version installed now (6.7): a pack
    // updated, removed or replaced while the run waited (#70).
    Errors changedSinceCompiled(const CompiledGraph &graph) const {
        Errors errors;
        for (auto it = graph.nodes.cbegin(); it != graph.nodes.cend(); ++it) {
            const NodeType *type = m_context.registry.nodeTypeAt(it->type, it->version.major);
            const QString pack = TrustStore::packOf(it->type);
            const QString version = type && !type->packVersion.isEmpty() ? type->packVersion : m_context.registry.packVersion(pack);
            Error error;
            if (!type || type->version != it->version)
                error = makeError(QStringLiteral("node_version_mismatch"),
                                  QStringLiteral("%1 (%2) changed while the run waited: its pack was updated or removed.")
                                      .arg(it.key(), it->type),
                                  QStringLiteral("Run again to use what is installed now."));
            else if (!TrustStore::isBuiltIn(pack) && !m_trust.isTrusted(pack, version))
                error = makeError(QStringLiteral("pack_untrusted"),
                                  QStringLiteral("Node %1 is from the pack %2 %3, which you have not allowed to run.")
                                      .arg(it.key(), pack, version),
                                  QStringLiteral("Trust %1 on the Packs page, or run `fugue pack trust %1`.").arg(pack));
            else
                continue;
            error.node = it.key();
            errors << error;
        }
        return errors;
    }

    // Fills `registry` again when a reload was asked for since `filled`; called only where nothing
    // uses it (compileRequest: no check under way; begin: no run active).
    void refill(Registry &registry, int &filled) {
        const int wanted = m_typesWanted.load();
        if (filled == wanted || !m_setup.addNodeTypes)
            return;
        Registry fresh;
        m_setup.addNodeTypes(fresh);
        registry.replaceTypes(std::move(fresh));
        filled = wanted;
    }

    // Compiles as `fugue run` does (cli::compileDocument), with the providers from the setup,
    // into the registry runs do not use, so a run under way keeps its providers.
    Compilation compileRequest(const RunRequest &request) {
        refill(m_compileRegistry, m_compileTypes);
        return compileForRun(request.document, m_compileRegistry, {request.target, {}, request.entered, request.from, request.overrides, {}, request.pauses, request.computer},
                             runCompileSetup(m_setup.registerProviders, m_trust, m_setup.activeCanvas));
    }

    // The run.done of a waiting run whose entry someone else took: only a cancel does that
    // (`fugue runs cancel`), which takes the entry and then ends the folder. One not ended yet
    // (or whose canceller died in between) is ended here as cancelled; RunFolder::finish
    // writes one run.done whoever comes first.
    static QJsonObject ended(const RunFolder &folder) {
        return folder.finish(RunStatus::Cancelled, {}, now());
    }

    void poll() {
        if (m_checking) {
            // A check under way gives way to a run whose turn has come, which would otherwise
            // hold up every run queued behind it too; the run starts once the check is over.
            const QList<QueueEntry> entries = queue().entries();
            if (m_checkAbort && !entries.isEmpty()
                && std::any_of(m_waiting.cbegin(), m_waiting.cend(),
                               [&](const Waiting &w) { return w.folder.id() == entries.first().run; }))
                m_checkAbort->abort();
            return;
        }
        if (m_active) {
            if (!m_cancelAsked && m_activeFolder && m_activeFolder->cancelRequested()) {
                m_cancelAsked = true;
                m_active->cancel();
            }
            return;
        }
        if (m_waiting.isEmpty()) {
            m_poll->stop();
            return;
        }
        cli::endDeadRuns(m_context, m_lane, *m_lock); // this thread's lane; RunQueue looks at the others
        const QList<QueueEntry> entries = queue().entries();
        // A waiting run whose entry is gone was cancelled from outside, which ended it.
        for (int i = m_waiting.size() - 1; i >= 0; --i) {
            const QString id = m_waiting.at(i).folder.id();
            if (std::none_of(entries.begin(), entries.end(), [&](const QueueEntry &e) { return e.run == id; }))
                emit event(id, ended(m_waiting.takeAt(i).folder));
        }
        if (m_waiting.isEmpty() || entries.isEmpty())
            return;
        const QString first = entries.first().run;
        const auto mine = std::find_if(m_waiting.begin(), m_waiting.end(),
                                       [&](const Waiting &w) { return w.folder.id() == first; });
        if (mine == m_waiting.end() || !m_lock->tryAcquire())
            return;
        // The cleaning that wants the result store alone comes first (each tries once), then the run's shared hold of
        // it (rw_lock.h), once and without waiting. When something holds the store alone the engine lock goes back at
        // once and the next poll tries again, so a long clear never stops this thread, and Cancel still reaches it.
        if (m_setup.collectGarbage) {
            cli::collectGarbageIfDue(m_context, m_process->cache.root());
            pruneThumbnails();
        }
        // A lane's run adds to a store that is waiting for an eviction only when the eviction was done (the CLI worker's rule): a store far
        // over its limit that a refused run left behind is evicted now, once and alone, and only a refusal holds this run back.
        if ((!m_lane.isLocal() && !cli::settleEvictionDue(m_process->cache.root())) || !m_store->tryShared()) {
            m_lock->release();
            return;
        }
        if (!queue().activate(first)) {
            // Its entry went meanwhile (a `fugue runs cancel`): the lock goes back at once, or
            // every worker would wait on a window that runs nothing. The next poll ends the run.
            m_store->release();
            m_lock->release();
            return;
        }
        begin(m_waiting.takeAt(int(mine - m_waiting.begin())));
    }

    void begin(Waiting waiting) {
        // The types too, after a reload: no run is active, so nothing holds them.
        refill(m_context.registry, m_runTypes);
        const QString id = waiting.folder.id();
        // A reload while it waited may have changed what it was compiled to: it never runs
        // what it was not compiled and trusted for.
        if (const Errors changed = changedSinceCompiled(waiting.graph); hasErrors(changed)) {
            queue().remove(id);
            emit event(id, waiting.folder.finish(RunStatus::Failed, changed, now()));
            m_store->release();
            m_lock->release();
            return;
        }
        // providers.json is read now, when the run's turn has come, as the worker does.
        const Errors providerProblems = m_setup.registerProviders(m_context.registry);
        if (hasErrors(providerProblems)) {
            queue().remove(id);
            emit event(id, waiting.folder.finish(RunStatus::Failed, providerProblems, now()));
            m_store->release();
            m_lock->release();
            return;
        }
        // A lane's run was queued for an instance as the providers were then, and they are read again now: a name that has become this
        // computer's, or another kind of instance, ends the run before it can use this GPU, which this lane holds no lock for.
        if (!m_lane.isLocal())
            if (const std::optional<Error> gone = laneInstanceError(m_lane.instance, cli::registeredInstances(m_context.registry))) {
                queue().remove(id);
                emit event(id, waiting.folder.finish(RunStatus::Failed, {*gone}, now()));
                m_store->release();
                m_lock->release();
                return;
            }
        waiting.options.onlyInstance = m_lane.instance; // empty for the local lane
        waiting.options.warnings += providerProblems;
        waiting.options.remoteAllowed = RemoteConsent(consentPath()).allowedNames(cli::registeredInstances(m_context.registry));
        // The limit may have changed in Settings since the last run (10.6).
        m_process->cache.setLimit(CachePolicy::current().resultsBytes);
        m_activeId = id;
        m_activeFolder = waiting.folder;
        m_activeNoPictures = waiting.noPictures;
        m_cancelAsked = false;
        RunEnvironment environment = m_process->environment;
        // A host whose ONNX CUDA add-on did not install (#997): the run's node asks through the window's usual question, and goes on with the answer.
        environment.offerAddon = [this, id](const QString &host, const QString &text, std::function<void(bool)> answer) {
            QMetaObject::invokeMethod(this, [this, id, host, text, answer = std::move(answer)] {
                auto &waiting = m_addonAnswers[id];
                waiting.append(answer);
                // One question per run: the nodes that need the add-on share it, and it names every host that lacks it.
                QStringList &hosts = m_addonHosts[id];
                if (!hosts.contains(host))
                    hosts.append(host);
                // The joined question "needs" the add-on when any node's did (device cuda), else it "runs faster with" it.
                bool &needed = m_addonNeeded[id];
                needed = needed || text.contains(QLatin1String("which this step needs"));
                emit addonQuestionNeeded(id, hosts.size() > 1 ? onnxAddonOfferText(hosts, needed) : text, 1);
            }, Qt::QueuedConnection);
        };
        m_active.reset(new Run(waiting.graph, waiting.folder, environment, waiting.options));
        connect(m_active.get(), &Run::emitted, this, [this, id](const QJsonObject &e) { emit event(id, withThumbnails(e, m_activeNoPictures)); });
        connect(m_active.get(), &Run::finished, this, [this, id] {
            // A run that ends while the window closes (endActiveRun waits for this) is
            // cleared up there.
            if (m_quitting)
                return;
            m_addonAnswers.remove(id);
            m_addonHosts.remove(id);
            m_addonNeeded.remove(id);
            queue().remove(id);
            m_active.release()->deleteLater();
            m_activeId.clear();
            m_process->cache.evictAtRunEnd(*m_store); // lets the shared hold go, then evicts if no other run holds the store
            m_lock->release();
            if (m_checkTicket >= 0)
                QTimer::singleShot(0, this, &RunThread::checkNow);
            poll();
        });
        m_active->start();
    }

    // Thumbnails are copies, made again when a result is shown and its copy is gone, so the
    // ones not shown for 7 days go, and the oldest past the limit (10.6), at most once an hour.
    // The run's turn has come and its engine lock is held, so the cleaning takes none; it takes the result store's
    // lock alone, once (a run on another lane keeps it for the next poll).
    void pruneThumbnails() {
        if (m_pruned.isValid() && m_pruned.elapsed() < 3600 * 1000)
            return;
        RwLock alone(RwLock::storePathFor(m_process->cache.root()));
        if (!alone.tryExclusive())
            return;
        m_pruned.start();
        CacheFolders folders;
        folders.thumbnails = m_thumbnails;
        if (m_setup.thumbnailDir.isEmpty())
            folders.mediaThumbnails = mediaThumbnailsDir(); // one limit for both (the run's turn holds the lock)
        CacheManager(folders).cleanupLocked(CachePolicy::current());
    }

    // `skip`: the nodes whose pictures the canvas does not show, which cost no thumbnail (#263).
    QJsonObject withThumbnails(QJsonObject e, const QSet<QString> &skip = {}) {
        const QString kind = e.value("event").toString();
        if (kind == QLatin1String("run.started") || kind == QLatin1String("run.done"))
            m_itemThumbs.clear();
        QJsonObject thumbnails;
        // A live frame is made for a hidden picture too: the card shows it while the node runs.
        // A node waiting for you shows its pictures whatever the picture mode says: they are what is picked from (#784).
        if (kind != QLatin1String("node.preview") && kind != QLatin1String("node.waiting") && skip.contains(e.value("node").toString()))
            return e;
        if (kind == QLatin1String("node.preview")) {
            QJsonObject image = e.value("image").toObject();
            image.insert("type", "image");
            // A preview frame has no content hash and comes many times a run: its copies go in
            // the run folder, which is collected with the run (10.5).
            const QString dir = m_activeFolder ? m_activeFolder->path() + QStringLiteral("/previews") : m_thumbnails;
            if (const QJsonObject t = thumbnailOf(image, dir); !t.isEmpty())
                thumbnails.insert("preview", t);
        } else if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached") || kind == QLatin1String("node.item") ||
                   kind == QLatin1String("node.waiting")) { // a waiting node shows what it holds (9.10)
            // A sink with outputs (Compare Images) shows its inputs beside them: those thumbnails
            // come as `inputThumbnails`, so they never stand in for an output's.
            QJsonObject inputThumbnails;
            // A list result (2.7): one thumbnail per item, in item order, as `itemThumbnails.<output>`; an item that has none
            // (a text, a number) is an empty object, so the positions stay.
            QJsonObject itemThumbnails;
            const bool hasOutputs = !e.value("outputs").toObject().isEmpty();
            for (const char *part : {"outputs", "shown"}) {
                const QJsonObject values = e.value(QLatin1String(part)).toObject();
                const bool inputs = hasOutputs && QLatin1String(part) == QLatin1String("shown");
                QJsonObject &into = inputs ? inputThumbnails : thumbnails;
                for (auto it = values.begin(); it != values.end(); ++it) {
                    if (it.value().isArray()) {
                        if (inputs)
                            continue; // a sink's shown list beside its outputs is not drawn: no thumbnails for it
                        const QJsonArray list = it.value().toArray();
                        QJsonArray each;
                        bool any = false;
                        for (const QJsonValue &item : list) {
                            const QJsonObject t = itemThumbnail(item);
                            any = any || !t.isEmpty();
                            each.append(t);
                        }
                        if (any && !inputs)
                            itemThumbnails.insert(it.key(), each);
                        continue;
                    }
                    QJsonObject t = itemThumbnail(it.value());
                    if (t.isEmpty())
                        continue;
                    into.insert(it.key(), t);
                }
            }
            if (!inputThumbnails.isEmpty())
                e.insert("inputThumbnails", inputThumbnails);
            if (!itemThumbnails.isEmpty())
                e.insert("itemThumbnails", itemThumbnails);
        }
        if (!thumbnails.isEmpty())
            e.insert("thumbnails", thumbnails);
        return e;
    }

    // The thumbnail of one value that is a picture, a video or a sound; empty for any other.
    // Made once for a file in a run: node.item makes it and node.done reuses it (a hit is no second read of the file or touch of its time).
    QJsonObject itemThumbnail(const QJsonValue &value) {
        const QJsonObject handle = value.toObject();
        const QString memo = handle.value("path").toString() + QLatin1Char('|') + handle.value("hash").toString();
        const bool memoable = isImage(value) && !handle.value("hash").toString().isEmpty();
        if (memoable)
            if (const auto hit = m_itemThumbs.constFind(memo); hit != m_itemThumbs.cend() && QFileInfo::exists(QUrl(hit->value("url").toString()).toLocalFile()))
                return *hit;
        const QJsonObject made = madeItemThumbnail(value);
        if (memoable && !made.isEmpty())
            m_itemThumbs.insert(memo, made);
        return made;
    }
    QJsonObject madeItemThumbnail(const QJsonValue &value) {
        QJsonObject t = isImage(value) ? thumbnailOf(value.toObject(), m_thumbnails) : mediaLabel(value.toObject());
        // The file a sink wrote (Save Image): its name goes under the picture.
        if (!t.isEmpty() && value.toObject().contains("path"))
            t.insert("file", QFileInfo(value.toObject().value("path").toString()).fileName());
        return t;
    }

    void checkNow() {
        Q_ASSERT(m_lane.isLocal());
        if (!m_lane.isLocal() || m_active || m_checking || m_quitting || m_checkTicket < 0)
            return;
        m_checking = true;
        const int ticket = m_checkTicket;
        m_checkTicket = -1;
        const Compilation compilation = compileRequest(m_check);
        QJsonObject nodes;
        Errors problems = compilation.problems();
        Errors kernelErrors;
        QJsonObject gpu; // what the run would hold on each GPU (#602)
        QJsonObject runTime; // how long the run would take, from the runs before it (#603); empty when no node that would run has a history
        QJsonObject cost;    // what it would cost on its paid services (#403); empty when none would run or is cached
        bool aborted = false;
        if (compilation.ok()) {
            RunEnvironment environment = m_process->environment;
            environment.registry = &m_compileRegistry;
            RunOptions options;
            options.workflow = m_check.workflow; // a relative file is its folder's (Appendix A)
            options.document = m_check.document.toJson(); // an unsaved one names its skills' store
            options.roots = m_setup.roots;
            CheckAbort abort;
            m_checkAbort = &abort;
            const GraphCheck graphCheck = checkGraph(*compilation, environment, options, &abort);
            m_checkAbort = nullptr;
            aborted = graphCheck.aborted;
            kernelErrors = graphCheck.checkErrors; // a kernel's own check() errors (#600): the canvas shows them as the node's
            const QList<ProviderInstance> instances = cli::registeredInstances(m_compileRegistry);
            // A model a host has is not missing for the nodes that read it there (#848).
            problems += withoutModelsOnRunTargets(graphCheck.warnings, *compilation, m_compileRegistry, graphCheck, instances,
                                                  m_setup.hostHas ? m_setup.hostHas : HostModelCache::shared().hasFunction(instances));
            for (auto it = graphCheck.states.begin(); it != graphCheck.states.end(); ++it) {
                QJsonObject node{{"state", nodeStateName(it.value())}};
                // The key of the result it would take (10.1): what Freeze keeps when the node has not run in this window (10.4).
                if (const auto key = graphCheck.keys.constFind(it.key()); key != graphCheck.keys.cend())
                    node.insert("key", *key);
                // A node routed to an off-machine service says so on its face (#404).
                const auto route = graphCheck.routes.constFind(it.key());
                if (route != graphCheck.routes.cend())
                    for (const ProviderInstance &instance : instances)
                        if (instance.name == route->instance && placementOf(instance) == Placement::OffMachine)
                            node.insert("runsOn", QStringLiteral("%1 (%2)").arg(instance.name, hostOf(instance)));
                // The size its picture will have, known before a run (#601): {"<output>": [width, height]}.
                const auto sizes = graphCheck.sizes.constFind(it.key());
                if (sizes != graphCheck.sizes.cend()) {
                    QJsonObject sized;
                    for (auto size = sizes->cbegin(); size != sizes->cend(); ++size)
                        sized.insert(size.key(), QJsonArray{size->width(), size->height()});
                    node.insert("sizes", sized);
                }
                nodes.insert(it.key(), node);
            }
            for (auto it = compilation->skipped.begin(); it != compilation->skipped.end(); ++it)
                nodes.insert(it.key(), QJsonObject{{"state", nodeStateName(NodeState::Skipped)}, {"reason", it.value()}});
            if (!aborted) {
                GpuEstimateSetup setup;
                setup.registry = &m_compileRegistry;
                setup.hashes = &m_process->hashes;
                setup.probe = &m_process->gpu;
                setup.recordedModels = m_check.document.recordedModels();
                setup.peaks = &GpuPeaks::shared();
                setup.heldHereMb = [] { return HelperProvider::heldOnThisMachineMb(); }; // this window's helpers, as their jobs said
                gpu = gpuEstimateJson(estimateCheck(*compilation, graphCheck, setup));
                const RunTimeEstimate time = estimateRunTime(*compilation, graphCheck, m_compileRegistry, m_process->times);
                // With no estimate of the whole run, the nodes' own times still go to their footers (#758): no "nodes", so the
                // run toolbar says nothing.
                if (time.hasEstimate())
                    runTime = time.toJson();
                else if (!time.perNode.isEmpty())
                    runTime = QJsonObject{{"node_seconds", time.toJson().value("node_seconds")},
                                          {"unknown", QJsonArray::fromStringList(time.unknown)},
                                          {"uncounted", QJsonArray::fromStringList(time.uncounted)}};
                // The same check, so the figure follows every edit as the time does; made here for a run with no service off this machine too.
                const CostEstimate estimate = estimateCost(*compilation, graphCheck, m_compileRegistry, graphCheck.described);
                if (estimate.hasEstimate()) {
                    cost = estimate.toJson();
                    // What the month's budget of each such service has left, for the toolbar's figure (#403 part 4).
                    const SpendLedger ledger = spendLedger();
                    QJsonArray budget;
                    for (const BudgetFigure &figure : budgetFigures(estimate, instances, ledger))
                        budget.append(figure.toJson());
                    if (!budget.isEmpty()) {
                        if (const QString problem = ledger.problem(); !problem.isEmpty())
                            cost.insert("budget_problem", problem); // no month is kept: the figures would be a guess, so the toolbar says why instead
                        else
                            cost.insert("budget", budget);
                    }
                }
            }
        }
        m_checking = false;
        if (m_quitting)
            return;
        // An aborted check is made again later (once no run is active), unless a newer one
        // replaced it.
        if (!aborted)
            emit checked(ticket, nodes, toJson(problems), toJson(kernelErrors), gpu, runTime, cost);
        else if (m_checkTicket < 0)
            m_checkTicket = ticket;
        settleAfterCheck();
    }

    // What waited for a check: runs started meanwhile, the queue, a newer check.
    void settleAfterCheck() {
        if (m_checking)
            return; // a check is under way: its end schedules this again, so the parked starts keep their order
        // One run a pass: the others stay in m_parked while its check spins an event loop, where cancel() and shutdown() find them.
        if (!m_parked.isEmpty()) {
            const Parked p = m_parked.takeFirst();
            start(p.id, p.request, p.consented);
            if (!m_parked.isEmpty())
                QTimer::singleShot(0, this, [this] { settleAfterCheck(); });
        }
        if (!m_waiting.isEmpty())
            poll();
        if (m_parked.isEmpty() && m_checkTicket >= 0 && !m_active)
            QTimer::singleShot(0, this, &RunThread::checkNow);
    }

    RunSetup m_setup;
    QString m_instance; // the instance whose lane this thread serves; empty: the local lane
    RunLane m_lane;     // set by init()
    TrustStore m_trust{m_setup.trustPath.isEmpty() ? TrustStore::defaultPath() : m_setup.trustPath};
    cli::Context m_context;
    Registry m_compileRegistry;
    // Reloads asked for, and the one each registry was last filled for.
    std::atomic<int> m_typesWanted{0};
    int m_compileTypes = 0;
    int m_runTypes = 0;
    std::unique_ptr<cli::Process> m_process;
    ResidentModels m_models;
    QString m_thumbnails;
    std::unique_ptr<Lock> m_lock;
    std::unique_ptr<RwLock> m_store; // the run's shared hold of the result store, from its turn to its end
    QTimer *m_poll = nullptr;
    QList<Waiting> m_waiting;
    std::unique_ptr<Run> m_active;
    QString m_activeId;
    QHash<QString, QStringList> m_addonHosts; // the hosts the question of m_addonAnswers names, by run
    QHash<QString, bool> m_addonNeeded;       // whether a node of the run that asks has device cuda (the question says "needs"), by run
    QHash<QString, QList<std::function<void(bool)>>> m_addonAnswers; // a run's nodes waiting on the add-on question, by run
    std::optional<RunFolder> m_activeFolder;
    QSet<QString> m_activeNoPictures; // of the run in progress
    QHash<QString, QJsonObject> m_itemThumbs; // path|hash -> its thumbnail, for the run in progress
    bool m_cancelAsked = false;
    QList<Parked> m_parked; // started while a check was under way
    // The local thread's: the runs of a tab and the ones held back for an earlier run of it.
    QList<Flight> m_flights;
    QList<Deferred> m_deferred;
    // The off-machine question (#404) and the runs of one batch that wait for its answer, oldest first; the first is its lead.
    struct Asking {
        QList<Parked> runs;
        QJsonObject fingerprints; // instance name -> consentFingerprint, as shown
        QJsonArray services;
        int revision = 1; // bumped when a joined run adds data to the question's words
        HostDownloadPlan downloads;       // the models the hosts lack: asked once the consent is given
        QList<ProviderInstance> instances; // the instances as they were when the question was made
    };
    QList<Asking> m_askings;
    // The budget question (#403 part 4) and the runs of one batch that wait for its answer, oldest first; the first is its lead.
    struct BudgetAsking {
        QString batch;
        QList<Parked> runs;
        QList<BudgetFigure> figures; // what is asked, per service: the batch's own sum
        int revision = 0;
    };
    QList<BudgetAsking> m_budgetAskings;
    int m_budgetRevision = 0; // counts every question and every change of one, so a new question is never taken for an old one answered

    // The end of a fetch thread, which the state shares with the thread: waited for at shutdown, up to a time.
    struct FetchThread {
        std::mutex mutex;
        std::condition_variable ended;
        bool done = false;
        void finish() {
            std::lock_guard<std::mutex> lock(mutex);
            done = true;
            ended.notify_all();
        }
        bool waitDone(int ms) {
            std::unique_lock<std::mutex> lock(mutex);
            return ended.wait_for(lock, std::chrono::milliseconds(ms), [this] { return done; });
        }
    };
    // The download question (spec 8.3): the runs of one batch that wait for it, and then for their fetches, which run on a thread of their own.
    struct Downloading {
        int serial = 0;
        QList<Parked> runs;
        HostDownloadPlan plan;
        QList<ProviderInstance> instances;
        int revision = 1;
        bool started = false;
        std::shared_ptr<std::atomic<bool>> stop;
        std::shared_ptr<FetchThread> worker;
    };
    QList<Downloading> m_downloads;
    int m_downloadSerial = 0;
    QHash<QString, Errors> m_notes; // what a run says of itself when it starts (a file replaced for its host), by run id
    // The hosts asked to hash the files runs read there by name and size (#814), and the runs (with their nodes) that read each file, by its
    // mark (UnverifiedUse::mark), for the warning when the hash differs.
    struct VerifyHost {
        ProviderInstance instance;
        bool asking = false;
    };
    struct VerifyRun {
        QString id;
        QStringList nodes;
    };
    QHash<QString, VerifyHost> m_verifyHosts;
    QHash<QString, QList<VerifyRun>> m_verifyRuns;
    QTimer *m_verifyTimer = nullptr;
    QElapsedTimer m_verifySince;
    // What the fetch threads post their news through: cleared (under its lock) when this object goes, so a thread that ends late touches nothing.
    struct Gate {
        std::mutex mutex;
        RunThread *owner = nullptr;
    };
    std::shared_ptr<Gate> m_gate = std::make_shared<Gate>();
    bool m_checking = false;
    CheckAbort *m_checkAbort = nullptr; // the check under way's, while m_checking
    QString m_checkingRun;              // the run askRemote's check is for, while it is under way
    QSet<QString> m_cancelledInCheck;   // runs cancelled during that check
    QElapsedTimer m_pruned;
    bool m_quitting = false;
    RunRequest m_check;
    int m_checkTicket = -1;
};

RunService::RunService(RunSetup setup, QObject *parent)
    : QObject(parent), m_setup(setup), m_runsRoot(setup.runsRoot.isEmpty() ? RunFolder::defaultRoot() : setup.runsRoot),
      m_cacheRoot(setup.cacheRoot.isEmpty() ? ResultCache::defaultRoot() : setup.cacheRoot), m_thread(new QThread(this)), m_worker(new RunThread(std::move(setup))) {
    qRegisterMetaType<fugue::RunOutcome>();
    m_thread->setObjectName(QStringLiteral("fugue-run"));
    m_worker->moveToThread(m_thread);
    connect(m_worker, &RunThread::event, this, [this](const QString &run, const QJsonObject &event) {
        noted(run, event);
        emit this->event(run, event);
    });
    connect(m_worker, &RunThread::checked, this, &RunService::checked);
    connect(m_worker, &RunThread::filePreviewed, this, &RunService::filePreviewed);
    connect(m_worker, &RunThread::remoteConsentNeeded, this, &RunService::remoteConsentNeeded);
    connect(m_worker, &RunThread::budgetQuestionNeeded, this, &RunService::budgetQuestionNeeded);
    connect(m_worker, &RunThread::hostDownloadsNeeded, this, &RunService::hostDownloadsNeeded);
    connect(m_worker, &RunThread::addonQuestionNeeded, this, &RunService::addonQuestionNeeded);
    m_worker->m_handOver = [this](const QString &run, const QString &instance, const std::function<void(RunThread *)> &deliver) {
        // From the local thread: the lane's thread is made, and spoken to, on this one.
        QMetaObject::invokeMethod(this, [this, run, instance, deliver] { handOver(run, instance, deliver); }, Qt::QueuedConnection);
    };
    m_thread->start();
    QMetaObject::invokeMethod(m_worker, [w = m_worker] { w->init(); }, Qt::BlockingQueuedConnection);
}

RunService::~RunService() {
    m_closing = true; // no lane is made, and no run is handed over, from here
    // Every lane is cancelled first, each on its own thread, and then waited for: two runs that end in a second each end in a second.
    QList<RunThread *> workers{m_worker};
    for (const LaneThread &lane : std::as_const(m_lanes))
        workers.prepend(lane.worker);
    for (RunThread *worker : std::as_const(workers))
        QMetaObject::invokeMethod(worker, [worker] { worker->shutdown(); }, Qt::QueuedConnection);
    for (RunThread *worker : std::as_const(workers))
        QMetaObject::invokeMethod(worker, [] {}, Qt::BlockingQueuedConnection); // behind its shutdown
    // quit() also ends a check's own event loop; the worker goes on its thread once that is
    // over (finished, connected directly, comes from the run thread itself).
    QList<QThread *> threads{m_thread};
    connect(m_thread, &QThread::finished, m_worker, [w = m_worker] { w->teardown(); delete w; }, Qt::DirectConnection);
    for (const LaneThread &lane : std::as_const(m_lanes)) {
        threads.append(lane.thread);
        connect(lane.thread, &QThread::finished, lane.worker, [w = lane.worker] { w->teardown(); delete w; }, Qt::DirectConnection);
    }
    for (QThread *thread : std::as_const(threads))
        thread->quit();
    for (QThread *thread : std::as_const(threads))
        thread->wait();
}

RunThread *RunService::laneFor(const QString &instance) {
    if (const auto found = m_lanes.constFind(instance); found != m_lanes.cend())
        return found->worker;
    if (m_closing)
        return nullptr;
    auto *thread = new QThread(this);
    thread->setObjectName(QStringLiteral("fugue-lane-%1").arg(m_lanes.size() + 1));
    auto *worker = new RunThread(m_setup, instance);
    worker->moveToThread(thread);
    connect(worker, &RunThread::event, this, [this](const QString &run, const QJsonObject &event) {
        noted(run, event);
        emit this->event(run, event);
    });
    // A lane run's end frees the next run of its tab, which waits on the local thread.
    connect(worker, &RunThread::event, m_worker, &RunThread::noteEvent);
    // A node pinned to an instance runs on this lane and asks about the ONNX add-on from here.
    connect(worker, &RunThread::addonQuestionNeeded, this, &RunService::addonQuestionNeeded);
    thread->start();
    QMetaObject::invokeMethod(worker, [worker] { worker->init(); }, Qt::QueuedConnection);
    m_lanes.insert(instance, LaneThread{thread, worker});
    return worker;
}

void RunService::handOver(const QString &run, const QString &instance, const std::function<void(RunThread *)> &deliver) {
    if (m_setup.beforeHandOver)
        m_setup.beforeHandOver(run);
    RunThread *lane = laneFor(instance);
    if (!lane) { // the window is closing
        emit event(run, {{"event", "run.done"}, {"status", runStatusName(RunStatus::Cancelled)}});
        return;
    }
    QMetaObject::invokeMethod(lane, [lane, deliver] { deliver(lane); }, Qt::QueuedConnection);
    // A Cancel that came before this, while the run was on its way, found it nowhere: it is made again, behind the run.
    if (m_cancelling.contains(run))
        QMetaObject::invokeMethod(lane, [lane, run] { lane->cancel(run); }, Qt::QueuedConnection);
}

// What the window keeps of a run's events: where it is held (no queue entry yet), and, until it ends, that it is the window's own.
void RunService::noted(const QString &run, const QJsonObject &event) {
    const QString kind = event.value("event").toString();
    if (kind == QLatin1String("run.held")) {
        const QString lane = event.value("lane").toString();
        m_held.append(HeldRun{run, event.value("workflow").toString(), lane.isEmpty() ? QStringLiteral("local") : lane, QDateTime::currentMSecsSinceEpoch()});
    } else if (kind == QLatin1String("run.queued") || kind == QLatin1String("run.started") || kind == QLatin1String("run.done")) {
        m_held.removeIf([&](const HeldRun &held) { return held.run == run; });
    }
    if (kind == QLatin1String("run.done")) {
        m_started.remove(run);
        m_cancelling.remove(run); // a cancel is kept only until its run ends
    }
}

bool RunService::isHeld(const QString &run) const {
    return std::any_of(m_held.cbegin(), m_held.cend(), [&](const HeldRun &held) { return held.run == run; });
}

void RunService::runFirst(const QString &run) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run] { w->runFirst(run); }, Qt::QueuedConnection);
}

QString RunService::start(const RunRequest &request) {
    const QString id = request.id.isEmpty() ? newRunId() : request.id;
    m_started.insert(id);
    RunRequest held = request;
    if (!held.computer)
        held.computer = computerRunOn();
    QMetaObject::invokeMethod(m_worker, [w = m_worker, id, held] { w->start(id, held); }, Qt::QueuedConnection);
    return id;
}

void RunService::cancel(const QString &run) {
    // Whichever thread has the run ends it; the others find nothing. Kept until the run ends, for a hand-over that is still on its way:
    // only for a run this service started and that has not ended (a run that is gone leaves nothing behind).
    if (m_started.contains(run))
        m_cancelling.insert(run);
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run] { w->cancel(run); }, Qt::QueuedConnection);
    for (const LaneThread &lane : std::as_const(m_lanes))
        QMetaObject::invokeMethod(lane.worker, [w = lane.worker, run] { w->cancel(run); }, Qt::QueuedConnection);
}

void RunService::answerRemote(const QString &run, bool allow, int revision) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run, allow, revision] { w->answerRemote(run, allow, revision); }, Qt::QueuedConnection);
}

void RunService::answerBudget(const QString &run, bool allow, int revision) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run, allow, revision] { w->answerBudget(run, allow, revision); }, Qt::QueuedConnection);
}

void RunService::answerAddon(const QString &run, bool allow) {
    // The run may be on the local thread or on a lane; the thread that does not hold it takes nothing.
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run, allow] { w->answerAddon(run, allow); }, Qt::QueuedConnection);
    for (const LaneThread &lane : std::as_const(m_lanes))
        QMetaObject::invokeMethod(lane.worker, [w = lane.worker, run, allow] { w->answerAddon(run, allow); }, Qt::QueuedConnection);
}

void RunService::answerHostDownloads(const QString &run, bool allow, int revision, bool remember) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run, allow, revision, remember] { w->answerHostDownloads(run, allow, revision, remember); }, Qt::QueuedConnection);
}

void RunService::chooseHostDownloadVariant(const QString &run, int item, int variant) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run, item, variant] { w->chooseHostDownloadVariant(run, item, variant); }, Qt::QueuedConnection);
}

void RunService::check(const RunRequest &request, int ticket) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, request, ticket] { w->check(request, ticket); },
                              Qt::QueuedConnection);
}

void RunService::previewFile(const QString &token, const QString &path, bool video) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, token, path, video] { w->previewFile(token, path, video); },
                              Qt::QueuedConnection);
}

void RunService::replay(const QString &run) {
    QMetaObject::invokeMethod(m_worker, [w = m_worker, run] { w->replay(run); }, Qt::QueuedConnection);
}

void RunService::reloadNodeTypes() {
    // Every thread fills its registries again before its next run (thread-safe: see RunThread::reloadNodeTypes).
    m_worker->reloadNodeTypes();
    for (const LaneThread &lane : std::as_const(m_lanes))
        lane.worker->reloadNodeTypes();
}

int RunService::downloadingRuns() const {
    int count = 0;
    QMetaObject::invokeMethod(m_worker, [this, &count] { count = m_worker->downloadingRuns(); }, Qt::BlockingQueuedConnection);
    return count;
}

int RunService::deferredRuns() const {
    int count = 0;
    QMetaObject::invokeMethod(m_worker, [this, &count] { count = m_worker->deferredRuns(); }, Qt::BlockingQueuedConnection);
    return count;
}

int RunService::askedRuns() const {
    int count = 0;
    QMetaObject::invokeMethod(m_worker, [this, &count] { count = m_worker->askedRuns(); }, Qt::BlockingQueuedConnection);
    return count;
}

void RunService::onRunThread(const std::function<void()> &call) {
    QMetaObject::invokeMethod(m_worker, [call] { call(); }, Qt::BlockingQueuedConnection);
}

bool RunService::onLaneThread(const QString &instance, const std::function<void()> &call) {
    const auto found = m_lanes.constFind(instance);
    if (found == m_lanes.cend())
        return false;
    QMetaObject::invokeMethod(found->worker, [call] { call(); }, Qt::BlockingQueuedConnection);
    return true;
}

QStringList RunService::laneThreads() const { return m_lanes.keys(); }

} // namespace fugue

#include "run_service.moc"
