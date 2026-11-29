#include "settings/runpod_gpu_picker.h"

#include <algorithm>

namespace fugue {

namespace {
// RunPod's availability words, most first; an empty one (the catalog said nothing) sorts last.
int availabilityRank(const QString &availability) {
    static const QStringList order{QStringLiteral("HIGH"), QStringLiteral("MEDIUM"), QStringLiteral("LOW"), QStringLiteral("NONE")};
    const int at = int(order.indexOf(availability.toUpper()));
    return at < 0 ? int(order.size()) : at;
}

QString money(double usd) { return QStringLiteral("$") + QString::number(usd, 'f', 2); }
} // namespace

RunPodGpuPicker::RunPodGpuPicker(QObject *parent) : QAbstractListModel(parent) {}

void RunPodGpuPicker::open(const QList<RunPodGpu> &catalog, const QStringList &chosenIds) {
    beginResetModel();
    m_catalog = catalog;
    m_search.clear();
    m_minMemoryGb = 0;
    m_maxPrice = 0;
    m_sortKey = QStringLiteral("price");
    m_chosen.clear();
    for (const QString &id : chosenIds)
        if (!id.trimmed().isEmpty() && !m_chosen.contains(id.trimmed()))
            m_chosen << id.trimmed();
    m_rows.clear();
    endResetModel();
    rebuild();
    emit chosenChanged();
}

void RunPodGpuPicker::reload(const QList<RunPodGpu> &catalog) {
    m_catalog = catalog;
    rebuild();
    emit chosenChanged(); // a chosen GPU may now be known, or gone
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(int(m_rows.size()) - 1), {PlaceRole});
}

bool RunPodGpuPicker::matches(const RunPodGpu &gpu, const QString &search) {
    const QString needle = search.trimmed();
    return needle.isEmpty() || gpu.name.contains(needle, Qt::CaseInsensitive) || gpu.id.contains(needle, Qt::CaseInsensitive);
}

void RunPodGpuPicker::rebuild() {
    QList<int> rows;
    for (int i = 0; i < m_catalog.size(); ++i) {
        const RunPodGpu &gpu = m_catalog.at(i);
        if (!matches(gpu, m_search) || gpu.memoryGb < m_minMemoryGb || (m_maxPrice > 0 && (gpu.pricePerHour <= 0 || gpu.pricePerHour > m_maxPrice)))
            continue;
        rows << i;
    }
    const auto byName = [this](int a, int b) { return QString::localeAwareCompare(m_catalog.at(a).name, m_catalog.at(b).name) < 0; };
    std::stable_sort(rows.begin(), rows.end(), [&](int a, int b) {
        const RunPodGpu &x = m_catalog.at(a), &y = m_catalog.at(b);
        if (m_sortKey == QLatin1String("memory") && x.memoryGb != y.memoryGb)
            return x.memoryGb > y.memoryGb;
        if (m_sortKey == QLatin1String("name"))
            return byName(a, b);
        if (m_sortKey == QLatin1String("availability") && availabilityRank(x.availability) != availabilityRank(y.availability))
            return availabilityRank(x.availability) < availabilityRank(y.availability);
        // Price, and the tie-break of the others: a GPU with no price last, then the cheapest first.
        const bool xp = x.pricePerHour > 0, yp = y.pricePerHour > 0;
        if (xp != yp)
            return xp;
        if (x.pricePerHour != y.pricePerHour)
            return x.pricePerHour < y.pricePerHour;
        return byName(a, b);
    });
    beginResetModel();
    m_rows = rows;
    endResetModel();
    emit filterChanged();
}

void RunPodGpuPicker::placesChanged() {
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(int(m_rows.size()) - 1), {PlaceRole});
    emit chosenChanged();
}

int RunPodGpuPicker::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_rows.size()); }

QVariant RunPodGpuPicker::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const RunPodGpu &gpu = m_catalog.at(m_rows.at(index.row()));
    switch (role) {
    case IdRole: return gpu.id;
    case NameRole: return gpu.name;
    case MemoryRole: return gpu.memoryGb;
    case PriceRole: return gpu.pricePerHour;
    case PriceTextRole: return gpu.pricePerHour > 0 ? money(gpu.pricePerHour) : tr("No price");
    case AvailabilityRole: return gpu.availability;
    case PlaceRole: return int(m_chosen.indexOf(gpu.id)); // -1: not chosen
    default: return {};
    }
}

