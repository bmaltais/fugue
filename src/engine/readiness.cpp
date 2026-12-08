#include "engine/readiness.h"
#include "engine/model_use.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QStorageInfo>
#include <QTimer>
#include <QUrl>
#include "engine/version.h"

#include <algorithm>

#include "engine/document.h"
#include "engine/file_hashes.h"
#include "engine/helper_provider.h"
#include "engine/lazy_reach.h"
#include "engine/model_catalog.h"
#include "engine/pack_loader.h"
#include "engine/paths.h"
#include "engine/providers.h"
#include "engine/registry.h"
#include "engine/run_targets.h"

namespace fugue {

namespace {

QString plural(int count, const QString &one, const QString &many) {
    return QStringLiteral("%1 %2").arg(count).arg(count == 1 ? one : many);
}

qint64 freeAt(const QString &folder) {
    QString at = QDir::cleanPath(folder);
    while (!at.isEmpty() && !QFileInfo(at).isDir()) {
        const QString parent = QFileInfo(at).absolutePath();
        if (parent == at)
            break;
        at = parent;
    }
    const QStorageInfo info(at);
    return info.isValid() && info.isReady() ? info.bytesAvailable() : -1;
}

Error problem(const QString &code, const QString &message, const QString &hint = {}) {
    Error error = makeError(code, message, hint);
    error.severity = Error::Severity::Warning;
    return error;
}

QString sourceText(const PackSource &source) {
    if (source.location.isEmpty())
        return {};
    return source.ref.isEmpty() ? source.location : QStringLiteral("%1 at %2").arg(source.location, source.ref);
}

QString packName(const PackSummary &pack) { return pack.name.isEmpty() ? pack.id : pack.name; }

// What a node of this type asks for, one any-of list (NodeType::capabilities); empty for a type no provider serves.
QStringList capabilitiesOf(const NodeType &type) {
    QStringList capabilities;
    for (const QJsonValue &value : type.capabilities.toArray())
        if (value.isString())
            capabilities << value.toString();
    return capabilities;
}

// Whether a node that asks for `needs` reads a model part of resource type `resource` on a helper host (run_targets.h helperStageReads): a
// Sampler there does not read the text encoder. With no needs it reads all.
bool readsOnHost(const QStringList &needs, const QString &resource) {
    return needs.isEmpty() || std::any_of(needs.cbegin(), needs.cend(), [&](const QString &capability) { return helperStageReads(capability, resource); });
}

// Which pins read each model (#405): from the nodes that take a model (a type with capabilities), back through the links of their
// Resource ports to the nodes that hold the handle. `pin` is the node's own, else the enclosing instance's or the workflow's, as the
// compiler resolves it; `automatic` marks a pin a model pick made on its own (it gives way to Run on).
void collectUses(const Registry &registry, const Nodes &nodes, const QString &id, const QString &pin, bool automatic, const QStringList &needs,
                 QSet<QString> &seen, QMap<QString, ReadinessRequest::ModelUse> &uses) {
    if (seen.contains(id))
        return;
    seen.insert(id);
    const auto found = nodes.constFind(id);
    if (found == nodes.constEnd())
        return;
    const NodeType *type = registry.nodeTypeFor(found->type, found->version.major);
    // A node that takes no model of its own but a latent (VAE Decode) reads the model the latent was made with, as run_targets.cpp modelsOf.
    const bool throughLatent = type && std::none_of(type->inputs.cbegin(), type->inputs.cend(), [&](const InputSpec &spec) {
        return registry.portKind(spec.type.type) == PortKind::Resource;
    });
    for (auto input = found->inputs.cbegin(); input != found->inputs.cend(); ++input) {
        if (input->kind() == InputValue::Kind::Resource) {
            const QString hash = modelUseKey(input->handle());
            if (hash.isEmpty())
                continue;
            ReadinessRequest::ModelUse &use = uses[hash];
            if (pin.isEmpty()) {
                use.unpinned = true;
                use.unpinnedNeeds.append(needs);
            } else if (automatic) {
                use.autoPins.append(pin);
                use.autoNeeds.append(needs);
            } else if (!use.pins.contains(pin) && (pin == QLatin1String("local") || readsOnHost(needs, input->handle().value(QStringLiteral("resource")).toString())))
                use.pins << pin; // a node placed on a host counts only for the parts its stage reads there
        } else if (input->kind() == InputValue::Kind::Link && type) {
            const auto spec = std::find_if(type->inputs.cbegin(), type->inputs.cend(), [&](const InputSpec &each) { return each.name == input.key(); });
            if (spec != type->inputs.cend() && (registry.portKind(spec->type.type) == PortKind::Resource
                                                || (throughLatent && spec->type.type.id == QLatin1String("fugue/latent"))))
                collectUses(registry, nodes, input->from().node, pin, automatic, needs, seen, uses);
        }
    }
}

// Every provider node of `nodes` and, through a group instance, of its definition (nested too), each under the pin the compiler gives it:
// its own, else the instance's, else the workflow's (compiler.cpp pinOf).
void collectScope(const Document &document, const Registry &registry, const Nodes &nodes, const QString &outer, bool outerAutomatic, bool top, int depth,
                  QMap<QString, ReadinessRequest::ModelUse> &uses) {
    for (auto it = nodes.cbegin(); it != nodes.cend(); ++it) {
        // A pin a model pick made on its own (top level only) gives way to Run on; so does what inherits it, inside a group instance too.
        const bool own = !it->provider.isEmpty();
        const bool automatic = own ? top && document.hasAutomaticPin(it.key()) : outerAutomatic;
        const QString pin = own ? it->provider : outer;
        if (const GroupDefinition *group = document.group(it->type)) {
            if (depth < 8)
                collectScope(document, registry, group->nodes, pin, automatic, false, depth + 1, uses);
            continue;
        }
        const NodeType *type = registry.nodeTypeFor(it->type, it->version.major);
        if (!type || type->capabilities.toArray().isEmpty())
            continue;
        QSet<QString> seen;
        collectUses(registry, nodes, it.key(), pin, automatic, capabilitiesOf(*type), seen, uses);
    }
}

QMap<QString, ReadinessRequest::ModelUse> usesOf(const Document &document, const Registry &registry) {
    QMap<QString, ReadinessRequest::ModelUse> uses;
    collectScope(document, registry, document.graph.nodes, document.graph.provider, false, true, 0, uses);
    return uses;
}

} // namespace

QString modelUseKey(const QJsonObject &handle) {
    const QString hash = handle.value(QStringLiteral("hash")).toString();
    if (!hash.isEmpty())
        return hash;
    const QString name = handle.value(QStringLiteral("name")).toString();
    return name.isEmpty() ? QString() : QStringLiteral("name:") + handle.value(QStringLiteral("resource")).toString() + QLatin1Char('/') + name;
}

ReadinessRequest requestFor(const Document &document, const Registry &registry, const QList<CarriedPack> &carried,
                            const QString &baseFolder) {
    ReadinessRequest request;
    request.models = modelsToHave(document, registry); // not a model only a Switch's lazy side holds (#557)
    request.optionalModels = optionalModels(document, registry); // offered apart (#594)
    request.unhashedFiles = document.unhashedFiles();            // a host is asked for these by name and size (#405)
    request.recordedModels = document.requirements.value(QStringLiteral("models")).toArray();
    request.runOn = effectiveRunOn({}, document.graph.runOn); // "Run on" a host counts that host's models (#405, #941)
    request.uses = usesOf(document, registry);                // and so does a node pinned to one
    request.usesKnown = true;
    const QStringList needed = packsNeeded(document, registry);
    const QJsonObject recorded = document.requirements.value(QStringLiteral("packs")).toObject();
    for (const PackUse &use : TrustStore::packsUsed(document, registry)) {
        WantedPack want;
        want.id = use.id;
        want.version = use.version;
        want.needsInstall = needed.contains(use.id);
        const QJsonObject entry = recorded.value(use.id).toObject();
        want.name = entry.value(QStringLiteral("name")).toString();
        const auto own = std::find_if(carried.cbegin(), carried.cend(), [&](const CarriedPack &c) { return c.id == use.id; });
        if (own != carried.cend()) {
            want.hasSource = true;
            want.source = PackSource{PackSource::Kind::Path, own->folder, {}, {}};
            if (!own->name.isEmpty())
                want.name = own->name;
        } else if (const QString source = entry.value(QStringLiteral("source")).toString(); !source.isEmpty()) {
            // A folder (relative to the workflow's own, not the working directory), or a real git address; else no source.
            const QString folder = QFileInfo(source).isRelative() && !baseFolder.isEmpty() ? QDir(baseFolder).absoluteFilePath(source) : source;
            if (QFileInfo(folder).isDir()) {
                want.hasSource = true;
                want.source = PackSource{PackSource::Kind::Path, QDir::cleanPath(folder), {}, {}};
            } else if (looksLikeGitUrl(source)) {
                want.hasSource = true;
                want.source = PackSource{PackSource::Kind::Git, source, entry.value(QStringLiteral("ref")).toString(), {}};
            }
        }
        request.packs.append(want);
    }
    return request;
}

void ReadinessPlan::recount() {
    environmentBytes = 0;
    unknownEnvironments = 0;
    for (const ReadinessPack &row : std::as_const(packs)) {
        if (!row.hasEnvironment())
            continue;
        if (row.pack.setupSize >= 0)
            environmentBytes += row.pack.setupSize;
        else
            ++unknownEnvironments;
    }
}

int ReadinessPlan::installCount() const {
    return int(std::count_if(packs.cbegin(), packs.cend(), [](const ReadinessPack &p) { return p.installs(); }));
}
int ReadinessPlan::trustOnlyCount() const {
    return int(std::count_if(packs.cbegin(), packs.cend(), [](const ReadinessPack &p) { return p.action == ReadinessPack::Action::Trust; }));
}
int ReadinessPlan::environmentCount() const {
    return int(std::count_if(packs.cbegin(), packs.cend(), [](const ReadinessPack &p) { return p.hasEnvironment(); }));
}

int ReadinessPlan::deferredCount() const {
    return int(std::count_if(models.cbegin(), models.cend(), [](const ReadinessModel &m) { return m.deferred; }));
}

QString ReadinessPlan::headline() const {
    QStringList parts;
    if (const int n = installCount())
        parts << QStringLiteral("install %1").arg(plural(n, QStringLiteral("pack"), QStringLiteral("packs")));
    if (const int n = trustOnlyCount())
        parts << QStringLiteral("trust %1").arg(plural(n, QStringLiteral("pack"), QStringLiteral("packs")));
    if (const int n = environmentCount())
        parts << QStringLiteral("set up %1").arg(plural(n, QStringLiteral("environment"), QStringLiteral("environments")));
    const int onHost = int(std::count_if(models.cbegin(), models.cend(), [](const ReadinessModel &m) { return m.hostOnly; }));
    if (onHost > 0)
        parts << QStringLiteral("have the host get %1").arg(plural(onHost, QStringLiteral("model"), QStringLiteral("models")));
    if (models.size() > onHost) {
        QString text = QStringLiteral("download %1").arg(plural(int(models.size()) - onHost, QStringLiteral("model"), QStringLiteral("models")));
        if (downloadBytes > 0)
            text += QStringLiteral(" (%1%2)").arg(unknownSizes ? QStringLiteral("at least ") : QString(), sizeText(downloadBytes));
        parts << text;
    }
    if (parts.isEmpty())
        return QStringLiteral("Nothing to get ready.");
    const QString last = parts.takeLast();
    return QStringLiteral("Fugue will %1.").arg(parts.isEmpty() ? last : parts.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last);
}

QStringList ReadinessPlan::lines() const {
    QStringList out{headline(), QString()};
    for (const ReadinessPack &row : packs) {
        const PackSummary &p = row.pack;
        out << QStringLiteral("  %1 %2 %3 (%4)").arg(row.installs() ? QStringLiteral("Install and trust pack:")
                                                      : row.action == ReadinessPack::Action::Setup ? QStringLiteral("Set up pack:")
                                                                                                   : QStringLiteral("Trust pack:"),
                                                  packName(p), p.version, p.id);
        if (const QString from = sourceText(p.source); row.installs() && !from.isEmpty())
            out << QStringLiteral("    From:      %1").arg(from);
        if (row.pending) {
            out << QStringLiteral("    Details after download: what it runs as, what it declares and its setup are shown by the pack itself once fetched (https only, 200 MB at most);");
            out << QStringLiteral("    a pack that declares network, file or GPU access, reads secrets or has a setup asks once more before it is installed.");
            continue;
        }
        out << QStringLiteral("    Runs as:   %1").arg(p.runtimeKinds.isEmpty() ? QStringLiteral("(no nodes)") : p.runtimeKinds.join(QStringLiteral(", ")));
        out << QStringLiteral("    Declares:  %1").arg(p.permissions.isEmpty() ? QStringLiteral("nothing (network, files, GPU)") : p.permissions.join(QStringLiteral(", ")));
        if (!p.secrets.isEmpty())
            out << QStringLiteral("    Reads:     the secrets %1 (you set their values; they are never in a workflow)").arg(p.secrets.join(QStringLiteral(", ")));
        if (row.hasEnvironment()) {
            out << QStringLiteral("    Setup:     %1%2").arg(displayCommand(p.setupCommand),
                                                         p.setupSize >= 0 ? QStringLiteral(" (downloads %1)").arg(sizeText(p.setupSize)) : QString());
            if (!p.setupDescription.isEmpty())
                out << QStringLiteral("               %1").arg(p.setupDescription);
        }
    }
    if (!packs.isEmpty())
        out << QStringLiteral("  Fugue enforces no sandbox: a trusted pack runs programs as you.");
    for (const ReadinessModel &m : models) {
        if (m.hostOnly) {
            out << QStringLiteral("  Get on %1: %2 (%3) from %4; %1 downloads it itself").arg(m.fetchOn, m.name, m.size >= 0 ? sizeText(m.size) : QStringLiteral("size not recorded"), m.host);
            continue;
        }
        out << QStringLiteral("  Download model: %1 (%2) from %3%4").arg(m.name, m.size >= 0 ? sizeText(m.size) : QStringLiteral("size not recorded"), m.host,
                                                                          m.license.isEmpty() ? QString() : QStringLiteral(", licence %1").arg(m.license));
        if (!m.fetchOffers.isEmpty()) {
            QStringList hostNames;
            for (const HostFetchOffer &offer : m.fetchOffers)
                hostNames << offer.host;
            out << QStringLiteral("    Or on:     %1 can fetch it itself (`fugue model get --on %2 <workflow>`)").arg(hostNames.join(QStringLiteral(", ")), hostNames.first());
        }
        if (m.deferred)
            out << QStringLiteral("    Into:      its %1 folder under %2, once the pack is in (type from %3)")
                       .arg(m.resource, destination, m.typeFrom.isEmpty() ? QStringLiteral("a pack in this list") : m.typeFrom);
        else
            out << QStringLiteral("    Into:      %1").arg(m.folder);
    }
    if (!models.isEmpty()) {
        out << QStringLiteral("  Models go into %1%2").arg(destination, freeBytes >= 0 ? QStringLiteral(" (%1 free)").arg(sizeText(freeBytes)) : QString());
        if (lowSpace())
            out << QStringLiteral("  There is not enough free space there for the download; change Settings > Folders > Download models into.");
    }
    for (const ReadinessModel &m : optionalModels)
        out << QStringLiteral("  Optional model, only if a Switch's other branch is chosen: %1 (%2) from %3")
                   .arg(m.name, m.size >= 0 ? sizeText(m.size) : QStringLiteral("size not recorded"), m.host);
    for (const HostedModel &m : hosted)
        out << QStringLiteral("  Model on %1: %2 (nothing to download here)").arg(m.host, m.name);
    for (const Error &p : problems)
        out << QStringLiteral("  Cannot do: %1").arg(p.message);
    return out;
}

namespace {
QJsonArray fetchHostNames(const ReadinessModel &model) {
    QJsonArray names;
    for (const HostFetchOffer &offer : model.fetchOffers)
        names.append(offer.host);
    return names;
}
} // namespace

HostFetchJob ReadinessModel::hostJob() const {
    HostFetchJob job;
    job.name = hostFolder.isEmpty() ? name : hostFolder + QLatin1Char('/') + name;
    job.sha256 = entry.value(QStringLiteral("hash")).toString();
    job.size = size;
    job.source = QUrl(sourceUrl);
    return job;
}

QJsonObject ReadinessPlan::toJson() const {
    QJsonArray packRows, modelRows;
    for (const ReadinessPack &row : packs) {
        const PackSummary &p = row.pack;
        QJsonObject o{{"action", row.installs() ? "install" : row.action == ReadinessPack::Action::Setup ? "setup" : "trust"}, {"pending", row.pending}, {"id", p.id}, {"version", p.version}, {"name", p.name},
                      {"runtime", QJsonArray::fromStringList(p.runtimeKinds)}, {"permissions", QJsonArray::fromStringList(p.permissions)},
                      {"secrets", QJsonArray::fromStringList(p.secrets)}};
        if (const QString from = sourceText(p.source); !from.isEmpty())
            o.insert("source", from);
        if (row.hasEnvironment())
            o.insert("setup", QJsonObject{{"command", QJsonArray::fromStringList(p.setupCommand)}, {"description", p.setupDescription},
                                          {"size", p.setupSize >= 0 ? QJsonValue(double(p.setupSize)) : QJsonValue()}});
        packRows.append(o);
    }
    for (const ReadinessModel &m : models)
        modelRows.append(QJsonObject{{"name", m.name}, {"resource", m.resource}, {"license", m.license}, {"host", m.host},
                                     {"size", m.size >= 0 ? QJsonValue(double(m.size)) : QJsonValue()}, {"folder", m.folder}, {"path", m.target.path},
                                     {"type_from", m.typeFrom}, {"deferred", m.deferred}, {"fetch_hosts", fetchHostNames(m)},
                                     {"host_only", m.hostOnly}, {"fetch_on", m.fetchOn}});
    QJsonObject json{{"headline", headline()}, {"packs", packRows}, {"models", modelRows}, {"destination", destination},
                     {"download_bytes", double(downloadBytes)}, {"unknown_sizes", unknownSizes},
                     {"environment_bytes", double(environmentBytes)}, {"free_bytes", double(freeBytes)},
                     {"low_space", lowSpace()}, {"problems", fugue::toJson(problems)}};
    if (!hosted.isEmpty()) { // on a paired host's model list (#735)
        QJsonArray hostedRows;
        for (const HostedModel &m : hosted)
            hostedRows.append(QJsonObject{{"name", m.name}, {"host", m.host}, {"hash", m.handle.value("hash")}});
        json.insert("hosted", hostedRows);
    }
    if (!optionalModels.isEmpty()) { // only a Switch's other branch needs them (#594)
        QJsonArray optionalRows;
        for (const ReadinessModel &m : optionalModels)
            optionalRows.append(QJsonObject{{"name", m.name}, {"resource", m.resource}, {"license", m.license}, {"host", m.host},
                                            {"size", m.size >= 0 ? QJsonValue(double(m.size)) : QJsonValue()}, {"folder", m.folder}});
        json.insert("optional_models", optionalRows);
    }
    return json;
}

namespace {

// The workflow's own record of `model` (with its source and size), found again by name and type.
QJsonObject entryOf(const QJsonArray &entries, const MissingModel &model) {
    for (const QJsonValue &value : entries) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("name")) == model.handle.value(QStringLiteral("name"))
            && entry.value(QStringLiteral("resource")) == model.handle.value(QStringLiteral("resource"))
            && entry.value(QStringLiteral("hash")) == model.handle.value(QStringLiteral("hash")))
            return entry;
    }
    return model.handle;
}

