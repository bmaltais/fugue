#include "cli/compile_step.h"

#include <QFileInfo>

#include "cli/canvas_run.h"
#include "cli/process.h"
#include "engine/model_download.h"
#include "engine/input_use.h"
#include "engine/compile_for_run.h"
#include "engine/remote_consent.h"
#include "engine/run_targets.h"
#include "engine/trust_store.h"

namespace fugue::cli {

QJsonArray notUsedJson(const QList<UnusedInput> &unused) {
    QJsonArray list;
    for (const UnusedInput &input : unused)
        list.append(QJsonObject{{"input", input.input}, {"why", input.why}});
    return list;
}

Compilation compileDocument(const Document &document, Registry &registry, const CompileSettings &settings) {
    RunCompileRequest request;
    request.target = settings.target;
    request.provider = settings.provider;
    request.runOn = settings.runOn;
    request.pauses = settings.pauses;
    return compileForRun(document, registry, request, runCompileSetup(registerProviders, TrustStore()));
}

Validation validateDocument(const Document &document, Context &context, const QString &workflow) {
    const Compilation compilation = compileDocument(document, context.registry);
    Validation validation;
    validation.errors = compilation.problems();
    if (!compilation.ok())
        return validation;
    const Process process(context);
    RunOptions options;
    options.workflow = QFileInfo(workflow).absoluteFilePath();
    const GraphCheck check = checkGraph(*compilation, process.environment, options);
    validation.errors += check.warnings;
    // What a node's own check found is a warning here, as before: validate's exit stays about the compile (8.5).
    for (Error error : check.checkErrors) {
        error.severity = Error::Severity::Warning;
        validation.errors.append(error);
    }
    for (auto it = check.states.begin(); it != check.states.end(); ++it)
        validation.nodes.insert(it.key(), QJsonObject{{"state", nodeStateName(it.value())}});
    for (auto it = compilation->skipped.begin(); it != compilation->skipped.end(); ++it)
        validation.nodes.insert(it.key(), QJsonObject{{"state", nodeStateName(NodeState::Skipped)}, {"reason", it.value()}});
    // Inputs the node's own values make irrelevant (6.1 shown_when): kept and passed on, but not used.
    const QMap<QString, QList<UnusedInput>> unused = unusedInputs(document, context.registry);
    for (auto it = unused.begin(); it != unused.end(); ++it) {
        QJsonObject node = validation.nodes.value(it.key()).toObject();
        node.insert("not_used", notUsedJson(it.value()));
        validation.nodes.insert(it.key(), node);
    }
    return validation;
}

QList<ProviderInstance> registeredInstances(const Registry &registry) {
    QList<ProviderInstance> instances;
    for (const ProviderEntry &entry : registry.providers())
        instances << entry.instance;
    return instances;
}

Result<QJsonObject> allowRemoteFingerprints(const QStringList &names, const Context &context) {
    const QList<ProviderInstance> instances = registeredInstances(context.registry);
    QJsonObject fingerprints;
    for (const QString &name : names) {
        const auto known = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == name; });
        if (known == instances.cend()) {
            Error error = makeError("unknown_provider", QStringLiteral("--allow-remote names \"%1\", which is not a provider instance.").arg(name),
                                    "Use the name of an instance in providers.json (Settings > Providers).");
            for (const ProviderInstance &i : instances)
                error.valid.append(i.name);
            return Result<QJsonObject>(error);
        }
        fingerprints.insert(name, consentFingerprint(*known));
    }
    return fingerprints;
}