QHash<int, QByteArray> RunPodGpuPicker::roleNames() const {
    return {{IdRole, "gpuId"}, {NameRole, "name"}, {MemoryRole, "memoryGb"}, {PriceRole, "price"},
            {PriceTextRole, "priceText"}, {AvailabilityRole, "availability"}, {PlaceRole, "place"}};
}

void RunPodGpuPicker::setSearch(const QString &search) {
    if (search == m_search)
        return;
    m_search = search;
    rebuild();
}

void RunPodGpuPicker::setMinMemoryGb(int gb) {
    if (gb == m_minMemoryGb)
        return;
    m_minMemoryGb = std::max(0, gb);
    rebuild();
}

void RunPodGpuPicker::setMaxPrice(double usd) {
    if (usd == m_maxPrice)
        return;
    m_maxPrice = std::max(0.0, usd);
    rebuild();
}

void RunPodGpuPicker::setSortKey(const QString &key) {
    const QString known = key == QLatin1String("memory") || key == QLatin1String("name") || key == QLatin1String("availability") ? key : QStringLiteral("price");
    if (known == m_sortKey)
        return;
    m_sortKey = known;
    rebuild();
}

const RunPodGpu *RunPodGpuPicker::find(const QString &id) const {
    const auto found = std::find_if(m_catalog.cbegin(), m_catalog.cend(), [&](const RunPodGpu &gpu) { return gpu.id == id; });
    return found == m_catalog.cend() ? nullptr : &*found;
}

QVariantList RunPodGpuPicker::chosen() const {
    QVariantList list;
    for (const QString &id : m_chosen) {
        const RunPodGpu *gpu = find(id);
        list << QVariantMap{{"gpuId", id}, {"name", gpu ? gpu->name : id}, {"memoryGb", gpu ? gpu->memoryGb : 0},
                            {"priceText", gpu && gpu->pricePerHour > 0 ? money(gpu->pricePerHour) : tr("No price")}, {"known", gpu != nullptr}};
    }
    return list;
}

void RunPodGpuPicker::toggle(const QString &id) {
    if (m_chosen.contains(id))
        return remove(id);
    if (!find(id))
        return;
    m_chosen << id;
    placesChanged();
}

void RunPodGpuPicker::remove(const QString &id) {
    if (!m_chosen.removeOne(id))
        return;
    placesChanged();
}

void RunPodGpuPicker::move(int from, int to) {
    if (from < 0 || from >= m_chosen.size() || to < 0 || to >= m_chosen.size() || from == to)
        return;
    m_chosen.move(from, to);
    placesChanged();
}

bool RunPodGpuPicker::recommend(int minGb) {
    const int floor = minGb > 0 ? minGb : m_minMemoryGb > 0 ? m_minMemoryGb : 24;
    const QString id = defaultRunPodGpu(m_catalog, floor);
    const RunPodGpu *gpu = find(id);
    if (!gpu || gpu->memoryGb < floor)
        return false;
    m_chosen = {id};
    placesChanged();
    return true;
}

QString RunPodGpuPicker::summary(const QStringList &chosenIds, const QList<RunPodGpu> &catalog) {
    QStringList parts;
    double low = 0, high = 0;
    for (int i = 0; i < chosenIds.size(); ++i) {
        const auto found = std::find_if(catalog.cbegin(), catalog.cend(), [&](const RunPodGpu &gpu) { return gpu.id == chosenIds.at(i); });
        if (found == catalog.cend()) {
            parts << tr("%1. %2").arg(i + 1).arg(chosenIds.at(i));
            continue;
        }
        parts << tr("%1. %2 %3 GB").arg(i + 1).arg(found->name).arg(found->memoryGb);
        if (found->pricePerHour > 0) {
            low = low > 0 ? std::min(low, found->pricePerHour) : found->pricePerHour;
            high = std::max(high, found->pricePerHour);
        }
    }
    if (parts.isEmpty())
        return {};
    const QString line = parts.join(QStringLiteral(" · "));
    if (high <= 0)
        return line;
    return tr("%1 · %2 per hour").arg(line, low == high ? money(low) : money(low) + QStringLiteral("–") + money(high));
}

} // namespace fugue
