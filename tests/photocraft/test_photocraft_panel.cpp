// The PhotoCraft panel's model (#847, src/photocraft): the state table, what the companion prints read into it, the companion found, and the
// panel's processes against a fake companion (tests/photocraft/fake_companion.sh), with no window. The window is test_photocraft_window.

#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "photocraft/photocraft_companion.h"
#include "photocraft/photocraft_json.h"
#include "photocraft/photocraft_panel.h"
#include "photocraft/photocraft_state.h"

using namespace fugue;
using namespace fugue::photocraft;

namespace {

const QString isolatedOpen(QChar(0x2068));
const QString isolatedClose(QChar(0x2069));
QString isolated(const QString &text) { return isolatedOpen + text + isolatedClose; }

StatusReply ready() {
    StatusReply reply;
    reply.connected = true;
    reply.version = QStringLiteral("0.23.1");
    reply.document = DocumentInfo{QStringLiteral("nook.jpg"), 1024, 1024};
    reply.selection = SelectionInfo{520, 240, 200, 330};
    return reply;
}

State inPhase(Phase phase) {
    State state;
    state.phase = phase;
    return state;
}

// The folder the fake companion's scene is in (FAKE_PC_DIR): what it should do is written as files, what it was asked is read from `calls`.
struct Scene {
    QTemporaryDir dir;
    void write(const QString &name, const QString &text) const {
        QFile file(dir.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(text.toUtf8());
    }
    void remove(const QString &name) const { QFile::remove(dir.filePath(name)); }
    QStringList calls() const {
        QFile file(dir.filePath("calls"));
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts);
    }
    // The "start" lines of one command, without their time.
    QStringList started(const QString &command) const {
        QStringList out;
        for (const QString &line : calls()) {
            const QStringList words = line.split(' ');
            if (words.size() > 2 && words.at(1) == QLatin1String("start") && words.at(2) == command)
                out << line.section(' ', 2);
        }
        return out;
    }
    bool saw(const QString &what) const {
        for (const QString &line : calls())
            if (line.contains(what))
                return true;
        return false;
    }
};

QString fake() { return fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh"); }

} // namespace

class TestPhotoCraftPanel : public QObject {
    Q_OBJECT

    Scene *m_scene = nullptr;

    // A panel that polls fast, with the fake companion named in the environment.
    void tune(PhotoCraftPanel &panel) {
        panel.setPollInterval(30);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setOpener([](const QUrl &) {});
    }

private slots:
    void init() {
        m_scene = new Scene;
        qputenv("FAKE_PC_DIR", m_scene->dir.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fake().toUtf8());
    }
    void cleanup() {
        qunsetenv("FAKE_PC_DIR");
        qunsetenv("FUGUE_PHOTOCRAFT");
        delete m_scene;
        m_scene = nullptr;
    }

    // --- the state table ---------------------------------------------------------------------------------------------------------

    void everyPhaseTakesExactlyItsEvents() {
        const QList<Ev> look{Ev::Status, Ev::StatusFailed, Ev::NoCompanion};
        const QList<QPair<Phase, QList<Ev>>> expected{
            {Phase::Checking, look},
            {Phase::Unavailable, look},
            {Phase::NotRunning, look + QList<Ev>{Ev::Launch}},
            {Phase::Starting, look + QList<Ev>{Ev::Launched, Ev::LaunchFailed}},
            {Phase::NoDocument, look},
            {Phase::NoSelection, look},
            {Phase::Ready, look + QList<Ev>{Ev::FillStart}},
            {Phase::Running, {Ev::FillStep, Ev::FillProgress, Ev::FillBadLine, Ev::FillEnd, Ev::CancelAsked}},
            {Phase::Finished, look},
        };
        const QList<Ev> all{Ev::Status, Ev::StatusFailed, Ev::NoCompanion, Ev::Launch, Ev::Launched, Ev::LaunchFailed,
                            Ev::FillStart, Ev::FillStep, Ev::FillProgress, Ev::FillBadLine, Ev::FillEnd, Ev::CancelAsked};
        for (const auto &[phase, taken] : expected)
            for (Ev kind : all) {
                QVERIFY2(takes(phase, kind) == taken.contains(kind), qPrintable(QStringLiteral("phase %1, event %2").arg(int(phase)).arg(int(kind))));
                if (!taken.contains(kind)) { // a phase that does not take an event is left exactly as it was
                    Event event;
                    event.kind = kind;
                    event.text = QStringLiteral("late");
                    const State state = inPhase(phase);
                    QVERIFY(sameState(transition(state, event), state));
                }
            }
    }

