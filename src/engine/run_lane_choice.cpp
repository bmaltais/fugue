#include "engine/run_lane_choice.h"

#include <QHostAddress>
#include <QHostInfo>
#include <QNetworkInterface>
#include <QSet>
#include <QUrl>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include "engine/paired_placement.h"
#include "engine/remote_consent.h"
#include "engine/run_targets.h"

namespace fugue {

namespace {

std::function<bool(const QString &)> &override() {
    static std::function<bool(const QString &)> function;
    return function;
}

bool ownsAddress(const QHostAddress &address) {
    if (address.isNull() || address.isLoopback() || address == QHostAddress::Any || address == QHostAddress::AnyIPv4 || address == QHostAddress::AnyIPv6)
        return true;
    for (const QHostAddress &own : QNetworkInterface::allAddresses())
        if (own.isEqual(address, QHostAddress::TolerantConversion))
            return true;
    return false;
}

// Whether `needs.gpu` is declared (an object, or true): the node uses this computer's GPU.
bool declaresGpu(const NodeType &type) {
    const QJsonValue gpu = type.needs.value(QStringLiteral("gpu"));
    return gpu.isObject() || (gpu.isBool() && gpu.toBool());
}

// RunPod, or a helper on a paired host over HTTP: the instances whose runs can overlap with a local one. Not an ssh host (its session
// is one process's: two processes would start two helpers on one GPU, spec 8.7), not a cloud service or a model server.
bool isLaneHost(const ProviderInstance &instance) {
    if (!instance.enabled)
        return false;
    if (instance.type == QLatin1String("runpod"))
        return placementOf(instance) != Placement::ThisMachine;
    if (instance.type != QLatin1String("fugue-helper") || !isPairedHelper(instance) || placementOf(instance) == Placement::ThisMachine)
        return false;
    return !isThisComputer(QUrl(instance.address).host());
}

// The nodes that may run: those a sink needs (or nothing reads), through every input except a lazy one that a node declines. A node whose
// other inputs are all literal (or default) says which lazy inputs it takes (its kernel's lazyInputs); with a linked or random input
// nothing is known and every lazy input is followed.
QSet<QString> nodesThatMayRun(const CompiledGraph &graph, const Registry &registry, const Kernels &kernels) {
    QSet<QString> readFrom;
    for (const CompiledNode &node : graph.nodes)
        for (const CompiledLink &link : node.links())
            readFrom.insert(link.from.node);
    QSet<QString> reached;
    QList<QString> pending;
    for (auto it = graph.nodes.constBegin(); it != graph.nodes.constEnd(); ++it)
        if (it->sink || !readFrom.contains(it.key())) {
            reached.insert(it.key());
            pending.append(it.key());
        }
    while (!pending.isEmpty()) {
        const CompiledNode &node = graph.nodes.value(pending.takeLast());
        const NodeType *type = registry.nodeTypeFor(node.type, node.version.major);
        QStringList declined;
        if (type) {
            bool known = true;
            bool lazy = false;
            for (const InputSpec *each : type->inputsOf(node.inputs)) {
                lazy = lazy || each->lazy;
                if (each->lazy)
                    continue;
                const InputValue written = node.inputs.value(each->name);
                known = known && !(written.kind() == InputValue::Kind::Link || written.kind() == InputValue::Kind::Auto || written.kind() == InputValue::Kind::List) &&
                        (!written.isEmpty() || !each->defaultValue.isUndefined() || !each->required());
            }
            if (lazy && known)
                if (const std::shared_ptr<NodeKernel> kernel = kernels.node(*type)) {
                    const QStringList wanted = kernel->lazyInputs(*type, knownInputs(*type, node));
                    for (const InputSpec *each : type->inputsOf(node.inputs))
                        if (each->lazy && !wanted.contains(each->name))
                            declined << each->name;
                }
        }
        for (const CompiledLink &link : node.links()) {
            if (declined.contains(link.input) || reached.contains(link.from.node))
                continue;
            reached.insert(link.from.node);
            pending.append(link.from.node);
        }
    }
    return reached;
}

} // namespace

bool isThisComputer(const QString &host) {
    if (override())
        return override()(host);
    if (host.isEmpty())
        return true;
    // Its own name first: a host name may be all digits, which would read as an address.
    const QString name = host.toLower();
    const QString own = QHostInfo::localHostName().toLower();
    if (!own.isEmpty() && (name == own || name == own + QLatin1Char('.') + QHostInfo::localDomainName().toLower() || name.section(QLatin1Char('.'), 0, 0) == own))
        return true;
    QHostAddress address;
    if (address.setAddress(host))
        return ownsAddress(address);
    if (name == QStringLiteral("localhost") || name.endsWith(QStringLiteral(".localhost")))
        return true;
    // A name that resolves to one of this computer's addresses. A lookup that does not answer in time says "this computer": the run then
    // stays in the local lane, which is always safe.
    auto answer = std::make_shared<std::promise<QList<QHostAddress>>>();
    std::future<QList<QHostAddress>> addresses = answer->get_future();
    std::thread([answer, host] { answer->set_value(QHostInfo::fromName(host).addresses()); }).detach();
    if (addresses.wait_for(std::chrono::milliseconds(1500)) != std::future_status::ready)
        return true;
    const QList<QHostAddress> found = addresses.get();
    return std::any_of(found.cbegin(), found.cend(), ownsAddress);
}

void setThisComputerForTest(std::function<bool(const QString &host)> isThis) { override() = std::move(isThis); }

bool isLaneInstance(const ProviderInstance &instance) { return isLaneHost(instance); }

std::optional<Error> laneInstanceError(const QString &instance, const QList<ProviderInstance> &instances) {
    const auto found = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &each) { return each.name == instance; });
    if (found != instances.cend() && isLaneHost(*found))
        return std::nullopt;
    return makeError(QStringLiteral("placed_elsewhere"),
                     found == instances.cend() ? QStringLiteral("%1 is not among the providers any more, and this run goes only on it.").arg(instance)
                                               : QStringLiteral("%1 is no longer a RunPod instance or a paired helper on another machine (it is this computer, or another kind of instance), "
                                                                "and this run goes only on it.")
                                                     .arg(instance),
                     QStringLiteral("Start the run again: where its nodes go is decided when it is queued, and the providers have changed since."));
}

