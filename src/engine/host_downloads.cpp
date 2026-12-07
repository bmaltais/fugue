#include "engine/host_downloads.h"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonValue>
#include <QSet>

#include <algorithm>
#include <memory>

#include "engine/hash.h"
#include "engine/host_fetch.h"
#include "engine/model_catalog.h"
#include "engine/model_download.h"
#include "engine/model_family.h"
#include "engine/model_recommend.h"
#include "engine/model_weights.h"
#include "engine/providers.h"
#include "engine/model_library.h"
#include "engine/port_type.h"
#include "engine/registry.h"
#include "engine/runpod.h"
#include "engine/templates.h"
#include "engine/upload_speed.h"

namespace fugue {

namespace {

QString withPrefix(const QString &hash) {
    if (hash.isEmpty() || hash.startsWith(QLatin1String("sha256:")))
        return hash;
    return QStringLiteral("sha256:") + hash;
}

qint64 sizeOf(const QJsonValue &value) { return value.isDouble() && value.toDouble() > 0 ? qint64(value.toDouble()) : -1; }

QString baseName(const QString &name) { return name.section(QLatin1Char('/'), -1); }

// A source that names the file by hash, else by name and size (the name in full, or its file name; a size that is unknown matches nothing).
// A name and size are not the file: same-architecture fine-tunes share both. So a source whose hash is set must be the handle's hash when it has
// one, and for a file here (`localPath`) the hash of the file must equal it (`localHash`); a source that cannot be confirmed is not taken.
const KnownSource *matching(const SourceLookup &lookup, const QList<KnownSource> &known, const QString &hash, const QString &name, qint64 size,
                            const QString &resource, const QString &localPath) {
    if (!hash.isEmpty())
        for (const KnownSource &entry : known)
            if (!entry.sha256.isEmpty() && entry.sha256 == hash)
                return &entry;
    if (size <= 0)
        return nullptr;
    QString localHash;
    bool hashed = false;
    const auto confirmed = [&](const KnownSource &entry) {
        if (entry.sha256.isEmpty())
            return true; // nothing to compare: the download is checked against the hash of the file here
        if (!hash.isEmpty())
            return entry.sha256 == hash; // another file otherwise
        if (localPath.isEmpty())
            return true; // no file here to compare with
        if (!hashed) {
            hashed = true;
            localHash = lookup.localHash ? lookup.localHash(localPath) : QString();
        }
        return !localHash.isEmpty() && localHash == entry.sha256;
    };
    const KnownSource *byBase = nullptr;
    for (const KnownSource &entry : known) {
        if (entry.size != size || (!entry.resource.isEmpty() && !resource.isEmpty() && entry.resource != resource))
            continue;
        if (entry.name == name && confirmed(entry))
            return &entry;
        if (!byBase && entry.name != name && baseName(entry.name).compare(baseName(name), Qt::CaseInsensitive) == 0 && confirmed(entry))
            byBase = &entry;
    }
    return byBase;
}

} // namespace

const QList<KnownSource> &SourceLookup::knownSources() const {
    if (!known)
        known = loadKnown ? loadKnown() : QList<KnownSource>();
    return *known;
}

QList<KnownSource> knownModelSources(const Registry *registry) {
    QList<KnownSource> list;
    const ModelCatalog catalog = ModelCatalog::load();
    for (const CatalogModel &model : catalog.all())
        list.append({model.file, model.resource, model.size, QUrl(model.url), withPrefix(model.sha256), QStringLiteral("catalog"), model.label,
                     model.memoryMb, model.license.isEmpty() ? QString() : licenseLine(model), model.licenseUrl});
    if (registry) {
        const TemplateLibrary templates(TemplateLibrary::standardRoots(), registry);
        for (const Template &entry : templates.list())
            for (const QJsonValue value : entry.models) {
                const QJsonObject model = value.toObject();
                if (model.value(QStringLiteral("source")).toString().isEmpty())
                    continue;
                list.append({model.value(QStringLiteral("name")).toString(), model.value(QStringLiteral("resource")).toString(),
                             sizeOf(model.value(QStringLiteral("size"))), QUrl(model.value(QStringLiteral("source")).toString()),
                             withPrefix(model.value(QStringLiteral("hash")).toString()), QStringLiteral("template %1").arg(entry.title), {}, 0, {}, {}});
            }
    }
    return list;
}

std::optional<FoundSource> findModelSource(const QJsonObject &handle, const SourceLookup &lookup) {
    const QString name = handle.value(QStringLiteral("name")).toString();
    const QString resource = handle.value(QStringLiteral("resource")).toString();
    const QString hash = withPrefix(handle.value(QStringLiteral("hash")).toString());
    qint64 size = sizeOf(handle.value(QStringLiteral("size")));
    std::optional<LocalModel> here;
    bool looked = false;
    const auto local = [&]() -> const std::optional<LocalModel> & {
        if (!looked) {
            looked = true;
            if (lookup.local)
                here = lookup.local(handle);
        }
        return here;
    };
    if (size <= 0 && local() && local()->size > 0)
        size = local()->size;

    // 1. The handle's own source, or what the workflow's `requires` says of its hash.
    QString own = handle.value(QStringLiteral("source")).toString();
    qint64 ownSize = size;
    if (own.isEmpty() && !hash.isEmpty())
        for (const QJsonValue value : lookup.documentModels) {
            const QJsonObject entry = value.toObject();
            if (withPrefix(entry.value(QStringLiteral("hash")).toString()) == hash && !entry.value(QStringLiteral("source")).toString().isEmpty()) {
                own = entry.value(QStringLiteral("source")).toString();
                if (ownSize <= 0)
                    ownSize = sizeOf(entry.value(QStringLiteral("size")));
                break;
            }
        }
    if (!own.isEmpty())
        return FoundSource{QUrl(own), hash, ownSize, QStringLiteral("workflow"), std::nullopt};

    // 2. A known source by hash, else by name and size.
    const KnownSource *found = matching(lookup, lookup.knownSources(), hash, name, size, resource, local() ? local()->path : QString());
    if (!found) {
        // 3. The workflow's own file that this one stands in for.
        if (const std::optional<QJsonObject> original = originalOf(handle, lookup.documentModels))
            return FoundSource{QUrl(original->value(QStringLiteral("source")).toString()), withPrefix(original->value(QStringLiteral("hash")).toString()),
                               sizeOf(original->value(QStringLiteral("size"))), QStringLiteral("original"), original};
        return std::nullopt;
    }
    return FoundSource{found->url, hash.isEmpty() ? found->sha256 : hash, found->size > 0 ? found->size : size, found->from, std::nullopt};
}

namespace {

// The versions of one model: the item's own file first, then the other files with a source and a hash that are the same model (a family the
// table names, the same stem), best quality first, each with whether it fits the host's memory.
void fillVariants(HostDownload &item, const SourceLookup &lookup) {
    DownloadVariant own;
    own.name = item.model;
    own.size = item.size;
    own.source = item.source;
    own.sha256 = item.sha256;
    own.from = item.via.isEmpty() ? QStringLiteral("workflow") : item.via;
    for (const KnownSource &entry : lookup.knownSources()) // the workflow's own file may be a tested version too: its label and memory
        if (!entry.sha256.isEmpty() && entry.sha256 == item.sha256) {
            own.label = entry.label;
            own.memoryMb = entry.memoryMb;
            own.license = entry.license;
            own.licenseUrl = entry.licenseUrl;
            break;
        }
    item.variants = {own};
    item.variant = 0;
    const QString family = modelFamily(item.resource, item.model);
    const QString stem = modelStem(item.model);
    if (!item.baseHash.isEmpty() && !item.replaceRefused && !family.isEmpty() && !stem.isEmpty() && !item.sha256.isEmpty()) {
        QList<DownloadVariant> others;
        QSet<QString> seen{item.sha256};
        for (const KnownSource &entry : lookup.knownSources()) {
            if (entry.sha256.isEmpty() || entry.size <= 0 || seen.contains(entry.sha256) || entry.url.scheme() != QLatin1String("https"))
                continue;
            if ((!entry.resource.isEmpty() && entry.resource != item.resource) || modelFamily(item.resource, entry.name) != family || modelStem(entry.name) != stem)
                continue;
            seen.insert(entry.sha256);
            DownloadVariant variant;
            variant.name = entry.name;
            variant.size = entry.size;
            variant.source = entry.url;
            variant.sha256 = entry.sha256;
            variant.from = entry.from;
            variant.label = entry.label;
            variant.memoryMb = entry.memoryMb;
            variant.license = entry.license;
            variant.licenseUrl = entry.licenseUrl;
            others.append(variant);
        }
        std::stable_sort(others.begin(), others.end(), [](const DownloadVariant &a, const DownloadVariant &b) {
            const QualityTier ta = qualityTier(a.name), tb = qualityTier(b.name);
            return ta != tb ? ta > tb : a.size > b.size;
        });
        item.variants += others;
    }
    // A label per file: its quantization, and where it comes from when two files read alike.
    for (DownloadVariant &variant : item.variants)
        if (variant.label.isEmpty())
            variant.label = quantLabel(variant.name);
    for (DownloadVariant &variant : item.variants) {
        const int same = int(std::count_if(item.variants.cbegin(), item.variants.cend(), [&](const DownloadVariant &v) { return v.label == variant.label; }));
        if (same > 1)
            variant.label += QStringLiteral(" (%1%2)").arg(variant.source.host(), variant.source.path().section(QLatin1Char('/'), 1, 1).isEmpty()
                                                                                    ? QString() : QStringLiteral("/") + variant.source.path().section(QLatin1Char('/'), 1, 1));
    }
    if (item.memoryMb > 0) {
        qint64 best = -1;
        int recommended = -1;
        for (int i = 0; i < item.variants.size(); ++i) {
            DownloadVariant &variant = item.variants[i];
            // A curated version says what it needs; that replaces the size and a fifth.
            variant.fits = variant.memoryMb > 0 ? variant.memoryMb <= item.memoryMb : fitsMemory(variant.size, 0, item.memoryMb);
            if (variant.fits && variant.size > best) {
                best = variant.size;
                recommended = i;
            }
        }
        if (recommended >= 0 && item.variants.size() > 1)
            item.variants[recommended].recommended = true;
    }
}

} // namespace

bool HostDownloadPlan::choose(int itemIndex, int variantIndex) {
    int seen = 0;
    for (HostDownload &item : items) {
        if (item.present || item.trusted) // the rows the question lists (toAsk)
            continue;
        if (seen++ != itemIndex)
            continue;
        if (variantIndex < 0 || variantIndex >= item.variants.size() || (item.replaceRefused && variantIndex != 0))
            return false;
        const DownloadVariant &variant = item.variants.at(variantIndex);
        item.variant = variantIndex;
        item.model = variant.name;
        item.size = variant.size;
        item.source = variant.source;
        item.sha256 = variant.sha256;
        item.via = variant.from;
        const QString folder = item.hostName.section(QLatin1Char('/'), 0, 0);
        item.hostName = folder.isEmpty() || !item.hostName.contains(QLatin1Char('/')) ? QString() : folder + QLatin1Char('/') + variant.name;
        // What the nodes hold is replaced by the version for this run; the first version is the file the nodes name (or its original).
        if (variantIndex == 0 && item.substitute.isEmpty()) {
            item.replaces.clear();
            item.replacement = {};
        } else {
            if (item.replaces.isEmpty())
                item.replaces = item.baseHash;
            item.replacement = QJsonObject{{"resource", item.resource}, {"hash", variant.sha256}, {"name", variant.name}};
            if (variant.size > 0)
                item.replacement.insert(QStringLiteral("size"), double(variant.size));
        }
        if (!item.unknownSource) {
            item.why.clear();
            if (offers) {
                const QList<HostFetchOffer> found = offers(item.source, item.size);
                if (std::none_of(found.cbegin(), found.cend(), [&](const HostFetchOffer &offer) { return offer.host == item.host; }))
                    item.why = QStringLiteral("%1 cannot fetch it itself (its helper needs a cache, room and this source in its allow-list).").arg(item.host);
            }
        }
        return true;
    }
    return false;
}

QString HostDownload::key() const {
    return QStringLiteral("%1\n%2\n%3\n%4\n%5\n%6\n%7").arg(host, resource, model, QString::number(size), replaces, replacement.value(QStringLiteral("hash")).toString(),
                                                          sameName || byName ? hostFile + QLatin1Char('/') + QString::number(hostSize) : QString());
}

QString HostDownload::trustKey() const {
    return QStringLiteral("%1\n%2\n%3\n%4\n%5\n%6").arg(resource, model, QString::number(size), baseHash, hostFile, QString::number(hostSize));
}

QString replacementNote(const HostDownload &item) {
    return QStringLiteral("%1 runs %2 in place of your %3.").arg(item.host, item.model, item.substitute.isEmpty() ? item.handle.value(QStringLiteral("name")).toString() : item.substitute);
}

QString unverifiedNote(const HostDownload &item) {
    if (item.sameName) // what is known of it: a size or a hash says it is another file; with neither, it is only not verified
        return QStringLiteral("%1 runs its own %2 (%3), which you chose to use: %4")
            .arg(item.host, item.hostFile, sizeText(item.hostSize),
                 item.size > 0 && item.hostSize != item.size ? QStringLiteral("it is not the workflow's file (its size differs).")
                 : !item.hostHash.isEmpty()                  ? QStringLiteral("it is not the workflow's file (its hash differs).")
                                                             : QStringLiteral("it is not verified to be the workflow's file."));
    return QStringLiteral("%1 has %2 by name and size (%3) and has not verified it yet: it is hashing it to check it is the workflow's file.")
        .arg(item.host, item.hostFile, sizeText(item.hostSize));
}

QString differsNote(const SettledUse &settled) {
    QString what = settled.dropped > 0 ? QStringLiteral("The %1 result(s) made with it were dropped.").arg(settled.dropped)
                                       : QStringLiteral("No result made with it is kept.");
    if (settled.frozenKept > 0)
        what = (settled.dropped > 0 ? QStringLiteral("The %1 result(s) made with it were dropped; ").arg(settled.dropped) : QString())
               + QStringLiteral("%1 frozen result(s) made with it are kept, because Fugue never removes a frozen result: unfreeze them and save to let them go.")
                     .arg(settled.frozenKept);
    return QStringLiteral("%1 hashed %2: it is not the workflow's %3 (its hash differs). %4")
        .arg(settled.host, settled.use.name, settled.use.model.isEmpty() ? QStringLiteral("file") : settled.use.model, what);
}

QJsonObject HostDownload::toJson() const {
    QJsonArray versions;
    for (const DownloadVariant &each : variants)
        versions.append(QJsonObject{{"label", each.label}, {"name", each.name}, {"size", double(each.size)}, {"fits", each.fits},
                                    {"recommended", each.recommended}, {"source_host", each.source.host()}, {"license", each.license},
                                    {"license_url", each.licenseUrl}});
    return QJsonObject{{"host", host},
                       {"model", model},
                       {"resource", resource},
                       {"nodes", nodes},
                       {"size", size > 0 ? QJsonValue(double(size)) : QJsonValue()},
                       {"source", source.toString()},
                       {"source_host", sourceHost()},
                       {"downloadable", downloadable()},
                       {"why", why},
                       {"unknown_source", unknownSource},
                       {"uploadable", uploadable},
                       {"upload_file", uploadable ? QFileInfo(handle.value(QStringLiteral("name")).toString()).fileName() : QString()},
                       {"upload_path", uploadable ? localPath : QString()},
                       {"upload_speed", uploadable && uploadSpeed > 0 ? QJsonValue(uploadSpeed) : QJsonValue()},
                       {"upload_time", uploadable ? uploadTimeText() : QString()},
                       {"upload_persists", uploadable ? uploadPersists : -1},
                       {"via", via},
                       {"substitute", substitute},
                       {"same_name", sameName},
                       {"host_file", hostFile},
                       {"host_size", hostSize > 0 ? QJsonValue(double(hostSize)) : QJsonValue()},
                       {"variants", variants.size() > 1 ? versions : QJsonArray()},
                       {"variant", variant},
                       {"license", variants.value(variant).license},
                       {"license_url", variants.value(variant).licenseUrl},
                       {"memory_mb", memoryMb >= 0 ? QJsonValue(double(memoryMb)) : QJsonValue()}};
}

QString HostDownload::uploadTimeText() const {
    if (!uploadable)
        return {};
    if (uploadSpeed > 0)
        return QStringLiteral("%1 at the speed of the last upload").arg(fugue::uploadTimeText(size, uploadSpeed));
    return QStringLiteral("the time is measured once it starts");
}

bool HostDownloadPlan::allDownloadable() const {
    return std::all_of(items.cbegin(), items.cend(), [](const HostDownload &item) { return item.gettable(); });
}

bool HostDownloadPlan::needsDownload() const {
    return std::any_of(items.cbegin(), items.cend(), [](const HostDownload &item) { return !item.present && !item.trusted; });
}

void HostDownloadPlan::markTrusted(const std::function<bool(const HostDownload &)> &trusted) {
    for (HostDownload &item : items)
        item.trusted = item.trustable() && !item.present && trusted(item);
}

QList<HostDownload> HostDownloadPlan::toFetch() const {
    QList<HostDownload> list;
    for (const HostDownload &item : items)
        if (!item.present && !item.sameName && !item.uploadable)
            list.append(item);
    return list;
}

QList<HostDownload> HostDownloadPlan::toUpload() const {
    QList<HostDownload> list;
    for (const HostDownload &item : items)
        if (!item.present && item.uploadable)
            list.append(item);
    return list;
}

QList<HostDownload> HostDownloadPlan::toAsk() const {
    QList<HostDownload> list;
    for (const HostDownload &item : items)
        if (!item.present && !item.trusted)
            list.append(item);
    return list;
}

QList<HostDownload> HostDownloadPlan::unverified() const {
    QList<HostDownload> list;
    for (const HostDownload &item : items)
        if (item.byName)
            list.append(item);
    return list;
}

Uses HostDownloadPlan::uses() const {
    Uses uses;
    for (const HostDownload &item : items)
        if (!item.replaces.isEmpty())
            uses.insert(item.replaces, item.replacement);
    return uses;
}

qint64 HostDownloadPlan::totalBytes() const {
    qint64 total = 0;
    for (const HostDownload &item : toFetch())
        total += std::max<qint64>(0, item.size);
    return total;
}

qint64 HostDownloadPlan::uploadBytes() const {
    qint64 total = 0;
    for (const HostDownload &item : toUpload())
        total += std::max<qint64>(0, item.size);
    return total;
}

QStringList HostDownloadPlan::hosts() const {
    QStringList hosts;
    for (const HostDownload &item : items)
        if (!hosts.contains(item.host))
            hosts << item.host;
    return hosts;
}

QString HostDownloadPlan::key() const {
    QStringList parts;
    for (const HostDownload &item : items)
        parts << item.key();
    parts.sort();
    return parts.join(QLatin1Char('\n'));
}

QJsonObject HostDownloadPlan::toJson() const {
    QJsonArray list;
    for (const HostDownload &item : toAsk())
        list.append(item.toJson());
    return QJsonObject{{"models", list}, {"hosts", QJsonArray::fromStringList(hosts())}, {"bytes", double(totalBytes())},
                       {"downloadable", allDownloadable()}, {"fetches", int(toFetch().size())}, {"uploads", int(toUpload().size())},
                       {"upload_bytes", double(uploadBytes())}};
}

Errors HostDownloadPlan::refusal() const {
    Errors refused;
    for (const HostDownload &item : items) {
        if (item.downloadable() || item.present)
            continue;
        Error error = makeError(QStringLiteral("model_missing"),
                                QStringLiteral("Node %1 runs on %2, which does not have the model %3, and %4").arg(item.nodes, item.host, item.model, item.why),
                                QStringLiteral("Put the file in %1's model folder, or choose another place for the node (Run on).").arg(item.host));
        error.node = item.nodes.section(QLatin1String(", "), 0, 0);
        refused.append(error);
    }
    return refused;
}

QStringList HostDownloadPlan::lines() const {
    QStringList lines;
    for (const HostDownload &item : toAsk()) {
        const QString size = item.size > 0 ? QStringLiteral(" (%1)").arg(sizeText(item.size)) : QString();
        if (item.sameName)
            lines << (item.downloadable() ? QStringLiteral("%1%2: %3 has a file named %4 (%5). Use it?").arg(item.model, size, item.host, item.hostFile, sizeText(item.hostSize))
                                          : QStringLiteral("%1%2: %3 has a file named %4 (%5), and %6").arg(item.model, size, item.host, item.hostFile, sizeText(item.hostSize), item.why));
        else if (item.uploadable && !item.source.isEmpty())
            lines << QStringLiteral("%1%2: not on %3. This computer sends %4 (%5%6), so %3 downloads nothing.")
                         .arg(item.model, size, item.host, item.localPath, item.uploadTimeText(),
                              item.uploadPersists == 0 ? QStringLiteral("; it is not kept for later runs: no network volume") : QString());
        else if (item.uploadable)
            lines << QStringLiteral("%1%2: not on %3, and Fugue doesn't know where to download it. It can send %4 from this computer (%5%6).")
                         .arg(item.model, size, item.host, item.localPath, item.uploadTimeText(),
                              item.uploadPersists == 0 ? QStringLiteral("; it is not kept for later runs: no network volume") : QString());
        else
            lines << (item.downloadable() ? QStringLiteral("%1%2: %3 gets it from %4.").arg(item.model, size, item.host, item.sourceHost())
                                          : QStringLiteral("%1%2: not on %3, and %4").arg(item.model, size, item.host, item.why));
    }
    return lines;
}

HostDownloadPlan planHostDownloads(const QList<HostModelNeed> &lacking, const SourceLookup &lookup) {
    HostDownloadPlan plan;
    plan.offers = lookup.offers;
    QHash<QString, qsizetype> index; // host + file -> item
    for (const HostModelNeed &need : lacking) {
        const QString resource = need.handle.value(QStringLiteral("resource")).toString();
        const QString baseHash = withPrefix(need.handle.value(QStringLiteral("hash")).toString());
        const std::optional<FoundSource> found = findModelSource(need.handle, lookup);
        std::optional<LocalModel> here = lookup.local ? lookup.local(need.handle) : std::nullopt;
        qint64 size = sizeOf(need.handle.value(QStringLiteral("size")));
        if (found && found->size > 0)
            size = found->size;
        else if (size <= 0 && here && here->size > 0)
            size = here->size;
        const QString dedupe = QStringLiteral("%1\n%2\n%3\n%4").arg(need.host, resource, need.model, QString::number(size));
        if (const auto seen = index.constFind(dedupe); seen != index.constEnd()) {
            HostDownload &item = plan.items[*seen];
            if (!item.nodes.split(QLatin1String(", ")).contains(need.node))
                item.nodes += QStringLiteral(", ") + need.node;
            continue;
        }
        HostDownload item;
        item.host = need.host;
        item.model = need.model;
        item.resource = resource;
        item.nodes = need.node;
        item.handle = need.handle;
        item.size = size;
        const QString folder = lookup.hostFolder ? lookup.hostFolder(resource) : QStringLiteral("models");
        item.hostName = folder.isEmpty() ? QString() : folder + QLatin1Char('/') + need.model;
        if (here)
            item.localPath = here->path;
        item.baseHash = baseHash;
        // The host has a file of the model's name (#814): by its exact size, it is used at once and verified in the background; by
        // another size, the person is asked. Either way nothing is downloaded. Only where every reader of the file is on this host does the
        // run read the host's file in its place; else the run sends the hash and the host checks the file before loading it.
        const std::optional<HostFileMatch> named = lookup.hostFile && !baseHash.isEmpty() ? lookup.hostFile(need.host, need.handle, size) : std::nullopt;
        // A companion (a weights file, another graph) is asked for by the node by its own hash, so a file of another size
        // cannot stand in for it: it is fetched or sent as any other.
        if (named && (named->kind == HostFileMatch::NameAndSize || (named->kind == HostFileMatch::OtherSize && !need.companion))) {
            const bool alone = !lookup.readers.contains(baseHash) || lookup.readers.value(baseHash) == QStringList{need.host};
            item.hostFile = named->file.name;
            item.hostSize = named->file.size;
            item.hostHash = named->file.handleHash();
            item.byName = named->kind == HostFileMatch::NameAndSize;
            item.sameName = !item.byName;
            item.present = item.byName;
            if (alone) {
                item.replaces = baseHash;
                item.replacement = hostFileHandle(resource, need.host, named->file, baseHash);
            } else if (item.sameName) {
                item.replaceRefused = true;
                item.why = QStringLiteral("this computer or another host also reads the workflow's file, so the host's own cannot stand in for it.");
            }
            index.insert(dedupe, plan.items.size());
            plan.items.append(item);
            continue;
        }
        if (!found) {
            item.why = QStringLiteral("Fugue doesn't know where to download it.");
            item.unknownSource = true;
            // The file is here and the host takes a model sent to it: the question offers the upload (#756). The size shown is the file's own.
            if (lookup.uploadOffer && !item.localPath.isEmpty() && hostTakesFile(item.hostName) && (here->size > 0 || item.size > 0)) {
                const qint64 fileSize = here->size > 0 ? here->size : item.size;
                // The workflow pins a hash: only the file with that hash is sent, never one that merely has the name. Checked here when the hash can
                // be had (remembered, or read now); else the upload refuses before its first byte (runHostDownloads).
                const QString actual = !baseHash.isEmpty() && lookup.localHash ? lookup.localHash(item.localPath) : QString();
                if (!baseHash.isEmpty() && !actual.isEmpty() && withPrefix(actual).compare(baseHash, Qt::CaseInsensitive) != 0) {
                    item.why = QStringLiteral("the file on this computer named %1 is not the workflow's file (its hash differs), so it is not sent.").arg(item.model);
                } else if (const UploadOffer offer = lookup.uploadOffer(item.host, fileSize); offer.ok) {
                    item.uploadable = true;
                    item.size = fileSize;
                    item.uploadSpeed = offer.speed;
                    item.uploadPersists = offer.persists;
                }
            }
        } else {
            item.source = found->url;
            item.sha256 = found->sha256;
            item.via = found->via;
            const bool replaceable = !lookup.readers.contains(baseHash) || lookup.readers.value(baseHash) == QStringList{need.host};
            if (found->original && !replaceable) {
                // The workflow's own file would take the place of the person's for every reader of it, and some are not on this host.
                item.replaceRefused = true;
                item.why = QStringLiteral("the workflow's own file would replace your file, which this computer or another host also uses.");
            } else if (found->original) { // the host gets the workflow's own file, and the run reads it there
                const QJsonObject &original = *found->original;
                item.substitute = need.model;
                item.replaces = withPrefix(need.handle.value(QStringLiteral("hash")).toString());
                item.model = original.value(QStringLiteral("name")).toString();
                item.size = found->size;
                item.localPath.clear();
                item.replacement = QJsonObject{{"resource", resource}, {"hash", item.sha256}, {"name", item.model}};
                if (item.size > 0)
                    item.replacement.insert(QStringLiteral("size"), double(item.size));
                item.hostName = !lookup.hostFolder || lookup.hostFolder(resource).isEmpty() ? QString() : lookup.hostFolder(resource) + QLatin1Char('/') + item.model;
                if (lookup.hostHas && lookup.hostHas(need.host, item.replacement) == HostHas::Has)
                    item.present = true;
            }
            // --upload-missing: the model is here too, so this computer sends it and the host downloads nothing. Only the model itself: the size
            // of the file here is the source's, and its hash (when the source or the workflow names one) is too; any other file is not sent in its
            // place, and the host fetches the model from its source as before.
            if (lookup.preferUpload && lookup.uploadOffer && !item.present && item.why.isEmpty() && here && !item.localPath.isEmpty() && here->size > 0 &&
                hostTakesFile(item.hostName) && (item.size <= 0 || here->size == item.size)) {
                const QString expected = !item.sha256.isEmpty() ? withPrefix(item.sha256) : baseHash;
                const QString actual = !expected.isEmpty() && lookup.localHash ? lookup.localHash(item.localPath) : QString();
                if (actual.isEmpty() || expected.isEmpty() || withPrefix(actual).compare(expected, Qt::CaseInsensitive) == 0) {
                    if (const UploadOffer offer = lookup.uploadOffer(item.host, here->size); offer.ok) {
                        item.uploadable = true;
                        item.size = here->size;
                        item.uploadSpeed = offer.speed;
                        item.uploadPersists = offer.persists;
                    }
                }
            }
            if (!item.present && !item.uploadable && item.why.isEmpty()) {
                if (item.sha256.isEmpty() && item.localPath.isEmpty())
                    item.why = QStringLiteral("it names no hash and is not on this computer to take one from.");
                else if (item.size <= 0)
                    item.why = QStringLiteral("its size is not known.");
                else if (item.hostName.isEmpty())
                    item.why = QStringLiteral("its type has no folder on the host.");
                else if (lookup.offers) {
                    const QList<HostFetchOffer> offers = lookup.offers(item.source, item.size);
                    if (std::none_of(offers.cbegin(), offers.cend(), [&](const HostFetchOffer &offer) { return offer.host == item.host; }))
                        item.why = QStringLiteral("%1 cannot fetch it itself (its helper needs a cache, room and this source in its allow-list).").arg(item.host);
                }
            }
        }
        if (lookup.readers.contains(baseHash) && lookup.readers.value(baseHash) != QStringList{need.host})
            item.replaceRefused = true; // no other version either: it would replace the file for readers elsewhere
        if (lookup.hostMemoryMb)
            if (const std::optional<qint64> memory = lookup.hostMemoryMb(item.host))
                item.memoryMb = *memory;
        if (found && !item.present && !item.sha256.isEmpty())
            fillVariants(item, lookup);
        index.insert(dedupe, plan.items.size());
        plan.items.append(item);
    }
    return plan;
}

Errors runHostDownloads(const HostDownloadPlan &plan, const QList<ProviderInstance> &instances, FileHashes &hashes,
                        const std::function<void(const DownloadProgress &)> &progress, const std::function<bool()> &cancelled, const FetchHostFn &fetch,
                        const UploadHostFn &upload) {
    const auto stopped = [&] { return cancelled && cancelled(); };
    const auto cancelledError = [] { return Errors{makeError(QStringLiteral("cancelled"), QStringLiteral("The downloads were stopped."))}; };
    const QList<HostDownload> fetches = plan.toFetch();
    const QList<HostDownload> uploads = plan.toUpload();
    QList<HostDownload> items = fetches;
    items += uploads;
    const int count = int(items.size());
    for (int at = 0; at < count; ++at) {
        const HostDownload &item = items.at(at);
        const bool sending = item.uploadable;
        if (stopped())
            return cancelledError();
        const auto host = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &i) { return i.name == item.host; });
        if (host == instances.cend())
            return Errors{makeError(sending ? QStringLiteral("upload_failed") : QStringLiteral("download_failed"), QStringLiteral("%1 is not a provider instance.").arg(item.host))};
        DownloadProgress now;
        now.index = at;
        now.count = count;
        now.model = item.model;
        now.host = item.host;
        QString sha256 = item.sha256;
        qint64 size = item.size;
        if (sending) {
            // The file as it is now: the host checks the bytes against this hash and size.
            size = QFileInfo(item.localPath).size();
            if (size <= 0)
                return Errors{makeError(QStringLiteral("upload_failed"), QStringLiteral("%1 could not be read to send it to %2.").arg(item.localPath, item.host))};
        }
        if (sha256.isEmpty()) {
            // The host checks the download against the hash of the file the workflow reads: hashed here once, remembered by path, size and time.
            now.stage = QStringLiteral("hashing");
            now.total = size;
            if (progress)
                progress(now);
            sha256 = hashes.hash(item.localPath, [&](qint64 done, qint64 total) {
                now.received = done;
                now.total = total;
                if (progress)
                    progress(now);
                return !stopped();
            });
            if (sha256.isEmpty())
                return stopped() ? cancelledError()
                                 : Errors{makeError(sending ? QStringLiteral("upload_failed") : QStringLiteral("download_failed"),
                                                    QStringLiteral("%1 could not be read to check the %2.").arg(item.localPath, sending ? QStringLiteral("upload") : QStringLiteral("download")))};
            hashes.save();
        }
        if (sending && !item.baseHash.isEmpty() && withPrefix(sha256).compare(item.baseHash, Qt::CaseInsensitive) != 0)
            return Errors{makeError(QStringLiteral("upload_failed"),
                                    QStringLiteral("%1 on this computer is not the file the workflow names (its hash differs), so it was not sent to %2.").arg(item.localPath, item.host),
                                    QStringLiteral("Put the workflow's file there, or choose another place for the node (Run on)."))};
        now.stage = sending ? QStringLiteral("uploading") : QStringLiteral("fetching");
        now.received = 0;
        now.total = size;
        if (progress)
            progress(now);
        const auto onBytes = [&](qint64 received, qint64 total) {
            now.received = received;
            now.total = total > 0 ? total : size;
            if (progress)
                progress(now);
        };
        Errors failed;
        if (sending) {
            HostUploadJob job;
            job.name = item.hostName;
            job.sha256 = sha256;
            job.size = size;
            job.path = item.localPath;
            if (upload) {
                failed = upload(*host, job, onBytes, cancelled);
            } else {
                // The speed of this upload is what the next question's estimate is made from (not for a fake host: a test gives `upload`).
                QElapsedTimer sinceFirst;
                qint64 first = -1;
                failed = uploadOnHost(*host, job, [&](qint64 sent, qint64 total) {
                    if (first < 0) {
                        first = sent;
                        sinceFirst.start();
                    }
                    onBytes(sent, total);
                }, cancelled);
                if (failed.isEmpty() && first >= 0)
                    recordUploadSpeed(item.host, size - first, sinceFirst.elapsed() / 1000.0);
            }
        } else {
            HostFetchJob job;
            job.name = item.hostName;
            job.sha256 = sha256;
            job.size = item.size;
            job.source = item.source;
            failed = fetch ? fetch(*host, job, onBytes, cancelled) : fetchOnHost(*host, job, onBytes, cancelled);
        }
        if (!failed.isEmpty())
            return failed;
    }
    return {};
}

