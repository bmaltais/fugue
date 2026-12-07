#include "settings/runpod_log_model.h"

#include <algorithm>

namespace fugue {

QHash<int, QByteArray> RunPodLogModel::roleNames() const {
    return {{TimeRole, "time"}, {SourceRole, "source"}, {TextRole, "text"}};
}

QVariant RunPodLogModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount())
        return {};
    const Line &line = m_lines[size_t(index.row())];
    switch (role) {
    case TimeRole:
        return line.time.toLocalTime().toString(QStringLiteral("HH:mm:ss"));
    case SourceRole:
        return line.source;
    case TextRole:
        return line.text;
    default:
        return {};
    }
}

void RunPodLogModel::add(const QDateTime &time, const QString &source, const QString &text) {
    m_liveTime = QDateTime();
    const auto at = std::upper_bound(m_lines.begin(), m_lines.end(), time, [](const QDateTime &t, const Line &line) { return t < line.time; });
    const int row = int(at - m_lines.begin());
    beginInsertRows({}, row, row);
    m_lines.insert(at, Line{time, source, text});
    endInsertRows();
    if (source != QLatin1String("fugue"))
        ++m_podCount;
    if (int(m_lines.size()) > kMaxLines) {
        const int extra = int(m_lines.size()) - kMaxLines;
        m_podCount -= int(std::count_if(m_lines.begin(), m_lines.begin() + extra, [](const Line &line) { return line.source != QLatin1String("fugue"); }));
        beginRemoveRows({}, 0, extra - 1);
        m_lines.erase(m_lines.begin(), m_lines.begin() + extra);
        endRemoveRows();
    }
    emit countChanged();
}

void RunPodLogModel::addLive(const QDateTime &time, const QString &text) {
    add(time, QStringLiteral("fugue"), text);
    m_liveTime = time;
}

void RunPodLogModel::updateLive(const QDateTime &time, const QString &text) {
    if (m_liveTime.isValid()) {
        for (auto at = m_lines.rbegin(); at != m_lines.rend(); ++at)
            if (at->time == m_liveTime && at->source == QLatin1String("fugue")) {
                at->text = text;
                const QModelIndex row = index(int(m_lines.rend() - at) - 1);
                emit dataChanged(row, row, {TextRole});
                return;
            }
    }
    addLive(time, text);
}

void RunPodLogModel::clear() {
    m_liveTime = QDateTime();
    if (m_lines.empty())
        return;
    beginResetModel();
    m_lines.clear();
    m_podCount = 0;
    endResetModel();
    emit countChanged();
}

QString RunPodLogModel::plainText() const {
    QString out;
    for (const Line &line : m_lines)
        out += line.time.toLocalTime().toString(QStringLiteral("HH:mm:ss")) + QLatin1Char(' ') + line.source + QLatin1Char(' ') + line.text + QLatin1Char('\n');
    return out;
}

} // namespace fugue