Errors hostDownloadProblems(const QList<HostModelNeed> &lacking, const QList<ProviderInstance> &instances, Context &context,
                            const FetchMissing &fetchMissing) {
    if (lacking.isEmpty())
        return {};
    SourceLookup lookup = fetchMissing.sourceLookup ? fetchMissing.sourceLookup(&context.registry, fetchMissing.documentModels)
                                                    : defaultSourceLookup(&context.registry, fetchMissing.documentModels);
    if (!fetchMissing.readers.isEmpty())
        lookup.readers = fetchMissing.readers;
    const HostDownloadPlan plan = planHostDownloads(lacking, lookup);
    const QString hosts = plan.hosts().join(QLatin1String(", "));
    if (fetchMissing.replacements)
        *fetchMissing.replacements = plan.uses();
    for (const HostDownload &item : plan.items)
        if (!item.replaces.isEmpty() && item.downloadable())
            context.log(replacementNote(item)); // the run reads the workflow's own file there
    if (!plan.needsDownload())
        return {}; // the hosts have the workflow's own files: the run reads them there
    if (!plan.allDownloadable() || !fetchMissing.allowed) {
        Error error = makeError(QStringLiteral("model_missing"),
                                QStringLiteral("%1 does not have these models:\n  %2").arg(hosts, plan.lines().join(QLatin1String("\n  "))),
                                plan.allDownloadable() && !fetchMissing.offered
                                    ? QStringLiteral("Get the models onto the host first (`fugue model get <workflow> --on <host>`), or choose another place for the nodes (Run on).")
                                : plan.allDownloadable()
                                    ? QStringLiteral("Run again with --fetch-missing to have %1 download them (%2), or choose another place for the nodes (Run on).")
                                          .arg(hosts, sizeText(plan.totalBytes()))
                                    : QStringLiteral("Put the files in the host's model folder, or choose another place for the nodes (Run on). Fugue downloads only "
                                                     "models whose source it knows."));
        error.node = lacking.first().node;
        return {error};
    }
    context.log(QStringLiteral("%1 downloads %2 model(s), %3, before the run:").arg(hosts).arg(plan.items.size()).arg(sizeText(plan.totalBytes())));
    for (const QString &line : plan.lines())
        context.log(QStringLiteral("  ") + line);
    installStopHandlers(); // Ctrl-C asks the host to stop, which keeps nothing of the part
    Process process(context);
    int shownIndex = -1;
    QString shownStage;
    int shownTenth = -1;
    const auto progress = [&](const DownloadProgress &p) {
        const int tenth = p.total > 0 ? int(p.received * 10 / p.total) : 0;
        if (p.index != shownIndex || p.stage != shownStage) {
            shownIndex = p.index;
            shownStage = p.stage;
            shownTenth = -1;
            context.log(QStringLiteral("%1 (%2 of %3): %4").arg(p.stage == QLatin1String("hashing") ? QStringLiteral("Checking") : QStringLiteral("Downloading"),
                                                              QString::number(p.index + 1), QString::number(p.count), p.model));
        } else if (p.total > 100000000 && tenth > shownTenth && tenth < 10) {
            shownTenth = tenth;
            context.log(QStringLiteral("  %1% (%2 of %3)").arg(tenth * 10).arg(sizeText(p.received), sizeText(p.total)));
        }
    };
    return runHostDownloads(plan, instances, process.hashes, progress, [] { return stopRequested(); }, fetchMissing.fetch);
}

Errors remoteConsentProblems(const CompiledGraph &graph, Context &context, const QString &workflow, const QJsonObject &allowedNow,
                             const FetchMissing &fetchMissing) {
    const QList<ProviderInstance> instances = registeredInstances(context.registry);
    const bool offMachine = anyOffMachine(instances);
    // A node a person placed on another computer (a pin, or the workflow's Run on) is checked too, as the window's run is (#405).
    if (!offMachine && !placedElsewhere(graph, instances))
        return {};
    const Process process(context);
    RunOptions options;
    options.workflow = QFileInfo(workflow).absoluteFilePath();
    const GraphCheck check = checkGraph(graph, process.environment, options);
    QList<HostModelNeed> lacking;
    if (const Errors refused = preRunRefusals(graph, check, context.registry, instances, fetchMissing.hostHas, {}, nullptr, nullptr, &lacking);
        !refused.isEmpty())
        return refused;
    FetchMissing withReaders = fetchMissing;
    withReaders.readers = modelReaders(graph, context.registry, check.pins, check.states);
    if (!offMachine)
        return hostDownloadProblems(lacking, instances, context, withReaders);
    RemoteConsent store;
    store.prune(instances);
    const QSet<QString> allowed = store.allowedNames(instances) + RemoteConsent::matching(allowedNow, instances);
    QSet<QString> runs;
    for (auto it = check.states.cbegin(); it != check.states.cend(); ++it)
        if (it.value() == NodeState::Stale)
            runs.insert(it.key());
    const QList<RemoteUse> uses = notAllowed(remoteUses(check.routes, runs, instances), allowed);
    if (!uses.isEmpty())
        return Errors{consentNeededError(uses)}; // asked before anything is fetched
    return hostDownloadProblems(lacking, instances, context, withReaders);
}

} // namespace fugue::cli
