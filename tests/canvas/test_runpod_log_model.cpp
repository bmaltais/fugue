// The RunPod log view's lines (settings/runpod_log_model.h): a download's progress is one Fugue line that is rewritten in place until
// another line comes, then the next progress is a new line.

#include <QtTest>

#include "settings/runpod_log_model.h"

using fugue::RunPodLogModel;

class TestRunPodLogModel : public QObject {
    Q_OBJECT

    static QString text(const RunPodLogModel &model, int row) { return model.index(row, 0).data(RunPodLogModel::TextRole).toString(); }

private slots:
    void aLiveLineIsRewrittenInPlaceAndTheNextDownloadIsALineOfItsOwn() {
        RunPodLogModel model;
        const QDateTime t0 = QDateTime(QDate(2030, 1, 1), QTime(0, 0), QTimeZone::UTC);
        model.add(t0, "fugue", "Installing Fugue's helper");
        model.addLive(t0.addSecs(1), "Download Fugue helper  1 / 630 MB");
        QCOMPARE(model.rowCount(), 2);
        model.updateLive(t0.addSecs(1), "Download Fugue helper  18 / 630 MB");
        model.updateLive(t0.addSecs(1), "Download Fugue helper  36 / 630 MB");
        QCOMPARE(model.rowCount(), 2); // still one line
        QCOMPARE(text(model, 1), QString("Download Fugue helper  36 / 630 MB"));
        QCOMPARE(model.index(1, 0).data(RunPodLogModel::TimeRole).toString(), QDateTime(t0.addSecs(1)).toLocalTime().toString("HH:mm:ss")); // it keeps its first time
        model.add(t0.addSecs(4), "fugue", "Installing Fugue's helper on the pod");
        model.addLive(t0.addSecs(5), "Download Fugue helper  1 / 1,200 MB");
        QCOMPARE(model.rowCount(), 4); // the next download is a line of its own
        QCOMPARE(text(model, 1), QString("Download Fugue helper  36 / 630 MB"));
    }
    void podLinesStreamingInDuringADownloadDoNotSplitTheLiveLine() {
        // What RunPodModel does: the live line is the caller's (it passes the live line's own time), the pod's lines arrive meanwhile.
        RunPodLogModel model;
        const QDateTime t0 = QDateTime(QDate(2030, 1, 1), QTime(0, 0), QTimeZone::UTC);
        model.addLive(t0, "Download x  1 / 2 MB");
        model.add(t0.addSecs(1), "container", "pod says hi");
        model.add(t0.addSecs(2), "system", "pod starts");
        model.updateLive(t0, "Download x  2 / 2 MB");
        QCOMPARE(model.rowCount(), 3); // no second line
        QCOMPARE(text(model, 0), QString("Download x  2 / 2 MB"));
    }
    void aLogOpenedMidDownloadKeepsRewritingItsLine() {
        RunPodLogModel model; // openLog: the kept Fugue lines are added as they are, then the next update finds the last by its time
        const QDateTime t0 = QDateTime(QDate(2030, 1, 1), QTime(0, 0), QTimeZone::UTC);
        model.add(t0, "fugue", "Installing");
        model.add(t0.addSecs(1), "fugue", "Download x  5 / 9 MB");
        model.updateLive(t0.addSecs(1), "Download x  6 / 9 MB");
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(text(model, 1), QString("Download x  6 / 9 MB"));
    }
};

QTEST_GUILESS_MAIN(TestRunPodLogModel)
#include "test_runpod_log_model.moc"