// The ids of the port types a pack folder declares in its pack.json.
QStringList declaredTypeIds(const QString &folder) {
    QFile file(folder + QStringLiteral("/pack.json"));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QStringList ids;
    for (const QJsonValue &type : QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("types")).toArray())
        ids << type.toObject().value(QStringLiteral("id")).toString();
    return ids;
}

// When the model's type is not known here but a pack this plan installs gives it (or may: a git pack is not read before the
// yes), the name of that pack ("a pack in this list" when it cannot be told); else nothing, and the model is planned now.
std::optional<QString> typeFromPack(const ReadinessPlan &plan, const QString &resource, const ModelLibrary &library) {
    const std::optional<PortType> type = PortType::parse(resource);
    if (type && !library.downloadFolder(*type).isEmpty())
        return std::nullopt;
    const QString id = type ? type->id : resource;
    QStringList pending;
    for (const ReadinessPack &row : plan.packs) {
        if (!row.installs())
            continue;
        const QString name = packName(row.pack);
        if (row.pending)
            pending << name;
        else if (row.prepared && declaredTypeIds(row.prepared->folder).contains(id))
            return name;
    }
    if (pending.isEmpty())
        return std::nullopt;
    return pending.size() == 1 ? pending.first() : QString();
}

} // namespace

