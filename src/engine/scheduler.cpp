#include "scheduler.h"

#include "engine/helper_update.h"
#include "engine/command_node.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <tuple>
#include <utility>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QMutex>
#include <QPointer>
#include <QSet>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#include "engine/addon_install.h"
#include "engine/budget_check.h"
#include "engine/canonical.h"
#include "engine/cost_estimate.h"
#include "engine/file_hashes.h"
#include "engine/freeze.h"
#include "engine/list_map.h"
#include "engine/helper_provider.h"
#include "engine/host_models.h"
#include "engine/ids.h"
#include "engine/run_cost.h"
#include "engine/run_targets.h"
#include "engine/skills.h"
#include "engine/trust_store.h"
#include "engine/spend_ledger.h"
#include "engine/run_times.h"
#include "engine/model_library.h"
#include "engine/paths.h"
#include "engine/remote_consent.h"
#include "engine/remote_data.h"

namespace fugue {

QString nodeStateName(NodeState state) {
    switch (state) {
    case NodeState::Cached:
        return QStringLiteral("cached");
    case NodeState::Stale:
        return QStringLiteral("stale");
    case NodeState::Running:
        return QStringLiteral("running");
    case NodeState::Frozen:
        return QStringLiteral("frozen");
    case NodeState::Error:
        return QStringLiteral("error");
    case NodeState::Skipped:
        return QStringLiteral("skipped");
    }
    return {};
}

namespace {

// A provider's name as a word to paste into a shell: as it is when the shell reads it so, else in single quotes ("My pod" -> 'My pod').
QString shellArgument(const QString &text) {
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9_@%+=:,./-]+$"));
    return plain.match(text).hasMatch() ? text : shellQuote(text);
}

// What a path literal means to the node, once, for a run and for the check of a node no output reads (#600): trimmed and "~"
// expanded; a relative file is the workflow folder's (file_roots.h inputFilePath, an error with no folder); a relative folder is
// the node's to place (Save Image's is under the output folder). Only an input that holds a file or a folder, written as text.
bool isPathLiteral(const InputSpec &spec, const Value &value) {
    return (spec.holdsInputFile() || spec.holdsSkill() || spec.widget() == QLatin1String("folder")) &&
           value.kind() == Value::Kind::Json && value.json().isString();
}

// A skill's text is a name, never a path: it becomes the folder of the skill of that name (the workflow's own, the
// person's or a built-in one), and nothing else can be reached by it (engine/skills.h), so the read roots have no say in it.
Result<QString> normalisedPath(const InputSpec &spec, const QString &text, const RunOptions &options) {
    if (spec.holdsSkill()) {
        const Result<QString> folder = findSkill(skillHome(options.workflow, options.document), text);
        if (!folder) {
            Error error = folder.error();
            error.input = spec.name;
            return error;
        }
        return folder;
    }
    if (spec.holdsInputFile())
        return inputFilePath(text, options.workflow, spec.name);
    return expandHome(text.trimmed());
}

// Where a kernel's check() finding goes (#600), for a node a run reaches and one it does not: a model_missing, or a finding the kernel
// itself calls a warning (one a run may never meet), is a warning, as warnMissingModels reports one; any other is a check error.
void sortFinding(Error error, const QString &node, Errors &warnings, Errors &checkErrors) {
    error.node = node;
    if (error.code == QLatin1String("model_missing") || error.severity == Error::Severity::Warning) {
        error.severity = Error::Severity::Warning;
        warnings.append(error);
        return;
    }
    error.severity = Error::Severity::Error;
    checkErrors.append(error);
}

const qint64 maxSeed = (1LL << 53) - 1; // the largest integer a workflow may hold (2.1)

// Checking: a cached result names stage files kept on a host, which is asked whether it still has them before the result is used.
// Linked: the node was sent to its host before the jobs it reads have ended (linked jobs, #735 step 3); it waits for them, then goes through
// the usual preparing, and its job is taken over when the request built from the real inputs is the one that was sent.
enum class Phase { Waiting, Ready, Checking, Linked, Running, Finished };

// The early job of a node, or of one item of a mapped node (batches, 2.7).
struct EarlyJob {
    int item = -1;                 // the item of a mapped node it is for, or -1
    QHash<QString, QString> reads; // each producer (its path, or path#item for an item of a mapped one) to the provider's id of the job whose output the early request names
    JobRequest request;       // as sent
    bool built = false;       // request() came back
    QString job;              // the provider's id of its job, once submitted
    bool cancelled = false;   // its job was already cancelled
};

// The early submit of a node behind jobs queued or running on the same host: one job, or for a mapped node one for each item that reads a job.
struct Link {
    int token = 0;            // which link this is: a late answer of a dropped one finds another token
    int instance = -1;        // the provider it was sent to (the node's own may change when it is placed for real)
    Selection selection;      // where it was placed provisionally
    QStringList producers;    // the nodes whose jobs it reads
    int items = 0;            // a mapped node: how many items it was planned with (0: not mapped)
    QList<EarlyJob> jobs;
    bool sending = false;     // one is on its way to the host: they go one after another, in the order they were built
    QString seen;             // the jobs of what a mapped node reads when its items were last sent
};

// One call of a mapped node (2.7): the item's inputs, its own cache key and record. Pending until it is served from the cache or runs.
enum class ItemState { Pending, Cached, Done, Error, NotRun };

struct ItemRun {
    Values inputs;
    QMap<QString, int> from;     // each input that mapped: the index of the upstream item this one was made from
    std::optional<qint64> seed;  // its own seed, when the node has a Count
    QString key;
    ItemState state = ItemState::Pending;
    Values outputs;
    QJsonObject shown;           // a sink's: its inputs as resolved
    double seconds = 0;
    QDateTime started;
    QString job;                 // its job on the host, once submitted (what an early job of a reader names)
    CostRecord cost;             // what its paid jobs cost (#403): nothing for an item the cache served
};

QString itemStateName(ItemState state) {
    switch (state) {
    case ItemState::Pending: return QStringLiteral("pending");
    case ItemState::Cached: return QStringLiteral("cached");
    case ItemState::Done: return QStringLiteral("done");
    case ItemState::Error: return QStringLiteral("error");
    case ItemState::NotRun: return QStringLiteral("not_run");
    }
    return {};
}

// A skill a node was prepared with (engine/skills.h): what the run records and remembers when the node's result is there.
struct SkillUse {
    QString input;
    QString name;
    FoundSkill found;
    QString version;
};

struct NodeRun {
    QString path;
    const CompiledNode *node = nullptr;
    QStringList dependencies; // the path ids it reads from
    int readers = 0;          // nodes that read from it and have not finished
    // Lazy inputs (9.9): `strictDeps` are read through an input that is not lazy; `lazyOf` maps a node read only
    // through lazy inputs to the names of those inputs. A node is `demanded` once something that runs needs it; one
    // that is not waits, and is skipped as not_chosen when every node that could demand it has let it go.
    QStringList strictDeps;
    QMap<QString, QStringList> lazyOf;
    QStringList waitFor;  // the lazy dependencies the node asked for (under validate: all of them, so both sides show as they would run)
    QStringList chosen;   // the ones whose lazy inputs the kernel named; empty while that is not known (validate, condition unknown)
    bool chosenKnown = false;
    QStringList declined; // the lazy inputs the node did not ask for: they stay out of its inputs and its key
    bool demanded = false;
    bool lazyAsked = false;
    QString frozenLost; // why the host no longer gives the frozen result it kept: the node runs (10.4)
    int potential = 0; // nodes that read from it and may still demand it
    bool settled = false;     // its finish has been counted for its dependencies
    QStringList gaveUp;       // the dependencies it declined: it no longer counts in their `readers`
    const NodeType *type = nullptr;
    std::shared_ptr<NodeKernel> kernel;
    std::shared_ptr<ProviderKernel> providerKernel;

    PictureSizes sizes; // under validate: what the kernel predicts of its outputs' pictures (#601); not for a cached node

    Phase phase = Phase::Waiting;
    NodeState state = NodeState::Stale;
    QString reason; // why it was skipped
    QJsonArray held; // waiting_for_you: the content hashes of what the node holds (Pause: its value, Choose Images: each picture)
    Error error;

    Values inputs;
    Values outputs;
    // A sink with no outputs (Preview): its resolved inputs, which are what it shows
    // (events and run.json carry them as `shown`).
    QJsonObject shown;
    QJsonObject autoValues; // input -> the value a randomized input got
    QList<SkillUse> skills; // what its skill inputs mean
    QString key;
    QStringList models; // what it would keep resident (9.3)

    // Provider nodes.
    std::optional<Selection> selection;
    int instance = -1;
    QString job;
    bool jobOver = false;
    // Waiting for the host's ONNX CUDA add-on before the job goes (#997).
    struct Addon {
        qint64 since = 0;        // ms of now() when the wait began, 0 before (the install's own time limit counts from it)
        qint64 waitFrom = 0;     // ms of now() when this wait began, 0 when not waiting: its length goes to waitedMs when it ends
        qint64 waitedMs = 0;     // the node's waits for the add-on, left out of its run time
        QString shown;           // the progress text the node last showed
        bool asked = false;      // the person was asked to install it, and has not answered
        bool declined = false;   // they said no
    } addon;
    double progressFrom = 0; // the part of the bar the job in flight covers (JobRequest)
    double progressSpan = 1;

    // The text a job writes, shown as it comes (9.4 `node.text`): what was asked, the job's last status, and what was said of it.
    JobRequest asked;
    JobStatus said;
    struct Text {
        QString shown;         // the text the events have given so far
        QString stage;         // as the last event said
        bool restart = false;  // another job (the next item, a retry): the next event says what came before is void
        bool due = false;      // an event is waiting for its time
        QElapsedTimer last;    // since the last look, said or not
        QList<double> seen;    // what the model's earlier answers were like (textThinkingKey), read when the job was sent
    } text;

    // Linked jobs: the early submit of this node (Phase::Linked, or Waiting/Ready/Running until its job is taken over or dropped), what its
    // kernel says it will make (so the nodes after it can be sent too), and the seeds drawn for the early request, which the real one reuses.
    std::optional<Link> link;
    CostRecord cost;           // what its paid jobs cost (#403): every item's, and the jobs that failed; not reset when the node is prepared again, a job that was billed stays
    bool costOpen = false;     // a job was sent and has not been recorded yet: run.json counts it as unknown until it is, so a run closed from outside says "at least"
    // The part of the month's budget this node holds (#403 part 4): taken when it is placed to run (missed), settled when it ends. One unit for
    // the node, or for each item of a mapped one: the item's own estimate (zero for an item with no price, nothing for one that was not going
    // to run), and `before`, its cost then, because a node prepared again keeps what the earlier jobs cost in `cost`.
    struct BudgetHold {
        struct Unit {
            std::optional<NanoUsd> nano;
            CostRecord before;
        };
        QString token;
        QList<Unit> units;
    };
    std::optional<BudgetHold> budget;
    bool submitting = false;   // a job was handed to the provider and its id has not come back: it may be sent, so a budget hold settles it as one that was
    double jobSeconds = 0;     // the sum of its jobs' own times on the worker (`stats.seconds`), when every job gave one (#603)
    bool jobSecondsMissing = false; // a job of it gave none (an older helper, or another kind of provider)
    bool sentEarly = false; // its job was sent before the node's own start and not dropped: its time from that start is not the job's (#603)
    bool linkTried = false; // a node is linked once: a dropped link runs the node per stage
    Values predicted;
    bool predictedValid = false;
    QString predictedJob; // the job the prediction names
    QJsonObject fixedAuto; // input -> the value a randomized input got when the early request was built

    // What it holds while running.
    bool holdsCpu = false;
    bool holdsGpu = false;
    bool holdsInstance = false;
    bool remade = false; // a blob_missing made the nodes of its kept inputs run again (once a run)
    QJsonValue context;   // the model context its jobs were sent with (params.context), once one was
    bool contextKnown = false;
    QSet<int> remadeItems; // the same for a mapped node, once for each of its items

    // Mapping (2.7): the node runs once per item of a list. `key` is then the hash of the item keys, and the node holds its lane for every item.
    bool mapped = false;
    QList<ItemRun> items;
    QStringList mapOver;      // the inputs whose lists mapped
    int mapCount = 1;         // the Count applied (1: none)
    int cursor = -1;          // the item in flight, or the one that failed
    int toRun = 0;            // items that were not served from the cache
    int ranItems = 0;         // of those, how many have ended
    bool announced = false;   // the cached items' node.item events are out
    bool resume = false;      // out of memory on an item: the node goes on from it, with no new start (same folder, same start time)

    QString workDir;
    QDateTime started;
};

bool isLocal(const ProviderInstance &instance) {
    if (instance.address.isEmpty())
        return true;
    const QString host = QUrl(instance.address).host();
    return host == QLatin1String("localhost") || host == QLatin1String("::1") || host.startsWith(QLatin1String("127."));
}

Error nodeError(const QString &code, const QString &message, const QString &hint = {}) {
    return makeError(code, message, hint);
}

// Runs kernel code, turning an exception into node_failed (libvips throws), and running
// out of memory into out_of_memory.
template <typename T, typename Call> Result<T> guarded(Call call) {
    try {
        return call();
    } catch (const std::bad_alloc &) {
        // Memory ran out (a huge image): its own code (9.5), so a resident model can be freed
        // and the node tried again.
        return nodeError(QStringLiteral("out_of_memory"), QStringLiteral("The node ran out of memory."));
    } catch (const std::exception &thrown) {
        return nodeError(QStringLiteral("node_failed"), QString::fromUtf8(thrown.what()));
    } catch (...) {
        return nodeError(QStringLiteral("node_failed"), QStringLiteral("The node threw an unknown exception."));
    }
}

// `record` (a node's run.json entry, its node.done or node.cached event) with `shown`, what
// a sink with no outputs shows, when it shows anything.
QJsonObject withShown(QJsonObject record, const QJsonObject &shown) {
    if (!shown.isEmpty())
        record.insert("shown", shown);
    return record;
}

// `record` with what the node's paid jobs cost (#403), when it had any: a cache hit has none.
QJsonObject withCost(QJsonObject record, const CostRecord &cost) {
    if (cost.any())
        record.insert("cost", cost.toJson());
    return record;
}

// An event of a node that ends with the key of the result it shows (node.done, node.cached), when it has one: the window's Freeze
// and `fugue runs events` read it (10.4, 9.4).
QJsonObject withKey(QJsonObject event, const QString &key) {
    if (!key.isEmpty())
        event.insert("key", key);
    return event;
}

// Gives every output a file and a hash, on the worker thread: an image held
// in memory is written to <workDir>/<output>.png, and a data handle gets its
// content hash.
Result<Values> withFiles(const Values &outputs, const QString &workDir, FileHashes &hashes) {
    std::function<Result<Value>(const Value &, const QString &)> one = [&](const Value &value,
                                                                           const QString &name) -> Result<Value> {
        if (value.isMedia()) {
            const Result<MediaHandle> saved = value.media().saved(workDir, name, hashes);
            if (!saved)
                return saved.error();
            return Value(saved.value());
        }
        if (isRemoteData(value)) // kept on its host: its hash is the blob's (engine/remote_data.h)
            return value;
        if (value.isData()) {
            QJsonObject handle = value.json().toObject();
            const QString path = handle.value("path").toString();
            const QString hash = hashes.hash(path);
            if (hash.isEmpty())
                return nodeError(QStringLiteral("node_bad_output"),
                                 QStringLiteral("Output %1 names a file that cannot be read: %2.").arg(name, path));
            handle.insert("hash", hash);
            return Value(handle);
        }
        if (value.isList()) {
            QList<Value> items;
            int index = 0;
            for (const Value &item : value.items()) {
                const Result<Value> made = one(item, QStringLiteral("%1-%2").arg(name).arg(index++));
                if (!made)
                    return made.error();
                items.append(made.value());
            }
            return Value::list(items);
        }
        return value;
    };

    Values out;
    for (auto it = outputs.begin(); it != outputs.end(); ++it) {
        const Result<Value> made = one(it.value(), it.key());
        if (!made) {
            Error error = made.error();
            error.output = it.key();
            return error;
        }
        out.insert(it.key(), made.value());
    }
    return out;
}

// The kernel's outputs given files and hashes (withFiles), keeping the warnings the kernel
// returned beside them.
Result<Values> filed(const Result<Values> &made, const QString &workDir, FileHashes &hashes) {
    if (!made)
        return made;
    const Result<Values> withFile = guarded<Values>([&] { return withFiles(made.value(), workDir, hashes); });
    if (!withFile || made.warnings().isEmpty())
        return withFile;
    return Result<Values>(withFile.value(), made.warnings() + withFile.warnings());
}

// Whether one item fits a port type. Only the built-in types are checked;
// values of declared types are the packs' business.
bool fits(const Value &value, const PortType &type) {
    if (type.id == QLatin1String("text"))
        return value.kind() == Value::Kind::Json && value.json().isString();
    if (type.id == QLatin1String("number"))
        return value.kind() == Value::Kind::Json && value.json().isDouble();
    if (type.id == QLatin1String("boolean"))
        return value.kind() == Value::Kind::Json && value.json().isBool();
    if (type.id == QLatin1String("image"))
        return value.isMedia() && value.media().type() == MediaType::Image;
    if (type.id == QLatin1String("video"))
        return value.isMedia() && value.media().type() == MediaType::Video;
    if (type.id == QLatin1String("audio"))
        return value.isMedia() && value.media().type() == MediaType::Audio;
    return !value.isList();
}

// The same values with no decoded image held: media handles keep their file
// only. A finished node's pixels stay in memory just as long as a node that
// reads them may still run.
Value fileOnly(const Value &value) {
    if (value.isMedia() && value.media().hasImage() && value.media().hasFile()) {
        const Result<MediaHandle> plain = MediaHandle::fromJson(value.media().toJson());
        return plain ? Value(plain.value()) : value;
    }
    if (value.isList()) {
        QList<Value> items;
        for (const Value &item : value.items())
            items.append(fileOnly(item));
        return Value::list(items);
    }
    return value;
}

void dropImages(Values &values) {
    for (auto it = values.begin(); it != values.end(); ++it)
        it.value() = fileOnly(it.value());
}

QJsonObject valuesJson(const Values &values) {
    QJsonObject json;
    for (auto it = values.begin(); it != values.end(); ++it)
        if (!it.value().isEmpty())
            json.insert(it.key(), it.value().toJson());
    return json;
}

void collectModels(const Value &value, QStringList &models) {
    if (value.isList()) {
        for (const Value &item : value.items())
            collectModels(item, models);
    } else if (value.kind() == Value::Kind::Json && value.json().isObject() &&
               value.json().toObject().contains("resource")) {
        models.append(resourceIdentity(value.json().toObject()));
    }
}

class Scheduler : public QObject {
public:
    Scheduler(const CompiledGraph &graph, std::optional<RunFolder> folder, const RunEnvironment &environment,
              const RunOptions &options, bool dry)
        : m_graph(graph), m_folder(std::move(folder)), m_env(environment), m_options(options), m_dry(dry),
          m_providers(environment.registry ? environment.registry->providers() : QList<ProviderEntry>()),
          m_cancel(std::make_shared<std::atomic<bool>>(false)) {
        m_cpuSlots = m_env.cpuSlots > 0 ? m_env.cpuSlots : qMax(1, QThread::idealThreadCount() - 1);
        // Every lane can be full at once: the CPU slots, the GPU lane, and
        // one job's translation per provider instance.
        m_pool.setMaxThreadCount(m_cpuSlots + 1 + int(m_providers.size()));
        m_busy.fill(0, m_providers.size());
    }

    ~Scheduler() override {
        m_cancel->store(true);
        if (!m_finished)
            cancelJobs();
        m_pool.waitForDone();
        for (NodeRun &n : m_nodes) // a run destroyed before its end: what it held of a budget is settled by what was sent
            settleBudget(n);
        settlePending();
    }

    std::function<void(const QJsonObject &)> onEvent;
    std::function<void()> onFinished;

    bool finished() const { return m_finished; }
    const RunOutcome &outcome() const { return m_outcome; }
    // The model folders, when a node of the check read them.
    const std::optional<ModelLibrary> &libraryRead() const { return m_library; }
    // What the providers that answered said of themselves, by instance name.
    QMap<QString, Description> described() const {
        QMap<QString, Description> said;
        for (const Candidate &candidate : m_candidates)
            if (candidate.description.ok())
                said.insert(candidate.instance.name, candidate.description.value());
        return said;
    }

    void start() {
        if (m_startedRun)
            return;
        m_startedRun = true;
        m_startTime = now();
        for (Error warning : m_options.warnings) {
            warning.severity = Error::Severity::Warning;
            m_outcome.errors.append(warning);
        }
        m_order = m_graph.order();
        bool needsProviders = false;
        for (const QString &path : std::as_const(m_order)) {
            NodeRun n;
            n.path = path;
            n.node = &*m_graph.nodes.constFind(path);
            n.dependencies = m_graph.dependencies(path);
            // The compiled node holds the version it runs at (3.6): its major picks the type.
            n.type = m_env.registry ? m_env.registry->nodeTypeFor(n.node->type, n.node->version.major) : nullptr;
            if (n.type && m_env.kernels) {
                n.kernel = m_env.kernels->node(*n.type);
                n.providerKernel = m_env.kernels->provider(*n.type);
            }
            needsProviders = needsProviders || n.providerKernel;
            if (!m_dry && !m_holder && !n.node->frozen.isEmpty() && !m_options.workflow.isEmpty())
                m_holder = fileHolder(m_options.workflow); // once, on the run's thread
            m_nodes.insert(path, n);
        }
        for (NodeRun &n : m_nodes) {
            classifyDependencies(n);
            for (const QString &dep : std::as_const(n.dependencies)) {
                ++m_nodes[dep].readers;
                ++m_nodes[dep].potential;
            }
        }
        // Sinks and the run's target are the roots; under validate the condition is unknown, so everything is. A `from` that is a
        // group instance (its card, 3.4) is every node inside it.
        const QString fromInside = m_graph.from + QLatin1Char('/');
        for (NodeRun &n : m_nodes)
            if (m_dry || n.readers == 0 || n.node->sink
                || (!m_graph.from.isEmpty() && (n.path == m_graph.from || n.path.startsWith(fromInside))))
                demand(n);

        if (!m_dry) {
            m_folder->writeCompiled(m_graph.toJson());
            writeState();
            emitEvent({{"event", "run.started"}});
            for (const QString &path : std::as_const(m_order))
                emitEvent({{"event", "node.queued"}, {"node", path}});
            // What the compiler left out because of a mute or an empty
            // upstream is told as skipped; nodes that are simply not part of
            // any output are not part of the run.
            for (auto it = m_graph.skipped.begin(); it != m_graph.skipped.end(); ++it)
                if (it.value() != QLatin1String("not_part_of_output"))
                    emitEvent({{"event", "node.skipped"}, {"node", it.key()}, {"reason", it.value()}});
        }

        for (const ProviderEntry &entry : std::as_const(m_providers)) {
            Candidate candidate;
            candidate.instance = entry.instance;
            if (!entry.provider || !describes(entry.instance))
                candidate.instance.enabled = false;
            if (candidate.instance.enabled)
                candidate.remembered = rememberedPairedHelper(candidate.instance);
            m_candidates.append(candidate);
        }
        if (needsProviders)
            describeProviders();
        if (m_describing == 0)
            later([this] { advance(); });
    }

    void cancel() {
        if (m_finished || m_cancel->load())
            return;
        m_cancel->store(true);
        cancelJobs();
        later([this] { advance(); });
    }

private:
    // --- small helpers ---

    std::optional<ModelLibrary> m_library; // read when a node first needs it: one for the run, or for the whole check (#607)

    ModelLibrary &library() {
        if (!m_library)
            m_library.emplace(ModelLibrary::current(m_env.registry));
        return *m_library;
    }

    QDateTime now() const { return utcNow(m_env.clock); }

    void later(std::function<void()> call) { QMetaObject::invokeMethod(this, std::move(call), Qt::QueuedConnection); }

    // What run.json and a node's own event say of the skills it read, by input.
    static QJsonObject skillRecords(const NodeRun &n) {
        QJsonObject records;
        for (const SkillUse &use : n.skills)
            records.insert(use.input, skillRecord(use.name, use.found, use.version));
        return records;
    }

