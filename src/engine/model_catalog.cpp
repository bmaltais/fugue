#include "engine/model_catalog.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDate>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QHash>
#include <QSet>
#include <QUrl>

#include <algorithm>
#include <cmath>

#include "engine/file_hashes.h"
#include "engine/model_download.h"
#include "engine/model_family.h"
#include "engine/model_library.h"
#include "engine/pack_loader.h"
#include "engine/paths.h"
#include "engine/project.h"
#include "engine/templates.h"

namespace fugue {

namespace {

// A relative file name that stays under its folder: no "..", no hidden part, no absolute path.
bool plainRelativePath(const QString &name) {
    if (name.isEmpty() || name.startsWith(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
        return false;
    const QStringList parts = name.split(QLatin1Char('/'));
    return std::none_of(parts.begin(), parts.end(), [](const QString &part) {
        return part.isEmpty() || part.startsWith(QLatin1Char('.'));
    });
}

QString text(const QJsonObject &object, const char *key) { return object.value(QLatin1String(key)).toString().trimmed(); }

} // namespace

QJsonObject CatalogModel::handle() const {
    return QJsonObject{{"resource", resource}, {"hash", QStringLiteral("sha256:") + sha256}, {"name", file}};
}

QString CatalogModel::summary() const {
    QStringList parts;
    if (scale > 0)
        parts << QStringLiteral("%1x").arg(scale);
    if (!architecture.isEmpty())
        parts << architecture;
    if (!license.isEmpty())
        parts << license;
    parts << sizeText(size);
    return parts.join(QStringLiteral(" · "));
}

QString CatalogModel::keywords() const {
    return (QStringList{title, architecture, license, author, description} + tags).join(QLatin1Char(' '));
}

QString licenseLine(const CatalogModel &model) {
    QString line = model.license.isEmpty() ? QStringLiteral("license not stated") : model.license;
    if (!model.commercial)
        line += QStringLiteral(", not for commercial use");
    else if (model.attribution)
        line += QStringLiteral(", credit the author");
    return line;
}

ModelCatalog ModelCatalog::parse(const QByteArray &json, const QString &what) {
    ModelCatalog catalog;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject() || document.object().value("catalog").toInt() != 1) {
        catalog.m_problems << QStringLiteral("%1 is not a model catalog (version 1).").arg(what);
        return catalog;
    }
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}$"));
    for (const QJsonValue &value : document.object().value("models").toArray()) {
        const QJsonObject entry = value.toObject();
        CatalogModel model;
        model.id = text(entry, "id").toLower();
        const QString named = QStringLiteral("%1: %2").arg(what, model.id.isEmpty() ? QStringLiteral("a model with no id") : model.id);
        model.resource = text(entry, "resource");
        model.title = text(entry, "title");
        model.description = text(entry, "description");
        model.file = text(entry, "file");
        model.url = text(entry, "url");
        model.size = qint64(entry.value("size").toDouble());
        model.sha256 = text(entry, "sha256").toLower();
        if (model.sha256.startsWith(QLatin1String("sha256:")))
            model.sha256 = model.sha256.mid(7);
        model.scale = entry.value("scale").toInt();
        model.architecture = text(entry, "architecture");
        model.license = text(entry, "license");
        model.licenseUrl = text(entry, "license_url");
        model.commercial = entry.value("commercial").toBool(true);
        model.attribution = entry.value("attribution").toBool(false);
        model.author = text(entry, "author");
        model.source = text(entry, "source");
        for (const QJsonValue &tag : entry.value("tags").toArray())
            model.tags << tag.toString();
        model.companion = text(entry, "companion").toLower();
        QString why;
        if (model.id.isEmpty() || model.resource.isEmpty() || model.title.isEmpty())
            why = QStringLiteral("it needs an id, a resource and a title");
        else if (!plainRelativePath(model.file))
            why = QStringLiteral("its file name is not a plain relative path");
        else if (!isAllowedSource(QUrl(model.url)))
            why = QStringLiteral("its URL is not https");
        else if (!hex.match(model.sha256).hasMatch())
            why = QStringLiteral("its sha256 is not 64 hex digits");
        else if (model.size <= 0)
            why = QStringLiteral("its size is not given");
        else if (std::any_of(catalog.m_models.begin(), catalog.m_models.end(),
                             [&](const CatalogModel &other) { return other.id == model.id; }))
            why = QStringLiteral("its id is used twice");
        if (!why.isEmpty())
            catalog.m_problems << QStringLiteral("%1 is left out: %2.").arg(named, why);
        else
            catalog.m_models << model;
    }
    return catalog;
}

ModelCatalog ModelCatalog::parseFeed(const QByteArray &json, const QString &familyId, const QString &what) {
    ModelCatalog catalog;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        catalog.m_problems << QStringLiteral("%1 is not a model file (a JSON object): left out.").arg(what);
        return catalog;
    }
    const QJsonObject file = document.object();
    const QString family = text(file, "family");
    const QString resource = text(file, "resource");
    const QJsonValue versions = file.value(QLatin1String("versions"));
    if (family.isEmpty() || !resource.startsWith(QLatin1String("fugue/")) || !versions.isArray()) {
        catalog.m_problems << QStringLiteral("%1 needs a family, a fugue/ resource type and a list of versions: left out.").arg(what);
        return catalog;
    }
    // The family must be the one the file's own name says: `flux2-klein-4b.json` is the family Fugue's table names for that.
    if (const QString named = modelFamily(resource, familyId); named != family) {
        catalog.m_problems << QStringLiteral("%1 says the family %2, but its name says %3: left out.")
                                  .arg(what, family, named.isEmpty() ? QStringLiteral("none Fugue names") : named);
        return catalog;
    }
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}$"));
    static const QRegularExpression plainLabel(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._-]{0,31}$"));
    static const QRegularExpression pinned(QStringLiteral("^https://huggingface\\.co/[A-Za-z0-9._-]+/[A-Za-z0-9._-]+/resolve/[0-9a-f]{40}/[^?#\\s]+$"));
    const auto whole = [](const QJsonValue &value) { return value.isDouble() && value.toDouble() >= 1 && value.toDouble() == std::floor(value.toDouble()); };
    for (const QJsonValue &value : versions.toArray()) {
        const QJsonObject entry = value.toObject();
        CatalogModel model;
        model.family = family;
        model.label = text(entry, "label");
        model.resource = resource;
        model.file = text(entry, "name");
        model.url = text(entry, "url");
        model.sha256 = text(entry, "sha256").toLower();
        model.license = text(entry, "license");
        model.licenseUrl = text(entry, "license_url");
        model.commercial = entry.value(QLatin1String("commercial")).toBool(true);
        model.attribution = entry.value(QLatin1String("attribution")).toBool(false);
        const QString named = QStringLiteral("%1: %2 %3").arg(what, family, model.label.isEmpty() ? QStringLiteral("a version with no label") : model.label);
        QString why;
        const QJsonObject tested = entry.value(QLatin1String("tested")).toObject();
        if (!plainLabel.match(model.label).hasMatch())
            why = QStringLiteral("its label is not a short plain word");
        else if (!plainRelativePath(model.file))
            why = QStringLiteral("its file name is not a plain relative path");
        else if (modelFamily(resource, model.file) != family)
            why = QStringLiteral("its file name is not one of this family's (the picker would not offer it as a version)");
        else if (model.license.isEmpty())
            why = QStringLiteral("it names no license (every version says the model's license, which a person reads before the download)");
        else if (!model.licenseUrl.isEmpty() && !isAllowedSource(QUrl(model.licenseUrl)))
            why = QStringLiteral("its license_url is not https");
        else if (!pinned.match(model.url).hasMatch())
            why = QStringLiteral("its URL is not a Hugging Face commit URL (https://huggingface.co/<org>/<repo>/resolve/<40 hex>/<file>)");
        else if (!hex.match(model.sha256).hasMatch())
            why = QStringLiteral("its sha256 is not 64 hex digits");
        else if (!whole(entry.value(QLatin1String("size"))))
            why = QStringLiteral("its size is not a number of bytes");
        else if (entry.contains(QLatin1String("memory_mb")) && !whole(entry.value(QLatin1String("memory_mb"))))
            why = QStringLiteral("its memory_mb is not a number of MiB");
        else if (!QDate::fromString(tested.value(QLatin1String("date")).toString(), Qt::ISODate).isValid()
                 || tested.value(QLatin1String("date")).toString().size() != 10 || tested.value(QLatin1String("nodes")).toArray().isEmpty())
            why = QStringLiteral("it has no test (a date and the nodes it ran through)");
        else if (std::any_of(catalog.m_models.begin(), catalog.m_models.end(), [&](const CatalogModel &other) {
                     return other.label.compare(model.label, Qt::CaseInsensitive) == 0 || other.sha256 == model.sha256;
                 }))
            why = QStringLiteral("its label or its file is listed twice");
        if (!why.isEmpty()) {
            catalog.m_problems << QStringLiteral("%1 is left out: %2.").arg(named, why);
            continue;
        }
        model.size = qint64(entry.value(QLatin1String("size")).toDouble());
        model.memoryMb = qint64(entry.value(QLatin1String("memory_mb")).toDouble());
        model.id = QStringLiteral("feed:%1:%2").arg(familyId, model.label).toLower();
        model.title = QStringLiteral("%1 (%2)").arg(family, model.label);
        model.architecture = family;
        // The publisher is the org of the repository; the page is the repository's.
        const QStringList parts = QUrl(model.url).path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
        model.author = parts.value(0);
        model.source = QStringLiteral("https://huggingface.co/%1/%2").arg(parts.value(0), parts.value(1));
        catalog.m_models << model;
    }
    return catalog;
}

