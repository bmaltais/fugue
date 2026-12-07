// The one text every download is shown with (engine/download_progress.h): bytes, speed and time left, the moving average behind the speed,
// and the line the pod's and the host's scripts print. Pure: no clock, no network.

#include <QtTest>

#include "engine/download_progress.h"

using namespace fugue;

class TestDownloadProgress : public QObject {
    Q_OBJECT

private slots:
    void theIssuesExample() {
        QCOMPARE(formatDownloadProgress(QStringLiteral("Download ONNX CUDA add-on"), 412000000, 1200000000, 18000000),
                 QStringLiteral("Download ONNX CUDA add-on  412 / 1,200 MB  18 MB/s  about 44 s left"));
    }
    void theTimeLeftReadsInTheRightUnit() {
        QCOMPARE(formatDownloadProgress({}, 0, 100000000, 1000000), QStringLiteral("0 / 100 MB  1.0 MB/s  about 2 min left"));
        QCOMPARE(formatDownloadProgress({}, 0, 100000000, 10000000), QStringLiteral("0 / 100 MB  10 MB/s  about 10 s left"));
        QCOMPARE(formatDownloadProgress({}, 0, 7000000000, 1000000), QStringLiteral("0 / 7,000 MB  1.0 MB/s  about 1 h 57 min left"));
        QCOMPARE(formatDownloadProgress({}, 50000000, 100000000, 500000), QStringLiteral("50 / 100 MB  500 KB/s  about 2 min left"));
    }
    void anUnknownTotalHasNoEta() {
        QCOMPARE(formatDownloadProgress(QStringLiteral("Download x"), 412000000, 0, 18000000), QStringLiteral("Download x  412 MB  18 MB/s"));
    }
    void aZeroRateHasNoSpeedAndNoEta() {
        QCOMPARE(formatDownloadProgress(QStringLiteral("Download x"), 412000000, 1200000000, 0), QStringLiteral("Download x  412 / 1,200 MB"));
        QCOMPARE(formatDownloadProgress({}, 0, 0, 0), QStringLiteral("0 KB"));
    }
    void aFinishedOrOvershotDownloadIsNotNegative() {
        QCOMPARE(formatDownloadProgress({}, 1300000000, 1200000000, 18000000), QStringLiteral("1,200 / 1,200 MB  18 MB/s"));
    }
    void aSmallFileIsInKilobytes() {
        QCOMPARE(formatDownloadProgress({}, 120000, 500000, 100000), QStringLiteral("120 / 500 KB  100 KB/s  about 4 s left"));
    }

    void theRateIsAnAverageOverTheLastSeconds() {
        DownloadRate rate(5000);
        QCOMPARE(rate.bytesPerSecond(), 0.0); // nothing yet
        rate.add(0, 0);
        QCOMPARE(rate.bytesPerSecond(), 0.0); // one sample
        for (int s = 1; s <= 10; ++s)
            rate.add(s * 1000, qint64(s) * 10000000);
        QCOMPARE(rate.bytesPerSecond(), 10000000.0);
        rate.add(11000, 10 * 10000000 + 0); // a stalled second does not zero it...
        QVERIFY(rate.bytesPerSecond() < 10000000.0 && rate.bytesPerSecond() > 7000000.0);
        for (int s = 12; s <= 16; ++s)
            rate.add(s * 1000, 10 * 10000000); // ...but a long stall does, once the window has moved on
        QCOMPARE(rate.bytesPerSecond(), 0.0);
    }
    void aNewDownloadStartsTheAverageAgain() {
        DownloadRate rate;
        rate.add(0, 0);
        rate.add(1000, 20000000);
        QCOMPARE(rate.bytesPerSecond(), 20000000.0);
        rate.add(2000, 1000); // bytes went down: another file
        QCOMPARE(rate.bytesPerSecond(), 0.0);
        rate.add(3000, 5001000);
        QCOMPARE(rate.bytesPerSecond(), 5000000.0);
    }

    void theScriptsLineIsParsed() {
        const auto sample = parseDownloadProgressLine(QStringLiteral("fugue-progress: 1200000000 412000000 Download ONNX CUDA add-on"));
        QVERIFY(sample);
        QCOMPARE(sample->total, qint64(1200000000));
        QCOMPARE(sample->done, qint64(412000000));
        QCOMPARE(sample->label, QStringLiteral("Download ONNX CUDA add-on"));
        QVERIFY(parseDownloadProgressLine(QStringLiteral("fugue-progress: 0 5"))->label.isEmpty());
    }
    void anythingElseIsNotAProgressLine() {
        QVERIFY(!parseDownloadProgressLine(QStringLiteral("downloading the ONNX CUDA add-on")));
        QVERIFY(!parseDownloadProgressLine(QStringLiteral("fugue-progress: x y z")));
        QVERIFY(!parseDownloadProgressLine(QStringLiteral("fugue-progress: 5")));
        QVERIFY(!parseDownloadProgressLine(QStringLiteral("fugue-progress: -1 5 a")));
    }
};

QTEST_GUILESS_MAIN(TestDownloadProgress)
#include "test_download_progress.moc"
