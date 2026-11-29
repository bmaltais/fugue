#pragma once

// The RunPod data center picker (spec 8.12): RunPod's data centers as a list to search, one of them chosen (or "Any data center",
// which sends no dataCenterIds). Each row has the id, the name and region, whether it holds network volumes, and a short stock hint for the
// GPUs the person chose (RunPod's `gpuAvailability` of that data center). The window's dialog (DataCenterPickerDialog.qml) only shows it.
//
// Two modes. For a pod: "Any" first, then every data center, the ones with stock of the chosen GPUs first. For a network volume
// (`volumeOnly`: one is set, or one is being made): no "Any", and only the data centers that hold network volumes. A stored id the
// catalog does not list stays in the list as the first row with a warning, never dropped.

#include <QAbstractListModel>
#include <QStringList>
#include <QtQmlIntegration/qqmlintegration.h>

#include "engine/runpod.h"

namespace fugue {

class RunPodDataCenterPicker : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made by RunPodModel")
    Q_PROPERTY(QString search READ search WRITE setSearch NOTIFY filterChanged)
    Q_PROPERTY(bool volumeOnly READ volumeOnly NOTIFY filterChanged)
    Q_PROPERTY(int count READ count NOTIFY filterChanged) // the rows shown
    Q_PROPERTY(int total READ total NOTIFY filterChanged) // the data centers that can be chosen in this mode, searched or not
    Q_PROPERTY(QString selected READ selected NOTIFY selectedChanged)
    Q_PROPERTY(bool anyAllowed READ anyAllowed NOTIFY filterChanged)

public:
    enum Role { IdRole = Qt::UserRole + 1, NameRole, RegionRole, StockTextRole, StockLevelRole, WarningRole, VolumesRole, SelectedRole };
    explicit RunPodDataCenterPicker(QObject *parent = nullptr);

    // `catalog` the data centers, `gpuIds` the chosen GPUs (names from `gpus`), `current` the stored id ("" is Any).
    void open(const QList<RunPodDataCenter> &catalog, const QList<RunPodGpu> &gpus, const QStringList &gpuIds, const QString &current, bool volumeOnly);
    // The hint of one data center for the chosen GPUs; level is "ok" (all in stock), "partial", "none" or "unknown" (stock not asked, or no GPU chosen).
    static QString stockHint(const RunPodDataCenter &dc, const QList<RunPodGpu> &gpus, const QStringList &gpuIds, QString *level = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString search() const { return m_search; }
    void setSearch(const QString &search);
    bool volumeOnly() const { return m_volumeOnly; }
    bool anyAllowed() const { return !m_volumeOnly; }
    int count() const { return int(m_rows.size()); }
    int total() const;
    QString selected() const { return m_selected; }
    // Chooses the row with this id ("" is Any, refused in volume mode); false when there is no such row.
    Q_INVOKABLE bool select(const QString &id);

signals:
    void filterChanged();
    void selectedChanged();

private:
    struct Row {
        QString id, name, region, stock, level, warning;
        bool volumes = false;
    };
    void rebuild();

    QList<Row> m_all;
    QList<Row> m_rows;
    QString m_search;
    QString m_selected;
    bool m_volumeOnly = false;
};

} // namespace fugue