    void emitEvent(QJsonObject event) {
        if (m_dry)
            return;
        // A node whose result is there, made or cached under what its skills hold now (a frozen one may be older).
        const QString kind = event.value(QLatin1String("event")).toString();
        if ((kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) && !event.contains(QLatin1String("frozen"))) {
            const auto found = m_nodes.constFind(event.value(QLatin1String("node")).toString());
            if (found != m_nodes.cend() && !found->skills.isEmpty()) {
                for (const SkillUse &use : found->skills)
                    rememberSkill(m_options.workflow, found->path, use.input, use.name, use.found, use.version);
                event.insert(QStringLiteral("skills"), skillRecords(*found));
            }
        }
        m_folder->appendEvent(event);
        if (onEvent)
            onEvent(event);
    }

    UsedBy usedBy(const NodeRun &n) const { return UsedBy{m_options.workflow, n.path}; }

    QString runId() const { return m_folder ? m_folder->id() : QString(); }

    // run.json while the run goes. Its end (the final status, `ended`, run.done) is
    // RunFolder::finish's, in finish() below.
    // A paired helper did the node's work in this run: not a cache hit (nothing ran), not a module on this computer.
    bool ranRemotely(const NodeRun &n) const {
        if (!n.selection || n.selection->sharesFilesystem)
            return false;
        if (n.phase != Phase::Running && !m_outcome.ran.contains(n.path)) // a cache hit ran nowhere
            return false;
        return std::any_of(m_providers.cbegin(), m_providers.cend(), [&](const ProviderEntry &entry) {
            return entry.instance.name == n.selection->instance && isPairedHelper(entry.instance);
        });
    }

    void writeState() {
        if (m_dry)
            return;
        QJsonObject state{{"status", runStatusName(RunStatus::Running)},
                          {"pid", QCoreApplication::applicationPid()},
                          {"started", isoTime(m_startTime)},
                          {"workflow", QJsonObject{{"path", m_options.workflow}, {"hash", m_graph.source}}}};
        QJsonObject autos;
        QJsonObject providers;
        QJsonObject nodes;
        CostRecord total;
        for (const QString &path : std::as_const(m_order)) {
            const NodeRun &n = m_nodes[path];
            if (!n.autoValues.isEmpty())
                autos.insert(path, n.autoValues);
            if (n.selection)
                providers.insert(path, QJsonObject{{"instance", n.selection->instance},
                                                   {"engine", n.selection->engine},
                                                   {"model", n.selection->model.handle},
                                                   {"remote", ranRemotely(n)}});
            QJsonObject node;
            const NodeState shown = n.phase == Phase::Running ? NodeState::Running : n.state;
            node.insert("state", nodeStateName(shown));
            if (!n.key.isEmpty())
                node.insert("key", n.key);
            if (!n.outputs.isEmpty())
                node.insert("outputs", valuesJson(n.outputs));
            node = withShown(node, n.shown);
            if (!n.skills.isEmpty() && n.state == NodeState::Cached)
                node.insert("skills", skillRecords(n));
            if (n.mapped) {
                QJsonArray items;
                for (int i = 0; i < n.items.size(); ++i) {
                    const ItemRun &item = n.items.at(i);
                    const bool running = n.phase == Phase::Running && i == n.cursor && item.state == ItemState::Pending;
                    QJsonObject entry{{"key", item.key}, {"state", running ? QStringLiteral("running") : itemStateName(item.state)}};
                    if (item.seed)
                        entry.insert("seed", double(*item.seed));
                    const CostRecord itemCost = costShown(n, item.cost, i == n.cursor);
                    if (itemCost.any())
                        entry.insert("cost", itemCost.toJson());
                    QJsonObject from;
                    for (auto it = item.from.begin(); it != item.from.end(); ++it)
                        from.insert(it.key(), it.value());
                    if (!from.isEmpty())
                        entry.insert("from", from);
                    items.append(entry);
                }
                node.insert("items", items);
                QJsonObject mapped{{"over", QJsonArray::fromStringList(n.mapOver)}};
                if (n.mapCount > 1)
                    mapped.insert("count", n.mapCount);
                node.insert("mapped", mapped);
            }
            if (!n.reason.isEmpty())
                node.insert("reason", n.reason);
            if (!n.held.isEmpty())
                node.insert("held", n.held);
            if (n.state == NodeState::Error)
                node.insert("error", n.error.toJson());
            const CostRecord cost = costShown(n, n.cost, true);
            if (cost.any()) {
                node.insert("cost", cost.toJson());
                total.add(cost);
            }
            nodes.insert(path, node);
        }
        if (total.any())
            state.insert("cost", total.toJson()); // the run's, run.done carries it too (RunFolder::finish)
        state.insert("auto", autos);
        state.insert("providers", providers);
        state.insert("nodes", nodes);
        state.insert("errors", toJson(m_outcome.errors));
        m_folder->writeState(state);
    }

    // --- providers ---

    // Whether this check asks the instance at all (RunOptions::describeOnly).
    bool describes(const ProviderInstance &instance) const {
        return m_options.describeOnly.isEmpty() || m_options.describeOnly.contains(instance.name);
    }

    // Whether any node of the run may be placed on an ssh host. Asking a host starts its session (the remote GPU is held for the idle
    // time, and the helper loads its models again), so a workflow that is set to run on this computer, every AI node of it, leaves
    // the hosts unasked. A node pinned to an instance needs that one only. What is cached cannot be told before the hosts answer: a
    // result's key names the engine and host that made it.
    bool sshHostWanted() const {
        for (const NodeRun &n : m_nodes) {
            if (!n.providerKernel)
                continue;
            const QString &pin = n.node->provider;
            if (pin.isEmpty()) {
                if (n.node->runOn != QLatin1String("local"))
                    return true;
                continue;
            }
            for (const ProviderEntry &entry : m_providers)
                if (entry.instance.name == pin && usesSshSession(entry.instance))
                    return true;
        }
        return false;
    }

    void describeProviders() {
        const bool sshWanted = sshHostWanted();
        for (int i = 0; i < m_providers.size(); ++i) {
            const ProviderEntry &entry = m_providers.at(i);
            if (!entry.provider || !entry.instance.enabled || !describes(entry.instance))
                continue;
            // A run in one instance's lane (spec 9.2) never uses another ssh host, and asking one starts its session, so a second helper on
            // a host nobody wanted (a session is one process's, 8.7): it is left unasked, and a node that would need it ends in an error.
            // The lane's own instance (a RunPod pod reached over ssh) is the one host the run is for: it is asked, or its capabilities
            // are never known and the node it was named for finds nothing to serve it (#977).
            if (!m_options.onlyInstance.isEmpty() && entry.instance.name != m_options.onlyInstance && usesSshSession(entry.instance))
                continue;
            if (!sshWanted && usesSshSession(entry.instance))
                continue; // nothing here may run on a host: its session is not started for a run that stays on this computer
            connect(entry.provider.get(), &Provider::statusChanged, this,
                    [this, i](const QString &job, const JobStatus &status) { jobStatus(i, job, status); });
            ++m_describing;
            const QPointer<Scheduler> self(this);
            entry.provider->describe([self, i](const Result<Description> &description) {
                if (!self)
                    return;
                self->m_candidates[i].description = description;
                if (description.ok() && isPairedHelper(self->m_candidates[i].instance))
                    rememberPairedHelper(self->m_candidates[i].instance, description.value());
                if (--self->m_describing == 0)
                    self->advance();
            });
        }
    }

    void cancelJobs() {
        for (NodeRun &n : m_nodes) {
            if (n.phase == Phase::Running && !n.job.isEmpty() && !n.jobOver)
                m_providers.at(n.instance).provider->cancel(n.job, [](const Result<QString> &) {});
            if (n.link) // a linked job goes with the run (its producers' cancel would end it too)
                for (EarlyJob &early : n.link->jobs)
                    if (!early.job.isEmpty() && !early.cancelled) {
                        early.cancelled = true;
                        m_providers.at(n.link->instance).provider->cancel(early.job, [](const Result<QString> &) {});
                        m_early.remove(jobId(n.link->instance, early.job));
                        m_forgotten.insert(jobId(n.link->instance, early.job));
                    }
        }
    }

    // --- lazy inputs (9.9) ---

    void classifyDependencies(NodeRun &n) {
        QSet<QString> strict;
        QMap<QString, QStringList> lazy;
        for (const CompiledLink &link : n.node->links()) {
            const InputSpec *spec = n.type ? n.type->input(link.input) : nullptr;
            if (spec && spec->lazy) {
                if (!lazy[link.from.node].contains(link.input))
                    lazy[link.from.node] << link.input;
            } else {
                strict.insert(link.from.node);
            }
        }
        for (const QString &dep : std::as_const(n.dependencies)) {
            if (strict.contains(dep) || !lazy.contains(dep))
                n.strictDeps << dep;
            else
                n.lazyOf.insert(dep, lazy.value(dep));
        }
    }

    // A node something needs: so is everything it reads through a non-lazy input.
    void demand(NodeRun &n) {
        if (n.demanded)
            return;
        n.demanded = true;
        for (const QString &dep : std::as_const(n.strictDeps))
            demand(m_nodes[dep]);
    }

    // A reader will not ask for `dep` (or never runs). When nothing else can, `dep` is skipped as not chosen, and so on upstream.
    void letGo(NodeRun &dep) {
        if (--dep.potential > 0 || dep.demanded || dep.phase != Phase::Waiting)
            return;
        skip(dep, QStringLiteral("not_chosen"));
        for (const QString &up : std::as_const(dep.dependencies))
            letGo(m_nodes[up]);
    }

    // `reader` declined `dep`: it stops counting in `dep`'s readers now, not when it finishes, so the images of `dep` go as soon as
    // the readers left have finished (9.2). Once per pair: its finish skips what it gave up.
    void stopReading(NodeRun &reader, NodeRun &dep) {
        if (reader.gaveUp.contains(dep.path))
            return;
        reader.gaveUp << dep.path;
        Q_ASSERT(dep.readers > 0);
        if (--dep.readers == 0 && dep.settled)
            dropImages(dep.outputs);
    }

    // The values of the inputs that are not lazy, as the kernel will see them, for NodeKernel::lazyInputs. `unknown`: one is not
    // known yet (validate: a node that has not run, a random seed). `empty`: a required one came back with nothing, so the node
    // will not run (upstream_empty, or missing_input), and nothing is asked of its lazy inputs.
    Values strictValues(NodeRun &n, bool &unknown, bool &empty) {
        Values values;
        for (const InputSpec *spec : n.type->inputsOf(n.node->inputs)) {
            if (spec->lazy)
                continue;
            const auto written = n.node->inputs.constFind(spec->name);
            if (written != n.node->inputs.constEnd() && written->kind() == InputValue::Kind::Auto) {
                unknown = unknown || m_dry;
                continue;
            }
            Value value;
            if (written != n.node->inputs.constEnd() && !written->isEmpty())
                value = resolveValue(n, *spec, *written, unknown);
            if (value.isEmpty() && !spec->defaultValue.isUndefined())
                value = Value(spec->defaultValue);
            if (!value.isEmpty())
                values.insert(spec->name, value);
            else if (spec->required())
                empty = true;
        }
        return values;
    }

    // Once the non-lazy inputs are in: asks the kernel which lazy inputs are needed, demands what feeds those, and
    // lets go of the rest. Under validate the node's whole point is what it would take: the declined inputs stay out of
    // its key when the answer is known (so the key is the one a run made), and what feeds every lazy input is still demanded.
    void askLazy(NodeRun &n) {
        n.lazyAsked = true;
        if (n.lazyOf.isEmpty() && n.node->lazyDropped.isEmpty())
            return;
        QStringList all;
        for (const InputSpec &spec : n.type->inputs)
            if (spec.lazy)
                all << spec.name;
        const bool broken = !brokenUpstream(n).isEmpty(); // the node will be skipped; nothing is asked of its lazy inputs
        bool unknown = false, empty = false;
        const Values ready = broken || !n.kernel ? Values() : strictValues(n, unknown, empty);
        QStringList wanted = all;
        if (broken || empty)
            wanted.clear();
        else if (n.kernel && !(m_dry && unknown))
            wanted = n.kernel->lazyInputs(*n.type, ready);
        for (const QString &name : all)
            if (!wanted.contains(name) && !(m_dry && (unknown || broken)))
                n.declined << name;
        // A lazy input the compiler emptied (its source is muted, or came out empty) is only a problem when it is asked for.
        QString dropReason;
        if (!(m_dry && (unknown || broken)))
            for (const QString &name : std::as_const(wanted))
                if (n.node->lazyDropped.contains(name)) {
                    dropReason = n.node->lazyDropped.value(name);
                    break;
                }
        // A valid frozen result is served whatever the inputs are (10.4), so a dropped input does not skip the node.
        const bool frozenServes = !dropReason.isEmpty() && frozenResult(n).has_value();
        if (frozenServes)
            dropReason.clear();
        const QStringList needed = m_dry ? all : (dropReason.isEmpty() && !frozenServes ? wanted : QStringList());
        // Nodes let go only because their reader could not ask (it failed upstream, or its condition is empty) were not chosen:
        // nothing upstream of them failed.
        n.chosenKnown = !(m_dry && (unknown || broken));
        for (auto it = n.lazyOf.constBegin(); it != n.lazyOf.constEnd(); ++it) {
            if (n.chosenKnown && std::any_of(it.value().cbegin(), it.value().cend(),
                                             [&](const QString &name) { return wanted.contains(name); }))
                n.chosen << it.key();
            const bool take = std::any_of(it.value().cbegin(), it.value().cend(),
                                          [&](const QString &name) { return needed.contains(name); });
            if (take) {
                n.waitFor << it.key();
                demand(m_nodes[it.key()]);
            } else {
                stopReading(n, m_nodes[it.key()]);
                letGo(m_nodes[it.key()]);
            }
        }
        if (!dropReason.isEmpty())
            skip(n, dropReason);
        m_again = true;
    }

    // Why the node cannot run because of what it reads: a failed or cancelled node upstream. Empty when it can.
    QString brokenUpstream(const NodeRun &n) const {
        // What the node reads: under validate a declined side is not read when the answer is known, as in a run.
        for (const QStringList &deps : {n.strictDeps, n.chosenKnown ? n.chosen : n.waitFor})
            for (const QString &dep : deps) {
                const NodeRun &d = *m_nodes.constFind(dep);
                if (d.state == NodeState::Error ||
                    (d.state == NodeState::Skipped && d.reason == QLatin1String("upstream_failed")))
                    return QStringLiteral("upstream_failed");
                if (d.state == NodeState::Skipped && d.reason == QLatin1String("cancelled"))
                    return QStringLiteral("cancelled");
            }
        return {};
    }

    // Nothing runs and nothing can ask for these any more: a node whose readers all failed before they asked.
    void settleUndemanded() {
        bool failed = false;
        for (const NodeRun &n : std::as_const(m_nodes)) {
            if (n.phase == Phase::Ready || n.phase == Phase::Checking || n.phase == Phase::Linked || n.phase == Phase::Running)
                return;
            failed = failed || n.state == NodeState::Error;
        }
        for (const QString &path : std::as_const(m_order))
            if (NodeRun &n = m_nodes[path]; n.phase == Phase::Waiting && !n.demanded)
                skip(n, failed ? QStringLiteral("upstream_failed") : QStringLiteral("not_chosen"));
    }

    // --- the loop ---

    void advance() {
        if (m_finished || m_describing > 0)
            return;
        // A node that fails while it is being started asks for another pass
        // from inside this one.
        if (m_advancing) {
            m_again = true;
            return;
        }
        m_advancing = true;
        do {
            m_again = false;
            settle();
            startReady();
            linkReady();
        } while (m_again);
        settleUndemanded();
        m_advancing = false;
        releaseImages();
        for (const NodeRun &n : std::as_const(m_nodes)) {
            if (n.phase != Phase::Finished) {
                writeState();
                return;
            }
        }
        finish();
    }

    // Once every node that reads from a node has finished, its decoded
    // images are let go; the files stay.
    void releaseImages() {
        for (NodeRun &n : m_nodes) {
            if (n.phase != Phase::Finished || n.settled)
                continue;
            n.settled = true;
            dropImages(n.inputs); // the copies it read are the dependencies' pixels too; the files stay
            if (n.readers == 0)
                dropImages(n.outputs);
            for (const QString &dep : std::as_const(n.dependencies)) {
                if (n.gaveUp.contains(dep))
                    continue; // counted out when it declined
                Q_ASSERT(m_nodes[dep].readers > 0);
                if (--m_nodes[dep].readers == 0 && m_nodes[dep].settled)
                    dropImages(m_nodes[dep].outputs);
            }
        }
    }

    // Looks at every node whose dependencies have finished, in dependency
    // order, so a chain of cache hits settles in one pass.
    void settle() {
        for (const QString &path : std::as_const(m_order)) {
            NodeRun &n = m_nodes[path];
            if (n.phase == Phase::Linked && !m_cancel->load() && !adoptable(n))
                continue;
            if (n.phase != Phase::Waiting && n.phase != Phase::Ready && n.phase != Phase::Linked)
                continue;
            if (m_cancel->load()) {
                skip(n, QStringLiteral("cancelled"));
                continue;
            }
            if (n.phase == Phase::Linked) // what it reads is made: it is prepared as any node, its job kept for it
                n.phase = Phase::Waiting;
            if (n.phase == Phase::Ready)
                continue;
            if (!n.demanded)
                continue;
            const auto done = [this](const QStringList &deps) {
                return std::all_of(deps.cbegin(), deps.cend(),
                                   [this](const QString &dep) { return m_nodes[dep].phase == Phase::Finished; });
            };
            if (!done(n.strictDeps))
                continue;
            if (!n.lazyAsked)
                askLazy(n);
            if (n.phase == Phase::Waiting && done(n.waitFor))
                prepare(n);
        }
    }

    void prepare(NodeRun &n) {
        // A node prepared again (remakeKept) starts over: nothing of an earlier mapping is kept. Its hold on the month's budget is for the items it
        // sent from that mapping (settleBudget reads them), so it is settled first: the new mapping takes its own at its turn, and this one is not lost.
        settleBudget(n);
        n.mapped = false;
        n.items.clear();
        n.mapOver.clear();
        n.mapCount = 1;
        n.cursor = -1;
        n.toRun = n.ranItems = 0;
        n.jobSeconds = 0; // the times of its jobs, for the run time estimate (#603)
        n.jobSecondsMissing = false;
        n.announced = n.resume = false;
        // Freeze (10.4) comes first: the frozen key's result is served whatever the
        // inputs are now and whatever happened upstream, a failure included.
        if (!n.node->frozen.isEmpty()) {
            if (const std::optional<Values> frozen = frozenResult(n)) {
                QList<QJsonObject> kept;
                for (const Value &value : *frozen)
                    remoteHandles(value, kept);
                if (kept.isEmpty() || m_dry)
                    return serveFrozen(n, *frozen);
                return checkFrozen(n, *frozen, kept);
            }
            Error warning = nodeError(QStringLiteral("frozen_result_missing"),
                                      QStringLiteral("The frozen result of node %1 is not in the cache.").arg(n.path),
                                      QStringLiteral("The node runs normally. Freeze it again to keep the new result."));
            if (!n.frozenLost.isEmpty())
                warning.message = n.frozenLost;
            warning.severity = Error::Severity::Warning;
            warning.node = n.path;
            m_outcome.errors.append(warning);
        }

        if (const QString broken = brokenUpstream(n); !broken.isEmpty())
            return skip(n, broken);
        // A Switch skipped because its chosen side is muted: what reads it is muted too, as a compile-time mute does (3.5), also
        // through an optional input, which would otherwise run without it.
        // The chosen lazy sources count with the strict ones; the declined are not looked at, nor are any while the answer is unknown.
        for (const QStringList &deps : {n.strictDeps, n.chosen})
            for (const QString &dep : deps) {
                const NodeRun &d = *m_nodes.constFind(dep);
                if (d.state == NodeState::Skipped && d.reason == QLatin1String("upstream_muted"))
                    return skip(n, QStringLiteral("upstream_muted"));
                // The run ended at a Pause or Choose Images upstream (#784): what follows is not run, and says why, through an optional input too.
                if (d.state == NodeState::Skipped && d.reason == QLatin1String("waiting_for_you"))
                    return skip(n, QStringLiteral("waiting_for_you"));
            }
        if (!n.type) {
            Error error = nodeError(QStringLiteral("unknown_node_type"),
                                    QStringLiteral("Node type %1 is not installed.").arg(n.node->type));
            error.pack = packOfType(n.node->type);
            return fail(n, error);
        }

        if (const Error refused = packPinnedToHost(n); !refused.code.isEmpty())
            return fail(n, refused);

        const ResolvedInputs resolved = resolveInputs(n);
        if (resolved.problem)
            return fail(n, *resolved.problem);
        if (!resolved.skipReason.isEmpty())
            return skip(n, resolved.skipReason);
        const bool unknown = resolved.unknown;
        // Lists on inputs that take one value make the node run once per item (2.7).
        MapPlan plan;
        if (!unknown) {
            if (const std::optional<Result<MapPlan>> planned = planMap(n); planned) {
                if (!planned->ok())
                    return fail(n, planned->error());
                if (planned->value().skipEmpty)
                    return skip(n, QStringLiteral("upstream_empty"));
                plan = planned->value();
                if (plan.mapped() && n.providerKernel) {
                    // One placement serves every item: items that would ask for different models or hosts cannot share it.
                    if (const QString differs = placementDiffers(n, plan); !differs.isEmpty())
                        return fail(n, nodeError(QStringLiteral("list_not_mapped"),
                                                 QStringLiteral("%1 runs on a provider, and its items would need different %2.").arg(n.type->name, differs),
                                                 QStringLiteral("Link one value into %1, or take the items one at a time.").arg(plan.over.join(QStringLiteral(", ")))));
                }
            }
            // A node sent early was built for the items it was planned with: another plan runs the node per stage.
            if (n.link && n.link->items != (plan.mapped() ? int(plan.calls.size()) : 0))
                dropLink(n);
        }
        // What the node's own checks and key parts see is one item's inputs (the first), never a whole list on an input that takes one
        // value: the canvas shows no error a run will not meet. prepareMapped puts the whole back and reads each item's.
        // Count says how many items a run makes and reaches no kernel and no key (2.7): a node with Count 1 keys as it would with none.
        QJsonObject keyInputs = resolved.keyInputs;
        if (const QString counted = countInput(n); !counted.isEmpty()) {
            n.inputs.remove(counted);
            keyInputs.remove(counted);
        }
        // The values the node means (its camera set for another photo does not apply): keyed and run with, as if they were written.
        if (n.providerKernel && !unknown && !plan.mapped()) {
            Errors said;
            const Values meant = n.providerKernel->effectiveInputs(checkContext(n), m_dry ? nullptr : &said);
            for (auto it = meant.cbegin(); it != meant.cend(); ++it)
                if (const QJsonValue identity = it->identity(); identity != n.inputs.value(it.key()).identity())
                    keyInputs.insert(it.key(), identity);
            n.inputs = meant;
            for (Error warning : std::as_const(said)) {
                warning.severity = Error::Severity::Warning;
                warning.node = n.path;
                m_outcome.errors.append(warning);
            }
        }
        const Values wholeInputs = n.inputs;
        if (plan.mapped())
            n.inputs = plan.calls.first().values;
        const auto restoreInputs = qScopeGuard([&] { n.inputs = wholeInputs; });
        KeyParts parts;
        parts.inputs = keyInputs;
        QString secretsKeyPart;
        bool secretsUnreadable = false; // the pack's secret store could not be read: no result is kept under this key

        // The provider checks come before anything that depends on every input being
        // known, so that validate reports them (8.5) for a node with a randomized seed
        // or an input linked to a node that has not run.
        std::optional<Errors> hostGone; // set when only the cache may serve this node, with the error of the host being gone
        if (m_dry)
            predictSizes(n);
        if (n.providerKernel) {
            if (m_dry)
                warnFromKernel(n);
            const Need placed = placementFor(n);
            const Requirement &requirement = placed.requirement;
            const bool runOnStage = placed.runOnStage;
            const QString runOn = n.node->runOn;
            if (runOnStage)
                m_outcome.pins.insert(n.path, runOn);
            else if (!requirement.nodePin.isEmpty())
                m_outcome.pins.insert(n.path, requirement.nodePin);
            Result<Selection> selection = selectProvider(m_candidates, requirement);
            // "Run on" a host that is down is refused with the reason before anything starts, never sent elsewhere (#405).
            if (!selection && runOnStage && runOn != QLatin1String("local") && selection.errors().first().code == QLatin1String("provider_unreachable")) {
                Errors refused = selection.errors();
                if (!refused.first().message.contains(QLatin1String("no pod running")))
                    refused.first().message = (n.node->runOnByDefault ? QStringLiteral("%1 is not answering, and this computer runs AI nodes there (Run AI nodes on: it is the only host and this computer has no GPU, or you chose it). To run here instead, set Run AI nodes on to This computer. %2")
                                                                      : QStringLiteral("%1 is not answering, and this workflow runs on it. %2"))
                                                  .arg(runOn, refused.first().message);
                selection = Result<Selection>(refused);
            }
            // A paired host that is not answering may still have made this node's result already (#492): the cache is asked with the
            // engine id it had when it last answered, and only a hit is served. Anything else is the error of the host being gone.
            if (!selection && selection.errors().first().code == QLatin1String("provider_unreachable")) {
                if (Result<Selection> remembered = selectFromMemory(requirement); remembered) {
                    hostGone = selection.errors();
                    selection = remembered;
                }
            }
            if (!selection) {
                if (!m_dry)
                    return fail(n, selection.error());
                // Under validate these are warnings (8.5); a run reports them
                // as errors when it reaches the node.
                for (Error warning : selection.errors()) {
                    warning.severity = Error::Severity::Warning;
                    warning.node = n.path;
                    m_outcome.errors.append(warning);
                }
                m_outcome.unplaced.insert(n.path);
                return stale(n);
            }
            // A node sent early stays only where the real placement is the same (a pin or a model that moved it elsewhere makes it run there).
            if (n.link && (n.link->selection.instance != selection->instance || n.link->selection.engine != selection->engine))
                dropLink(n);
            n.selection = selection.value();
            for (int i = 0; i < m_providers.size(); ++i)
                if (m_providers.at(i).instance.name == n.selection->instance)
                    n.instance = i;
            if (n.instance < 0)
                return fail(n, nodeError(QStringLiteral("internal"),
                                         QStringLiteral("Provider %1 was selected but is not configured.")
                                             .arg(n.selection->instance)));
            m_outcome.routes.insert(n.path, NodeRoute{n.selection->instance, sendsOf(*n.type, *n.node), n.selection->model.handle.value(QStringLiteral("name")).toString()});
            parts.engine = n.selection->engine;
            parts.model = resourceIdentity(n.selection->model.handle);
            parts.extra = n.providerKernel->keyExtraFor(checkContext(n));
            n.models = {n.selection->instance + QLatin1Char('\n') + parts.model};
        } else if (n.kernel) {
            parts.extra = n.kernel->keyExtraFor(checkContext(n));
            // A pack node reads secrets that are not inputs: a hash of them is part of its key (#498).
            if (const QString secrets = packSecretsKeyPart(*n.type); !secrets.isEmpty()) {
                secretsKeyPart = QStringLiteral("\nsecrets:") + secrets;
                parts.extra += secretsKeyPart;
                secretsUnreadable = secrets == QLatin1String(kSecretsUnreadable);
            }
            for (const Value &value : std::as_const(n.inputs))
                collectModels(value, n.models);
            // Its own persistent program, which holds memory between runs (7.3).
            if (const QString program = residentProgramKey(*n.type); !program.isEmpty())
                n.models.append(program);
            // Under validate a model file that is not on this computer is a warning (8.5, 8.9); a
            // kernel that needs the file reports model_missing as its error.
            if (m_dry) {
                warnMissingModels(n);
                warnFromKernel(n);
            }
        }
        if (unknown)
            return hostGone ? giveUp(n, *hostGone) : stale(n);
        if (!n.providerKernel && !n.kernel && !m_dry) {
            return fail(n, nodeError(QStringLiteral("internal"),
                                     QStringLiteral("No kernel is registered for node type %1.").arg(n.type->id)));
        }

        parts.type = n.type->id;
        parts.version = n.type->version;
        parts.pack = typeNamespace(n.type->id);
        parts.packVersion = n.type->packVersion;
        if (!n.type->deterministic) {
            if (m_dry)
                return hostGone ? giveUp(n, *hostGone) : stale(n);
            parts.run = runId();
        } else if (secretsUnreadable) {
            parts.run = runId();
        }
        if (plan.mapped()) {
            n.inputs = wholeInputs;
            return prepareMapped(n, parts, secretsKeyPart, plan, keyInputs, hostGone);
        }
        n.key = cacheKey(parts);

        const std::optional<Values> cached =
            m_dry ? m_env.cache->peek(n.key, *m_env.hashes) : m_env.cache->lookup(n.key, usedBy(n), *m_env.hashes);
        if (cached) {
            QList<QJsonObject> kept;
            for (const Value &value : *cached)
                remoteHandles(value, kept);
            if (kept.isEmpty() || m_dry)
                return hit(n, *cached, NodeState::Cached);
            return checkKept(n, *cached, kept, hostGone);
        }
        missed(n, hostGone);
    }

