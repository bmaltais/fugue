// What a node's footer says (#758, docs/canvas-look.md 4.8): CanvasRuns::footerView turns what is known of a node's work (its state,
// its last time, the expected time of #603, the size of #601, the GPU memory of #602, a Save node's file) into the footer's words and
// its tooltip. Only what is known is said: no dashes, no zeros.
//
// Seam: CanvasRuns::footerView, a pure function; no window.

#include <QDir>
#include <QtTest>

#include "run/canvas_runs.h"

using fugue::CanvasRuns;
using Facts = CanvasRuns::FooterFacts;

namespace {

QStringList parts(const Facts &facts) { return CanvasRuns::footerView(facts).value("parts").toStringList(); }
QString tip(const Facts &facts) { return CanvasRuns::footerView(facts).value("tip").toString(); }

} // namespace

class TestNodeFooter : public QObject {
    Q_OBJECT

private slots:
    void nothingKnownSaysNothing() {
        QVERIFY(CanvasRuns::footerView({}).isEmpty());
        Facts facts;
        facts.seconds = 4; // a time with no state is a node outside the run: nothing
        QVERIFY(CanvasRuns::footerView(facts).isEmpty());
    }

    void aCachedNodeSaysItsLastTimeAndSize() {
        Facts facts;
        facts.state = "cached";
        facts.seconds = 6.24;
        facts.size = "1024 × 768";
        QCOMPARE(parts(facts), (QStringList{"Cached", "6.2 s", "1024 × 768"}));
        QVERIFY(tip(facts).contains("Last run: 6.2 s."));
        facts.seconds = 0.01; // too short to be worth saying
        QCOMPARE(parts(facts), (QStringList{"Cached", "1024 × 768"}));
        facts.seconds = 95;
        QCOMPARE(parts(facts).value(1), QString("1.6 min"));
        facts.heldMb = 18000; // memory is for work that would run: a cached node holds none
        QCOMPARE(parts(facts).size(), 3);
        // Not run in this session: what the runs of the same work took, roughly.
        facts.seconds = -1;
        facts.expected = 14.2;
        QCOMPARE(parts(facts), (QStringList{"Cached", "about 15 s", "1024 × 768"}));
        QVERIFY(tip(facts).contains("Its runs took about 15 s."));
    }

    void aNodeThatWouldRunSaysWhatItIsExpectedToTakeAndHold() {
        Facts facts;
        facts.state = "stale";
        facts.seconds = 6; // the last time is not what the next run takes
        QCOMPARE(parts(facts), QStringList{"Will run"});
        facts.expected = 41;
        facts.heldMb = 18 * 1024;
        facts.modelMb = 9626; // 9.4 GB
        facts.measuredMb = 17 * 1024;
        facts.place = "This computer (NVIDIA GeForce RTX 3090)";
        QCOMPARE(parts(facts), (QStringList{"Will run", "about 40 s", "18 GB VRAM", "9.4 GB model"}));
        QVERIFY(tip(facts).contains("This computer (NVIDIA GeForce RTX 3090): about 18 GB while it runs; its model files are 9.4 GB."));
        QVERIFY(tip(facts).contains("The last run of the same work held 17 GB."));
        facts.expected = 0.3;
        QCOMPARE(parts(facts).value(1), QString("under 1 s"));
        facts.expectedAtLeast = true; // some of it never ran
        QCOMPARE(parts(facts).value(1), QString("at least 1 s"));
    }

    void aSaveNodeSaysItsFolder() {
        Facts facts;
        facts.state = "cached";
        facts.saved = QDir::homePath() + "/Pictures/fugue/out_0001.png";
        QCOMPARE(parts(facts), (QStringList{"Cached", "~/Pictures/fugue"}));
        QVERIFY(tip(facts).contains("Saved to ~/Pictures/fugue/out_0001.png"));
        facts.state = "stale"; // its next run writes a new file: the last one's folder is not news
        QCOMPARE(parts(facts), QStringList{"Will run"});
    }

    void everyStateHasItsWord() {
        const QList<QPair<QString, QString>> words{{"running", "Running"}, {"frozen", "Frozen"}, {"skipped", "Skipped"},
                                                   {"error", "Failed"},    {"waiting", "Paused"}};
        for (const auto &[state, word] : words) {
            Facts facts;
            facts.state = state;
            QCOMPARE(parts(facts).value(0), word);
            QVERIFY(tip(facts).startsWith(word));
        }
    }
};

QTEST_GUILESS_MAIN(TestNodeFooter)
#include "test_node_footer.moc"
