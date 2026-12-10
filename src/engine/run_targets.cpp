#include "engine/run_targets.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <optional>
#include <vector>

#include "engine/compiler.h"
#include "engine/helper_provider.h"
#include "engine/file_hashes.h"
#include "engine/gpu_memory.h"
#include "engine/model_catalog.h"
#include "engine/model_family.h"
#include "engine/model_library.h"
#include "engine/host_models.h"
#include "engine/readiness.h"
#include "engine/json.h"
#include "engine/remote_consent.h"
#include "engine/remote_helper_provider.h"
#include "engine/settings.h"
#include "engine/trust_store.h"

namespace fugue {

namespace {

bool isHelperKind(const ProviderInstance &instance) {
    return instance.type == QLatin1String("fugue-helper") || instance.type == QLatin1String("runpod") || instance.type == QLatin1String("ssh");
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

bool localHelperInstalled() { return !helperProgram(hasNvidiaGpu()).isEmpty(); }

bool placeCannotRun(const QString &state) {
    return state == QLatin1String("not_running") || state == QLatin1String("not_answering") || state == QLatin1String("no_helper");
}

QString noHelperText() { return QCoreApplication::translate("fugue::RunTargets", "This computer has no Fugue helper installed."); }

QList<RunTarget> workflowTargets(const QList<Candidate> &candidates, bool localHelper) {
    QList<RunTarget> targets;
    targets.append({QString(), QStringLiteral("auto"), QStringLiteral("unknown"), QString()});
    targets.append({QStringLiteral("local"), QStringLiteral("local"), localHelper ? QStringLiteral("ready") : QStringLiteral("no_helper"), QString()});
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

std::optional<Error> packPinnedToHost(const NodeType &type, const QString &path, const QString &pin, const QList<ProviderInstance> &instances) {
    if (pin.isEmpty() || type.packVersion.isEmpty() || TrustStore::isBuiltIn(TrustStore::packOf(type.id)))
        return std::nullopt;
    for (const ProviderInstance &instance : instances)
        if (instance.name == pin && (isPairedHelper(instance) || usesSshSession(instance))) {
            Error error = makeError(QStringLiteral("pack_runs_here_only"),
                                    QStringLiteral("Node %1 is pinned to %2, but pack nodes run on this computer only.").arg(path, pin),
                                    QStringLiteral("Run it on this computer: remove the host pin from the node (Use host, --on or --provider)."));
            error.node = path;
            return error;
        }
    return std::nullopt;
}

bool applyRunOn(Requirement &requirement, const QString &runOn, const QList<Candidate> &candidates) {
    const bool placed = requirement.nodePin.isEmpty() && !runOn.isEmpty() && helperCapabilities().contains(requirement.capability) &&
                        followsRunOn(candidates, runOn, requirement.capability);
    if (placed) {
        if (runOn == QLatin1String("local"))
            requirement.runLocal = true;
        else
            requirement.nodePin = runOn;
    }
    return placed;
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
    Errors refused;
    for (auto pin = check.pins.cbegin(); pin != check.pins.cend(); ++pin) {
        if (!check.unplaced.contains(pin.key()))
            continue;
        // Whatever the reason (a target that does not answer, an answer that failed with any code, no such capability): its first warning.
        const auto why = std::find_if(check.warnings.cbegin(), check.warnings.cend(), [&](const Error &warning) { return warning.node == pin.key(); });
        const QString target = pin.value() == QLatin1String("local") ? QStringLiteral("This computer") : pin.value();
        const QString reason = why != check.warnings.cend() ? why->message : QStringLiteral("nothing there can run it");
        Error error = makeError(QStringLiteral("provider_unreachable"),
                                QStringLiteral("Node %1 is placed on %2 and cannot run there: %3").arg(pin.key(), target, reason),
                                why != check.warnings.cend() && !why->hint.isEmpty() ? why->hint
                                                                                      : QStringLiteral("Start %1, or choose another place for the node (Run on).").arg(target));
        error.node = pin.key();
        refused.append(error);
    }
    return refused;
}

namespace {

// Adds every model handle with a hash found in `value` (a handle, or an object holding handles such as a derived model's parts).
void handlesIn(const QJsonValue &value, QList<QJsonObject> &out) {
    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray())
            handlesIn(item, out);
        return;
    }
    const QJsonObject object = value.toObject();
    if (object.contains(QStringLiteral("resource"))) {
        if (isHostFile(object)) // a hash, or a file's name (one definition with Get ready: host_availability.h); a provider's model name is no file
            out.append(object);
        return;
    }
    for (const QJsonValue &part : object)
        if (part.isObject() || part.isArray())
            handlesIn(part, out);
}

// Whether a node of `type` takes a model through a port of its own (a Resource input).
bool takesModel(const NodeType &type, const Registry &registry) {
    return std::any_of(type.inputs.cbegin(), type.inputs.cend(), [&](const InputSpec &spec) { return registry.portKind(spec.type.type) == PortKind::Resource; });
}

// The model handles a node reads: its own Resource inputs, and through the links of its Resource ports the handles held upstream. A node
// that takes no model of its own but a latent (VAE Decode) reads the model the latent was made with (its meta, components.cpp LatentMeta):
// that of the node that made it.
void modelsOf(const CompiledGraph &graph, const Registry &registry, const QString &path, QSet<QString> &seen, QList<QJsonObject> &out) {
    if (seen.contains(path))
        return;
    seen.insert(path);
    const auto found = graph.nodes.constFind(path);
    if (found == graph.nodes.constEnd())
        return;
    const NodeType *type = registry.nodeTypeFor(found->type, found->version.major);
    const bool throughLatent = type && !takesModel(*type, registry);
    for (auto input = found->inputs.cbegin(); input != found->inputs.cend(); ++input) {
        if (input->kind() == InputValue::Kind::Resource) {
            handlesIn(input->handle(), out);
        } else if (input->kind() == InputValue::Kind::Link && type) {
            const InputSpec *spec = type->input(input.key());
            if (spec && (registry.portKind(spec->type.type) == PortKind::Resource || (throughLatent && spec->type.type.id == QLatin1String("fugue/latent"))))
                modelsOf(graph, registry, input->from().node, seen, out);
        }
    }
}

// Whether the conditioning node `path` takes carries reference images (an edit): a node on its conditioning links with references set.
bool carriesReferences(const CompiledGraph &graph, const Registry &registry, const QString &path, QSet<QString> &seen) {
    if (seen.contains(path))
        return false;
    seen.insert(path);
    const auto found = graph.nodes.constFind(path);
    const NodeType *type = found != graph.nodes.constEnd() ? registry.nodeTypeFor(found->type, found->version.major) : nullptr;
    if (!type)
        return false;
    for (auto input = found->inputs.cbegin(); input != found->inputs.cend(); ++input) {
        if (input.key() == QLatin1String("references") && !input->isEmpty())
            return true;
        const InputSpec *spec = type->input(input.key());
        if (input->kind() == InputValue::Kind::Link && spec && spec->type.type.id == QLatin1String("fugue/conditioning")
            && carriesReferences(graph, registry, input->from().node, seen))
            return true;
    }
    return false;
}

// What decides whether a Sampler on a host reads its text encoder (stage_reads.h): an edit's references on its conditioning, and whether
// its model is one whose edit sample reads it: Qwen-Image, or a model whose family is not known by its file's name (MOSS-Image is none).
fugue_helper::StageFacts stageFacts(const CompiledGraph &graph, const Registry &registry, const QString &path, const QList<QJsonObject> &handles) {
    fugue_helper::StageFacts facts;
    const auto found = graph.nodes.constFind(path);
    const NodeType *type = found != graph.nodes.constEnd() ? registry.nodeTypeFor(found->type, found->version.major) : nullptr;
    if (type)
        for (auto input = found->inputs.cbegin(); input != found->inputs.cend() && !facts.references; ++input) {
            const InputSpec *spec = type->input(input.key());
            QSet<QString> seen;
            facts.references = input->kind() == InputValue::Kind::Link && spec && spec->type.type.id == QLatin1String("fugue/conditioning")
                               && carriesReferences(graph, registry, input->from().node, seen);
        }
    bool known = false, qwen = false;
    for (const QJsonObject &handle : handles) {
        const QString resource = handle.value(QStringLiteral("resource")).toString();
        if (resource != QLatin1String("fugue/diffusion-model") && resource != QLatin1String("fugue/model"))
            continue;
        const QString name = handle.value(QStringLiteral("name")).toString();
        const QString family = modelFamily(resource, name);
        // The helper reads the family from the header, not the name, and the first rule that matches a name wins here: a file named for
        // Qwen-Image or MOSS-Image as well as another family ("qwen-image-krea2") is taken for one that reads it, as an unknown one is.
        static const QRegularExpression named(QStringLiteral("qwen[-_ ]?image|moss"), QRegularExpression::CaseInsensitiveOption);
        if (family.isEmpty() || named.match(name).hasMatch())
            return facts; // not known, or not sure: it reads it
        known = true;
        qwen |= family == QLatin1String("Qwen-Image");
    }
    facts.editReadsTextEncoder = !known || qwen;
    return facts;
}

// The companion tokenizers of the diffusion models among `handles` that are on this machine (MOSS Image's, Ming-Image's): Load Models adds
// the tokenizer to the model only when it runs (components.cpp), so the graph's fixed inputs never list it, and a host would be sent a job
// for a file it does not have and download on run would not offer it. The shape of the file, read here, says which one the model reads
// (ModelShape::tokenizerId); a model file that is not on this machine has none to name (nothing is read for a hash: a check is quick).
void addCompanionTokenizers(const Registry &registry, QList<QJsonObject> &handles) {
    std::optional<FileHashes> hashes; // opened at the first diffusion model: most graphs have none
    std::optional<ModelLibrary> library;
    QSet<QString> listed;
    for (const QJsonObject &handle : std::as_const(handles))
        listed.insert(handle.value(QStringLiteral("hash")).toString());
    const QList<QJsonObject> models = handles;
    for (const QJsonObject &handle : models) {
        const QString resource = handle.value(QStringLiteral("resource")).toString();
        if (resource != QLatin1String("fugue/diffusion-model") && resource != QLatin1String("fugue/model"))
            continue;
        if (!library) {
            hashes.emplace(FileHashes::defaultPath());
            library.emplace(ModelLibrary::current(&registry));
        }
        const Result<QString> found = library->resolve(handle, *hashes, ModelLibrary::Hashing::RememberedOnly);
        if (!found)
            continue;
        const QJsonObject tokenizer = companionTokenizer(found.value());
        if (tokenizer.isEmpty() || listed.contains(tokenizer.value(QStringLiteral("hash")).toString()))
            continue;
        listed.insert(tokenizer.value(QStringLiteral("hash")).toString());
        handles.append(tokenizer);
    }
}

// The files the catalog lists with the models among `handles` (the weights of an ONNX graph, the other graphs of a model in
// several): the graph names only the model a person picks, and the host needs them all. Their hashes go to `added`.
void addCatalogCompanions(QList<QJsonObject> &handles, QSet<QString> *added) {
    std::optional<ModelCatalog> catalog; // read at the first hashed model
    QSet<QString> listed;
    for (const QJsonObject &handle : std::as_const(handles))
        listed.insert(handle.value(QStringLiteral("hash")).toString());
    const QList<QJsonObject> models = handles;
    for (const QJsonObject &handle : models) {
        if (!handle.value(QStringLiteral("hash")).toString().startsWith(QLatin1String("sha256:")))
            continue;
        if (!catalog)
            catalog = ModelCatalog::load();
        for (QJsonObject companion : catalogCompanions(handle, *catalog)) {
            const QString hash = companion.value(QStringLiteral("hash")).toString();
            if (listed.contains(hash))
                continue;
            listed.insert(hash);
            companion.remove(QStringLiteral("source")); // found by its hash, as a model's is
            handles.append(companion);
            if (added)
                added->insert(hash);
        }
    }
}

// The handles node `path` reads: all of them on this machine (a local stage resolves every part of its model, modelFiles), and on a host
// only the parts its stage reads there (helperStageReads). The companion tokenizer of a model is one of them.
QList<QJsonObject> partsRead(const CompiledGraph &graph, const Registry &registry, const QString &path, const NodeType &type, bool onHost,
                             QSet<QString> *companions = nullptr) {
    QSet<QString> seen;
    QList<QJsonObject> handles;
    modelsOf(graph, registry, path, seen, handles);
    addCompanionTokenizers(registry, handles);
    addCatalogCompanions(handles, companions);
    if (!onHost)
        return handles;
    QStringList capabilities;
    if (type.capabilities.isArray()) {
        for (const QJsonValue &capability : type.capabilities.toArray())
            capabilities << capability.toString();
    } else {
        capabilities = type.capabilities.toObject().keys();
    }
    const fugue_helper::StageFacts facts = stageFacts(graph, registry, path, handles);
    QList<QJsonObject> read;
    for (const QJsonObject &handle : std::as_const(handles)) {
        const QString resource = handle.value(QStringLiteral("resource")).toString();
        if (capabilities.isEmpty() || std::any_of(capabilities.cbegin(), capabilities.cend(), [&](const QString &capability) {
                return helperStageReads(capability, resource, facts);
            }))
            read.append(handle);
    }
    return read;
}

} // namespace

bool helperStageReads(const QString &capability, const QString &resource, const fugue_helper::StageFacts &facts) {
    if (!helperCapabilities().contains(capability))
        return true; // another provider's stage: whatever it is given
    return fugue_helper::stageReads(capability.toStdString(), fugue_helper::partOfResource(resource.toStdString()), facts);
}

QMap<QString, QStringList> modelReaders(const CompiledGraph &graph, const Registry &registry, const QMap<QString, QString> &pins,
                                        const QMap<QString, NodeState> &states) {
    QMap<QString, QStringList> readers;
    for (auto node = graph.nodes.cbegin(); node != graph.nodes.cend(); ++node) {
        // A node the check says will not run (it fails, or what it reads does) reads nothing: it would otherwise count as a reader here, having
        // no pin, and hold back a file its stages on a host read.
        if (const NodeState state = states.value(node.key(), NodeState::Stale); state == NodeState::Error || state == NodeState::Skipped)
            continue;
        const NodeType *type = registry.nodeTypeFor(node->type, node->version.major);
        if (!type)
            continue;
        const bool stage = type->capabilities.isArray() ? !type->capabilities.toArray().isEmpty() : !type->capabilities.toObject().isEmpty();
        // A stage a provider runs reads the model where it is placed. A node with no capabilities that makes something other than a model
        // (one of Fugue's own kernels: an upscaler) reads it here, on this machine. A loader (only Resource outputs) reads nothing: its handles
        // reach the readers through their links.
        bool makesData = false;
        for (const OutputSpec &output : type->outputs)
            makesData |= registry.portKind(output.type.type) != PortKind::Resource;
        if (!stage && !makesData)
            continue;
        QString host = stage ? pins.value(node.key()) : QString();
        if (host == QLatin1String("local"))
            host.clear();
        for (const QJsonObject &handle : partsRead(graph, registry, node.key(), *type, !host.isEmpty())) {
            const QString key = modelUseKey(handle); // a file picked and not hashed yet by its type and name
            if (!key.isEmpty() && !readers[key].contains(host))
                readers[key] << host;
        }
    }
    return readers;
}

Errors withoutModelsOnRunTargets(const Errors &warnings, const CompiledGraph &graph, const Registry &registry, const GraphCheck &check,
                                 const QList<ProviderInstance> &instances, const HostHasFn &hostHas) {
    if (!hostHas)
        return warnings;
    QMap<QString, QString> placed; // the nodes the check sent to a host; any other runs here
    for (auto route = check.routes.cbegin(); route != check.routes.cend(); ++route)
        for (const ProviderInstance &instance : instances)
            if (instance.name == route->instance && isHostInstance(instance))
                placed.insert(route.key(), route->instance);
    std::optional<QMap<QString, QStringList>> readers;
    Errors kept;
    for (const Error &warning : warnings) {
        const auto node = warning.code == QLatin1String("model_missing") ? graph.nodes.constFind(warning.node) : graph.nodes.constEnd();
        const InputValue value = node != graph.nodes.constEnd() ? node->inputs.value(warning.input) : InputValue();
        if (value.kind() == InputValue::Kind::Resource) {
            if (!readers)
                readers = modelReaders(graph, registry, placed, check.states);
            const QJsonObject handle = value.handle();
            const QStringList on = readers->value(modelUseKey(handle));
            if (!on.isEmpty() && std::all_of(on.cbegin(), on.cend(), [&](const QString &host) { return onRunTarget(hostHas, host, handle); }))
                continue; // every node that reads it runs on a host that has it: it is not missing where it is read
        }
        kept.append(warning);
    }
    return kept;
}

QList<HostModelNeed> hostModelNeeds(const CompiledGraph &graph, const Registry &registry, const QMap<QString, QString> &pins) {
    QList<HostModelNeed> needs;
    for (auto pin = pins.cbegin(); pin != pins.cend(); ++pin) {
        if (pin.value().isEmpty() || pin.value() == QLatin1String("local"))
            continue;
        const auto node = graph.nodes.constFind(pin.key());
        const NodeType *type = node != graph.nodes.constEnd() ? registry.nodeTypeFor(node->type, node->version.major) : nullptr;
        if (!type)
            continue;
        QSet<QString> companions;
        for (const QJsonObject &handle : partsRead(graph, registry, pin.key(), *type, true, &companions))
            needs.append({pin.key(), pin.value(), handle.value(QStringLiteral("name")).toString(), handle,
                          companions.contains(handle.value(QStringLiteral("hash")).toString())});
    }
    return needs;
}

QList<HostModelNeed> hostModelLacks(const QList<HostModelNeed> &needs, const HostHasFn &hostHas, QStringList *unknownHosts) {
    QList<HostModelNeed> lacking;
    if (!hostHas)
        return lacking;
    QSet<QString> named;
    for (const HostModelNeed &need : needs) {
        const HostHas has = hostHas(need.host, need.handle);
        if (has == HostHas::Unknown) {
            if (unknownHosts && !unknownHosts->contains(need.host))
                *unknownHosts << need.host;
            continue;
        }
        // A file the host has by name and size only (#814) is not verified there: download on run decides (planHostDownloads).
        if ((has != HostHas::Lacks && has != HostHas::ByName) || named.contains(need.node + QLatin1Char('\n') + need.model))
            continue;
        named.insert(need.node + QLatin1Char('\n') + need.model);
        lacking.append(need);
    }
    return lacking;
}

Errors hostModelRefusals(const QList<HostModelNeed> &needs, const HostHasFn &hostHas, QStringList *unknownHosts) {
    Errors refused;
    for (const HostModelNeed &need : hostModelLacks(needs, hostHas, unknownHosts)) {
        Error error = makeError(QStringLiteral("model_missing"),
                                QStringLiteral("Node %1 runs on %2, which does not have the model %3.").arg(need.node, need.host, need.model),
                                QStringLiteral("Get the model onto %1 (Get ready), or choose another place for the node (Run on).").arg(need.host));
        error.node = need.node;
        refused.append(error);
    }
    return refused;
}

namespace {

// askHostsOnce, and with `hashNames` (host to names) the request to hash those files too.
void askHosts(const QList<ProviderInstance> &instances, const QStringList &hosts, const QMap<QString, QStringList> &hashNames, int timeoutMs,
              const HostModelCache::Make &make, CheckAbort *abort, HostModelCache *keepIn) {
    HostModelCache &cache = keepIn ? *keepIn : HostModelCache::shared();
    struct Waiting {
        int left = 0;
        bool over = false;
    };
    std::vector<std::shared_ptr<Provider>> providers;
    const auto waiting = std::make_shared<Waiting>();
    QEventLoop loop;
    for (const ProviderInstance &instance : instances) {
        if (!hosts.contains(instance.name) || !instance.enabled || !isPairedHelper(instance))
            continue;
        const Result<std::shared_ptr<Provider>> made = make ? make(instance) : createProvider(instance);
        auto *remote = made ? dynamic_cast<RemoteHelperProvider *>(made.value().get()) : nullptr;
        if (!remote)
            continue;
        providers.push_back(made.value());
        ++waiting->left;
        const QStringList names = hashNames.value(instance.name);
        remote->listModels(!names.isEmpty(), names, [waiting, &loop, &cache, instance](const Result<QJsonObject> &answer) {
            if (waiting->over) // after the wait ended: the loop is gone
                return;
            if (answer)
                cache.record(instance, answer.value());
            if (--waiting->left == 0)
                QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
        });
    }
    if (waiting->left == 0)
        return;
    // A host that never answers ends the wait; a Cancel or a second Run (abort) ends it at once.
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    if (abort)
        abort->whileWaiting([&loop] { loop.quit(); });
    if (!(abort && abort->wasAborted()))
        loop.exec();
    if (abort)
        abort->whileWaiting({});
    waiting->over = true;
    // A host that has not answered still has its request out: its provider lives on a while (until the reply, or this long), as a refresh's does.
    if (waiting->left > 0)
        QTimer::singleShot(15000, [providers] {});
}

} // namespace

void askHostsOnce(const QList<ProviderInstance> &instances, const QStringList &hosts, int timeoutMs, const HostModelCache::Make &make, CheckAbort *abort,
                  HostModelCache *keepIn) {
    askHosts(instances, hosts, {}, timeoutMs, make, abort, keepIn);
}

void askHostsToHash(const QList<ProviderInstance> &instances, const QMap<QString, QStringList> &names, int timeoutMs, const HostModelCache::Make &make,
                    HostModelCache *keepIn) {
    askHosts(instances, names.keys(), names, timeoutMs, make, nullptr, keepIn);
}

namespace {
constexpr int kHashAskMs = 30000; // the host answers a request to hash at once (it hashes in the background)
} // namespace

void requestHostHashes(const ProviderInstance &instance, const QStringList &names, const std::function<void(bool answered)> &done,
                       const HostModelCache::Make &make, HostModelCache *keepIn) {
    HostModelCache *cache = keepIn ? keepIn : &HostModelCache::shared();
    const Result<std::shared_ptr<Provider>> made = make ? make(instance) : createProvider(instance);
    auto *remote = made && isPairedHelper(instance) && instance.enabled ? dynamic_cast<RemoteHelperProvider *>(made.value().get()) : nullptr;
    if (!remote) {
        QTimer::singleShot(0, [done] {
            if (done)
                done(false);
        });
        return;
    }
    // The provider lives as long as its request, or until the wait for it ends: a host that never answers is given up after kHashAskMs,
    // `done` is told once, and the provider goes (its request with it), so nothing is held for ever and the next ask may go.
    struct Asked {
        std::shared_ptr<Provider> provider;
        std::function<void(bool)> done;
        bool over = false;
    };
    const auto asked = std::make_shared<Asked>(Asked{made.value(), done, false});
    const auto end = [asked](bool ok) {
        if (asked->over)
            return;
        asked->over = true;
        if (asked->done)
            asked->done(ok);
        QTimer::singleShot(0, [provider = std::move(asked->provider)] {}); // not from inside its own reply
    };
    remote->listModels(true, names, [asked, end, cache, instance](const Result<QJsonObject> &answer) {
        if (asked->over)
            return;
        if (answer)
            cache->record(instance, answer.value());
        QTimer::singleShot(0, [end, ok = answer.ok()] { end(ok); });
    });
    QTimer::singleShot(kHashAskMs, [end] { end(false); });
}

Errors preRunRefusals(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, const QList<ProviderInstance> &instances,
                      const HostHasFn &hostHas, const HostModelCache::Make &make, CheckAbort *abort, HostModelCache *keepIn,
                      QList<HostModelNeed> *lacking) {
    Errors refused = placementRefusals(check);
    QSet<QString> refusedNodes;
    for (const Error &error : refused)
        refusedNodes.insert(error.node);
    // A node whose target is down is refused already; one whose result is cached sends nothing, so needs nothing on the host. One that
    // fails or is skipped never sends a job either (modelReaders drops it too), so a file only it reads is not asked for.
    QMap<QString, QString> pins = check.pins;
    for (const QString &node : std::as_const(refusedNodes))
        pins.remove(node);
    for (auto it = pins.begin(); it != pins.end();) {
        const NodeState state = check.states.value(it.key(), NodeState::Stale);
        it = state == NodeState::Stale ? std::next(it) : pins.erase(it);
    }
    const QList<HostModelNeed> needs = hostModelNeeds(graph, registry, pins);
    if (needs.isEmpty())
        return refused;
    const auto hasNow = [&] { return hostHas ? hostHas : HostModelCache::shared().hasFunction(); };
    QStringList unknown;
    QList<HostModelNeed> missing = hostModelLacks(needs, hasNow(), &unknown);
    if (!unknown.isEmpty()) {
        // The host's list is unknown or stale: ask it once (the models operation), then decide on the answer.
        askHostsOnce(instances, unknown, 8000, make, abort, keepIn);
        if (abort && abort->wasAborted())
            return refused; // cut short: the caller starts the run again, nothing is decided here
        missing = hostModelLacks(needs, hasNow(), nullptr);
    }
    if (lacking) {
        *lacking = missing;
        return refused;
    }
    refused += hostModelRefusals(missing, [](const QString &, const QJsonObject &) { return HostHas::Lacks; });
    return refused;
}

bool placedElsewhere(const CompiledGraph &graph, const QList<ProviderInstance> &instances) {
    QSet<QString> names;
    for (auto it = graph.nodes.cbegin(); it != graph.nodes.cend(); ++it) {
        names.insert(it->provider);
        names.insert(it->runOn);
    }
    names.remove(QString());
    names.remove(QStringLiteral("local"));
    names.remove(QStringLiteral("auto"));
    for (const QString &name : std::as_const(names)) {
        const auto found = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == name; });
        if (found == instances.cend())
            return true; // no such instance: the check says so before anything queues
        // A helper or a model server on this machine is checked by the run itself, as before Run on; only another computer needs asking.
        if (found->enabled && (isPairedHelper(*found) || found->type == QLatin1String("runpod") || placementOf(*found) != Placement::ThisMachine))
            return true;
    }
    return false;
}