    // --- mapping (2.7) ---

    // The node's Count input (an input declared `count_of`, 6.1), or empty.
    static QString countInput(const NodeRun &n) {
        for (const InputSpec &spec : n.type->inputs)
            if (!spec.countOf.isEmpty())
                return spec.name;
        return {};
    }

    // What the lists that reached the node's inputs and its Count make of it, or nothing when none reached an input that takes one value
    // and the Count is 1.
    std::optional<Result<MapPlan>> planMap(const NodeRun &n) const {
        MapRequest request;
        request.title = n.type->name;
        request.values = n.inputs;
        bool any = false;
        for (const InputSpec &spec : n.type->inputs)
            request.hasLazyInput = request.hasLazyInput || spec.lazy;
        const QString counted = countInput(n);
        if (!counted.isEmpty()) {
            const InputSpec *count = n.type->input(counted);
            const InputSpec *seed = n.type->input(count->countOf);
            request.count = MapCount{counted, seed->name, seed->min ? qint64(*seed->min) : 0, seed->max ? qint64(*seed->max) : maxSeed};
            any = n.inputs.value(counted).number() != 1;
        }
        // The inputs the node has, a repeat's rows among them (3.2).
        for (const InputSpec *spec : n.type->inputsOf(n.inputs)) {
            if (spec->type.list || spec->type.takesList || n.declined.contains(spec->name) || spec->name == counted)
                continue;
            const QString id = spec->type.type.id.mid(spec->type.type.id.lastIndexOf(QLatin1Char('/')) + 1);
            request.inputs.append({spec->name, spec->label.isEmpty() ? spec->name : spec->label, id + QLatin1Char('s')});
            any = any || n.inputs.value(spec->name).isList();
        }
        if (!any)
            return std::nullopt;
        return planMapping(request);
    }

    // What the items of a mapped provider node would ask the provider for differently from the first (a model, a property), or empty:
    // the node is placed once, from the first item, and every item runs there.
    QString placementDiffers(const NodeRun &n, const MapPlan &plan) const {
        const Requirement first = n.providerKernel->requirement(*n.type, plan.calls.first().values);
        for (const MapCall &call : plan.calls) {
            const Requirement other = n.providerKernel->requirement(*n.type, call.values);
            if (other.capability != first.capability || other.model != first.model)
                return QStringLiteral("models");
            if (other.properties != first.properties || other.preferred != first.preferred)
                return QStringLiteral("model properties");
        }
        return {};
    }

    static QStringList outputNames(const NodeType &type) {
        QStringList names;
        for (const OutputSpec &spec : type.outputs)
            names << spec.name;
        return names;
    }

    // The node's outputs from its items', in item order (2.7). Warnings are the caller's.
    Result<Values> joinItems(const NodeRun &n) const {
        QList<Values> calls;
        for (const ItemRun &item : n.items)
            calls.append(item.outputs);
        return mergeOutputs(n.type->name, calls, outputNames(*n.type));
    }

    static QJsonObject joinShown(const NodeRun &n) {
        QMap<QString, QJsonArray> lists;
        for (const ItemRun &item : n.items)
            for (auto it = item.shown.begin(); it != item.shown.end(); ++it)
                lists[it.key()].append(it.value());
        QJsonObject shown;
        for (auto it = lists.begin(); it != lists.end(); ++it)
            shown.insert(it.key(), it.value());
        return shown;
    }

    // Keys every item, serves the ones the cache has and, when some are missing, readies the node to make them (spec 2.7, 9.2, 10.1).
    void prepareMapped(NodeRun &n, const KeyParts &parts, const QString &secretsKeyPart, const MapPlan &plan, const QJsonObject &keyInputs,
                       const std::optional<Errors> &hostGone) {
        const Values whole = n.inputs;
        n.mapped = true;
        n.mapOver = plan.over;
        n.mapCount = plan.count;
        n.items.clear();
        n.announced = false;
        n.ranItems = 0;
        n.cursor = -1;
        const QString counted = countInput(n);
        const QString seedInput = counted.isEmpty() ? QString() : n.type->input(counted)->countOf;
        QJsonArray keys;
        for (const MapCall &call : plan.calls) {
            ItemRun item;
            item.inputs = call.values;
            item.from = call.from;
            item.seed = call.seed;
            KeyParts itemParts = parts;
            itemParts.inputs = keyInputs;
            // The item's own seed: its key is the single node's at that seed (2.7).
            if (call.seed)
                itemParts.inputs.insert(seedInput, call.values.value(seedInput).identity());
            for (const QString &name : plan.over) {
                const InputSpec *spec = n.type->input(name);
                Value value = item.inputs.value(name);
                // A path in a list is read as a path written there is: placed, checked against the roots and keyed by its content.
                if (spec && isPathLiteral(*spec, value)) {
                    const Result<QString> located = normalisedPath(*spec, value.text(), m_options);
                    if (!located)
                        return fail(n, located.error());
                    value = Value(located.value());
                    if (spec->holdsInputFile() && m_options.roots) {
                        const Result<QString> readable = m_options.roots->checkRead(value.text(), spec->name);
                        if (!readable)
                            return fail(n, readable.error());
                        value = Value(readable.value());
                    }
                    item.inputs.insert(name, value);
                    const QJsonValue keyed = contentKey(*spec, value.text());
                    itemParts.inputs.insert(name, keyed.isUndefined() ? value.identity() : keyed);
                } else {
                    itemParts.inputs.insert(name, value.identity());
                }
            }
            // What else decides the item's answer is read from the item's own inputs.
            n.inputs = item.inputs;
            itemParts.extra = (n.providerKernel ? n.providerKernel->keyExtraFor(checkContext(n)) : n.kernel ? n.kernel->keyExtraFor(checkContext(n)) : QString()) + secretsKeyPart;
            n.inputs = whole;
            if (!parts.run.isEmpty())
                itemParts.run = parts.run + QLatin1Char('#') + QString::number(call.index); // not deterministic: the index is in the key (2.7)
            item.key = cacheKey(itemParts);
            keys.append(item.key);
            n.items.append(item);
        }
        n.key = canonicalHash(QJsonObject{{"items", keys}});

        n.toRun = 0;
        QList<int> kept; // the items whose cached result stays on the host that made it (engine/remote_data.h): that host is asked
        QList<QList<QJsonObject>> keptHandles;
        for (int i = 0; i < n.items.size(); ++i) {
            ItemRun &item = n.items[i];
            const std::optional<Values> cached = m_dry ? m_env.cache->peek(item.key, *m_env.hashes)
                                                       : m_env.cache->lookup(item.key, usedBy(n), *m_env.hashes);
            QList<QJsonObject> handles;
            if (cached)
                for (const Value &value : *cached)
                    remoteHandles(value, handles);
            if (cached && (handles.isEmpty() || m_dry)) {
                item.state = ItemState::Cached;
                item.outputs = *cached;
                item.shown = shownOf(n, item);
            } else if (cached && n.providerKernel && n.selection) { // asked below, with one question for every item
                item.outputs = *cached;
                kept.append(i);
                keptHandles.append(handles);
            } else {
                ++n.toRun;
            }
        }
        if (kept.isEmpty())
            return settleMapped(n, hostGone);
        QStringList blobs;
        QList<QPair<int, QStringList>> asked; // each item still to be checked and its blobs
        for (int k = 0; k < kept.size(); ++k) {
            const int index = kept.at(k);
            if (hostGone) {
                keptAgain(n, index, QStringLiteral("The result of %1 was kept on %2, which is not answering.").arg(n.path, n.selection->instance));
                continue;
            }
            QStringList itemBlobs;
            bool elsewhere = false;
            for (const QJsonObject &handle : keptHandles.at(k)) {
                const QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
                elsewhere = elsewhere || remote.value(QStringLiteral("engine")).toString() != n.selection->engine ||
                            remote.value(QStringLiteral("instance")).toString() != n.selection->instance;
                itemBlobs.append(remote.value(QStringLiteral("blob")).toString());
            }
            if (elsewhere) {
                keptAgain(n, index, QStringLiteral("The result of %1 was kept on another host (or another pod) than %2.").arg(n.path, n.selection->instance));
                continue;
            }
            blobs += itemBlobs;
            asked.append({index, itemBlobs});
        }
        if (asked.isEmpty())
            return settleMapped(n, hostGone);
        n.phase = Phase::Checking;
        const QPointer<Scheduler> self(this);
        const QString path = n.path;
        m_providers.at(n.instance).provider->keepBlobs(blobs, [self, path, asked, hostGone](const Result<QStringList> &missing) {
            if (!self)
                return;
            NodeRun &node = self->m_nodes[path];
            if (node.phase != Phase::Checking)
                return;
            node.phase = Phase::Waiting;
            if (self->m_cancel->load()) {
                self->skip(node, QStringLiteral("cancelled"));
                return self->advance();
            }
            for (const auto &[index, itemBlobs] : asked) {
                const bool gone = !missing || std::any_of(itemBlobs.cbegin(), itemBlobs.cend(), [&](const QString &blob) { return missing->contains(blob); });
                if (!gone) {
                    node.items[index].state = ItemState::Cached;
                    node.items[index].shown = self->shownOf(node, node.items.at(index));
                    continue;
                }
                const QString why = !missing ? QStringLiteral("Cannot ask %1 for the result of %2 it kept: %3").arg(node.selection->instance, path, missing.error().message)
                                             : QStringLiteral("%1 no longer has the result of %2 (it was removed to make room).").arg(node.selection->instance, path);
                self->keptAgain(node, index, why);
            }
            self->settleMapped(node, hostGone);
            self->advance();
        });
    }

    // Item `index` of mapped node `n` was kept on a host that no longer has it: it runs again, with the warning kept_result_missing.
    void keptAgain(NodeRun &n, int index, const QString &why) {
        Error warning = nodeError(QStringLiteral("kept_result_missing"), QStringLiteral("Item %1 of %2: %3").arg(index + 1).arg(n.items.size()).arg(why),
                                  QStringLiteral("The item runs again."));
        warning.severity = Error::Severity::Warning;
        warning.node = n.path;
        m_outcome.errors.append(warning);
        n.items[index].outputs.clear();
        ++n.toRun;
    }

    // Every item is keyed and the cache has been asked for each: the node is served whole, or readied to make the items it lacks.
    void settleMapped(NodeRun &n, const std::optional<Errors> &hostGone) {
        if (m_dry) { // how many items it has and how many of them would run: the time estimate's counts (#603)
            m_outcome.itemTotals.insert(n.path, int(n.items.size()));
            m_outcome.items.insert(n.path, n.toRun);
        }
        if (n.toRun > 0) {
            if (m_dry)
                return stale(n);
            return missed(n, hostGone);
        }
        // Every item is in the cache: the node's own record is made if it is not there (it is what Freeze and `fugue cache` name).
        const Result<Values> joined = joinItems(n);
        for (Error warning : joined.warnings()) { // the join's own, so a cached run says them as the first did
            warning.node = n.path;
            m_outcome.errors.append(warning);
        }
        Values outputs = joined.value();
        if (!m_dry && !m_env.cache->contains(n.key)) {
            const Result<QString> dir = m_folder->nodeDir(n.path);
            if (!dir)
                return fail(n, dir.error());
            const Result<Values> stored = m_env.cache->store(n.key, n.type->id, outputs, dir.value(), usedBy(n), *m_env.hashes, madeWith(n));
            if (!stored)
                return fail(n, stored.error());
            outputs = stored.value();
        }
        announceItems(n);
        hit(n, outputs, NodeState::Cached);
    }

    QJsonObject shownOf(const NodeRun &n, const ItemRun &item) const {
        return n.node && n.node->sink ? valuesJson(item.inputs) : QJsonObject();
    }

    QJsonObject itemEvent(const NodeRun &n, int index) const {
        const ItemRun &item = n.items.at(index);
        QJsonObject event{{"event", "node.item"},
                          {"node", n.path},
                          {"item", index},
                          {"items", int(n.items.size())},
                          {"outputs", valuesJson(item.outputs)},
                          {"cached", item.state == ItemState::Cached},
                          {"key", item.key}};
        if (item.state != ItemState::Cached)
            event.insert("seconds", item.seconds);
        return withCost(withShown(event, item.shown), item.cost);
    }

    // The items served from the cache are told first (9.4), once.
    void announceItems(NodeRun &n) {
        if (n.announced)
            return;
        n.announced = true;
        for (int i = 0; i < n.items.size(); ++i)
            if (n.items.at(i).state == ItemState::Cached)
                emitEvent(itemEvent(n, i));
    }

    // What a provider node needs, with the node's pin and the workflow's Run on applied: the part of choosing its host that does not depend on
    // who answers. Called by prepare for the real inputs and by linkReady for the ones a node would have once the jobs it reads end.
    struct Need {
        Requirement requirement;
        bool runOnStage = false;
    };

    // A pack's program is installed and trusted on this computer only (host-packs design, slice 7): a pack node pinned to an ssh host or a
    // pod (its own pin, its group's, the workflow's or --provider) is refused, never run here under a host's name. Run on stays advisory:
    // a pack node it names a host for runs on this computer, as before.
    Error packPinnedToHost(const NodeRun &n) const {
        if (n.node->provider.isEmpty() || n.type->packVersion.isEmpty() || TrustStore::isBuiltIn(TrustStore::packOf(n.type->id)))
            return {};
        for (const Candidate &candidate : m_candidates)
            if (candidate.instance.name == n.node->provider && (isPairedHelper(candidate.instance) || usesSshSession(candidate.instance)))
                return nodeError(QStringLiteral("pack_runs_here_only"),
                                 QStringLiteral("Node %1 is pinned to %2, but pack nodes run on this computer only.").arg(n.path, candidate.instance.name),
                                 QStringLiteral("Run it on this computer: remove the host pin from the node (Use host, --on or --provider)."));
        return {};
    }

    Need placementFor(NodeRun &n) {
        Need placed;
        Requirement &requirement = placed.requirement;
        requirement = n.providerKernel->requirement(*n.type, n.inputs);
        requirement.nodePin = n.node->provider;
        requirement.workflowPin.clear();
        // The workflow's "Run on" (#405): a helper's stage goes to the host it names, or stays on this computer. The node's own pin wins.
        placed.runOnStage = applyRunOn(requirement, n.node->runOn, m_candidates); // a target that cannot run the node leaves it on Automatic
        // A node that takes its model files in the job and whose files are not here can only run on a paired host (#395).
        QStringList missingHashes;
        if (!placed.runOnStage && requirement.model.isEmpty() && modelFilesElsewhere(n, missingHashes)) {
            requirement.modelsElsewhere = true;
            // The hosts whose model list has all of them take the node first (#735).
            requirement.hostsWithModel = HostModelCache::shared().hostsHavingAll(candidateInstances(), missingHashes);
        }
        return placed;
    }

    // --- linked jobs (#735 step 3, spec 8.7) ---
    //
    // A stage node whose inputs come from jobs queued or running on one paired host is sent to that host at once, naming those outputs
    // ({"job", "output"}), and the host's own queue runs it the moment the first ends: no stage file travels and no round trip of ours sits
    // between the stages. The node stays a node of its own: when what it reads is made it is prepared as always (key, cache, placement), and
    // its job is taken over only if the request built from the real inputs is the one that was sent; any difference runs it per stage.

    static constexpr int kMostLinked = 4; // linked jobs waiting on one host: it bounds the work thrown away when an early job is dropped

    int linkedOn(int instance) const {
        int count = 0;
        for (const NodeRun &n : m_nodes)
            if (n.link && n.instance == instance)
                ++count;
        return count;
    }

    // A node that is made item by item whose jobs go to its host: running, or sent early with a job for each item that reads one.
    static bool mappedLike(const NodeRun &d) { return d.mapped || (d.link && d.link->items > 0); }

    // The id a reader's early request is given for an item whose job is not on the host yet: its reader waits for the job (spec 8.7, "Lists").
    static QString notYet() { return QStringLiteral("?"); }

    // The early job of item `item` of `d` (sent before its inputs were made) that is still to be taken over, or null.
    static const EarlyJob *earlyOfItem(const NodeRun &d, int item) {
        if (d.link)
            for (const EarlyJob &early : d.link->jobs)
                if (early.item == item && !early.cancelled && !early.job.isEmpty())
                    return &early;
        return nullptr;
    }

    // The jobs a node of this run reads from, its provider's id of each, once it has them: one for a node, one for each item of a mapped node
    // (an empty id for an item that already ended: it is read as it is, and "?" for an item whose job is not on the host yet: its reader's
    // item waits). Nothing when a node could not be read yet: not running (or not sent early), a job already over, or no item with a job.
    QStringList producerJobs(const NodeRun &d) const {
        if (!d.providerKernel || !d.providerKernel->keepsOnHost() || !d.selection || d.instance < 0)
            return {};
        if (mappedLike(d)) { // item k's job is read by what reads item k (2.7, per item linked jobs)
            if (d.phase != Phase::Running && d.phase != Phase::Linked)
                return {};
            QStringList jobs;
            bool any = false;
            const int count = d.mapped ? int(d.items.size()) : d.link->items;
            for (int k = 0; k < count; ++k) {
                if (d.mapped && d.items.at(k).state != ItemState::Pending) {
                    jobs.append(QString());
                } else if (d.mapped && !d.items.at(k).job.isEmpty() && !(k == d.cursor && d.jobOver)) { // a job that is over or failed is not read
                    jobs.append(d.items.at(k).job);
                    any = true;
                } else if (const EarlyJob *early = earlyOfItem(d, k)) {
                    jobs.append(early->job);
                    any = true;
                } else {
                    jobs.append(notYet());
                }
            }
            return any ? jobs : QStringList();
        }
        if (d.phase == Phase::Running && !d.jobOver)
            return {d.job};
        if (d.phase == Phase::Linked && d.link && !d.link->jobs.isEmpty() && !d.link->jobs.first().cancelled && !d.link->jobs.first().job.isEmpty())
            return {d.link->jobs.first().job};
        return {};
    }

    // What `d`'s kernel will make, from its own inputs and a stand-in for its job's result (kept in d.predicted). A mapped node's is the list of
    // what its items will make, an item that has ended giving what it made.
    bool predict(NodeRun &d) {
        const QStringList jobs = producerJobs(d);
        const QString signature = jobs.join(QLatin1Char(','));
        if (jobs.isEmpty() || (d.predictedValid && d.predictedJob == signature))
            return !jobs.isEmpty();
        const auto made = [&](const QString &job, int item) -> Result<Values> {
            const NodeContext context = contextFor(d, item);
            JobResult standIn;
            for (const char *name : {"conditioning", "latent"})
                standIn.outputs.insert(QLatin1String(name), jobOutputFile(d.selection->instance, job, QLatin1String(name)));
            Result<Values> values = guarded<Values>([&] { return d.providerKernel->outputs(context, *d.selection, standIn); });
            if (values)
                for (Value &value : values.value())
                    value = stampedRemote(value, d.selection->engine);
            return values;
        };
        if (!mappedLike(d)) {
            const Result<Values> one = made(jobs.first(), -1);
            if (!one)
                return false;
            d.predicted = one.value();
        } else {
            QList<Values> calls;
            for (int k = 0; k < jobs.size(); ++k) {
                if (jobs.at(k).isEmpty()) { // ended: what it made
                    calls.append(d.items.at(k).outputs);
                    continue;
                }
                const Result<Values> one = made(jobs.at(k), k);
                if (!one)
                    return false;
                calls.append(one.value());
            }
            const Result<Values> joined = mergeOutputs(d.type->name, calls, outputNames(*d.type));
            if (!joined)
                return false;
            d.predicted = joined.value();
        }
        d.predictedValid = true;
        d.predictedJob = signature;
        return true;
    }