namespace {

// What the providers.json of now says of a host that may take a model Fugue sends (#756): a paired helper or a RunPod pod whose last `models`
// list says its cache takes uploads and has the room; the speed of the last upload to it; whether the file stays there (a pod keeps it only on a
// network volume).
UploadOfferFn uploadOfferFunction(const HostModelCache &cache) {
    QList<ProviderInstance> paired;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        for (const ProviderInstance &instance : loaded.value())
            if (instance.enabled && isPairedHelper(instance))
                paired.append(instance);
    if (paired.isEmpty())
        return {};
    return [&cache, paired](const QString &host, qint64 size) {
        UploadOffer offer;
        for (const ProviderInstance &instance : paired) {
            if (instance.name != host)
                continue;
            const HostModelList list = cache.cached(instance);
            if (!list.supported || !list.known() || !list.uploadModels || (list.fetchFreeBytes >= 0 && list.fetchFreeBytes < size))
                return offer;
            offer.ok = true;
            offer.persists = instance.type == QLatin1String("runpod") ? (RunPodSettings::fromInstance(instance).volumeId.isEmpty() ? 0 : 1) : 1;
            if (const std::optional<double> speed = lastUploadSpeed(host))
                offer.speed = *speed;
        }
        return offer;
    };
}

} // namespace