bool isHostInstance(const ProviderInstance &instance) {
    return instance.enabled && (isPairedHelper(instance) || instance.type == QLatin1String("runpod"));
}

QString soleHostForNoGpu(const QList<ProviderInstance> &instances, bool localHasGpu) {
    if (localHasGpu)
        return {};
    QString found;
    for (const ProviderInstance &instance : instances) {
        // A RunPod instance counts with no pod up: the work goes there and the run says to start it (a run never does).
        if (!isHostInstance(instance))
            continue;
        if (!found.isEmpty())
            return {};
        found = instance.name;
    }
    return found;
}

bool gpuCountsAsUsable(const GpuDevice &device) {
    // An integrated or virtual GPU (a laptop's) is too small for AI nodes; a unified-memory machine with a big heap (Strix Halo, GB10) is not.
    return device.kind == GpuDevice::Kind::Discrete || (device.kind == GpuDevice::Kind::Unified && device.heapMb >= 16 * 1024);
}

std::optional<bool> parseLocalGpuSetting(const QByteArray &text) {
    const QByteArray said = text.trimmed().toLower();
    if (said == "0" || said == "false" || said == "no" || said == "off")
        return false;
    if (said == "1" || said == "true" || said == "yes" || said == "on")
        return true;
    return std::nullopt;
}

