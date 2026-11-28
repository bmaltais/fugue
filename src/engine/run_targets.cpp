#include "engine/run_targets.h"

#include <QSet>
#include <QTimer>

#include <algorithm>
#include <vector>

#include "engine/compiler.h"
#include "engine/helper_provider.h"
#include "engine/remote_consent.h"

namespace fugue {

namespace {

bool isHelperKind(const ProviderInstance &instance) {
    return instance.type == QLatin1String("fugue-helper") || instance.type == QLatin1String("runpod");
}

const Description *known(const Candidate &candidate) {
    if (candidate.description.ok())
        return &candidate.description.value();
    return candidate.remembered ? &*candidate.remembered : nullptr;
}

} // namespace

QString targetKind(const ProviderInstance &instance) {
    if (instance.type == QLatin1String("runpod"))
        return QStringLiteral("runpod");
    if (isPairedHelper(instance))
        return QStringLiteral("host");
    if (placementOf(instance) == Placement::OffMachine)
        return QStringLiteral("cloud");
    if (instance.type == QLatin1String("fugue-helper"))
        return QStringLiteral("local");
    return instance.address.isEmpty() ? QStringLiteral("local") : QStringLiteral("server");
}

QString targetState(const Candidate &candidate) {
    if (candidate.description.ok())
        return QStringLiteral("ready");
    if (candidate.instance.type == QLatin1String("runpod") && candidate.instance.address.isEmpty())
        return QStringLiteral("not_running");
    return QStringLiteral("not_answering");
}

bool canRunCapability(const Candidate &candidate, const QString &capability) {
    if (!candidate.instance.enabled || capability.isEmpty())
        return false;
    if (const Description *said = known(candidate))
        return said->offer(capability) != nullptr;
    // Nothing said yet (a pod that is stopped, a helper never asked): the helper serves the stage capabilities.
    return isHelperKind(candidate.instance) && helperCapabilities().contains(capability);
}

bool canRunAll(const Candidate &candidate, const QList<QStringList> &needs) {
    return !needs.isEmpty() && std::all_of(needs.cbegin(), needs.cend(), [&](const QStringList &anyOf) {
        return std::any_of(anyOf.cbegin(), anyOf.cend(), [&](const QString &capability) { return canRunCapability(candidate, capability); });
    });
}

QList<RunTarget> workflowTargets(const QList<Candidate> &candidates) {
    QList<RunTarget> targets;
    targets.append({QString(), QStringLiteral("auto"), QStringLiteral("unknown"), QString()});
    targets.append({QStringLiteral("local"), QStringLiteral("local"), QStringLiteral("ready"), QString()});
    for (const Candidate &candidate : candidates) {
        if (!candidate.instance.enabled)
            continue;
        const QString kind = targetKind(candidate.instance);
        if (kind == QLatin1String("host") || kind == QLatin1String("runpod"))
            targets.append({candidate.instance.name, kind, targetState(candidate), candidate.instance.name});
    }
    return targets;
}

QList<RunTarget> nodeTargets(const QList<Candidate> &candidates, const QString &capability) {
    QList<RunTarget> targets;
    targets.append({QString(), QStringLiteral("auto"), QStringLiteral("unknown"), QString()});
    for (const Candidate &candidate : candidates)
        if (canRunCapability(candidate, capability))
            targets.append({candidate.instance.name, targetKind(candidate.instance), targetState(candidate), candidate.instance.name});
    return targets;
}

PinOutcome pinNodes(Document &document, const QStringList &nodes, const QString &target, const QList<Candidate> &candidates,
                    const CapabilitiesOf &capabilitiesOf) {
    PinOutcome outcome;
    const Candidate *chosen = nullptr;
    for (const Candidate &candidate : candidates)
        if (candidate.instance.name == target)
            chosen = &candidate;
    QJsonObject layoutNodes = document.layout.value(QStringLiteral("nodes")).toObject();
    bool touched = false;
    for (const QString &id : nodes) {
        if (!document.graph.nodes.contains(id))
            continue;
        if (!target.isEmpty()) {
            if (!chosen || !capabilitiesOf || !canRunAll(*chosen, capabilitiesOf(id))) {
                outcome.refused << id;
                continue;
            }
        }
        document.graph.nodes[id].provider = target;
        QJsonObject entry = layoutNodes.value(id).toObject();
        if (entry.contains(QStringLiteral("host_pin"))) { // a model pick's pin becomes the person's own, or goes with Automatic
            entry.remove(QStringLiteral("host_pin"));
            layoutNodes.insert(id, entry);
            touched = true;
        }
        outcome.pinned << id;
    }
    if (touched)
        document.layout.insert(QStringLiteral("nodes"), layoutNodes);
    return outcome;
}

bool followsRunOn(const QList<Candidate> &candidates, const QString &target, const QString &capability) {
    if (target == QLatin1String("local"))
        return true;
    for (const Candidate &candidate : candidates)
        if (candidate.instance.name == target)
            return !candidate.instance.enabled || known(candidate) == nullptr || canRunCapability(candidate, capability);
    return true;
}

void describeCandidates(const QList<ProviderInstance> &instances, std::function<void(QList<Candidate>)> done, const MakeProvider &make) {
    struct Pending {
        int left = 0;
        QList<Candidate> candidates;
        std::function<void(QList<Candidate>)> done;
        std::vector<std::shared_ptr<Provider>> providers;
    };
    const auto pending = std::make_shared<Pending>();
    pending->done = std::move(done);
    QList<std::shared_ptr<Provider>> asked;
    for (const ProviderInstance &instance : instances) {
        Candidate candidate;
        candidate.instance = instance;
        candidate.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Not asked.")));
        if (isPairedHelper(instance))
            candidate.remembered = rememberedPairedHelper(instance);
        pending->candidates.append(candidate);
        std::shared_ptr<Provider> provider;
        // A RunPod instance with no pod up is not asked: it only says so, and nothing starts a pod (8.12).
        if (instance.enabled && !(instance.type == QLatin1String("runpod") && instance.address.isEmpty())) {
            const Result<std::shared_ptr<Provider>> made = make ? make(instance) : createProvider(instance);
            if (made.ok())
                provider = made.value();
        }
        asked.append(provider);
        pending->left += provider ? 1 : 0;
    }
    if (pending->left == 0) {
        QTimer::singleShot(0, [pending] { pending->done(pending->candidates); });
        return;
    }
    for (qsizetype index = 0; index < asked.size(); ++index) {
        const std::shared_ptr<Provider> &provider = asked.at(index);
        if (!provider)
            continue;
        pending->providers.push_back(provider);
        provider->describe([pending, index](const Result<Description> &described) {
            pending->candidates[index].description = described;
            if (--pending->left == 0)
                QTimer::singleShot(0, [pending] { pending->done(pending->candidates); });
        });
    }
}

Errors placementRefusals(const GraphCheck &check) {
    static const QSet<QString> codes{QStringLiteral("capability_unavailable"), QStringLiteral("model_not_running"), QStringLiteral("model_missing"),
                                     QStringLiteral("provider_unreachable"), QStringLiteral("unknown_provider")};
    Errors refused;
    QSet<QString> named;
    for (const Error &warning : check.warnings) {
        const auto pin = check.pins.constFind(warning.node);
        if (pin == check.pins.cend() || !codes.contains(warning.code) || named.contains(warning.node))
            continue;
        named.insert(warning.node);
        const QString target = pin.value() == QLatin1String("local") ? QStringLiteral("This computer") : pin.value();
        Error error = makeError(QStringLiteral("provider_unreachable"),
                                QStringLiteral("Node %1 is placed on %2 and cannot run there: %3").arg(warning.node, target, warning.message),
                                warning.hint.isEmpty() ? QStringLiteral("Start %1, or choose another place for the node (Run on).").arg(target) : warning.hint);
        error.node = warning.node;
        refused.append(error);
    }
    return refused;
}

bool hasPlacement(const CompiledGraph &graph) {
    for (auto it = graph.nodes.cbegin(); it != graph.nodes.cend(); ++it)
        if (!it->provider.isEmpty() || !it->runOn.isEmpty())
            return true;
    return false;
}

} // namespace fugue