SourceLookup defaultSourceLookup(const Registry *registry, const QJsonArray &documentModels, FileHashes *hashes,
                                 const std::function<void(const QString &path, int percent)> &hashing) {
    SourceLookup lookup;
    // The hash of a file here: remembered by path, size and time, so only a file never hashed is read (a 7 GB file takes about half a minute once).
    const auto store = hashes ? std::shared_ptr<FileHashes>() : std::make_shared<FileHashes>(FileHashes::defaultPath());
    // Our own store (the CLI's) is saved after each file, as the check of a model list does: else the next run reads the same file again. A caller's
    // store (the run service's) is saved by the caller.
    lookup.localHash = [hashes, store, hashing](const QString &path) {
        const HashProgress progress = [&](qint64 done, qint64 total) {
            hashing(path, total > 0 ? int(done * 100 / total) : 100);
            return true;
        };
        const QString hash = hashing ? (hashes ? hashes : store.get())->hash(path, progress) : (hashes ? hashes : store.get())->hash(path);
        if (store && !hash.isEmpty())
            store->save();
        return hash;
    };
    lookup.loadKnown = [registry] { return knownModelSources(registry); };
    lookup.documentModels = documentModels;
    const auto library = std::make_shared<ModelLibrary>(ModelLibrary::current(registry));
    lookup.local = [library](const QJsonObject &handle) -> std::optional<LocalModel> {
        const std::optional<PortType> type = PortType::parse(handle.value(QStringLiteral("resource")).toString());
        if (!type)
            return std::nullopt;
        const QString name = handle.value(QStringLiteral("name")).toString();
        for (const ModelFile &file : library->list(*type))
            if (file.name == name)
                return LocalModel{file.path, file.size};
        return std::nullopt;
    };
    lookup.hostFolder = [library](const QString &resource) {
        const std::optional<PortType> type = PortType::parse(resource);
        return type ? library->layoutFolderName(*type) : QString();
    };
    lookup.offers = hostFetchFunction(HostModelCache::shared());
    lookup.uploadOffer = uploadOfferFunction(HostModelCache::shared());
    lookup.hostHas = HostModelCache::shared().hasFunction();
    lookup.hostFile = HostModelCache::shared().fileFunction();
    // The memory a paired host's model has to fit (a RunPod pod too): its card's, as it last said (describe's gpu_memory, kept with
    // what it said, #602). A helper older than that says no card, and nothing is known: free_memory_bytes is its system memory.
    lookup.hostMemoryMb = [](const QString &host) -> std::optional<qint64> {
        if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
            for (const ProviderInstance &instance : loaded.value())
                if (instance.name == host && isPairedHelper(instance))
                    if (const std::optional<Description> said = rememberedPairedHelper(instance); said && said->gpuTotalBytes && *said->gpuTotalBytes > 0)
                        return *said->gpuTotalBytes / (1024 * 1024);
        return std::nullopt;
    };
    return lookup;
}

} // namespace fugue