    void aStatusMovesToThePhaseItStandsFor() {
        State state;
        QCOMPARE(state.phase, Phase::Checking);
        state = transition(state, Event::ofStatus(ready()));
        QCOMPARE(state.phase, Phase::Ready);
        StatusReply none = ready();
        none.selection.reset();
        state = transition(state, Event::ofStatus(none));
        QCOMPARE(state.phase, Phase::NoSelection);
        none.document.reset();
        state = transition(state, Event::ofStatus(none));
        QCOMPARE(state.phase, Phase::NoDocument);
        StatusReply off;
        off.reason = QStringLiteral("PhotoCraft is not running with Fugue.");
        state = transition(state, Event::ofStatus(off));
        QCOMPARE(state.phase, Phase::NotRunning);
        QCOMPARE(state.reason, off.reason);
        state = transition(state, Event::ofText(Ev::StatusFailed, QStringLiteral("no answer")));
        QCOMPARE(state.phase, Phase::Unavailable);
        QCOMPARE(state.reason, QStringLiteral("no answer"));
        state = transition(state, Event::ofStatus(ready()));
        QCOMPARE(state.phase, Phase::Ready);
        QVERIFY(state.reason.isEmpty());
        state = transition(state, Event::ofText(Ev::NoCompanion, QStringLiteral("not installed")));
        QCOMPARE(state.phase, Phase::Unavailable);
    }

    void startingPhotoCraftKeepsWhyItFailedUntilItRuns() {
        State state = inPhase(Phase::NotRunning);
        state = transition(state, Event::plain(Ev::Launch));
        QCOMPARE(state.phase, Phase::Starting);
        state = transition(state, Event::ofText(Ev::LaunchFailed, QStringLiteral("already running")));
        QCOMPARE(state.phase, Phase::NotRunning);
        QCOMPARE(state.launchError, QStringLiteral("already running"));
        state = transition(state, Event::ofStatus(StatusReply())); // a status that still says not running keeps the answer
        QCOMPARE(state.launchError, QStringLiteral("already running"));
        state = transition(state, Event::plain(Ev::Launch));
        QVERIFY(state.launchError.isEmpty());
        state = transition(state, Event::plain(Ev::Launched));
        QCOMPARE(state.phase, Phase::Starting);
        state = transition(state, Event::ofStatus(ready()));
        QCOMPARE(state.phase, Phase::Ready);
    }

    void aFillRunsFromStartToItsResultAndTheResultOutlivesTheNextStatus() {
        State state = transition(inPhase(Phase::Checking), Event::ofStatus(ready()));
        state.last.outcome = Outcome::Failed; // the one before
        state = transition(state, Event::plain(Ev::FillStart));
        QCOMPARE(state.phase, Phase::Running);
        QCOMPARE(state.last.outcome, Outcome::None); // goes when the next fill starts
        QCOMPARE(state.run.step, Step::HandingOut);
        QVERIFY(sameState(transition(state, Event::ofStatus(StatusReply())), state)); // a status on its way is ignored
        state = transition(state, Event::ofStep(Step::Generating));
        state = transition(state, Event::ofProgress(2, 4, QStringLiteral("/a.png")));
        QCOMPARE(state.run.step, Step::Generating);
        QCOMPARE(state.run.at, 2);
        QCOMPARE(state.run.of, 4);
        state = transition(state, Event::ofProgress(3, 0, QString())); // no picture this time: the last one stays
        QCOMPARE(state.run.at, 3);
        QCOMPARE(state.run.of, 0);
        QCOMPARE(state.run.preview, QStringLiteral("/a.png"));
        state = transition(state, Event::ofText(Ev::FillBadLine, QStringLiteral("garbage")));
        QCOMPARE(state.run.problem, QStringLiteral("garbage"));
        state = transition(state, Event::plain(Ev::CancelAsked));
        QVERIFY(state.run.cancelling);
        FillResult done;
        done.outcome = Outcome::Done;
        done.layer = QStringLiteral("Fill");
        done.seconds = {1, 4, 1};
        state = transition(state, Event::ofResult(done));
        QCOMPARE(state.phase, Phase::Finished);
        QCOMPARE(state.last.layer, QStringLiteral("Fill"));
        QCOMPARE(state.last.seconds.total(), 6.0);
        QVERIFY(!state.run.cancelling && state.run.at == 0 && state.run.preview.isEmpty());
        QVERIFY(sameState(transition(state, Event::ofResult(done)), state)); // a second ending is no event
        state = transition(state, Event::ofStatus(ready()));
        QCOMPARE(state.phase, Phase::Ready);
        QCOMPARE(state.last.outcome, Outcome::Done); // still shown
    }