    // Sends the nodes that can go before what they read has ended, and the items of a mapped node sent early as the jobs they read come.
    void linkReady() {
        if (m_dry || m_cancel->load())
            return;
        for (const QString &path : std::as_const(m_order))
            if (NodeRun &c = m_nodes[path]; (c.phase == Phase::Waiting && !c.linkTried) || (c.phase == Phase::Linked && c.link && c.link->items > 0))
                tryLink(c);
    }

    // The jobs a value names (an output of a job queued on the host, engine/remote_data.h), a list item by item.
    static void jobsNamed(const Value &value, QStringList &out) {
        if (value.isList()) {
            for (const Value &item : value.items())
                jobsNamed(item, out);
            return;
        }
        if (const QJsonObject handle = value.json().toObject(); value.kind() == Value::Kind::Json && isJobOutput(handle)) {
            const QString job = handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("job")).toString();
            if (!out.contains(job))
                out.append(job);
        }
    }

    // Sends `c` early, or, for a mapped node already sent, the items whose jobs it reads have been sent since: a mapped producer sends its
    // items one at a time, so item k of its reader goes to the host when item k's job has (spec 8.7, "Lists").
    void tryLink(NodeRun &c) {
        if (!c.providerKernel || !c.providerKernel->linkable() || !c.demanded || !c.type || c.remade || !c.lazyOf.isEmpty() ||
            !c.node->lazyDropped.isEmpty() || !c.node->frozen.isEmpty() || !brokenUpstream(c).isEmpty())
            return;
        const bool extend = c.phase == Phase::Linked;
        // Every node it reads has ended, or is a job on one host whose output its kernel can predict; at least one is a job still to end.
        QList<NodeRun *> producers;
        int instance = -1;
        QString seen;
        for (const QString &dep : std::as_const(c.dependencies)) {
            NodeRun &d = m_nodes[dep];
            if (d.phase == Phase::Finished) {
                if (d.state == NodeState::Error || d.state == NodeState::Skipped)
                    return;
                continue;
            }
            const QStringList jobs = producerJobs(d);
            if (jobs.isEmpty() || (instance >= 0 && d.instance != instance))
                return;
            seen += dep + QLatin1Char(':') + jobs.join(QLatin1Char(',')) + QLatin1Char(';');
            instance = d.instance;
            producers.append(&d);
        }
        if (extend) {
            if (seen == c.link->seen) // no job of what it reads came since
                return;
            instance = c.link->instance;
        }
        if (producers.isEmpty() || instance < 0 || m_providers.at(instance).instance.address.isEmpty() || !m_providers.at(instance).provider)
            return;
        const Candidate &candidate = m_candidates.at(instance);
        if (!candidate.description.ok() || candidate.description->sharesFilesystem)
            return;
        // Both ends are one engine build, and the host takes a job's output as an input (spec 8.7): else the stages run one at a time, as before.
        if (const QString why = candidate.description->linkedJobsOffReason(candidate.instance.name); !why.isEmpty()) {
            if (!m_linkWarned.contains(instance)) {
                m_linkWarned.insert(instance);
                Error warning = nodeError(QStringLiteral("linked_jobs_off"), QStringLiteral("%1: its stages run one at a time.").arg(why),
                                          candidate.description->pod ? QStringLiteral("The pod's image is older than this Fugue: rebuild the image, or start a new pod.")
                                                                     : helperUpdateHint(candidate.instance));
                warning.severity = Error::Severity::Warning;
                m_outcome.errors.append(warning);
            }
            return;
        }
        // Counted for the node, not for each of its items: a node is dropped as a whole (spec 8.7). A mapped node may so put one early job per
        // item on the host, at most 256 (kMaxMappedItems).
        if (!extend && linkedOn(instance) >= kMostLinked)
            return;
        for (NodeRun *d : std::as_const(producers))
            if (!predict(*d))
                return;
        // The inputs it will have: what it reads that has ended, and the prediction of what has not. The seeds drawn stay for the real ones.
        const QJsonObject keptAuto = c.autoValues;
        const ResolvedInputs resolved = resolveInputs(c);
        c.fixedAuto = c.autoValues;
        c.autoValues = keptAuto;
        if (resolved.problem || !resolved.skipReason.isEmpty() || resolved.unknown)
            return;
        // A node that lists or a Count make run once per item is sent early item by item (2.7); a node that is not mapped reads no list.
        MapPlan plan;
        if (const std::optional<Result<MapPlan>> planned = planMap(c); planned) {
            if (!planned->ok())
                return;
            plan = planned->value();
        }
        const bool mapped = plan.mapped();
        if (extend && (!mapped || int(plan.calls.size()) != c.link->items))
            return;
        if (mapped && !placementDiffers(c, plan).isEmpty())
            return;
        if (!mapped)
            for (const NodeRun *d : std::as_const(producers))
                if (mappedLike(*d))
                    return;
        // Which producer (an item of a mapped one) made each job a request will name.
        QHash<QString, QString> owner;
        for (const NodeRun *d : std::as_const(producers)) {
            const QStringList jobs = producerJobs(*d);
            for (int k = 0; k < jobs.size(); ++k)
                if (!jobs.at(k).isEmpty() && jobs.at(k) != notYet())
                    owner.insert(jobs.at(k), mappedLike(*d) ? d->path + QLatin1Char('#') + QString::number(k) : d->path);
        }
        // The early job of an item (or of the node): what it reads that is a job. Nothing yet when it reads a job not on the host yet, and
        // never when it names a job no producer made (known: false).
        const auto early = [&](const Values &values, int item) {
            QStringList named;
            for (const Value &value : values)
                jobsNamed(value, named);
            EarlyJob job;
            job.item = item;
            bool waiting = false;
            for (const QString &id : std::as_const(named)) {
                if (id == notYet())
                    waiting = true;
                else if (owner.contains(id))
                    job.reads.insert(owner.value(id), id);
                else
                    return std::tuple(job, false, false);
            }
            return std::tuple(job, true, waiting);
        };
        const Values whole = c.inputs;
        if (mapped)
            c.inputs = plan.calls.first().values; // the node is placed once, from its first item
        const Need placed = placementFor(c);
        c.inputs = whole;
        const Result<Selection> selection = selectProvider(m_candidates, placed.requirement);
        if (!selection || selection->instance != m_providers.at(instance).instance.name || selection->sharesFilesystem ||
            selection->engine != m_nodes[producers.first()->path].selection->engine)
            return;
        if (placementOf(m_providers.at(instance).instance) == Placement::OffMachine && !m_options.remoteAllowed.contains(selection->instance))
            return;
        QList<EarlyJob> added;
        if (!mapped) {
            const auto [job, known, waiting] = early(c.inputs, -1);
            if (!known || waiting || job.reads.isEmpty())
                return;
            added.append(job);
        } else {
            // An item that reads no job (it reads what has ended) is sent when it comes to run, as any item.
            for (int k = 0; k < plan.calls.size(); ++k) {
                if (extend && std::any_of(c.link->jobs.cbegin(), c.link->jobs.cend(), [k](const EarlyJob &job) { return job.item == k; }))
                    continue;
                const auto [job, known, waiting] = early(plan.calls.at(k).values, k);
                if (!known)
                    return;
                if (!waiting && !job.reads.isEmpty())
                    added.append(job);
            }
        }
        if (extend) {
            c.link->seen = seen;
            if (added.isEmpty())
                return;
        } else if (added.isEmpty()) {
            return;
        }
        if (!extend) {
            const Result<QString> dir = m_folder->nodeDir(c.path);
            if (!dir)
                return;
            c.workDir = dir.value();
            c.linkTried = true;
            c.selection = selection.value();
            c.instance = instance;
            Link link;
            link.token = ++m_linkToken;
            link.instance = instance;
            link.selection = *c.selection;
            link.items = mapped ? int(plan.calls.size()) : 0;
            link.seen = seen;
            for (const NodeRun *d : std::as_const(producers))
                link.producers.append(d->path);
            c.link = link;
            c.sentEarly = true;
            c.phase = Phase::Linked;
            c.holdsInstance = true;
            ++m_busy[instance];
        }
        for (const NodeRun *d : std::as_const(producers))
            if (!c.link->producers.contains(d->path))
                c.link->producers.append(d->path);
        if (mapped) { // what an item's context reads (its inputs, its folder); the real items are made when the node is prepared
            c.items.clear();
            for (const MapCall &call : plan.calls) {
                ItemRun item;
                item.inputs = call.values;
                item.from = call.from;
                item.seed = call.seed;
                c.items.append(item);
            }
        }
        QList<int> indices;
        QList<NodeContext> contexts;
        for (const EarlyJob &job : std::as_const(added)) {
            indices.append(int(c.link->jobs.size()));
            c.link->jobs.append(job);
            contexts.append(contextFor(c, job.item));
        }
        const auto kernel = c.providerKernel;
        const Selection chosen = *c.selection;
        const QString path = c.path;
        const int token = c.link->token;
        m_pool.start([this, kernel, contexts, chosen, path, token, indices] {
            QList<Result<JobRequest>> requests;
            for (const NodeContext &context : contexts)
                requests.append(guarded<JobRequest>([&] { return kernel->request(context, chosen); }));
            later([this, path, token, indices, requests] { linkBuilt(path, token, indices, requests); });
        });
    }

    // The model context the jobs of `d` are sent with, once known: its running jobs', else those it was sent early with.
    static std::optional<QJsonValue> contextOf(const NodeRun &d) {
        if (d.contextKnown)
            return d.context;
        if (d.link)
            for (const EarlyJob &early : d.link->jobs)
                if (early.built)
                    return early.request.params.value(QStringLiteral("context"));
        return std::nullopt;
    }

    bool linkIs(const NodeRun &n, int token) const { return n.phase == Phase::Linked && n.link && n.link->token == token; }

    void linkBuilt(const QString &path, int token, const QList<int> &indices, const QList<Result<JobRequest>> &made) {
        NodeRun &n = m_nodes[path];
        if (!linkIs(n, token))
            return;
        // Whatever stops it from going early (a request that needs the real files, an error) just runs the node per stage later.
        if (m_cancel->load() || made.size() != indices.size())
            return dropLink(n);
        for (int i = 0; i < made.size(); ++i) {
            EarlyJob &early = n.link->jobs[indices.at(i)];
            if (!made.at(i) || made.at(i)->capability.isEmpty())
                return dropLink(n);
            if (const std::shared_ptr<HostAddon> addon = addonFor(n.instance, made.at(i)->capability); addon && addon->gate() != HostAddon::Gate::Ready) {
                // Only a job that addonAllows would hold back is sent per stage (after the wait for the host's add-on, in submit): not one on the
                // processor, and not a device `auto` job on an unusable add-on (the helper falls back to the processor).
                const QString device = made.at(i)->params.value(QStringLiteral("device")).toString();
                const bool gated = device != QLatin1String("cpu") && !(addon->gate() == HostAddon::Gate::Unusable && device != QLatin1String("cuda"));
                if (gated)
                    return dropLink(n);
            }
            JobRequest request = made.at(i).value();
            request.outputDir = early.item >= 0 ? itemDir(n, early.item) : n.workDir;
            if (!QDir().mkpath(request.outputDir)) // its result is written here as soon as the job ends
                return dropLink(n);
            request.keepOutputs = keepsOutputs(n);
            // The jobs the request names are the ones the node is taken to read from (readsHold): what it names that no producer was linked to,
            // or a producer's job it does not name, cannot be vouched for.
            QSet<QString> named;
            for (auto it = request.inputs.begin(); it != request.inputs.end(); ++it)
                for (const QJsonValue &item : it.value().isArray() ? it.value().toArray() : QJsonArray{it.value()})
                    if (const QString job = item.toObject().value(QStringLiteral("job")).toString(); !job.isEmpty())
                        named.insert(job);
            QHash<QString, QString> reads;
            QSet<QString> known;
            for (auto it = early.reads.cbegin(); it != early.reads.cend(); ++it) {
                known.insert(it.value());
                if (named.contains(it.value()))
                    reads.insert(it.key(), it.value());
            }
            if (!QSet<QString>(named).subtract(known).isEmpty())
                return dropLink(n);
            // Reader and producer items on one host interleave in its queue; with another model context in each, the helper swaps contexts
            // about twice per item (spec 8.7): such a reader runs per stage, after the producer's items.
            for (auto it = reads.cbegin(); it != reads.cend(); ++it) {
                const qsizetype cut = it.key().indexOf(QLatin1Char('#'));
                if (cut < 0)
                    continue;
                if (const NodeRun &producer = *m_nodes.constFind(it.key().left(cut)); contextOf(producer).has_value() && *contextOf(producer) != request.params.value(QStringLiteral("context")))
                    return dropLink(n);
            }
            early.reads = reads;
            early.request = request;
            early.built = true;
        }
        sendNext(path, token);
    }

    // The early jobs built and not sent go to the host one after another, so that its queue holds them in item order.
    void sendNext(const QString &path, int token) {
        NodeRun &n = m_nodes[path];
        if (!linkIs(n, token) || n.link->sending)
            return;
        for (int i = 0; i < n.link->jobs.size(); ++i) {
            const EarlyJob &early = n.link->jobs.at(i);
            if (!early.job.isEmpty() || early.cancelled)
                continue;
            if (!early.built)
                break; // an earlier item is still being built: its linkBuilt sends on, in item order
            n.link->sending = true;
            const QPointer<Scheduler> self(this);
            const int instance = n.link->instance;
            m_providers.at(instance).provider->submit(early.request, [self, path, token, instance, i](const Result<QString> &job) {
                if (self)
                    self->linkSubmitted(path, token, instance, i, job);
            });
            return;
        }
        later([this] { advance(); });
    }

    void linkSubmitted(const QString &path, int token, int instance, int index, const Result<QString> &job) {
        NodeRun &n = m_nodes[path];
        if (!job) {
            if (linkIs(n, token))
                dropLink(n);
            return;
        }
        if (!linkIs(n, token) || m_cancel->load() || index >= n.link->jobs.size()) { // dropped meanwhile: its job goes too
            m_providers.at(instance).provider->cancel(job.value(), [](const Result<QString> &) {});
            m_early.remove(jobId(instance, job.value()));
            m_forgotten.insert(jobId(instance, job.value()));
            return;
        }
        n.link->jobs[index].job = job.value();
        n.link->sending = false;
        later([this] { advance(); }); // a node that reads this one can be sent now
        sendNext(path, token);
    }

    // What a linked node waits for before it is prepared: everything it reads has ended, and its jobs are not still sending their files (the
    // request built then writes the same files again, which an upload of them must not meet half written).
    bool adoptable(NodeRun &n) {
        for (const QString &dep : std::as_const(n.dependencies))
            if (m_nodes[dep].phase != Phase::Finished)
                return false;
        if (n.link->jobs.isEmpty() || std::any_of(n.link->jobs.cbegin(), n.link->jobs.cend(), [](const EarlyJob &early) { return !early.built; }))
            return false;
        if (n.link->sending) // still going to the host
            return false;
        for (const EarlyJob &early : std::as_const(n.link->jobs)) {
            if (early.job.isEmpty()) { // never sent: run it per stage
                dropLink(n);
                break;
            }
            if (m_early.value(jobId(n.link->instance, early.job)).stage == QLatin1String("uploading"))
                return false;
        }
        return n.phase == Phase::Linked;
    }

    // An early job that is not wanted: cancelled on its host, and its status forgotten.
    void dropEarly(const Link &link, const EarlyJob &early) {
        if (early.job.isEmpty())
            return;
        if (!early.cancelled)
            m_providers.at(link.instance).provider->cancel(early.job, [](const Result<QString> &) {});
        m_early.remove(jobId(link.instance, early.job));
        m_forgotten.insert(jobId(link.instance, early.job));
    }

    // The linked jobs are not wanted: cancelled on their host, the host it held released. The node goes on as any node, per stage.
    void dropLink(NodeRun &n, bool keepHost = false) {
        if (!n.link)
            return;
        const Link link = *n.link;
        n.link.reset();
        n.sentEarly = false; // its jobs are not wanted: it runs per stage, timed from its own start
        n.predictedValid = false; // it named the early jobs
        for (const EarlyJob &early : link.jobs)
            dropEarly(link, early);
        if (!keepHost && n.holdsInstance) {
            --m_busy[link.instance];
            n.holdsInstance = false;
        }
        if (n.phase == Phase::Linked) {
            n.phase = Phase::Waiting;
            if (!n.mapped)
                n.items.clear(); // the items it was planned with
        }
        later([this] { advance(); });
    }

    // `n` is about to run again (an out-of-memory retry, a kept file made again): what it predicted names a job that will not make its result, and
    // the nodes sent early to read that job cannot be taken over.
    void producerRunsAgain(NodeRun &n) {
        n.predictedValid = false;
        dropLinksReading(n.path);
    }

    // A node sent early that the jobs it read have changed under (one of them is made again): its early job read the old ones.
    void dropLinksReading(const QString &producer) {
        for (NodeRun &n : m_nodes)
            if (n.link && n.link->producers.contains(producer) && n.phase != Phase::Running)
                dropLink(n);
    }

    // The early job did not end badly on its own (the provider refused it, or it was cancelled): then the node runs per stage.
    bool earlyJobLives(const NodeRun &n, const EarlyJob &early) const {
        const QString state = m_early.value(jobId(n.link->instance, early.job)).state;
        return state != QLatin1String("error") && state != QLatin1String("cancelled");
    }

    // Each node the early job reads from made its result by the very job that the early job names: a producer that ran again, or was
    // served from the cache, or whose own early job was dropped, leaves the early job reading a file that is not its input. An item of a
    // mapped producer is checked on its own.
    bool readsHold(const EarlyJob &early, const Values &real) const {
        QList<QJsonValue> read; // what the node really reads, by identity
        std::function<void(const Value &)> collect = [&](const Value &value) {
            if (value.isList())
                for (const Value &item : value.items())
                    collect(item);
            else
                read.append(value.identity());
        };
        for (const Value &value : real)
            collect(value);
        for (auto it = early.reads.cbegin(); it != early.reads.cend(); ++it) {
            const qsizetype cut = it.key().indexOf(QLatin1Char('#'));
            const NodeRun &producer = *m_nodes.constFind(cut < 0 ? it.key() : it.key().left(cut));
            if (producer.phase != Phase::Finished || producer.state == NodeState::Error || producer.state == NodeState::Skipped ||
                producer.outputs.isEmpty())
                return false;
            const int item = cut < 0 ? -1 : it.key().mid(cut + 1).toInt();
            if (cut < 0 ? producer.job != it.value() : producer.items.value(item).job != it.value())
                return false;
            if (cut >= 0 && producer.items.value(item).state != ItemState::Done)
                return false;
            // The file the node really reads is what that very job made, not another item's of the same node.
            QList<Value> made;
            for (const Value &value : cut < 0 ? producer.outputs : producer.items.value(item).outputs)
                made.append(value.isList() ? value.items() : QList<Value>{value});
            const bool found = std::any_of(made.cbegin(), made.cend(), [&](const Value &value) { return read.contains(value.identity()); });
            if (!found)
                return false;
        }
        return true;
    }

    // Whether the request built from the real inputs is the one sent early: the same job, the same options and model, the same other inputs;
    // an input that was the output of a job is now the stage file itself (a blob kept on the host, or a file here), whichever it is.
    static bool sameRequest(const JobRequest &early, const JobRequest &real) {
        if (early.capability != real.capability || early.model != real.model || early.params != real.params || early.outputDir != real.outputDir ||
            early.keepOutputs != real.keepOutputs || early.progressFrom != real.progressFrom || early.progressSpan != real.progressSpan ||
            early.inputs.keys() != real.inputs.keys())
            return false;
        const auto isJob = [](const QJsonValue &value) { return value.toObject().contains(QStringLiteral("job")); };
        const auto isFile = [](const QJsonValue &value) {
            const QJsonObject object = value.toObject();
            return object.contains(QStringLiteral("blob")) || object.contains(QStringLiteral("path"));
        };
        for (auto it = early.inputs.begin(); it != early.inputs.end(); ++it) {
            const QJsonValue other = real.inputs.value(it.key());
            if (it.value().isArray() || other.isArray()) {
                const QJsonArray a = it.value().toArray(), b = other.toArray();
                if (a.size() != b.size())
                    return false;
                for (int i = 0; i < a.size(); ++i)
                    if (isJob(a.at(i)) ? !isFile(b.at(i)) : a.at(i) != b.at(i))
                        return false;
            } else if (isJob(it.value()) ? !isFile(other) : it.value() != other) {
                return false;
            }
        }
        return true;
    }

    // The result the node is frozen to, when the cache has it whole and it is one of this node's type; changes nothing. A key that is no
    // key (a hand-written `frozen`) names nothing of the store.
    std::optional<Values> frozenResult(const NodeRun &n) const {
        if (!n.frozenLost.isEmpty() || !frozenIsThere(n.node->frozen, n.node->type, *m_env.cache))
            return std::nullopt;
        return m_env.cache->peek(n.node->frozen, *m_env.hashes);
    }

    // A real run takes hold of what it serves, so a hand-written or received `frozen` is kept from its first run on (10.4).
    void serveFrozen(NodeRun &n, const Values &frozen) {
        n.key = n.node->frozen;
        if (!m_dry) {
            m_env.cache->lookup(n.key, usedBy(n), *m_env.hashes); // used now
            if (m_holder)
                m_env.cache->hold(n.key, *m_holder);
        }
        hit(n, frozen, NodeState::Frozen);
    }

    // A frozen result with files that stay on a paired host is served only while that host has them, as a cached one is (checkKept). The
    // node is not placed: the host is the one its files name.
    void checkFrozen(NodeRun &n, const Values &frozen, const QList<QJsonObject> &kept) {
        const QJsonObject first = kept.first().value(QStringLiteral("remote")).toObject();
        const QString name = first.value(QStringLiteral("instance")).toString();
        int instance = -1;
        for (int i = 0; i < m_providers.size(); ++i)
            if (m_providers.at(i).instance.name == name)
                instance = i;
        const auto lost = [this, name](NodeRun &node, const QString &why) {
            node.frozenLost = QStringLiteral("The frozen result of node %1 was kept on %2, %3.").arg(node.path, name, why);
            prepare(node);
        };
        if (instance < 0 || !m_candidates.at(instance).description.ok())
            return lost(n, QStringLiteral("which is not answering"));
        QStringList blobs;
        for (const QJsonObject &handle : kept) {
            const QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
            if (remote.value(QStringLiteral("instance")).toString() != name ||
                remote.value(QStringLiteral("engine")).toString() != m_candidates.at(instance).description->engine)
                return lost(n, QStringLiteral("which is another host now"));
            blobs.append(remote.value(QStringLiteral("blob")).toString());
        }
        n.phase = Phase::Checking;
        const QPointer<Scheduler> self(this);
        m_providers.at(instance).provider->keepBlobs(blobs, [self, path = n.path, frozen, lost](const Result<QStringList> &missing) {
            if (!self)
                return;
            NodeRun &node = self->m_nodes[path];
            if (node.phase != Phase::Checking)
                return;
            node.phase = Phase::Waiting;
            if (self->m_cancel->load())
                self->skip(node, QStringLiteral("cancelled"));
            else if (!missing || !missing->isEmpty())
                lost(node, !missing ? QStringLiteral("which is not answering") : QStringLiteral("which no longer has it"));
            else
                self->serveFrozen(node, frozen);
            self->advance();
        });
    }