ModelReadAt modelReadAt(const ReadinessRequest &request, const ReadinessEnv &env, const QString &useKey, const QJsonObject &asked) {
    ReadinessRequest::ModelUse use = request.uses.value(useKey, ReadinessRequest::ModelUse{{}, true, {}, {}, {}});
    const QString resource = asked.value(QStringLiteral("resource")).toString();
    if (request.usesKnown && !request.uses.contains(useKey))
        use = ReadinessRequest::ModelUse{}; // read by Fugue's own kernels only: they run here, whatever Run on says
    const bool runOnChosen = !request.runOn.isEmpty() && request.runOn != QLatin1String("auto");
    for (qsizetype i = 0; i < use.autoPins.size(); ++i) { // a model pick's own pin gives way to the workflow's Run on
        if (runOnChosen) {
            use.unpinned = true;
            use.unpinnedNeeds.append(use.autoNeeds.value(i));
        } else if (!use.pins.contains(use.autoPins.at(i)) && readsOnHost(use.autoNeeds.value(i), resource))
            use.pins << use.autoPins.at(i);
    }
    QStringList hosts;
    bool here = false;
    const auto toHost = [&](const QString &pin) {
        if (!hosts.contains(pin))
            hosts << pin;
    };
    if (use.unpinned) {
        if (!request.runsOnHost()) {
            // Automatic: each node reads the file where Automatic sends it (#848), a host only the parts its stage reads there.
            const QList<QStringList> each = use.unpinnedNeeds.isEmpty() ? QList<QStringList>{{}} : use.unpinnedNeeds;
            for (const QStringList &needs : each) {
                const QString target = env.automaticOn && request.runOn != QLatin1String("local") ? env.automaticOn(needs) : QString();
                if (target.isEmpty())
                    here = true;
                else if (readsOnHost(needs, resource))
                    toHost(target);
            }
        } else if (use.unpinnedNeeds.isEmpty())
            toHost(request.runOn);
        else if (!env.followsRunOn) {
            if (std::any_of(use.unpinnedNeeds.cbegin(), use.unpinnedNeeds.cend(),
                            [&](const QStringList &needs) { return readsOnHost(needs, resource); }))
                toHost(request.runOn);
        }
        else {
            // Only the nodes the host can run follow it (the scheduler's test); the others stay on Automatic and read the file here.
            for (const QStringList &needs : std::as_const(use.unpinnedNeeds)) {
                const bool follows = std::any_of(needs.cbegin(), needs.cend(), [&](const QString &capability) {
                    return helperCapabilities().contains(capability) && env.followsRunOn(request.runOn, capability);
                });
                if (!follows)
                    here = true;
                else if (readsOnHost(needs, resource)) // a node that follows Run on reads there only the parts its stage reads
                    toHost(request.runOn);
            }
        }
    }
    for (const QString &pin : use.pins) {
        if (request.runsOnHost() && pin == request.runOn)
            toHost(pin);
        else if (env.hostHas && env.hostHas(pin, asked) != HostHas::NotAHost)
            toHost(pin);
        else
            here = true;
    }
    return {hosts, here};
}

