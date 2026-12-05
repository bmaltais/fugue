#include "search/recent_nodes.h"

#include "engine/json.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>

namespace fugue {

QStringList RecentNodes::list() const {
    if (m_path.isEmpty())
        return m_memory;
    QStringList types;
    if (const Result<QJsonObject> read = readJsonObject(m_path))
        for (const QJsonValue &value : read->value("types").toArray())
            if (const QString id = value.toString(); !id.isEmpty() && !types.contains(id) && types.size() < limit)
                types << id;
    return types;
}

void RecentNodes::add(const QString &typeId) {
    if (typeId.isEmpty())
        return;
    QStringList types = list();
    types.removeAll(typeId);
    types.prepend(typeId);
    while (types.size() > limit)
        types.removeLast();
    if (m_path.isEmpty()) {
        m_memory = types;
        return;
    }
    QDir().mkpath(QFileInfo(m_path).path());
    writeJsonFile(m_path, QJsonObject{{"types", QJsonArray::fromStringList(types)}}); // a list that cannot be written is only forgotten
}

} // namespace fugue