    // A cached result whose stage files stay on the host that made them (engine/remote_data.h) is used only while that host is the same
    // (the engine id of this node's selection) and still has every one; the host is asked (blob_keep, which leases them again for the
    // next stage). Else the node runs again, with a warning that says why.
    void checkKept(NodeRun &n, const Values &cached, const QList<QJsonObject> &kept, const std::optional<Errors> &hostGone) {
        const auto again = [this](NodeRun &node, const QString &why, const std::optional<Errors> &gone) {
            Error warning = nodeError(QStringLiteral("kept_result_missing"), why, QStringLiteral("The node runs again."));
            warning.severity = Error::Severity::Warning;
            warning.node = node.path;
            m_outcome.errors.append(warning);
            missed(node, gone);
        };
        if (hostGone) // a host that does not answer cannot hand over what it kept
            return again(n, QStringLiteral("The result of %1 was kept on %2, which is not answering.").arg(n.path, n.selection->instance), hostGone);
        QStringList blobs;
        for (const QJsonObject &handle : kept) {
            const QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
            if (remote.value(QStringLiteral("engine")).toString() != n.selection->engine ||
                remote.value(QStringLiteral("instance")).toString() != n.selection->instance)
                return again(n, QStringLiteral("The result of %1 was kept on another host (or another pod) than %2.").arg(n.path, n.selection->instance), hostGone);
            blobs.append(remote.value(QStringLiteral("blob")).toString());
        }
        n.phase = Phase::Checking;
        const QPointer<Scheduler> self(this);
        const QString path = n.path;
        m_providers.at(n.instance).provider->keepBlobs(blobs, [self, path, cached, again](const Result<QStringList> &missing) {
            if (!self)
                return;
            NodeRun &node = self->m_nodes[path];
            if (node.phase != Phase::Checking)
                return;
            node.phase = Phase::Waiting;
            if (self->m_cancel->load())
                self->skip(node, QStringLiteral("cancelled"));
            else if (!missing)
                again(node, QStringLiteral("Cannot ask %1 for the result of %2 it kept: %3").arg(node.selection->instance, path, missing.error().message), std::nullopt);
            else if (!missing->isEmpty())
                again(node, QStringLiteral("%1 no longer has the result of %2 (it was removed to make room).").arg(node.selection->instance, path), std::nullopt);
            else
                self->hit(node, cached, NodeState::Cached);
            self->advance();
        });
    }

    // The last line of a run in the lane of one instance (RunOptions::onlyInstance): the error of a node that is about to run where the
    // run may not go, else nothing. A node never falls back to this computer's GPU from such a lane.
    std::optional<Error> outsideLane(const NodeRun &n) const {
        if (m_options.onlyInstance.isEmpty() || !n.type)
            return std::nullopt;
        QString why;
        if (n.providerKernel) {
            if (n.selection && n.selection->instance != m_options.onlyInstance)
                why = QStringLiteral("Node %1 would run on %2").arg(n.path, n.selection->instance);
        } else {
            const QJsonValue gpu = n.type->needs.value("gpu");
            if (gpu.isObject() || (gpu.isBool() && gpu.toBool()))
                why = QStringLiteral("Node %1 would use this computer's GPU").arg(n.path);
        }
        if (why.isEmpty())
            return std::nullopt;
        Error error = nodeError(QStringLiteral("placed_elsewhere"), QStringLiteral("%1, but this run goes only on %2.").arg(why, m_options.onlyInstance),
                                QStringLiteral("Start the run again: where its nodes go is decided when it is queued, and the providers have changed since (%1 is the one it was queued for).")
                                    .arg(m_options.onlyInstance));
        error.node = n.path;
        return error;
    }

    // No cached result serves the node: it is placed to run.
    void missed(NodeRun &n, const std::optional<Errors> &hostGone) {
        if (hostGone)
            return giveUp(n, *hostGone);
        if (m_dry)
            return stale(n);
        if (const std::optional<Error> outside = outsideLane(n))
            return fail(n, *outside);
        // Nothing is sent to an off-machine service the person has not allowed (8.2, #404). A cached result sends nothing, so
        // this comes after the cache; the window and `fugue run` ask before the run, which makes this the last line.
        if (n.selection && n.instance >= 0 && placementOf(m_providers.at(n.instance).instance) == Placement::OffMachine &&
            !m_options.remoteAllowed.contains(n.selection->instance)) {
            const ProviderInstance &instance = m_providers.at(n.instance).instance;
            Error error = consentNeededError({RemoteUse{instance.name, hostOf(instance), consentFingerprint(instance), sendsOf(*n.type, *n.node), {n.path}}});
            error.node = n.path;
            return fail(n, error);
        }
        // The month's budget of the service (#403 part 4): the last line, after the cache and the consent. The job's estimate is held against it under
        // the ledger's lock, so two runs of two processes cannot both pass a budget that has room for one. The window and `fugue run` check before.
        if (const std::optional<Error> over = reserveBudget(n))
            return fail(n, *over);
        n.phase = Phase::Ready;
    }

    // What the node would send, worked out from the values it has now (costOfNodeItem): the items that would run, each by itself, in `units` (an
    // item with no figure holds nothing and says so in `unpriced`; one that would not run is not a unit's). A node that is not mapped is one unit.
    struct NodeFigure {
        NanoUsd nano = 0;
        bool unpriced = false;
        bool atLeast = false;
        QList<std::optional<NanoUsd>> units;
    };
    NodeFigure figureOf(const NodeRun &n) const {
        NodeFigure figure;
        const auto add = [&](const Values &inputs) -> std::optional<NanoUsd> {
            const JobCost job = costOfNodeItem(n.selection->model, *n.type, inputs);
            if (!job.nano) {
                figure.unpriced = true;
                return NanoUsd(0);
            }
            figure.atLeast = figure.atLeast || job.inputsUnpriced;
            figure.nano = *job.nano > std::numeric_limits<NanoUsd>::max() - figure.nano ? std::numeric_limits<NanoUsd>::max() : figure.nano + *job.nano;
            return *job.nano;
        };
        if (!n.mapped) {
            figure.units.append(add(n.inputs));
            return figure;
        }
        for (const ItemRun &item : n.items)
            figure.units.append(item.state == ItemState::Pending ? add(item.inputs) : std::nullopt);
        return figure;
    }

    SpendLedger spendLedger() const { return SpendLedger(m_options.spendPath.isEmpty() ? SpendLedger::defaultPath() : m_options.spendPath, m_env.clock); }

    // Takes the part of the instance's monthly budget the node's jobs will use: nothing for a node that bills nothing here. An error when the
    // budget has no room (budget_exceeded), when a job's price is not known and a budget is set (budget_unpriced), or when the ledger cannot be
    // used while one is set; `RunOptions::overBudget` and `unpricedBudget` (the person said yes, for this run, to each kind) let a service past.
    // A node of a service with no budget is held too (never refused), so what a budget set later counts is what was spent.
    std::optional<Error> reserveBudget(NodeRun &n) {
        if (!n.selection || n.instance < 0 || !n.providerKernel || !bills(n))
            return std::nullopt;
        const ProviderInstance &instance = m_providers.at(n.instance).instance;
        const std::optional<NanoUsd> budget = monthlyBudget(instance);
        const bool overAllowed = m_options.overBudget.contains(instance.name);
        const NodeFigure figure = figureOf(n);
        if (budget && figure.unpriced && !m_options.unpricedBudget.contains(instance.name))
            return budgetUnpricedError(instance.name, *budget, {n.path});
        settlePending(); // a settle that did not go through earlier is tried again at the next transaction
        SpendLedger ledger = spendLedger();
        const Result<SpendLedger::Reserved> reserved = ledger.reserve(instance.name, figure.nano, budget, overAllowed, m_folder ? m_folder->id() : QString());
        if (!reserved) {
            if (!budget || overAllowed)
                return std::nullopt; // nothing to keep to: the job goes untracked
            Error error = reserved.errors().first();
            error.message = QStringLiteral("%1 has a monthly budget, and the ledger that keeps it cannot be used: %2").arg(instance.name, error.message);
            return error;
        }
        if (!reserved->granted) {
            BudgetFigure over;
            over.instance = instance.name;
            over.budget = *budget;
            over.spend = reserved->now;
            over.estimate = figure.nano;
            over.nodes = 1;
            over.atLeast = figure.atLeast;
            over.unpriced = figure.unpriced;
            return budgetExceededError(over, n.path);
        }
        NodeRun::BudgetHold hold;
        hold.token = reserved->token;
        if (n.mapped)
            for (int i = 0; i < figure.units.size(); ++i)
                hold.units.append({figure.units.at(i), n.items.at(i).cost});
        else
            hold.units.append({figure.units.first(), n.cost});
        n.budget = hold;
        return std::nullopt;
    }

    // The node has ended (or the run was dropped): its reservation becomes what its jobs cost. Nothing sent releases it; a priced job keeps
    // its record's figure; a job whose cost nobody knows (it failed or was cancelled after it was sent, or its model has no price) keeps the
    // reservation, if that is more, so a budget is never held back by guessing low. Each item of a mapped node is its own job: one that failed
    // keeps its own estimate, and the items that were never sent give theirs back. A job handed to the provider whose reply has not come
    // (`submitting`, a run closed at that moment) was sent as far as anyone can say.
    void settleBudget(NodeRun &n) {
        if (!n.budget)
            return;
        const NodeRun::BudgetHold hold = *n.budget;
        n.budget.reset();
        const bool open = n.costOpen || n.submitting;
        NanoUsd keep = 0;
        int unknown = 0;
        for (int i = 0; i < hold.units.size(); ++i) {
            const NodeRun::BudgetHold::Unit &unit = hold.units.at(i);
            if (!unit.nano)
                continue;
            const CostRecord &now = n.mapped ? n.items.at(i).cost : n.cost;
            const bool inFlight = open && (!n.mapped || i == n.cursor);
            const bool sent = inFlight || now.priced + now.unpriced > unit.before.priced + unit.before.unpriced;
            if (!sent)
                continue;
            const NanoUsd recorded = std::max<NanoUsd>(0, now.nano - unit.before.nano);
            if (inFlight || now.unpriced > unit.before.unpriced) {
                keep += std::max(recorded, *unit.nano);
                ++unknown;
            } else {
                keep += recorded;
            }
        }
        m_pendingSettles.append({hold.token, keep, unknown});
        settlePending();
    }

    // Gives the ledger the settles it has not taken yet, oldest first, stopping at the first it cannot (the lock not had in time, a file that does
    // not read): those wait for the next transaction and for the end of the run, so a hold is not left standing for the whole session.
    void settlePending() {
        if (m_pendingSettles.isEmpty())
            return;
        SpendLedger ledger = spendLedger();
        while (!m_pendingSettles.isEmpty()) {
            const PendingSettle &next = m_pendingSettles.first();
            if (!ledger.settle(next.token, next.keep, next.unknown))
                break;
            m_pendingSettles.removeFirst();
        }
    }

    // The paired host is gone and the cache has nothing for the node: its error, as a run reports it, or as a warning under validate.
    void giveUp(NodeRun &n, const Errors &errors) {
        if (!m_dry)
            return fail(n, errors.first());
        for (Error warning : errors) {
            warning.severity = Error::Severity::Warning;
            warning.node = n.path;
            m_outcome.errors.append(warning);
        }
        m_outcome.unplaced.insert(n.path); // the host is gone and no cached result stands in: a placed node's run is refused
        stale(n);
    }

    // Selection again with a paired helper that does not answer taken for what it last said (rememberedPairedHelper), accepted only
    // when that picks a paired helper: the engine id and the model it would have used, to ask the cache for a result it made.
    Result<Selection> selectFromMemory(const Requirement &requirement) const {
        const Result<Selection> none(makeError(QStringLiteral("provider_unreachable"), QString()));
        // Memory only stands in for a choice the live host could not make differently: a node that wants one named model, or any model
        // of a capability the host offers one of, and no property that would pick among several.
        if (!requirement.properties.isEmpty() || !requirement.preferred.isEmpty())
            return none;
        if (!requirement.model.isEmpty() && requirement.model.value("hash").toString().isEmpty())
            return none;
        QList<Candidate> candidates = m_candidates;
        bool any = false;
        for (Candidate &candidate : candidates) {
            if (candidate.instance.enabled && !candidate.description.ok() && candidate.remembered) {
                candidate.description = Result<Description>(*candidate.remembered);
                any = true;
            }
        }
        if (!any)
            return none;
        if (requirement.model.isEmpty())
            for (const Candidate &candidate : std::as_const(candidates))
                if (const CapabilityOffer *offer = candidate.remembered ? candidate.remembered->offer(requirement.capability) : nullptr;
                    offer && offer->models.size() > 1)
                    return none; // it said several: which one it would pick now is its own
        Result<Selection> selection = selectProvider(candidates, requirement);
        if (selection && selection->sharesFilesystem)
            return none;
        return selection;
    }

    // The size of the picture `source` made, when known before a run: its real result when it is done (cached), else what its
    // kernel predicted (#601).
    std::optional<QSize> sizeFrom(const PortRef &source) const {
        const NodeRun &from = *m_nodes.constFind(source.node);
        const Value value = from.outputs.value(source.port);
        if (value.isMedia() && value.media().type() == MediaType::Image && value.media().width() > 0)
            return QSize(value.media().width(), value.media().height());
        if (const auto predicted = from.sizes.constFind(source.port); predicted != from.sizes.constEnd())
            return predicted.value();
        return std::nullopt;
    }

    // What a kernel is told under validate: the node's known inputs, and the sizes of the pictures linked to it.
    NodeContext checkContext(const NodeRun &n) {
        NodeContext context;
        context.node = n.path;
        context.type = n.type;
        context.inputs = n.inputs;
        context.hashes = m_env.hashes;
        context.registry = m_env.registry;
        context.library = m_env.registry ? &library() : nullptr;
        context.roots = m_options.roots; // a kernel that reads a file for its answer keeps to the folders a run may read (13.6)
        for (const CompiledLink &link : n.node->links()) {
            context.linkedInputs.insert(link.input);
            if (link.item < 0)
                if (const std::optional<QSize> size = sizeFrom(link.from))
                    context.inputSizes.insert(link.input, *size);
        }
        if (n.type)
            for (const InputSpec &spec : n.type->inputs)
                if (spec.type.list && context.linkedInputs.contains(spec.name))
                    if (const std::optional<int> count = linkedItemCount(n.node->inputs.value(spec.name)))
                        context.linkedItems.insert(spec.name, *count);
        return context;
    }

    // How many items a list input's value will hold (2.7): a literal is one, a link one unless what it reads gives a list. Nothing
    // when that is not known before a run.
    std::optional<int> linkedItemCount(const InputValue &value) const {
        const QList<InputValue> items = value.kind() == InputValue::Kind::List ? value.items() : QList<InputValue>{value};
        int count = 0;
        for (const InputValue &item : items) {
            if (item.kind() != InputValue::Kind::Link) {
                count += item.isEmpty() ? 0 : 1;
                continue;
            }
            const std::optional<int> given = itemsFrom(item.from());
            if (!given)
                return std::nullopt;
            count += *given;
        }
        return count;
    }

    // How many items an output gives: a node mapped over a list or with a Count gives as many as the check settled it with; a
    // declared list output, an `any` one, a Count above 1 or written by a link, or a node that may be mapped (a list may reach an
    // input of it that takes one value) gives a number only its run says; any other output one value.
    std::optional<int> itemsFrom(const PortRef &from) const {
        const auto source = m_nodes.constFind(from.node);
        if (source == m_nodes.cend() || !source->type || !source->node)
            return std::nullopt;
        if (const auto total = m_outcome.itemTotals.constFind(from.node); total != m_outcome.itemTotals.cend())
            return total.value();
        const OutputSpec *output = source->type->output(from.port);
        if (!output || output->type.list || output->type.type.isAny())
            return std::nullopt;
        if (const QString counted = countInput(*source); !counted.isEmpty()) {
            const InputValue count = source->node->inputs.value(counted);
            if (count.kind() == InputValue::Kind::Link || (count.kind() == InputValue::Kind::Literal && count.literal().toDouble() > 1))
                return std::nullopt;
        }
        for (const CompiledLink &link : source->node->links()) {
            const InputSpec *spec = source->type->input(link.input);
            if (link.item >= 0 || (spec && (spec->type.list || spec->type.takesList)))
                continue; // a list input takes a list whole
            if (itemsFrom(link.from) != std::optional<int>(1))
                return std::nullopt;
        }
        return 1;
    }

    // Under validate: what the node's kernel says of the sizes it would make, kept for the nodes downstream and the canvas (#601).
    void predictSizes(NodeRun &n) {
        if (n.providerKernel)
            n.sizes = n.providerKernel->outputSizes(checkContext(n));
        else if (n.kernel)
            n.sizes = n.kernel->outputSizes(checkContext(n));
    }

    // What the node's kernel can tell before a run (NodeKernel::check), kept as errors in `checkErrors` (#600). A provider
    // node's kernel is asked too, before a provider is chosen: its written values are wrong whoever serves it. A missing model
    // file stays a warning, as warnMissingModels reports one (Get ready can fetch it), and so does a finding the kernel calls one.
    void warnFromKernel(const NodeRun &n) {
        NodeContext context = checkContext(n);
        for (const Error &error : n.providerKernel ? n.providerKernel->check(context) : n.kernel->check(context))
            sortFinding(error, n.path, m_outcome.errors, m_outcome.checkErrors);
    }

    // The node is given a model file that is known to be missing here: a handle with a sha256 of a resource type that is installed,
    // which the model folders do not have (a check reads no file, as warnMissingModels). A handle a provider serves by name, or of
    // a type no installed pack declares, is not this (#395). Only asked when a paired helper is configured: no folder walk otherwise.
    QList<ProviderInstance> candidateInstances() const {
        QList<ProviderInstance> instances;
        for (const Candidate &candidate : m_candidates)
            instances.append(candidate.instance);
        return instances;
    }

    // The host files not verified yet that the node's inputs name (#814): its result is marked with them, so a hash that turns out another
    // drops it (HostModelCache::settle).
    static QStringList madeWith(const NodeRun &n) {
        QStringList marks;
        for (auto it = n.inputs.cbegin(); it != n.inputs.cend(); ++it)
            for (const QString &mark : hostFileMarks(it.value().toJson()))
                if (!marks.contains(mark))
                    marks << mark;
        return marks;
    }

    bool modelFilesElsewhere(const NodeRun &n, QStringList &missingHashes) {
        const bool pairedHelper = std::any_of(m_candidates.cbegin(), m_candidates.cend(), [](const Candidate &candidate) {
            return candidate.instance.enabled && isPairedHelper(candidate.instance);
        });
        if (!pairedHelper || !m_env.registry || !m_env.hashes)
            return false;
        for (auto it = n.inputs.begin(); it != n.inputs.end(); ++it) {
            const InputSpec *spec = n.type->input(it.key());
            if (!spec || it.value().isEmpty() || m_env.registry->portKind(spec->type.type) != PortKind::Resource)
                continue;
            hashedHandleMissing(it.value().toJson(), missingHashes);
        }
        return !missingHashes.isEmpty();
    }

    // Adds the hash of every handle in `value` (and its parts) whose file is not in the model folders to `missing`.
    void hashedHandleMissing(const QJsonValue &value, QStringList &missing) {
        if (value.isArray()) {
            for (const QJsonValue &item : value.toArray())
                hashedHandleMissing(item, missing);
            return;
        }
        const QJsonObject object = value.toObject();
        if (object.contains("resource") && object.contains("hash")) {
            const std::optional<PortType> type = PortType::parse(object.value("resource").toString());
            if (type && m_env.registry->portKind(*type) == PortKind::Resource
                && object.value("hash").toString().startsWith(QLatin1String("sha256:"))
                && !library().resolve(object, *m_env.hashes, ModelLibrary::Hashing::RememberedOnly)) {
                const QString hash = object.value("hash").toString();
                if (!missing.contains(hash))
                    missing.append(hash);
            }
            return;
        }
        for (const QJsonValue &part : object) // a derived model's parts, its LoRAs
            if (part.isObject() || part.isArray())
                hashedHandleMissing(part, missing);
    }

    void warnMissingModels(const NodeRun &n) {
        for (auto it = n.inputs.begin(); it != n.inputs.end(); ++it) {
            const InputSpec *spec = n.type->input(it.key());
            if (!spec || !m_env.registry || m_env.registry->portKind(spec->type.type) != PortKind::Resource)
                continue;
            if (it.value().isEmpty())
                continue; // not known yet (a link from a node that has not run)
            // A check reads no model file: one with the handle's name is taken to be it.
            const Result<QJsonValue> found =
                library().withPaths(it.value().toJson(), *m_env.hashes, ModelLibrary::Hashing::RememberedOnly);
            if (found)
                continue;
            Error warning = found.error();
            warning.severity = Error::Severity::Warning;
            warning.node = n.path;
            warning.input = it.key();
            m_outcome.errors.append(warning);
        }
    }

    static bool hasLink(const InputValue &written) {
        if (written.kind() == InputValue::Kind::Link)
            return true;
        if (written.kind() == InputValue::Kind::List)
            for (const InputValue &item : written.items())
                if (hasLink(item))
                    return true;
        return false;
    }

    // One input value as written in the graph, as a run-time value.
    Value resolveValue(NodeRun &n, const InputSpec &spec, const InputValue &written, bool &unknown) {
        switch (written.kind()) {
        case InputValue::Kind::Literal:
            // A held seed: the value this node used, as a drawn one is (CompiledNode::overridden). A node's own answer (Pause's approved and
            // resume, Choose Images' picks) is not a drawn or held value: run.json does not record it (#784).
            if (n.node->overridden.contains(spec.name) && !spec.internal)
                n.autoValues.insert(spec.name, written.literal());
            return Value(written.literal());
        case InputValue::Kind::Resource:
            return Value(written.handle());
        case InputValue::Kind::Auto: {
            if (m_dry) {
                unknown = true;
                return {};
            }
            if (n.fixedAuto.contains(spec.name)) { // drawn for the early request of a linked job: the real one uses it
                const qint64 drawn = qint64(n.fixedAuto.value(spec.name).toDouble());
                n.autoValues.insert(spec.name, drawn);
                return Value(drawn);
            }
            const qint64 min = spec.min ? qint64(*spec.min) : 0;
            const qint64 max = spec.max ? qint64(*spec.max) : maxSeed;
            const qint64 seed = m_env.randomSeed ? m_env.randomSeed(min, max)
                                                 : (max > min ? QRandomGenerator::global()->bounded(min, max + 1) : min);
            n.autoValues.insert(spec.name, seed);
            return Value(seed);
        }
        case InputValue::Kind::Link: {
            const PortRef from = written.from();
            const NodeRun &source = m_nodes[from.node];
            if (source.phase != Phase::Finished && source.predictedValid) // linked jobs: what the node will make, the descriptor and the job to read it from
                return source.predicted.value(from.port);
            if (source.state == NodeState::Stale)
                unknown = true;
            return source.outputs.value(from.port);
        }
        case InputValue::Kind::List: {
            QList<Value> items;
            for (const InputValue &item : written.items()) {
                const Value value = resolveValue(n, spec, item, unknown);
                if (value.isList())
                    items.append(value.items());
                else if (!value.isEmpty())
                    items.append(value);
            }
            return Value::list(items);
        }
        }
        return {};
    }

    // What resolving a node's inputs came to. At most one of `problem` and
    // `skipReason` is set; with either, the rest is not to be used.
    struct ResolvedInputs {
        QJsonObject keyInputs;        // the `inputs` part of the cache key
        bool unknown = false;         // some value only a run can settle (validate)
        QString skipReason;           // the node is to be skipped, and why
        std::optional<Error> problem; // the node fails
    };

    // What is wrong with a linked value for `spec`: a list's item count (min_items,
    // max_items, which the compiler cannot count through a link), and for a built-in type
    // (text, number, boolean) the rules checkLiteral applies to a literal, item by item.
    Errors linkedValueProblems(const InputSpec &spec, const Value &value) const {
        if (spec.type.list && value.isList()) {
            Errors counted = checkItemCount(spec, value.items().size());
            if (!counted.isEmpty()) {
                for (Error &error : counted)
                    error.hint = QStringLiteral("The list comes by a link: change it where it is made.");
                return counted;
            }
        }
        if (!m_env.registry || m_env.registry->portKind(spec.type.type) != PortKind::Builtin)
            return {};
        const QList<Value> items = value.isList() ? value.items() : QList<Value>{value};
        for (const Value &item : items) {
            if (item.kind() != Value::Kind::Json)
                continue;
            Errors errors = checkLiteral(spec, item.json(), PortKind::Builtin);
            if (errors.isEmpty())
                continue;
            for (Error &error : errors) {
                error.input = spec.name;
                if (error.hint.isEmpty())
                    error.hint = QStringLiteral("The value comes by a link: change it where it is made.");
            }
            return errors;
        }
        return {};
    }

