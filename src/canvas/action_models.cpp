#include "canvas/action_models.h"

#include <QFileInfo>
#include <QRegularExpression>
#include <QVariantMap>

#include <algorithm>

#include "engine/model_family.h"
#include "engine/model_name.h"
#include "engine/port_type.h"

namespace fugue::canvas {

namespace {

// The catalog's model whose file is `file` for this type, if it is one of the family.
const CatalogModel *catalogFile(const ModelCatalog &catalog, const QString &type, const QString &file) {
    for (const CatalogModel &model : catalog.all())
        if (model.resource == type && model.file == file)
            return &model;
    return nullptr;
}

bool sameFile(const QString &a, const QString &b) { return QFileInfo(a).fileName() == QFileInfo(b).fileName(); }

// What a chooser calls a file: the catalog's name for it ("FLUX.2 Klein 4B (Q8_0)"), else its name without the extension.
QString titleOf(const ModelCatalog &catalog, const QString &type, const QString &file) {
    for (const CatalogModel &model : catalog.all())
        if (model.resource == type && sameFile(model.file, file))
            return model.title;
    return modelDisplayName(file);
}

} // namespace

std::optional<ModelInput> modelInputOf(const Action &action, const Document &document) {
    const ActionInput *input = action.input(QStringLiteral("model"));
    if (!input || input->targets.isEmpty())
        return std::nullopt;
    const PortRef &target = input->targets.first();
    const auto node = document.graph.nodes.constFind(target.node);
    if (node == document.graph.nodes.cend())
        return std::nullopt;
    const InputValue held = node->inputs.value(target.port);
    if (held.kind() != InputValue::Kind::Resource)
        return std::nullopt;
    const QJsonObject handle = held.handle();
    const QString type = handle.value(QStringLiteral("resource")).toString();
    if (type.isEmpty() || handle.value(QStringLiteral("name")).toString().isEmpty())
        return std::nullopt;
    return ModelInput{type, handle};
}

// A base model (flux-2-klein-base-4b) shares its distilled model's family and shapes, but the action runs the distilled
// model's few steps and guidance: a base model is offered only for an action whose own model is a base one.
static bool isBase(const QString &name) {
    static const QRegularExpression word(QStringLiteral("(^|[-_. ])base([-_. ]|$)"), QRegularExpression::CaseInsensitiveOption);
    return word.match(QFileInfo(name).fileName()).hasMatch();
}

QVariantList modelChoices(const ModelInput &input, const ModelLibrary &library, FileHashes &hashes, const ModelCatalog &catalog) {
    QVariantList rows;
    const std::optional<PortType> portType = PortType::parse(input.type);
    if (!portType)
        return rows;
    const QString family = modelFamily(input.type, input.name());
    if (family.isEmpty())
        return rows;
    const bool base = isBase(input.name());
    QList<ModelFile> files = library.list(*portType);
    std::sort(files.begin(), files.end(), [](const ModelFile &a, const ModelFile &b) { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; });

    const auto ownFile = std::find_if(files.cbegin(), files.cend(), [&](const ModelFile &file) { return sameFile(file.name, input.name()); });
    qint64 ownSize = ownFile != files.cend() ? ownFile->size : qint64(input.handle.value(QStringLiteral("size")).toDouble());
    rows.append(QVariantMap{{"value", QString()},
                            {"title", titleOf(catalog, input.type, input.name())},
                            {"file", QFileInfo(input.name()).fileName()},
                            {"size", ownSize},
                            {"here", ownFile != files.cend()},
                            {"own", true},
                            {"note", QString()},
                            {"id", QString()}});
    for (const ModelFile &file : std::as_const(files)) {
        if (sameFile(file.name, input.name()) || modelFamily(input.type, QFileInfo(file.path).fileName()) != family || isBase(file.name) != base)
            continue;
        rows.append(QVariantMap{{"value", file.name},
                                {"title", titleOf(catalog, input.type, file.name)},
                                {"file", QFileInfo(file.name).fileName()},
                                {"size", file.size},
                                {"here", true},
                                {"own", false},
                                {"note", QString()},
                                {"id", QString()}});
    }
    for (const CatalogModel &model : catalog.missing(input.type, library, *portType, hashes)) {
        if (sameFile(model.file, input.name()) || modelFamily(input.type, model.file) != family || isBase(model.file) != base)
            continue;
        rows.append(QVariantMap{{"value", model.file},
                                {"title", model.title},
                                {"file", QFileInfo(model.file).fileName()},
                                {"size", model.size},
                                {"here", false},
                                {"own", false},
                                {"note", licenseLine(model)},
                                {"id", model.id}});
    }
    return rows;
}

QJsonArray modelsWith(const QJsonArray &models, const ModelInput &input, const QString &model, const ModelLibrary &library, const ModelCatalog &catalog) {
    if (model.isEmpty() || sameFile(model, input.name()))
        return models;
    const std::optional<PortType> portType = PortType::parse(input.type);
    if (!portType)
        return models;
    const QList<ModelFile> files = library.list(*portType);
    const bool here = std::any_of(files.cbegin(), files.cend(), [&](const ModelFile &file) { return file.name == model || sameFile(file.name, model); });
    QJsonObject instead; // the catalog's handle, when the file is not here
    if (!here) {
        const CatalogModel *entry = catalogFile(catalog, input.type, model);
        if (!entry)
            return models;
        instead = entry->handle();
        instead.insert(QStringLiteral("source"), entry->url);
        instead.insert(QStringLiteral("size"), double(entry->size));
        instead.insert(QStringLiteral("exact"), true); // the command line takes this file by its name: no other file stands in for it
    }
    QJsonArray out;
    for (const QJsonValue &value : models) {
        const QJsonObject handle = value.toObject();
        const bool own = handle.value(QStringLiteral("resource")).toString() == input.type &&
                         handle.value(QStringLiteral("hash")).toString() == input.handle.value(QStringLiteral("hash")).toString() &&
                         handle.value(QStringLiteral("name")).toString() == input.name();
        if (!own) {
            out.append(value);
            continue;
        }
        if (!instead.isEmpty())
            out.append(instead);
    }
    return out;
}

} // namespace fugue::canvas