bool localHasUsableGpu() {
    if (const std::optional<bool> said = parseLocalGpuSetting(qgetenv("FUGUE_LOCAL_GPU")))
        return *said;
    // Asked on first need (a lone host and Automatic), never at start-up, and kept.
    static const bool has = [] {
        if (hasNvidiaGpu())
            return true;
        const std::optional<GpuDevice> device = GpuMemoryProbe().device();
        return device && gpuCountsAsUsable(*device);
    }();
    return has;
}

ComputerRunOn computerRunOn(const QString &setting, const QList<ProviderInstance> &instances, std::optional<bool> localHasGpu) {
    if (setting.isEmpty() || setting == QLatin1String("auto")) {
        // The probe is asked only when there is exactly one host to prefer: most computers never wait for it.
        if (std::count_if(instances.cbegin(), instances.cend(), isHostInstance) != 1)
            return {};
        return {soleHostForNoGpu(instances, localHasGpu.value_or(localHasUsableGpu())), {}};
    }
    if (setting == QLatin1String("local")
        || std::any_of(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == setting; }))
        return {setting, {}};
    return {{}, setting};
}

QList<ProviderInstance> configuredInstancesQuick(bool *unreadable) {
    if (unreadable)
        *unreadable = false;
    QList<ProviderInstance> instances;
    const Result<QJsonObject> file = readJsonObject(providersPath());
    if (file.ok()) {
        if (const Result<QList<ProviderInstance>> parsed = parseProviderInstances(*file); parsed.ok()) {
            instances = *parsed;
        } else {
            for (const QJsonValue &entry : file->value(QStringLiteral("providers")).toArray()) // a bad entry: the names still count
                instances.append(ProviderInstance{entry.toObject().value(QStringLiteral("name")).toString(), {}, {}, {}, false, {}, {}});
        }
    } else if (QFileInfo::exists(providersPath())) {
        if (unreadable)
            *unreadable = true;
    } else {
        instances = defaultProviderInstances();
    }
    return instances;
}