    // Fills n.inputs from what the graph has written, the defaults and the
    // upstream outputs.
    ResolvedInputs resolveInputs(NodeRun &n) {
        ResolvedInputs resolved;
        n.inputs.clear();
        for (const InputSpec *spec : n.type->inputsOf(n.node->inputs)) {
            if (n.declined.contains(spec->name))
                continue; // a lazy input the node did not ask for is not read, so it is not in the key either
            const auto written = n.node->inputs.constFind(spec->name);
            Value value;
            bool linked = false;
            bool thisUnknown = false;
            if (written != n.node->inputs.constEnd() && !written->isEmpty()) {
                linked = hasLink(*written);
                value = resolveValue(n, *spec, *written, thisUnknown);
                if (spec->type.list && !value.isList() && !value.isEmpty())
                    value = Value::list({value});
            }
            if (thisUnknown) {
                // Left out; the inputs that are known still reach the provider checks.
                resolved.unknown = true;
                continue;
            }
            // A linked empty list is an absent value, except on an input that takes a list as it is (a Switch side): there it is the value.
            const bool empty = value.isEmpty() || (value.isList() && value.items().isEmpty() && linked && !spec->type.takesList);
            if (empty && !spec->defaultValue.isUndefined()) {
                value = Value(spec->defaultValue);
            } else if (empty && spec->required()) {
                if (linked) {
                    // Linked to an output that came back empty (3.3).
                    resolved.skipReason = QStringLiteral("upstream_empty");
                    return resolved;
                }
                Error problem = nodeError(QStringLiteral("missing_input"),
                                          QStringLiteral("Input %1 has no value.").arg(spec->name));
                problem.input = spec->name;
                resolved.problem = problem;
                return resolved;
            } else if (empty) {
                continue;
            }
            // A list of one item is that item, on an input that takes one value (2.7).
            if (value.isList() && value.items().size() == 1 && !spec->type.list && !spec->type.takesList)
                value = value.items().first();
            // The compiler checked what was typed in; a value that came by link meets the
            // same rules (range, whole number, choices) before the kernel trusts it.
            if (linked) {
                if (const Errors bad = linkedValueProblems(*spec, value); !bad.isEmpty()) {
                    resolved.problem = bad.first();
                    return resolved;
                }
            }
            const bool pathLiteral = isPathLiteral(*spec, value);
            if (pathLiteral) {
                if (spec->holdsSkill())
                    noteSkill(n, spec->name, value.text());
                const Result<QString> located = normalisedPath(*spec, value.text(), m_options);
                if (!located) {
                    resolved.problem = located.error();
                    return resolved;
                }
                value = Value(located.value());
            }
            n.inputs.insert(spec->name, value);
            // A file read by path is keyed by its content, not its path (10.1). Hashing reads
            // it, so the read roots (13.6) are checked first, cached result or not.
            if (pathLiteral && spec->holdsInputFile() && m_options.roots) {
                const Result<QString> readable = m_options.roots->checkRead(value.text(), spec->name);
                if (!readable) {
                    resolved.problem = readable.error();
                    return resolved;
                }
                // The node reads, and the key names, the path that was checked.
                value = Value(readable.value());
                n.inputs.insert(spec->name, value);
            }
            if (pathLiteral) {
                const QJsonValue keyed = contentKey(*spec, value.text());
                if (!keyed.isUndefined()) {
                    resolved.keyInputs.insert(spec->name, keyed);
                    continue;
                }
            }
            resolved.keyInputs.insert(spec->name, value.identity());
        }
        return resolved;
    }

    // --- starting ---

    void noteSkill(NodeRun &n, const QString &input, const QString &name) const {
        n.skills.removeIf([&input](const SkillUse &use) { return use.input == input; }); // prepared again
        const Result<FoundSkill> found = locateSkill(skillHome(m_options.workflow, m_options.document), name);
        const Result<Skill> skill = found ? readSkill(found->folder) : Result<Skill>(found.errors());
        if (skill)
            n.skills.append({input, name.trimmed(), *found, skillHash(*skill)});
    }

    // What a path is keyed by instead of its text: a file's bytes, a skill folder's. Undefined: the path itself.
    QJsonValue contentKey(const InputSpec &spec, const QString &path) const {
        if (spec.holdsSkill()) {
            const Result<Skill> skill = readSkill(path);
            return skill ? QJsonValue(QJsonObject{{"skill", skillHash(*skill)}}) : QJsonValue(QJsonValue::Undefined);
        }
        const QString hash = spec.holdsInputFile() ? m_env.hashes->hash(path) : QString();
        return hash.isEmpty() ? QJsonValue(QJsonValue::Undefined) : QJsonValue(QJsonObject{{"file", hash}});
    }

    bool prefersResident(const NodeRun &n) const {
        if (!m_env.models)
            return false;
        for (const QString &model : n.models)
            if (m_env.models->contains(model))
                return true;
        return false;
    }

    bool usesGpuLane(const NodeRun &n) const {
        if (n.providerKernel)
            return isLocal(m_providers.at(n.instance).instance);
        const QJsonValue gpu = n.type->needs.value("gpu");
        return gpu.isObject() && !gpu.toObject().value("parallel").toBool();
    }

    void startReady() {
        QList<NodeRun *> ready;
        for (const QString &path : std::as_const(m_order))
            if (m_nodes[path].phase == Phase::Ready)
                ready.append(&m_nodes[path]);
        // Residency (9.3): a node that reuses what is loaded goes first.
        std::stable_sort(ready.begin(), ready.end(), [this](const NodeRun *a, const NodeRun *b) {
            return prefersResident(*a) && !prefersResident(*b);
        });
        for (NodeRun *n : std::as_const(ready)) {
            if (n->phase != Phase::Ready)
                continue;
            const bool gpu = usesGpuLane(*n);
            if (gpu && m_gpuBusy && !n->holdsGpu) // a mapped node keeps its lane across an out-of-memory retry
                continue;
            if (n->providerKernel) {
                if (!n->holdsInstance) { // a linked node holds its host from the moment it was sent (linkReady)
                    if (m_busy.at(n->instance) > 0)
                        continue;
                    ++m_busy[n->instance];
                    n->holdsInstance = true;
                }
            } else if (!gpu && !n->holdsCpu) {
                if (m_cpuRunning >= m_cpuSlots)
                    continue;
                ++m_cpuRunning;
                n->holdsCpu = true;
            }
            if (gpu) {
                m_gpuBusy = true;
                n->holdsGpu = true;
                makeRoom(*n);
            }
            startNode(*n);
        }
    }

    // 8.10: before GPU work starts, free memory is measured against what the
    // node declares. While it is short, the least recently used resident
    // model the node does not need is dropped (9.3). The node starts either
    // way: estimates are declared, not trusted, and a real shortage comes
    // back as out_of_memory.
    void makeRoom(const NodeRun &n) {
        if (!m_env.freeGpuMemoryMb || !m_env.models)
            return;
        const qint64 needed = qint64(n.type->needs.value("gpu").toObject().value("vram_mb").toDouble());
        while (needed > 0 && m_env.freeGpuMemoryMb() < needed)
            if (dropModel(n).isEmpty())
                break;
    }

    // Drops the least recently used resident model `n` does not need (9.3), and gives its key.
    // A provider's model ("<instance>\n<model>") is held by its server: when the instance has
    // no model left on record, it is told to shut down, which gives the memory back for a
    // provider Fugue started (the helper, 8.10) and does nothing for one it did not.
    // A model on an instance with a job in flight is not dropped: its server is using it.
    // Only this process's own models are known here. The shared helper an earlier command-line call left (spec 8.10) holds models this
    // process has no key for: a provider that keeps its helper a child ends the shared ones itself as it starts its own
    // (HelperProvider::start, engine/shared_helper.h retireSharedHelpers). The measurement of makeRoom before that still sees their memory
    // as used, so it may drop a model of this process that it did not have to; it is loaded again, never an error.
    // Dropping one waits until its memory is back (a program or a helper that stops), so the
    // next measurement sees it.
    QString dropModel(const NodeRun &n) {
        QStringList keep = n.models;
        for (int i = 0; i < m_providers.size(); ++i) {
            if (m_busy.at(i) == 0)
                continue;
            const QString prefix = m_providers.at(i).instance.name + QLatin1Char('\n');
            for (const QString &key : m_env.models->keys())
                if (key.startsWith(prefix))
                    keep.append(key);
        }
        const QString key = m_env.models->evictLeastRecentlyUsed(keep);
        const qsizetype cut = key.indexOf(QLatin1Char('\n'));
        if (cut <= 0)
            return key;
        const QString prefix = key.left(cut + 1);
        for (const QString &other : m_env.models->keys())
            if (other.startsWith(prefix))
                return key;
        for (int i = 0; i < m_providers.size(); ++i) {
            const ProviderEntry &entry = m_providers.at(i);
            if (entry.provider && entry.instance.name == key.left(cut))
                entry.provider->shutdown([](const Result<Nothing> &) {});
        }
        return key;
    }

    // A GPU node out of memory with nothing left to drop: who holds the memory (8.10). Fugue
    // stops none of them: the user may, Omarchy's model servers with one command.
    Error withMemoryHolders(Error error) const {
        if (!m_env.gpuProcesses)
            return error;
        const QList<GpuProcess> holders = m_env.gpuProcesses();
        if (holders.isEmpty())
            return error;
        error.message += QStringLiteral(" GPU memory is held by %1.").arg(describeGpuProcesses(holders));
        error.hint = QStringLiteral("Close one of them, or stop Omarchy's model servers with "
                                    "`omarchy-agent-local stop`, then run again.");
        return error;
    }

    // The values used by the node and everything upstream of it (NodeContext::used),
    // from the same records run.json is written from. Upstream nodes have finished,
    // so their randomized inputs and selected providers are settled.
    // `item`: the item of the mapped node `n` that is being made, or -1. Each mapped node on the walk says which of its items the
    // result comes from (`item`: index, of, seed), following the `from` of the item down the links (2.7, 11.7). A mapped node gives one
    // value per call, so the index of an item of a list it made is the index of its call.
    QJsonObject usedUpstream(const NodeRun &n, int item = -1) const {
        QJsonObject used;
        QList<std::pair<QString, int>> pending{{n.path, n.mapped ? item : -1}};
        QSet<QString> seen;
        while (!pending.isEmpty()) {
            const auto [path, index] = pending.takeLast();
            const QString visited = path + QLatin1Char('#') + QString::number(index);
            if (seen.contains(visited))
                continue;
            seen.insert(visited);
            const auto found = m_nodes.constFind(path);
            const NodeRun &node = found.value();
            QJsonObject entry = used.value(path).toObject();
            if (!node.autoValues.isEmpty())
                entry.insert("auto", node.autoValues);
            if (node.selection) {
                entry.insert("engine", node.selection->engine);
                entry.insert("model", node.selection->model.handle);
            }
            // The prompt a Dynamic Prompt picked: the template is in the workflow, but a wildcard file
            // may change later, so the picture says which text it was made with.
            if (node.type && node.type->id == QLatin1String("fugue/dynamic-prompt") && node.outputs.contains(QStringLiteral("text")))
                entry.insert("prompt", node.outputs.value(QStringLiteral("text")).text());
            const bool thisItem = node.mapped && index >= 0 && index < node.items.size();
            if (thisItem) {
                QJsonObject which{{"index", index}, {"of", int(node.items.size())}};
                if (node.items.at(index).seed)
                    which.insert("seed", double(*node.items.at(index).seed));
                entry.insert("item", which);
            }
            if (!entry.isEmpty())
                used.insert(path, entry);
            for (const QString &dep : node.dependencies) {
                int from = -1; // the item of `dep` that this item was made from, when it came by a mapped input
                if (thisItem)
                    for (const CompiledLink &link : node.node->links())
                        if (link.from.node == dep && node.items.at(index).from.contains(link.input))
                            from = node.items.at(index).from.value(link.input);
                pending.append({dep, m_nodes.constFind(dep)->mapped ? from : -1});
            }
        }
        return used;
    }

    // The model a node made its result with, as a handle, or empty: the model a provider selected
    // (a frozen one has none selected, but its result names it in `model`), else the diffusion model
    // a loader was given (Load Models), typed in or linked. A VAE, text encoder, LoRA or upscaler is
    // never "the model": only the diffusion one (the file ComfyUI's label is made of).
    static QJsonObject modelOf(const NodeRun &n) {
        if (n.selection && !n.selection->model.handle.isEmpty())
            return n.selection->model.handle;
        const QString diffusion = QStringLiteral("diffusion_model");
        const auto isHandle = [](const QJsonObject &handle) { return handle.value("resource").isString(); };
        if (n.inputs.contains(diffusion) && n.inputs.value(diffusion).kind() == Value::Kind::Json &&
            isHandle(n.inputs.value(diffusion).json().toObject()))
            return n.inputs.value(diffusion).json().toObject();
        if (n.node && n.node->inputs.contains(diffusion) && n.node->inputs.value(diffusion).kind() == InputValue::Kind::Resource)
            return n.node->inputs.value(diffusion).handle();
        const Value made = n.outputs.value(QStringLiteral("model"));
        if (n.providerKernel && made.kind() == Value::Kind::Json && isHandle(made.json().toObject()))
            return made.json().toObject();
        return {};
    }

    // The model of the nearest node upstream of `n` (itself first, then its dependencies breadth
    // first) that has one, or empty.
    QJsonObject nearestModel(const NodeRun &n) const {
        QStringList queue{n.path};
        QSet<QString> seen;
        for (qsizetype i = 0; i < queue.size(); ++i) {
            if (seen.contains(queue.at(i)))
                continue;
            seen.insert(queue.at(i));
            const NodeRun &node = *m_nodes.constFind(queue.at(i));
            if (const QJsonObject model = modelOf(node); !model.isEmpty())
                return model;
            queue += node.dependencies;
        }
        return {};
    }

    QString itemDir(const NodeRun &n, int item) const { return n.workDir + QStringLiteral("/item-") + QString::number(item); }

    // The context of a kernel call: of item `item` of a mapped node (its inputs and its own folder), or of the whole node.
    NodeContext contextFor(const NodeRun &n, int item = -1) {
        NodeContext context;
        context.node = n.path;
        context.run = runId();
        context.type = n.type;
        context.inputs = n.inputs;
        context.workDir = n.workDir;
        context.item.started = n.started;
        if (item >= 0) {
            context.inputs = n.items.at(item).inputs;
            context.workDir = itemDir(n, item);
            context.item.index = item;
            context.item.count = int(n.items.size());
        }
        context.hashes = m_env.hashes;
        context.models = m_env.models;
        context.registry = m_env.registry;
        context.document = m_options.document;
        context.usedUpstream = usedUpstream(n, item);
        context.upstreamModel = nearestModel(n);
        context.roots = m_options.roots;
        const QString path = n.path;
        context.progress = [this, path, item](double value, const QString &stage, const QString &message) {
            later([this, path, value, stage, message, item] { progress(path, value, stage, message, item); });
        };
        // The newest preview not yet shown: one is posted at a time, and those that come in
        // the meantime replace it.
        struct Pending {
            QMutex mutex;
            QString file;
        };
        const auto pending = std::make_shared<Pending>();
        context.preview = [this, path, pending](const QString &file) {
            if (file.isEmpty())
                return;
            bool post = false;
            {
                QMutexLocker lock(&pending->mutex);
                post = pending->file.isEmpty();
                pending->file = file;
            }
            if (post)
                later([this, path, pending] {
                    QString newest;
                    {
                        QMutexLocker lock(&pending->mutex);
                        newest = std::exchange(pending->file, QString());
                    }
                    preview(path, QJsonObject{{"path", newest}});
                });
        };
        context.cancelled = [flag = m_cancel] { return flag->load(); };
        return context;
    }

    void startNode(NodeRun &n) {
        if (n.resume) { // an item ran out of memory and a model was dropped: the same node goes on at that item
            n.resume = false;
            n.phase = Phase::Running;
            return fetchKept(n);
        }
        n.phase = Phase::Running;
        n.started = now();
        // A node that runs again (its kept result was lost) waits and is timed afresh: an earlier run's wait is not this one's.
        n.addon.since = n.addon.waitFrom = n.addon.waitedMs = 0;
        n.addon.shown.clear();
        n.job.clear();
        n.jobOver = false;
        emitEvent({{"event", "node.running"}, {"node", n.path}});
        if (n.mapped)
            announceItems(n);
        const Result<QString> dir = m_folder->nodeDir(n.path);
        if (!dir)
            return failed(n, dir.error());
        n.workDir = dir.value();
        fetchKept(n);
    }