ModelCatalog ModelCatalog::load(const QString &userFolder, const QStringList &packPaths, const QString &modelsFolder) {
    ModelCatalog catalog;
    QSet<QString> own; // Fugue's ids: a pack's catalog may add models, never say something else of one of Fugue's (its licence)
    QHash<QString, QString> packOf; // and whose each pack's entry is: of two packs with one id, the one the resource type belongs to stays
    const auto add = [&](const QString &path, const QString &pack = {}) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            catalog.m_problems << QStringLiteral("%1 cannot be read.").arg(path);
            return;
        }
        ModelCatalog read = parse(file.readAll(), path);
        if (!pack.isEmpty())
            read.m_models.removeIf([&](const CatalogModel &model) {
                if (own.contains(model.id)) {
                    catalog.m_problems << QStringLiteral("%1 lists %2, which is one of Fugue's own models: left out.").arg(path, model.id);
                    return true;
                }
                // Two packs of one layer: a project's own packs win over the inherited ones by id (below).
                const QString holder = packOf.value(model.id);
                const CatalogModel *held = packOf.contains(model.id) ? std::as_const(catalog).find(model.id) : nullptr;
                if (held && holder != pack) {
                    const auto isOf = [](const CatalogModel &each, const QString &id) { return each.resource.startsWith(id + QLatin1Char('/')); };
                    const bool takes = isOf(model, pack) && !isOf(*held, holder);
                    catalog.m_problems << QStringLiteral("%1 lists %2, as the pack %3 does: %4 is kept.").arg(path, model.id, holder, takes ? pack : holder);
                    if (!takes)
                        return true;
                }
                packOf.insert(model.id, pack);
                return false;
            });
        catalog.merge(read);
    };
    for (const QString &name : QDir(QStringLiteral(":/fugue/catalog")).entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name))
        add(QStringLiteral(":/fugue/catalog/") + name);
    for (const CatalogModel &model : std::as_const(catalog.m_models))
        own.insert(model.id);
    // A pack's own models: <pack folder>/catalog/*.json, so a pack that brings a resource type brings the
    // models to download for it, with their licences. Data only, and nothing is fetched by reading it.
    // A project that inherits `packs` (1.4.2) reads the Default's packs' catalogs first, so its own packs'
    // and its own catalog entries win by id.
    const auto addPackCatalogs = [&](const QStringList &roots) {
        packOf.clear();
        for (const QString &root : roots)
            for (const QString &pack : QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
                const QDir folder(root + QLatin1Char('/') + pack + QStringLiteral("/catalog"));
                for (const QString &name : folder.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name))
                    add(folder.filePath(name), pack);
            }
    };
    if (userFolder.isEmpty())
        addPackCatalogs(inheritedPackPaths());
    addPackCatalogs(userFolder.isEmpty() ? packSearchPaths() : packPaths);
    // A project that inherits `models` (1.4.2) has the Default's own catalog entries too, under its own.
    if (userFolder.isEmpty() && sessionInherits().contains(QStringLiteral("models"))) {
        const QDir inherited(baseDataDir() + QStringLiteral("/catalog"));
        for (const QString &name : inherited.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name))
            add(inherited.filePath(name));
    }
    const QDir user(userFolder.isEmpty() ? dataDir() + QStringLiteral("/catalog") : userFolder);
    for (const QString &name : user.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name))
        add(user.filePath(name));
    // The curated catalog, last and lowest: it adds, it never replaces an entry (its ids are its own) and never repeats a file another layer lists.
    const QString curated = userFolder.isEmpty() ? TemplateLibrary::modelsFolder() : modelsFolder;
    for (const QString &name : QDir(curated).entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name)) {
        if (name == QLatin1String("publishers.json")) // the trusted publishers (a check of fugue-workflows), not a model
            continue;
        QFile file(QDir(curated).filePath(name));
        if (!file.open(QIODevice::ReadOnly)) {
            catalog.m_problems << QStringLiteral("%1 cannot be read.").arg(file.fileName());
            continue;
        }
        ModelCatalog read = parseFeed(file.readAll(), QFileInfo(name).completeBaseName(), file.fileName());
        read.m_models.removeIf([&](const CatalogModel &model) {
            return std::any_of(catalog.m_models.begin(), catalog.m_models.end(), [&](const CatalogModel &other) {
                return other.id == model.id || other.sha256 == model.sha256;
            });
        });
        catalog.merge(read);
    }
    return catalog;
}

