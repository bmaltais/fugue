// The questions a run waits on (QuestionLedger): re-asks, late copies, one run asking in two kinds, and a download that outlives its yes.
//
// Seam: the ledger alone, with the calls CanvasRuns makes from the run thread's signals and the person's answers.

#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

#include "run/question_ledger.h"

using namespace fugue;
using Kind = QuestionLedger::Kind;

class TestQuestionLedger : public QObject {
    Q_OBJECT
private slots:
    void reAskUpdatesInPlaceAndShowsOnlyWhenFirst() {
        QuestionLedger ledger;
        QSignalSpy spy(&ledger, &QuestionLedger::changed);
        ledger.offer(Kind::Remote, "a", QJsonArray{"x"}, 1);
        QCOMPARE(spy.size(), 1);
        ledger.offer(Kind::Remote, "b", QJsonArray{"y"}, 1);
        QCOMPARE(spy.size(), 1); // second in line: nothing shown changes
        ledger.offer(Kind::Remote, "b", QJsonArray{"y", "z"}, 2);
        QCOMPARE(spy.size(), 1);
        ledger.offer(Kind::Remote, "a", QJsonArray{"x", "w"}, 2);
        QCOMPARE(spy.size(), 2);
        QCOMPARE(ledger.first(Kind::Remote)->payload.toArray().size(), 2);
        QCOMPARE(ledger.first(Kind::Remote)->revision, 2);
        QCOMPARE(ledger.takeFirst(Kind::Remote).run, QString("a"));
        QCOMPARE(ledger.first(Kind::Remote)->run, QString("b"));
        QCOMPARE(ledger.first(Kind::Remote)->revision, 2);
    }

    void lateCopyIsDroppedAndAHigherRevisionShows() {
        QuestionLedger ledger;
        ledger.offer(Kind::Budget, "a", QJsonArray{}, 3);
        ledger.takeFirst(Kind::Budget);
        ledger.offer(Kind::Budget, "a", QJsonArray{}, 3);
        ledger.offer(Kind::Budget, "a", QJsonArray{}, 2);
        QVERIFY(ledger.first(Kind::Budget) == nullptr);
        ledger.offer(Kind::Budget, "a", QJsonArray{}, 4); // a refused yes, asked again
        QVERIFY(ledger.first(Kind::Budget) != nullptr);
    }

    void dedupeIsPerKindAndRun() {
        QuestionLedger ledger;
        ledger.offer(Kind::Remote, "a", QJsonArray{}, 1);
        ledger.takeFirst(Kind::Remote);
        ledger.offer(Kind::Budget, "a", QJsonArray{}, 1); // remote revisions restart at 1: not a late copy
        QVERIFY(ledger.first(Kind::Budget) != nullptr);
        ledger.offer(Kind::Remote, "b", QJsonArray{}, 1); // another run
        QVERIFY(ledger.first(Kind::Remote) != nullptr);
        QVERIFY(ledger.any());
    }

    void doneForgetsAnswersSoARerunAsksAgain() {
        QuestionLedger ledger;
        ledger.offer(Kind::Remote, "a", QJsonArray{}, 1);
        ledger.takeFirst(Kind::Remote);
        ledger.finished("a");
        ledger.offer(Kind::Remote, "a", QJsonArray{}, 1);
        QVERIFY(ledger.first(Kind::Remote) != nullptr);
    }

    void theAddonOfferCanBeAskedAgainAtOnceAfterAnAnswer() { // a yes whose install failed offers itself again
        QuestionLedger ledger;
        ledger.offer(Kind::Addon, "a", QJsonObject{{"text", "Install?"}}, 1);
        QCOMPARE(ledger.takeFirst(Kind::Addon).run, QString("a"));
        ledger.offer(Kind::Addon, "a", QJsonObject{{"text", "Install?"}}, 1); // same revision: not a late copy
        QVERIFY(ledger.first(Kind::Addon));
        ledger.finished("a");
        QVERIFY(!ledger.first(Kind::Addon)); // the run's end takes it away
    }