    // Before a node runs: each stage file it reads that is kept on a host (engine/remote_data.h) and that its job does not read on that
    // same host is downloaded into its folder, checked against its hash, and read from there; then the node goes.
    void fetchKept(NodeRun &n) {
        QList<QJsonObject> kept;
        for (const Value &value : std::as_const(n.inputs))
            remoteHandles(value, kept);
        QList<QJsonObject> fetch;
        for (const QJsonObject &handle : std::as_const(kept)) {
            const QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
            const bool there = n.providerKernel && n.selection && remote.value(QStringLiteral("instance")).toString() == n.selection->instance &&
                               remote.value(QStringLiteral("engine")).toString() == n.selection->engine;
            if (!there && !std::any_of(fetch.cbegin(), fetch.cend(), [&](const QJsonObject &each) { return each.value("hash") == handle.value("hash"); }))
                fetch.append(handle);
        }
        if (fetch.isEmpty())
            return launch(n);
        struct Pending {
            QList<QJsonObject> handles;
            QHash<QString, QString> files; // blob -> path here
            int next = 0;
        };
        auto pending = std::make_shared<Pending>();
        pending->handles = fetch;
        const QPointer<Scheduler> self(this);
        const QString path = n.path;
        auto step = std::make_shared<std::function<void()>>();
        std::weak_ptr<std::function<void()>> again = step;
        *step = [self, path, pending, again] {
            if (!self)
                return;
            NodeRun &node = self->m_nodes[path];
            if (node.phase != Phase::Running)
                return;
            if (self->m_cancel->load())
                return self->failed(node, nodeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled.")));
            if (pending->next >= pending->handles.size()) {
                for (Value &value : node.inputs)
                    value = localized(value, pending->files);
                for (ItemRun &item : node.items)
                    for (Value &value : item.inputs)
                        value = localized(value, pending->files);
                return self->launch(node);
            }
            const QJsonObject handle = pending->handles.at(pending->next);
            const QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
            const QString host = remote.value(QStringLiteral("instance")).toString();
            const QString blob = remote.value(QStringLiteral("blob")).toString();
            int index = -1;
            for (int i = 0; i < self->m_providers.size(); ++i)
                if (self->m_providers.at(i).instance.name == host && self->m_providers.at(i).provider)
                    index = i;
            if (index < 0)
                return self->failed(node, nodeError(QStringLiteral("provider_unreachable"),
                                                    QStringLiteral("%1 reads a result kept on %2, which is not set up here any more.").arg(path, host),
                                                    QStringLiteral("Run the node that made it again.")));
            const QString file = QDir(node.workDir).filePath(QStringLiteral("kept-%1.bin").arg(blob.left(16)));
            const QString hash = handle.value(QStringLiteral("hash")).toString();
            const std::shared_ptr<std::function<void()>> next = again.lock();
            self->m_providers.at(index).provider->downloadBlob(
                blob, qint64(remote.value(QStringLiteral("size")).toDouble()), file, [self, path, pending, next, blob, hash](const Result<QString> &got) {
                    if (!self)
                        return;
                    NodeRun &node = self->m_nodes[path];
                    if (node.phase != Phase::Running)
                        return;
                    if (!got)
                        return self->failed(node, got.error());
                    // Its hash is checked off this thread (a stage file can be hundreds of MB).
                    FileHashes *hashes = self->m_env.hashes;
                    const QString local = got.value();
                    Scheduler *me = self.data(); // the pool is waited for before the scheduler goes, as for every kernel
                    me->m_pool.start([me, path, pending, next, blob, hash, hashes, local] {
                        const bool same = hashes->hash(local) == hash;
                        me->later([me, path, pending, next, blob, same, local] {
                            NodeRun &node = me->m_nodes[path];
                            if (node.phase != Phase::Running)
                                return;
                            if (!same)
                                return me->failed(node, nodeError(QStringLiteral("node_failed"),
                                                                  QStringLiteral("The kept file %1 came with other bytes than it was made with.").arg(blob.left(12))));
                            pending->files.insert(blob, local);
                            ++pending->next;
                            (*next)();
                        });
                    });
                });
        };
        (*step)();
    }

    void launch(NodeRun &n) {
        if (n.mapped)
            return launchItem(n);
        const NodeContext context = contextFor(n);
        const QString path = n.path;
        FileHashes *hashes = m_env.hashes;
        if (n.providerKernel) {
            const auto kernel = n.providerKernel;
            const Selection selection = *n.selection;
            m_pool.start([this, kernel, context, selection, path] {
                const Result<JobRequest> request =
                    guarded<JobRequest>([&] { return kernel->request(context, selection); });
                later([this, path, request] { submit(path, request); });
            });
            return;
        }
        const auto kernel = n.kernel;
        m_pool.start([this, kernel, context, path, hashes] {
            const Result<Values> result =
                filed(guarded<Values>([&] { return kernel->run(context); }), context.workDir, *hashes);
            later([this, path, result] { returned(path, result); });
        });
    }

    // --- the items of a mapped node (2.7, 9.2): one after another, the node holding its lane from the first to the last ---

    void launchItem(NodeRun &n) {
        int next = -1;
        for (int i = 0; i < n.items.size() && next < 0; ++i)
            if (n.items.at(i).state == ItemState::Pending)
                next = i;
        if (next < 0)
            return finishMapped(n);
        n.cursor = next;
        if (m_cancel->load())
            return failed(n, nodeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled.")));
        dropEarlyOfEnded(n);
        if (!QDir().mkpath(itemDir(n, next)))
            return failed(n, itemError(n, next, nodeError(QStringLiteral("permission_denied"), QStringLiteral("Cannot create %1.").arg(itemDir(n, next)))));
        n.items[next].started = now();
        const NodeContext context = contextFor(n, next);
        const QString path = n.path;
        if (n.providerKernel) { // its job is submitted to the provider the node holds, and its result comes back through returned()
            const auto kernel = n.providerKernel;
            const Selection selection = *n.selection;
            m_pool.start([this, kernel, context, selection, path] {
                const Result<JobRequest> request = guarded<JobRequest>([&] { return kernel->request(context, selection); });
                later([this, path, request] { submit(path, request); });
            });
            return;
        }
        const auto kernel = n.kernel;
        FileHashes *hashes = m_env.hashes;
        m_pool.start([this, kernel, context, path, next, hashes] {
            const Result<Values> result =
                filed(guarded<Values>([&] { return kernel->run(context); }), context.workDir, *hashes);
            later([this, path, next, result] { returnedItem(path, next, result); });
        });
    }

    // The early jobs of items that need no job (served from the cache) are cancelled.
    void dropEarlyOfEnded(NodeRun &n) {
        if (!n.link)
            return;
        for (int i = int(n.link->jobs.size()) - 1; i >= 0; --i)
            if (const int item = n.link->jobs.at(i).item; item >= 0 && n.items.value(item).state != ItemState::Pending) {
                dropEarly(*n.link, n.link->jobs.at(i));
                n.link->jobs.removeAt(i);
            }
    }

    // The error of item `index`: it names the item, and its message starts "Item 3 of 8: " (9.5).
    Error itemError(const NodeRun &n, int index, Error error) const {
        error.item = index;
        error.message = QStringLiteral("Item %1 of %2: %3").arg(index + 1).arg(n.items.size()).arg(error.message);
        return error;
    }

    void returnedItem(const QString &path, int index, const Result<Values> &result) {
        NodeRun &n = m_nodes[path];
        if (n.phase != Phase::Running || n.cursor != index)
            return;
        ItemRun &item = n.items[index];
        if (!result)
            return failed(n, itemError(n, index, result.error()));
        for (Error warning : result.warnings()) {
            warning.severity = Error::Severity::Warning;
            warning.node = n.path;
            m_outcome.errors.append(warning);
        }
        Values outputs = result.value();
        for (auto it = n.autoValues.begin(); it != n.autoValues.end(); ++it)
            if (n.type->output(it.key()) && outputs.value(it.key()).isEmpty())
                outputs.insert(it.key(), Value(it.value()));
        Error bad;
        if (!checkOutputs(n, outputs, bad))
            return failed(n, itemError(n, index, bad));
        const Result<Values> stored =
            m_env.cache->store(item.key, n.type->id, outputs, itemDir(n, index), usedBy(n), *m_env.hashes, madeWith(n));
        if (!stored)
            return failed(n, itemError(n, index, stored.error()));
        if (m_env.models)
            for (const QString &model : std::as_const(n.models)) {
                if (n.providerKernel) // a provider's server now holds this model
                    m_env.models->put(model);
                else
                    m_env.models->touch(model);
            }
        item.state = ItemState::Done;
        item.outputs = stored.value();
        dropImages(item.outputs); // the files stay; the node's result is made from them
        item.shown = shownOf(n, item);
        item.seconds = item.started.msecsTo(now()) / 1000.0;
        ++n.ranItems;
        emitEvent(itemEvent(n, index));
        n.cursor = -1; // no item is in flight: an error of the node's own (its record) is not the item's
        launchItem(n);
    }

    // The node ran for `seconds`: kept for the run time estimate under the key the check makes of the same node (#603), as the time of
    // one item (a mapped node's items that ran, not the ones the cache served), and written once at the run's end. A node whose job was
    // sent early started on its host before its own start: its time is the jobs' own (`stats.seconds`, which the helper measures from
    // the job's start on the worker); with none (an older helper) it is not kept. `early` is read before the link is dropped.
    void recordTime(const NodeRun &n, double seconds, bool early) {
        if (!m_env.times || !m_env.registry || m_dry)
            return;
        if (early) {
            if (n.jobSecondsMissing || n.jobSeconds <= 0)
                return;
            seconds = n.jobSeconds;
        }
        const int items = n.mapped ? std::max(1, n.ranItems > 0 ? n.ranItems : n.toRun) : 1;
        m_times.append({runTimeKey(m_graph, n.path, *m_env.registry, m_outcome.routes.value(n.path).instance), seconds / items});
    }

    // Every item has ended: the node's outputs are theirs joined in item order, recorded under the node's key.
    void finishMapped(NodeRun &n) {
        const bool early = n.sentEarly; // dropLink below clears it
        const Result<Values> joined = joinItems(n);
        for (Error warning : joined.warnings()) {
            warning.node = n.path;
            m_outcome.errors.append(warning);
        }
        const Result<Values> stored = m_env.cache->store(n.key, n.type->id, joined.value(), n.workDir, usedBy(n), *m_env.hashes, madeWith(n));
        if (!stored)
            return failed(n, stored.error());
        dropLink(n, true); // what is left of the early jobs of its items is not wanted
        release(n);
        settleBudget(n);
        n.phase = Phase::Finished;
        n.state = NodeState::Cached;
        n.outputs = stored.value();
        n.shown = joinShown(n);
        n.cursor = -1;
        m_outcome.ran.append(n.path);
        const double seconds = ranSeconds(n);
        recordTime(n, seconds, early);
        emitEvent(withCost(withShown(withKey({{"event", "node.done"}, {"node", n.path}, {"outputs", valuesJson(n.outputs)}, {"seconds", seconds}}, n.key), n.shown), n.cost));
        advance();
    }

    // `item`: the item of a mapped node that reports. The node's bar covers every item that runs: with M of them, item j at p is (j + p) / M (9.4).
    void progress(const QString &path, double value, const QString &stage, const QString &message, int item = -1) {
        const NodeRun &n = m_nodes[path];
        if (n.phase != Phase::Running)
            return;
        value = qBound(0.0, value, 1.0);
        QJsonObject event{{"event", "node.progress"}, {"node", path}, {"stage", stage}, {"message", message}};
        if (n.mapped && item >= 0) {
            event.insert("value", n.toRun > 0 ? (n.ranItems + value) / n.toRun : value);
            event.insert("item", item);
            event.insert("items", int(n.items.size()));
        } else {
            event.insert("value", value);
        }
        emitEvent(event);
    }

    // An intermediate image of a running node (9.4): {"path": …}, and its "format" when known.
    void preview(const QString &path, const QJsonObject &image) {
        const NodeRun &n = m_nodes[path];
        if (n.phase != Phase::Running)
            return;
        QJsonObject event{{"event", "node.preview"}, {"node", path}, {"image", image}};
        if (n.mapped && n.cursor >= 0)
            event.insert("item", n.cursor);
        emitEvent(event);
    }

    // --- the text a job writes (9.4) ---

    static constexpr int kTextEveryMs = 100;          // at most ten events a second
    static constexpr qsizetype kTextPiece = 16 * 1024; // of at most so many characters each

    // What names the answers of a node's model where it runs, for what they were like (textThinkingKey).
    static QString thinkingKey(const NodeRun &n) {
        return textThinkingKey(n.selection->instance, n.selection->model.handle.value(QStringLiteral("name")).toString(),
                               n.asked.params.value(QStringLiteral("thinking")).toBool());
    }

    // Of the runs before and of this one so far (recorded at its end): the second item of a mapped node knows the first one's.
    QList<double> answersSeen(const NodeRun &n) const {
        if (!m_env.times || !n.selection)
            return {};
        const QString key = thinkingKey(n);
        if (key.isEmpty())
            return {};
        QList<double> seen = m_env.times->kept(key);
        for (const auto &sample : m_times)
            if (sample.first == key)
                seen << sample.second;
        return seen;
    }

    void textSoon(NodeRun &n) {
        if (n.text.due || !n.providerKernel || m_dry)
            return;
        n.text.due = true;
        const qint64 wait = n.text.last.isValid() ? std::max<qint64>(0, kTextEveryMs - n.text.last.elapsed()) : 0;
        QTimer::singleShot(wait, this, [this, path = n.path] { sayText(path); });
    }

    // What the job has written since the last event. It is shown and never kept: the answer is the job's result, which alone is
    // checked, cached and recorded (events.jsonl has no word of it).
    void sayText(const QString &path) {
        NodeRun &n = m_nodes[path];
        n.text.due = false;
        if (n.phase != Phase::Running || n.jobOver || n.job.isEmpty() || m_cancel->load() || m_finished)
            return;
        n.text.last.start(); // the look itself is paced: there may be much to look at and nothing to say
        const std::optional<ProviderKernel::Writing> writing = n.providerKernel->writing(n.asked, n.said, n.text.seen);
        if (!writing)
            return;
        const bool reset = n.text.restart || !writing->text.startsWith(n.text.shown);
        if (reset)
            n.text.shown.clear();
        QString piece = writing->text.sliced(n.text.shown.size(), std::min(kTextPiece, writing->text.size() - n.text.shown.size()));
        if (!piece.isEmpty() && piece.back().isHighSurrogate()) // half a character: the other half comes with the next
            piece.chop(1);
        if (piece.isEmpty() && !reset && writing->stage == n.text.stage)
            return;
        n.text.restart = false;
        n.text.stage = writing->stage;
        n.text.shown += piece;
        QJsonObject event{{"event", "node.text"}, {"node", path}, {"text", piece}};
        if (reset)
            event.insert("reset", true);
        if (!writing->stage.isEmpty())
            event.insert("stage", writing->stage);
        if (n.mapped && n.cursor >= 0)
            event.insert("item", n.cursor);
        if (writing->text.size() - n.text.shown.size() > 1)
            textSoon(n);
        m_folder->appendLive(event);
        if (onEvent)
            onEvent(event);
    }

    // --- the host's ONNX CUDA add-on (#997) ---

    // The add-on of the host this node's job goes to, when the job's op runs on it and the host has one to wait for (an ssh host or a pod); else null.
    std::shared_ptr<HostAddon> addonFor(int instance, const QString &capability) const {
        if (!m_env.addons || instance < 0 || !capabilityNeedsOnnxAddon(capability))
            return nullptr;
        return m_env.addons->find(m_providers.at(instance).instance.name);
    }

    // Whether `made`'s job may go to its host now. False: the node waits (a timer asks again), or has ended in an error. Only a job of an op that
    // runs on the add-on ever waits; a node's wait shows the install's progress, and a run's cancel ends it. The time a node waited is not its
    // run time (recordTime, node.done's seconds): the next estimate is of the work, not of an install.
    bool addonAllows(NodeRun &n, const QString &path, const Result<JobRequest> &made) {
        const bool go = addonGate(n, path, made);
        if (go && n.addon.waitFrom > 0) {
            n.addon.waitedMs += std::max<qint64>(0, now().toMSecsSinceEpoch() - n.addon.waitFrom);
            n.addon.waitFrom = 0;
            n.addon.shown.clear();
            progress(path, 0.0, QStringLiteral("running"), QString(), n.mapped ? n.cursor : -1); // the wait is over: the node's own progress from here
        }
        return go;
    }

    // The node's seconds so far, less its waits for the add-on.
    double ranSeconds(const NodeRun &n) const { return std::max<qint64>(0, n.started.msecsTo(now()) - n.addon.waitedMs) / 1000.0; }

    // addonAllows' verdict, without the bookkeeping of the wait.
    bool addonGate(NodeRun &n, const QString &path, const Result<JobRequest> &made) {
        if (!made)
            return true; // submit reports it
        const QString device = made.value().params.value(QStringLiteral("device")).toString();
        if (device == QLatin1String("cpu")) // the processor needs no add-on
            return true;
        const std::shared_ptr<HostAddon> addon = addonFor(n.instance, made.value().capability);
        if (!addon)
            return true;
        const QString host = m_providers.at(n.instance).instance.name;
        const bool cuda = device == QLatin1String("cuda");
        const std::optional<HostAddon::Gate> gate = addon->gate();
        const auto again = [this, path, made] {
            QTimer::singleShot(200, this, [this, path, made] {
                if (m_finished || m_nodes[path].phase != Phase::Running)
                    return;
                submit(path, made);
            });
        };
        if (gate == HostAddon::Gate::Ready)
            return true;
        if (gate == HostAddon::Gate::Unusable) {
            if (!cuda)
                return true; // device auto: the helper falls back to the processor and says why in its log, as before the add-on
            failed(n, nodeError(QStringLiteral("onnx_addon_unusable"), QStringLiteral("%1 cannot run this step: %2").arg(host, addon->statusText().isEmpty() ? addon->reason() : addon->statusText()),
                                QStringLiteral("This step needs the ONNX CUDA add-on on an NVIDIA card with a recent driver.")));
            return false;
        }
        if (!gate && addon->elsewhere() && !m_env.offerAddon) {
            // Another Fugue installs it (the window): the record this process read is of before that install, so it is not the verdict.
            if (!cuda)
                return true; // device auto: the processor, as for a missing add-on
            failed(n, nodeError(QStringLiteral("onnx_addon_installing"),
                                QStringLiteral("%1: the ONNX CUDA add-on is being installed on this pod by another Fugue; try again in a few minutes.").arg(host),
                                QStringLiteral("Or use device auto or cpu, which run on the pod's processor meanwhile.")));
            return false;
        }
        if (n.addon.since == 0)
            n.addon.since = now().toMSecsSinceEpoch();
        if (n.addon.waitFrom == 0)
            n.addon.waitFrom = now().toMSecsSinceEpoch();
        if (!gate) { // installing
            const QString text = addon->statusText();
            if (text != n.addon.shown) {
                n.addon.shown = text;
                progress(path, 0.0, QStringLiteral("addon"), text, n.mapped ? n.cursor : -1);
            }
            if (now().toMSecsSinceEpoch() - n.addon.since > qint64(PairOptions().addonMaxSeconds + 120) * 1000) {
                failed(n, nodeError(QStringLiteral("onnx_addon_timeout"), QStringLiteral("The ONNX CUDA add-on on %1 is still installing after too long. This step needs it.").arg(host)));
                return false;
            }
            again();
            return false;
        }
        // Offer: it did not install, and a yes could. The reason is the last install's own words (curl's), said once after the sentence.
        const QString reason = addon->reason().trimmed();
        const QString missing = QStringLiteral("%1 has no ONNX CUDA add-on, and this step needs it.").arg(host) +
                                (reason.isEmpty() ? QString() : QStringLiteral(" Last install: %1%2").arg(reason, reason.endsWith(QLatin1Char('.')) ? QString() : QStringLiteral(".")));
        if (n.addon.declined || m_addonDeclined.contains(host)) {
            if (!cuda)
                return true; // device auto: a no means the processor, as for a host without the add-on
            failed(n, nodeError(QStringLiteral("onnx_addon_missing"), missing, QStringLiteral("Install it from Settings > Providers, or run this step on a host that has it.")));
            return false;
        }
        if (n.addon.asked) { // the answer has not come: the person has the question
            again();
            return false;
        }
        if (!m_env.offerAddon) { // no one to ask (the command line)
            if (!cuda)
                return true; // device auto: the helper runs it on the processor and says why in its log, as before the add-on
            const bool pod = m_providers.at(n.instance).instance.type == QLatin1String("runpod");
            failed(n, nodeError(QStringLiteral("onnx_addon_missing"), missing,
                                pod ? QStringLiteral("Run `fugue runpod start --provider %1` to install it on the running pod (nothing more is rented), or use device auto or cpu.").arg(shellArgument(host))
                                    : QStringLiteral("Run `fugue pair --ssh %1 --upgrade` to install it, or use device auto or cpu.").arg(shellArgument(host))));
            return false;
        }
        n.addon.asked = true;
        const QPointer<Scheduler> self(this);
        m_env.offerAddon(host, onnxAddonOfferText({host}, cuda), [self, path, addon, host](bool yes) {
            if (!self)
                return;
            QMetaObject::invokeMethod(self, [self, path, addon, host, yes] {
                NodeRun &node = self->m_nodes[path];
                node.addon.asked = false;
                if (!yes) {
                    node.addon.declined = true;
                    self->m_addonDeclined.insert(host); // the run's next node on this host does not ask again
                }
                else if (!addon->retry() && addon->gate() == HostAddon::Gate::Offer)
                    node.addon.declined = true; // nothing to install it with (the pod went away): the node fails as for a no
                node.addon.since = self->now().toMSecsSinceEpoch();
            }, Qt::QueuedConnection);
        });
        again();
        return false;
    }

    // --- provider jobs ---

    void submit(const QString &path, const Result<JobRequest> &made) {
        NodeRun &n = m_nodes[path];
        if (!made)
            return failed(n, made.error());
        if (m_cancel->load())
            return failed(n, nodeError(QStringLiteral("cancelled"), QStringLiteral("The run was cancelled.")));
        if (!addonAllows(n, path, made))
            return;
        JobRequest request = made.value();
        request.outputDir = n.mapped ? itemDir(n, n.cursor) : n.workDir;
        request.keepOutputs = keepsOutputs(n);
        n.context = request.params.value(QStringLiteral("context"));
        n.contextKnown = true;
        n.asked = request;
        n.said = JobStatus();
        n.text.restart = n.text.restart || !n.text.shown.isEmpty() || !n.text.stage.isEmpty();
        n.text.shown.clear();
        n.text.stage.clear();
        n.text.seen = request.capability == QLatin1String("text.generate") ? answersSeen(n) : QList<double>();
        if (n.link && n.link->items > 0) { // an item sent early: taken over when it is the request these inputs make, else dropped and sent again
            for (int i = 0; i < n.link->jobs.size(); ++i) {
                if (n.link->jobs.at(i).item != n.cursor)
                    continue;
                const EarlyJob early = n.link->jobs.at(i);
                n.link->jobs.removeAt(i);
                const bool same = early.built && !early.job.isEmpty() && !early.cancelled && n.selection && n.link->selection.instance == n.selection->instance &&
                                  n.link->selection.engine == n.selection->engine && readsHold(early, n.items.at(n.cursor).inputs) && earlyJobLives(n, early) && sameRequest(early.request, request);
                if (same) {
                    n.job.clear();
                    n.jobOver = false;
                    n.progressFrom = request.progressFrom;
                    n.progressSpan = request.progressSpan;
                    return submitted(path, Result<QString>(early.job));
                }
                dropEarly(*n.link, early);
                break;
            }
            if (n.link->jobs.isEmpty() && !n.link->sending) { // nothing left that a later item could take over
                n.link.reset();
                n.predictedValid = false;
            }
        } else if (n.link) { // sent early (linked jobs): taken over when it is the request these inputs make, else dropped and sent again
            const EarlyJob &early = n.link->jobs.first();
            if (n.link->items == 0 && early.built && !early.job.isEmpty() && n.selection && n.link->selection.instance == n.selection->instance &&
                n.link->selection.engine == n.selection->engine && readsHold(early, n.inputs) && earlyJobLives(n, early) && sameRequest(early.request, request)) {
                const QString linkedJob = early.job;
                n.link.reset();
                n.progressFrom = request.progressFrom;
                n.progressSpan = request.progressSpan;
                return submitted(path, Result<QString>(linkedJob));
            }
            dropLink(n, true);
        }
        n.job.clear();
        n.jobOver = false;
        n.progressFrom = request.progressFrom;
        n.progressSpan = request.progressSpan;
        // A kernel with nothing to ask the provider for (Detail Regions with no box) says so with
        // no capability: its next() and outputs() follow at once, as after a job that finished.
        if (request.capability.isEmpty())
            return jobResult(path, JobResult({}, {}, QJsonObject{{"seconds", 0.0}}), false); // a step with no job takes no time on a worker and costs nothing
        const QPointer<Scheduler> self(this);
        n.submitting = true; // until its id comes back
        m_providers.at(n.instance).provider->submit(request, [self, path](const Result<QString> &job) {
            if (self)
                self->submitted(path, job);
        });
    }

    // Whether every node that reads `n` runs on the same host (#735): each is a provider node pinned to `n`'s instance (its own pin, or
    // the workflow's Run on), so `n`'s stage files may stay there and go to them by reference. A reader that runs anywhere else, a sink
    // or no reader at all keeps the files coming here, as before. A guess about a reader that ends elsewhere costs a download, never a
    // wrong result (startNode fetches a kept file for a job that does not run on its host).
    bool keepsOutputs(const NodeRun &n) const {
        if (!n.providerKernel || !n.providerKernel->keepsOnHost() || !n.selection || n.selection->sharesFilesystem || n.instance < 0 ||
            m_providers.at(n.instance).instance.address.isEmpty())
            return false;
        bool any = false;
        for (const NodeRun &reader : m_nodes) {
            if (!reader.dependencies.contains(n.path))
                continue;
            any = true;
            const QString pin = !reader.node->provider.isEmpty() ? reader.node->provider
                                : reader.node->runOn != QLatin1String("local") ? reader.node->runOn : QString();
            if (!reader.providerKernel || pin != n.selection->instance)
                return false;
        }
        return any;
    }

    void submitted(const QString &path, const Result<QString> &job) {
        NodeRun &n = m_nodes[path];
        n.submitting = false;
        if (!job)
            return failed(n, job.error());
        n.job = job.value();
        n.costOpen = true;
        if (n.mapped && n.cursor >= 0)
            n.items[n.cursor].job = n.job;
        const QString id = jobId(n.instance, n.job);
        m_jobs.insert(id, path);
        later([this] { advance(); }); // a node that reads this one's output can be sent to the host now (linked jobs)
        if (m_cancel->load())
            m_providers.at(n.instance).provider->cancel(n.job, [](const Result<QString> &) {});
        // A status that came before the job id did.
        if (m_early.contains(id))
            jobStatus(n.instance, n.job, m_early.take(id));
    }

    static QString jobId(int instance, const QString &job) { return QString::number(instance) + QLatin1Char('/') + job; }

    void jobStatus(int instance, const QString &job, const JobStatus &status) {
        const QString id = jobId(instance, job);
        if (m_forgotten.contains(id)) // the cancel of an early job answers later: nothing is kept for it
            return;
        if (!m_jobs.contains(id)) {
            m_early.insert(id, status);
            for (const NodeRun &node : std::as_const(m_nodes))
                if (node.link && node.instance == instance &&
                    std::any_of(node.link->jobs.cbegin(), node.link->jobs.cend(), [&](const EarlyJob &early) { return early.job == job; })) // a linked job's turn, or its files are sent
                    return later([this] { advance(); });
            return;
        }
        const QString path = m_jobs.value(id);
        NodeRun &n = m_nodes[path];
        if (n.phase != Phase::Running || n.job != job || n.jobOver)
            return;
        if (!status.isTerminal()) {
            // Words of the answer come many times a second and are no progress of their own.
            const bool moved = status.state != n.said.state || status.progress != n.said.progress || status.stage != n.said.stage ||
                               status.message != n.said.message || (status.text == n.said.text && status.reasoned == n.said.reasoned);
            n.said = status;
            if (!status.text.isEmpty() || status.reasoned)
                textSoon(n);
            if (status.state == QLatin1String("running") && moved)
                progress(path, n.progressFrom + n.progressSpan * status.progress, status.stage, status.message, n.mapped ? n.cursor : -1);
            if (!status.preview.isEmpty()) {
                const QString file = (n.mapped ? itemDir(n, n.cursor) : n.workDir) + QStringLiteral("/preview.png");
                QFile preview(file);
                const bool written = preview.open(QIODevice::WriteOnly) && preview.write(status.preview) == status.preview.size();
                preview.close(); // flushed before anyone reads the file
                if (written)
                    this->preview(path, QJsonObject{{"path", file}, {"format", "png"}});
            }
            return;
        }
        n.jobOver = true;
        m_jobs.remove(id);
        if (status.state == QLatin1String("error") || status.state == QLatin1String("cancelled"))
            recordCost(n, status.notBilled ? CostRecord::free() : CostRecord::unknownJob()); // sent, and it did not come back: unknown unless the vendor does not bill it
        if (status.state == QLatin1String("error")) {
            Error error = status.error;
            if (error.code.isEmpty())
                error = nodeError(QStringLiteral("node_failed"), QStringLiteral("The provider's job failed."));
            return failed(n, error);
        }
        if (status.state == QLatin1String("cancelled"))
            return failed(n, nodeError(QStringLiteral("cancelled"), QStringLiteral("The provider's job was cancelled.")));
        const QPointer<Scheduler> self(this);
        m_providers.at(instance).provider->result(job, [self, path](const Result<JobResult> &result) {
            if (self)
                self->jobResult(path, result);
        });
    }

    // Whether the node's provider bills for its jobs (billsPerJob, the estimate's test): this computer's own models, a host, the helper, RunPod and a
    // module that runs here and states no price bill nothing.
    bool bills(const NodeRun &n) const {
        if (n.instance < 0)
            return false;
        const Result<Description> &said = m_candidates.at(n.instance).description;
        return billsPerJob(m_providers.at(n.instance).instance, said.ok() ? &said.value() : nullptr);
    }

    // `cost` as run.json says it: a job sent and not recorded yet (`open`) counts as unknown, so a run whose worker dies with a paid job in flight,
    // closed from outside (RunFolder::finish copies run.json's total), says "at least", never too little with no word of it.
    CostRecord costShown(const NodeRun &n, CostRecord cost, bool open) const {
        if (open && n.costOpen && bills(n))
            cost.add(CostRecord::unknownJob());
        return cost;
    }

    // A paid job's cost goes to its node and, for a mapped node, to the item in flight (#403). Nothing for a node that bills nothing here.
    // Never called for a cache hit: no job went out.
    void recordCost(NodeRun &n, const CostRecord &cost) {
        n.costOpen = false;
        if (!bills(n))
            return;
        n.cost.add(cost);
        if (n.mapped && n.cursor >= 0 && n.cursor < n.items.size())
            n.items[n.cursor].cost.add(cost);
    }

    // The cost of a job that came back: the price of its model applied to what it used (costOfJob); a model with no price is unknown, never zero.
    CostRecord costOfResult(const NodeRun &n, const JobResult &job) const {
        if (!n.selection || !n.selection->model.price)
            return CostRecord::unknownJob();
        return CostRecord::ofJob(costOfJob(*n.selection->model.price, n.selection->model.defaults, job.used), job.stats.value(QStringLiteral("usage")).toObject());
    }

    // `paid`: the result of a job that went out; false for a step that had nothing to ask a provider for.
    void jobResult(const QString &path, const Result<JobResult> &result, bool paid = true) {
        NodeRun &n = m_nodes[path];
        if (!result) {
            if (paid)
                recordCost(n, CostRecord::unknownJob()); // the job ended and its result did not come: it may well be billed
            return failed(n, result.error());
        }
        const auto kernel = n.providerKernel;
        const NodeContext context = contextFor(n, n.mapped ? n.cursor : -1);
        const Selection selection = *n.selection;
        const JobResult job = result.value();
        if (paid)
            recordCost(n, costOfResult(n, job));
        if (job.stats.value(QStringLiteral("seconds")).isDouble())
            n.jobSeconds += job.stats.value(QStringLiteral("seconds")).toDouble();
        else
            n.jobSecondsMissing = true;
        // What a text model wrote and how fast, for the time estimate of a node that has not run on that model yet (#837).
        if (const double tokens = job.stats.value(QStringLiteral("tokens")).toDouble(), rate = job.stats.value(QStringLiteral("tokens_per_second")).toDouble();
            tokens > 0 && rate > 0 && m_env.times) {
            m_times.append({textTokensKey(n.type->id), tokens});
            m_times.append({textRateKey(n.selection->instance, n.selection->model.handle.value(QStringLiteral("name")).toString()), rate});
        }
        if (m_env.times)
            if (const std::optional<bool> thought = kernel->thoughtUnmarked(job))
                m_times.append({thinkingKey(n), *thought ? 1.0 : 0.0});
        FileHashes *hashes = m_env.hashes;
        m_pool.start([this, kernel, context, selection, job, path, hashes] {
            // A node of several jobs (ProviderKernel::next) goes on with the next one.
            const Result<std::optional<JobRequest>> more =
                guarded<std::optional<JobRequest>>([&] { return kernel->next(context, selection, job); });
            if (!more || more.value()) {
                const Result<JobRequest> request = more ? Result<JobRequest>(*more.value()) : Result<JobRequest>(more.error());
                later([this, path, request] { submit(path, request); });
                return;
            }
            const Result<Values> outputs = filed(guarded<Values>([&]() -> Result<Values> {
                                                     Result<Values> made = kernel->outputs(context, selection, job);
                                                     if (made) // a stage file kept on the host is named with the host's engine id
                                                         for (Value &value : made.value())
                                                             value = stampedRemote(value, selection.engine);
                                                     return made;
                                                 }),
                                                 context.workDir, *hashes);
            later([this, path, outputs] { returned(path, outputs); });
        });
    }

    // --- finishing a node ---

    void release(NodeRun &n) {
        if (n.holdsCpu)
            --m_cpuRunning;
        if (n.holdsGpu)
            m_gpuBusy = false;
        if (n.holdsInstance)
            --m_busy[n.instance];
        n.holdsCpu = n.holdsGpu = n.holdsInstance = false;
    }

    // A kernel or a provider phase came back.
    void returned(const QString &path, const Result<Values> &result) {
        NodeRun &n = m_nodes[path];
        if (n.mapped)
            return returnedItem(path, n.cursor, result);
        if (!result)
            return failed(n, result.error());
        // A kernel's warnings are the run's, on this node (run.done, run.json).
        for (Error warning : result.warnings()) {
            warning.severity = Error::Severity::Warning;
            warning.node = n.path;
            m_outcome.errors.append(warning);
        }

        Values outputs = result.value();
        // A randomized input is also a "value used" output (10.1): when the
        // node type has an output of the same name, it carries the value.
        for (auto it = n.autoValues.begin(); it != n.autoValues.end(); ++it)
            if (n.type->output(it.key()) && outputs.value(it.key()).isEmpty())
                outputs.insert(it.key(), Value(it.value()));
        Error bad;
        if (!checkOutputs(n, outputs, bad))
            return failed(n, bad);

        const Result<Values> stored = m_env.cache->store(n.key, n.type->id, outputs, n.workDir, usedBy(n), *m_env.hashes, madeWith(n));
        if (!stored)
            return failed(n, stored.error());

        if (m_env.models) {
            // A provider's server now holds this model; a kernel's own
            // models were just used.
            for (const QString &model : std::as_const(n.models)) {
                if (n.providerKernel)
                    m_env.models->put(model);
                else
                    m_env.models->touch(model);
            }
        }
        release(n);
        settleBudget(n);
        n.phase = Phase::Finished;
        n.state = NodeState::Cached;
        n.outputs = stored.value();
        n.shown = shownBy(n);
        m_outcome.ran.append(n.path);
        const double seconds = ranSeconds(n);
        recordTime(n, seconds, n.sentEarly);
        emitEvent(withCost(withShown(withKey({{"event", "node.done"}, {"node", n.path}, {"outputs", valuesJson(n.outputs)}, {"seconds", seconds}}, n.key),
                                     n.shown),
                           n.cost));
        advance();
    }

    // What a sink shows: its inputs as resolved (Preview's whole result; Compare Images' A and B
    // beside its outputs). Other nodes show nothing of their own (their outputs are what they have).
    static QJsonObject shownBy(const NodeRun &n) {
        if (!n.node || !n.node->sink)
            return {};
        Values shown = n.inputs;
        if (n.type && !n.type->shows.isEmpty())
            for (auto it = shown.begin(); it != shown.end();)
                it = n.type->shows.contains(it.key()) ? std::next(it) : shown.erase(it);
        return valuesJson(shown);
    }

    bool checkOutputs(const NodeRun &n, Values &outputs, Error &bad) const {
        auto wrong = [&](const QString &output, const QString &message) {
            bad = nodeError(QStringLiteral("node_bad_output"), message);
            bad.output = output;
            return false;
        };
        for (auto it = outputs.begin(); it != outputs.end(); ++it)
            if (!n.type->output(it.key()))
                return wrong(it.key(), QStringLiteral("The node returned an output it does not declare: %1.").arg(it.key()));
        for (const OutputSpec &spec : n.type->outputs) {
            Value value = outputs.value(spec.name);
            if (value.isEmpty()) {
                if (!spec.optional)
                    return wrong(spec.name, QStringLiteral("The node returned nothing for output %1.").arg(spec.name));
                outputs.remove(spec.name);
                continue;
            }
            if (spec.type.list && !value.isList()) {
                value = Value::list({value});
                outputs.insert(spec.name, value);
            }
            // An "any" output that follows a list (a Switch of lists) holds one: its items are checked, not the list.
            const QList<Value> items = spec.type.list || (spec.type.type.isAny() && value.isList()) ? value.items() : QList<Value>{value};
            for (const Value &item : items)
                if (!fits(item, spec.type.type))
                    return wrong(spec.name, QStringLiteral("Output %1 is not %2.").arg(spec.name, spec.type.toString()));
        }
        return true;
    }

    // A running node came back with an error.
    void failed(NodeRun &n, Error error) {
        // The item in flight is the one that failed (2.7): the error names it, once.
        if (n.mapped && n.cursor >= 0 && error.item < 0)
            error = itemError(n, n.cursor, error);
        if (n.providerKernel && !n.workDir.isEmpty())
            n.providerKernel->abandon(contextFor(n, n.mapped ? n.cursor : -1));
        const bool lane = n.holdsGpu || n.holdsInstance;
        const bool gpu = n.holdsGpu;
        const bool heldCpu = n.holdsCpu, heldInstance = n.holdsInstance;
        release(n);
        if (m_cancel->load()) {
            skip(n, QStringLiteral("cancelled"));
        } else if (error.code == QLatin1String("out_of_memory") && lane && m_env.models && !dropModel(n).isEmpty()) {
            // 9.3: drop the least recently used model, not everything, and
            // try again.
            if (n.mapped && n.cursor >= 0)
                n.items[n.cursor].job.clear(); // the job that ran out of memory is not read any more: its item is sent again
            producerRunsAgain(n);
            n.resume = n.mapped && n.started.isValid();
            if (n.mapped) { // the node keeps its lane across the retry: nothing else runs between two of its items (2.7)
                if (heldCpu) {
                    ++m_cpuRunning;
                    n.holdsCpu = true;
                }
                if (gpu) {
                    m_gpuBusy = true;
                    n.holdsGpu = true;
                }
                if (heldInstance) {
                    ++m_busy[n.instance];
                    n.holdsInstance = true;
                }
            }
            n.phase = Phase::Ready;
        } else if (error.code == QLatin1String("out_of_memory") && gpu) {
            fail(n, withMemoryHolders(error));
        } else if (error.code == QLatin1String("waiting_for_you")) {
            wait(n, error);
        } else if (error.code == QLatin1String("blob_missing") && remakeKept(n, error)) {
            // the nodes that made its kept inputs run again; it waits for them
        } else {
            fail(n, error);
        }
        advance();
    }

    // A job's host no longer has a stage file it kept for this node (its lease ended in a long wait, or room was made): the nodes that
    // made those files run again in this run, once, and this node waits for them, with the warning kept_result_missing. False when
    // no node of this run made them (the error stands).
    bool remakeKept(NodeRun &n, const Error &error) {
        // A mapped node reads one item's inputs at a time: the item in flight is the one that lost its file, and each item is remade once.
        const bool ofItem = n.mapped && n.cursor >= 0 && n.cursor < n.items.size();
        if (ofItem ? n.remadeItems.contains(n.cursor) : n.remade)
            return false;
        QList<QJsonObject> kept;
        for (const Value &value : std::as_const(ofItem ? n.items.at(n.cursor).inputs : n.inputs))
            remoteHandles(value, kept);
        QStringList blobs;
        for (const QJsonObject &handle : std::as_const(kept))
            blobs.append(handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("blob")).toString());
        QStringList makers;
        for (const QString &dep : std::as_const(n.dependencies)) {
            const NodeRun &d = *m_nodes.constFind(dep);
            QList<QJsonObject> made;
            for (const Value &value : d.outputs)
                remoteHandles(value, made);
            for (const QJsonObject &handle : std::as_const(made))
                if (blobs.contains(handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("blob")).toString()) && !makers.contains(dep))
                    makers.append(dep);
        }
        if (makers.isEmpty())
            return false;
        for (const QString &maker : std::as_const(makers)) {
            const NodeRun &d = *m_nodes.constFind(maker);
            if (d.phase != Phase::Finished || !d.selection || d.instance < 0 || !d.providerKernel)
                return false;
        }
        if (ofItem)
            n.remadeItems.insert(n.cursor);
        else
            n.remade = true;
        for (const QString &maker : std::as_const(makers)) {
            NodeRun &d = m_nodes[maker];
            Error warning = nodeError(QStringLiteral("kept_result_missing"),
                                      QStringLiteral("%1 no longer has the result of %2 that %3 reads (%4).").arg(d.selection->instance, maker, n.path, error.message),
                                      QStringLiteral("The node runs again."));
            warning.severity = Error::Severity::Warning;
            warning.node = maker;
            m_outcome.errors.append(warning);
            d.state = NodeState::Stale;
            d.outputs.clear();
            // A mapped maker makes again the items whose files are gone, and no other (2.7).
            for (ItemRun &item : d.items) {
                QList<QJsonObject> made;
                for (const Value &value : item.outputs)
                    remoteHandles(value, made);
                const bool gone = std::any_of(made.cbegin(), made.cend(), [&](const QJsonObject &handle) {
                    return blobs.contains(handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("blob")).toString());
                });
                if (gone) {
                    item.state = ItemState::Pending;
                    item.outputs.clear();
                    item.job.clear();
                }
            }
            if (d.mapped) {
                d.toRun = int(std::count_if(d.items.cbegin(), d.items.cend(), [](const ItemRun &item) { return item.state == ItemState::Pending; }));
                d.ranItems = 0;
                d.cursor = -1;
            }
            producerRunsAgain(d);
            if (const std::optional<Error> outside = outsideLane(d)) { // made again where this run may not go (a lane)
                fail(d, *outside);
                continue;
            }
            d.phase = Phase::Ready;
        }
        producerRunsAgain(n);
        n.phase = Phase::Waiting; // prepared again once they are done: its inputs are their new files
        n.job.clear();
        return true;
    }

    void fail(NodeRun &n, Error error) {
        dropLink(n);
        if (error.code.isEmpty())
            error.code = QStringLiteral("node_failed");
        error.node = n.path;
        // A mapped node stops at its first failed item: that one is the error, the ones after it did not run (2.7).
        for (int i = 0; i < n.items.size(); ++i)
            if (n.items.at(i).state == ItemState::Pending)
                n.items[i].state = i == error.item ? ItemState::Error : ItemState::NotRun;
        settleBudget(n);
        n.phase = Phase::Finished;
        n.state = NodeState::Error;
        n.error = error;
        m_outcome.errors.append(error);
        QJsonObject event{{"event", "node.error"}, {"node", n.path}, {"error", error.toJson()}};
        if (const QString host = offMachinePlace(n); !host.isEmpty())
            event.insert("host", host);
        emitEvent(withCost(event, n.cost));
    }

    // The instance off this computer the node's job went to (a paired or SSH host, a pod, a service), so a failure says where it was; empty
    // when it went to this computer or nowhere.
    QString offMachinePlace(const NodeRun &n) const {
        if (!n.selection)
            return {};
        for (const ProviderEntry &entry : m_providers)
            if (entry.instance.name == n.selection->instance)
                return placementOf(entry.instance) == Placement::ThisMachine ? QString() : entry.instance.name;
        return {};
    }

    void skip(NodeRun &n, const QString &reason) {
        dropLink(n);
        release(n); // a mapped node cancelled while it waits to retry still holds its lane
        for (ItemRun &item : n.items)
            if (item.state == ItemState::Pending)
                item.state = ItemState::NotRun;
        settleBudget(n);
        n.phase = Phase::Finished;
        n.state = NodeState::Skipped;
        n.reason = reason;
        emitEvent({{"event", "node.skipped"}, {"node", n.path}, {"reason", reason}});
    }

    // A Pause or Choose Images has no answer (#784): the run ends at the node. It is skipped, not failed, so the run's status stays ok, and
    // what follows is skipped with the same reason. Nothing is cached for it: its answer, once given, changes its key.
    void wait(NodeRun &n, const Error &error) {
        dropLink(n);
        n.phase = Phase::Finished;
        n.state = NodeState::Skipped;
        n.reason = QStringLiteral("waiting_for_you");
        n.held = error.valid;
        n.shown = shownBy(n);
        m_outcome.waiting.append(n.path);
        // What this run drew for the nodes before it (a randomized seed, run.json `auto`): a client that resumes writes these back as
        // overrides, so Continue makes the pictures that were looked at and not new ones.
        QJsonObject resolved;
        QSet<QString> seen;
        QStringList pending = n.dependencies; // the node's own values (its answer) are not what was drawn before it
        while (!pending.isEmpty()) {
            const QString path = pending.takeLast();
            if (seen.contains(path))
                continue;
            seen.insert(path);
            const NodeRun &at = m_nodes[path];
            if (!at.autoValues.isEmpty())
                resolved.insert(path, at.autoValues);
            pending += at.dependencies;
        }
        QJsonObject event{{"event", "node.waiting"}, {"node", n.path}, {"held", n.held}};
        if (!resolved.isEmpty())
            event.insert("auto", resolved);
        emitEvent(withShown(event, n.shown));
    }

    void stale(NodeRun &n) {
        dropLink(n);
        n.phase = Phase::Finished;
        n.state = NodeState::Stale;
    }

    void hit(NodeRun &n, const Values &outputs, NodeState state) {
        dropLink(n); // a node sent early whose result was cached after all: its job is not needed
        n.phase = Phase::Finished;
        n.state = state;
        n.outputs = outputs;
        n.shown = n.mapped ? joinShown(n) : shownBy(n);
        QJsonObject event = withKey({{"event", "node.cached"}, {"node", n.path}, {"outputs", valuesJson(outputs)}}, n.key);
        if (state == NodeState::Frozen)
            event.insert("frozen", true); // its frozen result (10.4), so the canvas shows it frozen
        emitEvent(withShown(event, n.shown));
    }

    // The sizes the check reports for a node: its kernel's prediction, but the real size of a picture the node already has (a cached
    // or frozen result is the truth, and the prediction can differ from it: #671).
    PictureSizes shownSizes(const NodeRun &n) const {
        PictureSizes sizes = n.sizes;
        if (m_dry)
            for (auto output = n.outputs.cbegin(); output != n.outputs.cend(); ++output)
                if (const Value &value = output.value();
                    value.isMedia() && value.media().type() == MediaType::Image && value.media().width() > 0)
                    sizes.insert(output.key(), QSize(value.media().width(), value.media().height()));
        return sizes;
    }

    void finish() {
        bool anyError = false;
        bool anyCancelled = false;
        for (const QString &path : std::as_const(m_order)) {
            const NodeRun &n = m_nodes[path];
            m_outcome.states.insert(path, n.state);
            if (!n.key.isEmpty())
                m_outcome.keys.insert(path, n.key);
            if (!n.outputs.isEmpty())
                m_outcome.outputs.insert(path, n.outputs);
            if (const PictureSizes sizes = shownSizes(n); !sizes.isEmpty())
                m_outcome.sizes.insert(path, sizes);
            anyError = anyError || n.state == NodeState::Error;
            anyCancelled = anyCancelled || (n.state == NodeState::Skipped && n.reason == QLatin1String("cancelled"));
        }
        m_outcome.status = anyCancelled ? RunStatus::Cancelled : anyError ? RunStatus::Failed : RunStatus::Ok;
        m_finished = true;
        if (!m_dry) {
            if (m_env.times)
                m_env.times->recordAll(m_times); // before run.done: whoever waits for the run's end reads them
            writeState(); // every node's last state
            const QJsonObject done = m_folder->finish(m_outcome.status, m_outcome.errors, now());
            if (onEvent)
                onEvent(done);
            m_env.hashes->save();
            // No eviction here: the run still holds the result store shared (rw_lock.h), which keeps eviction out. Whoever
            // started the run evicts after it let that go (ResultCache::evictAtRunEnd).
        }
        if (onFinished)
            onFinished();
    }

    const CompiledGraph m_graph;
    std::optional<RunFolder> m_folder;
    const RunEnvironment m_env;
    const RunOptions m_options;
    const bool m_dry;
    const QList<ProviderEntry> m_providers; // the registry's, as they were when the run was made

    std::shared_ptr<std::atomic<bool>> m_cancel;
    QThreadPool m_pool;
    QStringList m_order;
    QMap<QString, NodeRun> m_nodes;
    QSet<QString> m_addonDeclined; // hosts whose ONNX CUDA add-on the person declined in this run: the next node on one fails without asking
    QList<Candidate> m_candidates;
    std::optional<Holder> m_holder; // the workflow file, when a node of the run is frozen (10.4)
    int m_describing = 0;
    QHash<QString, QString> m_jobs;    // "<instance>/<job>" -> node
    QHash<QString, JobStatus> m_early; // statuses of jobs not yet known by id
    QSet<QString> m_forgotten;         // jobs cancelled or dropped before their node took them over: their later statuses are ignored

    QSet<int> m_linkWarned; // the hosts whose linked jobs are off, said once
    int m_linkToken = 0;

    int m_cpuSlots = 1;
    int m_cpuRunning = 0;
    bool m_gpuBusy = false;
    QList<int> m_busy; // per provider instance: the nodes that hold it, a running node and the linked ones waiting behind it

    bool m_advancing = false;
    bool m_again = false;
    bool m_startedRun = false;
    bool m_finished = false;
    struct PendingSettle {
        QString token;
        NanoUsd keep = 0;
        int unknown = 0;
    };
    QList<PendingSettle> m_pendingSettles; // what the ledger has not taken yet (#403 part 4)
    QDateTime m_startTime;
    RunOutcome m_outcome;
    QList<QPair<QString, double>> m_times; // the key and per-item seconds of each node that ended, for RunTimes (#603)
};

} // namespace

