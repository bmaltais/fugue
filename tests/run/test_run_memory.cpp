// What the run toolbar says of a workflow's GPU memory estimate (#602): CanvasRuns::gpuMemoryView turns the check's estimate
// (engine/gpu_estimate.h gpuEstimateJson) into the readout's text, tone and tooltip, and the stage a press shows.
//
// Seam: CanvasRuns::gpuMemoryView, a pure function; no window.

#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>

#include "run/canvas_runs.h"

using fugue::CanvasRuns;

namespace {

QJsonObject place(const QString &fit, qint64 peakMb, qint64 needMb = 11000, const QString &kind = "local", const QString &label = "This computer") {
    return {{"place", kind == "local" ? QString() : label}, {"label", label}, {"kind", kind}, {"gpu", "NVIDIA GeForce RTX 3090"},
            {"total_mb", 24576}, {"free_mb", 20769}, {"peak_mb", peakMb}, {"need_mb", needMb}, {"peak_node", "g1/decode"}, {"fit", fit},
            {"stages", QJsonArray{QJsonObject{{"node", "g1/decode"}}}}};
}

QJsonObject estimate(const QList<QJsonObject> &places) {
    QJsonArray list;
    for (const QJsonObject &p : places)
        list.append(p);
    return {{"places", list}};
}

} // namespace

class TestRunMemory : public QObject {
    Q_OBJECT

private slots:
    void nothingOnAGpuShowsNothing() { QVERIFY(CanvasRuns::gpuMemoryView({}).isEmpty()); }

    void aRunThatFitsSaysHowMuchOfTheCard() {
        const QVariantMap view = CanvasRuns::gpuMemoryView(estimate({place("fits", 18910)}), [](const QString &) { return QString("VAE Decode"); });
        QCOMPARE(view.value("text").toString(), QString("18 / 24 GB"));
        QCOMPARE(view.value("tone").toString(), QString());
        QCOMPARE(view.value("node").toString(), QString("g1/decode"));
        const QString tip = view.value("tip").toString();
        QVERIFY2(tip.contains("about 18 GB of 24 GB at its peak, in VAE Decode") && tip.contains("20 GB is free: it fits"), qPrintable(tip));
    }

    void aRunThatDoesNotFitWarnsAndNamesTheStage() {
        QJsonObject over = place("offloads", 50562, 24359);
        over.insert("need_node", "g1/sample");
        QVariantMap view = CanvasRuns::gpuMemoryView(estimate({over}));
        QCOMPARE(view.value("tone").toString(), QString("error"));
        QCOMPARE(view.value("node").toString(), QString("g1/sample"));
        QVERIFY(view.value("tip").toString().contains("g1/sample needs"));
        QVERIFY2(view.value("tip").toString().contains("needs 24 GB by itself"), qPrintable(view.value("tip").toString()));
        view = CanvasRuns::gpuMemoryView(estimate({place("tight", 21000)}));
        QCOMPARE(view.value("tone").toString(), QString("warn"));
        QCOMPARE(view.value("text").toString(), QString("21 / 24 GB"));
    }

    // #603: the same toolbar's time readout, a pure function of the check's estimate and the seconds of the run gone by.
    void theTimeIsAboutWhatTheRunsBeforeTook() {
        QVERIFY(CanvasRuns::runTimeView({}).isEmpty()); // no history: no readout
        const QJsonObject time{{"seconds", 41.0}, {"nodes", 3}, {"known", 3}, {"at_least", false}};
        QCOMPARE(CanvasRuns::runTimeView(time).value("text").toString(), QString("about 40 s"));
        QJsonObject partial = time;
        partial.insert("known", 2);
        partial.insert("at_least", true);
        QCOMPARE(CanvasRuns::runTimeView(partial).value("text").toString(), QString("at least 40 s"));
        partial.insert("seconds", 0.2);
        QCOMPARE(CanvasRuns::runTimeView(partial).value("text").toString(), QString("at least 1 s")); // never "at least under 1 s"
        partial.insert("seconds", 41.0);
        QVERIFY(CanvasRuns::runTimeView(partial).value("tip").toString().contains("2 of 3 nodes"));
    }

    void aCachedRunTakesNoTime() {
        const QJsonObject time{{"seconds", 0.0}, {"nodes", 0}, {"known", 0}, {"at_least", false}};
        QCOMPARE(CanvasRuns::runTimeView(time).value("text").toString(), QString("Cached"));
        QVERIFY(CanvasRuns::runTimeView(time, 3).isEmpty()); // a run that goes has nothing to count down
    }

    void whileItRunsTheTimeLeftCountsDown() {
        const QJsonObject time{{"seconds", 41.0}, {"nodes", 3}, {"known", 3}, {"at_least", false}};
        QCOMPARE(CanvasRuns::runTimeView(time, 0).value("text").toString(), QString("40 s left"));
        QCOMPARE(CanvasRuns::runTimeView(time, 21).value("text").toString(), QString("20 s left"));
        QCOMPARE(CanvasRuns::runTimeView(time, 60).value("text").toString(), QString("almost done"));
        QJsonObject partial = time;
        partial.insert("at_least", true);
        QVERIFY(CanvasRuns::runTimeView(partial, 5).isEmpty()); // a partial estimate is not a time left
    }

    void theWorstPlaceIsShownAndEveryPlaceIsInTheTip() {
        QJsonObject host = place("offloads", 9000, 9000, "host", "gx10");
        host.insert("total_mb", 8192);
        const QVariantMap view = CanvasRuns::gpuMemoryView(estimate({place("fits", 6000), host}));
        QCOMPARE(view.value("text").toString(), QString("gx10 · 8.8 / 8.0 GB")); // one decimal under 10 GB
        QCOMPARE(view.value("tip").toString().split('\n').size(), 2);
    }
};

QTEST_GUILESS_MAIN(TestRunMemory)
#include "test_run_memory.moc"
