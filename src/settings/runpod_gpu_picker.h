#pragma once

// The RunPod GPU picker (spec 8.12; docs/ui-ergonomics.md 2026-11-29): RunPod's catalog as a table to search, filter and sort, and the
// GPUs chosen from it as an ordered list, the first tried first. The table is this model's rows (the catalog rows that pass the search
// and the filters, in the chosen sort); the choice is `chosen`. The window's picker dialog (RunPodGpuPicker.qml) only shows it, and
// writes `chosenIds` to the instance's `gpus` on OK, one settings write.
//
// Search: a case-insensitive substring of the GPU's display name or its id ("a6" finds the RTX A6000, "4090" the RTX 4090). It
// combines with the VRAM floor and the price ceiling. A chosen id the catalog no longer lists stays in the choice, by its id and with
// no price, so the Start question refuses it (spec: nothing starts without a price) rather than the picker dropping it silently.

#include <QAbstractListModel>
#include <QStringList>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>

#include "engine/runpod.h"

namespace fugue {

class RunPodGpuPicker : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made by RunPodModel")
    Q_PROPERTY(QString search READ search WRITE setSearch NOTIFY filterChanged)
    Q_PROPERTY(int minMemoryGb READ minMemoryGb WRITE setMinMemoryGb NOTIFY filterChanged) // 0: any
    Q_PROPERTY(double maxPrice READ maxPrice WRITE setMaxPrice NOTIFY filterChanged)       // per hour; 0: any
    Q_PROPERTY(QString sortKey READ sortKey WRITE setSortKey NOTIFY filterChanged)         // "price" (cheapest first), "memory" (most first), "name"
    Q_PROPERTY(int count READ count NOTIFY filterChanged)  // the rows shown
    Q_PROPERTY(int total READ total NOTIFY filterChanged)  // the catalog's rows
    Q_PROPERTY(QVariantList chosen READ chosen NOTIFY chosenChanged)    // [{id, name, memoryGb, priceText, known}] in order
    Q_PROPERTY(QStringList chosenIds READ chosenIds NOTIFY chosenChanged)

public:
    enum Role { IdRole = Qt::UserRole + 1, NameRole, MemoryRole, PriceRole, PriceTextRole, AvailabilityRole, PlaceRole };
    explicit RunPodGpuPicker(QObject *parent = nullptr);

    // A new catalog and the choice as the settings hold it; the filters go back to none and the sort to price.
    void open(const QList<RunPodGpu> &catalog, const QStringList &chosenIds);

    // A new catalog (the refresh): the choice, the search, the filters and the sort stay as they are.
    void reload(const QList<RunPodGpu> &catalog);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString search() const { return m_search; }
    void setSearch(const QString &search);
    int minMemoryGb() const { return m_minMemoryGb; }
    void setMinMemoryGb(int gb);
    double maxPrice() const { return m_maxPrice; }
    void setMaxPrice(double usd);
    QString sortKey() const { return m_sortKey; }
    void setSortKey(const QString &key);
    int count() const { return int(m_rows.size()); }
    int total() const { return int(m_catalog.size()); }
    QVariantList chosen() const;
    QStringList chosenIds() const { return m_chosen; }

    // Whether `gpu` passes the search text (exposed for the tests of the matching rule).
    static bool matches(const RunPodGpu &gpu, const QString &search);

    // Adds the GPU at the end of the choice, or takes it out.
    Q_INVOKABLE void toggle(const QString &id);
    Q_INVOKABLE void remove(const QString &id);
    // Moves the chosen GPU at `from` to `to` (both places in the choice).
    Q_INVOKABLE void move(int from, int to);
    // The choice becomes the one GPU a new instance gets: the cheapest priced, available GPU with at least `minGb` (the VRAM filter, else
    // 24). Says whether one was found.
    Q_INVOKABLE bool recommend(int minGb = 0);
    // The settings' row line: "1. RTX 4090 24 GB · 2. A100 80 GB · $0.69–$1.64 per hour" (empty with none chosen).
    static QString summary(const QStringList &chosenIds, const QList<RunPodGpu> &catalog);

signals:
    void filterChanged();
    void chosenChanged();

private:
    void rebuild();
    void placesChanged(); // the choice changed: the rows' places and `chosen`
    const RunPodGpu *find(const QString &id) const;

    QList<RunPodGpu> m_catalog;
    QList<int> m_rows; // indexes into m_catalog, as shown
    QStringList m_chosen;
    QString m_search;
    int m_minMemoryGb = 0;
    double m_maxPrice = 0;
    QString m_sortKey = QStringLiteral("price");
};

} // namespace fugue
