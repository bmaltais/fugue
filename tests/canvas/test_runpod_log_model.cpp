// The RunPod log view's lines (settings/runpod_log_model.h): a download's progress is one Fugue line that is rewritten in place until
// another line comes, then the next progress is a new line.

#include <QtTest>

#include "settings/runpod_log_model.h"

using fugue::RunPodLogModel;

class TestRunPodLogModel : public QObject {
    Q_OBJECT

    static QString text(const RunPodLogModel &model, int row) { return model.index(row, 0).data(RunPodLogModel::TextRole).toString(); }

private slots:
    void aLiveLineIsRewrittenInPlaceUntilAnotherLineComes() {
        RunPodLogModel model;
        const QDateTime t0 = QDateTime(QDate(2030, 1, 1), QTime(0, 0), QTimeZone::UTC);
        model.add(t0, "fugue", "Installing Fugue's helper");
        model.updateLive(t0.addSecs(1), "Download Fugue helper  1 / 630 MB");
        QCOMPARE(model.rowCount(), 2);
        model.updateLive(t0.addSecs(2), "Download Fugue helper  18 / 630 MB");
        model.updateLive(t0.addSecs(3), "Download Fugue helper  36 / 630 MB");
        QCOMPARE(model.rowCount(), 2); // still one line
        QCOMPARE(text(model, 1), QString("Download Fugue helper  36 / 630 MB"));
        QCOMPARE(model.index(1, 0).data(RunPodLogModel::TimeRole).toString(), QDateTime(t0.addSecs(1)).toLocalTime().toString("HH:mm:ss")); // it keeps its first time
        model.add(t0.addSecs(4), "fugue", "Installing the ONNX CUDA add-on");
        model.updateLive(t0.addSecs(5), "Download ONNX CUDA add-on  1 / 1,200 MB");
        QCOMPARE(model.rowCount(), 4); // the next download is a line of its own
        QCOMPARE(text(model, 1), QString("Download Fugue helper  36 / 630 MB"));
    }
    void aPodLineInBetweenDoesNotMoveTheLiveLine() {
        RunPodLogModel model;
        const QDateTime t0 = QDateTime(QDate(2030, 1, 1), QTime(0, 0), QTimeZone::UTC);
        model.addLive(t0, "Download x  1 / 2 MB");
        model.add(t0.addSecs(1), "container", "pod says hi"); // another source's line ends the live one too
        model.updateLive(t0.addSecs(2), "Download x  2 / 2 MB");
        QCOMPARE(model.rowCount(), 3);
        QCOMPARE(text(model, 2), QString("Download x  2 / 2 MB"));
    }
};

QTEST_GUILESS_MAIN(TestRunPodLogModel)
#include "test_runpod_log_model.moc"
