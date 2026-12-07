#include "cli/process.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <limits>

#include "engine/cache_manager.h"
#include "engine/paths.h"
#include "engine/runpod.h"
#include "engine/runpod_provider.h"
#include "engine/rw_lock.h"
#include "engine/spend_ledger.h"

namespace fugue::cli {

namespace {

QString stampPath() {
    return stateDir() + QStringLiteral("/gc.stamp");
}

} // namespace

namespace {

bool sameInstance(const ProviderInstance &a, const ProviderInstance &b) {
    return a.name == b.name && a.type == b.type && a.address == b.address && a.key == b.key && a.enabled == b.enabled &&
           a.settings == b.settings;
}

} // namespace

Errors registerProviders(Registry &registry) {
    const Result<QList<ProviderInstance>> instances = loadProviderInstances(providersPath());
    if (!instances)
        return instances.errors();
    // An instance that has not changed keeps the provider it has: the window registers again at
    // each run's turn, and a new provider would end the helper the old one started, with the
    // models it holds (#382: Klein's DiT read again, 4 s, on every run).
    const QList<ProviderEntry> previous = registry.providers();
    Errors problems;
    for (const ProviderInstance &instance : instances.value()) { // a budget that cannot be one is no budget: said, not guessed (#403 part 4)
        if (const QString problem = monthlyBudgetProblem(instance); !problem.isEmpty()) {
            Error warning = makeError(QStringLiteral("invalid_document"), problem, QStringLiteral("Fix it in Settings > Providers, \"Monthly budget (USD)\"."));
            warning.severity = Error::Severity::Warning;
            problems << warning;
        }
    }
    QList<ProviderEntry> entries;
    for (const ProviderInstance &instance : instances.value()) {
        ProviderEntry entry;
        entry.instance = instance;
        // A pod's provider is its pod's: another pod at the same ssh address (another process replaced it) has its own key and host key.
        const QString podId = instance.type == QLatin1String("runpod") ? loadRunPodState(instance.name).podId : QString();
        const auto kept = std::find_if(previous.begin(), previous.end(), [&](const ProviderEntry &old) {
            const auto *pod = dynamic_cast<const RunPodSshHelper *>(old.provider.get());
            return old.provider && sameInstance(old.instance, instance) && (!pod || pod->podId() == podId);
        });
        if (instance.enabled && kept != previous.end()) {
            entry.provider = kept->provider;
        } else if (instance.enabled) {
            const Result<std::shared_ptr<Provider>> provider = createProvider(instance);
            if (provider) {
                entry.provider = provider.value();
            } else {
                for (Error problem : provider.errors()) {
                    problem.severity = Error::Severity::Warning;
                    problems << problem;
                }
            }
        }
        entries.append(entry);
    }
    const Errors refused = registry.setProviders(entries);
    return hasErrors(refused) ? refused : problems;
}

Process::Process(const Context &context) : Process(context, ResultCache::defaultRoot(), FileHashes::defaultPath()) {}

Process::Process(const Context &context, const QString &cacheRoot, const QString &hashesPath)
    : cache(cacheRoot), hashes(hashesPath), times(QFileInfo(hashesPath).absolutePath() + QStringLiteral("/run_times.json")) {
    cache.setLimit(CachePolicy::current().resultsBytes);
    environment.registry = &context.registry;
    environment.kernels = &context.kernels;
    environment.cache = &cache;
    environment.hashes = &hashes;
    environment.times = &times;
    environment.addons = HostAddons::shared().get(); // ssh hosts and pods whose ONNX CUDA add-on installs in the background (#997)
    noteRecordedPodAddons(*environment.addons);       // a pod's add-on as the process that put it there left it: a step that needs a missing one fails early
    // 8.10. Read only when a GPU node needs it, so a command that runs none sets up no Vulkan.
    environment.freeGpuMemoryMb = [this] {
        return gpu.freeMb().value_or(std::numeric_limits<qint64>::max()); // not measured: room enough
    };
    environment.gpuProcesses = [] { return fugue::gpuProcesses(); };
}

bool settleEvictionDue(const QString &resultsRoot) {
    ResultCache cache(resultsRoot);
    cache.setLimit(CachePolicy::current().resultsBytes);
    return cache.settleEvictDue();
}

void collectGarbageIfDue(const Context &context, const QString &resultsRoot) {
    const QString stamp = stampPath();
    const QFileInfo info(stamp);
    if (info.exists() && info.lastModified().secsTo(QDateTime::currentDateTime()) < 3600)
        return;
    // The engine lock is held here (the run's own turn, or `fugue run`'s worker), so this is the
    // cleaning of 10.6 without taking it: the result store's limit and garbage, and the ended runs.
    RwLock alone(RwLock::storePathFor(resultsRoot));
    if (!alone.tryExclusive())
        return; // no stamp: tried again at the next call
    CacheFolders folders;
    folders.results = resultsRoot;
    folders.runs = context.runsRoot;
    folders.queue = context.queueDir;
    CacheManager(folders).cleanupLocked(CachePolicy::current());
    QFile file(stamp);
    if (QDir().mkpath(info.path()) && file.open(QIODevice::WriteOnly))
        file.write(QDateTime::currentDateTimeUtc().toString(Qt::ISODate).toUtf8());
}

} // namespace fugue::cli
