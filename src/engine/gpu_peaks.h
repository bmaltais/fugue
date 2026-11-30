#pragma once

// The GPU memory helper jobs held at their peak, measured on real runs (#602): what a workflow's memory estimate shows
// beside itself as "last run" (engine/gpu_estimate.h).
//
// The helper reports `stats.peak_vram_mb` in a job's result (spec 7.2, helper/src/peak_memory.h); HelperProvider records it
// here per device and work, as it records speeds (engine/model_speed.h). The work is the job's capability, its model files
// (each by name and size: no hash is read), its size and its frames; the last figure of each is kept, in `gpu_peaks.json`
// of the state folder, which every Fugue process shares: a record reads the file again before it writes, and a lookup
// reads it only when it changed since (its size and time). A remote helper's jobs are not recorded: their figures belong
// to its own card. One instance a process (shared()) so the lock covers every reader and writer of the file in it.

#include <QDateTime>
#include <QJsonObject>
#include <QMutex>
#include <QSize>
#include <QString>
#include <QStringList>

#include <optional>

namespace fugue {

class GpuPeaks {
public:
    explicit GpuPeaks(QString path = defaultPath());
    static QString defaultPath();
    // The process's own, for defaultPath() as it is the first time it is asked.
    static GpuPeaks &shared();

    // What names one job's work: `capability` ("latent.sample"), the paths of its model files (the context's and the
    // LoRAs'; their order does not matter), its picture size (empty when the job has none: a text encode) and frames
    // (0 for a picture).
    static QString workKey(const QString &capability, const QStringList &files, QSize size, int frames);

    // Keeps `peakMb` as the last measured for `work` on `device`. At most kKept works a device: the oldest go.
    void record(const QString &device, const QString &work, qint64 peakMb);
    // The last measured; nothing when there is none.
    std::optional<qint64> peak(const QString &device, const QString &work) const;

    static constexpr int kKept = 200;

private:
    // The file's contents, read again only when it changed. Under m_mutex.
    const QJsonObject &read() const;

    QString m_path;
    mutable QMutex m_mutex;
    mutable QJsonObject m_read;
    mutable QDateTime m_readTime;
    mutable qint64 m_readSize = -1;
};

} // namespace fugue
