#include "providers.h"

#include "engine/helper_provider.h"
#include "engine/cloudflare_provider.h"
#include "engine/fal_provider.h"
#include "engine/gemini_provider.h"
#include "engine/replicate_provider.h"
#include "engine/runpod_provider.h"
#include "engine/http_provider.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/provider_machine.h"
#include "engine/queue.h"
#include "engine/remote_consent.h"
#include "engine/remote_helper_provider.h"
#include "engine/ssh_session.h"
#include "omarchy_provider.h"
#include "engine/provider_module.h"

#include <algorithm>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QMutex>
#include <QSaveFile>
#include <QSet>
#include <QTimer>
#include <QUrl>

namespace fugue {

namespace {


Error invalid(const QString &message) {
    return makeError(QStringLiteral("invalid_document"), message,
                         QStringLiteral("Fix %1.").arg(providersFilePath()));
}

QString modelName(const QJsonObject &handle) {
    const QString name = handle.value("name").toString();
    return name.isEmpty() ? handle.value("hash").toString() : name;
}

bool hasProperties(const OfferedModel &model, const QJsonObject &required) {
    for (auto it = required.begin(); it != required.end(); ++it) {
        const QJsonValue offered = model.properties.value(it.key());
        if (it.value().isArray()) {
            const QJsonArray have = offered.toArray();
            for (const QJsonValue &item : it.value().toArray())
                if (!have.contains(item))
                    return false;
        } else if (offered != it.value()) {
            return false;
        }
    }
    return true;
}

struct Match {
    const Candidate *candidate;
    const OfferedModel *model;
};

// Joins names as "A", "A or B", "A, B or C".
QString either(const QStringList &names) {
    if (names.size() < 2)
        return names.join(QString());
    return names.mid(0, names.size() - 1).join(QStringLiteral(", ")) + QStringLiteral(" or ") +
           names.last();
}

void appendUnique(QStringList &list, const QString &item) {
    if (!item.isEmpty() && !list.contains(item))
        list.append(item);
}

Result<Selection> chosen(const Match &match) {
    Selection selection;
    selection.instance = match.candidate->instance.name;
    selection.engine = match.candidate->description->engine;
    selection.model = *match.model;
    selection.sharesFilesystem = match.candidate->description->sharesFilesystem;
    return Result<Selection>(selection);
}

Result<Selection> failed(const Error &error) { return Result<Selection>(error); }

// Selection among instances that are enabled and described. `pinned` names the one pinned
// instance, for the wording; `disabled` and `unreachable` are only for the hint.
Result<Selection> choose(const QList<const Candidate *> &usable, const Requirement &requirement,
                          const QString &pinned, const QStringList &disabled,
                          const QStringList &unreachable) {
    QList<Match> fitting; // models of the capability that have the required properties
    for (const Candidate *candidate : usable) {
        const CapabilityOffer *offer = candidate->description->offer(requirement.capability);
        if (!offer)
            continue;
        for (const OfferedModel &model : offer->models)
            if (hasProperties(model, requirement.properties))
                fitting.append(Match{candidate, &model});
    }
    const auto isReady = [](const Match &match) {
        return match.model->status == ModelStatus::Ready;
    };
    // The ready models that have what the node would like (Requirement::preferred), by "instance:
    // model", which the node names when the one chosen lacks it.
    QStringList preferredOffers;
    for (const Match &match : fitting)
        if (isReady(match) && !requirement.preferred.isEmpty() && hasProperties(*match.model, requirement.preferred))
            appendUnique(preferredOffers, QStringLiteral("%1: %2").arg(match.candidate->instance.name,
                                                                     match.model->title.isEmpty() ? modelName(match.model->handle)
                                                                                                  : match.model->title));
    const auto pick = [&preferredOffers](const Match &match) {
        Result<Selection> selection = chosen(match);
        selection->preferredOffers = preferredOffers;
        return selection;
    };
    QJsonArray readyNames;
    for (const Match &match : fitting)
        if (isReady(match) && !readyNames.contains(modelName(match.model->handle)))
            readyNames.append(modelName(match.model->handle));

    if (!requirement.model.isEmpty()) {
        const QString wanted = modelName(requirement.model);
        QList<Match> same;
        for (const Match &match : fitting)
            if (sameModel(requirement.model, match.model->handle))
                same.append(match);
        for (const Match &match : same)
            if (isReady(match))
                return pick(match);
        if (!same.isEmpty()) {
            const Match &first = same.first();
            QString message = QStringLiteral("%1 is not running on %2.")
                                  .arg(wanted, first.candidate->instance.name);
            if (!first.model->reason.isEmpty())
                message += QLatin1Char(' ') + first.model->reason;
            Error error = makeError(
                QStringLiteral("model_not_running"), message,
                first.model->hint.isEmpty()
                    ? QStringLiteral("Start %1 on %2.").arg(wanted, first.candidate->instance.name)
                    : first.model->hint);
            error.valid = readyNames;
            return failed(error);
        }
        Error error = makeError(
            QStringLiteral("model_missing"),
            pinned.isEmpty()
                ? QStringLiteral("No provider has %1 for %2.").arg(wanted, requirement.capability)
                : QStringLiteral("%1 does not have %2 for %3.")
                      .arg(pinned, wanted, requirement.capability),
            QStringLiteral("Set up %1 on a provider, or pick a model that is there.").arg(wanted));
        error.valid = readyNames;
        return failed(error);
    }

    // Any ready model: one that has what the node prefers, else the first.
    for (const Match &match : fitting)
        if (isReady(match) && hasProperties(*match.model, requirement.preferred))
            return pick(match);
    for (const Match &match : fitting)
        if (isReady(match))
            return pick(match);

    // Nothing ready: say what would fix it, the most specific fix first.
    QStringList fixes;
    for (const Match &match : fitting)
        appendUnique(fixes, match.model->hint);
    QString message;
    if (pinned.isEmpty()) {
        message = QStringLiteral("Nothing can serve %1 right now.").arg(requirement.capability);
        appendUnique(fixes, QStringLiteral("Start a model that offers %1, or add a provider to %2.")
                                .arg(requirement.capability, providersFilePath()));
        if (!disabled.isEmpty())
            fixes.append(QStringLiteral("Enable %1 in %2.").arg(either(disabled), providersFilePath()));
        for (const QString &line : unreachable)
            fixes.append(line);
    } else if (fitting.isEmpty()) {
        message = QStringLiteral("The pinned provider %1 does not offer %2.")
                      .arg(pinned, requirement.capability);
        fixes.append(QStringLiteral("Remove the pin, or pin a provider that offers %1.")
                         .arg(requirement.capability));
    } else {
        message = QStringLiteral("The pinned provider %1 cannot serve %2 right now.")
                      .arg(pinned, requirement.capability);
        // A model that is not ready may give no hint of its own; the error still says
        // how to fix it (8.5).
        if (fixes.isEmpty()) {
            QStringList names;
            for (const Match &match : fitting)
                appendUnique(names, modelName(match.model->handle));
            fixes.append(QStringLiteral("Start %1 on %2, or remove the pin.").arg(either(names), pinned));
        }
    }
    for (const Match &match : fitting)
        if (!match.model->reason.isEmpty() && !message.contains(match.model->reason))
            message += QLatin1Char(' ') + match.model->reason;
    return failed(makeError(QStringLiteral("capability_unavailable"), message,
                                fixes.join(QLatin1Char(' '))));
}

} // namespace

QString providersPath() {
    // $XDG_CONFIG_HOME is honored (1.4), as for every other path of Fugue's own.
    return configDir() + QStringLiteral("/providers.json");
}

Result<QList<ProviderInstance>> parseProviderInstances(const QJsonObject &document) {
    if (!document.value("providers").isArray())
        return Result<QList<ProviderInstance>>(invalid(QStringLiteral("providers.json has no \"providers\" list.")));
    QList<ProviderInstance> instances;
    Errors errors;
    QSet<QString> names;
    int index = 0;
    for (const QJsonValue &entry : document.value("providers").toArray()) {
        ++index;
        const QJsonObject object = entry.toObject();
        ProviderInstance instance;
        instance.name = object.value("name").toString();
        instance.type = object.value("type").toString();
        instance.address = object.value("address").toString();
        // Trimmed: a key pasted with a stray space or newline is sent as the service sees it, so it is also what every provider's
        // error scrubbing looks for (review of the cloud providers, 2026-11-25).
        instance.key = object.value("key").toString().trimmed();
        instance.enabled = object.value("enabled").toBool(true);
        for (auto it = object.begin(); it != object.end(); ++it)
            if (!QStringList{"name", "type", "address", "key", "enabled"}.contains(it.key()))
                instance.settings.insert(it.key(), it.value());
        if (instance.name.isEmpty()) {
            errors.append(invalid(QStringLiteral("Provider %1 has no name.").arg(index)));
            continue;
        }
        if (instance.type.isEmpty()) {
            errors.append(invalid(QStringLiteral("Provider %1 has no type.").arg(instance.name)));
            continue;
        }
        if (names.contains(instance.name)) {
            errors.append(
                invalid(QStringLiteral("Two providers are named %1.").arg(instance.name)));
            continue;
        }
        names.insert(instance.name);
        instances.append(instance);
    }
    if (!errors.isEmpty())
        return Result<QList<ProviderInstance>>(errors);
    return Result<QList<ProviderInstance>>(instances);
}

Result<QList<ProviderInstance>> loadProviderInstances(const QString &path) {
    return loadProviderInstances(path, OmarchyPaths::standard());
}

Result<QList<ProviderInstance>> loadProviderInstances(const QString &path, const OmarchyPaths &omarchy) {
    const Result<QJsonObject> document = readJsonObject(path);
    if (document) {
        Result<QList<ProviderInstance>> parsed = parseProviderInstances(document.value());
        if (!parsed)
            return parsed;
        // A RunPod instance with a ready pod carries its helper's address and key (never written back: providerInstancesJson).
        // Each machine's entries together, so the order on the screen is the order a run walks (provider_machine.h).
        return Result<QList<ProviderInstance>>(orderByMachine(resolveRunPodInstances(parsed.value())), parsed.warnings());
    }
    if (document.error().code == QLatin1String("file_not_found") && !QFileInfo::exists(path))
        return Result<QList<ProviderInstance>>(defaultProviderInstances(omarchy));
    // Unreadable or corrupt is never taken for missing: the user's instances and keys
    // are in there.
    Error error = document.error();
    error.hint = QStringLiteral("Fix the file, or remove it to use this computer only.");
    return Result<QList<ProviderInstance>>(error);
}

QList<ProviderInstance> defaultProviderInstances() { return defaultProviderInstances(OmarchyPaths::standard()); }

QString pairedHostsProblem() { return pairedHostsProblem(OmarchyPaths::standard()); }

QString pairedHostsProblem(const OmarchyPaths &omarchy) {
    const QString path = QDir(omarchy.stateDir).filePath("network.json");
    const Result<QJsonObject> network = readJsonObject(path);
    if (network || (network.error().code == QLatin1String("file_not_found") && !QFileInfo::exists(path)))
        return {};
    return network.error().message;
}

namespace {

// A host row of network.json (omarchy-local-ai agent_local.py survey_network): its `host`, else the first part of its `dns`.
QString networkHostName(const QJsonObject &row) {
    return row.value("host").toString(row.value("dns").toString().section(QLatin1Char('.'), 0, 0));
}

} // namespace

QStringList omarchyNetworkHosts(const OmarchyPaths &omarchy) {
    const Result<QJsonObject> network = readJsonObject(QDir(omarchy.stateDir).filePath("network.json"));
    QStringList hosts;
    if (!network)
        return hosts;
    const QJsonObject rows = network->value("hosts").toObject();
    for (auto it = rows.begin(); it != rows.end(); ++it)
        if (const QString host = networkHostName(it.value().toObject()); !host.isEmpty())
            hosts << host;
    return hosts;
}

namespace {

// This computer's and each paired host's omarchy instance (8.2).
QList<ProviderInstance> omarchyDefaults(const OmarchyPaths &omarchy) {
    ProviderInstance local;
    local.name = QStringLiteral("This machine");
    local.type = QStringLiteral("omarchy");
    QList<ProviderInstance> instances{local};

    // network.json (omarchy-local-ai agent_local.py survey_network): `hosts` by name, each
    // with `dns` and `paired`. Its models carry the same fields, for a file without hosts.
    const Result<QJsonObject> network = readJsonObject(QDir(omarchy.stateDir).filePath("network.json"));
    if (!network)
        return instances;
    QMap<QString, QString> paired; // host -> dns, in name order
    const auto take = [&paired](const QJsonObject &row) {
        const QString dns = row.value("dns").toString();
        const QString host = networkHostName(row);
        if (row.value("paired").toBool() && !host.isEmpty() && !dns.isEmpty() && !paired.contains(host))
            paired.insert(host, dns);
    };
    const QJsonObject hosts = network->value("hosts").toObject();
    for (auto it = hosts.begin(); it != hosts.end(); ++it)
        take(it.value().toObject());
    if (hosts.isEmpty()) {
        const QJsonObject models = network->value("models").toObject();
        for (auto it = models.begin(); it != models.end(); ++it)
            take(it.value().toObject());
    }
    for (auto it = paired.cbegin(); it != paired.cend(); ++it) {
        if (it.key() == local.name)
            continue;
        ProviderInstance host;
        host.name = it.key();
        host.type = QStringLiteral("omarchy");
        host.address = QStringLiteral("https://") + it.value();
        instances.append(host);
    }
    return instances;
}

} // namespace

QList<ProviderInstance> defaultProviderInstances(const OmarchyPaths &omarchy) {
    QList<ProviderInstance> instances = omarchyDefaults(omarchy);
    // Last: "any ready model" stays the model servers'; only the helper runs models on disk.
    if (!helperProgram(hasNvidiaGpu()).isEmpty()) {
        ProviderInstance helper;
        helper.name = QStringLiteral("Fugue helper");
        helper.type = QStringLiteral("fugue-helper");
        instances.append(helper);
    }
    return orderByMachine(instances);
}

Result<std::shared_ptr<Provider>> createProvider(const ProviderInstance &instance) {
    return createProvider(instance, providerModulesDir());
}

namespace {

// What a local helper asks while it idles (spec 1.4.2): does a run of another root wait for the GPU?
std::function<bool()> yieldsToAnotherRoot() {
    return [] { return Lock::otherRootWaiting(gpuLockPath()); };
}

// The provider of an installed module (8.8): the instance's own address wins over the module's
// default; a module Fugue starts is started by its first describe or submit.
std::shared_ptr<Provider> moduleProvider(const ProviderInstance &given, const ProviderModule &module) {
    ProviderInstance instance = given;
    if (!instance.settings.contains("idle_timeout_s"))
        instance.settings.insert("idle_timeout_s", module.idleTimeoutS);
    if (module.transport == QLatin1String("stdio")) {
        StdioLaunch launch;
        launch.program = module.program();
        launch.arguments = module.arguments();
        launch.workingDirectory = module.folder;
        launch.label = module.name;
        launch.hint = QStringLiteral("Check the files of the provider in %1.").arg(module.folder);
        launch.describeOverProtocol = true;
        launch.engine = module.id;
        auto provider = std::make_shared<HelperProvider>(instance, launch);
        provider->setYieldProbe(yieldsToAnotherRoot());
        return provider;
    }
    RemoteProviderOptions options;
    options.where = module.name;
    options.defaultEngine = module.id;
    if (instance.address.isEmpty() && !module.address.contains(QStringLiteral("{port}")))
        instance.address = module.address;
    if (instance.address.isEmpty()) { // the module starts it, on a port of its own
        options.program = module.program();
        options.arguments = module.arguments();
        options.workingDirectory = module.folder;
        options.addressTemplate = module.address;
        options.idleMs = module.idleTimeoutS > 0 ? module.idleTimeoutS * 1000 : 0;
        options.startTimeoutMs = module.startTimeoutS * 1000;
    }
    return std::make_shared<RemoteHelperProvider>(instance, options);
}

} // namespace

Result<std::shared_ptr<Provider>> createProvider(const ProviderInstance &instance, const QString &modulesRoot) {
    if (instance.type == QLatin1String("omarchy"))
        return Result<std::shared_ptr<Provider>>(
            std::make_shared<OmarchyProvider>(instance, OmarchyPaths::standard()));
    if (instance.type == QLatin1String("http"))
        return Result<std::shared_ptr<Provider>>(std::make_shared<HttpProvider>(instance));
    if (instance.type == QLatin1String("fal"))
        return Result<std::shared_ptr<Provider>>(std::make_shared<FalProvider>(instance));
    if (instance.type == QLatin1String("gemini"))
        return Result<std::shared_ptr<Provider>>(std::make_shared<GeminiProvider>(instance));
    if (instance.type == QLatin1String("replicate"))
        return Result<std::shared_ptr<Provider>>(std::make_shared<ReplicateProvider>(instance));
    if (instance.type == QLatin1String("cloudflare"))
        return Result<std::shared_ptr<Provider>>(std::make_shared<CloudflareProvider>(instance));
    if (instance.type == QLatin1String("runpod")) {
        // A ready pod is reached by the ordinary ssh session, built from runpod.json and the pod's key folder (engine/runpod.h).
        if (const std::optional<SshHost> host = runPodSshHost(instance)) {
            RemoteProviderOptions options;
            options.defaultCapabilities = helperCapabilities();
            options.where = QStringLiteral("the pod");
            options.ssh = SshSession::forHost(*host);
            return Result<std::shared_ptr<Provider>>(std::make_shared<RunPodSshHelper>(instance, options));
        }
        return Result<std::shared_ptr<Provider>>(std::make_shared<RunPodIdleProvider>(instance, runPodIsLegacy(instance.name)));
    }
    if (instance.type == QLatin1String("ssh")) {
        // The helper on a host reached by ssh (engine/ssh_session.h): a paired helper whose HTTP server is behind a tunnel. Any number of
        // instances; those of one host share its session.
        if (sshDestinationOf(instance.address).isEmpty())
            return Result<std::shared_ptr<Provider>>(
                makeError(QStringLiteral("invalid_document"), QStringLiteral("%1 has no ssh destination.").arg(instance.name),
                          QStringLiteral("Set it in Settings > Providers, as your ssh config names the host (gx10, or user@host).")));
        RemoteProviderOptions options;
        options.defaultCapabilities = helperCapabilities();
        options.where = QStringLiteral("the ssh host");
        options.ssh = SshSession::forHost(sshHostOf(instance));
        return Result<std::shared_ptr<Provider>>(std::make_shared<RemoteHelperProvider>(instance, options));
    }
    if (instance.type == QLatin1String("fugue-helper") && !instance.address.isEmpty())
        return Result<std::shared_ptr<Provider>>(std::make_shared<RemoteHelperProvider>(instance));
    if (instance.type == QLatin1String("fugue-helper")) {
        auto helper = std::make_shared<HelperProvider>(instance, helperProgram(hasNvidiaGpu()));
        helper->setYieldProbe(yieldsToAnotherRoot());
        return Result<std::shared_ptr<Provider>>(helper);
    }
    const Result<QList<ProviderModule>> modules = providerModules(modulesRoot);
    QStringList names;
    for (const ProviderModule &module : modules.value()) {
        if (module.id == instance.type && !module.isBuiltin())
            return Result<std::shared_ptr<Provider>>(moduleProvider(instance, module));
        names.append(module.id);
    }
    names.sort();
    QJsonArray ids;
    for (const QString &name : std::as_const(names))
        ids.append(name);
    QString message = QStringLiteral("%1 has the provider type %2, which this Fugue does not have.").arg(instance.name, instance.type);
    // A module that is there but does not read is why its type is unknown: say so.
    for (const Error &problem : modules.warnings())
        if (problem.message.contains(QStringLiteral("/%1/").arg(instance.type)))
            message += QLatin1Char(' ') + problem.message;
    Error error = makeError(
        QStringLiteral("unknown_provider"), message,
        QStringLiteral("Change its type in %1, or install the module in %2.").arg(providersFilePath(), modulesRoot));
    error.valid = ids;
    return Result<std::shared_ptr<Provider>>(error);
}

bool sameModel(const QJsonObject &requested, const QJsonObject &offered) {
    const QString hash = requested.value("hash").toString();
    if (!hash.isEmpty())
        return offered.value("hash").toString() == hash;
    const QString resource = requested.value("resource").toString();
    const QString offeredResource = offered.value("resource").toString();
    if (!resource.isEmpty() && !offeredResource.isEmpty() && resource != offeredResource)
        return false;
    const QString name = requested.value("name").toString();
    return !name.isEmpty() && offered.value("name").toString() == name;
}

bool isReservedInstanceName(const QString &name) {
    const QString lower = name.trimmed().toLower();
    return lower == QLatin1String("local") || lower == QLatin1String("auto");
}

bool usesSshSession(const ProviderInstance &instance) {
    return instance.type == QLatin1String("ssh") || (instance.type == QLatin1String("runpod") && instance.address.startsWith(QLatin1String("ssh://"), Qt::CaseInsensitive));
}

bool isPairedHelper(const ProviderInstance &instance) {
    // An ssh host is a real host even at ssh://localhost: its data goes through ssh, not a loopback address of this process. A RunPod pod
    // that is up is one too (its address is ssh://, made by resolveRunPodInstances); one that is not has no address and is no host yet (8.7).
    if (usesSshSession(instance))
        return !sshDestinationOf(instance.address).isEmpty();
    if (instance.type != QLatin1String("fugue-helper") || instance.address.isEmpty())
        return false;
    const QString host = QUrl(instance.address).host();
    return !(host == QLatin1String("localhost") || host == QLatin1String("::1") || host.startsWith(QLatin1String("127.")));
}

QString pairedHelperName(const QList<ProviderInstance> &instances) {
    for (const ProviderInstance &instance : instances)
        if (instance.enabled && isPairedHelper(instance))
            return instance.name;
    return {};
}

namespace {

QString pairedMemoPath() { return stateDir() + QStringLiteral("/paired_helpers.json"); }

// paired_helpers.json is read, changed and written back: one change at a time in this process (the scheduler's thread, the window's probe).
QMutex &memoLock() {
    static QMutex mutex;
    return mutex;
}

} // namespace

namespace {

class PairedNotifier : public QObject {
    Q_OBJECT
signals:
    void changed();
};

} // namespace

QObject *pairedHelperNotifier() {
    static PairedNotifier *notifier = [] {
        auto *made = new PairedNotifier; // lives for the process
        if (QCoreApplication::instance())
            made->moveToThread(QCoreApplication::instance()->thread());
        return made;
    }();
    return notifier;
}

void rememberPairedHelper(const ProviderInstance &instance, const Description &description) {
    if (!isPairedHelper(instance) || description.engine.isEmpty())
        return;
    // By capability, with each model's handle (empty for a helper that takes its files in the job): the handle is in the cache key.
    QJsonObject capabilities;
    for (const CapabilityOffer &offer : description.capabilities) {
        QJsonArray models;
        for (const OfferedModel &model : offer.models)
            models.append(QJsonObject{{"handle", model.handle}}); // the whole handle, nested parts included: it is in the cache key
        capabilities.insert(offer.capability, QJsonObject{{"models", models}});
    }
    QJsonObject entry{{"address", instance.address}, {"engine", description.engine}, {"capabilities", capabilities}};
    // The helper's own build, for "Update <host>" in Settings (engine/helper_update.h): known from the last answer, so no ssh session
    // is opened only to ask.
    QJsonObject build{{"helper", description.helperVersion}, {"fork", description.engineFork}, {"ggml", description.engineGgml}, {"backend", description.engineBackend}};
    if (description.onnxRuntimeCuda)
        build.insert("onnxruntime_cuda", *description.onnxRuntimeCuda); // absent stays absent: an older helper (helperUpdateOffer)
    entry.insert("build", build);
    // Its card (#602), which does not change between answers: what a model it is to fetch has to fit (host_downloads.h). Its free
    // memory does change, and is not kept.
    if (!description.gpu.isEmpty())
        entry.insert("gpu", description.gpu);
    if (description.gpuTotalBytes)
        entry.insert("gpu_total_bytes", double(*description.gpuTotalBytes));
    QMutexLocker lock(&memoLock());
    QFile file(pairedMemoPath());
    QJsonObject all;
    if (file.open(QIODevice::ReadOnly))
        all = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    // A helper that has run no job yet says no card: the one it said before is kept.
    const QJsonObject before = all.value(instance.name).toObject();
    if (before.value("address") == entry.value("address"))
        for (const char *key : {"gpu", "gpu_total_bytes"})
            if (!entry.contains(QLatin1String(key)) && before.contains(QLatin1String(key)))
                entry.insert(QLatin1String(key), before.value(QLatin1String(key)));
    if (before == entry)
        return;
    all.insert(instance.name, entry);
    QDir().mkpath(QFileInfo(file).path());
    QSaveFile out(pairedMemoPath());
    if (out.open(QIODevice::WriteOnly)) {
        out.write(QJsonDocument(all).toJson(QJsonDocument::Compact));
        out.commit();
    }
    lock.unlock();
    if (before.value("build") != entry.value("build") || before.value("address") != entry.value("address"))
        QMetaObject::invokeMethod(pairedHelperNotifier(), "changed", Qt::QueuedConnection); // Settings checks whether the host is to be updated
}

std::optional<Description> rememberedPairedHelper(const ProviderInstance &instance) {
    if (!isPairedHelper(instance))
        return std::nullopt;
    QMutexLocker lock(&memoLock());
    QFile file(pairedMemoPath());
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    const QJsonObject entry = QJsonDocument::fromJson(file.readAll()).object().value(instance.name).toObject();
    if (entry.value("address").toString() != instance.address || entry.value("engine").toString().isEmpty())
        return std::nullopt; // another host now
    // The describe reply's shape, with the engine id as it was made (no host is added to it again, and the build is set after the
    // parse, which would add its commits to the id once more).
    Description description = parseDescription(QJsonObject{{"engine", entry.value("engine")}, {"capabilities", entry.value("capabilities")}}, {}, {});
    readHelperBuild(entry.value("build").toObject(), description);
    description.gpu = entry.value("gpu").toString();
    if (entry.value("gpu_total_bytes").toDouble() > 0)
        description.gpuTotalBytes = qint64(entry.value("gpu_total_bytes").toDouble());
    return description;
}

std::optional<Description> rememberedPairedHelperBuild(const ProviderInstance &instance) {
    std::optional<Description> description = rememberedPairedHelper(instance);
    if (!description)
        return description;
    QMutexLocker lock(&memoLock());
    QFile file(pairedMemoPath());
    if (!file.open(QIODevice::ReadOnly) || !QJsonDocument::fromJson(file.readAll()).object().value(instance.name).toObject().contains("build"))
        return std::nullopt; // remembered before builds were: not known
    return description;
}

void probePairedHelpers(const QList<ProviderInstance> &instances, std::function<void(const QMap<QString, Description> &answered)> done,
                        std::function<Result<std::shared_ptr<Provider>>(const ProviderInstance &)> make) {
    struct Pending {
        int left = 0;
        QMap<QString, Description> answered;
        std::function<void(const QMap<QString, Description> &)> done;
    };
    const auto pending = std::make_shared<Pending>();
    pending->done = std::move(done);
    QList<ProviderInstance> asked;
    for (const ProviderInstance &instance : instances)
        if (instance.enabled && isPairedHelper(instance))
            asked.append(instance);
    pending->left = int(asked.size());
    if (asked.isEmpty()) {
        QTimer::singleShot(0, [pending] { pending->done({}); });
        return;
    }
    const auto answer = [pending] {
        if (--pending->left == 0)
            pending->done(pending->answered);
    };
    for (const ProviderInstance &instance : std::as_const(asked)) {
        const Result<std::shared_ptr<Provider>> provider = make ? make(instance) : createProvider(instance);
        if (!provider) {
            QTimer::singleShot(0, [answer] { answer(); });
            continue;
        }
        const std::shared_ptr<Provider> held = provider.value();
        held->describe([held, instance, pending, answer](const Result<Description> &described) {
            if (described.ok()) {
                rememberPairedHelper(instance, described.value()); // what the host offers now, for the checks before a run (#491)
                pending->answered.insert(instance.name, described.value());
            }
            answer();
            QTimer::singleShot(0, [held] {});
        });
    }
}

SilentHelpers silentPairedHelpers(const QList<Candidate> &candidates, const QString &capability) {
    SilentHelpers silent;
    for (const Candidate &candidate : candidates) {
        if (!candidate.instance.enabled || candidate.description.ok() || !isPairedHelper(candidate.instance))
            continue;
        // A host that could never serve this node is not why it fails (#491).
        if (candidate.remembered && !candidate.remembered->offer(capability))
            silent.neverOffered.append(candidate.instance.name);
        else
            silent.couldServe.append(&candidate);
    }
    return silent;
}

Result<Selection> selectProvider(const QList<Candidate> &all, const Requirement &requirement) {
    QList<Candidate> thisMachine;
    if (requirement.runLocal) { // "Run on: This computer" (#405): no paired helper, no pod, however the files lie
        for (const Candidate &candidate : all)
            if (placementOf(candidate.instance) == Placement::ThisMachine && !isPairedHelper(candidate.instance) && candidate.instance.type != QLatin1String("runpod"))
                thisMachine.append(candidate); // an instance at a LAN or remote address is another computer, whatever it offers
    }
    const QList<Candidate> &candidates = requirement.runLocal ? thisMachine : all;
    const QString pin = requirement.nodePin.isEmpty() ? requirement.workflowPin : requirement.nodePin;
    if (!pin.isEmpty()) {
        const Candidate *pinned = nullptr;
        QJsonArray names;
        for (const Candidate &candidate : candidates) {
            names.append(candidate.instance.name);
            if (candidate.instance.name == pin)
                pinned = &candidate;
        }
        if (!pinned) {
            Error error = makeError(
                QStringLiteral("unknown_provider"),
                QStringLiteral("No provider is named %1.").arg(pin),
                QStringLiteral("Pin one of the configured providers, or add %1 to %2.").arg(pin, providersFilePath()));
            error.valid = names;
            return failed(error);
        }
        if (!pinned->instance.enabled)
            return failed(makeError(
                QStringLiteral("capability_unavailable"),
                QStringLiteral("The pinned provider %1 is disabled.").arg(pin),
                QStringLiteral("Enable %1 in %2, or remove the pin.").arg(pin, providersFilePath())));
        if (!pinned->description.ok())
            return Result<Selection>(pinned->description.errors());
        return choose({pinned}, requirement, pin, {}, {});
    }

    QList<const Candidate *> usable;
    QStringList disabled;
    QStringList unreachable;
    for (const Candidate &candidate : candidates) {
        if (!candidate.instance.enabled) {
            disabled.append(candidate.instance.name);
        } else if (!candidate.description.ok()) {
            const QString why = candidate.description.errors().isEmpty()
                                    ? QString()
                                    : candidate.description.errors().first().message;
            unreachable.append(QStringLiteral("%1 is unavailable: %2").arg(candidate.instance.name, why));
        } else {
            usable.append(&candidate);
        }
    }
    if (requirement.modelsElsewhere) {
        QList<const Candidate *> remote;
        for (const Candidate *candidate : std::as_const(usable))
            if (!candidate->description->sharesFilesystem && isPairedHelper(candidate->instance)
                && candidate->description->offer(requirement.capability))
                remote.append(candidate);
        if (!remote.isEmpty()) {
            // A host known to have the model files takes the node before one that is not known to (#735).
            QList<const Candidate *> having;
            for (const Candidate *candidate : std::as_const(remote))
                if (requirement.hostsWithModel.contains(candidate->instance.name))
                    having.append(candidate);
            usable = having.isEmpty() ? remote : having;
        } else {
            // A paired helper that does not answer: say so, not the model_missing of a machine that never had the files.
            const SilentHelpers silent = silentPairedHelpers(candidates, requirement.capability);
            if (!silent.couldServe.isEmpty()) {
                const Candidate &candidate = *silent.couldServe.first();
                const QString why = candidate.description.errors().isEmpty() ? QString()
                                                                             : candidate.description.errors().first().message;
                return failed(makeError(
                    QStringLiteral("provider_unreachable"),
                    QStringLiteral("The model files are not on this computer, and the paired host %1 is not answering. %2")
                        .arg(candidate.instance.name, why).trimmed(),
                    QStringLiteral("Start the helper on %1, or get the model files onto this computer (Get ready).")
                        .arg(candidate.instance.name)));
            }
            if (!silent.neverOffered.isEmpty())
                return failed(makeError(
                    QStringLiteral("model_missing"),
                    QStringLiteral("The model files are not on this computer, and the paired host %1 did not offer %2 when it last answered.")
                        .arg(silent.neverOffered.join(QStringLiteral(", ")), requirement.capability),
                    QStringLiteral("Get the model files onto this computer (Get ready).")));
        }
    }
    // Automatic with the model files here (or none to place): a paired helper is for work that cannot be local (8.7, #395), whatever its place in
    // the list. The list is the person's to order by machine, so a gx10 above This computer must not send every image there; a host still serves
    // what nothing on this computer offers. A node that names its model keeps the order: the host that has it is a fine answer.
    if (!requirement.modelsElsewhere && requirement.model.isEmpty())
        std::stable_partition(usable.begin(), usable.end(), [](const Candidate *candidate) { return !isPairedHelper(candidate->instance); });
    return choose(usable, requirement, {}, disabled, unreachable);
}

} // namespace fugue

#include "providers.moc"