ComputerRunOn computerRunOn(std::optional<bool> localHasGpu) {
    const QString setting = currentSettings().runOn;
    if (setting == QLatin1String("local"))
        return {setting, {}};
    bool unreadable = false;
    const QList<ProviderInstance> instances = configuredInstancesQuick(&unreadable);
    // Cannot be read now: the run says why. A name is not told missing, and nothing is preferred.
    if (unreadable)
        return setting.isEmpty() || setting == QLatin1String("auto") ? ComputerRunOn{} : ComputerRunOn{setting, {}};
    return computerRunOn(setting, instances, localHasGpu);
}

QString effectiveRunOn(const QString &asked, const QString &workflow) {
    const QString &chosen = asked.isEmpty() ? workflow : asked;
    if (chosen.isEmpty())
        return computerRunOn().target;
    return chosen == QLatin1String("auto") ? QString() : chosen;
}

Error missingRunOnDefault(const QString &name) {
    Error warning = makeError(
        QStringLiteral("unknown_provider"),
        QStringLiteral("Run AI nodes on names \u201c%1\u201d, which is not set up here: Automatic is used.").arg(name),
        QStringLiteral("Choose another place in Settings > General, or add %1 back.").arg(name));
    warning.severity = Error::Severity::Warning;
    return warning;
}

std::function<bool(const QString &host, const QString &capability)> followsRunOnFunction() {
    QList<Candidate> candidates;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        for (const ProviderInstance &instance : loaded.value()) {
            Candidate candidate;
            candidate.instance = instance;
            candidate.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Not asked.")));
            if (isPairedHelper(instance))
                candidate.remembered = rememberedPairedHelper(instance);
            candidates.append(candidate);
        }
    return [candidates](const QString &host, const QString &capability) { return followsRunOn(candidates, host, capability); };
}

} // namespace fugue