bool readByTargets(const ReadinessRequest &request, const ReadinessEnv &env) {
    return request.runsOnHost() || (!request.uses.isEmpty() && env.hostHas);
}

bool onRunTargets(const ReadinessRequest &request, const ReadinessEnv &env, const QJsonObject &asked) {
    const QString key = modelUseKey(asked);
    if (key.isEmpty() || !readByTargets(request, env))
        return false;
    const ModelReadAt at = modelReadAt(request, env, key, asked);
    return !at.here && !at.hosts.isEmpty()
           && std::all_of(at.hosts.cbegin(), at.hosts.cend(), [&](const QString &host) { return onRunTarget(env.hostHas, host, asked); });
}

ReadinessPlan buildReadinessPlan(const ReadinessRequest &request, const ReadinessEnv &env) {
    ReadinessPlan plan;
    PackPrompts prompts = env.prompts;
    for (const WantedPack &want : request.packs) {
        const bool installedHere = env.registry && !env.registry->packVersion(want.id).isEmpty();
        if (want.needsInstall) {
            if (installedHere) {
                plan.problems << problem(QStringLiteral("pack_update"),
                                         QStringLiteral("The pack %1 is installed at another version than this needs.").arg(want.id),
                                         QStringLiteral("Update it in Settings > Packs or with `fugue pack update %1`; an update asks on its own.").arg(want.id));
                continue;
            }
            if (!want.hasSource) {
                plan.problems << problem(QStringLiteral("pack_source_unknown"),
                                         QStringLiteral("The pack %1 is not installed and nothing says where to get it.").arg(want.id),
                                         QStringLiteral("Install it with `fugue pack add <folder|git-url>`."));
                continue;
            }
            if (want.source.kind == PackSource::Kind::Git) {
                // Nothing is fetched before the yes: the row shows what the workflow records.
                if (!looksLikeGitUrl(want.source.location) || want.source.ref.isEmpty()) {
                    plan.problems << problem(QStringLiteral("pack_source_unknown"),
                                             QStringLiteral("The pack %1 comes from %2, which is not a git address pinned to a tag or a commit.").arg(want.id, want.source.location),
                                             QStringLiteral("Install it yourself with `fugue pack add <folder|git-url> --ref <tag|commit>`."));
                    continue;
                }
                ReadinessPack row;
                row.pending = true;
                row.pack.id = want.id;
                row.pack.version = want.version;
                row.pack.name = want.name;
                row.pack.source = want.source;
                plan.packs.append(row);
                continue;
            }
            const Result<std::shared_ptr<PreparedPack>> prepared = preparePack(want.source, env.packsDir, prompts);
            if (!prepared) {
                Error e = prepared.error();
                e.severity = Error::Severity::Warning;
                plan.problems << e;
                continue;
            }
            // It must be the pack the workflow needs: its id, and the major its nodes were made with.
            const PackSummary &shown = (*prepared)->summary;
            const std::optional<Version> wantedVersion = Version::parse(want.version);
            if (shown.id != want.id || (wantedVersion && Version::parse(shown.version) && Version::parse(shown.version)->major != wantedVersion->major)) {
                plan.problems << problem(QStringLiteral("pack_invalid"),
                                         QStringLiteral("%1 holds the pack %2 %3, not the pack %4 %5 this needs.").arg(want.source.location, shown.id, shown.version, want.id, want.version));
                continue;
            }
            ReadinessPack row;
            row.pack = shown;
            row.prepared = *prepared;
            plan.packs.append(row);
            continue;
        }
        // Installed here: its trust or its setup may be missing, for a pack in the packs folder. A pack with a setup command
        // and no marker (it never ran here, or it was installed before the marker existed) is offered the setup.
        if (!installedHere || !env.trust || TrustStore::isBuiltIn(want.id))
            continue;
        const bool trusted = env.trust->isTrusted(want.id, want.version);
        for (const QFileInfo &entry : QDir(env.packsDir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
            if (entry.fileName().startsWith(QLatin1Char('.')) || parsePackRef(entry.fileName()).id != want.id)
                continue;
            const Result<PackSummary> summary = summarizePack(entry.filePath());
            if (!summary || summary->version != want.version)
                continue;
            const bool setupNeeded = !summary->setupCommand.isEmpty() && !packSetupDone(entry.filePath(), summary->setupCommand);
            if (trusted && !setupNeeded)
                break;
            ReadinessPack row;
            row.action = trusted ? ReadinessPack::Action::Setup : ReadinessPack::Action::Trust;
            row.pack = *summary;
            row.folderName = entry.fileName();
            row.setupNeeded = setupNeeded;
            plan.packs.append(row);
            break;
        }
    }
    plan.recount();

    // Models: the missing ones with a source, all into one folder (a root of one kind takes them only when all are that kind).
    ModelLibrary library = env.library;
    FileHashes fallback(FileHashes::defaultPath());
    FileHashes &hashes = env.hashes ? *env.hashes : fallback;
    QList<PortType> types;
    for (const MissingModel &model : library.missing(request.models, hashes))
        if (const std::optional<PortType> type = PortType::parse(model.handle.value(QStringLiteral("resource")).toString());
            type && !model.source.isEmpty())
            types << *type;
    library.fitDownloadRoot(types);
    plan.destination = library.downloadRoot();
    plan.destinations = library.downloadRoots(types);
    // One row per missing model, from `entries`. An optional model (#594) that cannot be got (no source, no place) is left out
    // quietly: nothing is lost by it, so there is no problem to report; one the person chose is a row like the others.
    const auto addRows = [&](const QJsonArray &wanted, bool optional) {
        // Where each model is wanted (#405): a node pinned to a host reads it there, a workflow that runs on a host sends its stages there,
        // and any other node reads this machine's file. A model on two targets is checked on both: the host's list for each host it goes to
        // (a row to get it there, even when the file is here) and this machine's files for the nodes that stay.
        QJsonArray entries = wanted;
        // A file with no hash (a host's, picked by name #848) is no file this computer can give a node: say so now, not at the run.
        const auto nameOnlyHere = [&plan](const QJsonObject &handle) {
            plan.problems << problem(QStringLiteral("model_missing"),
                                     QStringLiteral("%1 is named by its name only (a host's file, not hashed), so this computer cannot use it.")
                                         .arg(handle.value(QStringLiteral("name")).toString()),
                                     QStringLiteral("Run the nodes that take it on the host that has it, or put the file in this computer's model folder and pick it again."));
        };
        if (!optional && !readByTargets(request, env)) // no host to read on (every host off): each such file is read here
            for (const QJsonValue file : request.unhashedFiles)
                nameOnlyHere(file.toObject());
        if (!optional && readByTargets(request, env)) {
            entries = QJsonArray();
            bool unknown = false;
            QJsonArray toCheck = wanted;
            for (const QJsonValue file : request.unhashedFiles)
                toCheck.append(file);
            // A host needs a model's companion files too (the weights of an ONNX graph, the other graphs of a model in
            // several), where the model itself is read.
            QHash<QString, QString> companionOf; // a companion's hash to its model's key in `uses`
            {
                std::optional<ModelCatalog> catalog;
                QSet<QString> listed;
                for (const QJsonValue value : std::as_const(toCheck))
                    listed.insert(value.toObject().value(QStringLiteral("hash")).toString());
                const QJsonArray models = toCheck;
                for (const QJsonValue value : models) {
                    const QJsonObject handle = value.toObject();
                    if (!handle.value(QStringLiteral("hash")).toString().startsWith(QLatin1String("sha256:")))
                        continue;
                    if (!catalog)
                        catalog = ModelCatalog::load();
                    for (const QJsonObject &companion : catalogCompanions(handle, *catalog)) {
                        const QString hash = companion.value(QStringLiteral("hash")).toString();
                        if (listed.contains(hash))
                            continue;
                        listed.insert(hash);
                        companionOf.insert(hash, modelUseKey(handle));
                        toCheck.append(companion);
                    }
                }
            }
            for (const QJsonValue value : std::as_const(toCheck)) {
                const QJsonObject entry = value.toObject();
                QJsonObject handle = entry;
                const QString source = handle.take(QStringLiteral("source")).toString();
                const QJsonValue sizeValue = handle.take(QStringLiteral("size"));
                // A model not hashed yet (a file picked here) is known to the host by name and size, as its helper resolves it.
                const QString hash = modelUseKey(handle);
                // What a host is asked: the handle with its size, which a file the host has not hashed is matched by (#814; with no hash,
                // the name and size are all there is to go by).
                QJsonObject asked = handle;
                if (sizeValue.isDouble())
                    asked.insert(QStringLiteral("size"), sizeValue);
                if (hash.isEmpty()) // neither a hash nor a name: nothing to look for
                    continue;
                const ModelReadAt at = modelReadAt(request, env, companionOf.value(hash, hash), asked);
                const QStringList &hosts = at.hosts;
                const bool here = at.here;
                if (here || hosts.isEmpty()) {
                    if (!entry.value(QStringLiteral("hash")).toString().isEmpty())
                        entries.append(entry);
                    else
                        nameOnlyHere(handle);
                }
                for (const QString &host : std::as_const(hosts)) {
                    const HostHas has = env.hostHas ? env.hostHas(host, asked) : HostHas::Unknown;
                    if (has == HostHas::Unknown) {
                        unknown = true;
                        continue;
                    }
                    if (onRunTarget(env.hostHas, host, asked)) // by name and size too: the run uses it at once and the host verifies it (#814)
                        continue;
                    QString name = handle.value(QStringLiteral("name")).toString();
                    qint64 size = sizeValue.isDouble() && sizeValue.toDouble() >= 0 ? qint64(sizeValue.toDouble()) : -1;
                    QString rowSource = source;
                    QJsonObject rowEntry = entry;
                    // A file the person swapped in has no source, but the workflow's own file it stands in for does: the host gets that one,
                    // and a run placed on it reads it there (host_downloads.h).
                    if (source.isEmpty())
                        if (const std::optional<QJsonObject> original = originalOf(handle, request.recordedModels)) {
                            QJsonObject theirs = *original;
                            if (env.hostHas && env.hostHas(host, QJsonObject{{"resource", theirs.value(QStringLiteral("resource"))},
                                                                              {"hash", theirs.value(QStringLiteral("hash"))},
                                                                              {"name", theirs.value(QStringLiteral("name"))}}) == HostHas::Has)
                                continue; // the host has the workflow's own file: nothing to get
                            name = theirs.value(QStringLiteral("name")).toString();
                            rowSource = theirs.value(QStringLiteral("source")).toString();
                            size = theirs.value(QStringLiteral("size")).isDouble() ? qint64(theirs.value(QStringLiteral("size")).toDouble()) : -1;
                            rowEntry = QJsonObject{{"resource", theirs.value(QStringLiteral("resource"))}, {"hash", theirs.value(QStringLiteral("hash"))},
                                                   {"name", theirs.value(QStringLiteral("name"))}};
                            if (theirs.value(QStringLiteral("size")).isDouble())
                                rowEntry.insert(QStringLiteral("size"), theirs.value(QStringLiteral("size")));
                        }
                    ReadinessModel row;
                    row.name = name;
                    row.resource = handle.value(QStringLiteral("resource")).toString();
                    row.size = size;
                    row.entry = rowEntry;
                    row.sourceUrl = rowSource;
                    row.hostOnly = true;
                    if (const std::optional<PortType> type = PortType::parse(row.resource))
                        row.hostFolder = library.layoutFolderName(*type);
                    if (!rowSource.isEmpty() && env.hostFetch && !row.hostFolder.isEmpty())
                        for (const HostFetchOffer &offer : env.hostFetch(QUrl(rowSource), size))
                            if (offer.host == host)
                                row.fetchOffers.append(offer);
                    if (row.fetchOffers.isEmpty()) {
                        plan.problems << problem(QStringLiteral("model_missing"),
                                                 rowSource.isEmpty() ? QStringLiteral("%1 does not have %2, and it has no source to get it from.").arg(host, name)
                                                                  : QStringLiteral("%1 does not have %2 and cannot fetch it itself (its helper needs a cache, room and this source in its allow-list).").arg(host, name),
                                                 QStringLiteral("Put the file in %1's model folder, or run on this computer.").arg(host));
                        continue;
                    }
                    row.fetchOn = host;
                    row.host = QUrl(rowSource).host();
                    row.entry.insert(QStringLiteral("host_pin"), QJsonObject{{"host", host}, {"by", "run_on"}});
                    plan.models.append(row);
                }
            }
            if (unknown)
                plan.problems << problem(QStringLiteral("provider_unreachable"),
                                         QStringLiteral("A host's model list is not known right now, so Get ready cannot say what it has."),
                                         QStringLiteral("Start the host (or its helper) and open Get ready again."));
        }
        const QList<MissingModel> absent = library.missing(entries, hashes);
        HostAvailability onHosts; // one host with every missing model of this list, else why none counts
        if (env.hostHaving && !absent.isEmpty()) {
            QList<QJsonObject> handles; // with the sizes recorded: a host's file of that name and size counts before it is hashed (#814)
            for (const MissingModel &model : absent)
                handles.append(withRecordedSize(model.handle, model.size));
            QList<QJsonObject> here; // the list's hashed models that are on this machine: the host must have those too
            for (const QJsonValue entry : entries) {
                const QJsonObject handle = entry.toObject();
                const bool missingHere = std::any_of(absent.cbegin(), absent.cend(), [&handle](const MissingModel &model) {
                    return model.handle.value(QStringLiteral("hash")) == handle.value(QStringLiteral("hash"));
                });
                if (!missingHere && !handle.value(QStringLiteral("hash")).toString().isEmpty())
                    here.append(handle);
            }
            onHosts = env.hostHaving(handles, here);
        }
        for (const MissingModel &model : absent) {
            const QString name = model.handle.value(QStringLiteral("name")).toString();
            const bool chosen = !optional || request.optionalChosen.contains(model.handle.value(QStringLiteral("hash")).toString());
            // A paired host that lists the file has it: nothing to download or to put here (#735).
            if (!onHosts.host.isEmpty()) {
                plan.hosted.append({name, onHosts.host, model.handle});
                continue;
            }
            if (model.source.isEmpty()) {
                if (optional)
                    continue;
                plan.problems << problem(QStringLiteral("model_missing"),
                                         (QStringLiteral("The model %1 has no source to download from. %2").arg(name, onHosts.why)).trimmed(),
                                         QStringLiteral("Put it in %1.").arg(model.folder));
                plan.unobtainable << model.handle;
                continue;
            }
            ReadinessModel row;
            row.name = name;
            row.resource = model.handle.value(QStringLiteral("resource")).toString();
            row.size = model.size;
            row.entry = entryOf(entries, model);
            row.optional = optional;
            row.hostNote = onHosts.why;
            row.sourceUrl = model.source;
            if (env.hostFetch && !optional)
                row.fetchOffers = env.hostFetch(QUrl(model.source), model.size);
            // Its type is declared by a pack this plan installs: nothing to plan until that pack is in (#418).
            if (const std::optional<QString> from = typeFromPack(plan, row.resource, library)) {
                row.deferred = true;
                row.fetchOffers.clear(); // its folder is known only once its pack is in
                row.typeFrom = *from;
                row.host = QUrl(model.source).host();
            } else {
                const Result<DownloadTarget> target = planDownload(library, model);
                if (!target) {
                    if (optional)
                        continue;
                    for (Error e : target.errors()) {
                        e.severity = Error::Severity::Warning;
                        plan.problems << e;
                    }
                    plan.unobtainable << model.handle;
                    continue;
                }
                row.host = target->source.host();
                if (const std::optional<PortType> type = PortType::parse(row.resource))
                    row.hostFolder = library.layoutFolderName(*type);
                if (row.hostFolder.isEmpty())
                    row.fetchOffers.clear(); // a type with no folder name of the host's layout cannot be named to it
                row.target = *target;
                row.folder = QFileInfo(target->path).absolutePath();
            }
            if (env.catalog) {
                QString hash = model.handle.value(QStringLiteral("hash")).toString();
                if (hash.startsWith(QLatin1String("sha256:")))
                    hash = hash.mid(7);
                for (const CatalogModel &entry : env.catalog->all())
                    if (!hash.isEmpty() && entry.sha256 == hash) {
                        row.license = entry.license;
                        row.licenseUrl = entry.licenseUrl;
                        break;
                    }
            }
            if (!chosen) {
                plan.optionalModels.append(row);
                continue;
            }
            if (row.size >= 0)
                plan.downloadBytes += row.size;
            else
                ++plan.unknownSizes;
            plan.models.append(row);
        }
    };
    addRows(request.models, false);
    addRows(request.optionalModels, true);
    plan.registry = env.registry;
    plan.library = std::make_shared<ModelLibrary>(library);
    if (!plan.models.isEmpty() || !plan.optionalModels.isEmpty())
        plan.freeBytes = env.freeSpace ? env.freeSpace(plan.destination) : freeAt(plan.destination);
    return plan;
}

namespace {

// How often a download's progress reaches ReadinessRun::onProgress at most.
constexpr qint64 kProgressMs = 100;

// Tells the run's observer, and polls for a stop.
struct Reporter {
    ReadinessRun &run;
    void row(int index, RowState state, const QString &detail = {}) const {
        if (run.onRow)
            run.onRow(index, state, detail);
    }
    bool stopped() const { return run.cancelled && run.cancelled(); }
};

PackPrompts approvals(const PackSummary &shown, ReadinessRun &run, bool &refused) {
    // The one yes was given for exactly this pack: any question whose pack differs is answered No.
    const auto answer = [&shown, &refused](const PackSummary &now) {
        if (samePack(shown, now))
            return Answer::Yes;
        refused = true;
        return Answer::No;
    };
    PackPrompts prompts;
    prompts.install = prompts.trust = prompts.runSetup = answer;
    prompts.log = run.log;
    prompts.cancelled = run.cancelled;
    return prompts;
}

QString rowName(const ReadinessPlan &plan, int index) {
    if (index < plan.packs.size()) {
        const ReadinessPack &row = plan.packs.at(index);
        return QStringLiteral("%1 %2").arg(row.installs() ? QStringLiteral("install pack")
                                           : row.action == ReadinessPack::Action::Setup ? QStringLiteral("set up pack")
                                                                                        : QStringLiteral("trust pack"),
                                           row.pack.id);
    }
    return QStringLiteral("download %1").arg(plan.models.at(index - plan.packs.size()).name);
}

} // namespace

ReadinessOutcome runReadinessPlan(const ReadinessPlan &plan, ReadinessRun &run) {
    ReadinessOutcome outcome;
    const Reporter report{run};
    const int total = plan.rowCount();
    QList<RowState> states(total, RowState::Waiting);
    const auto finish = [&](int index, RowState state, const QString &detail = {}) {
        states[index] = state;
        report.row(index, state, detail);
    };
    const auto stopAt = [&](int index, const Errors &errors, bool cancelled) {
        outcome.failedRow = index;
        outcome.cancelled = cancelled;
        if (cancelled && states[index] == RowState::Running) {
            if (index >= plan.packs.size()) {
                outcome.stoppedDownload = true;
            } else {
                const ReadinessPack &pack = plan.packs.at(index);
                outcome.stoppedInstall = pack.installs();
                outcome.stoppedSetup = pack.hasEnvironment();
            }
        }
        outcome.errors += errors;
        const QString detail = errors.isEmpty() ? QString() : errors.first().message;
        finish(index, cancelled ? RowState::Skipped : RowState::Failed, detail);
    };

    QStringList installedFolders; // the packs this run put in place, to read the types they declare
    TrustStore fallbackTrust;
    TrustStore &trust = run.trust ? *run.trust : fallbackTrust;
    for (int i = 0; i < plan.packs.size() && outcome.failedRow < 0; ++i) {
        if (report.stopped()) {
            stopAt(i, {}, true);
            break;
        }
        const ReadinessPack &row = plan.packs.at(i);
        states[i] = RowState::Running;
        report.row(i, RowState::Running);
        bool refused = false;
        PackSummary shown = row.pack; // what the yes covers for this row
        std::shared_ptr<PreparedPack> prepared = row.prepared;
        QString folderName = row.folderName;
        PackPrompts prompts = approvals(shown, run, refused);
        if (row.installs() && row.pending) {
            // A git pack: only now fetched, over https only, and no bigger than a pack may be.
            if (QUrl(row.pack.source.location).scheme() != QLatin1String("https")) {
                stopAt(i, Errors{makeError(QStringLiteral("pack_invalid"),
                                           QStringLiteral("The pack %1 comes from %2: a workflow or package may only name an https address.").arg(row.pack.id, row.pack.source.location),
                                           QStringLiteral("Install it yourself with `fugue pack add`, which asks first."))}, false);
                break;
            }
            PackPrompts fetching = prompts;
            fetching.maxCloneBytes = 200000000;
            fetching.fetch = run.fetch;
            const Result<std::shared_ptr<PreparedPack>> got = preparePack(row.pack.source, run.packsDir, fetching);
            if (!got) {
                stopAt(i, got.errors(), report.stopped());
                break;
            }
            prepared = *got;
            shown = prepared->summary;
            const std::optional<Version> wantedVersion = Version::parse(row.pack.version);
            const std::optional<Version> gotVersion = Version::parse(shown.version);
            if (shown.id != row.pack.id || (wantedVersion && gotVersion && gotVersion->major != wantedVersion->major)) {
                stopAt(i, Errors{makeError(QStringLiteral("pack_invalid"),
                                           QStringLiteral("%1 holds the pack %2 %3, not the pack %4 %5 the workflow names, so it was not installed.")
                                               .arg(row.pack.source.location, shown.id, shown.version, row.pack.id, row.pack.version))}, false);
                break;
            }
            // Nothing about its permissions could be shown before the download: more than nothing is asked, for this row alone.
            QStringList more = shown.permissions;
            if (!shown.setupCommand.isEmpty()) // its setup was not shown either: it is asked too, never run on the list's yes
                more << QStringLiteral("its setup (%1)").arg(displayCommand(shown.setupCommand));
            if (!shown.secrets.isEmpty())
                more << QStringLiteral("secrets (%1)").arg(shown.secrets.join(QStringLiteral(", ")));
            if (!more.isEmpty() && !(run.allowMore && run.allowMore(shown, more))) {
                finish(i, RowState::Skipped, QStringLiteral("skipped: it declares %1").arg(more.join(QStringLiteral(", "))));
                continue;
            }
            prompts = approvals(shown, run, refused);
        }
        if (row.installs()) {
            const Result<PackAdded> added = installPrepared(prepared, run.packsDir, trust, prompts);
            if (!added) {
                Errors errors = added.errors();
                if (refused)
                    errors.prepend(makeError(QStringLiteral("pack_invalid"),
                                             QStringLiteral("The pack %1 is not what the list showed (its version, setup command or permissions changed), so it was not installed.").arg(row.pack.id),
                                             QStringLiteral("Get ready again to see the pack as it is now.")));
                const bool cancelled = report.stopped() && !errors.isEmpty() && errors.first().code != QLatin1String("setup_failed");
                stopAt(i, errors, cancelled);
                break;
            }
            outcome.packsChanged = true;
            folderName = QFileInfo(added->pack.folder).fileName();
            installedFolders << run.packsDir + QLatin1Char('/') + folderName;
        }
        // An installed pack whose setup never ran: the same yes runs it (the install path already did, 6.6).
        if (!row.installs() && row.setupNeeded) {
            const Result<PackSummary> done = setUpPack(folderName, run.packsDir, prompts);
            if (!done) {
                Errors errors = done.errors();
                if (refused)
                    errors.prepend(makeError(QStringLiteral("pack_invalid"),
                                             QStringLiteral("The pack %1 is not what the list showed, so its setup was not run.").arg(row.pack.id)));
                stopAt(i, errors, report.stopped() && !errors.isEmpty() && errors.first().code != QLatin1String("setup_failed"));
                break;
            }
            outcome.packsChanged = true;
        }
        if (row.action == ReadinessPack::Action::Setup) {
            ++outcome.done;
            finish(i, RowState::Done);
            continue;
        }
        // The same yes trusts it (6.7): trust is per id and version, so a new version asks again.
        const Result<PackSummary> trusted = trustPack(folderName, run.packsDir, trust, prompts);
        if (!trusted) {
            Errors errors = trusted.errors();
            if (refused)
                errors.prepend(makeError(QStringLiteral("pack_invalid"),
                                         QStringLiteral("The pack %1 is not what the list showed, so it was not trusted.").arg(row.pack.id)));
            if (report.stopped() && !refused) {
                // A stop at the trust step: the install, with its setup, is finished and stays, untrusted. Running it again asks for the trust.
                stopAt(i, Errors{makeError(QStringLiteral("cancelled"), QStringLiteral("Stopped: the pack %1 is installed but not trusted.").arg(row.pack.id),
                                           QStringLiteral("Get ready again to trust it."))}, true);
                outcome.packsChanged = true;
                outcome.stoppedInstall = outcome.stoppedSetup = false; // the install finished and stays
                break;
            }
            if (row.installs()) {
                // Installed but not trusted is a half state: undo the install, and say so.
                PackPrompts removing;
                removing.remove = [](const PackSummary &) { return Answer::Yes; };
                const Result<PackSummary> removed = removePack(folderName, run.packsDir, trust, removing);
                errors.prepend(makeError(QStringLiteral("pack_invalid"),
                                         removed ? QStringLiteral("The pack %1 could not be trusted, so its install was undone.").arg(row.pack.id)
                                                 : QStringLiteral("The pack %1 was installed but could not be trusted, and removing it failed: it is in %2 and not trusted.").arg(row.pack.id, run.packsDir)));
            }
            stopAt(i, errors, false);
            outcome.packsChanged = true;
            break;
        }
        outcome.packsChanged = true;
        ++outcome.done;
        finish(i, RowState::Done);
    }

    if (outcome.failedRow < 0 && !plan.models.isEmpty() && !report.stopped()) {
        QNetworkAccessManager network;
        FileHashes fallbackHashes(FileHashes::defaultPath());
        FileHashes &hashes = run.hashes ? *run.hashes : fallbackHashes;
        const int base = int(plan.packs.size());
        QList<ReadinessModel> models = plan.models;
        // Models whose type a pack of this plan gives: planned now that the packs are in, with the types they declare (#418).
        Registry installed;
        std::optional<ModelLibrary> after;
        for (int m = 0; m < models.size() && outcome.failedRow < 0; ++m) {
            ReadinessModel &model = models[m];
            if (!model.deferred)
                continue;
            if (!after) {
                if (!plan.registry || !plan.library) {
                    stopAt(base + m, Errors{makeError(QStringLiteral("pack_invalid"), QStringLiteral("The model %1 could not be planned after its pack was installed.").arg(model.name))}, false);
                    break;
                }
                installed = *plan.registry;
                for (const QString &folder : std::as_const(installedFolders))
                    loadPack(installed, folder);
                after = plan.library->withRegistry(&installed);
            }
            const QString packText = model.typeFrom.isEmpty() ? QStringLiteral("a pack in this list") : model.typeFrom;
            const std::optional<PortType> type = PortType::parse(model.resource);
            if (!type || after->downloadFolder(*type).isEmpty()) {
                stopAt(base + m, Errors{makeError(QStringLiteral("pack_invalid"),
                                                  QStringLiteral("%1 was installed, but it does not declare the model type %2 that %3 needs, so the model cannot be downloaded.")
                                                      .arg(packText, model.resource, model.name),
                                                  QStringLiteral("The workflow and the pack do not match: get a version of the pack that declares %1.").arg(model.resource))}, false);
                break;
            }
            FileHashes lookup(FileHashes::defaultPath());
            FileHashes &known = run.hashes ? *run.hashes : lookup;
            const QList<MissingModel> still = after->missing(QJsonArray{model.entry}, known);
            if (still.isEmpty()) { // it is here already, under the type the pack gave it
                model.deferred = false;
                model.target = {};
                continue;
            }
            const Result<DownloadTarget> target = planDownload(*after, still.first());
            if (!target) {
                stopAt(base + m, target.errors(), false);
                break;
            }
            model.target = *target;
            model.folder = QFileInfo(target->path).absolutePath();
            model.deferred = false;
        }
        // One file after another, each its own queue: the row is the loop's, never a position in a de-duplicated line.
        for (int m = 0; m < plan.models.size() && outcome.failedRow < 0; ++m) {
            const ReadinessModel &model = models.at(m);
            const int row = base + m;
            if (report.stopped()) {
                stopAt(row, {}, true);
                break;
            }
            if (model.target.path.isEmpty() && model.fetchOn.isEmpty()) { // found here once its pack was in
                ++outcome.done;
                finish(row, RowState::Done);
                continue;
            }
            // The host chosen for it fetches it itself: nothing is written here.
            if (!model.fetchOn.isEmpty()) {
                states[row] = RowState::Running;
                report.row(row, RowState::Running);
                QElapsedTimer toldHost;
                const std::function<void(qint64, qint64)> onBytes = [&](qint64 got, qint64 all) {
                    if (run.onProgress && (!toldHost.isValid() || toldHost.elapsed() >= kProgressMs || got == all)) {
                        toldHost.start();
                        run.onProgress(row, got, all);
                    }
                };
                const std::function<bool()> stop = [&] { return report.stopped(); };
                Errors hostErrors;
                if (run.hostFetch) {
                    hostErrors = run.hostFetch(model, onBytes, stop);
                } else {
                    const Result<QList<ProviderInstance>> instances = loadProviderInstances(providersPath());
                    const auto found = instances ? std::find_if(instances->cbegin(), instances->cend(), [&model](const ProviderInstance &each) { return each.name == model.fetchOn; })
                                                 : QList<ProviderInstance>::const_iterator();
                    if (!instances || found == instances->cend())
                        hostErrors = Errors{makeError(QStringLiteral("download_failed"), QStringLiteral("There is no paired host named %1.").arg(model.fetchOn))};
                    else
                        hostErrors = fetchOnHost(*found, model.hostJob(), onBytes, stop);
                }
                if (hostErrors.isEmpty()) {
                    ++outcome.done;
                    finish(row, RowState::Done);
                    continue;
                }
                stopAt(row, hostErrors, report.stopped() || hostErrors.first().code == QLatin1String("cancelled"));
                break;
            }
            // Free space is checked before each file, not only when the list was shown.
            const qint64 free = run.freeSpace ? run.freeSpace(model.folder) : freeAt(model.folder);
            if (model.size >= 0 && free >= 0 && model.size > free) {
                stopAt(row, Errors{makeError(QStringLiteral("download_failed"),
                                             QStringLiteral("There is not enough free space for %1 in %2 (%3 needed, %4 free).")
                                                 .arg(model.name, model.folder, sizeText(model.size), sizeText(free)),
                                             QStringLiteral("Choose another folder for the models and get ready again."))}, false);
                break;
            }
            DownloadQueue queue(&network, &hashes);
            queue.setRetries(run.retries, run.retryDelayMs);
            QEventLoop loop;
            Errors failed;
            bool arrived = false;
            QObject::connect(&queue, &DownloadQueue::started, &loop, [&](int) { states[row] = RowState::Running; report.row(row, RowState::Running); });
            // The queue says so for every chunk the network hands over (thousands a second on a fast line): the
            // observer hears it at most every kProgressMs, and once at the end.
            QElapsedTimer told;
            QObject::connect(&queue, &DownloadQueue::progress, &loop, [&](int, qint64 got, qint64 all) {
                if (!run.onProgress || (told.isValid() && told.elapsed() < kProgressMs && got != all))
                    return;
                told.start();
                run.onProgress(row, got, all);
            });
            QObject::connect(&queue, &DownloadQueue::fileFinished, &loop, [&](int, const Errors &errors) {
                failed = errors;
                arrived = errors.isEmpty();
            });
            QObject::connect(&queue, &DownloadQueue::finished, &loop, &QEventLoop::quit);
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                if (report.stopped())
                    queue.cancel();
            });
            poll.start(100);
            queue.add({model.target});
            if (queue.busy())
                loop.exec();
            if (arrived) {
                ++outcome.done;
                finish(row, RowState::Done);
            } else {
                stopAt(row, failed, report.stopped());
            }
        }
    }

    for (int i = 0; i < total; ++i)
        if (states[i] == RowState::Waiting) {
            states[i] = RowState::Skipped;
            report.row(i, RowState::Skipped);
        }
    for (int i = 0; i < total; ++i)
        if (states[i] != RowState::Done)
            outcome.retry << rowName(plan, i);
    outcome.ok = outcome.failedRow < 0 && outcome.done == total;
    return outcome;
}

} // namespace fugue
