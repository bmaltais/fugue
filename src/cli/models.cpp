// `fugue model list` (spec 13.1): the models found on disk (8.9) and offered by providers (8.2).
// `fugue model get <workflow|template>`: the models it names that are not here, downloaded (#89).
// `fugue model check-catalog <models folder>`: Fugue's own reading of a curated catalog (fugue-workflows #65), what CI judges a pull request by.
//
// A file on disk gets a handle only when its content hash is known (2.5: the hash is the
// identity), and listing reads no model file: hashing a model of several GB takes from seconds to
// minutes. `--hash` hashes the files not hashed yet, once (the hash is remembered for every Fugue
// process), so an agent gets a full handle for every file (13.4).

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>

#include <algorithm>
#include <optional>

#include "cli/canvas_run.h"
#include "cli/commands.h"
#include "engine/document.h"
#include "engine/file_hashes.h"
#include "engine/host_downloads.h"
#include "engine/host_fetch.h"
#include "engine/host_models.h"
#include "engine/model_catalog.h"
#include "engine/model_download.h"
#include "engine/model_family.h"
#include "engine/model_folder_finder.h"
#include "engine/place_policy.h"
#include "engine/model_library.h"
#include "engine/model_offers.h"
#include "engine/model_inspect.h"
#include "engine/model_recommend.h"
#include "engine/model_speed.h"
#include "engine/paths.h"
#include "engine/sandbox.h"
#include "engine/registry.h"
#include "engine/settings.h"
#include "engine/templates.h"

