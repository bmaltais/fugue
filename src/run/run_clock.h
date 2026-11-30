#pragma once

// The wall-clock time of a window's run (#792): shown by the run pill while it goes ("Running · 0:42") and kept after it ends
// ("Done in 1:23", "Failed after 0:31"), and by the App view on the result's line. It starts at `run.started`, so the time a run
// waited in the queue is not counted, and the nodes that overlap on several hosts do not add up: it is the time a person waited.
//
// A pure model: the time comes from a function (the tests give it a fake one). One per tab; the next run's start forgets the last.

#include <QCoreApplication>
#include <QDateTime>
#include <QString>
#include <functional>

namespace fugue {

class RunClock {
    Q_DECLARE_TR_FUNCTIONS(RunClock)

public:
    using Now = std::function<qint64()>; // milliseconds since the epoch
    RunClock() = default;
    explicit RunClock(Now now);

    // m:ss, and h:mm:ss from an hour on: the Queue area's clock (its rows and the pill say the same time). Never negative.
    static QString format(qint64 seconds);

    void start();
    // The run ended; the total stays until the next start. `status` is run.done's: "ok", "failed" or "cancelled".
    void stop(const QString &status);
    void clear();

    bool running() const { return m_started > 0 && m_ended < 0; }
    bool ended() const { return m_started > 0 && m_ended >= 0; }
    qint64 seconds() const; // so far while running, the total once ended, else 0
    QString time() const { return format(seconds()); }
    QString status() const { return m_status; }

    // The time with its words: "Running · 0:42" while it goes, then "Done in 1:23", "Failed after 0:31", "Cancelled after 0:31", and
    // "Waiting for you · 0:42" when it ended at a Pause or Choose Images (9.10). Empty when no run has begun.
    QString line(bool waitingForYou) const;

private:
    qint64 now() const { return m_now ? m_now() : QDateTime::currentMSecsSinceEpoch(); }
    Now m_now;
    qint64 m_started = -1;
    qint64 m_ended = -1;
    QString m_status;
};

} // namespace fugue
