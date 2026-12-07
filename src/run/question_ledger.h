#pragma once

#include <QElapsedTimer>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QString>

#include <map>
#include <utility>

#include "engine/download_progress.h"

namespace fugue {

// The questions a run waits on, of every kind, oldest first per kind: the off-machine consent (#404), the budget (#403 part 4), the
// host downloads and the install of a host's ONNX CUDA add-on (#997, a payload of {text}, asked while the run goes on). Pure: no run thread, no CanvasRuns. It knows when a question is the one shown (the first of its kind), when a late
// copy of an answered one must be dropped, and when a run's questions end; what a question says is the owner's (the payload).
class QuestionLedger : public QObject {
    Q_OBJECT
public:
    enum class Kind { Remote, Budget, Download, Addon };
    struct Entry {
        Kind kind = Kind::Remote;
        QString run;
        QJsonValue payload;      // the services (remote, budget) or the plan (download)
        int revision = 0;        // of the question as shown, given back with the answer
        bool inProgress = false; // download only: answered yes, its downloads go on; the entry stays listed
        QJsonObject progress;    // download only: the last run.downloading event
        QString speedText;       // download only: "412 / 1,200 MB  18 MB/s  about 45 s left" (download_progress.h), "" outside a download
        QString rateFor;         // download only: stage and index the average is of
        DownloadRate rate;       // download only: the moving average speedText is made from
    };

    explicit QuestionLedger(QObject *parent = nullptr) : QObject(parent) { m_clock.start(); }

    // A question of the run. Asked again by a run that is listed: payload and revision change in place (a joined run said more, or the
    // run thread refused a yes given to an older one), and the change shows only when it is the first of its kind. A copy of a remote or
    // budget question already answered at this revision or a newer one is late and dropped (its answer would do nothing); a refused yes
    // is re-asked at a higher revision and shows. Downloads keep no such memory: their revisions restart with each Downloading, and a
    // yes re-runs the check, which may ask again at the same number.
    void offer(Kind kind, const QString &run, const QJsonValue &payload, int revision);
    // The first of a kind, the one shown, or null.
    const Entry *first(Kind kind) const;
    bool any() const { return !m_entries.isEmpty(); }
    // The answer of the first of a kind. A remote or budget one leaves the list and its revision is remembered until the run is done;
    // a download is removed (a no; a yes leaves it listed until its downloads start, noteDownloading, or the run ends).
    // Returns the entry as it was, or an empty one with no run.
    Entry takeFirst(Kind kind);
    // A run.downloading event of a run that has a download question: it is in progress, with this progress.
    void noteDownloading(const QString &run, const QJsonObject &event);
    // The run left the queue or began (run.queued, run.started): its download question is over.
    void leftWaiting(const QString &run);
    // The run is done (run.done): every question of it goes, and what was remembered of its answers.
    void finished(const QString &run);

signals:
    void changed(fugue::QuestionLedger::Kind kind);

private:
    bool isFirst(Kind kind, const QString &run) const;
    QElapsedTimer m_clock;  // started with the ledger: the download speed's time
    QList<Entry> m_entries; // oldest first; one per (kind, run)
    std::map<std::pair<Kind, QString>, int> m_answered;
};

} // namespace fugue