    void downloadStaysListedAfterYesAndAsksAgainAtTheSameRevision() {
        QuestionLedger ledger;
        QSignalSpy spy(&ledger, &QuestionLedger::changed);
        ledger.offer(Kind::Download, "a", QJsonObject{{"downloadable", true}}, 1);
        QVERIFY(!ledger.first(Kind::Download)->inProgress);
        // A yes removes nothing; the downloads start.
        ledger.noteDownloading("a", QJsonObject{{"event", "run.downloading"}, {"received", 5}});
        QVERIFY(ledger.first(Kind::Download)->inProgress);
        QCOMPARE(ledger.first(Kind::Download)->progress.value("received").toInt(), 5);
        ledger.noteDownloading("a", QJsonObject{{"received", 9}});
        QCOMPARE(ledger.first(Kind::Download)->progress.value("received").toInt(), 9);
        ledger.leftWaiting("a");
        QVERIFY(ledger.first(Kind::Download) == nullptr);
        // The check ran again and asks again at revision 1: it must show.
        ledger.offer(Kind::Download, "a", QJsonObject{{"downloadable", true}}, 1);
        QVERIFY(ledger.first(Kind::Download) != nullptr);
        QVERIFY(!ledger.first(Kind::Download)->inProgress);
    }

    void downloadKeepsTheSpeedTextTheRunPodLogUses() {
        QuestionLedger ledger;
        ledger.offer(Kind::Download, "a", QJsonObject{{"downloadable", true}}, 1);
        ledger.noteDownloading("a", QJsonObject{{"stage", "fetching"}, {"received", 0}, {"total", 100000000}});
        QCOMPARE(ledger.first(Kind::Download)->speedText, QString("0 / 100 MB")); // no speed from one sample
        QTest::qWait(60);
        ledger.noteDownloading("a", QJsonObject{{"stage", "fetching"}, {"received", 50000000}, {"total", 100000000}});
        QVERIFY2(ledger.first(Kind::Download)->speedText.startsWith("50 / 100 MB  "), qPrintable(ledger.first(Kind::Download)->speedText));
        QVERIFY(ledger.first(Kind::Download)->speedText.contains("MB/s"));
        ledger.noteDownloading("a", QJsonObject{{"stage", "hashing"}, {"received", 0}, {"total", 100000000}});
        QVERIFY(ledger.first(Kind::Download)->speedText.isEmpty()); // checking a file moves no bytes
    }

    void downloadEndsOnDoneAndAnswerNoLeavesNoMemory() {
        QuestionLedger ledger;
        ledger.offer(Kind::Download, "a", QJsonObject{}, 1);
        ledger.noteDownloading("a", QJsonObject{});
        ledger.finished("a");
        QVERIFY(!ledger.any());
        ledger.offer(Kind::Download, "a", QJsonObject{}, 1);
        ledger.takeFirst(Kind::Download); // a no
        ledger.offer(Kind::Download, "a", QJsonObject{}, 1);
        QVERIFY(ledger.first(Kind::Download) != nullptr);
        ledger.noteDownloading("nobody", QJsonObject{}); // no question of that run: nothing happens
    }

    void cancelWhileWaitingTakesEveryQuestionOfTheRun() {
        QuestionLedger ledger;
        QSignalSpy spy(&ledger, &QuestionLedger::changed);
        ledger.offer(Kind::Remote, "a", QJsonArray{}, 1);
        ledger.offer(Kind::Budget, "a", QJsonArray{}, 1);
        ledger.offer(Kind::Remote, "b", QJsonArray{}, 1);
        spy.clear();
        ledger.finished("a");
        QCOMPARE(spy.size(), 2); // remote and budget were both shown
        QCOMPARE(ledger.first(Kind::Remote)->run, QString("b"));
        QVERIFY(ledger.first(Kind::Budget) == nullptr);
        ledger.finished("b");
        QVERIFY(!ledger.any());
    }
};

QTEST_GUILESS_MAIN(TestQuestionLedger)
#include "test_question_ledger.moc"