class Run::Private {
public:
    std::unique_ptr<Scheduler> scheduler;
    QString id;
};

Run::Run(const CompiledGraph &graph, const RunFolder &folder, const RunEnvironment &environment,
         const RunOptions &options, QObject *parent)
    : QObject(parent), d(std::make_unique<Private>()) {
    qRegisterMetaType<fugue::RunOutcome>();
    d->id = folder.id();
    d->scheduler = std::make_unique<Scheduler>(graph, folder, environment, options, false);
    d->scheduler->onEvent = [this](const QJsonObject &event) { emit emitted(event); };
    d->scheduler->onFinished = [this] { emit finished(d->scheduler->outcome()); };
}

Run::~Run() = default;

QString Run::id() const { return d->id; }

bool Run::isFinished() const { return d->scheduler->finished(); }

RunOutcome Run::outcome() const { return d->scheduler->outcome(); }

void Run::start() { d->scheduler->start(); }

void Run::cancel() { d->scheduler->cancel(); }

RunOutcome runGraph(const CompiledGraph &graph, const RunFolder &folder, const RunEnvironment &environment,
                    const RunOptions &options, const std::atomic<bool> *cancel) {
    Run run(graph, folder, environment, options);
    QEventLoop loop;
    QObject::connect(&run, &Run::finished, &loop, &QEventLoop::quit);
    QTimer poll;
    if (cancel) {
        poll.setInterval(100);
        QObject::connect(&poll, &QTimer::timeout, &run, [&run, cancel] {
            if (cancel->load())
                run.cancel();
        });
        poll.start();
    }
    run.start();
    if (cancel && cancel->load())
        run.cancel();
    if (!run.isFinished())
        loop.exec();
    return run.outcome();
}

void CheckAbort::abort() {
    m_aborted = true;
    if (m_quit)
        m_quit();
}

void CheckAbort::whileWaiting(std::function<void()> quit) {
    m_quit = std::move(quit);
    if (m_aborted && m_quit)
        m_quit();
}

namespace {

// What the kernels of the nodes no output needs say of their own values (#600): a run never reaches them, but the person who
// typed a bad formula into a node not yet wired should hear of it. Only the literals count; a link, an auto value or a list is
// not known here, so an input holding one is left out, as under validate.
GraphCheck checkUnusedNodes(const CompiledGraph &graph, const RunEnvironment &environment, const RunOptions &options) {
    GraphCheck found;
    if (!environment.registry || !environment.kernels)
        return found;
    for (auto it = graph.unused.cbegin(); it != graph.unused.cend(); ++it) {
        const NodeType *type = environment.registry->nodeTypeFor(it->type, it->version.major);
        const std::shared_ptr<NodeKernel> kernel = type ? environment.kernels->node(*type) : nullptr;
        // A provider node's kernel is asked too, as warnFromKernel asks it: its written values are wrong whoever serves it.
        const std::shared_ptr<ProviderKernel> provider = type && !kernel ? environment.kernels->provider(*type) : nullptr;
        if (!kernel && !provider)
            continue;
        NodeContext context;
        context.node = it.key();
        context.type = type;
        context.hashes = environment.hashes;
        context.registry = environment.registry;
        for (const InputSpec *spec : type->inputsOf(it->inputs)) {
            if (spec->lazy)
                continue;
            const auto written = it->inputs.constFind(spec->name);
            // A link, an auto value or a list is not known here, but a linked input is not a missing one.
            if (written != it->inputs.constEnd() && !written->isEmpty() && written->kind() != InputValue::Kind::Literal
                && written->kind() != InputValue::Kind::Resource)
                context.linkedInputs.insert(spec->name);
            Value value;
            if (written == it->inputs.constEnd() || written->isEmpty()) {
                if (!spec->defaultValue.isUndefined())
                    value = Value(spec->defaultValue);
            } else if (written->kind() == InputValue::Kind::Literal) {
                value = Value(written->literal());
            } else if (written->kind() == InputValue::Kind::Resource) {
                value = Value(written->handle());
            }
            if (value.isEmpty())
                continue;
            // A path is read as a run reads it; one that cannot be placed (an unsaved workflow's relative file) is the run's to report.
            if (isPathLiteral(*spec, value)) {
                const Result<QString> located = normalisedPath(*spec, value.text(), options);
                if (!located)
                    continue;
                value = Value(located.value());
            }
            context.inputs.insert(spec->name, value);
        }
        for (const Error &error : kernel ? kernel->check(context) : provider->check(context))
            sortFinding(error, it.key(), found.warnings, found.checkErrors);
    }
    return found;
}

} // namespace

GraphCheck checkGraph(const CompiledGraph &graph, const RunEnvironment &environment, const RunOptions &options,
                      CheckAbort *abort) {
    Scheduler scheduler(graph, std::nullopt, environment, options, true);
    QEventLoop loop;
    scheduler.onFinished = [&loop] { loop.quit(); };
    if (abort)
        abort->m_quit = [&loop] { loop.quit(); };
    const auto disarm = qScopeGuard([abort] {
        if (abort)
            abort->m_quit = nullptr;
    });
    if (!(abort && abort->m_aborted))
        scheduler.start();
    if (!scheduler.finished() && !(abort && abort->m_aborted))
        loop.exec();
    GraphCheck check;
    check.aborted = !scheduler.finished();
    check.states = scheduler.outcome().states;
    check.keys = scheduler.outcome().keys;
    check.routes = scheduler.outcome().routes;
    check.pins = scheduler.outcome().pins;
    check.unplaced = scheduler.outcome().unplaced;
    check.warnings = scheduler.outcome().errors;
    check.checkErrors = scheduler.outcome().checkErrors;
    check.sizes = scheduler.outcome().sizes;
    check.items = scheduler.outcome().items;
    check.itemTotals = scheduler.outcome().itemTotals;
    check.described = scheduler.described();
    check.library = scheduler.libraryRead();
    if (!check.aborted) {
        const GraphCheck unused = checkUnusedNodes(graph, environment, options);
        check.warnings += unused.warnings;
        check.checkErrors += unused.checkErrors;
    }
    return check;
}

} // namespace fugue
