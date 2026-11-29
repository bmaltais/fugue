#include "engine/remote_data.h"

#include <QHash>
#include <QJsonArray>

namespace fugue {

namespace {

template <typename Change> Value mapData(const Value &value, const Change &change) {
    if (value.isList()) {
        QList<Value> items;
        for (const Value &item : value.items())
            items.append(mapData(item, change));
        return Value::list(items);
    }
    if (!value.isData())
        return value;
    return Value(QJsonValue(change(value.json().toObject())));
}

} // namespace

bool isRemoteData(const QJsonObject &handle) {
    return handle.contains(QStringLiteral("data")) && handle.value(QStringLiteral("remote")).isObject() && !handle.contains(QStringLiteral("path"));
}

bool isRemoteData(const Value &value) { return value.isData() && isRemoteData(value.json().toObject()); }

bool isJobOutput(const QJsonObject &handle) {
    return isRemoteData(handle) && !handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("job")).toString().isEmpty();
}

QJsonObject jobOutputFile(const QString &instance, const QString &job, const QString &output) {
    return QJsonObject{{"remote", QJsonObject{{"instance", instance}, {"job", job}, {"output", output}}}, {"format", output}};
}

QJsonObject jobFileOf(const Value &data) {
    const QJsonObject handle = data.json().toObject();
    if (isJobOutput(handle)) {
        const QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
        return QJsonObject{{"job", remote.value(QStringLiteral("job")).toString()}, {"output", remote.value(QStringLiteral("output")).toString()}};
    }
    if (isRemoteData(handle))
        return QJsonObject{{"blob", handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("blob")).toString()}};
    return QJsonObject{{"path", handle.value(QStringLiteral("path")).toString()}};
}

Result<QJsonObject> dataFromResult(const JobResult &result, const QString &output, const QString &type, const QJsonObject &meta) {
    const QJsonObject file = result.outputs.value(output).toObject();
    QJsonObject handle{{"data", type}};
    if (const QJsonObject remote = file.value(QStringLiteral("remote")).toObject(); !remote.value(QStringLiteral("blob")).toString().isEmpty()) {
        handle.insert(QStringLiteral("remote"), remote);
        handle.insert(QStringLiteral("hash"), QStringLiteral("sha256:") + remote.value(QStringLiteral("blob")).toString());
    } else if (const QJsonObject remote = file.value(QStringLiteral("remote")).toObject(); !remote.value(QStringLiteral("job")).toString().isEmpty()) {
        handle.insert(QStringLiteral("remote"), remote); // a file that a job queued on the host will make: no hash yet (linked jobs)
    } else if (const QString path = file.value(QStringLiteral("path")).toString(); !path.isEmpty()) {
        handle.insert(QStringLiteral("path"), path);
    } else {
        return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without a %1.").arg(output));
    }
    if (!meta.isEmpty())
        handle.insert(QStringLiteral("meta"), meta);
    return handle;
}

void remoteHandles(const Value &value, QList<QJsonObject> &out) {
    if (value.isList()) {
        for (const Value &item : value.items())
            remoteHandles(item, out);
        return;
    }
    if (isRemoteData(value))
        out.append(value.json().toObject());
}

Value stampedRemote(const Value &value, const QString &engine) {
    return mapData(value, [&engine](QJsonObject handle) {
        if (!isRemoteData(handle))
            return handle;
        QJsonObject remote = handle.value(QStringLiteral("remote")).toObject();
        if (!remote.contains(QStringLiteral("engine")))
            remote.insert(QStringLiteral("engine"), engine);
        handle.insert(QStringLiteral("remote"), remote);
        return handle;
    });
}

Value localized(const Value &value, const QHash<QString, QString> &files) {
    return mapData(value, [&files](QJsonObject handle) {
        if (!isRemoteData(handle))
            return handle;
        const QString blob = handle.value(QStringLiteral("remote")).toObject().value(QStringLiteral("blob")).toString();
        if (!files.contains(blob))
            return handle;
        handle.remove(QStringLiteral("remote"));
        handle.insert(QStringLiteral("path"), files.value(blob));
        return handle;
    });
}

} // namespace fugue