QString laneInstanceFor(const CompiledGraph &graph, const Registry &registry, const Kernels &kernels, const QList<ProviderInstance> &instances) {
    QList<Candidate> candidates;
    for (const ProviderInstance &instance : instances) {
        Candidate candidate;
        candidate.instance = instance;
        candidate.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Not asked.")));
        if (isPairedHelper(instance))
            candidate.remembered = rememberedPairedHelper(instance);
        candidates.append(candidate);
    }
    QString lane;
    for (const QString &path : nodesThatMayRun(graph, registry, kernels)) {
        const CompiledNode &node = graph.nodes.value(path);
        const NodeType *type = registry.nodeTypeFor(node.type, node.version.major);
        if (!type)
            return {};
        std::optional<Requirement> requirement = kernelRequirement(kernels, *type, knownInputs(*type, node));
        if (!requirement || requirement->capability.isEmpty()) { // not a provider node: it runs here
            if (declaresGpu(*type))
                return {};
            continue;
        }
        requirement->nodePin = node.provider;
        requirement->workflowPin.clear();
        applyRunOn(*requirement, node.runOn, candidates);
        if (requirement->runLocal || requirement->nodePin.isEmpty())
            return {}; // This computer, or Automatic: not a lane
        if (!lane.isEmpty() && lane != requirement->nodePin)
            return {};
        lane = requirement->nodePin;
    }
    if (lane.isEmpty())
        return {};
    const auto found = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &instance) { return instance.name == lane; });
    return found != instances.cend() && isLaneHost(*found) ? lane : QString();
}

} // namespace fugue
