#pragma once

// How a download says where it is, in one place: the pod's and the host's scripts print `fugue-progress: <total> <done> <label>` once a
// second, and everything that shows a download (the RunPod log, the Run panel's model question) turns bytes into the same text:
//   Download ONNX CUDA add-on  412 / 1,200 MB  18 MB/s  about 45 s left
// Pure: no clock of its own, no I/O.

#include <QString>

#include <deque>
#include <optional>

namespace fugue {

// The speed over the last few seconds (a moving average, so one slow second does not swing the estimate).
class DownloadRate {
public:
    DownloadRate() = default;
    explicit DownloadRate(qint64 windowMs) : m_windowMs(windowMs) {}
    // `bytes` so far, at `nowMs` (any steady clock). Bytes going down is a new download: the average starts again.
    void add(qint64 nowMs, qint64 bytes);
    // Bytes per second over the window; 0 until two samples at different times exist.
    double bytesPerSecond() const;
    void reset() { m_samples.clear(); }

private:
    struct Sample {
        qint64 timeMs;
        qint64 bytes;
    };
    qint64 m_windowMs = 5000;
    std::deque<Sample> m_samples;
};

// `label  412 / 1,200 MB  18 MB/s  about 45 s left`. A zero or negative `total` is unknown (no "/ total", no ETA); a zero `bytesPerSecond`
// leaves out the speed and the ETA; an empty `label` leaves out the prefix.
QString formatDownloadProgress(const QString &label, qint64 done, qint64 total, double bytesPerSecond);

struct DownloadSample {
    qint64 total = 0; // 0: not known
    qint64 done = 0;
    QString label;
};
// One line of a script's output: `fugue-progress: <total> <done> <label>`. Nothing for any other line.
std::optional<DownloadSample> parseDownloadProgressLine(const QString &line);

} // namespace fugue