namespace fugue::cli {

namespace {

// The providers' models of `type` (every type when empty), waiting for every reply.
QList<ListedModel> offered(const QString &type) {
    QList<ListedModel> models;
    bool done = false;
    QEventLoop loop;
    listOfferedModels(type, {}, [&](QList<ListedModel> listed) {
        models = std::move(listed);
        done = true;
        loop.quit();
    });
    if (!done)
        loop.exec();
    return models;
}

// A family name compared as people type it: case and punctuation aside ("flux.2 klein 9b").
QString squashed(const QString &text) {
    QString out;
    for (const QChar c : text)
        if (c.isLetterOrNumber())
            out += c.toLower();
    return out;
}

} // namespace

Reply modelList(const Command &command, Context &context) {
    QList<const DeclaredPortType *> types;
    for (const DeclaredPortType *declared : context.registry.portTypes())
        if (declared->kind == PortKind::Resource)
            types << declared;
    if (command.has("type")) {
        const std::optional<PortType> wanted = PortType::parse(command.value("type"));
        const DeclaredPortType *declared = wanted ? context.registry.portType(*wanted) : nullptr;
        if (!declared || declared->kind != PortKind::Resource) {
            QJsonArray valid;
            for (const DeclaredPortType *each : types)
                valid.append(each->type.toString());
            Error error = makeError("usage", QStringLiteral("\"%1\" is not a resource type.").arg(command.value("type")),
                                    "Use one of the resource types the installed packs declare.");
            error.valid = valid;
            return Reply::failure(error);
        }
        types = {declared};
    }

    // The paired helpers (#735): `--host <name>` lists only that one's models, `--refresh` asks them again first.
    QList<ProviderInstance> helpers;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        for (const ProviderInstance &instance : loaded.value())
            if (instance.enabled && isPairedHelper(instance))
                helpers << instance;
    const QString onlyHost = command.value("host");
    if (command.has("host")) {
        const bool known = std::any_of(helpers.cbegin(), helpers.cend(), [&](const ProviderInstance &each) { return each.name == onlyHost; });
        if (!known) {
            QJsonArray valid;
            for (const ProviderInstance &each : std::as_const(helpers))
                valid.append(each.name);
            Error error = makeError("usage", QStringLiteral("\"%1\" is not a paired helper.").arg(onlyHost),
                                    QStringLiteral("Use the name of a `fugue-helper` instance with an address in providers.json."));
            error.valid = valid;
            return Reply::failure(error);
        }
    }

    FileHashes hashes(FileHashes::defaultPath());
    const ModelLibrary library = ModelLibrary::current(&context.registry);
    QJsonArray models;
    QStringList lines;
    Errors warnings;
    const QString wantedFamily = squashed(command.value("family"));
    const ComputeDevice device = localComputeDevice();
    const ModelSpeeds speeds;
    for (const DeclaredPortType *declared : std::as_const(types)) {
        const QList<ListedModel> disk = onlyHost.isEmpty() ? listDiskModels(library, declared->type, hashes) : QList<ListedModel>();
        // Family and Recommended (#370): the same marks the pickers show.
        QList<MarkedFile> files;
        for (const ListedModel &model : disk)
            files.append({model.path, model.size});
        const QHash<QString, ModelMark> marks =
            markModels(declared->type.toString(), files, RecommendContext{device, 0, &speeds}, ModelShapes::shared(), &ModelInspector::shared());
        for (ListedModel model : disk) {
            const ModelMark mark = marks.value(model.path);
            if (!wantedFamily.isEmpty() && squashed(mark.family) != wantedFamily)
                continue;
            if (!model.handle.contains("hash") && command.has("hash")) {
                // A file over 1 GB is told on stderr every tenth too, so a long read shows it is moving.
                context.log(QStringLiteral("Hashing %1 (%2)").arg(model.path, sizeText(model.size)));
                int shown = 0;
                const QString hash = hashes.hash(model.path, [&](qint64 done, qint64 total) {
                    const int tenth = total > 0 ? int(done * 10 / total) : 10;
                    if (tenth > shown && tenth < 10 && total > 1000000000)
                        context.log(QStringLiteral("  %1%").arg(tenth * 10));
                    shown = std::max(shown, tenth);
                    return true;
                });
                if (!hash.isEmpty()) {
                    model.handle = diskHandle(declared->type.toString(), model.name, hash);
                    hashes.save(); // after each file, so a stopped listing keeps what it did
                } else {
                    Error warning = makeError("media_unreadable",
                                              QStringLiteral("%1 could not be read, so it has no handle.").arg(model.path),
                                              "Check that the file is readable, then run `fugue model list --hash` again.");
                    warning.severity = Error::Severity::Warning;
                    warnings << warning;
                }
            }
            const bool hashed = model.handle.contains("hash");
            const bool fromDefault = library.isInherited(library.rootOf(model.path));
            QJsonObject entry{{"source", "disk"},          {"type", declared->type.toString()},
                              {"name", model.name},        {"path", model.path},
                              {"folder", model.folder},    {"size", model.size},
                              {"hashed", hashed},
                              {"origin", fromDefault ? settingOriginName(SettingOrigin::Default) : settingOriginName(SettingOrigin::Own)}};
            entry.insert("family", mark.family.isEmpty() ? QJsonValue() : QJsonValue(mark.family));
            // What the engine says it is (#703), for a diffusion model or checkpoint a local helper was asked about.
            if (const std::optional<EngineModel> engine = engineDetectsKind(declared->type.toString())
                                                              ? ModelInspector::shared().cached(model.path)
                                                              : std::nullopt)
                entry.insert("engine", engine->toJson());
            entry.insert("recommended", mark.recommended);
            if (mark.recommended)
                entry.insert("reason", mark.reason);
            if (hashed)
                entry.insert("handle", model.handle);
            models.append(entry);
            lines << QStringLiteral("%1  %2  %3  %4")
                         .arg(declared->type.toString(), model.name,
                              hashed ? model.handle.value("hash").toString().left(19) + QStringLiteral("…")
                                     : QStringLiteral("(not hashed: --hash)"),
                              model.path + (fromDefault ? QStringLiteral("  [inherited from Default]") : QString()) +
                                  (mark.recommended ? QStringLiteral("  [%1]").arg(mark.reason) : QString()));
        }
    }

    // Providers' models have no family: `--family` is about files.
    for (const ListedModel &model : wantedFamily.isEmpty() && onlyHost.isEmpty() ? offered(command.has("type") ? types.first()->type.toString() : QString()) : QList<ListedModel>()) {
        QJsonObject entry{{"source", "provider"},
                          {"type", model.handle.value("resource").toString()},
                          {"provider", model.provider},
                          {"name", model.name},
                          {"title", model.title.isEmpty() ? model.name : model.title},
                          {"status", model.status},
                          {"handle", model.handle}};
        if (!model.note.isEmpty())
            entry.insert("note", model.note);
        models.append(entry);
        lines << QStringLiteral("%1  %2  %3  %4")
                     .arg(model.handle.value("resource").toString(), model.name, model.status, model.provider);
    }
    // The models of the paired helpers, from the lists kept per host (#735); `--refresh` asks each host first, and with `--hash` also
    // asks it to hash the files it has not (in the background on its side: run it again for the hashes).
    QJsonArray hosts;
    HostModelCache &kept = HostModelCache::shared();
    for (const ProviderInstance &helper : std::as_const(helpers)) {
        if (!onlyHost.isEmpty() && helper.name != onlyHost)
            continue;
        if (command.has("hash") && !command.has("refresh"))
            lines << QStringLiteral("--hash asks a paired helper to hash only with --refresh.");
        if (command.has("refresh")) {
            QEventLoop loop;
            kept.refresh(helper, command.has("hash"), {}, [&loop](const HostModelList &) { loop.quit(); });
            loop.exec();
        }
        const HostModelList list = kept.cached(helper);
        QJsonObject info{{"host", helper.name}, {"supported", list.supported}, {"models", int(list.models.size())},
                         {"fetched_at", list.fetchedAt.isValid() ? QJsonValue(list.fetchedAt.toString(Qt::ISODate)) : QJsonValue()},
                         {"unhashed", list.unhashed}, {"hashing", list.hashing}, {"truncated", list.truncated}};
        if (!list.error.isEmpty())
            info.insert("error", list.error);
        hosts.append(info);
        if (!list.known())
            lines << QStringLiteral("%1: no list kept yet (fugue model list --refresh asks it)").arg(sandbox::printable(helper.name));
        else if (!list.supported)
            lines << QStringLiteral("%1: its helper is too old to list models").arg(sandbox::printable(helper.name));
        // A file a run read there by name and size whose hash the refresh found to be another's (#814): its results were dropped.
        for (const SettledUse &settled : kept.takeSettled())
            if (!settled.matches) {
                Error warning = makeError("model_hash_differs", differsNote(settled), "Put the workflow's file on the host, or let the next run there download it.");
                warning.severity = Error::Severity::Warning;
                warnings << warning;
            }
        // The files runs read there by name and size, waiting for the host's hash (#814).
        const QList<UnverifiedUse> waiting = kept.unverified(helper);
        for (const DeclaredPortType *declared : std::as_const(types))
            for (const ListedModel &model : listHostModels({helper}, kept, library, declared->type, listDiskModels(library, declared->type, hashes))) {
                if (!wantedFamily.isEmpty() && squashed(model.family) != wantedFamily)
                    continue;
                const bool hashed = model.handle.contains("hash");
                const auto used = std::find_if(waiting.cbegin(), waiting.cend(), [&](const UnverifiedUse &use) {
                    return use.size == model.size && (use.name == model.name || use.name.endsWith(QLatin1Char('/') + model.name));
                });
                const bool byName = !hashed && used != waiting.cend();
                QJsonObject entry{{"source", "host"}, {"host", helper.name}, {"type", declared->type.toString()}, {"name", model.name},
                                  {"size", model.size}, {"hashed", hashed},
                                  {"folder", model.folder}};
                entry.insert("family", model.family.isEmpty() ? QJsonValue() : QJsonValue(model.family));
                if (hashed)
                    entry.insert("handle", model.handle);
                if (byName) { // a run reads it as the workflow's file, matched by name and size, before the host has hashed it
                    entry.insert("matched", "name_and_size");
                    entry.insert("expects", used->expects);
                }
                models.append(entry);
                lines << QStringLiteral("%1  %2  %3  on %4")
                             .arg(declared->type.toString(), sandbox::printable(model.name),
                                  hashed   ? model.handle.value("hash").toString().left(19) + QStringLiteral("…")
                                  : byName ? QStringLiteral("(matched by name and size, not verified yet)")
                                           : QStringLiteral("(not hashed on the host)"),
                                  sandbox::printable(helper.name));
            }
    }
    // Where the models are searched, and which of those folders are the Default project's (1.4.2).
    QJsonArray roots;
    for (const QString &root : library.roots())
        roots.append(QJsonObject{{"path", root},
                                 {"origin", settingOriginName(library.isInherited(root) ? SettingOrigin::Default : SettingOrigin::Own)}});
    Reply reply = Reply::success(QJsonObject{{"models", models}, {"roots", roots}, {"hosts", hosts}}, lines.join('\n'));
    reply.errors = warnings; // 13.2: a success with warnings
    return reply;
}

// `fugue model find-folders`: the model folders a person already has (8.9, #619), found by folder names and file sizes.
// Read-only: no file is opened, hashed or written. `--only <place,...>` restricts it to those places (a path or one of the
// ids `places` lists); a place that is not named is never touched.
namespace {

// Every model a template of `root` requires that belongs to a family the catalog lists (the family Fugue's own table gives its file
// name) must be one of that family's versions: the same hash, name, size and source. A template of a family with no catalog is no business of it.
QStringList templateProblems(const ModelCatalog &catalog, const QString &root, int *checked) {
    QHash<QString, QList<const CatalogModel *>> byFamily;
    for (const CatalogModel &version : catalog.all())
        byFamily[version.family] << &version;
    QStringList problems;
    for (const QString &template_ : QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        if (template_.startsWith(QLatin1Char('.')) || template_ == QLatin1String("bin") || template_ == QLatin1String("models"))
            continue;
        QFile file(QDir(root).filePath(template_ + QStringLiteral("/workflow.fugue")));
        if (!file.open(QIODevice::ReadOnly))
            continue; // not a template: bin/check says what is wrong with a folder
        const QJsonDocument document = QJsonDocument::fromJson(file.read(64 * 1024 * 1024));
        ++*checked;
        const QJsonArray models = document.object().value(QStringLiteral("requires")).toObject().value(QStringLiteral("models")).toArray();
        for (const QJsonValue &value : models) {
            const QJsonObject model = value.toObject();
            const QString name = model.value(QStringLiteral("name")).toString();
            const QString resource = model.value(QStringLiteral("resource")).toString();
            const QString family = modelFamily(resource, name);
            const QList<const CatalogModel *> versions = byFamily.value(family);
            if (family.isEmpty() || versions.isEmpty())
                continue;
            const QString where = QStringLiteral("%1/workflow.fugue: requires %2").arg(template_, cleanText(name, 120));
            QString hash = model.value(QStringLiteral("hash")).toString();
            hash.remove(QStringLiteral("sha256:"));
            const auto version = std::find_if(versions.cbegin(), versions.cend(), [&](const CatalogModel *each) { return each->sha256 == hash.toLower(); });
            if (version == versions.cend()) {
                problems << QStringLiteral("%1, which is not a version of %2 in the catalog.").arg(where, family);
                continue;
            }
            const auto differs = [&](const char *what) { problems << QStringLiteral("%1 with a %2 that differs from the catalog's version %3.").arg(where, QLatin1String(what), (*version)->label); };
            if ((*version)->file != name)
                differs("name");
            if (qint64(model.value(QStringLiteral("size")).toDouble()) != (*version)->size)
                differs("size");
            if ((*version)->url != model.value(QStringLiteral("source")).toString())
                differs("source");
        }
    }
    return problems;
}

} // namespace

Reply modelCheckCatalog(const Command &command, Context &) {
    const QString folder = QDir::cleanPath(expandHome(command.positionals.at(0)));
    if (!QFileInfo(folder).isDir())
        return Reply::failure(makeError("usage", QStringLiteral("%1 is not a folder.").arg(command.positionals.at(0)),
                                        "Give the models/ folder of the fugue-workflows checkout."));
    const ModelCatalog catalog = ModelCatalog::readFeedFolder(folder);
    QStringList problems = catalog.problems();
    const int files = int(QDir(folder).entryList({QStringLiteral("*.json")}, QDir::Files).size()) - int(QFileInfo::exists(folder + QStringLiteral("/publishers.json")));
    if (files <= 0)
        problems << QStringLiteral("%1 has no model files.").arg(folder);
    int templates = 0;
    if (command.has("templates")) {
        const QString root = QDir::cleanPath(expandHome(command.value("templates")));
        if (!QFileInfo(root).isDir())
            return Reply::failure(makeError("usage", QStringLiteral("%1 is not a folder.").arg(command.value("templates")), "Give the templates folder."));
        problems += templateProblems(catalog, root, &templates);
    }
    if (!problems.isEmpty()) {
        Errors errors;
        for (const QString &problem : std::as_const(problems))
            errors.append(makeError("invalid_document", cleanText(problem, 600)));
        return Reply::failure(errors);
    }
    return Reply::success(QJsonObject{{"files", files}, {"versions", int(catalog.all().size())}, {"templates", templates}},
                          QStringLiteral("%1 model files, %2 versions, no problems.").arg(files).arg(catalog.all().size()));
}

Reply modelFindFolders(const Command &command, Context &context) {
    const FinderEnv env = FinderEnv::system();
    // The places are a table (no I/O): `--only` narrows it first, and only the chosen ones are then looked at (an lstat each, links
    // read component by component). A place that is not named is never stat'd, readlinked or opened.
    const QList<FinderLocation> table = finderPlaces(env);
    QList<FinderLocation> places = table;
    QList<FinderLocation> chosen = table;
    if (command.has("only")) {
        chosen.clear();
        for (const QString &wanted : command.value("only").split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString clean = QDir::cleanPath(expandHome(wanted.trimmed()));
            bool matched = false;
            for (const FinderLocation &place : std::as_const(places))
                if (place.id == wanted.trimmed() || place.path == clean) {
                    chosen << place;
                    matched = true;
                }
            if (!matched) {
                Error error = makeError("usage", QStringLiteral("\"%1\" is not a place that can be searched.").arg(wanted),
                                        "Use one of the places this lists, by its path or id.");
                for (const FinderLocation &place : std::as_const(places))
                    error.valid.append(place.path);
                return Reply::failure(error);
            }
        }
    }
    const QList<FinderLocation> named = chosen;
    chosen = finderLocations(env, chosen); // the existing ones among them, with their resolved paths
    if (command.has("only"))
        for (const FinderLocation &place : named)
            if (std::none_of(chosen.begin(), chosen.end(), [&place](const FinderLocation &c) { return c.id == place.id; })) {
                Error error = makeError("usage", QStringLiteral("%1 is not there (or leads onto a network drive), so it cannot be searched.").arg(place.path),
                                        "Name a place that exists, by its path or id.");
                for (const FinderLocation &candidate : std::as_const(table))
                    error.valid.append(candidate.path);
                return Reply::failure(error);
            }
    // What was left off is kept out of by its written path alone: reading its links would be touching it.
    const QList<FinderLocation> offered = offeredPlaces(chosen, table);
    QStringList skip;
    for (const QString &root : ModelLibrary::roots(currentSettings()))
        skip << root;
    QElapsedTimer timer;
    timer.start();
    const FindResult result = findModelFolders(context.registry, chosen, env, skip, {}, offered);
    QJsonArray found, searched;
    QStringList lines;
    for (const FinderLocation &place : std::as_const(chosen))
        searched.append(QJsonObject{{"id", place.id}, {"path", place.path}, {"depth", place.depth}});
    for (const FoundFolder &folder : result.folders) {
        QJsonObject counts;
        for (auto it = folder.counts.begin(); it != folder.counts.end(); ++it)
            counts.insert(it.key(), it.value());
        found.append(QJsonObject{{"tool", folder.tool},
                                 {"path", folder.path},
                                 {"alsoReached", QJsonArray::fromStringList(folder.alsoReached)},
                                 {"models", folder.models},
                                 {"size", folder.size},
                                 {"counts", counts},
                                 {"countCapped", folder.countCapped},
                                 {"network", folder.network},
                                 {"layout", folder.layout}});
        lines << QStringLiteral("%1  %2  %3%4")
                     .arg(folder.tool, folder.path,
                          folder.network ? QStringLiteral("(network drive: not counted)")
                                         : QStringLiteral("%1%2 models, %3").arg(folder.models).arg(folder.countCapped ? "+" : "", sizeText(folder.size)),
                          folder.alsoReached.isEmpty() ? QString() : QStringLiteral("  also: %1").arg(folder.alsoReached.join(", ")));
    }
    if (lines.isEmpty())
        lines << QStringLiteral("No model folders found.");
    return Reply::success(QJsonObject{{"folders", found},
                                      {"searched", searched},
                                      {"capped", result.capped},
                                      {"elapsedMs", double(timer.elapsed())}},
                          lines.join('\n'));
}

namespace {

// `fugue model get --on HOST`: the models that are not here and that the host lacks are fetched by the host itself, from their sources
// (8.7), into its cache. Nothing is downloaded here. Each is shown with its size and licence as a download here is, and the host says
// no to a source it does not take.
Reply modelGetOnHost(const Command &command, Context &context, const ModelLibrary &library, const QList<MissingModel> &missing, qsizetype named) {
    const QString hostName = command.value("on");
    const Result<QList<ProviderInstance>> instances = loadProviderInstances(providersPath());
    ProviderInstance host;
    QStringList paired;
    if (instances)
        for (const ProviderInstance &each : instances.value())
            if (each.enabled && isPairedHelper(each)) {
                paired << each.name;
                if (each.name == hostName)
                    host = each;
            }
    if (host.name.isEmpty()) {
        Error error = makeError("usage", QStringLiteral("There is no paired host named %1.").arg(hostName),
                                paired.isEmpty() ? QStringLiteral("Pair one first (`fugue pair`, or a fugue-helper entry in providers.json).") : QString());
        for (const QString &each : std::as_const(paired))
            error.valid.append(each);
        return Reply::failure(error);
    }
    installStopHandlers(); // Ctrl-C asks the host to stop, which keeps its part
    // What the host has already: its list, asked now.
    HostModelList list;
    {
        QEventLoop loop;
        bool done = false;
        HostModelCache::shared().refresh(host, false, {}, [&](const HostModelList &fresh) {
            list = fresh;
            done = true;
            loop.quit();
        });
        if (!done)
            loop.exec();
    }
    if (!list.error.isEmpty() && !list.known())
        return Reply::failure(makeError("provider_unreachable", QStringLiteral("%1 did not answer: %2").arg(host.name, list.error)));
    const ModelCatalog catalog = ModelCatalog::load();
    Errors errors;
    QJsonArray fetched;
    QStringList lines;
    int onHost = 0;
    for (const MissingModel &model : missing) {
        const QString name = model.handle.value("name").toString();
        const QString hash = model.handle.value("hash").toString();
        if (!hash.isEmpty() && list.byHash(hash)) {
            ++onHost;
            lines << QStringLiteral("%1 has %2 already.").arg(host.name, name);
            continue;
        }
        // A file of its name and recorded size that the host has not hashed is no download either (#814): a run uses it and has it hashed.
        if (const HostFileMatch named = list.match(model.handle, model.size); named.kind == HostFileMatch::NameAndSize) {
            ++onHost;
            lines << QStringLiteral("%1 has %2 by name and size (%3), not verified yet: a run there uses it and has it hashed.")
                         .arg(host.name, named.file.name, sizeText(named.file.size));
            continue;
        }
        const std::optional<PortType> type = PortType::parse(model.handle.value("resource").toString());
        const QString folder = type ? library.layoutFolderName(*type) : QString();
        if (model.source.isEmpty() || hash.isEmpty() || model.size <= 0 || folder.isEmpty()) {
            errors << makeError("download_failed",
                                QStringLiteral("%1 cannot be fetched on %2: %3.").arg(name, host.name,
                                                                                      model.source.isEmpty() ? QStringLiteral("it names no source")
                                                                                      : hash.isEmpty()      ? QStringLiteral("it names no hash")
                                                                                      : model.size <= 0     ? QStringLiteral("it records no size")
                                                                                                            : QStringLiteral("its type has no folder there")));
            continue;
        }
        HostFetchJob job;
        job.name = folder + QLatin1Char('/') + name;
        job.sha256 = hash;
        job.size = model.size;
        job.source = QUrl(model.source);
        // The licence, as the sheet shows it before a download here (the person agreed to it by asking).
        QString licence = QStringLiteral("licence not recorded");
        for (const CatalogModel &entry : catalog.all())
            if (!entry.license.isEmpty() && QStringLiteral("sha256:") + entry.sha256 == hash) {
                licence = QStringLiteral("licence %1%2").arg(entry.license, entry.licenseUrl.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(entry.licenseUrl));
                break;
            }
        context.log(QStringLiteral("%1 fetches %2 (%3) from %4, %5").arg(host.name, name, sizeText(model.size), job.source.host(), licence));
        int shown = 0;
        const Errors failed = fetchOnHost(host, job, [&](qint64 got, qint64 total) {
            const int tenth = total > 0 ? int(got * 10 / total) : 0;
            if (total > 100000000 && tenth > shown && tenth < 10)
                context.log(QStringLiteral("  %1% (%2 of %3)").arg(tenth * 10).arg(sizeText(got), sizeText(total)));
            shown = std::max(shown, tenth);
        }, [] { return stopRequested(); });
        if (!failed.isEmpty()) {
            errors += failed;
            break;
        }
        fetched.append(QJsonObject{{"name", name}, {"host", host.name}, {"hash", hash}, {"handle", model.handle}});
        lines << QStringLiteral("%1 has %2 now.").arg(host.name, name);
    }
    if (!errors.isEmpty()) {
        for (const QString &line : std::as_const(lines))
            context.log(line);
        return Reply::failure(errors);
    }
    if (missing.isEmpty())
        lines << QStringLiteral("Every model it names is here.");
    return Reply::success(QJsonObject{{"fetched", fetched}, {"host", host.name}, {"here", named - qsizetype(missing.size())}, {"on_host", onHost}},
                          lines.join('\n'));
}

} // namespace

Reply modelGet(const Command &command, Context &context) {
    // A workflow file, else a template's id.
    const QString what = command.positionals.at(0);
    QJsonArray named;
    if (QFileInfo::exists(what)) {
        const Result<Document> document = Document::loadFile(what);
        if (!document)
            return Reply::failure(document.errors());
        named = document->models();
    } else {
        const TemplateLibrary templates(TemplateLibrary::standardRoots(), &context.registry);
        const std::optional<Template> chosen = templates.find(what);
        if (!chosen) {
            Error error = makeError("usage", QStringLiteral("There is no workflow file or template \"%1\".").arg(what),
                                    "Give a .fugue file, or the id of one `fugue template list` shows.");
            for (const Template &t : templates.list())
                error.valid.append(t.id);
            return Reply::failure(error);
        }
        named = chosen->models;
    }

    ModelLibrary library = ModelLibrary::current(&context.registry);
    if (command.has("into")) {
        const QString root = QDir::cleanPath(expandHome(command.value("into")));
        if (!library.roots().contains(root)) {
            Error error = makeError("usage", QStringLiteral("%1 is not a model folder.").arg(command.value("into")),
                                    "Use Fugue's own models folder or one of the extra model folders in Settings.");
            for (const QString &each : library.roots())
                error.valid.append(each);
            return Reply::failure(error);
        }
        if (library.isInherited(root)) {
            Error error = makeError("usage",
                                    QStringLiteral("%1 is a model folder this project inherits from the Default project and is read-only here.")
                                        .arg(command.value("into")),
                                    "Download in the Default project, or into one of this project's own model folders.");
            for (const QString &each : library.roots())
                if (!library.isInherited(each))
                    error.valid.append(each);
            return Reply::failure(error);
        }
        library.setDownloadRoot(root);
    }

    FileHashes hashes(FileHashes::defaultPath());
    // One folder for them all: a root of one kind takes them only when they are all that kind.
    QList<PortType> types;
    for (const MissingModel &model : library.missing(named, hashes))
        if (const std::optional<PortType> type = PortType::parse(model.handle.value("resource").toString());
            type && !model.source.isEmpty())
            types << *type;
    library.fitDownloadRoot(types);
    const QList<MissingModel> missing = library.missing(named, hashes);
    if (command.has("on"))
        return modelGetOnHost(command, context, library, missing, named.size());
    Errors errors;
    QList<DownloadTarget> targets;
    for (const MissingModel &model : missing) {
        const Result<DownloadTarget> target = planDownload(library, model);
        if (target)
            targets << target.value();
        else
            errors << target.errors();
    }

    QJsonArray downloaded;
    QStringList lines;
    if (!targets.isEmpty()) {
        QNetworkAccessManager network;
        DownloadQueue queue(&network, &hashes);
        QEventLoop loop;
        int shown = 0; // tenths of the file being fetched told on stderr
        QObject::connect(&queue, &DownloadQueue::started, &loop, [&](int index) {
            const DownloadTarget &target = queue.targets().at(index);
            shown = 0;
            context.log(QStringLiteral("Downloading %1%2 from %3 into %4")
                            .arg(target.handle.value("name").toString(),
                                 target.size >= 0 ? QStringLiteral(" (%1)").arg(sizeText(target.size)) : QString(),
                                 target.source.toString(), QFileInfo(target.path).absolutePath()));
        });
        // A file over 100 MB is told every tenth, so a long download shows it is moving.
        QObject::connect(&queue, &DownloadQueue::progress, &loop, [&](int, qint64 received, qint64 total) {
            const int tenth = total > 0 ? int(received * 10 / total) : 0;
            if (total > 100000000 && tenth > shown && tenth < 10)
                context.log(QStringLiteral("  %1% (%2 of %3)").arg(tenth * 10).arg(sizeText(received), sizeText(total)));
            shown = std::max(shown, tenth);
        });
        QObject::connect(&queue, &DownloadQueue::fileFinished, &loop, [&](int index, const Errors &failed) {
            const DownloadTarget &target = queue.targets().at(index);
            if (!failed.isEmpty()) {
                errors += failed;
                return;
            }
            downloaded.append(QJsonObject{{"name", target.handle.value("name")},
                                          {"type", target.handle.value("resource")},
                                          {"path", target.path},
                                          {"handle", target.handle}});
            lines << QStringLiteral("Downloaded %1 into %2.")
                         .arg(target.handle.value("name").toString(), QFileInfo(target.path).absolutePath());
        });
        QObject::connect(&queue, &DownloadQueue::finished, &loop, &QEventLoop::quit);
        queue.add(targets);
        loop.exec();
    }

    if (!errors.isEmpty()) {
        // What did arrive stays; the reply names what did not.
        for (const QString &line : std::as_const(lines))
            context.log(line);
        return Reply::failure(errors);
    }
    if (missing.isEmpty())
        lines << QStringLiteral("Every model it names is here.");
    return Reply::success(QJsonObject{{"downloaded", downloaded}, {"here", named.size() - qsizetype(missing.size())}},
                          lines.join('\n'));
}

} // namespace fugue::cli
