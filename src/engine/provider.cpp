#include "provider.h"

#include "fugue_version.h"

#include <QCryptographicHash>

#include <algorithm>
#include <QTimer>

namespace fugue {

QString modelStatusName(ModelStatus status) {
    switch (status) {
    case ModelStatus::Ready:
        return QStringLiteral("ready");
    case ModelStatus::Loading:
        return QStringLiteral("loading");
    case ModelStatus::Unavailable:
        break;
    }
    return QStringLiteral("unavailable");
}

ModelStatus parseModelStatus(const QString &text) {
    for (const ModelStatus status : {ModelStatus::Ready, ModelStatus::Loading})
        if (text == modelStatusName(status))
            return status;
    return ModelStatus::Unavailable;
}

ModelStatus CapabilityOffer::status() const {
    bool loading = false;
    for (const OfferedModel &model : models) {
        if (model.status == ModelStatus::Ready)
            return ModelStatus::Ready;
        loading = loading || model.status == ModelStatus::Loading;
    }
    return loading ? ModelStatus::Loading : ModelStatus::Unavailable;
}

const CapabilityOffer *Description::offer(const QString &capability) const {
    for (const CapabilityOffer &offer : capabilities)
        if (offer.capability == capability)
            return &offer;
    return nullptr;
}

namespace {

QJsonObject mergedObject(const QJsonObject &base, const QJsonObject &over) {
    QJsonObject merged = base;
    for (auto it = over.begin(); it != over.end(); ++it)
        merged.insert(it.key(), it.value());
    return merged;
}

OfferedModel parseModel(const QJsonValue &entry, const QJsonObject &capability, const QString &filesTitle) {
    QJsonObject object = entry.isString() ? QJsonObject{{"name", entry.toString()}} : entry.toObject();
    OfferedModel model;
    model.title = object.value("title").toString(filesTitle);
    if (object.value("handle").isObject()) {
        model.handle = object.value("handle").toObject();
    } else {
        for (const char *field : {"name", "hash", "resource"})
            if (!object.value(QLatin1String(field)).toString().isEmpty())
                model.handle.insert(QLatin1String(field), object.value(QLatin1String(field)));
        if (object.value("size").isDouble())
            model.handle.insert("size", object.value("size"));
    }
    if (model.title.isEmpty())
        model.title = model.handle.value("name").toString();
    model.status = parseModelStatus(object.value("status").toString(capability.value("status").toString(QStringLiteral("ready"))));
    model.reason = object.value("reason").toString(capability.value("reason").toString());
    model.hint = object.value("hint").toString(capability.value("hint").toString());
    model.properties = mergedObject(capability.value("properties").toObject(), object.value("properties").toObject());
    model.limits = mergedObject(capability.value("limits").toObject(), object.value("limits").toObject());
    model.defaults = mergedObject(capability.value("defaults").toObject(), object.value("defaults").toObject());
    // A price is the model's own: a capability's price would not say which of its models it is for.
    const PriceField price = priceOfRow(object, model.title);
    model.price = price.price;
    model.priceRefused = price.refused;
    return model;
}

} // namespace

void readHelperBuild(const QJsonObject &build, Description &description) {
    description.helperVersion = build.value("helper").toString();
    description.engineFork = build.value("fork").toString();
    description.engineGgml = build.value("ggml").toString();
    description.engineCutlass = build.value("cutlass").toString();
    description.engineBackend = build.value("backend").toString();
    if (build.value("onnxruntime_cuda").isBool())
        description.onnxRuntimeCuda = build.value("onnxruntime_cuda").toBool();
}

Description parseDescription(const QJsonObject &reply, const QString &defaultEngine, const QString &filesTitle) {
    Description description;
    description.protocol = reply.value("protocol").toInt(1);
    description.engine = reply.value("engine").toString(defaultEngine);
    // A helper says which engine build it is (spec 8.7). The fork's short commit goes into the engine id, so a pin that moves makes every
    // remote result new once, and an upgraded host never answers with the old build's.
    readHelperBuild(reply.value("build").toObject(), description);
    description.pod = reply.value("pod").toBool(false);
    for (const QJsonValue &operation : reply.value("operations").toArray())
        if (operation.toString() == QLatin1String("job_refs"))
            description.jobRefs = true;
    if (!description.engineFork.isEmpty()) {
        // The fork's short commit, and a short hash of everything the build is made of: a ggml, cutlass or backend change moves results too.
        const QByteArray parts = (description.engineFork + QLatin1Char('\n') + description.engineGgml + QLatin1Char('\n') + description.engineCutlass +
                                  QLatin1Char('\n') + description.engineBackend).toUtf8();
        description.engine += QLatin1Char('-') + description.engineFork.left(7) + QLatin1Char('-') +
                              QString::fromLatin1(QCryptographicHash::hash(parts, QCryptographicHash::Sha256).toHex().left(6));
    }
    // Per host: results are deterministic per machine and build (spec 8.10), so a run on one host
    // never answers from, or for, an entry made by another machine's engine (the cache key has the engine). A pod is its GPU type, not
    // the random name of its container: pods of one type and one engine build share what they made.
    const QString gpu = reply.value("gpu").toString().trimmed();
    description.gpu = gpu;
    if (description.pod && !gpu.isEmpty())
        description.engine += QStringLiteral("@runpod/") + gpu;
    else if (const QString host = reply.value("host").toString(); !host.isEmpty())
        description.engine += QLatin1Char('@') + host;
    description.sharesFilesystem = reply.value("shares_filesystem").toBool(false);
    if (reply.value("free_memory_bytes").isDouble())
        description.freeMemoryBytes = qint64(reply.value("free_memory_bytes").toDouble());
    const QJsonObject gpuMemory = reply.value("gpu_memory").toObject();
    if (gpuMemory.value("total_bytes").toDouble() > 0) {
        description.gpuTotalBytes = qint64(gpuMemory.value("total_bytes").toDouble());
        // Free for a run: what is free and what the helper's own models take, at most the card. No free_bytes: not known.
        if (gpuMemory.value("free_bytes").isDouble())
            description.gpuFreeBytes = std::min(*description.gpuTotalBytes,
                                                qint64(gpuMemory.value("free_bytes").toDouble() + gpuMemory.value("held_bytes").toDouble()));
    }
    const QJsonValue capabilities = reply.value("capabilities");
    if (capabilities.isArray()) {
        for (const QJsonValue &name : capabilities.toArray()) {
            OfferedModel files;
            files.title = filesTitle;
            files.status = ModelStatus::Ready;
            description.capabilities.append(CapabilityOffer{name.toString(), {files}});
        }
    } else {
        const QJsonObject offered = capabilities.toObject();
        for (auto it = offered.begin(); it != offered.end(); ++it) {
            const QJsonObject capability = it.value().toObject();
            CapabilityOffer offer;
            offer.capability = it.key();
            if (capability.value("models").isArray()) {
                for (const QJsonValue &entry : capability.value("models").toArray())
                    offer.models.append(parseModel(entry, capability, {}));
            } else {
                offer.models.append(parseModel(QJsonObject{}, capability, filesTitle));
            }
            description.capabilities.append(offer);
        }
    }
    return description;
}

QJsonArray inputPicturesOf(const QJsonObject &inputs) {
    QJsonArray pictures;
    const QJsonArray images = inputs.value(QStringLiteral("images")).toArray();
    for (qsizetype i = 0; i < images.size() + (inputs.contains(QStringLiteral("image")) ? 1 : 0); ++i)
        pictures.append(QJsonObject());
    return pictures;
}

bool JobStatus::isTerminal() const {
    return state == QLatin1String("done") || state == QLatin1String("error") ||
           state == QLatin1String("cancelled");
}

Provider::~Provider() = default;

void Provider::shutdown(Reply<Nothing> reply) { later(std::move(reply), Result<Nothing>(Nothing{})); }

void Provider::keepBlobs(const QStringList &blobs, Reply<QStringList> reply) { later(std::move(reply), Result<QStringList>(blobs)); }

void Provider::downloadBlob(const QString &blob, qint64, const QString &, Reply<QString> reply) {
    later(std::move(reply), Result<QString>(makeError(QStringLiteral("not_found"), QStringLiteral("This provider keeps no result %1.").arg(blob))));
}

void Provider::deliverLater(std::function<void()> deliver) {
    QTimer::singleShot(0, this, std::move(deliver));
}

bool Description::buildMatches() const {
    const QString expectedFork = QStringLiteral(FUGUE_ENGINE_FORK);
    const QString expectedGgml = QStringLiteral(FUGUE_ENGINE_GGML);
    return !expectedFork.isEmpty() && engineFork == expectedFork && engineGgml == expectedGgml;
}

QString Description::linkedJobsOffReason(const QString &name) const {
    if (!jobRefs)
        return engineFork.isEmpty() ? QStringLiteral("%1's helper is older than this Fugue (it reports no engine build)").arg(name)
                                    : QStringLiteral("%1's helper cannot take a job's output as an input").arg(name);
    if (buildMatches())
        return {};
    if (engineFork != QStringLiteral(FUGUE_ENGINE_FORK))
        return QStringLiteral("%1's helper is engine build %2, this Fugue expects %3")
            .arg(name, engineFork.left(7), QStringLiteral(FUGUE_ENGINE_FORK).left(7));
    return QStringLiteral("%1's helper is built with ggml %2, this Fugue expects %3")
        .arg(name, engineGgml.left(7), QStringLiteral(FUGUE_ENGINE_GGML).left(7));
}

} // namespace fugue
