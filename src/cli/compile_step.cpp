#include "cli/compile_step.h"

#include <QFileInfo>
#include <QHash>
#include <QSet>

#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>

#include "cli/canvas_run.h"
#include "cli/process.h"
#include "engine/gpu_memory.h"
#include "engine/gpu_peaks.h"
#include "engine/helper_provider.h"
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
    Process process(context);
    RunOptions options;
    options.workflow = QFileInfo(workflow).absoluteFilePath();
    const GraphCheck check = checkGraph(*compilation, process.environment, options);
    validation.errors += check.warnings;
    // What a node's own check found is a warning here, as before: validate's exit stays about the compile (8.5).
    for (Error error : check.checkErrors) {
        error.severity = Error::Severity::Warning;
        validation.errors.append(error);
    }
    validation.keys = check.keys;
    for (auto it = check.states.begin(); it != check.states.end(); ++it)
        validation.nodes.insert(it.key(), QJsonObject{{"state", nodeStateName(it.value())}});
    for (auto it = compilation->skipped.begin(); it != compilation->skipped.end(); ++it)
        validation.nodes.insert(it.key(), QJsonObject{{"state", nodeStateName(NodeState::Skipped)}, {"reason", it.value()}});
    // The sizes of the pictures a node would make, known before a run (#601), as the canvas shows them: {"<output>": [width, height]}.
    for (auto it = check.sizes.cbegin(); it != check.sizes.cend(); ++it) {
        QJsonObject node = validation.nodes.value(it.key()).toObject(), sizes;
        const auto made = compilation->nodes.constFind(it.key());
        const NodeType *type = made != compilation->nodes.cend() ? context.registry.nodeType(made->type) : nullptr;
        for (auto size = it->cbegin(); size != it->cend(); ++size)
            if (const OutputSpec *output = type ? type->output(size.key()) : nullptr; output && output->type.type.id == QLatin1String("image"))
                sizes.insert(size.key(), QJsonArray{size->width(), size->height()});
        if (node.isEmpty() || sizes.isEmpty())
            continue;
        node.insert("sizes", sizes);
        validation.nodes.insert(it.key(), node);
    }
    // What the run would hold on each GPU (#602).
    GpuEstimateSetup gpu;
    gpu.registry = &context.registry;
    gpu.hashes = &process.hashes;
    gpu.probe = &process.gpu;
    gpu.recordedModels = document.recordedModels();
    gpu.peaks = &GpuPeaks::shared();
    // This process has met no helper yet, but one may be warm: a window's, or the shared one an earlier command left (spec 8.10), which
    // this process's provider is about to use and is not another program's. What the driver says the Fugue helpers hold is counted
    // as free, as the window counts its own; where the driver tells nothing per process (the GB10), what this process's providers heard.
    gpu.heldHereMb = [] { return HelperProvider::heldByHelpersMb(gpuProcesses()); };
    validation.gpu = estimateCheck(*compilation, check, gpu);
    validation.runTime = estimateRunTime(*compilation, check, context.registry, process.times); // #603
    validation.cost = estimateCost(*compilation, check, context.registry, check.described); // #403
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

QJsonArray BudgetVerdict::toJson() const {
    QJsonArray array;
    for (const BudgetFigure &figure : figures)
        array.append(figure.toJson());
    return array;
}

bool anyBudget(const QList<ProviderInstance> &instances) {
    return std::any_of(instances.cbegin(), instances.cend(), [](const ProviderInstance &instance) {
        return instance.enabled && mayBillPerJob(instance) && monthlyBudget(instance);
    });
}

BudgetVerdict budgetVerdict(const CostEstimate &estimate, const Context &context, const BudgetLeave &leave, BudgetWay way) {
    BudgetVerdict verdict;
    const SpendLedger ledger;
    verdict.figures = budgetFigures(estimate, registeredInstances(context.registry), ledger);
    // A ledger that does not read keeps no month: with a budget set the run is refused, as the node would, before a folder is made.
    verdict.refused = budgetRefusals(verdict.figures, leave, estimate, way, verdict.figures.isEmpty() ? QString() : ledger.problem());
    for (const BudgetFigure &figure : std::as_const(verdict.figures)) {
        if (figure.state() != BudgetFigure::State::Near)
            continue;
        Error warning = makeError(QStringLiteral("budget_near"),
                                  QStringLiteral("%1 would be at %2% of its monthly budget of %3 after this run (%4 of it spent or held, this run %5%6).")
                                      .arg(figure.instance).arg(figure.percentAfter()).arg(roughAmount(figure.budget, false), roughAmount(figure.spend.taken(), true),
                                                                                            figure.atLeast ? QStringLiteral("at least ") : QString(), roughAmount(figure.estimate, !figure.atLeast)));
        warning.severity = Error::Severity::Warning;
        verdict.warnings.append(warning);
    }
    return verdict;
}