void ModelCatalog::merge(const ModelCatalog &other) {
    m_problems += other.m_problems;
    for (const CatalogModel &model : other.m_models) {
        const auto same = std::find_if(m_models.begin(), m_models.end(),
                                       [&](const CatalogModel &each) { return each.id == model.id; });
        if (same != m_models.end())
            *same = model;
        else
            m_models << model;
    }
}

QList<CatalogModel> ModelCatalog::forType(const QString &resource) const {
    QList<CatalogModel> out;
    for (const CatalogModel &model : m_models)
        if (model.resource == resource)
            out << model;
    return out;
}

const CatalogModel *ModelCatalog::find(const QString &id) const & {
    for (const CatalogModel &model : m_models)
        if (model.id == id)
            return &model;
    return nullptr;
}

QList<CatalogModel> ModelCatalog::missing(const QString &resource, const ModelLibrary &library, const PortType &type,
                                          FileHashes &hashes) const {
    const QList<ModelFile> files = library.list(type);
    QList<CatalogModel> out;
    for (const CatalogModel &model : forType(resource)) {
        const bool here = std::any_of(files.begin(), files.end(), [&](const ModelFile &file) {
            return file.name == model.file || hashes.known(file.path) == QStringLiteral("sha256:") + model.sha256;
        });
        if (!here)
            out << model;
    }
    return out;
}

} // namespace fugue