    // --- what the companion prints ------------------------------------------------------------------------------------------------

    void aStatusIsReadStrictly() {
        QString why;
        auto reply = parseStatus(R"({"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 1024, "height": 768},
                                     "selection": {"x": 1, "y": 2, "width": 200, "height": 330}, "reason": null, "code": null})", &why);
        QVERIFY2(reply, qPrintable(why));
        QVERIFY(reply->code.isEmpty());
        reply = parseStatus(R"({"connected": false, "reason": "x", "code": "not_answering"})", &why);
        QVERIFY(reply);
        QCOMPARE(reply->code, QStringLiteral("not_answering"));
        QVERIFY(!parseStatus(R"({"connected": false, "code": 3})", &why));
        reply = parseStatus(R"({"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 1024, "height": 768},
                                     "selection": {"x": 1, "y": 2, "width": 200, "height": 330}, "reason": null, "code": null})", &why);
        QCOMPARE(phaseOfStatus(*reply), Phase::Ready);
        QCOMPARE(reply->document->height, 768);
        QCOMPARE(reply->selection->width, 200);
        reply = parseStatus(R"({"connected": true, "version": null, "document": {"name": "a.psd", "width": 1, "height": 1}, "selection": null,
                                "reason": "There is no selection. Select an area in PhotoCraft first."})", &why);
        QVERIFY(reply);
        QCOMPARE(phaseOfStatus(*reply), Phase::NoSelection);
        QCOMPARE(reply->reason, QStringLiteral("There is no selection. Select an area in PhotoCraft first."));
        reply = parseStatus(R"({"connected": false})", &why);
        QVERIFY(reply);
        QCOMPARE(phaseOfStatus(*reply), Phase::NotRunning);
        for (const char *bad : {"", "not json", "[]", R"({})", R"({"connected": "yes"})", R"({"connected": true, "version": 3})",
                                R"({"connected": true, "document": "nook.jpg"})", R"({"connected": true, "document": {"name": "a"}})",
                                R"({"connected": true, "document": {"name": "a", "width": 1.5, "height": 2}})",
                                R"({"connected": true, "document": null, "selection": {"x": 1}})"}) {
            why.clear();
            QVERIFY2(!parseStatus(bad, &why), bad);
            QVERIFY2(!why.isEmpty(), bad);
        }
    }

    void aLaunchAnswerIsAPidAndAPortOrWhyNot() {
        QString why;
        const auto ok = parseLaunch(R"({"pid": 4242, "port": 51234})", 0, {}, &why);
        QVERIFY2(ok, qPrintable(why));
        QCOMPARE(ok->port, 51234);
        QVERIFY(!parseLaunch(R"({"error": "PhotoCraft is already running."})", 1, {}, &why));
        QCOMPARE(why, QStringLiteral("PhotoCraft is already running."));
        QVERIFY(!parseLaunch("", 1, QStringLiteral("  Traceback: boom\n"), &why));
        QCOMPARE(why, QStringLiteral("Traceback: boom"));
        QVERIFY(!parseLaunch("", 3, {}, &why));
        QVERIFY(why.contains(QStringLiteral("code 3")));
        QVERIFY(!parseLaunch("started", 0, {}, &why));
        QVERIFY(!parseLaunch(R"({"pid": 0, "port": 5})", 0, {}, &why));
    }

    void everyFillLineIsAnEventAnIgnoredLineOrABadOne() {
        const auto read = [](const char *line) { return parseFillLine(line); };
        FillLine line = read(R"({"event": "state", "state": "handing_out"})");
        QCOMPARE(line.kind, FillLine::Kind::Event);
        QCOMPARE(line.event.step, Step::HandingOut);
        QCOMPARE(read(R"({"event": "state", "state": "generating"})").event.step, Step::Generating);
        QCOMPARE(read(R"({"event": "state", "state": "handing_back"})").event.step, Step::HandingBack);
        line = read(R"({"event": "progress", "step": 2, "of": 4, "preview": "/tmp/a.png"})");
        QCOMPARE(line.event.kind, Ev::FillProgress);
        QCOMPARE(line.event.at, 2);
        QCOMPARE(line.event.of, 4);
        QCOMPARE(line.event.preview, QStringLiteral("/tmp/a.png"));
        line = read(R"({"event": "progress", "step": 5, "of": null, "preview": null})"); // the count is an estimate and may be null
        QCOMPARE(line.kind, FillLine::Kind::Event);
        QCOMPARE(line.event.of, 0);
        QVERIFY(line.event.preview.isEmpty());
        line = read(R"({"event": "done", "layer": "Fill", "seconds": {"out": 0.9, "fugue": 4.5, "back": 0.5}})");
        QCOMPARE(line.event.result.outcome, Outcome::Done);
        QCOMPARE(line.event.result.seconds.total(), 5.9);
        line = read(R"({"event": "failed", "reason": "The document changed.", "saved_to": "/tmp/r.psd"})");
        QCOMPARE(line.event.result.outcome, Outcome::Failed);
        QCOMPARE(line.event.result.savedTo, QStringLiteral("/tmp/r.psd"));
        QCOMPARE(read(R"({"event": "failed", "reason": "x", "saved_to": null})").event.result.savedTo, QString());
        QCOMPARE(read(R"({"event": "cancelled"})").event.result.outcome, Outcome::Cancelled);
        QCOMPARE(read(R"({"event": "heartbeat"})").kind, FillLine::Kind::Ignored); // a newer companion says more
        for (const char *bad : {"Traceback (most recent call last):", "[1]", R"({"state": "generating"})", R"({"event": 3})",
                                R"({"event": "state", "state": "dancing"})", R"({"event": "progress", "step": "two"})",
                                R"({"event": "progress", "step": 1, "of": 2.5})", R"({"event": "progress", "step": -1, "of": 2})"}) {
            line = read(bad);
            QVERIFY2(line.kind == FillLine::Kind::Bad && !line.why.isEmpty(), bad);
        }
        QVERIFY(read("Traceback (most recent call last):").why.contains(QStringLiteral("Traceback")));
    }

    // --- the companion found ------------------------------------------------------------------------------------------------------

    void theCompanionComesFromTheEnvironmentThenTheSettingThenPath() {
        QTemporaryDir bin;
        const QString onPath = bin.filePath("fugue-photocraft");
        QVERIFY(QFile::copy(fake(), onPath));
        QVERIFY(QFile::setPermissions(onPath, QFile::permissions(onPath) | QFile::ExeUser));
        Lookup found = findCompanion({}, {}, {bin.path()});
        QCOMPARE(found.source, Source::Path);
        QCOMPARE(found.argv, QStringList{onPath});
        found = findCompanion({}, fake() + QStringLiteral(" --verbose"), {bin.path()});
        QCOMPARE(found.source, Source::Setting);
        QCOMPARE(found.argv, (QStringList{fake(), QStringLiteral("--verbose")}));
        found = findCompanion(QStringLiteral("sh '%1' \"two words\"").arg(fake()), QStringLiteral("/nope"), {bin.path(), QStringLiteral("/usr/bin"), QStringLiteral("/bin")});
        QCOMPARE(found.source, Source::Environment); // the run's own choice beats the kept one
        QCOMPARE(found.argv.size(), 3);
        QVERIFY(found.argv.first().endsWith(QStringLiteral("/sh")));
        QCOMPARE(found.argv.last(), QStringLiteral("two words"));
        // A choice that names what is not there is not replaced by the next one.
        found = findCompanion(QStringLiteral("/nope/fugue-photocraft"), {}, {bin.path()});
        QVERIFY(!found.found());
        QCOMPARE(found.source, Source::Environment);
        QCOMPARE(found.program, QStringLiteral("/nope/fugue-photocraft"));
        found = findCompanion({}, QStringLiteral("not-installed-anywhere --x"), {bin.path()});
        QVERIFY(!found.found());
        QCOMPARE(found.source, Source::Setting);
        QVERIFY(!findCompanion({}, {}, {QTemporaryDir().path()}).found());
    }

    // --- the panel and a companion -----------------------------------------------------------------------------------------------

    void aReadyPictureIsNamedAndFugueIsToldWhichFugueItIs() {
        PhotoCraftPanel panel;
        tune(panel);
        QCOMPARE(panel.phase(), Phase::Checking);
        QCOMPARE(panel.phaseName(), QStringLiteral("checking"));
        panel.setActive(true);
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft 0.23.1 · %1 · selection 200 × 330").arg(isolated(QStringLiteral("nook.jpg"))));
        QVERIFY(!panel.statusIsProblem());
        QVERIFY(m_scene->saw(QStringLiteral("status --json FUGUE_BIN=/opt/this/fugue"))); // this Fugue, not another on PATH
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Describe what to put in the selection."));
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        QVERIFY(panel.canGenerate());
        QVERIFY(panel.blocker().isEmpty());
        // Hidden, it asks nothing more.
        panel.setActive(false);
        QTest::qWait(60); // a status already on its way may end
        const int asked = m_scene->started("status").size();
        QTest::qWait(150);
        QCOMPARE(m_scene->started("status").size(), asked);
    }

    void withoutACompanionTheWindowSaysSoAndFindsOneWhenItIsInstalled() {
        qunsetenv("FUGUE_PHOTOCRAFT");
        QTemporaryDir bin;
        PhotoCraftPanel panel;
        tune(panel);
        panel.setSearchPaths({bin.path()});
        panel.setActive(true);
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QCOMPARE(panel.statusLine(), QStringLiteral("The PhotoCraft companion is not installed."));
        QVERIFY(panel.statusIsProblem());
        QVERIFY(panel.statusHint().contains(QStringLiteral("fugue-photocraft")));
        QVERIFY(panel.statusHint().contains(QStringLiteral("photocraft_companion")));
        QVERIFY(panel.statusHint().contains(QStringLiteral("FUGUE_PHOTOCRAFT")));
        QVERIFY(!panel.canStart());
        QVERIFY(!panel.canGenerate());
        QVERIFY(panel.companion().isEmpty());
        // Named, and not there: said as it is.
        qputenv("FUGUE_PHOTOCRAFT", "/nowhere/fugue-photocraft");
        QTRY_COMPARE(panel.statusLine(), QStringLiteral("FUGUE_PHOTOCRAFT names “/nowhere/fugue-photocraft”, which is not there."));
        qunsetenv("FUGUE_PHOTOCRAFT");
        // Installed while the window is open.
        const QString installed = bin.filePath("fugue-photocraft");
        QVERIFY(QFile::copy(fake(), installed));
        QVERIFY(QFile::setPermissions(installed, QFile::permissions(installed) | QFile::ExeUser));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.companion(), installed);
    }

    void theSettingNamesTheCompanionWhenTheEnvironmentDoesNot() {
        qunsetenv("FUGUE_PHOTOCRAFT");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setSearchPaths({QTemporaryDir().path()});
        panel.setSettingCommand([] { return fake(); });
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void aStatusIsNeverAskedForWhileAnotherIsBeingRead() {
        m_scene->write("status.delay", "0.3");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setPollInterval(10);
        panel.setActive(true);
        QTest::qWait(1100);
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        // Every start has its end before the next start.
        int open = 0, most = 0, starts = 0;
        for (const QString &line : m_scene->calls()) {
            const QString kind = line.section(' ', 1, 1);
            if (kind == QLatin1String("start")) {
                most = qMax(most, ++open);
                ++starts;
            } else if (kind == QLatin1String("end")) {
                --open;
            }
        }
        QCOMPARE(most, 1);
        QVERIFY2(starts >= 2 && starts <= 5, qPrintable(QString::number(starts)));
    }

    void aStatusThatCannotBeReadIsSaidAndGetsBetter() {
        PhotoCraftPanel panel;
        tune(panel);
        m_scene->write("status.json", "this is not json");
        panel.setActive(true);
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QVERIFY2(panel.statusLine().startsWith(QStringLiteral("PhotoCraft could not be asked: The status is not JSON")), qPrintable(panel.statusLine()));
        m_scene->write("status.json", "{}");
        QTRY_VERIFY(panel.statusLine().contains(QStringLiteral("\"connected\"")));
        m_scene->write("status.exit", "3");
        m_scene->write("status.err", "Traceback: the control port refused\n");
        QTRY_COMPARE(panel.statusLine(), QStringLiteral("PhotoCraft could not be asked: Traceback: the control port refused"));
        m_scene->remove("status.exit");
        m_scene->remove("status.err");
        m_scene->remove("status.json");
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void startPhotoCraftLaunchesItAndThenReadsItsStatus() {
        m_scene->write("down", "");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setActive(true);
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("not-running"));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft is not running with Fugue."));
        QVERIFY(panel.canStart() && !panel.starting());
        QVERIFY(panel.statusIsProblem());
        QVERIFY(panel.statusHint().isEmpty()); // the code is not_launched: its words, no second line
        QCOMPARE(panel.blocker(), QStringLiteral("Start PhotoCraft first."));
        // The window words each code itself; the companion's reason is a second line only for a refusal and an unsupported version.
        const auto answer = [&](const QString &code, const QString &reason) {
            m_scene->write("status.json", QStringLiteral(R"({"connected": false, "version": "0.19.0", "reason": "%2", "code": "%1"})").arg(code, reason));
            panel.refresh();
            QTRY_COMPARE(panel.state().status.code, code);
        };
        answer(QStringLiteral("not_launched"), QStringLiteral("Any words, run `fugue-photocraft launch` or others."));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft is not running with Fugue."));
        QVERIFY(panel.statusHint().isEmpty());
        answer(QStringLiteral("not_answering"), QStringLiteral("PhotoCraft did not answer in time."));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft is not answering."));
        QVERIFY(panel.statusHint().isEmpty());
        answer(QStringLiteral("unsupported_version"), QStringLiteral("PhotoCraft 0.19.0 is not supported: use 0.23."));
        QCOMPARE(panel.statusLine(), QStringLiteral("This version of PhotoCraft is not supported."));
        QCOMPARE(panel.statusHint(), QStringLiteral("PhotoCraft 0.19.0 is not supported: use 0.23."));
        answer(QStringLiteral("refused"), QStringLiteral("PhotoCraft refused the control token: bad."));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft refused the request."));
        QCOMPARE(panel.statusHint(), QStringLiteral("PhotoCraft refused the control token: bad."));
        // An unknown code, or none (an older companion), shows the reason as it is, and nothing under it.
        answer(QStringLiteral("something_new"), QStringLiteral("A thing this Fugue has no words for."));
        QCOMPARE(panel.statusLine(), QStringLiteral("A thing this Fugue has no words for."));
        QVERIFY(panel.statusHint().isEmpty());
        m_scene->write("status.json", R"({"connected": false, "reason": "Old companion words."})");
        panel.refresh();
        QTRY_COMPARE(panel.statusLine(), QStringLiteral("Old companion words."));
        QVERIFY(panel.statusHint().isEmpty());
        m_scene->remove("status.json");
        m_scene->write("launch.delay", "0.2");
        panel.start();
        QCOMPARE(panel.phaseName(), QStringLiteral("starting"));
        QCOMPARE(panel.statusLine(), QStringLiteral("Starting PhotoCraft…"));
        QVERIFY(panel.starting());
        panel.start(); // pressed twice: one launch
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(m_scene->started("launch").size(), 1);
        QVERIFY(m_scene->saw(QStringLiteral("launch --json FUGUE_BIN=/opt/this/fugue")));
    }

    void aStartThatFailsSaysWhyAndKeepsSayingIt() {
        m_scene->write("down", "");
        m_scene->write("launch.json", R"({"error": "PhotoCraft is already running. Close it first."})");
        m_scene->write("launch.exit", "1");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setActive(true);
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("not-running"));
        panel.start();
        QTRY_COMPARE(panel.statusLine(), QStringLiteral("PhotoCraft could not be started: PhotoCraft is already running. Close it first."));
        const int asked = m_scene->started("status").size();
        QTRY_VERIFY(m_scene->started("status").size() > asked + 1); // the polls go on and say the same
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft could not be started: PhotoCraft is already running. Close it first."));
        QVERIFY(panel.canStart());
        m_scene->remove("launch.exit");
        m_scene->remove("launch.json");
        panel.start();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void withoutAPictureOrASelectionTheStatusSaysWhatIsMissing() {
        m_scene->write("status.json", R"({"connected": true, "version": "0.23.1", "document": null, "selection": null, "reason": "There is no document."})");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("no-document"));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft 0.23.1 · no picture open"));
        QCOMPARE(panel.blocker(), QStringLiteral("Open a picture in PhotoCraft."));
        m_scene->write("status.json", R"({"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 9, "height": 9}, "selection": null,
                                         "reason": "There is no selection. Select an area in PhotoCraft first."})");
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("no-selection"));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft 0.23.1 · %1 · nothing selected").arg(isolated(QStringLiteral("nook.jpg"))));
        QCOMPARE(panel.blocker(), QStringLiteral("Select an area in PhotoCraft."));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(!panel.generate());
        QVERIFY(m_scene->started("fill").isEmpty());
    }

    void aFillShowsItsStatesItsFramesAndItsResult() {
        const QString frame = m_scene->dir.filePath("frame1.png");
        QImage picture(64, 48, QImage::Format_RGB32);
        picture.fill(Qt::darkGreen);
        QVERIFY(picture.save(frame));
        m_scene->write("fill.script", QStringLiteral(R"({"event": "state", "state": "handing_out"}
sleep 0.25
{"event": "state", "state": "generating"}
{"event": "progress", "step": 1, "of": 4, "preview": "%1"}
sleep 0.15
rm %1
sleep 0.4
{"event": "progress", "step": 2, "of": null, "preview": "%1"}
this line is not JSON
sleep 0.3
{"event": "state", "state": "handing_back"}
sleep 0.25
{"event": "done", "layer": "Fill", "seconds": {"out": 0.9, "fugue": 4.5, "back": 0.7}}
)").arg(frame));
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        QSignalSpy ended(&panel, &PhotoCraftPanel::finished);
        QVERIFY(panel.generate());
        QCOMPARE(panel.phaseName(), QStringLiteral("running"));
        QVERIFY(panel.running() && !panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("A fill is going."));
        QCOMPARE(panel.runWords(), QStringLiteral("Sending the picture…"));
        QCOMPARE(panel.progress(), qreal(-1));
        QTRY_COMPARE(panel.runWords(), QStringLiteral("Fugue is working · step 1 of 4"));
        QCOMPARE(panel.progress(), qreal(0.25));
        // The frame was taken when its line came: the companion's file is gone, ours is not, and it is the same picture.
        QTRY_VERIFY(!QFileInfo::exists(frame));
        QVERIFY(panel.preview().isLocalFile());
        const QImage kept(panel.preview().toLocalFile());
        QCOMPARE(kept.size(), picture.size());
        QCOMPARE(kept.pixel(3, 3), picture.pixel(3, 3));
        // The second frame has a count that is not known and a picture that is gone: no step is said and the last picture stays, no error.
        QTRY_COMPARE(panel.runWords(), QStringLiteral("Fugue is working…"));
        QCOMPARE(panel.progress(), qreal(-1));
        QVERIFY(QFileInfo::exists(panel.preview().toLocalFile()));
        // A line that is not an event is shown, and the fill goes on.
        QTRY_VERIFY(panel.problem().contains(QStringLiteral("this line is not JSON")));
        QCOMPARE(panel.phaseName(), QStringLiteral("running"));
        QTRY_COMPARE(panel.runWords(), QStringLiteral("Placing the layer…"));
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QCOMPARE(ended.count(), 1);
        QCOMPARE(ended.first().first().toString(), QStringLiteral("done"));
        QCOMPARE(panel.resultText(), QStringLiteral("Added layer “%1” · 6.1 s").arg(isolated(QStringLiteral("Fill"))));
        QVERIFY(!panel.running());
        QVERIFY(panel.preview().isEmpty());
        // It is read again at once, and the result stays through it.
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.resultKind(), QStringLiteral("done"));
        // What was asked: the prompt and no seed (it is random), this Fugue.
        QCOMPARE(m_scene->started("fill").size(), 1);
        QVERIFY2(m_scene->started("fill").first().startsWith(QStringLiteral("fill --prompt a tall potted fern --json FUGUE_BIN=/opt/this/fugue")),
                 qPrintable(m_scene->started("fill").first()));
    }

    void aFixedSeedIsSentAndTheNextFillClearsTheLastResult() {
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        panel.setSeedMode(QStringLiteral("fixed"));
        panel.setSeedText(QStringLiteral("1234"));
        QVERIFY(panel.generate());
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(m_scene->started("fill").first().contains(QStringLiteral("--prompt a fern --seed 1234 --json")));
        m_scene->write("fill.script", "sleep 0.5\n");
        QVERIFY(panel.generate());
        QCOMPARE(panel.resultKind(), QString()); // the last result goes when the next fill starts
        panel.cancel();
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("cancelled"));
    }

    void cancelSendsSigintAndTheFillSaysItWasCancelled() {
        m_scene->write("fill.script", R"({"event": "state", "state": "generating"}
wait
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.cancel(); // nothing goes: nothing to cancel
        QVERIFY(!panel.cancelling());
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        QTRY_COMPARE(panel.runWords(), QStringLiteral("Fugue is working…"));
        panel.cancel();
        QVERIFY(panel.cancelling());
        QCOMPARE(panel.runWords(), QStringLiteral("Cancelling…"));
        panel.cancel(); // once
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("cancelled"));
        QCOMPARE(panel.resultText(), QStringLiteral("Cancelled. The picture is as it was."));
        QVERIFY(m_scene->saw(QStringLiteral("interrupted")));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void aFillThatEndsWithNoEndingLineFailsInTheCompanionsWords() {
        m_scene->write("fill.script", "stderr fugue-photocraft: error: --prompt needs a value\nexit 2\n");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.resultText(), QStringLiteral("fugue-photocraft: error: --prompt needs a value"));
        QVERIFY(panel.savedTo().isEmpty());
        m_scene->write("fill.script", "exit 4\n");
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.generate());
        QTRY_COMPARE(panel.resultText(), QStringLiteral("The companion ended with code 4 and no result."));
    }

    void aCompanionThatCannotRunIsSaid() {
        const QString broken = m_scene->dir.filePath("broken");
        m_scene->write("broken", "this is not a program\n");
        QVERIFY(QFile::setPermissions(broken, QFile::permissions(broken) | QFile::ExeUser));
        qputenv("FUGUE_PHOTOCRAFT", broken.toUtf8());
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QVERIFY2(panel.statusLine().startsWith(QStringLiteral("PhotoCraft could not be asked: ")), qPrintable(panel.statusLine()));
        QVERIFY(panel.statusHint().isEmpty()); // it is there: there is nothing to install
    }

    void aFailedFillThatKeptItsResultCanShowTheFile() {
        const QString kept = m_scene->dir.filePath("result.psd");
        m_scene->write("result.psd", "psd");
        m_scene->write("fill.script", QStringLiteral(R"({"event": "failed", "reason": "The picture changed while Fugue worked.", "saved_to": "%1"}
)").arg(kept));
        PhotoCraftPanel panel;
        tune(panel);
        QList<QUrl> opened;
        panel.setOpener([&opened](const QUrl &url) { opened << url; });
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.resultText(), QStringLiteral("The picture changed while Fugue worked."));
        QCOMPARE(panel.savedTo(), kept);
        panel.showSavedFile();
        QCOMPARE(opened, QList<QUrl>{QUrl::fromLocalFile(m_scene->dir.path())});
    }

    void theModelsOfTheFillGateGenerateAndGetReadyDownloadsThem() {
        PhotoCraftPanel panel;
        tune(panel);
        ModelsReadiness models;
        models.kind = ModelsReadiness::Kind::Missing;
        models.missing = 3;
        models.size = QStringLiteral("8.9 GB");
        models.license = QStringLiteral("License: Apache-2.0.");
        models.canFetch = true;
        int fetched = 0;
        panel.setReadiness([&models] { return models; }, [&fetched] { ++fetched; });
        panel.refresh();
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        panel.readinessChanged();
        QCOMPARE(panel.modelsKind(), QStringLiteral("missing"));
        QCOMPARE(panel.modelsText(), QStringLiteral("Generative fill needs 3 models, 8.9 GB. License: Apache-2.0."));
        QVERIFY(panel.canGetReady());
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Get the models first."));
        QVERIFY(!panel.generate());
        panel.getReady();
        QCOMPARE(fetched, 1);
        models.kind = ModelsReadiness::Kind::Downloading;
        models.progress = QStringLiteral("flux-2-klein-4b-Q8_0.gguf, 1 of 3 · 1.2 of 8.9 GB");
        panel.readinessChanged();
        QCOMPARE(panel.modelsText(), QStringLiteral("Downloading flux-2-klein-4b-Q8_0.gguf, 1 of 3 · 1.2 of 8.9 GB"));
        QVERIFY(!panel.canGetReady());
        QCOMPARE(panel.blocker(), QStringLiteral("The models are downloading."));
        models.kind = ModelsReadiness::Kind::Broken;
        models.reason = QStringLiteral("Generative fill needs the Segment pack.");
        panel.readinessChanged();
        QCOMPARE(panel.blocker(), models.reason);
        models.kind = ModelsReadiness::Kind::Ready;
        panel.readinessChanged();
        QCOMPARE(panel.modelsText(), QStringLiteral("The models for Generative fill are here."));
        QVERIFY(panel.canGenerate());
    }

    void theSeedIsRandomOrFixedAndSteps() {
        PhotoCraftPanel panel;
        QCOMPARE(panel.seedMode(), QStringLiteral("random"));
        QVERIFY(panel.seedText().isEmpty());
        QVERIFY(!panel.seedSteps().value("shown").toBool());
        QVERIFY(!panel.stepSeed(1)); // random has no number to step
        panel.setSeedMode(QStringLiteral("fixed"));
        QVERIFY(!panel.seedText().isEmpty());
        QVERIFY(panel.seedSteps().value("shown").toBool());
        panel.setSeedText(QStringLiteral("7"));
        QVERIFY(panel.stepSeed(1));
        QCOMPARE(panel.seedText(), QStringLiteral("8"));
        QVERIFY(panel.stepSeed(-1));
        panel.setSeedText(QStringLiteral("0"));
        QVERIFY(!panel.stepSeed(-1)); // held at the end
        QVERIFY(!panel.seedSteps().value("down").toBool());
        QVERIFY(panel.seedSteps().value("up").toBool());
        panel.setSeedText(QStringLiteral("not a number"));
        QCOMPARE(panel.seedText(), QStringLiteral("0"));
        panel.setSeedMode(QStringLiteral("random"));
        QVERIFY(panel.seedText().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestPhotoCraftPanel)
#include "test_photocraft_panel.moc"