Result<QStringList> overBudgetNames(const QStringList &names, const Context &context) {
    const QList<ProviderInstance> instances = registeredInstances(context.registry);
    for (const QString &name : names) {
        if (std::none_of(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == name; })) {
            Error error = makeError("unknown_provider", QStringLiteral("--over-budget names \"%1\", which is not a provider instance.").arg(name),
                                    "Use the name of an instance in providers.json (Settings > Providers).");
            for (const ProviderInstance &i : instances)
                error.valid.append(i.name);
            return Result<QStringList>(error);
        }
    }
    return names;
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

// The plan hashes a local file nobody hashed before (a big model takes half a minute or more) before the question appears: its progress goes to
// stderr, "hashing <file>: n%", at each 10%, so the wait is not silent. A file already hashed is not read, and says nothing.
static std::function<void(const QString &, int)> hashingOnStderr() {
    return [last = std::make_shared<QHash<QString, int>>()](const QString &path, int percent) {
        const int step = percent / 10 * 10;
        const auto seen = last->constFind(path);
        if (seen != last->constEnd() && *seen >= step)
            return;
        last->insert(path, step);
        std::fprintf(stderr, "hashing %s: %d%%\n", QFileInfo(path).fileName().toLocal8Bit().constData(), step);
    };
}

Errors hostDownloadProblems(const QList<HostModelNeed> &lacking, const QList<ProviderInstance> &instances, Context &context,
                            const FetchMissing &fetchMissing) {
    const auto sources = [&] {
        SourceLookup lookup = fetchMissing.sourceLookup ? fetchMissing.sourceLookup(&context.registry, fetchMissing.documentModels)
                                                        : defaultSourceLookup(&context.registry, fetchMissing.documentModels, nullptr, hashingOnStderr());
        if (!fetchMissing.readers.isEmpty())
            lookup.readers = fetchMissing.readers;
        lookup.preferUpload = fetchMissing.uploadAllowed;
        return lookup;
    };
    if (fetchMissing.planned) { // a look: the plan, before anything is said, kept, asked or moved
        *fetchMissing.planned = lacking.isEmpty() ? HostDownloadPlan() : planHostDownloads(lacking, sources());
        return {};
    }
    HostModelCache &kept = fetchMissing.hostModels ? *fetchMissing.hostModels : HostModelCache::shared();
    // A warning of the run on its nodes (#814): in its output and its run.done when the caller takes them, else on the log.
    const auto note = [&](const QString &code, const QString &message, const QStringList &nodes) {
        if (!fetchMissing.notes) {
            context.log(message);
            return;
        }
        for (const QString &node : nodes.isEmpty() ? QStringList{QString()} : nodes) {
            Error warning = makeError(code, message);
            warning.severity = Error::Severity::Warning;
            warning.node = node;
            *fetchMissing.notes << warning;
        }
    };
    const auto hexOf = [](const QString &hash) { return hash.section(QLatin1Char(':'), -1).toLower(); };
    // A file a run read by name and size that its host has hashed since, and that is another file: said on this run's nodes that read it.
    for (const SettledUse &settled : kept.takeSettled()) {
        if (settled.matches)
            continue;
        QStringList nodes;
        for (const HostModelNeed &need : lacking)
            if (need.host == settled.host && hexOf(need.handle.value(QStringLiteral("hash")).toString()) == hexOf(settled.use.expects) && !nodes.contains(need.node))
                nodes << need.node;
        note(QStringLiteral("model_hash_differs"), differsNote(settled), nodes);
    }
    if (lacking.isEmpty())
        return {};
    const HostDownloadPlan plan = planHostDownloads(lacking, sources());
    const QString hosts = plan.hosts().join(QLatin1String(", "));
    if (fetchMissing.replacements)
        *fetchMissing.replacements = plan.uses();
    // Said once the run is going to start: a run refused below does not run the host's file in place of anything.
    const auto sayReplacements = [&] {
        for (const HostDownload &item : plan.items)
            if (!item.replaces.isEmpty() && item.downloadable() && !item.byName && !item.sameName)
                context.log(replacementNote(item)); // the run reads the workflow's own file there
    };
    // The files the hosts have by name and size and not hashed: used now, and the hosts are asked to hash them (#814).
    QMap<QString, QStringList> toHash;
    for (const HostDownload &item : plan.unverified()) {
        if (item.replacement.isEmpty())
            context.log(unverifiedNote(item)); // read elsewhere too: the job names the hash, and the host checks the file before it loads it
        else
            note(QStringLiteral("model_unverified_on_host"), unverifiedNote(item), item.nodes.split(QStringLiteral(", "), Qt::SkipEmptyParts));
        if (!toHash[item.host].contains(item.hostFile))
            toHash[item.host] << item.hostFile;
        const auto instance = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == item.host; });
        if (instance == instances.cend() || item.replacement.isEmpty())
            continue;
        UnverifiedUse use;
        use.name = item.hostFile;
        use.size = item.hostSize;
        use.expects = item.replaces;
        use.model = item.model;
        use.nodes = item.nodes.split(QStringLiteral(", "), Qt::SkipEmptyParts);
        kept.addUnverified(*instance, use);
    }
    if (!toHash.isEmpty()) {
        if (fetchMissing.askToHash)
            fetchMissing.askToHash(toHash);
        else
            askHostsToHash(instances, toHash, 8000, {}, &kept);
    }
    if (!plan.needsDownload()) {
        sayReplacements();
        return {}; // the hosts have the workflow's own files: the run reads them there
    }
    const bool fetches = !plan.toFetch().isEmpty();
    const bool uploads = !plan.toUpload().isEmpty();
    const bool toConfirm = std::any_of(plan.items.cbegin(), plan.items.cend(), [](const HostDownload &item) { return item.sameName; });
    if (!plan.allDownloadable() || (fetches && !fetchMissing.allowed) || (uploads && !fetchMissing.uploadAllowed) || (toConfirm && !fetchMissing.useHostFiles)) {
        QStringList flags;
        if (fetches && !fetchMissing.allowed)
            flags << QStringLiteral("--fetch-missing");
        if (uploads && !fetchMissing.uploadAllowed)
            flags << QStringLiteral("--upload-missing");
        if (toConfirm && !fetchMissing.useHostFiles)
            flags << QStringLiteral("--use-host-files");
        const bool standInRefused = std::any_of(plan.items.cbegin(), plan.items.cend(), [](const HostDownload &item) { return item.sameName && !item.downloadable(); });
        Error error = makeError(QStringLiteral("model_missing"),
                                QStringLiteral("%1 does not have these models:\n  %2").arg(hosts, plan.lines().join(QLatin1String("\n  "))),
                                standInRefused
                                    ? QStringLiteral("The host's own file of that name cannot stand in for the workflow's: this computer or another host also reads the "
                                                     "workflow's file. Put the workflow's file on the host, or run every node that reads it there (Run on).")
                                : plan.allDownloadable() && uploads && !fetchMissing.offered
                                    ? QStringLiteral("Run it with `fugue run <workflow> --on <host> --upload-missing`, which sends the file from this computer"
                                                     "%1, or put the file on the host, or choose another place for the nodes (Run on).")
                                          .arg(fetches ? QStringLiteral(" (add --fetch-missing for the models it can download)") : QString())
                                : plan.allDownloadable() && fetches && !fetchMissing.offered
                                    ? QStringLiteral("Get the models onto the host first (`fugue model get <workflow> --on <host>`), or choose another place for the nodes (Run on).")
                                : plan.allDownloadable() && !fetches && !uploads
                                    ? QStringLiteral("Run again with --use-host-files to use the host's own file of that name, or put the workflow's file there.")
                                : plan.allDownloadable()
                                    ? QStringLiteral("Run again with %1 to have %2 %3%4, or choose another place for the nodes (Run on).")
                                          .arg(flags.join(QStringLiteral(" ")), hosts,
                                               fetches && uploads ? QStringLiteral("download them (%1) and take the files this computer sends (%2: they leave this computer)")
                                                                        .arg(sizeText(plan.totalBytes()), sizeText(plan.uploadBytes()))
                                               : uploads          ? QStringLiteral("take the files this computer sends (%1: they leave this computer)").arg(sizeText(plan.uploadBytes()))
                                                                  : QStringLiteral("download them (%1)").arg(sizeText(plan.totalBytes())),
                                               toConfirm ? QStringLiteral(" and use its own files of the same names") : QString())
                                    : QStringLiteral("Put the files in the host's model folder, or choose another place for the nodes (Run on). Fugue downloads only "
                                                     "models whose source it knows."));
        error.node = lacking.first().node;
        return {error};
    }
    sayReplacements();
    for (const HostDownload &item : plan.items)
        if (item.sameName) // --use-host-files: the run reads the host's own file
            note(QStringLiteral("model_other_size_on_host"), unverifiedNote(item), item.nodes.split(QStringLiteral(", "), Qt::SkipEmptyParts));
    if (!fetches && !uploads)
        return {};
    if (fetches)
        context.log(QStringLiteral("%1 downloads %2 model(s), %3, before the run:").arg(hosts).arg(plan.toFetch().size()).arg(sizeText(plan.totalBytes())));
    if (uploads) // what leaves this computer is named: the person asked for it with the flag, and the log says which files
        context.log(QStringLiteral("This computer sends %1 file(s), %2, to %3 before the run:").arg(plan.toUpload().size()).arg(sizeText(plan.uploadBytes()), hosts));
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
            context.log(QStringLiteral("%1 (%2 of %3): %4").arg(p.stage == QLatin1String("hashing") ? QStringLiteral("Checking")
                                                              : p.stage == QLatin1String("uploading") ? QStringLiteral("Uploading") : QStringLiteral("Downloading"),
                                                              QString::number(p.index + 1), QString::number(p.count), p.model));
        } else if (p.total > 100000000 && tenth > shownTenth && tenth < 10) {
            shownTenth = tenth;
            context.log(QStringLiteral("  %1% (%2 of %3)").arg(tenth * 10).arg(sizeText(p.received), sizeText(p.total)));
        }
    };
    return runHostDownloads(plan, instances, process.hashes, progress, [] { return stopRequested(); }, fetchMissing.fetch, fetchMissing.upload);
}

