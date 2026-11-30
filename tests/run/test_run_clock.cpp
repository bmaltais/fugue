// The run's wall-clock time (#792): the pill's "Running · 0:42" and the totals it keeps after the run ("Done in 1:23", "Failed after
// 0:31"), and the App view's result line. Seam: run/run_clock.h with a clock the test moves; no window, no run.

#include <QtTest>

#include "run/run_clock.h"

using fugue::RunClock;

class TestRunClock : public QObject {
    Q_OBJECT
    qint64 m_ms = 1'000'000;
    RunClock make() { return RunClock([this] { return m_ms; }); }
    void after(int seconds) { m_ms += qint64(seconds) * 1000; }

private slots:
    void init() { m_ms = 1'000'000; }

    void theFormatIsTheQueuesClock() {
        QCOMPARE(RunClock::format(0), "0:00");
        QCOMPARE(RunClock::format(42), "0:42");
        QCOMPARE(RunClock::format(83), "1:23");
        QCOMPARE(RunClock::format(3599), "59:59");
        QCOMPARE(RunClock::format(3600), "1:00:00");
        QCOMPARE(RunClock::format(3723), "1:02:03");
        QCOMPARE(RunClock::format(-5), "0:00");
    }

    void nothingBeforeTheFirstRun() {
        RunClock clock = make();
        QVERIFY(!clock.running() && !clock.ended());
        QCOMPARE(clock.line(false), QString());
    }

    void itTicksFromTheStart() {
        RunClock clock = make();
        clock.start();
        QCOMPARE(clock.line(false), "Running · 0:00");
        after(42);
        QCOMPARE(clock.time(), "0:42");
        QCOMPARE(clock.line(false), "Running · 0:42");
        m_ms += 900; // a part of a second is not counted yet
        QCOMPARE(clock.time(), "0:42");
    }

    void theTotalStaysAfterTheRunEnds() {
        RunClock clock = make();
        clock.start();
        after(83);
        clock.stop("ok");
        QVERIFY(clock.ended() && !clock.running());
        QCOMPARE(clock.line(false), "Done in 1:23");
        after(600); // later does not change it
        QCOMPARE(clock.line(false), "Done in 1:23");
    }

    void failedCancelledAndWaitingForYouSaySo() {
        RunClock clock = make();
        clock.start();
        after(31);
        clock.stop("failed");
        QCOMPARE(clock.line(false), "Failed after 0:31");
        clock.start();
        after(5);
        clock.stop("cancelled");
        QCOMPARE(clock.line(false), "Cancelled after 0:05");
        clock.start();
        after(42);
        clock.stop("ok");
        QCOMPARE(clock.line(true), "Waiting for you · 0:42");
    }

    void theNextRunStartsFromZero() {
        RunClock clock = make();
        clock.start();
        after(90);
        clock.stop("ok");
        after(30); // idle between runs, or waiting in the queue: not counted
        clock.start();
        QVERIFY(clock.running());
        QCOMPARE(clock.line(false), "Running · 0:00");
        after(3);
        QCOMPARE(clock.line(false), "Running · 0:03");
    }

    void anHourAndMoreHasHours() {
        RunClock clock = make();
        clock.start();
        after(3600 + 125);
        clock.stop("ok");
        QCOMPARE(clock.line(false), "Done in 1:02:05");
    }

    void aStopWithNoRunAndAClearChangeNothing() {
        RunClock clock = make();
        clock.stop("ok");
        QVERIFY(!clock.ended());
        clock.start();
        after(2);
        clock.stop("ok");
        clock.stop("failed"); // a second stop (the run's late event) does not change the total
        QCOMPARE(clock.line(false), "Done in 0:02");
        clock.clear();
        QCOMPARE(clock.line(false), QString());
    }
};

QTEST_GUILESS_MAIN(TestRunClock)
#include "test_run_clock.moc"
