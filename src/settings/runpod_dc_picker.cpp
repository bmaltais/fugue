#include "settings/runpod_dc_picker.h"

#include <algorithm>

namespace fugue {

namespace {
QString levelWord(const QString &availability) {
    if (availability == QLatin1String("HIGH"))
        return QObject::tr("high");
    if (availability == QLatin1String("MEDIUM"))
        return QObject::tr("medium");
    if (availability == QLatin1String("LOW"))
        return QObject::tr("low");
    return QObject::tr("none");
}
} // namespace

RunPodDataCenterPicker::RunPodDataCenterPicker(QObject *parent) : QAbstractListModel(parent) {}

QString RunPodDataCenterPicker::stockHint(const RunPodDataCenter &dc, const QList<RunPodGpu> &gpus, const QStringList &gpuIds, QString *level) {
    const auto set = [&](const char *value) {
        if (level)
            *level = QLatin1String(value);
    };
    if (!dc.hasStock) {
        set("unknown");
        return {};
    }
    if (gpuIds.isEmpty()) {
        set("unknown");
        return tr("%n GPU types offered", "", int(dc.gpus.size()));
    }
    int inStock = 0;
    QStringList parts;
    for (const QString &id : gpuIds) {
        const QString stock = dc.stockOf(id);
        if (stock != QLatin1String("NONE"))
            ++inStock;
        const auto found = std::find_if(gpus.cbegin(), gpus.cend(), [&](const RunPodGpu &gpu) { return gpu.id == id; });
        parts << tr("%1 %2").arg(found == gpus.cend() ? id : found->name, levelWord(stock));
    }
    set(inStock == gpuIds.size() ? "ok" : inStock == 0 ? "none" : "partial");
    if (gpuIds.size() <= 3)
        return parts.join(QStringLiteral(" · "));
    return inStock == gpuIds.size() ? tr("All %1 of your GPUs in stock").arg(gpuIds.size())
           : inStock == 0           ? tr("None of your GPUs in stock")
                                    : tr("%1 of your %2 GPUs in stock").arg(inStock).arg(gpuIds.size());
}

void RunPodDataCenterPicker::open(const QList<RunPodDataCenter> &catalog, const QList<RunPodGpu> &gpus, const QStringList &gpuIds, const QString &current, bool volumeOnly) {
    m_volumeOnly = volumeOnly;
    m_search.clear();
    m_selected = current.trimmed();
    if (const RunPodDataCenter *listed = findDataCenter(catalog, m_selected))
        m_selected = listed->id; // "eu-ro-1" is EU-RO-1
    QList<Row> rows;
    struct Ranked {
        int inStock;
        Row row;
    };
    QList<Ranked> ranked;
    for (const RunPodDataCenter &dc : catalog) {
        if (volumeOnly && !dc.supportsVolumes())
            continue;
        Row row;
        row.id = dc.id;
        row.name = dc.name.compare(dc.id, Qt::CaseInsensitive) == 0 ? QString() : dc.name; // RunPod's live list names each one by its id: shown once
        row.region = dc.regionText();
        row.volumes = dc.supportsVolumes();
        row.stock = stockHint(dc, gpus, gpuIds, &row.level);
        int inStock = 0;
        for (const QString &id : gpuIds)
            inStock += dc.hasStock && dc.stockOf(id) != QLatin1String("NONE");
        ranked.append({inStock, row});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked &a, const Ranked &b) { return a.inStock > b.inStock; });
    if (!volumeOnly)
        rows.append({QString(), tr("Any data center"), QString(), tr("RunPod places the pod where a chosen GPU is free"), QStringLiteral("unknown"), QString(), false});
    if (!m_selected.isEmpty() && !findDataCenter(catalog, m_selected)) {
        Row row;
        row.id = m_selected; // its name is its id, shown once
        row.level = QStringLiteral("unknown");
        row.warning = tr("RunPod does not list this data center now; it is kept as it is");
        rows.prepend(row);
    }
    for (const Ranked &entry : ranked)
        rows.append(entry.row);
    beginResetModel();
    m_all = rows;
    m_rows.clear();
    endResetModel();
    rebuild();
    emit selectedChanged();
}

void RunPodDataCenterPicker::rebuild() {
    const QString needle = m_search.trimmed();
    QList<Row> rows;
    for (const Row &row : m_all)
        if (needle.isEmpty() || row.id.contains(needle, Qt::CaseInsensitive) || row.name.contains(needle, Qt::CaseInsensitive) || row.region.contains(needle, Qt::CaseInsensitive))
            rows << row;
    beginResetModel();
    m_rows = rows;
    endResetModel();
    emit filterChanged();
}

int RunPodDataCenterPicker::total() const { return int(m_all.size()) - (m_volumeOnly ? 0 : 1); }

int RunPodDataCenterPicker::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_rows.size()); }

QVariant RunPodDataCenterPicker::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const Row &row = m_rows.at(index.row());
    switch (role) {
    case IdRole: return row.id;
    case NameRole: return row.name;
    case RegionRole: return row.region;
    case StockTextRole: return row.stock;
    case StockLevelRole: return row.level;
    case WarningRole: return row.warning;
    case VolumesRole: return row.volumes;
    case SelectedRole: return row.id == m_selected;
    default: return {};
    }
}

QHash<int, QByteArray> RunPodDataCenterPicker::roleNames() const {
    return {{IdRole, "dcId"}, {NameRole, "name"}, {RegionRole, "region"}, {StockTextRole, "stock"},
            {StockLevelRole, "level"}, {WarningRole, "warning"}, {VolumesRole, "volumes"}, {SelectedRole, "selected"}};
}

void RunPodDataCenterPicker::setSearch(const QString &search) {
    if (search == m_search)
        return;
    m_search = search;
    rebuild();
}

bool RunPodDataCenterPicker::select(const QString &id) {
    const auto found = std::find_if(m_all.cbegin(), m_all.cend(), [&](const Row &row) { return row.id == id; });
    if (found == m_all.cend())
        return false;
    m_selected = id;
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(int(m_rows.size()) - 1), {SelectedRole});
    emit selectedChanged();
    return true;
}

} // namespace fugue