Errors remoteConsentProblems(const CompiledGraph &graph, Context &context, const QString &workflow, const QJsonObject &allowedNow,
                             const FetchMissing &fetchMissing) {
    const QList<ProviderInstance> instances = registeredInstances(context.registry);
    const bool offMachine = anyOffMachine(instances);
    const auto checked = [&](const QSet<QString> &only = {}) {
        const Process process(context);
        RunOptions options;
        options.workflow = QFileInfo(workflow).absoluteFilePath();
        options.describeOnly = only;
        return checkGraph(graph, process.environment, options);
    };
    // The estimate is said to the caller, and the monthly budget (#403 part 4) is decided on it at once: a run it refuses has fetched and sent
    // nothing, not a model to a host and not a file.
    const auto estimated = [&](const GraphCheck &made) -> Errors {
        const CostEstimate estimate = estimateCost(graph, made, context.registry, made.described);
        if (fetchMissing.cost)
            *fetchMissing.cost = estimate; // #403
        if (!fetchMissing.budget)
            return {};
        fetchMissing.budget->verdict = budgetVerdict(estimate, context, fetchMissing.budget->leave, fetchMissing.budget->way);
        return fetchMissing.budget->verdict.refused;
    };
    // A node a person placed on another computer (a pin, or the workflow's Run on) is checked too, as the window's run is (#405).
    if (!offMachine && !placedElsewhere(graph, instances)) {
        // No consent is asked, but a module on this computer may still charge (it says so in its describe): the estimate is made all the same,
        // asking only the enabled instances that could bill (a stdio module is started to answer; an ssh host on the local network is never
        // opened for a figure: that would start a second helper on its GPU), and only when the caller wants the figure or a budget (#403).
        if (fetchMissing.cost || fetchMissing.budget) {
            QSet<QString> billing;
            for (const ProviderInstance &instance : instances)
                if (instance.enabled && mayBillPerJob(instance))
                    billing.insert(instance.name);
            if (!billing.isEmpty())
                return estimated(checked(billing));
        }
        return {};
    }
    const GraphCheck check = checked();
    if (fetchMissing.cost || fetchMissing.budget)
        if (const Errors over = estimated(check); !over.isEmpty())
            return over;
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
