// The PhotoCraft panel's model (#847, src/photocraft): the state table, what the companion prints read into it, the companion found, and the
// panel's processes against a fake companion (tests/photocraft/fake_companion.sh), with no window. The window is test_photocraft_window.

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include <tuple>

#include "../test_paths.h"
#include "own_knobs.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "photocraft/photocraft_actions.h"
#include "photocraft/photocraft_companion.h"
#include "photocraft/photocraft_json.h"
#include "photocraft/photocraft_panel.h"
#include "photocraft/photocraft_theme.h"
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
    // A step of the stand-in's script that says `until <gate N>` waits for this: the test opens it when it has seen what came before.
    QString gate(int n) const { return dir.filePath(QStringLiteral("gate-%1").arg(n)); }
    void open(int n) const { write(QStringLiteral("gate-%1").arg(n), {}); }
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
    QString read(const QString &name) const {
        QFile file(dir.filePath(name));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
    }
    bool saw(const QString &what) const {
        for (const QString &line : calls())
            if (line.contains(what))
                return true;
        return false;
    }
};

// QTRY_* looks again every 50 ms, so each wait costs 50 ms more than the companion needs (a few ms); these look every 5 ms, up to the same 5 s.
template <class Done> bool soon(Done done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 5000)
            return false;
        QTest::qWait(5);
    }
    return true;
}
#define SOON_VERIFY(condition) \
    do { \
        soon([&] { return (condition); }); \
        QVERIFY(condition); \
    } while (false)
#define SOON_COMPARE(actual, expected) \
    do { \
        soon([&] { return (actual) == (expected); }); \
        QCOMPARE(actual, expected); \
    } while (false)

QString fake() { return fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh"); }

// One of Fugue's actions as CanvasActions finds it, made by hand: its block's roles and what the check found in its graph (slice 5).
struct Own {
    Own(const QString &id, const QStringList &roles = {}) : id(id), roles(roles) {}
    Own &at(const QString &value) { selection = value; return *this; }
    Own &writing(const QStringList &value) { writes = value; return *this; }
    Own &making(const QStringList &value) { news = value; return *this; }
    Own &selecting(const QStringList &value) { selects = value; return *this; }
    Own &clicked() { points = QStringLiteral("points"); return *this; }
    Own &glyphed(const QString &value) { glyph = value; return *this; }
    Own &described(const QString &value) { description = value; return *this; }
    Own &brokenBy(const QString &value) { broken = value; return *this; }
    Own &bundled() { own = false; return *this; }
    QString id;
    QStringList roles;
    QString selection = QStringLiteral("required");
    QStringList writes{QStringLiteral("write")};
    QStringList news, selects;
    QString points;
    QString glyph;
    QString description;
    QString broken;
    bool own = true;
    canvas::ActionEntry entry() const {
        canvas::ActionEntry out;
        out.id = id;
        out.own = own;
        out.broken = broken;
        if (broken == QLatin1String("Needs a newer Fugue."))
            return out; // a block of a later format: no action read
        canvas::Action action;
        action.name = id == QLatin1String("my-fill") ? QStringLiteral("My fill") : id == QLatin1String("two-layers") ? QStringLiteral("  ") : id;
        action.glyph = glyph;
        action.description = description;
        action.selection = selection;
        for (const QString &role : roles) {
            canvas::ActionInput input;
            input.role = role;
            if (role == QLatin1String("prompt")) {
                input.label = id == QLatin1String("pick-sky") ? QStringLiteral("prompt") : QStringLiteral("What to paint");
                input.optional = true;
            }
            action.inputs << input;
        }
        out.action = action;
        out.graph.writes = writes;
        out.graph.news = news;
        out.graph.selects = selects;
        out.graph.points = points;
        return out;
    }
};

} // namespace

class TestPhotoCraftPanel : public QObject {
    Q_OBJECT

    Scene *m_scene = nullptr;

    // A panel that polls fast, with the fake companion named in the environment.
    void tune(PhotoCraftPanel &panel) {
        panel.setPollInterval(30);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({}); // the companion Fugue ships is not what these tests look for
        panel.setOpener([](const QUrl &) {});
    }

private slots:
    // The panel shows the theme PhotoCraft shows (docs/photocraft-panel.md "Look"): PhotoCraft's own config first, then the suite's choice, then
    // PhotoCraft's defaults; "system" follows the desktop, and a theme the panel has no colours for is its mode's default.
    // PhotoCraft's own override of its settings folder, which the companion follows too, is where the panel reads PhotoCraft's choice.
    void photoCraftsConfigFolderMayBeMovedByItsOwnVariable() {
        QTemporaryDir own;
        qputenv("PHOTOCRAFT_CONFIG_DIR", own.path().toUtf8());
        QCOMPARE(photoCraftConfigFolder(), own.path());
        PhotoCraftTheme theme;
        QVERIFY2(theme.watched().contains(own.path()), qPrintable(theme.watched().join(' ')));
        qunsetenv("PHOTOCRAFT_CONFIG_DIR");
        QVERIFY(photoCraftConfigFolder().endsWith(QStringLiteral("/photocraft")));
    }

    void thePanelFollowsPhotoCraftsOwnTheme() {
        using Choice = PhotoCraftTheme::Choice;
        const auto is = [](const Choice &choice, const char *theme, bool light) { return choice.theme == QLatin1String(theme) && choice.light == light; };
        QVERIFY(is(PhotoCraftTheme::choose({}, {}, false), "craft.artcraft", false)); // nothing said: PhotoCraft's default
        const QByteArray own = "[integrations]\nappearanceMode = \"light\"\n[interface]\nappearanceMode = \"dark\"\ndarkTheme = \"craft.pro\"\nlightTheme = \"craft.studio\"\n";
        QVERIFY(is(PhotoCraftTheme::choose(own, {}, false), "craft.pro", false)); // only [interface] counts
        QByteArray light = own;
        light.replace("appearanceMode = \"dark\"", "appearanceMode = \"light\"");
        QVERIFY(is(PhotoCraftTheme::choose(light, {}, false), "craft.studio", true));
        QByteArray system = own;
        system.replace("appearanceMode = \"dark\"", "appearanceMode = \"system\"");
        QVERIFY(is(PhotoCraftTheme::choose(system, {}, true), "craft.pro", false));
        QVERIFY(is(PhotoCraftTheme::choose(system, {}, false), "craft.studio", true));
        const QByteArray suite = R"({"suite": {"mode": "light", "theme": {"light": "craft.studio"}}})";
        QVERIFY(is(PhotoCraftTheme::choose({}, suite, false), "craft.studio", true)); // the suite's, when PhotoCraft says nothing
        QVERIFY(is(PhotoCraftTheme::choose("[interface]\nappearanceMode = \"light\"\n", suite, false), "craft.studio", true));
        QVERIFY(is(PhotoCraftTheme::choose("[interface]\nappearanceMode = \"light\"\nlightTheme = \"my.own\"\n", {}, false), "craft.pro", true)); // a user's theme
        QVERIFY(is(PhotoCraftTheme::choose("[interface] # PhotoCraft's look\nappearanceMode = \"light\"\n", {}, false), "craft.pro", true)); // a header's comment
        QVERIFY(is(PhotoCraftTheme::choose("[ interface ]\nappearanceMode = \"light\"\n", {}, false), "craft.pro", true));
        // A line of an array that spans lines is not a header, though it starts with [.
        const QByteArray spanning = "[interface]\nrecent = [\n[\"a\", \"]\"],\n[\"b\"], # [x\n]\nappearanceMode = \"light\"\n[other]\ndarkTheme = \"craft.pro\"\n";
        QVERIFY(is(PhotoCraftTheme::choose(spanning, {}, false), "craft.pro", true));
    }

    // The panel follows PhotoCraft's choice while it is open, even when PhotoCraft makes its config folder for the first time meanwhile.
    void thePanelFollowsAThemeChosenWhileItIsOpen() {
        QTemporaryDir home;
        const QByteArray saved = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", home.path().toUtf8());
        QVERIFY(QDir(home.path()).mkpath(QStringLiteral("ArtCraft/themes"))); // the suite's folder is there: only PhotoCraft's is missing
        const auto sorted = [](QStringList paths) {
            paths.sort();
            return paths;
        };
        const auto watched = [&](QStringList names) {
            for (QString &name : names)
                name = QDir::cleanPath(home.filePath(name));
            return sorted(names);
        };
        PhotoCraftTheme theme;
        QCOMPARE(theme.themeId(), QStringLiteral("craft.artcraft"));
        QCOMPARE(theme.look()->property("tooltipDelay").toInt(), 600); // PhotoCraft's tooltip wait (panel spec 4.2)
        QCOMPARE(sorted(theme.watched()), watched({{}, QStringLiteral("ArtCraft/themes")})); // the config folder itself, while photocraft/ is missing
        QVERIFY(QDir(home.path()).mkpath(QStringLiteral("photocraft")));
        QFile config(home.filePath(QStringLiteral("photocraft/config.toml")));
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write("[interface]\nappearanceMode = \"light\"\nlightTheme = \"craft.studio\"\n");
        config.close();
        QTRY_COMPARE(theme.themeId(), QStringLiteral("craft.studio"));
        QVERIFY(theme.light());
        // Once photocraft/ is there, the config folder itself is let go.
        QCOMPARE(sorted(theme.watched()),
                 watched({QStringLiteral("photocraft/config.toml"), QStringLiteral("photocraft"), QStringLiteral("ArtCraft/themes")}));
        if (saved.isNull())
            qunsetenv("XDG_CONFIG_HOME");
        else
            qputenv("XDG_CONFIG_HOME", saved);
    }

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
        const QList<Ev> look{Ev::Status, Ev::StatusFailed, Ev::NoCompanion, Ev::ActionChanged};
        const QList<QPair<Phase, QList<Ev>>> expected{
            {Phase::Checking, look},
            {Phase::Unavailable, look},
            {Phase::NotRunning, look + QList<Ev>{Ev::Launch}},
            {Phase::Starting, look + QList<Ev>{Ev::Launched, Ev::LaunchFailed}},
            {Phase::NoDocument, look},
            {Phase::NoSelection, look},
            {Phase::Ready, look + QList<Ev>{Ev::FillStart}},
            {Phase::Running, {Ev::FillStep, Ev::FillProgress, Ev::FillBadLine, Ev::FillEnd, Ev::CancelAsked}},
            // The variations wait for a choice: PhotoCraft is still read (the strip stays), another fill is not started, one answer to ask for is taken.
            {Phase::Choosing, {Ev::Status, Ev::StatusFailed, Ev::NoCompanion, Ev::ActionChanged, Ev::Settle}},
            {Phase::Settling, {Ev::ActionChanged, Ev::Settled}},
            {Phase::Finished, look},
        };
        const QList<Ev> all{Ev::Status, Ev::StatusFailed, Ev::NoCompanion, Ev::Launch, Ev::Launched, Ev::LaunchFailed,
                            Ev::FillStart, Ev::FillStep, Ev::FillProgress, Ev::FillBadLine, Ev::FillEnd, Ev::CancelAsked, Ev::ActionChanged,
                            Ev::Settle, Ev::Settled};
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

    void aSelectionIsNeededOrNotByTheChosenActionAndOnePlaceDecidesIt() {
        StatusReply picture = ready();
        picture.selection.reset();
        // The same status is NoSelection for an action that needs a selection and Ready for the ones that do not.
        QCOMPARE(phaseOfStatus(picture, Need::Required), Phase::NoSelection);
        QCOMPARE(phaseOfStatus(picture, Need::Optional), Phase::Ready);
        QCOMPARE(phaseOfStatus(picture, Need::None), Phase::Ready);
        picture.document.reset();
        QCOMPARE(phaseOfStatus(picture, Need::None), Phase::NoDocument); // a picture is always needed
        picture = ready();
        picture.selection.reset();
        State state = transition(inPhase(Phase::Checking), Event::ofStatus(picture));
        QCOMPARE(state.phase, Phase::NoSelection);
        // Choosing an action that needs none reads the last status again, with no new status, and back.
        state = transition(state, Event::ofNeed(Need::None));
        QCOMPARE(state.phase, Phase::Ready);
        QCOMPARE(state.need, Need::None);
        state = transition(state, Event::ofStatus(picture)); // the next status keeps the rule
        QCOMPARE(state.phase, Phase::Ready);
        state = transition(state, Event::ofNeed(Need::Required));
        QCOMPARE(state.phase, Phase::NoSelection);
        // Where there is no status to read the rule waits: the phase stays as it is.
        State off = inPhase(Phase::NotRunning);
        off = transition(off, Event::ofNeed(Need::Optional));
        QCOMPARE(off.phase, Phase::NotRunning);
        QCOMPARE(off.need, Need::Optional);
        off = transition(off, Event::ofStatus(picture));
        QCOMPARE(off.phase, Phase::Ready);
        // A run that is going keeps the rule it started with.
        state = transition(inPhase(Phase::Checking), Event::ofStatus(ready()));
        Request asked;
        asked.action = QStringLiteral("expand");
        asked.result = ResultKind::Grow;
        asked.inputs = {{QStringLiteral("side"), QStringLiteral("left")}, {QStringLiteral("amount"), QStringLiteral("50%")}};
        state = transition(state, Event::ofRequest(asked));
        QCOMPARE(state.phase, Phase::Running);
        QVERIFY(sameState(transition(state, Event::ofNeed(Need::None)), state));
        FillResult done;
        done.outcome = Outcome::Done;
        state = transition(state, Event::ofResult(done));
        QCOMPARE(state.last.request.action, QStringLiteral("expand")); // the result keeps what was asked
        QCOMPARE(state.last.request.inputs.size(), 2);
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
        QCOMPARE(state.last.outcome, Outcome::Done); // still shown: the first status after the end is the picture the run left
        state = transition(state, Event::ofStatus(ready()));
        QCOMPARE(state.last.outcome, Outcome::Done); // the same picture: still shown
        // The caption goes once the picture or its selection changes (spec 4.4 Done); a failure stays until it is dismissed or the next run.
        StatusReply moved = ready();
        moved.selection->x += 10;
        QCOMPARE(transition(state, Event::ofStatus(moved)).last.outcome, Outcome::None);
        StatusReply grown = ready();
        grown.document->width += 100;
        QCOMPARE(transition(state, Event::ofStatus(grown)).last.outcome, Outcome::None);
        State failed = state;
        failed.last = FillResult();
        failed.last.outcome = Outcome::Failed;
        failed.last.seen = true;
        QCOMPARE(transition(failed, Event::ofStatus(moved)).last.outcome, Outcome::Failed);
    }

    // A done line that made 3 variations, as the state sees it.
    static FillResult threeVariations() {
        FillResult done;
        done.outcome = Outcome::Done;
        done.layer = QStringLiteral("Generative Fill");
        done.variations.job = QStringLiteral("3fa9c1");
        for (int i = 1; i <= 3; ++i)
            done.variations.items.append({i, QStringLiteral("Fill 1 (%1 of 3)").arg(i), QStringLiteral("/p/preview-%1.png").arg(i), 6 + i});
        return done;
    }

    void aRunWithVariationsEndsInAChoiceAndEachAnswerSettlesIt() {
        State start = transition(inPhase(Phase::Checking), Event::ofStatus(ready()));
        Request asked;
        asked.action = QStringLiteral("fill");
        asked.count = 3;
        start = transition(start, Event::ofRequest(asked));
        QCOMPARE(start.phase, Phase::Running);
        // The progress says which variation the sampler is on.
        State state = transition(start, Event::ofProgress(2, 4, QString(), 2, 3));
        QCOMPARE(state.run.variation, 2);
        QCOMPARE(state.run.variations, 3);
        state = transition(state, Event::ofProgress(1, 4, QString())); // a line that says none keeps the pair
        QCOMPARE(state.run.variation, 2);
        // A done line with variations is a choice; one without (or with one) is the end, as before.
        State choosing = transition(state, Event::ofResult(threeVariations()));
        QCOMPARE(choosing.phase, Phase::Choosing);
        QCOMPARE(choosing.last.variations.items.size(), 3);
        QCOMPARE(choosing.last.variations.visible, 1);
        QCOMPARE(choosing.last.request.count, 3);
        FillResult plain = threeVariations();
        plain.variations.items.resize(1);
        QCOMPARE(transition(state, Event::ofResult(plain)).phase, Phase::Finished);
        FillResult failed;
        failed.outcome = Outcome::Failed;
        failed.variations = threeVariations().variations; // a failure is never a choice
        QCOMPARE(transition(state, Event::ofResult(failed)).phase, Phase::Finished);
        // While they wait: PhotoCraft is still read and the strip stays; another fill does not start.
        State read = transition(choosing, Event::ofStatus(StatusReply()));
        QCOMPARE(read.phase, Phase::Choosing);
        QVERIFY(!read.status.connected);
        QVERIFY(sameState(transition(choosing, Event::plain(Ev::FillStart)), choosing));
        // A pick: Settling, and the answer shows the other one.
        State settling = transition(choosing, Event::ofAsk({SettleKind::Pick, 2}));
        QCOMPARE(settling.phase, Phase::Settling);
        QCOMPARE(settling.settle.index, 2);
        SettleAnswer picked;
        picked.kind = SettleAnswer::Kind::Picked;
        picked.visible = 2;
        State again = transition(settling, Event::ofAnswer(picked));
        QCOMPARE(again.phase, Phase::Choosing);
        QCOMPARE(again.last.variations.visible, 2);
        // Keep one: the end, with what stays.
        SettleAnswer kept;
        kept.kind = SettleAnswer::Kind::Kept;
        kept.kept = {2};
        kept.layer = QStringLiteral("Fill 1");
        State end = transition(transition(again, Event::ofAsk({SettleKind::Keep, 2})), Event::ofAnswer(kept));
        QCOMPARE(end.phase, Phase::Finished);
        QCOMPARE(end.last.settled, Settled::Kept);
        QCOMPARE(end.last.keptIndex, 2);
        QCOMPARE(end.last.layer, QStringLiteral("Fill 1"));
        QVERIFY(end.last.variations.items.isEmpty());
        QCOMPARE(transition(end, Event::ofStatus(ready())).phase, Phase::Ready);
        // Keep all and Discard.
        kept.kept = {1, 2, 3};
        kept.layer = QStringLiteral("Generative Fill");
        end = transition(transition(choosing, Event::ofAsk({SettleKind::KeepAll, 0})), Event::ofAnswer(kept));
        QCOMPARE(end.last.settled, Settled::KeptAll);
        QCOMPARE(end.last.keptCount, 3);
        SettleAnswer discarded;
        discarded.kind = SettleAnswer::Kind::Discarded;
        end = transition(transition(choosing, Event::ofAsk({SettleKind::Discard, 0})), Event::ofAnswer(discarded));
        QCOMPARE(end.phase, Phase::Finished);
        QCOMPARE(end.last.settled, Settled::Discarded);
        // A refusal that says the document moved (or the job is gone) ends them with its words; any other leaves them as they were, with its words.
        SettleAnswer moved;
        moved.reason = QStringLiteral("The document changed since the fill.");
        moved.code = QStringLiteral("moved");
        end = transition(transition(choosing, Event::ofAsk({SettleKind::Keep, 1})), Event::ofAnswer(moved));
        QCOMPARE(end.phase, Phase::Finished);
        QCOMPARE(end.last.outcome, Outcome::Failed);
        QCOMPARE(end.last.reason, moved.reason);
        QVERIFY(end.last.variations.items.isEmpty());
        moved.code = QStringLiteral("unknown_job");
        QCOMPARE(transition(transition(choosing, Event::ofAsk({SettleKind::Discard, 0})), Event::ofAnswer(moved)).phase, Phase::Finished);
        SettleAnswer odd;
        odd.reason = QStringLiteral("There is no variation 9.");
        odd.code = QStringLiteral("bad_index");
        State left = transition(transition(choosing, Event::ofAsk({SettleKind::Pick, 2})), Event::ofAnswer(odd));
        QCOMPARE(left.phase, Phase::Choosing);
        QCOMPARE(left.last.variations.items.size(), 3);
        QCOMPARE(left.last.variations.problem, odd.reason);
        QVERIFY(transition(left, Event::ofAsk({SettleKind::Pick, 3})).last.variations.problem.isEmpty()); // the next ask clears it
        // The next fill, once it can start, clears it all.
        QVERIFY(transition(transition(end, Event::ofStatus(ready())), Event::ofRequest(asked)).last.variations.items.isEmpty());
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

    void aDoneLineWithVariationsListsThemAndAProgressLineSaysWhichOne() {
        const auto read = [](const char *line) { return parseFillLine(line); };
        FillLine line = read(R"({"event": "progress", "variation": 2, "variations": 3, "step": 1, "of": 4, "preview": "/p.png"})");
        QCOMPARE(line.event.variation, 2);
        QCOMPARE(line.event.variations, 3);
        QCOMPARE(line.event.at, 1);
        line = read(R"({"event": "progress", "variation": 4, "variations": 3, "step": 1, "of": 4, "preview": null})"); // a pair out of order is none
        QCOMPARE(line.kind, FillLine::Kind::Event);
        QCOMPARE(line.event.variations, 0);
        line = read(R"j({"event": "done", "layer": "Generative Fill", "document": null, "seconds": {"out": 0.7, "fugue": 31.2, "back": 0.9}, "job": "3fa9c1", "visible": 1,
            "variations": [{"index": 1, "layer": "Fill 1 (1 of 3)", "preview": "/c/preview-1.png", "seed": 7},
                           {"index": 2, "layer": "Fill 1 (2 of 3)", "preview": null, "seed": 4294967295},
                           {"index": 3, "layer": "Fill 1 (3 of 3)", "preview": "/c/preview-3.png", "seed": null}]})j");
        QCOMPARE(line.kind, FillLine::Kind::Event);
        const Variations &variations = line.event.result.variations;
        QCOMPARE(variations.job, QStringLiteral("3fa9c1"));
        QCOMPARE(variations.visible, 1);
        QCOMPARE(variations.items.size(), 3);
        QCOMPARE(variations.items.at(0).preview, QStringLiteral("/c/preview-1.png"));
        QCOMPARE(variations.items.at(0).seed, qint64(7));
        QCOMPARE(variations.items.at(1).seed, qint64(4294967295)); // a seed past 32 bits, as Fugue's random ones are, keeps the variations
        QVERIFY(variations.items.at(1).preview.isEmpty()); // a picture Fugue could not make
        QCOMPARE(variations.items.at(2).seed, qint64(-1));
        QCOMPARE(line.event.result.layer, QStringLiteral("Generative Fill"));
        // A list that is not whole is no list: the run is done all the same (its layers are in PhotoCraft).
        for (const char *bad : {R"("job": "j", "variations": "none")", R"("job": "", "variations": [{"index": 1, "layer": "a"}, {"index": 2, "layer": "b"}])",
                                R"("job": "j", "variations": [{"index": 1, "layer": "a"}, {"index": 3, "layer": "b"}])",
                                R"("job": "j", "variations": [{"index": 1, "layer": "a"}, {"index": 2, "layer": 5}])",
                                R"("job": "j", "variations": [{"index": 1, "layer": "a"}])", R"("variations": [{"index": 1, "layer": "a"}, {"index": 2, "layer": "b"}])"}) {
            line = read((QByteArray(R"({"event": "done", "layer": "G", "seconds": {}, )") + bad + "}").constData());
            QVERIFY2(line.kind == FillLine::Kind::Event && line.event.result.outcome == Outcome::Done && line.event.result.variations.items.isEmpty(), bad);
        }
    }

    void whatPickKeepAndDiscardPrintIsAnAnswerOrAReasonInWords() {
        SettleAnswer answer = parseSettle(R"({"event": "picked", "job": "j", "visible": 2})", 0, {});
        QCOMPARE(answer.kind, SettleAnswer::Kind::Picked);
        QCOMPARE(answer.visible, 2);
        answer = parseSettle(R"({"event": "kept", "job": "j", "kept": [1, 2, 3], "layer": "Generative Fill"})", 0, {});
        QCOMPARE(answer.kind, SettleAnswer::Kind::Kept);
        QCOMPARE(answer.kept, (QList<int>{1, 2, 3}));
        QCOMPARE(answer.layer, QStringLiteral("Generative Fill"));
        QCOMPARE(parseSettle(R"({"event": "discarded", "job": "j"})", 0, {}).kind, SettleAnswer::Kind::Discarded);
        answer = parseSettle(R"({"event": "failed", "reason": "The picture was changed in PhotoCraft.", "code": "moved"})", 1, {});
        QCOMPARE(answer.kind, SettleAnswer::Kind::Refused);
        QCOMPARE(answer.reason, QStringLiteral("The picture was changed in PhotoCraft."));
        QCOMPARE(answer.code, QStringLiteral("moved"));
        QVERIFY(answer.endsJob());
        QVERIFY(parseSettle(R"({"event": "failed", "reason": "x", "code": "unknown_job"})", 1, {}).endsJob());
        QVERIFY(!parseSettle(R"({"event": "failed", "reason": "x", "code": "bad_index"})", 1, {}).endsJob());
        QVERIFY(!parseSettle(R"({"event": "failed", "reason": "x", "code": "failed"})", 1, {}).endsJob());
        // Never nothing: what cannot be read is a refusal that leaves the variations as they were.
        for (const auto &[out, code, err] : {std::tuple<const char *, int, const char *>{"", 1, "Traceback: boom\n"}, {"", 0, ""}, {"kept", 0, ""},
                                             {R"({"event": "picked"})", 0, ""}, {R"({"event": "kept", "kept": []})", 0, ""},
                                             {R"({"event": "dancing"})", 0, ""}, {R"({"event": "picked", "visible": 2})", 3, ""}}) {
            answer = parseSettle(out, code, QString::fromLatin1(err));
            QVERIFY2(answer.kind == SettleAnswer::Kind::Refused && !answer.reason.isEmpty() && !answer.endsJob(), out);
        }
        QCOMPARE(parseSettle("", 1, QStringLiteral("Traceback: boom")).reason, QStringLiteral("Traceback: boom"));
    }

    void aRowThatTakesACountAndAnInputThatIsANumberAreRead() {
        QString why;
        auto rows = parseActions(R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "result": "layer", "count": {"max": 4},
             "inputs": [{"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true}]},
            {"name": "remove", "fugue_action": "remove", "selection": "required", "prompt": "none", "seed": true, "inputs": [], "result": "layer"},
            {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "document", "count": {"max": 1}}])", &why);
        QVERIFY2(rows, qPrintable(why));
        QCOMPARE(rows->at(0).countMax, 4);
        QCOMPARE(rows->at(1).countMax, 1); // no count key: the row makes one result
        QCOMPARE(rows->at(2).countMax, 1); // a maximum of 1 is no count
        const ActionInput &margin = rows->at(0).inputs.at(0);
        QVERIFY(margin.numeric && margin.advanced);
        QCOMPARE(margin.low, 0);
        QCOMPARE(margin.high, 50);
        const QList<ShownAction> shown = shownActions(*rows);
        QCOMPARE(shown.at(0).inputs.size(), 1);
        QCOMPARE(shown.at(0).inputs.at(0).label, QStringLiteral("Margin")); // the label column is 88 px
        QCOMPARE(shown.at(0).inputs.at(0).def, QStringLiteral("0"));
        QVERIFY(shown.at(0).inputs.at(0).numeric && shown.at(0).inputs.at(0).advanced && shown.at(0).inputs.at(0).choices.isEmpty());
        for (const char *bad : {R"("range": {"min": 5, "max": 1})", R"("range": {"min": 0})", R"("range": 5)", R"("advanced": "yes")"}) {
            QVERIFY2(!parseActions((QByteArray(R"([{"name": "fill", "fugue_action": "g", "selection": "required", "prompt": "none", "seed": true, "result": "layer",
                    "inputs": [{"name": "repaint_margin", "choices": [], )") + bad + "}]}]").constData(), &why), bad);
        }
        // An input that has no words here is left out, even a number (a newer companion may offer more).
        rows = parseActions(R"([{"name": "fill", "fugue_action": "g", "selection": "required", "prompt": "none", "seed": true, "result": "layer",
            "inputs": [{"name": "feather", "choices": [], "default": "6", "range": {"min": 0, "max": 50}}]}])", &why);
        QVERIFY2(rows, qPrintable(why));
        QVERIFY(shownActions(*rows).at(0).inputs.isEmpty());
    }

    void theListOfActionsIsReadStrictlyAndAWordItDoesNotKnowLeavesOneOut() {
        QString why;
        auto rows = parseActions(R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "inputs": [], "result": "layer"},
            {"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "none", "seed": true,
             "inputs": [{"name": "side", "choices": ["left", "right"], "default": "right"}, {"name": "amount", "choices": ["25%"], "default": null}], "result": "grow"},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "document"},
            {"name": "bounded", "fugue_action": "x", "selection": "bounds", "prompt": "none", "seed": false, "inputs": [], "result": "layer"},
            {"name": "novel", "fugue_action": "x", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "video"}
        ])", &why);
        QVERIFY2(rows, qPrintable(why));
        QCOMPARE(rows->size(), 3); // a selection or a result this version has no meaning for: the row is not for it
        QCOMPARE(rows->at(0).fugueAction, QStringLiteral("generative-fill"));
        QCOMPARE(rows->at(0).selection, Need::Required);
        QCOMPARE(rows->at(0).prompt, Need::Required);
        QVERIFY(rows->at(0).seed);
        QCOMPARE(rows->at(1).result, ResultKind::Grow);
        QCOMPARE(rows->at(1).inputs.size(), 2);
        QCOMPARE(rows->at(1).inputs.at(0).choices, (QStringList{"left", "right"}));
        QCOMPARE(rows->at(1).inputs.at(0).def, QStringLiteral("right"));
        QVERIFY(rows->at(1).inputs.at(1).def.isEmpty());
        QCOMPARE(rows->at(2).selection, Need::Optional);
        QCOMPARE(rows->at(2).result, ResultKind::Document);
        QVERIFY(parseActions("[]", &why) && parseActions("[]", &why)->isEmpty());
        // The keys of a method and of a choice that depends on it; an input without them is as before.
        rows = parseActions(R"([{"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "result": "document",
             "inputs": [{"name": "method", "choices": ["fast", "best"], "default": "fast", "fugue_actions": {"fast": "upscale", "best": "upscale-best-detail"}},
                        {"name": "scale", "choices": ["2x", "4x"], "default": "2x", "depends_on": {"input": "method", "choices": {"fast": ["2x", "4x"], "best": ["2x", "3x"]}}}]}])", &why);
        QVERIFY2(rows, qPrintable(why));
        QCOMPARE(rows->at(0).inputs.at(0).fugueActions.value("best"), QStringLiteral("upscale-best-detail"));
        QVERIFY(rows->at(0).inputs.at(0).follows.isEmpty() && rows->at(0).inputs.at(1).fugueActions.isEmpty());
        QCOMPARE(rows->at(0).inputs.at(1).follows, QStringLiteral("method"));
        QCOMPARE(rows->at(0).inputs.at(1).choicesBy.value("best"), (QStringList{"2x", "3x"}));
        const QList<ShownAction> shownMethod = shownActions(*rows);
        QCOMPARE(shownMethod.at(0).inputs.at(0).choices.at(1).text, QStringLiteral("Best detail"));
        QCOMPARE(shownMethod.at(0).inputs.at(1).choicesBy.value("best").at(1).text, QStringLiteral("3×"));
        for (const char *bad : {R"([{"name": "a", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": true, "result": "layer", "inputs": [{"name": "m", "choices": [], "fugue_actions": 3}]}])",
                                R"([{"name": "a", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": true, "result": "layer", "inputs": [{"name": "m", "choices": [], "depends_on": {"input": "x", "choices": {"a": "2x"}}}]}])"}) {
            why.clear();
            QVERIFY2(!parseActions(bad, &why), bad);
            QVERIFY2(!why.isEmpty(), bad);
        }
        for (const char *bad : {"", "not json", "{}", R"({"name": "fill"})", "[1]", R"([{"name": "fill"}])",
                                R"([{"name": "", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": true, "inputs": [], "result": "layer"}])",
                                R"([{"name": "a", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": "yes", "inputs": [], "result": "layer"}])",
                                R"([{"name": "a", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": true, "result": "layer"}])",
                                R"([{"name": "a", "fugue_action": "a", "selection": 1, "prompt": "none", "seed": true, "inputs": [], "result": "layer"}])",
                                R"([{"name": "a", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": true, "inputs": [{"name": "side"}], "result": "layer"}])",
                                R"([{"name": "a", "fugue_action": "a", "selection": "none", "prompt": "none", "seed": true, "inputs": [{"name": "side", "choices": [3]}], "result": "layer"}])"}) {
            why.clear();
            QVERIFY2(!parseActions(bad, &why), bad);
            QVERIFY2(!why.isEmpty(), bad);
        }
    }

    void fugueWordsEachActionAndHidesWhatItHasNoWordsFor() {
        const QList<ActionRow> rows = *parseActions(R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "inputs": [], "result": "layer"},
            {"name": "teleport", "fugue_action": "x", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "layer"},
            {"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "none", "seed": true,
             "inputs": [{"name": "side", "choices": ["left", "up", "bottom"], "default": "up"}, {"name": "mood", "choices": ["calm"], "default": "calm"},
                        {"name": "amount", "choices": ["10%"], "default": "10%"}], "result": "grow"},
            {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false,
             "inputs": [{"name": "scale", "choices": ["4x", "2x"], "default": "2x"}], "result": "document"},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"}
        ])", nullptr);
        const QList<ShownAction> shown = shownActions(rows);
        QStringList names;
        for (const ShownAction &action : shown)
            names << action.row.name;
        QCOMPARE(names, (QStringList{"fill", "expand", "cutout", "upscale"})); // an action with no words is hidden, the rest in Fugue's order (the bar's, then More's)
        QCOMPARE(shown.at(0).label, QStringLiteral("Generative fill"));
        QCOMPARE(shown.at(2).label, QStringLiteral("Remove background")); // the task bar's name
        QCOMPARE(shown.at(2).verb, QStringLiteral("Remove background")); // the primary says the same as the More menu
        // An input with no words, and a choice with no words, are left out; an input with no choice left is left out whole.
        QCOMPARE(shown.at(1).inputs.size(), 1);
        QCOMPARE(shown.at(1).inputs.first().name, QStringLiteral("side"));
        QCOMPARE(shown.at(1).inputs.first().choices.size(), 2);
        QCOMPARE(shown.at(1).inputs.first().choices.at(1).text, QStringLiteral("Bottom"));
        QCOMPARE(shown.at(1).inputs.first().def, QStringLiteral("left")); // the default was a choice Fugue cannot word: the first one stands
        QCOMPARE(shown.at(3).inputs.first().choices.at(0).text, QStringLiteral("4×"));
        QCOMPARE(shown.at(3).inputs.first().def, QStringLiteral("2x"));
        QCOMPARE(wordsOfChoice(QStringLiteral("side"), QStringLiteral("right"), true), QStringLiteral("right"));
        QVERIFY(wordsOfChoice(QStringLiteral("side"), QStringLiteral("up")).isEmpty());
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

    // The companion Fugue ships comes last, run by python3 of the search paths when that is 3.10 or newer.
    void theBundledCompanionComesLastAndNeedsPython310() {
        const auto python = [](const QString &folder, const char *says) { // a python3 that says its version and is nothing else
            QFile file(folder + QStringLiteral("/python3"));
            [&] { QVERIFY(file.open(QIODevice::WriteOnly)); }();
            file.write(QByteArray("#!/bin/sh\necho ") + says + "\n");
            file.close();
            file.setPermissions(file.permissions() | QFile::ExeUser);
        };
        const QString bundled = QStringLiteral("/opt/fugue/share/fugue/photocraft");
        QTemporaryDir bin;
        // No python3: said, not found.
        Lookup found = findCompanion({}, {}, {bin.path()}, bundled);
        QVERIFY(!found.found());
        QCOMPARE(found.source, Source::Bundled);
        QCOMPARE(found.problem, Problem::NoPython);
        // Nothing shipped here: the lookup ends at PATH, as it did.
        QCOMPARE(findCompanion({}, {}, {bin.path()}, {}).source, Source::Path);
        // Too old: which one it is.
        python(bin.path(), "3 9");
        found = findCompanion({}, {}, {bin.path()}, bundled);
        QVERIFY(!found.found());
        QCOMPARE(found.problem, Problem::OldPython);
        QCOMPARE(found.pythonVersion, QStringLiteral("3.9"));
        // Not asked again while the program is as it was: a file that changed is asked.
        QTest::qWait(20);
        python(bin.path(), "3 10");
        found = findCompanion({}, {}, {bin.path()}, bundled);
        QVERIFY(found.found());
        QCOMPARE(found.source, Source::Bundled);
        QCOMPARE(found.problem, Problem::None);
        QCOMPARE(found.argv.mid(0, 2), (QStringList{bin.filePath("python3"), QStringLiteral("-I")}));
        QCOMPARE(found.argv.mid(4), (QStringList{bundled, QStringLiteral("fugue_photocraft")})); // the folder, then the module: the one line to change
        QTest::qWait(20);
        python(bin.path(), "3 14");
        QVERIFY(findCompanion({}, {}, {bin.path()}, bundled).found());
        // Every other choice beats it, a companion on PATH included.
        const QString onPath = bin.filePath("fugue-photocraft");
        QVERIFY(QFile::copy(fake(), onPath));
        QVERIFY(QFile::setPermissions(onPath, QFile::permissions(onPath) | QFile::ExeUser));
        found = findCompanion({}, {}, {bin.path()}, bundled);
        QCOMPARE(found.source, Source::Path);
        QCOMPARE(found.argv, QStringList{onPath});
        QCOMPARE(findCompanion({}, fake(), {bin.path()}, bundled).source, Source::Setting);
    }

    void aMissingOrOldPythonIsSaidInOnePlainLine() {
        qunsetenv("FUGUE_PHOTOCRAFT");
        QTemporaryDir bin;
        PhotoCraftPanel panel;
        tune(panel);
        panel.setSearchPaths({bin.path()});
        panel.setBundledFolder(QStringLiteral("/opt/fugue/share/fugue/photocraft"));
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QCOMPARE(panel.statusLine(), QStringLiteral("Fugue cannot reach PhotoCraft"));
        QVERIFY(panel.statusDetails().startsWith(QStringLiteral("The PhotoCraft companion needs Python 3.10 or newer, and python3 was not found.")));
        QVERIFY(panel.statusHint().contains(QStringLiteral("Python 3.10")));
        QVERIFY(panel.statusDetails().contains(QStringLiteral("photocraft_companion"))); // a settings key is a machine's word: Details
        QVERIFY(!panel.canStart());
        QCOMPARE(panel.recheckText(), QStringLiteral("Try again"));
        QFile python(bin.filePath("python3"));
        QVERIFY(python.open(QIODevice::WriteOnly));
        python.write("#!/bin/sh\necho 3 8\n");
        python.close();
        python.setPermissions(python.permissions() | QFile::ExeUser);
        panel.refresh();
        SOON_VERIFY(panel.statusDetails().startsWith(QStringLiteral("The PhotoCraft companion needs Python 3.10 or newer, and python3 here is 3.8.")));
    }

    // --- the panel and a companion -----------------------------------------------------------------------------------------------

    void aReadyPictureIsNamedAndFugueIsToldWhichFugueItIs() {
        PhotoCraftPanel panel;
        tune(panel);
        QCOMPARE(panel.phase(), Phase::Checking);
        QCOMPARE(panel.phaseName(), QStringLiteral("checking"));
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.documentLine(), QStringLiteral("%1 · 200 × 330").arg(isolated(QStringLiteral("nook.jpg"))));
        QVERIFY(panel.statusLine().isEmpty()); // PhotoCraft can be used: no empty state
        QVERIFY(!panel.statusIsProblem());
        QVERIFY(m_scene->saw(QStringLiteral("status --json FUGUE_BIN=/opt/this/fugue"))); // this Fugue, not another on PATH
        QVERIFY(panel.canGenerate()); // Fill needs no words
        QVERIFY(panel.blocker().isEmpty());
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        QVERIFY(panel.canGenerate());
        // Hidden, it asks nothing more.
        panel.setActive(false);
        QTest::qWait(40); // a status already on its way may end
        const int asked = m_scene->started("status").size();
        QTest::qWait(100); // three polls of 30 ms go by
        QCOMPARE(m_scene->started("status").size(), asked);
    }

    void withoutACompanionTheWindowSaysSoAndFindsOneWhenItIsInstalled() {
        qunsetenv("FUGUE_PHOTOCRAFT");
        QTemporaryDir bin;
        PhotoCraftPanel panel;
        tune(panel);
        panel.setSearchPaths({bin.path()});
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QCOMPARE(panel.statusLine(), QStringLiteral("Fugue cannot reach PhotoCraft"));
        QCOMPARE(panel.statusHint(), QStringLiteral("The PhotoCraft companion is missing."));
        QVERIFY(panel.statusDetails().startsWith(QStringLiteral("The PhotoCraft companion is not installed.")));
        QVERIFY(panel.statusIsProblem());
        QVERIFY(panel.statusDetails().contains(QStringLiteral("fugue-photocraft")));
        QVERIFY(panel.statusDetails().contains(QStringLiteral("photocraft_companion")));
        QVERIFY(panel.statusDetails().contains(QStringLiteral("FUGUE_PHOTOCRAFT")));
        QVERIFY(!panel.statusHint().contains(QStringLiteral("FUGUE_PHOTOCRAFT"))); // raw names only under Details
        QVERIFY(!panel.canStart());
        QVERIFY(!panel.canGenerate());
        QVERIFY(panel.companion().isEmpty());
        // Named, and not there: said as it is.
        qputenv("FUGUE_PHOTOCRAFT", "/nowhere/fugue-photocraft");
        SOON_VERIFY(panel.statusDetails().startsWith(QStringLiteral("FUGUE_PHOTOCRAFT names “/nowhere/fugue-photocraft”, which is not there.")));
        qunsetenv("FUGUE_PHOTOCRAFT");
        // Installed while the window is open.
        const QString installed = bin.filePath("fugue-photocraft");
        QVERIFY(QFile::copy(fake(), installed));
        QVERIFY(QFile::setPermissions(installed, QFile::permissions(installed) | QFile::ExeUser));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.companion(), installed);
    }

    void theSettingNamesTheCompanionWhenTheEnvironmentDoesNot() {
        qunsetenv("FUGUE_PHOTOCRAFT");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setSearchPaths({QTemporaryDir().path()});
        panel.setSettingCommand([] { return fake(); });
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void aStatusIsNeverAskedForWhileAnotherIsBeingRead() {
        m_scene->write("status.delay", "0.1");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setPollInterval(10);
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        SOON_VERIFY(m_scene->started("status").size() >= 3); // polls that would overlap a slow status have had the time to
        // Every start of a status has its end before the next start (`doors`, which runs as long as the window, is not a status).
        int open = 0, most = 0, starts = 0;
        for (const QString &line : m_scene->calls()) {
            if (line.section(' ', 2, 2) != QLatin1String("status"))
                continue;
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
        SOON_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QVERIFY2(panel.statusDetails().startsWith(QStringLiteral("PhotoCraft could not be asked: The status is not JSON")), qPrintable(panel.statusDetails()));
        m_scene->write("status.json", "{}");
        SOON_VERIFY(panel.statusDetails().contains(QStringLiteral("\"connected\"")));
        m_scene->write("status.exit", "3");
        m_scene->write("status.err", "Traceback: the control port refused\n");
        SOON_COMPARE(panel.statusDetails(), QStringLiteral("PhotoCraft could not be asked: Traceback: the control port refused"));
        QCOMPARE(panel.statusHint(), QStringLiteral("PhotoCraft did not answer.")); // the traceback is only under Details
        m_scene->remove("status.exit");
        m_scene->remove("status.err");
        m_scene->remove("status.json");
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void startPhotoCraftLaunchesItAndThenReadsItsStatus() {
        m_scene->write("down", "");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("not-running"));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft is not open"));
        QVERIFY(panel.canStart() && !panel.starting());
        QVERIFY(panel.statusIsProblem());
        QCOMPARE(panel.statusHint(), QStringLiteral("Fugue works on the picture open in PhotoCraft."));
        QVERIFY(panel.statusDetails().isEmpty());
        QVERIFY(panel.recheckText().isEmpty()); // Start PhotoCraft is the way
        QCOMPARE(panel.blocker(), QStringLiteral("Start PhotoCraft first."));
        // The window words each code itself (spec 4.4). Start PhotoCraft only while it is not running; while it runs, Check again. The
        // companion's reason, a machine's words, is only ever under Details.
        const auto answer = [&](const QString &code, const QString &reason) {
            m_scene->write("status.json", QStringLiteral(R"({"connected": false, "version": "0.19.0", "reason": "%2", "code": "%1"})").arg(code, reason));
            panel.refresh();
            SOON_COMPARE(panel.state().status.code, code);
        };
        const auto says = [&](const QString &title, const QString &hint, const QString &details, bool start) {
            QCOMPARE(panel.statusLine(), title);
            QCOMPARE(panel.statusHint(), hint);
            QCOMPARE(panel.statusDetails(), details);
            QCOMPARE(panel.canStart(), start);
            QCOMPARE(panel.recheckText(), start ? QString() : QStringLiteral("Check again"));
        };
        answer(QStringLiteral("not_launched"), QStringLiteral("Any words, run `fugue-photocraft launch` or others."));
        says(QStringLiteral("PhotoCraft is not open"), QStringLiteral("Fugue works on the picture open in PhotoCraft."), {}, true);
        answer(QStringLiteral("not_answering"), QStringLiteral("PhotoCraft did not answer in time."));
        says(QStringLiteral("PhotoCraft is not answering"), QStringLiteral("PhotoCraft is open but did not answer Fugue."),
             QStringLiteral("PhotoCraft did not answer in time."), false);
        answer(QStringLiteral("unsupported_version"), QStringLiteral("PhotoCraft 0.19.0 is not supported: use 0.23."));
        says(QStringLiteral("Fugue does not work with this PhotoCraft"), QStringLiteral("This is PhotoCraft 0.19.0. Update PhotoCraft, or update Fugue."),
             QStringLiteral("PhotoCraft 0.19.0 is not supported: use 0.23."), false);
        answer(QStringLiteral("refused"), QStringLiteral("PhotoCraft refused the control token: bad."));
        says(QStringLiteral("PhotoCraft turned Fugue away"), QStringLiteral("PhotoCraft did not let Fugue work on the picture."),
             QStringLiteral("PhotoCraft refused the control token: bad."), false);
        // PhotoCraft 0.24 has no switch for agents in its window on Linux: the words name the file and the line, and Fugue never writes it.
        answer(QStringLiteral("agent_link_off"), QStringLiteral("PhotoCraft is open but is not letting other programs in."));
        QCOMPARE(panel.statusLine(), QStringLiteral("PhotoCraft has not let Fugue in"));
        QVERIFY2(panel.statusHint().startsWith(QStringLiteral("Close PhotoCraft, set connectAgents = true in the [integrations] section of ")), qPrintable(panel.statusHint()));
        QVERIFY(panel.statusHint().contains(QStringLiteral("photocraft/config.toml")));
        QVERIFY(panel.statusDetails().isEmpty());
        QVERIFY(!panel.canStart());
        QCOMPARE(panel.recheckText(), QStringLiteral("Check again"));
        panel.start(); // never while PhotoCraft runs
        QCOMPARE(panel.phaseName(), QStringLiteral("not-running"));
        // An unknown code, or none (an older companion): plain words, the reason under Details.
        answer(QStringLiteral("something_new"), QStringLiteral("A thing this Fugue has no words for."));
        says(QStringLiteral("PhotoCraft turned Fugue away"), QStringLiteral("PhotoCraft did not let Fugue work on the picture."),
             QStringLiteral("A thing this Fugue has no words for."), false);
        m_scene->write("status.json", R"({"connected": false, "reason": "Old companion words."})");
        panel.refresh();
        SOON_COMPARE(panel.statusLine(), QStringLiteral("PhotoCraft is not open"));
        QVERIFY(panel.canStart());
        m_scene->remove("status.json");
        m_scene->write("launch.delay", "0.2");
        panel.start();
        QCOMPARE(panel.phaseName(), QStringLiteral("starting"));
        QCOMPARE(panel.statusLine(), QStringLiteral("Starting PhotoCraft…"));
        QVERIFY(panel.starting());
        panel.start(); // pressed twice: one launch
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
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
        SOON_COMPARE(panel.phaseName(), QStringLiteral("not-running"));
        panel.start();
        SOON_COMPARE(panel.statusLine(), QStringLiteral("PhotoCraft did not start"));
        QCOMPARE(panel.statusHint(), QStringLiteral("Fugue could not open PhotoCraft."));
        QCOMPARE(panel.statusDetails(), QStringLiteral("PhotoCraft is already running. Close it first."));
        const int asked = m_scene->started("status").size();
        SOON_VERIFY(m_scene->started("status").size() > asked + 1); // the polls go on and say the same
        QCOMPARE(panel.statusDetails(), QStringLiteral("PhotoCraft is already running. Close it first."));
        QVERIFY(panel.canStart());
        m_scene->remove("launch.exit");
        m_scene->remove("launch.json");
        panel.start();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void withoutAPictureOrASelectionTheStatusSaysWhatIsMissing() {
        m_scene->write("status.json", R"({"connected": true, "version": "0.23.1", "document": null, "selection": null, "reason": "There is no document."})");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("no-document"));
        QCOMPARE(panel.documentLine(), QStringLiteral("no picture open"));
        QCOMPARE(panel.blocker(), QStringLiteral("Open a picture in PhotoCraft."));
        m_scene->write("status.json", R"({"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 9, "height": 9}, "selection": null,
                                         "reason": "There is no selection. Select an area in PhotoCraft first."})");
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("no-selection"));
        QCOMPARE(panel.documentLine(), QStringLiteral("%1 · no selection").arg(isolated(QStringLiteral("nook.jpg"))));
        QCOMPARE(panel.blocker(), QStringLiteral("Select an area in PhotoCraft."));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(!panel.generate());
        QVERIFY(m_scene->started("run").isEmpty());
    }

    void aFillShowsItsStatesItsFramesAndItsResult() {
        const QString frame = m_scene->dir.filePath("frame1.png");
        QImage picture(64, 48, QImage::Format_RGB32);
        picture.fill(Qt::darkGreen);
        QVERIFY(picture.save(frame));
        m_scene->write("fill.script", QStringLiteral(R"({"event": "state", "state": "handing_out"}
{"event": "state", "state": "generating"}
{"event": "progress", "step": 1, "of": 4, "preview": "%1"}
until %2
rm %1
until %3
{"event": "progress", "step": 2, "of": null, "preview": "%1"}
this line is not JSON
until %4
{"event": "state", "state": "handing_back"}
until %5
{"event": "done", "layer": "Fill", "seconds": {"out": 0.9, "fugue": 4.5, "back": 0.7}}
)").arg(frame, m_scene->gate(1), m_scene->gate(2), m_scene->gate(3), m_scene->gate(4)));
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        QSignalSpy ended(&panel, &PhotoCraftPanel::finished);
        QVERIFY(panel.generate());
        QCOMPARE(panel.phaseName(), QStringLiteral("running"));
        QVERIFY(panel.running() && !panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("A run is going."));
        QCOMPARE(panel.runWords(), QStringLiteral("Sending the picture…"));
        QCOMPARE(panel.progress(), qreal(-1));
        SOON_COMPARE(panel.runWords(), QStringLiteral("Fugue is working · step 1 of 4"));
        QCOMPARE(panel.progress(), qreal(0.25));
        m_scene->open(1); // the companion's file goes
        // The frame was taken when its line came: the companion's file is gone, ours is not, and it is the same picture.
        SOON_VERIFY(!QFileInfo::exists(frame));
        QVERIFY(panel.preview().isLocalFile());
        const QImage kept(panel.preview().toLocalFile());
        QCOMPARE(kept.size(), picture.size());
        QCOMPARE(kept.pixel(3, 3), picture.pixel(3, 3));
        m_scene->open(2);
        // The second frame has a count that is not known and a picture that is gone: no step is said and the last picture stays, no error.
        SOON_COMPARE(panel.runWords(), QStringLiteral("Fugue is working…"));
        QCOMPARE(panel.progress(), qreal(-1));
        QVERIFY(QFileInfo::exists(panel.preview().toLocalFile()));
        // A line that is not an event is shown, and the fill goes on.
        SOON_VERIFY(panel.problem().contains(QStringLiteral("this line is not JSON")));
        QCOMPARE(panel.phaseName(), QStringLiteral("running"));
        m_scene->open(3);
        SOON_COMPARE(panel.runWords(), QStringLiteral("Placing the result…"));
        m_scene->open(4);
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QCOMPARE(ended.count(), 1);
        QCOMPARE(ended.first().first().toString(), QStringLiteral("done"));
        QCOMPARE(panel.resultText(), QStringLiteral("Added a layer · 6.1\u00A0s"));
        QVERIFY(!panel.running());
        QVERIFY(panel.preview().isEmpty());
        // It is read again at once, and the result stays through it.
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.resultKind(), QStringLiteral("done"));
        // What was asked: the prompt and no seed (it is random), this Fugue.
        QCOMPARE(m_scene->started("run").size(), 1);
        QVERIFY2(m_scene->started("run").first().startsWith(QStringLiteral("run fill --prompt a tall potted fern --json FUGUE_BIN=/opt/this/fugue")),
                 qPrintable(m_scene->started("run").first()));
    }

    // A run of three variations as the companion prints it: each variation's frames, then the done line with the job and the pictures.
    QStringList makeThreeVariations(bool slow = false) {
        QStringList previews;
        for (int i = 1; i <= 3; ++i) {
            QImage picture(80, 60, QImage::Format_RGB32);
            picture.fill(QColor::fromHsv(i * 100, 200, 200));
            const QString file = m_scene->dir.filePath(QStringLiteral("preview-%1.png").arg(i));
            if (!picture.save(file))
                QTest::qFail("a picture was not saved", __FILE__, __LINE__);
            previews << file;
        }
        // `slow` holds each variation's frame until the test opens a gate (1, 2 and 3 in turn), so it can read the words of it.
        const auto pause = [&](int n) { return slow ? QStringLiteral("until %1\n").arg(m_scene->gate(n)) : QString(); };
        m_scene->write("fill.script", QStringLiteral(R"j({"event": "state", "state": "generating"}
{"event": "progress", "variation": 1, "variations": 3, "step": 1, "of": 2, "preview": null}
)j") + pause(1) + QStringLiteral(R"j({"event": "progress", "variation": 2, "variations": 3, "step": 1, "of": 2, "preview": null}
)j") + pause(2) + QStringLiteral(R"j({"event": "progress", "variation": 3, "variations": 3, "step": 2, "of": 2, "preview": null}
)j") + pause(3) + QStringLiteral(R"j({"event": "state", "state": "handing_back"}
{"event": "done", "layer": "Generative Fill", "document": null, "seconds": {"out": 0.7, "fugue": 31.2, "back": 0.9}, "job": "3fa9c1", "visible": 1, "variations": [{"index": 1, "layer": "Fill 1 (1 of 3)", "preview": "%1", "seed": 7}, {"index": 2, "layer": "Fill 1 (2 of 3)", "preview": "%2", "seed": 8}, {"index": 3, "layer": "Fill 1 (3 of 3)", "preview": "%3", "seed": 9}]}
)j").arg(previews.at(0), previews.at(1), previews.at(2)));
        return previews;
    }

    // The panel after a 3-variation run of Fill, waiting for a choice.
    void runThreeVariations(PhotoCraftPanel &panel) {
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        panel.setVariationCount(3);
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("choosing"));
    }

    void onlyARowThatTakesACountOffersVariationsAndTheCountIsSentWhenAboveOne() {
        makeThreeVariations();
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.showsVariations());
        QCOMPARE(panel.variationCount(), 1); // one, as before, until it is changed
        panel.setVariationCount(5); // not a count the row takes
        panel.setVariationCount(0);
        QCOMPARE(panel.variationCount(), 1);
        panel.setVariationCount(3);
        QCOMPARE(panel.variationCount(), 3);
        panel.selectAction(QStringLiteral("remove"));
        QVERIFY(!panel.showsVariations());
        QCOMPARE(panel.variationCount(), 1); // another row has none, whatever was chosen for Fill
        panel.setVariationCount(2);
        QCOMPARE(panel.variationCount(), 1);
        panel.selectAction(QStringLiteral("fill"));
        QCOMPARE(panel.variationCount(), 3); // and Fill has what was chosen
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("choosing"));
        QVERIFY2(m_scene->started("run").first().startsWith(QStringLiteral("run fill --prompt a fern --count 3 --json ")), qPrintable(m_scene->started("run").first()));
    }

    void aSingleResultIsAsItWasWhateverTheCountOfAnotherRowOrWithoutCount() {
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready")); // no choice, no strip
        QVERIFY(!panel.deciding() && panel.variationRows().isEmpty());
        QVERIFY2(m_scene->started("run").first().startsWith(QStringLiteral("run fill --prompt a fern --json ")), qPrintable(m_scene->started("run").first())); // no --count
        QCOMPARE(panel.resultText(), QStringLiteral("Added a layer · 3.0\u00A0s"));
    }

    void theRepaintMarginIsSentOnlyWhenItIsNotTheDefaultAndOnlyAsANumberInRange() {
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        const auto margin = [&panel] {
            for (const QVariant &input : panel.inputs())
                if (input.toMap().value("name").toString() == QLatin1String("repaint_margin"))
                    return input.toMap().value("current").toString();
            return QString();
        };
        QCOMPARE(margin(), QStringLiteral("0"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("51")); // out of range
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("-1"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("2.5"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("lots"));
        QCOMPARE(margin(), QStringLiteral("0"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("20"));
        QCOMPARE(margin(), QStringLiteral("20"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run fill --prompt a fern --input repaint_margin=20 --json ")), qPrintable(m_scene->started("run").last()));
        // Remove has it too, with its own value; back to the default sends nothing.
        panel.selectAction(QStringLiteral("remove"));
        QCOMPARE(margin(), QStringLiteral("0"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("50"));
        m_scene->write("remove.script", R"({"event": "done", "layer": "Removed", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(m_scene->started("run").last().contains(QStringLiteral("--input repaint_margin=50 --json")), qPrintable(m_scene->started("run").last()));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("0"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(!m_scene->started("run").last().contains(QStringLiteral("repaint_margin")), qPrintable(m_scene->started("run").last()));
    }

    void aRunOfVariationsSaysWhichOneItIsOnAndEndsInAStripOfThem() {
        const QStringList previews = makeThreeVariations(true);
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        panel.setVariationCount(3);
        QSignalSpy ended(&panel, &PhotoCraftPanel::finished);
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.runWords(), QStringLiteral("Variation 1 of 3 · step 1 of 2"));
        QCOMPARE(panel.progress(), qreal(0.5 / 3)); // the share of all three, so the bar never goes back
        m_scene->open(1);
        SOON_COMPARE(panel.runWords(), QStringLiteral("Variation 2 of 3 · step 1 of 2"));
        QCOMPARE(panel.progress(), qreal(1.5 / 3));
        m_scene->open(2);
        SOON_COMPARE(panel.runWords(), QStringLiteral("Variation 3 of 3 · step 2 of 2"));
        QCOMPARE(panel.progress(), qreal(1));
        m_scene->open(3);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("choosing"));
        QCOMPARE(ended.count(), 1);
        QCOMPARE(ended.first().first().toString(), QStringLiteral("done"));
        // The strip: three pictures (copies, so the companion's own files going does not matter), the first shown, the seeds in the tips.
        QVERIFY(panel.deciding() && !panel.settling() && !panel.running());
        QCOMPARE(panel.resultKind(), QString()); // the strip says it
        QCOMPARE(panel.variationsTitle(), QStringLiteral("Variation 1 of 3"));
        const QVariantList rows = panel.variationRows();
        QCOMPARE(rows.size(), 3);
        for (int i = 0; i < 3; ++i) {
            const QVariantMap row = rows.at(i).toMap();
            QCOMPARE(row.value("index").toInt(), i + 1);
            QCOMPARE(row.value("shown").toBool(), i == 0);
            QCOMPARE(row.value("tip").toString(), QStringLiteral("Variation %1 of 3 · seed %2").arg(i + 1).arg(7 + i));
            const QString copy = row.value("preview").toUrl().toLocalFile();
            QVERIFY(!copy.isEmpty() && copy != previews.at(i));
            QCOMPARE(QImage(copy).pixel(5, 5), QImage(previews.at(i)).pixel(5, 5));
        }
        QCOMPARE(rows.at(0).toMap().value("name").toString(), QStringLiteral("Variation 1 of 3, shown"));
        // Generate waits for the choice, in words, and the form does not start another run.
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Keep or discard the variations first."));
        QVERIFY(!panel.generate());
        QCOMPARE(m_scene->started("run").size(), 1);
        // PhotoCraft is still read while they wait (the poll runs while the window is shown), and the strip stays through it.
        panel.setActive(true);
        const int statuses = m_scene->started("status").size();
        SOON_VERIFY(m_scene->started("status").size() > statuses);
        QCOMPARE(panel.phaseName(), QStringLiteral("choosing"));
    }

    void aClickPicksKeepsOneKeepsAllOrDiscardsAndEachEndsTheStripButAPick() {
        makeThreeVariations();
        PhotoCraftPanel panel;
        tune(panel);
        runThreeVariations(panel);
        QStringList pictures;
        for (const QVariant &row : panel.variationRows())
            pictures << row.toMap().value("preview").toUrl().toLocalFile();
        // A pick shows the other one in PhotoCraft; the strip stays and marks it.
        panel.pickVariation(2);
        QCOMPARE(panel.phaseName(), QStringLiteral("settling"));
        QCOMPARE(panel.settleWords(), QStringLiteral("Showing variation 2…"));
        QCOMPARE(panel.blocker(), QStringLiteral("Working on the variations…"));
        panel.pickVariation(3); // one at a time
        SOON_COMPARE(panel.phaseName(), QStringLiteral("choosing"));
        QCOMPARE(m_scene->started("pick").size(), 1);
        QVERIFY2(m_scene->started("pick").first().startsWith(QStringLiteral("pick 3fa9c1 2 --json ")), qPrintable(m_scene->started("pick").first()));
        QCOMPARE(panel.variationsTitle(), QStringLiteral("Variation 2 of 3"));
        QVERIFY(panel.variationRows().at(1).toMap().value("shown").toBool() && !panel.variationRows().at(0).toMap().value("shown").toBool());
        panel.pickVariation(2); // the one shown: nothing to ask
        panel.pickVariation(7); // none
        QCOMPARE(m_scene->started("pick").size(), 1);
        // Keep keeps the shown one: one layer, said in words, and the pictures go.
        panel.keepVariation();
        SOON_VERIFY(!panel.deciding()); // Finished, and read again at once
        QVERIFY2(m_scene->started("keep").first().startsWith(QStringLiteral("keep 3fa9c1 2 --json ")), qPrintable(m_scene->started("keep").first()));
        QCOMPARE(panel.resultKind(), QStringLiteral("done"));
        QCOMPARE(panel.resultText(), QStringLiteral("Kept variation 2 as the layer “%1”.").arg(isolated(QStringLiteral("Fill 1"))));
        QVERIFY(!panel.deciding() && panel.variationRows().isEmpty() && panel.variationsTitle().isEmpty());
        for (const QString &file : pictures)
            QVERIFY(!QFileInfo::exists(file));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready")); // read again; the result stays
        QCOMPARE(panel.resultKind(), QStringLiteral("done"));
        // Keep all.
        runThreeVariations(panel);
        panel.keepAllVariations();
        SOON_VERIFY(!panel.deciding()); // Finished, and read again at once
        QVERIFY2(m_scene->started("keep").last().startsWith(QStringLiteral("keep 3fa9c1 all --json ")), qPrintable(m_scene->started("keep").last()));
        QCOMPARE(panel.resultText(), QStringLiteral("Kept all 3 variations in the group “%1”.").arg(isolated(QStringLiteral("Generative Fill"))));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        // Discard.
        runThreeVariations(panel);
        panel.discardVariations();
        QCOMPARE(panel.settleWords(), QStringLiteral("Discarding the variations…"));
        SOON_VERIFY(!panel.deciding()); // Finished, and read again at once
        QVERIFY2(m_scene->started("discard").first().startsWith(QStringLiteral("discard 3fa9c1 --json ")), qPrintable(m_scene->started("discard").first()));
        QCOMPARE(panel.resultText(), QStringLiteral("Discarded the variations. The picture is as it was."));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        // And with the strip gone, a new run starts.
        QVERIFY(panel.canGenerate());
    }

    void aRefusalBecauseThePictureMovedEndsTheStripInWordsAndAnyOtherLeavesItAsItWas() {
        makeThreeVariations();
        PhotoCraftPanel panel;
        tune(panel);
        runThreeVariations(panel);
        // Not a variation the companion has: its words, the strip stays and can still be used.
        m_scene->write("pick.json", R"({"event": "failed", "reason": "There is no variation 9.", "code": "bad_index"})");
        m_scene->write("pick.exit", "1");
        panel.pickVariation(2);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("choosing"));
        QCOMPARE(panel.variationsProblem(), QStringLiteral("There is no variation 9."));
        QCOMPARE(panel.variationsTitle(), QStringLiteral("Variation 1 of 3")); // nothing was shown
        QCOMPARE(panel.variationRows().size(), 3);
        // The picture was changed in PhotoCraft: the same words on the result, no strip, and Generate goes on.
        m_scene->write("keep.json", R"({"event": "failed", "reason": "The picture was changed since the fill, so Fugue leaves it alone.", "code": "moved"})");
        m_scene->write("keep.exit", "1");
        panel.keepVariation();
        SOON_VERIFY(!panel.deciding()); // Finished, and read again at once
        QCOMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.resultText(), QStringLiteral("The picture was changed since the fill, so Fugue leaves it alone."));
        QVERIFY(!panel.deciding() && panel.variationRows().isEmpty() && panel.variationsProblem().isEmpty());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.canGenerate());
        // The job is gone (ended or a day old): the same.
        m_scene->remove("keep.json");
        m_scene->remove("keep.exit");
        runThreeVariations(panel);
        m_scene->write("discard.json", R"({"event": "failed", "reason": "There is no job 3fa9c1.", "code": "unknown_job"})");
        m_scene->write("discard.exit", "1");
        panel.discardVariations();
        SOON_VERIFY(!panel.deciding()); // Finished, and read again at once
        QCOMPARE(panel.resultText(), QStringLiteral("There is no job 3fa9c1."));
    }

    void aFixedSeedIsSentAndTheNextFillClearsTheLastResult() {
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        panel.setSeedText(QStringLiteral("1234"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(m_scene->started("run").first().contains(QStringLiteral("run fill --prompt a fern --seed 1234 --json")));
        m_scene->write("fill.script", "{\"event\": \"state\", \"state\": \"generating\"}\nwait\n"); // a fill that goes on until it is cancelled
        QVERIFY(panel.generate());
        QCOMPARE(panel.resultKind(), QString()); // the last result goes when the next fill starts
        SOON_COMPARE(panel.runWords(), QStringLiteral("Fugue is working…")); // it is up, and listens for the cancel
        panel.cancel();
        SOON_COMPARE(panel.resultKind(), QStringLiteral("cancelled"));
    }

    void cancelSendsSigintAndTheFillSaysItWasCancelled() {
        m_scene->write("fill.script", R"({"event": "state", "state": "generating"}
wait
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.cancel(); // nothing goes: nothing to cancel
        QVERIFY(!panel.cancelling());
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.runWords(), QStringLiteral("Fugue is working…"));
        panel.cancel();
        QVERIFY(panel.cancelling());
        QCOMPARE(panel.runWords(), QStringLiteral("Cancelling…"));
        panel.cancel(); // once
        SOON_COMPARE(panel.resultKind(), QStringLiteral("cancelled"));
        QCOMPARE(panel.resultText(), QStringLiteral("Cancelled. The picture is as it was."));
        QVERIFY(m_scene->saw(QStringLiteral("interrupted")));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    void aFillThatEndsWithNoEndingLineFailsInTheCompanionsWords() {
        m_scene->write("fill.script", "stderr fugue-photocraft: error: --prompt needs a value\nexit 2\n");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.resultText(), QStringLiteral("fugue-photocraft: error: --prompt needs a value"));
        // The message's first line is plain words; what a program printed is only under Details.
        QCOMPARE(panel.failureLine(), QStringLiteral("Generative fill did not finish."));
        QCOMPARE(panel.failureDetails(), QStringLiteral("fugue-photocraft: error: --prompt needs a value"));
        QVERIFY(panel.savedTo().isEmpty());
        m_scene->write("fill.script", "exit 4\n");
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultText(), QStringLiteral("The companion ended with code 4 and no result."));
    }

    void aCompanionThatCannotRunIsSaid() {
        const QString broken = m_scene->dir.filePath("broken");
        m_scene->write("broken", "this is not a program\n");
        QVERIFY(QFile::setPermissions(broken, QFile::permissions(broken) | QFile::ExeUser));
        qputenv("FUGUE_PHOTOCRAFT", broken.toUtf8());
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QVERIFY2(panel.statusDetails().startsWith(QStringLiteral("PhotoCraft could not be asked: ")), qPrintable(panel.statusDetails()));
        QCOMPARE(panel.statusHint(), QStringLiteral("PhotoCraft did not answer.")); // it is there: there is nothing to install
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
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.resultText(), QStringLiteral("The picture changed while Fugue worked."));
        QCOMPARE(panel.savedTo(), kept);
        panel.showSavedFile();
        QCOMPARE(opened, QList<QUrl>{QUrl::fromLocalFile(m_scene->dir.path())});
        // The run finished and only the paste was refused (the companion's not_pasted): its words, never "did not finish"; the path under Details.
        m_scene->write("fill.script", QStringLiteral(R"({"event": "failed", "reason": "Fugue's result is ready, but the picture changed size, so it was not pasted. Fugue's result is kept in %1.", "saved_to": "%1", "code": "not_pasted"}
)").arg(kept));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.failureLine(), QStringLiteral("Fugue's result is ready, but the picture changed size, so it was not pasted."));
        QCOMPARE(panel.failureDetails(), QStringLiteral("Fugue's result is kept in %1.\nCode: not_pasted").arg(kept));
    }

    // A Fill that no model here can run (Fugue names a host that lacked the file instead, canvas_act_outcome): the line is the same for several
    // codes, so Details carries Fugue's code with its words, and they can be told apart.
    void aFailuresDetailsCarryFuguesCode() {
        // An ordinary literal: in a raw string, moc reads the \" as code and drops every slot after it (#617).
        m_scene->write("fill.script", "{\"event\": \"failed\", \"reason\": \"No model on this computer can run Generative fill. (0 of 2 run(s) finished.) "
                                      "(the model file \\\"qwen3/Qwen3-4B-Q8_0.gguf\\\" of 4280404704 bytes is not under /home/x/fugue-models)\", "
                                      "\"saved_to\": null, \"code\": \"model_missing\"}\n");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.failureLine(), QStringLiteral("Generative fill did not finish. No model on this computer can run Generative fill."));
        QCOMPARE(panel.failureDetails(), QStringLiteral("(0 of 2 run(s) finished.) (the model file \"qwen3/Qwen3-4B-Q8_0.gguf\" of 4280404704 bytes is not under "
                                                        "/home/x/fugue-models)\nCode: model_missing"));
    }

    // Every failure's first line is plain words (owner's test, 2026-12-08: a raw `FUGUE_BIN is set to …` showed): a sentence with an environment
    // variable, a path, a flag or a traceback is the Details', and the line is the action's name alone.
    void aFailuresFirstLineIsPlainWords() {
        const auto line = [](const QString &reason) { return PhotoCraftPanel().reasonWords(reason).value(QStringLiteral("line")).toString(); };
        QCOMPARE(line(QStringLiteral("The graphics card ran out of memory. CUDA error: out of memory")), QStringLiteral("The graphics card ran out of memory."));
        // A camera's file name is the person's, not a machine's: a variations refusal that names it is said.
        QCOMPARE(line(QStringLiteral("The active document is now IMG_2041.jpg, not DSC_0001.jpg. Switch back to it.")),
                 QStringLiteral("The active document is now IMG_2041.jpg, not DSC_0001.jpg."));
        for (const char *raw : {"FUGUE_BIN is set to /opt/x/fugue, which is not an executable file.", "Traceback (most recent call last):",
                                "fugue-photocraft: error: --prompt needs a value", "RuntimeError: CUDA out of memory.", "Could not read /tmp/a.png.",
                                "Set connectAgents = true first."})
            QVERIFY2(line(QString::fromUtf8(raw)).isEmpty(), raw);
        const QVariantMap memory = PhotoCraftPanel().reasonWords(QStringLiteral("The graphics card ran out of memory. CUDA error: out of memory"));
        QCOMPARE(memory.value(QStringLiteral("details")).toString(), QStringLiteral("CUDA error: out of memory"));
        m_scene->write("fill.script", R"({"event": "failed", "reason": "FUGUE_BIN is set to /opt/x/fugue, which is not an executable file.", "saved_to": null}
)");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.failureLine(), QStringLiteral("Generative fill did not finish."));
        QCOMPARE(panel.failureDetails(), QStringLiteral("FUGUE_BIN is set to /opt/x/fugue, which is not an executable file."));
    }

    // The Model (#847): an input that is a model file's name, not a choice; the panel does not list the files, Fugue does.
    void aModelInputIsAFileNameWithNoChoicesAndOnlyAKnownKindOfInputIsRead() {
        QString why;
        const QByteArray fill = R"([{"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "result": "layer",
            "inputs": [{"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]}])";
        const auto rows = parseActions(fill, &why);
        QVERIFY2(rows, qPrintable(why));
        QVERIFY(rows->at(0).inputs.at(0).model && rows->at(0).inputs.at(0).advanced && rows->at(0).inputs.at(0).choices.isEmpty());
        const QList<ShownAction> shown = shownActions(*rows);
        QCOMPARE(shown.at(0).inputs.size(), 1); // not dropped for having no choices
        QCOMPARE(shown.at(0).inputs.at(0).label, QStringLiteral("Model"));
        QVERIFY(shown.at(0).inputs.at(0).model && shown.at(0).inputs.at(0).choices.isEmpty() && !shown.at(0).inputs.at(0).numeric);
        QVERIFY(!parseActions(QByteArray(fill).replace(R"("model": true)", R"("model": "yes")"), &why));
        // Without the key (an older companion) an input with no choices has no words and is left out.
        const auto older = parseActions(QByteArray(fill).replace(R"("model": true, )", ""), &why);
        QVERIFY2(older, qPrintable(why));
        QVERIFY(shownActions(*older).at(0).inputs.isEmpty());
    }

    void theModelOfAnActionIsChosenFromFuguesListAndReachesTheRunAndTheModelsQuestion() {
        m_scene->write("actions.json", R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "result": "layer",
             "inputs": [{"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true},
                        {"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"}])");
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        PhotoCraftPanel panel;
        tune(panel);
        QStringList asked, fetched, listed;
        panel.setReadiness(
            [&](const QString &action, const QString &model) {
                asked << action + "|" + model;
                ModelsReadiness out;
                out.kind = model == QLatin1String("flux-2-klein-4b-Q8_0.gguf") ? ModelsReadiness::Kind::Missing : ModelsReadiness::Kind::Ready;
                out.missing = 1;
                out.size = QStringLiteral("4.3 GB");
                out.license = QStringLiteral("License: Apache-2.0.");
                out.canFetch = true;
                return out;
            },
            [&](const QString &action, const QString &model) { fetched << action + "|" + model; });
        bool q4Gone = false; // the file deleted while the panel is open
        panel.setModelChoices([&](const QString &action) {
            listed << action;
            QVariantList rows{QVariantMap{{"value", ""}, {"title", "flux-2-klein-4b-fp8"}, {"size", 4070624520LL}, {"here", true}, {"own", true}},
                              QVariantMap{{"value", "flux-2-klein-4b-Q4_K_M.gguf"}, {"title", "flux-2-klein-4b-Q4_K_M"}, {"size", 2500000000LL}, {"here", true}, {"own", false}},
                              QVariantMap{{"value", "flux-2-klein-4b-Q8_0.gguf"}, {"title", "FLUX.2 Klein 4B (Q8_0)"}, {"size", 4300644928LL}, {"here", false}, {"own", false},
                                          {"note", "Apache-2.0"}}};
            if (q4Gone)
                rows.removeAt(1);
            return rows;
        });
        panel.setActive(true); // the models are read when somebody looks
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        // The Model is not one of the choosers: `inputs` has the margin only, and `modelInput` says what is chosen (the action's own).
        QCOMPARE(panel.inputs().size(), 1);
        QCOMPARE(panel.inputs().at(0).toMap().value("name").toString(), QStringLiteral("repaint_margin"));
        QCOMPARE(panel.modelInput().value("label").toString(), QStringLiteral("Model"));
        QCOMPARE(panel.modelInput().value("value").toString(), QString());
        QCOMPARE(panel.modelInput().value("text").toString(), QStringLiteral("flux-2-klein-4b-fp8 (default)"));
        QCOMPARE(listed.last(), QStringLiteral("generative-fill"));
        QVariantList rows = panel.modelChoices();
        QCOMPARE(rows.size(), 3);
        QCOMPARE(rows.at(0).toMap().value("detail").toString(), QStringLiteral("4.1 GB"));
        QVERIFY(rows.at(0).toMap().value("checked").toBool() && !rows.at(1).toMap().value("checked").toBool());
        QCOMPARE(rows.at(2).toMap().value("detail").toString(), QStringLiteral("Download, 4.3 GB")); // not here: said, with its size
        QCOMPARE(rows.at(2).toMap().value("note").toString(), QStringLiteral("Apache-2.0"));
        // The default sends nothing; a file that is here is sent by name and the models are asked of it.
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(!m_scene->started("run").last().contains(QStringLiteral("model")), qPrintable(m_scene->started("run").last()));
        panel.setInput(QStringLiteral("model"), QStringLiteral("not-listed.gguf")); // only what Fugue lists is a choice
        QCOMPARE(panel.modelInput().value("value").toString(), QString());
        panel.setInput(QStringLiteral("model"), QStringLiteral("flux-2-klein-4b-Q4_K_M.gguf"));
        QCOMPARE(panel.modelInput().value("text").toString(), QStringLiteral("flux-2-klein-4b-Q4_K_M"));
        QCOMPARE(asked.last(), QStringLiteral("generative-fill|flux-2-klein-4b-Q4_K_M.gguf"));
        QVERIFY(panel.modelChoices().at(1).toMap().value("checked").toBool());
        QCOMPARE(panel.modelsKind(), QStringLiteral("ready"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run fill --prompt a fern --input model=flux-2-klein-4b-Q4_K_M.gguf --json ")), qPrintable(m_scene->started("run").last()));
        // One that is only in the catalog: Generate waits for the models, which are that one; Get ready fetches it, by name.
        panel.setInput(QStringLiteral("model"), QStringLiteral("flux-2-klein-4b-Q8_0.gguf"));
        QCOMPARE(panel.modelsKind(), QStringLiteral("missing"));
        QCOMPARE(panel.modelsText(), QStringLiteral("Generative fill needs 1 models (4.3 GB) the first time. License: Apache-2.0."));
        QVERIFY(!panel.canGenerate() && panel.canGetReady());
        panel.getReady();
        QCOMPARE(fetched, QStringList{QStringLiteral("generative-fill|flux-2-klein-4b-Q8_0.gguf")});
        // Back to the action's own; and the choice is the action's: another action has no Model and asks as it did.
        panel.setInput(QStringLiteral("model"), QString());
        QCOMPARE(asked.last(), QStringLiteral("generative-fill|"));
        panel.setInput(QStringLiteral("model"), QStringLiteral("flux-2-klein-4b-Q4_K_M.gguf"));
        panel.selectAction(QStringLiteral("cutout"));
        QVERIFY(panel.modelInput().isEmpty() && panel.modelChoices().isEmpty());
        QCOMPARE(asked.last(), QStringLiteral("remove-background-action|"));
        panel.selectAction(QStringLiteral("fill"));
        QCOMPARE(panel.modelInput().value("value").toString(), QStringLiteral("flux-2-klein-4b-Q4_K_M.gguf")); // kept while the panel is open
        QCOMPARE(panel.modelsKind(), QStringLiteral("ready"));
        // The file chosen is deleted: `canvas act` would refuse its name, so the panel does not read as ready; another choice runs again.
        q4Gone = true;
        panel.readinessChanged();
        QCOMPARE(panel.modelsKind(), QStringLiteral("broken"));
        QCOMPARE(panel.modelsText(), QStringLiteral("flux-2-klein-4b-Q4_K_M is no longer in Fugue's model folders. Choose another Model."));
        QCOMPARE(panel.modelInput().value("text").toString(), QStringLiteral("flux-2-klein-4b-Q4_K_M")); // still says what was chosen
        QVERIFY(!panel.canGenerate() && !panel.canGetReady());
        panel.setInput(QStringLiteral("model"), QString());
        QCOMPARE(panel.modelsKind(), QStringLiteral("ready"));
        QVERIFY(panel.canGenerate());
    }

    void theMethodOfUpscaleChoosesItsScalesItsModelsAndItsRun() {
        PhotoCraftPanel panel;
        tune(panel);
        ModelsReadiness models;
        models.kind = ModelsReadiness::Kind::Missing;
        models.missing = 2;
        models.size = QStringLiteral("8.8 GB");
        models.canFetch = true;
        QStringList asked, fetched;
        panel.setReadiness([&](const QString &action, const QString &) { asked << action; return models; }, [&](const QString &action, const QString &) { fetched << action; });
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.selectAction(QStringLiteral("upscale"));
        const auto optionsOf = [&](int input) {
            QStringList out;
            for (const QVariant &option : panel.inputs().at(input).toMap().value("options").toList())
                out << option.toMap().value("value").toString();
            return out;
        };
        const auto currentOf = [&](int input) { return panel.inputs().at(input).toMap().value("current").toString(); };
        QCOMPARE(panel.inputs().at(0).toMap().value("label").toString(), QStringLiteral("Method"));
        QCOMPARE(panel.inputs().at(0).toMap().value("options").toList().at(1).toMap().value("text").toString(), QStringLiteral("Best detail"));
        QCOMPARE(asked.last(), QStringLiteral("upscale")); // Fast is Real-ESRGAN
        QCOMPARE(optionsOf(1), (QStringList{"2x", "4x"}));
        panel.setInput(QStringLiteral("scale"), QStringLiteral("4x"));
        panel.setInput(QStringLiteral("method"), QStringLiteral("best"));
        QCOMPARE(asked.last(), QStringLiteral("upscale-best-detail")); // SeedVR2's models are the ones to have
        QCOMPARE(optionsOf(1), (QStringList{"2x", "3x"}));
        QCOMPARE(currentOf(1), QStringLiteral("2x")); // 4x is not offered by this method
        panel.setInput(QStringLiteral("scale"), QStringLiteral("4x"));  // nor can it be set
        QCOMPARE(currentOf(1), QStringLiteral("2x"));
        QVERIFY(panel.canGetReady());
        panel.getReady();
        QCOMPARE(fetched, QStringList{"upscale-best-detail"});
        models.kind = ModelsReadiness::Kind::Ready;
        panel.setInput(QStringLiteral("scale"), QStringLiteral("3x"));
        panel.readinessChanged();
        QVERIFY(panel.canGenerate());
        m_scene->write(QStringLiteral("upscale.script"), QStringLiteral(R"({"event": "done", "layer": null, "document": "nook-3x.png", "seconds": {"out": 1, "fugue": 2, "back": 0.5}})") + "\n");
        const int before = m_scene->started("run").size();
        QVERIFY(panel.generate());
        SOON_VERIFY(!panel.resultKind().isEmpty());
        QCOMPARE(m_scene->started("run").size(), before + 1);
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run upscale --input method=best --input scale=3x --json ")), qPrintable(m_scene->started("run").last()));
        panel.setInput(QStringLiteral("method"), QStringLiteral("fast")); // back: Real-ESRGAN's models and its own scales; the 3x is not one of them
        QCOMPARE(asked.last(), QStringLiteral("upscale"));
        QCOMPARE(optionsOf(1), (QStringList{"2x", "4x"}));
        QCOMPARE(currentOf(1), QStringLiteral("2x"));
    }

    // Create (#847): a row whose Result as picks how the run answers and which Fugue action runs, in words of Fugue's own, and which needs no selection.
    static QByteArray createRows() {
        return R"([{"name": "create", "fugue_action": "create", "selection": "optional", "prompt": "required", "seed": true, "result": "document", "count": {"max": 4},
             "inputs": [{"name": "size", "choices": ["square", "landscape", "portrait"], "default": "square"},
                        {"name": "result_as", "choices": ["image", "layer"], "default": "image",
                         "fugue_actions": {"image": "create", "layer": "create-layer"}, "results": {"image": "document", "layer": "layer"}}]}])";
    }

    void aCreateRowIsWordedByFugueAndItsResultFollowsItsChoice() {
        QString why;
        const auto rows = parseActions(createRows(), &why);
        QVERIFY2(rows, qPrintable(why));
        QCOMPARE(rows->at(0).inputs.at(1).results.value("layer"), ResultKind::Layer);
        QCOMPARE(rows->at(0).inputs.at(1).results.value("image"), ResultKind::Document);
        const QList<ShownAction> shown = shownActions(*rows);
        QCOMPARE(shown.size(), 1);
        QCOMPARE(shown.at(0).label, QStringLiteral("Create"));
        QCOMPARE(shown.at(0).promptLabel, QStringLiteral("Describe the picture"));
        QCOMPARE(shown.at(0).promptBlocker, QStringLiteral("Describe the picture."));
        QCOMPARE(shown.at(0).inputs.size(), 2);
        QCOMPARE(shown.at(0).inputs.at(0).label, QStringLiteral("Size"));
        QCOMPARE(shown.at(0).inputs.at(0).choices.size(), 3);
        QCOMPARE(shown.at(0).inputs.at(0).choices.at(1).text, QStringLiteral("Landscape"));
        QCOMPARE(shown.at(0).inputs.at(1).label, QStringLiteral("Output"));
        QCOMPARE(shown.at(0).inputs.at(1).choices.at(0).text, QStringLiteral("New image"));
        QCOMPARE(shown.at(0).inputs.at(1).choices.at(1).text, QStringLiteral("New layer"));
        QCOMPARE(shown.at(0).inputs.at(1).results.size(), 2);
        // A word this version cannot mean leaves the row out, as for `result` (a newer companion may say more); the other rows stay.
        const auto newer = parseActions(QByteArray(R"([{"name": "create", "fugue_action": "g", "selection": "optional", "prompt": "required", "seed": true, "result": "document",
                    "inputs": [{"name": "result_as", "choices": ["image"], "results": {"image": "window"}}]},
                   {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "result": "document", "inputs": []}])"), &why);
        QVERIFY2(newer, qPrintable(why));
        QCOMPARE(newer->size(), 1);
        QCOMPARE(newer->at(0).name, QStringLiteral("upscale"));
        // Not an object is no list a companion sends.
        QVERIFY(!parseActions(QByteArray(R"([{"name": "create", "fugue_action": "g", "selection": "optional", "prompt": "required", "seed": true, "result": "document",
                    "inputs": [{"name": "result_as", "choices": ["image"], "results": ["document"]}]}])"), &why));
        const FillLine line = parseFillLine(R"j({"event": "done", "layer": null, "document": "a barn (1 of 2)", "documents": ["a barn (1 of 2)", "a barn (2 of 2)"], "seconds": {}})j");
        QVERIFY(line.kind == FillLine::Kind::Event);
        QCOMPARE(line.event.result.documents, 2);
        QCOMPARE(parseFillLine(R"({"event": "done", "layer": null, "document": "a barn", "seconds": {}})").event.result.documents, 0);
    }

    // Expand to a shape (#847): the companion's `only_when` says which inputs matter. The form shows the ratio, the orientation only for a
    // shape that has two ways round, and the side and amount only for one side; what is not shown is not sent; the result says the shape.
    void expandToAShapeShowsOnlyTheInputsThatMatterAndSendsOnlyThose() {
        m_scene->write("actions.json", R"([{"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "optional", "seed": true, "result": "grow",
            "inputs": [{"name": "ratio", "choices": ["none", "original", "1:1", "5:4", "4:3", "3:2", "16:9"], "default": "none"},
                       {"name": "orientation", "choices": ["landscape", "portrait"], "default": "landscape", "only_when": {"input": "ratio", "choices": ["5:4", "4:3", "3:2", "16:9"]}},
                       {"name": "side", "choices": ["left", "right", "top", "bottom"], "default": "right", "only_when": {"input": "ratio", "choices": ["none"]}},
                       {"name": "amount", "choices": ["25%", "50%"], "default": "25%", "only_when": {"input": "ratio", "choices": ["none"]}}]}])"
                                      "\n");
        m_scene->write("status.json", R"({"connected": true, "version": "0.24.0", "document": {"name": "nook.jpg", "width": 1024, "height": 1024}, "selection": null, "reason": null, "code": null})"
                                      "\n");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        const auto inputNames = [&panel] {
            QStringList names;
            for (const QVariant &input : panel.inputs())
                names << input.toMap().value("name").toString();
            return names;
        };
        QCOMPARE(inputNames(), (QStringList{"ratio", "side", "amount"})); // one side: the way round is not shown
        const QVariantMap ratio = panel.inputs().at(0).toMap();
        QCOMPARE(ratio.value("label").toString(), QStringLiteral("Shape"));
        QCOMPARE(ratio.value("options").toList().at(0).toMap().value("text").toString(), QStringLiteral("One side"));
        QCOMPARE(ratio.value("options").toList().at(6).toMap().value("text").toString(), QStringLiteral("16:9"));
        panel.setInput(QStringLiteral("ratio"), QStringLiteral("16:9"));
        QCOMPARE(inputNames(), (QStringList{"ratio", "orientation"})); // a shape that has two ways round
        panel.setInput(QStringLiteral("orientation"), QStringLiteral("portrait"));
        m_scene->write("expand.script", R"({"event": "done", "layer": "Expand", "document": null, "seconds": {"out": 0.1, "fugue": 5, "back": 1}})" "\n");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run expand --input ratio=16:9 --input orientation=portrait --json ")), qPrintable(m_scene->started("run").last()));
        QCOMPARE(panel.resultText(), QStringLiteral("Expanded to 16:9, portrait · 6.1\u00A0s"));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setInput(QStringLiteral("ratio"), QStringLiteral("original")); // one way round: no orientation
        QCOMPARE(inputNames(), (QStringList{"ratio"}));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run expand --input ratio=original --json ")), qPrintable(m_scene->started("run").last()));
        QCOMPARE(panel.resultText(), QStringLiteral("Expanded to the original shape · 6.1\u00A0s"));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setInput(QStringLiteral("ratio"), QStringLiteral("none")); // back to one side: the side and the amount are sent again
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run expand --input ratio=none --input side=right --input amount=25% --json ")), qPrintable(m_scene->started("run").last()));
        // Its prompt is optional: the field says so, nothing blocks without words, and words given are sent.
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.promptLabel(), QStringLiteral("Describe the new area (optional)"));
        QVERIFY(panel.blocker().isEmpty());
        panel.setPrompt(QStringLiteral("a sandy beach"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run expand --prompt a sandy beach --input ratio=none")), qPrintable(m_scene->started("run").last()));
    }

    void createRunsWithNoSelectionAsANewImageOrALayerAndSaysWhichInItsResult() {
        m_scene->write("actions.json", QString::fromUtf8(createRows()) + "\n");
        m_scene->write("status.json", R"({"connected": true, "version": "0.24.0", "document": {"name": "nook.jpg", "width": 1024, "height": 1024}, "selection": null, "reason": null, "code": null})"
                                      "\n");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready")); // no selection, and nothing is asked for: a picture is enough
        QCOMPARE(panel.action(), QStringLiteral("create"));
        QCOMPARE(panel.promptLabel(), QStringLiteral("Describe the picture"));
        QVERIFY(panel.showsPrompt() && panel.showsVariations());
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Describe the picture."));
        panel.setPrompt(QStringLiteral("a red barn"));
        QVERIFY(panel.canGenerate());
        panel.setInput(QStringLiteral("size"), QStringLiteral("landscape"));
        m_scene->write("create.script", R"({"event": "done", "layer": null, "document": "a red barn", "seconds": {"out": 0.1, "fugue": 5, "back": 1}})"
                                        "\n");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QCOMPARE(panel.resultText(), QStringLiteral("Opened in PhotoCraft · 6.1\u00A0s"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run create --prompt a red barn --input size=landscape --input result_as=image --json ")),
                 qPrintable(m_scene->started("run").last()));
        // As a layer: the run answers with a layer, and the words are a layer's.
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setInput(QStringLiteral("result_as"), QStringLiteral("layer"));
        m_scene->write("create.script", R"({"event": "done", "layer": "Create", "document": null, "seconds": {"out": 0.1, "fugue": 5, "back": 1}})"
                                        "\n");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultText(), QStringLiteral("Added a layer · 6.1\u00A0s"));
        QVERIFY2(m_scene->started("run").last().contains(QStringLiteral("--input result_as=layer")), qPrintable(m_scene->started("run").last()));
        // Variations of a new image are a picture each, with nothing to choose from.
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setInput(QStringLiteral("result_as"), QStringLiteral("image"));
        panel.setVariationCount(2);
        m_scene->write("create.script", R"j({"event": "done", "layer": null, "document": "a red barn (1 of 2)", "documents": ["a red barn (1 of 2)", "a red barn (2 of 2)"], "seconds": {"out": 0.1, "fugue": 5, "back": 1}})j"
                                        "\n");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultText(), QStringLiteral("Opened 2 pictures · 6.1\u00A0s"));
        QVERIFY2(m_scene->started("run").last().contains(QStringLiteral("--count 2")), qPrintable(m_scene->started("run").last()));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
    }

    // Select by words and Select subject (#847 slice 4): the result is PhotoCraft's own selection, no layer and no picture.
    static QByteArray selectRows() {
        return R"([{"name": "select", "fugue_action": "select-words", "selection": "optional", "prompt": "required", "seed": false, "inputs": [], "result": "selection"},
                   {"name": "select-subject", "fugue_action": "select-subject", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "selection"}])";
    }

    void theSelectRowsAreWordedByFugueAndAnUnknownResultStillHidesARow() {
        QString why;
        const auto rows = parseActions(selectRows(), &why);
        QVERIFY2(rows, qPrintable(why));
        QCOMPARE(rows->at(0).result, ResultKind::Selection);
        QCOMPARE(rows->at(1).selection, Need::None);
        const QList<ShownAction> shown = shownActions(*rows);
        QCOMPARE(shown.size(), 2);
        QCOMPARE(shown.at(0).label, QStringLiteral("Select by words"));
        QCOMPARE(shown.at(0).promptLabel, QStringLiteral("What to select, e.g. the left flower pot"));
        QCOMPARE(shown.at(0).promptBlocker, QStringLiteral("Say what to select."));
        QCOMPARE(shown.at(1).label, QStringLiteral("Select subject"));
        QVERIFY(shown.at(1).promptLabel.isEmpty() && shown.at(1).inputs.isEmpty());
        // `selection` as an input's result is meant too, and a word still unknown leaves the row out.
        QVERIFY(parseActions(QByteArray(R"([{"name": "select", "fugue_action": "s", "selection": "optional", "prompt": "required", "seed": false, "result": "document",
                    "inputs": [{"name": "x", "choices": ["a", "b"], "results": {"a": "selection", "b": "document"}}]}])"), &why)->size() == 1);
        QCOMPARE(parseActions(QByteArray(R"([{"name": "select", "fugue_action": "s", "selection": "optional", "prompt": "required", "seed": false, "result": "mask", "inputs": []}])"), &why)->size(), 0);
        const FillLine line = parseFillLine(R"({"event": "done", "layer": null, "document": null, "selection": true, "seconds": {"out": 0.5, "fugue": 6, "back": 0.5}})");
        QVERIFY(line.kind == FillLine::Kind::Event && line.event.result.layer.isEmpty());
    }

    void selectByWordsRunsWithAndWithoutASelectionAndSaysWhatItSelected() {
        m_scene->write("actions.json", QString::fromUtf8(selectRows()) + "\n");
        m_scene->write("status.json", R"({"connected": true, "version": "0.24.0", "document": {"name": "pots.png", "width": 1152, "height": 896}, "selection": null, "reason": null, "code": null})"
                                      "\n");
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        panel.setActive(true); // the status is read again each poll
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready")); // no selection, and none is needed: the whole picture is searched
        QCOMPARE(panel.action(), QStringLiteral("select"));
        QCOMPARE(panel.promptLabel(), QStringLiteral("What to select, e.g. the left flower pot"));
        QVERIFY(panel.showsPrompt() && !panel.showsSeed() && !panel.showsVariations() && panel.inputs().isEmpty());
        QCOMPARE(panel.scopeHint(), QStringLiteral("Looks in the whole picture. Select an area first to look only there."));
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Say what to select."));
        panel.setPrompt(QStringLiteral("  the left flower pot "));
        QVERIFY(panel.canGenerate());
        QCOMPARE(panel.generateTip(), QStringLiteral("Select by words in PhotoCraft (Enter)"));
        m_scene->write("select.script", R"({"event": "done", "layer": null, "document": null, "selection": true, "seconds": {"out": 0.5, "fugue": 6, "back": 0.5}})"
                                        "\n");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        QCOMPARE(panel.resultText(), QStringLiteral("Selected by words · 7.0\u00A0s"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run select --prompt the left flower pot --json ")), qPrintable(m_scene->started("run").last()));
        // With a selection it is the area to look in, and the form says so.
        m_scene->write("status.json", R"({"connected": true, "version": "0.24.0", "document": {"name": "pots.png", "width": 1152, "height": 896}, "selection": {"x": 45, "y": 565, "width": 137, "height": 207}, "reason": null, "code": null})"
                                      "\n");
        SOON_COMPARE(panel.scopeHint(), QStringLiteral("Looks only in the selection. What it finds replaces the selection."));
        QVERIFY(panel.canGenerate());
        // Select subject takes no words and no area, and says the subject.
        panel.selectAction(QStringLiteral("select-subject"));
        QVERIFY(!panel.showsPrompt() && panel.canGenerate());
        QCOMPARE(panel.scopeHint(), QStringLiteral("Looks at the whole picture. The selection there is replaced."));
        QCOMPARE(panel.generateTip(), QStringLiteral("Select subject in PhotoCraft"));
        m_scene->write("select-subject.script", R"({"event": "done", "layer": null, "document": null, "selection": true, "seconds": {"out": 0.5, "fugue": 18, "back": 0.5}})"
                                                "\n");
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.resultText(), QStringLiteral("Selected the subject · 19.0\u00A0s"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run select-subject --json ")), qPrintable(m_scene->started("run").last()));
        // Any other action has nothing to say about where it looks.
        panel.selectAction(QStringLiteral("select"));
        QVERIFY(!panel.scopeHint().isEmpty());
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
        QStringList asked;
        panel.setReadiness([&models, &asked](const QString &action, const QString &) { asked << action; return models; }, [&fetched](const QString &, const QString &) { ++fetched; });
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        panel.readinessChanged();
        QCOMPARE(asked.last(), QStringLiteral("generative-fill")); // the models of the chosen action's Fugue action, as the task bar asks
        QCOMPARE(panel.modelsKind(), QStringLiteral("missing"));
        QCOMPARE(panel.modelsText(), QStringLiteral("Generative fill needs 3 models (8.9 GB) the first time. License: Apache-2.0."));
        QVERIFY(panel.canGetReady());
        QCOMPARE(panel.primaryText(), QStringLiteral("Download 8.9 GB")); // the one next step is the primary (spec 4.4 Models missing)
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Get the models first."));
        QVERIFY(!panel.generate());
        panel.getReady();
        QCOMPARE(fetched, 1);
        models.kind = ModelsReadiness::Kind::Downloading;
        models.progress = QStringLiteral("1 of 3 · 1.2 of 8.9 GB"); // CanvasActions::downloadProgress: no file name
        panel.readinessChanged();
        QCOMPARE(panel.modelsText(), QStringLiteral("Downloading 1 of 3 · 1.2 of 8.9 GB"));
        QVERIFY(!panel.canGetReady());
        QCOMPARE(panel.primaryText(), QStringLiteral("Generate")); // disabled while it downloads
        QCOMPARE(panel.blocker(), QStringLiteral("The models are downloading."));
        models.kind = ModelsReadiness::Kind::Broken;
        models.reason = QStringLiteral("Generative fill needs the Segment pack.");
        panel.readinessChanged();
        QCOMPARE(panel.blocker(), QStringLiteral("Generative fill cannot run."));
        models.kind = ModelsReadiness::Kind::Ready;
        panel.readinessChanged();
        QCOMPARE(panel.modelsText(), QStringLiteral("The models for Generative fill are here."));
        QVERIFY(panel.canGenerate());
    }

    // --- the actions ------------------------------------------------------------------------------------------------------------

    void theCompanionsActionsAreReadOncePerCompanionBeforeTheFirstStatus() {
        PhotoCraftPanel panel;
        tune(panel);
        QCOMPARE(panel.actionsKind(), QStringLiteral("loading"));
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("Looking for PhotoCraft…")); // the phase speaks first
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.actionsKind(), QStringLiteral("ready"));
        QStringList names;
        for (const QVariant &option : panel.actionOptions())
            names << option.toMap().value("text").toString();
        QCOMPARE(names, (QStringList{"Generative fill", "Remove", "Expand", "Remove background", "Upscale"})); // Fugue's words, the task bar's names
        QCOMPARE(panel.action(), QStringLiteral("fill"));
        QTest::qWait(100); // some polls go by
        QCOMPARE(m_scene->started("actions").size(), 1);
        QStringList order; // the list came before the first status (`doors`, which runs beside them, is not in this)
        for (const QString &line : m_scene->calls())
            if (line.section(' ', 1, 1) == QLatin1String("start") && line.section(' ', 2, 2) != QLatin1String("doors"))
                order << line.section(' ', 2, 2);
        QCOMPARE(order.first(), QStringLiteral("actions"));
        QCOMPARE(order.at(1), QStringLiteral("status"));
        // Another companion is asked again; the same one is not.
        const QString other = m_scene->dir.filePath("other.sh");
        QVERIFY(QFile::copy(fake(), other));
        QVERIFY(QFile::setPermissions(other, QFile::permissions(other) | QFile::ExeUser));
        qputenv("FUGUE_PHOTOCRAFT", other.toUtf8());
        SOON_COMPARE(m_scene->started("actions").size(), 2);
        // Or on a manual refresh.
        panel.refreshActions();
        SOON_COMPARE(m_scene->started("actions").size(), 3);
    }

    void aListOfActionsFugueHasNoWordsForOrCannotReadIsSaid() {
        m_scene->write("actions.json", R"([{"name": "teleport", "fugue_action": "x", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "layer"}])");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setActive(true);
        SOON_COMPARE(panel.actionsKind(), QStringLiteral("none")); // an unknown name is hidden
        QVERIFY(panel.actionOptions().isEmpty());
        QVERIFY(panel.actionsProblem().contains(QStringLiteral("no action Fugue knows")));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready")); // the status goes on
        QVERIFY(!panel.canGenerate());
        QCOMPARE(panel.blocker(), QStringLiteral("The companion has no action Fugue knows."));
        // A list that is not one: an error in words, and Try again reads it once more.
        m_scene->write("actions.json", "this is not json");
        panel.refreshActions();
        SOON_COMPARE(panel.actionsKind(), QStringLiteral("failed"));
        QVERIFY2(panel.actionsProblem().startsWith(QStringLiteral("The companion's actions could not be read: The list of actions is not JSON")),
                 qPrintable(panel.actionsProblem()));
        QCOMPARE(panel.blocker(), QStringLiteral("The companion's actions could not be read."));
        QVERIFY(!panel.generate());
        const int asked = m_scene->started("actions").size();
        QTest::qWait(100); // three polls of 30 ms go by
        QCOMPARE(m_scene->started("actions").size(), asked); // asked once: the polls do not loop on a list that fails
        m_scene->write("actions.exit", "3");
        m_scene->write("actions.err", "Traceback: boom\n");
        panel.refreshActions();
        SOON_COMPARE(panel.actionsProblem(), QStringLiteral("The companion's actions could not be read: Traceback: boom"));
        m_scene->remove("actions.exit");
        m_scene->remove("actions.err");
        m_scene->remove("actions.json");
        panel.refreshActions();
        SOON_COMPARE(panel.actionsKind(), QStringLiteral("ready"));
        QVERIFY(panel.actionsProblem().isEmpty());
    }

    void generateIsReadyByTheSelectionRuleOfTheChosenAction() {
        m_scene->write("status.json", R"({"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 9, "height": 9}, "selection": null,
                                         "reason": "There is no selection. Select an area in PhotoCraft first.", "code": "no_selection"})");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("no-selection")); // Fill needs one
        QCOMPARE(panel.blocker(), QStringLiteral("Select an area in PhotoCraft."));
        QVERIFY(panel.documentLine().endsWith(QStringLiteral("no selection")));
        panel.selectAction(QStringLiteral("remove")); // Remove needs one too
        QCOMPARE(panel.phaseName(), QStringLiteral("no-selection"));
        panel.selectAction(QStringLiteral("expand")); // Expand needs none: ready at once, with no new status
        QCOMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.canGenerate());
        QVERIFY(panel.blocker().isEmpty());
        panel.selectAction(QStringLiteral("cutout")); // Remove background may use one and needs none
        QCOMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.canGenerate());
        panel.selectAction(QStringLiteral("upscale"));
        QVERIFY(panel.canGenerate());
        panel.selectAction(QStringLiteral("fill"));
        QCOMPARE(panel.phaseName(), QStringLiteral("no-selection"));
        QVERIFY(!panel.canGenerate());
        // The next statuses keep the rule: Upscale stays ready while the poll says there is no selection.
        panel.selectAction(QStringLiteral("upscale"));
        const int asked = m_scene->started("status").size();
        SOON_VERIFY(m_scene->started("status").size() > asked + 1);
        QCOMPARE(panel.phaseName(), QStringLiteral("ready"));
        // No picture: no action goes, whatever it asks of a selection.
        m_scene->write("status.json", R"({"connected": true, "version": "0.23.1", "document": null, "selection": null, "reason": "There is no document.", "code": "no_document"})");
        SOON_COMPARE(panel.phaseName(), QStringLiteral("no-document"));
        QCOMPARE(panel.blocker(), QStringLiteral("Open a picture in PhotoCraft."));
        // A name the list does not show, or a run that is going, changes nothing.
        panel.selectAction(QStringLiteral("teleport"));
        QCOMPARE(panel.action(), QStringLiteral("upscale"));
    }

    void theFormFollowsTheRowOfTheChosenAction() {
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        const auto inputNames = [&panel] {
            QStringList names;
            for (const QVariant &input : panel.inputs())
                names << input.toMap().value("name").toString();
            return names;
        };
        // Fill: a prompt that may be left empty, a seed, a count (it makes variations), and two advanced numbers (the strength and the repaint margin).
        QVERIFY(panel.showsPrompt() && panel.showsSeed());
        QCOMPARE(inputNames(), (QStringList{"strength", "repaint_margin"}));
        for (int i : {0, 1})
            QVERIFY(panel.inputs().at(i).toMap().value("numeric").toBool() && panel.inputs().at(i).toMap().value("advanced").toBool());
        QVERIFY(panel.showsVariations());
        QCOMPARE(panel.variationsMax(), 4);
        QVERIFY(panel.blocker().isEmpty()); // nothing needs words
        QCOMPARE(panel.promptLabel(), QStringLiteral("Describe what goes here, or leave empty to fill from around it"));
        panel.selectAction(QStringLiteral("remove")); // no prompt, a seed and the margin
        QVERIFY(!panel.showsPrompt() && panel.showsSeed());
        QCOMPARE(inputNames(), (QStringList{"repaint_margin"}));
        QVERIFY(!panel.showsVariations()); // Remove's row has no count
        QVERIFY(panel.canGenerate());
        panel.selectAction(QStringLiteral("expand"));
        QVERIFY(!panel.showsPrompt() && panel.showsSeed() && !panel.showsVariations());
        QCOMPARE(inputNames(), (QStringList{"side", "amount"}));
        const QVariantMap side = panel.inputs().at(0).toMap();
        QCOMPARE(side.value("current").toString(), QStringLiteral("right")); // the companion's default
        QCOMPARE(side.value("label").toString(), QStringLiteral("Side"));
        QCOMPARE(side.value("options").toList().at(0).toMap().value("text").toString(), QStringLiteral("Left"));
        QCOMPARE(side.value("options").toList().at(0).toMap().value("value").toString(), QStringLiteral("left"));
        panel.selectAction(QStringLiteral("upscale"));
        QVERIFY(!panel.showsPrompt() && !panel.showsSeed());
        QCOMPARE(inputNames(), (QStringList{"method", "scale"}));
        panel.selectAction(QStringLiteral("cutout"));
        QVERIFY(!panel.showsPrompt() && !panel.showsSeed() && panel.inputs().isEmpty());
        QCOMPARE(panel.generateTip(), QStringLiteral("Remove background in PhotoCraft"));
        panel.selectAction(QStringLiteral("fill"));
        panel.setPrompt(QStringLiteral("a fern"));
        QCOMPARE(panel.generateTip(), QStringLiteral("Generative fill in PhotoCraft (Enter)"));
    }

    void eachActionIsRunWithItsOwnArgumentsAndAnswersInItsOwnWords() {
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QString line; // what the companion was asked by the last run
        const auto runOnce = [&](const QString &action, const QString &script) {
            m_scene->write(action + ".script", script);
            panel.selectAction(action);
            SOON_VERIFY(panel.canGenerate());
            const int before = m_scene->started("run").size();
            QVERIFY(panel.generate());
            SOON_VERIFY(!panel.resultKind().isEmpty());
            SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
            QCOMPARE(m_scene->started("run").size(), before + 1);
            line = m_scene->started("run").last();
        };
        const auto done = [](const QString &extra) { return QStringLiteral(R"({"event": "done", %1 "seconds": {"out": 1, "fugue": 2, "back": 0.5}})").arg(extra) + "\n"; };
        // Remove: no prompt of its own, and a fixed seed.
        runOnce(QStringLiteral("remove"), done(R"("layer": "Removed",)"));
        QVERIFY2(line.startsWith(QStringLiteral("run remove --json ")), qPrintable(line)); // no prompt: none is sent
        QCOMPARE(panel.resultText(), QStringLiteral("Added a layer · 3.5\u00A0s"));
        panel.setPrompt(QStringLiteral("a clean wall"));
        panel.setSeedText(QStringLiteral("77"));
        runOnce(QStringLiteral("remove"), done(R"("layer": "Removed",)"));
        QVERIFY2(line.startsWith(QStringLiteral("run remove --seed 77 --json ")), qPrintable(line)); // no prompt although one was typed
        // Expand: no prompt, the seed it takes, one --input for each choice, and its result in words of what was asked.
        runOnce(QStringLiteral("expand"), done(R"("layer": null, "document": null,)"));
        QVERIFY2(line.startsWith(QStringLiteral("run expand --seed 77 --input side=right --input amount=25% --json ")), qPrintable(line)); // no prompt although one was typed
        QCOMPARE(panel.resultText(), QStringLiteral("Expanded right by 25% · 3.5\u00A0s"));
        panel.setInput(QStringLiteral("side"), QStringLiteral("left"));
        panel.setInput(QStringLiteral("amount"), QStringLiteral("50%"));
        panel.setInput(QStringLiteral("side"), QStringLiteral("sideways")); // not a choice: nothing changes
        panel.setInput(QStringLiteral("mood"), QStringLiteral("calm"));     // not an input
        runOnce(QStringLiteral("expand"), done(QString()));
        QVERIFY2(line.startsWith(QStringLiteral("run expand --seed 77 --input side=left --input amount=50% --json ")), qPrintable(line));
        QCOMPARE(panel.resultText(), QStringLiteral("Expanded left by 50% · 3.5\u00A0s"));
        // Upscale: no seed (it takes none, though one is fixed), a scale; a picture opened in PhotoCraft.
        panel.selectAction(QStringLiteral("upscale"));
        panel.setInput(QStringLiteral("scale"), QStringLiteral("4x"));
        runOnce(QStringLiteral("upscale"), done(R"("layer": null, "document": "nook-4x.png",)"));
        QVERIFY2(line.startsWith(QStringLiteral("run upscale --input method=fast --input scale=4x --json ")), qPrintable(line));
        QCOMPARE(panel.resultText(), QStringLiteral("Opened in PhotoCraft · 3.5\u00A0s"));
        // Remove background: nothing but its name.
        runOnce(QStringLiteral("cutout"), done(R"("layer": "Cutout",)"));
        QVERIFY2(line.startsWith(QStringLiteral("run cutout --json ")), qPrintable(line));
        QCOMPARE(panel.resultText(), QStringLiteral("Added a layer · 3.5\u00A0s"));
        // A refusal is the companion's plain words, as a failed line says it.
        runOnce(QStringLiteral("remove"), QStringLiteral(R"({"event": "failed", "reason": "Select an area in PhotoCraft first.", "saved_to": null})") + "\n");
        QCOMPARE(panel.resultKind(), QStringLiteral("failed"));
        QCOMPARE(panel.resultText(), QStringLiteral("Select an area in PhotoCraft first."));
        // The words of a result do not change with the form.
        panel.selectAction(QStringLiteral("expand"));
        QCOMPARE(panel.resultText(), QStringLiteral("Select an area in PhotoCraft first."));
    }

    void theChoiceOfActionIsKeptAcrossOpensAndTheChoiceOfEachInputWhileOpen() {
        const QString kept = m_scene->dir.filePath("photocraft.json");
        {
            PhotoCraftPanel panel;
            tune(panel);
            panel.setChoicePath(kept);
            panel.refresh();
            SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
            QCOMPARE(panel.action(), QStringLiteral("fill")); // nothing kept yet: the companion's first
            panel.selectAction(QStringLiteral("expand"));
            panel.setInput(QStringLiteral("side"), QStringLiteral("top"));
            panel.selectAction(QStringLiteral("upscale"));
            panel.selectAction(QStringLiteral("expand")); // the choice of an input stays while the panel is open
            QCOMPARE(panel.inputs().at(0).toMap().value("current").toString(), QStringLiteral("top"));
        }
        QFile file(kept);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(file.readAll()).object().value("action").toString(), QStringLiteral("expand"));
        file.close();
        {
            PhotoCraftPanel panel;
            tune(panel);
            panel.setChoicePath(kept);
            panel.refresh();
            SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
            QCOMPARE(panel.action(), QStringLiteral("expand")); // as it was left
            QVERIFY(panel.canGenerate());
        }
        // A kept name the companion no longer lists falls back to its first, and is not lost: a companion that has it again shows it.
        m_scene->write("photocraft.json", R"({"action": "teleport"})");
        PhotoCraftPanel panel;
        tune(panel);
        panel.setChoicePath(kept);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.action(), QStringLiteral("fill"));
        m_scene->write("photocraft.json", "not json");
        PhotoCraftPanel again;
        again.setChoicePath(kept);
        QVERIFY(again.action().isEmpty()); // a file that is not JSON keeps nothing, and nothing is listed yet
    }

    void theModelsAreThoseOfTheChosenActionAndAMissingPackSaysSoInWords() {
        PhotoCraftPanel panel;
        tune(panel);
        QStringList asked;
        ModelsReadiness models;
        models.kind = ModelsReadiness::Kind::Ready;
        panel.setReadiness([&](const QString &action, const QString &) { asked << action; return models; }, [](const QString &, const QString &) {});
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(asked.last(), QStringLiteral("generative-fill"));
        QCOMPARE(panel.modelsText(), QStringLiteral("The models for Generative fill are here."));
        models.kind = ModelsReadiness::Kind::Broken;
        models.reason = QStringLiteral("Needs the Remove background pack. Install it in Settings > Packs.");
        panel.selectAction(QStringLiteral("cutout"));
        QCOMPARE(asked.last(), QStringLiteral("remove-background-action")); // asked again for the new action
        QCOMPARE(panel.modelsKind(), QStringLiteral("broken"));
        QCOMPARE(panel.modelsText(), models.reason);
        QCOMPARE(panel.blocker(), QStringLiteral("Remove background cannot run.")); // not the same words twice: the models line says why
        QVERIFY(!panel.canGenerate());
        // A pack that is not installed: said once, with where to get it (spec 4.4 Pack missing); this window has no Settings of its own.
        models.reason.clear();
        models.packMissing = true;
        panel.readinessChanged();
        QCOMPARE(panel.modelsText(), QStringLiteral("Remove background needs its pack. Install it in Fugue › Settings › Packs."));
        QVERIFY(!panel.canGenerate() && !panel.canGetReady());
    }

    // Fill with no words (#847, OpenFill's empty prompt): allowed, nothing is sent as a prompt (Fugue then fills from the surroundings), the field says so.
    void generativeFillNeedsNoWordsAndSendsNoPromptWhenThereAreNone() {
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.showsPrompt());
        QCOMPARE(panel.promptLabel(), QStringLiteral("Describe what goes here, or leave empty to fill from around it"));
        QVERIFY2(panel.canGenerate(), qPrintable(panel.blocker()));
        panel.setPrompt(QStringLiteral("   "));
        QVERIFY(panel.canGenerate());
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(!m_scene->started("run").last().contains(QStringLiteral("--prompt")), qPrintable(m_scene->started("run").last()));
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run fill --prompt a fern --json ")), qPrintable(m_scene->started("run").last()));
        // An action that needs its words still says so.
        panel.selectAction(QStringLiteral("remove"));
        QVERIFY(!panel.showsPrompt());
    }

    // Strength (#847): Fill's Advanced input, 10 to 100 percent, 100 (today's full redraw) by default and then not sent.
    void theStrengthOfFillIsAWholePercentFrom10To100AndOnlyANonDefaultIsSent() {
        PhotoCraftPanel panel;
        tune(panel);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        panel.setPrompt(QStringLiteral("a fern"));
        const QVariantMap strength = panel.inputs().at(0).toMap();
        QCOMPARE(strength.value("name").toString(), QStringLiteral("strength"));
        QCOMPARE(strength.value("label").toString(), QStringLiteral("Strength"));
        QVERIFY(strength.value("numeric").toBool() && strength.value("advanced").toBool());
        QCOMPARE(strength.value("low").toInt(), 10);
        QCOMPARE(strength.value("high").toInt(), 100);
        QCOMPARE(strength.value("current").toString(), QStringLiteral("100"));
        const auto current = [&panel] { return panel.inputs().at(0).toMap().value("current").toString(); };
        for (const QString &bad : {QStringLiteral("9"), QStringLiteral("101"), QStringLiteral("0.5"), QStringLiteral("x"), QString()})
            panel.setInput(QStringLiteral("strength"), bad);
        QCOMPARE(current(), QStringLiteral("100"));
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(!m_scene->started("run").last().contains(QStringLiteral("strength")), qPrintable(m_scene->started("run").last())); // the default says nothing
        panel.setInput(QStringLiteral("strength"), QStringLiteral("55"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("20"));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY2(m_scene->started("run").last().startsWith(QStringLiteral("run fill --prompt a fern --input strength=55 --input repaint_margin=20 --json ")), qPrintable(m_scene->started("run").last()));
    }

    // The prompt history is the task bar's (#847, OpenFill's Up and Down): per Fugue action, newest first, stepping only while the field is empty
    // or shows one of them, and what a run says is remembered there. A store of the test's here; the window test uses the real CanvasActions.
    void upAndDownStepThroughTheEarlierPromptsOfTheChosenAction() {
        QHash<QString, QStringList> store{{"generative-fill", {"a fern", "a red umbrella"}}, {"create-layer", {"a wide beach"}}};
        QStringList asked;
        PhotoCraftPanel panel;
        tune(panel);
        QVERIFY(!panel.stepHistory(true)); // no store given: nothing to step through
        panel.setHistory([&](const QString &action) { asked << action; return store.value(action); },
                         [&](const QString &action, const QString &prompt) { store[action].removeAll(prompt); store[action].prepend(prompt); });
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.stepHistory(true));
        QCOMPARE(asked.last(), QStringLiteral("generative-fill"));
        QCOMPARE(panel.prompt(), QStringLiteral("a fern"));
        QVERIFY(panel.stepHistory(true));
        QCOMPARE(panel.prompt(), QStringLiteral("a red umbrella"));
        QVERIFY(panel.stepHistory(true)); // the end: it stays on the oldest
        QCOMPARE(panel.prompt(), QStringLiteral("a red umbrella"));
        QVERIFY(panel.stepHistory(false));
        QCOMPARE(panel.prompt(), QStringLiteral("a fern"));
        QVERIFY(panel.stepHistory(false));
        QCOMPARE(panel.prompt(), QString()); // back to the empty field
        QVERIFY(panel.stepHistory(false));
        QCOMPARE(panel.prompt(), QString());
        // The person's own words are not replaced: the key is left to the cursor.
        panel.setPrompt(QStringLiteral("my own words"));
        QVERIFY(!panel.stepHistory(true));
        QCOMPARE(panel.prompt(), QStringLiteral("my own words"));
        panel.setPrompt(QString());
        QVERIFY(panel.stepHistory(true)); // typing then clearing starts again at the newest
        QCOMPARE(panel.prompt(), QStringLiteral("a fern"));
        panel.setPrompt(QStringLiteral("a fern, bigger")); // an earlier prompt, edited, is the person's now
        QVERIFY(!panel.stepHistory(true));
        // An action with no prompt has no history to walk.
        panel.setPrompt(QString());
        panel.selectAction(QStringLiteral("remove"));
        QVERIFY(!panel.stepHistory(true));
        // A run remembers its words in the same store, newest first, once; none are remembered for an empty prompt.
        panel.selectAction(QStringLiteral("fill"));
        m_scene->write("fill.script", R"({"event": "done", "layer": "Fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        panel.setPrompt(QStringLiteral("  a lamp "));
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(store.value("generative-fill"), (QStringList{"a lamp", "a fern", "a red umbrella"}));
        panel.setPrompt(QString());
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(store.value("generative-fill").size(), 3);
    }

    // The list is that of the Fugue action that runs, so Create's two results (a new image, a layer) have one each, as the task bar's two actions do.
    void theHistoryKeyIsTheFugueActionThatRuns() {
        m_scene->write("actions.json", QString::fromUtf8(createRows()));
        QHash<QString, QStringList> store{{"create", {"a barn"}}, {"create-layer", {"a wide beach"}}};
        QStringList asked;
        PhotoCraftPanel panel;
        tune(panel);
        panel.setHistory([&](const QString &action) { asked << action; return store.value(action); }, [](const QString &, const QString &) {});
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(panel.stepHistory(true));
        QCOMPARE(asked.last(), QStringLiteral("create"));
        QCOMPARE(panel.prompt(), QStringLiteral("a barn"));
        panel.setPrompt(QString());
        panel.setInput(QStringLiteral("result_as"), QStringLiteral("layer"));
        QVERIFY(panel.stepHistory(true));
        QCOMPARE(asked.last(), QStringLiteral("create-layer"));
        QCOMPARE(panel.prompt(), QStringLiteral("a wide beach"));
    }

    // The person's own workflows (slice 5 D2, D4, D5): which qualify, what each makes, and the words of each row.
    void ownWorkflowsQualifyByTheirGraphAndAreWordedByTheirBlock() {
        const QList<ActionRow> companion = *parseActions(R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "inputs": [], "result": "layer"},
            {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "result": "document",
             "inputs": [{"name": "method", "choices": ["fast", "best"], "default": "fast", "fugue_actions": {"fast": "upscale", "best": "upscale-best-detail"}}]},
            {"name": "workflow", "fugue_action": "workflow", "selection": "optional", "prompt": "optional", "seed": true, "inputs": [], "result": "layer", "count": {"max": 4}}])",
                                                             nullptr);
        QList<canvas::ActionEntry> entries;
        for (const Own &own : std::initializer_list<Own>{
                 Own("my-fill", {"prompt", "seed", "model"}).glyphed("not-a-lucide-glyph"),          // a layer, with variations
                 Own("poster", {"seed"}).at("none").writing({}).making({"new"}).glyphed("sparkles").described("Makes a poster."),                                                               // a document
                 Own("pick-sky", {"prompt", "seed"}).at("optional").writing({}).selecting({"select"}), // a selection
                 Own("two-layers", {"seed"}).writing({"a", "b"}),                                     // no variations: two Writes
                 Own("newer").brokenBy("Needs a newer Fugue."),                                                // broken: listed
                 Own("generative-fill", {"prompt"}),           // Fill runs it already
                 Own("upscale-best-detail"),               // so does Upscale's Best detail
                 Own("grow").at("bounds"),                    // Expand's own arguments
                 Own("click").clicked(),                      // needs a click
                 Own("onto-layer", {"layer"}),                 // writes onto the person's layer
                 Own("both").making({"new"}),                          // New and Write together
                 Own("nothing").writing({}),                          // makes nothing PhotoCraft can take
                 Own("bundled").bundled()})                         // not the person's
            entries << own.entry();
        const QList<ShownAction> rows = ownActions(entries, companion);
        QStringList names;
        for (const ShownAction &row : rows)
            names << row.row.name;
        QCOMPARE(names, (QStringList{"workflow:my-fill", "workflow:poster", "workflow:pick-sky", "workflow:two-layers", "workflow:newer"}));
        const ShownAction &fill = rows.at(0);
        QCOMPARE(fill.row.fugueAction, QStringLiteral("my-fill"));
        QCOMPARE(fill.place, ActionPlace::Own);
        QCOMPARE(fill.label, QStringLiteral("My fill"));
        QCOMPARE(fill.verb, QStringLiteral("Run"));
        QCOMPARE(fill.glyph, QStringLiteral("workflow")); // not in Fugue's icon font
        QCOMPARE(fill.row.result, ResultKind::Layer);
        QCOMPARE(fill.row.selection, Need::Required);
        QCOMPARE(fill.row.prompt, Need::Optional);
        QCOMPARE(fill.promptLabel, QStringLiteral("What to paint"));
        QVERIFY(fill.description.isEmpty()); // it has a prompt: no line under the bar
        QVERIFY(fill.row.seed);
        QCOMPARE(fill.row.countMax, 4);
        QCOMPARE(fill.inputs.size(), 1);
        QVERIFY(fill.inputs.at(0).model && fill.inputs.at(0).advanced);
        QCOMPARE(fill.inputs.at(0).name, QStringLiteral("model"));
        const ShownAction &poster = rows.at(1);
        QCOMPARE(poster.row.result, ResultKind::Document);
        QCOMPARE(poster.row.selection, Need::None);
        QCOMPARE(poster.row.prompt, Need::None);
        QCOMPARE(poster.glyph, QStringLiteral("sparkles"));
        QCOMPARE(poster.description, QStringLiteral("Makes a poster."));
        QCOMPARE(poster.row.countMax, 4);
        QCOMPARE(rows.at(2).row.result, ResultKind::Selection);
        QCOMPARE(rows.at(2).row.selection, Need::Optional);
        QCOMPARE(rows.at(2).row.countMax, 1); // one selection at a time
        QVERIFY(rows.at(2).promptLabel.isEmpty()); // a label that only names its role says nothing: the generic words show
        QCOMPARE(rows.at(3).label, QStringLiteral("two-layers")); // a blank name: its id
        QCOMPARE(rows.at(3).row.countMax, 1); // two Writes: no variations
        const ShownAction &newer = rows.at(4);
        QCOMPARE(newer.label, QStringLiteral("newer")); // no block read: its id
        QCOMPARE(newer.row.selection, Need::None);
        QCOMPARE(newer.row.prompt, Need::None);
    }

    // The panel lists own workflows only for a companion with the `workflow` route, under "Your workflows", and runs one by that route (D3);
    // a broken one stays listed, says Fugue's reason and holds Run back (D4).
    void anOwnWorkflowIsListedOnlyWithTheRouteAndRunsByIt() {
        const QString fill = R"({"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "inputs": [], "result": "layer"})";
        m_scene->write("actions.json", "[" + fill + "]");
        m_scene->write("workflow.script", R"({"event": "done", "layer": "My fill", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        const QList<canvas::ActionEntry> entries{Own("my-fill", {"prompt", "seed", "model"}).entry(),
                                                 Own("newer").brokenBy("Needs a newer Fugue.").entry()};
        PhotoCraftPanel panel;
        tune(panel);
        panel.setOwnWorkflows([&] { return entries; });
        panel.setReadiness(
            [](const QString &action, const QString &) {
                ModelsReadiness out;
                out.kind = action == QLatin1String("newer") ? ModelsReadiness::Kind::Broken : ModelsReadiness::Kind::Ready;
                out.reason = action == QLatin1String("newer") ? QStringLiteral("Needs a newer Fugue.") : QString();
                return out;
            },
            [](const QString &, const QString &) {});
        panel.setModelChoices([](const QString &) {
            return QVariantList{QVariantMap{{"value", ""}, {"title", "Klein"}, {"here", true}, {"own", true}},
                                QVariantMap{{"value", "klein-q8.gguf"}, {"title", "Klein Q8"}, {"here", true}, {"own", false}}};
        });
        const auto groups = [&] {
            QStringList out;
            for (const QVariant &row : panel.actionOptions())
                out << row.toMap().value("value").toString() + "=" + row.toMap().value("group").toString();
            return out;
        };
        panel.setActive(true);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(groups(), QStringList{"fill=bar"}); // an older companion: no route, no own rows
        m_scene->write("actions.json", "[" + fill + R"(, {"name": "workflow", "fugue_action": "workflow", "selection": "optional", "prompt": "optional", "seed": true, "inputs": [], "result": "layer", "count": {"max": 4}}])");
        panel.refreshActions();
        SOON_COMPARE(groups(), (QStringList{"fill=bar", "workflow:my-fill=own", "workflow:newer=own"}));
        // A broken one: listed, Fugue's reason, Run held back.
        panel.selectAction(QStringLiteral("workflow:newer"));
        QCOMPARE(panel.modelsText(), QStringLiteral("Needs a newer Fugue."));
        QVERIFY(!panel.canGenerate());
        // My fill: its prompt, a fixed seed, three variations and another model, sent by the generic route with Fugue's own keys.
        panel.selectAction(QStringLiteral("workflow:my-fill"));
        QCOMPARE(panel.primaryText(), QStringLiteral("Run"));
        QCOMPARE(panel.promptLabel(), QStringLiteral("What to paint"));
        panel.setPrompt(QStringLiteral("a brass lamp"));
        panel.setSeedText(QStringLiteral("7"));
        panel.setVariationCount(3);
        panel.setInput(QStringLiteral("model"), QStringLiteral("klein-q8.gguf"));
        QCOMPARE(panel.primaryText(), QStringLiteral("Run 3"));
        SOON_VERIFY(panel.canGenerate());
        QVERIFY(panel.generate());
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        const QString line = m_scene->started("run").last();
        QVERIFY2(line.startsWith(QStringLiteral("run workflow --fugue-action my-fill --result layer --selection required --title=My fill --prompt a brass lamp "
                                                "--seed 7 --count 3 --set model=klein-q8.gguf --json ")),
                 qPrintable(line));
        QCOMPARE(panel.prompt(), QStringLiteral("a brass lamp")); // the draft is the row's own
        panel.selectAction(QStringLiteral("fill"));
        QVERIFY(panel.prompt().isEmpty());
    }

    // An own workflow's inputs under Options (slice 5 C, D6 and D8), each read from its target as the App form reads it.
    void anOwnWorkflowsInputsAreRowsOfTheirKind() {
        Registry registry;
        const QList<canvas::ActionEntry> entries{test_support::knobs(registry)};
        QVERIFY(ownActions(entries, {}).at(0).inputs.isEmpty()); // without a registry: every input at its default
        const QList<ShownInput> inputs = ownActions(entries, {}, &registry).at(0).inputs;
        QStringList names;
        for (const ShownInput &input : inputs) {
            names << input.name;
            QVERIFY(input.advanced); // all under Options
        }
        QCOMPARE(names, (QStringList{"look", "sharpen", "extra", "steps", "strength", "reference"})); // cfg is not whole: not asked
        const auto words = [](const ShownInput &input) {
            QStringList out;
            for (const ShownChoice &choice : input.choices)
                out << choice.value + "=" + choice.text;
            return out;
        };
        // A choice: the block's words, the target's default in force.
        QCOMPARE(inputs.at(0).label, QStringLiteral("Look"));
        QCOMPARE(words(inputs.at(0)), (QStringList{"soft=soft", "hard=hard", "flat=flat"}));
        QCOMPARE(inputs.at(0).def, QStringLiteral("hard"));
        // A boolean and a switch: On and Off, sent as true and false; a label left out is the key.
        QCOMPARE(inputs.at(1).label, QStringLiteral("sharpen"));
        QCOMPARE(words(inputs.at(1)), (QStringList{"true=On", "false=Off"}));
        QCOMPARE(inputs.at(1).def, QStringLiteral("true"));
        QCOMPARE(words(inputs.at(2)), (QStringList{"true=On", "false=Off"}));
        QCOMPARE(inputs.at(2).def, QStringLiteral("true")); // a stage the file has runs
        // A whole number: its range, the workflow's value as the default.
        QVERIFY(inputs.at(3).numeric && !inputs.at(3).percent);
        QCOMPARE(inputs.at(3).low, 1);
        QCOMPARE(inputs.at(3).high, 50);
        QCOMPARE(inputs.at(3).def, QStringLiteral("12"));
        // Strength: Fugue's word, in percent from the block's least.
        QCOMPARE(inputs.at(4).label, QStringLiteral("Strength"));
        QVERIFY(inputs.at(4).numeric && inputs.at(4).percent);
        QCOMPARE(inputs.at(4).low, 5);
        QCOMPARE(inputs.at(4).high, 100);
        QCOMPARE(inputs.at(4).def, QStringLiteral("100"));
        // A picture file: none at first.
        QVERIFY(inputs.at(5).file && inputs.at(5).choices.isEmpty() && !inputs.at(5).numeric);
        QCOMPARE(inputs.at(5).label, QStringLiteral("Reference"));
        QVERIFY(inputs.at(5).fileNeeded && inputs.at(5).fileSwitch.isEmpty()); // the workflow holds none, and no switch takes it out
        // Strength on a target with no most and a block that says none: up to 100%.
        QList<canvas::ActionEntry> open = entries;
        for (canvas::ActionInput &input : open.first().action->inputs)
            if (input.role == QLatin1String("strength")) {
                input.targets = {*PortRef::parse(QStringLiteral("k.amount"))};
                input.min.reset();
            }
        const ShownInput strength = ownActions(open, {}, &registry).at(0).inputs.at(4);
        QCOMPARE(strength.name, QStringLiteral("strength"));
        QCOMPARE(strength.low, 1);
        QCOMPARE(strength.high, 100);
        QCOMPARE(strength.def, QStringLiteral("50"));
    }

    // The panel sends an own workflow's inputs as `--set key=value` (strength over 100, the file's absolute path), says the changed ones in the
    // Options summary, and keeps the file across opens (D8).
    void anOwnWorkflowsInputsAreSentAndTheFileIsKept() {
        m_scene->write("actions.json", R"([{"name": "workflow", "fugue_action": "workflow", "selection": "optional", "prompt": "optional", "seed": true, "inputs": [], "result": "layer"}])");
        m_scene->write("workflow.script", R"({"event": "done", "layer": "x", "seconds": {"out": 1, "fugue": 1, "back": 1}}
)");
        Registry registry;
        const QList<canvas::ActionEntry> entries{test_support::knobs(registry)};
        QTemporaryDir dir;
        const QString kept = dir.filePath(QStringLiteral("photocraft.json"));
        const QString picture = dir.filePath(QStringLiteral("my ref.png"));
        QVERIFY(QImage(8, 8, QImage::Format_RGB32).save(picture));
        QString stored;
        {
            PhotoCraftPanel panel;
            tune(panel);
            panel.setChoicePath(kept);
            panel.setOwnWorkflows([&] { return entries; }, &registry);
            panel.refresh();
            SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
            panel.selectAction(QStringLiteral("workflow:knobs"));
            QVERIFY(panel.optionsSummary().isEmpty());
            panel.setInput(QStringLiteral("look"), QStringLiteral("flat"));
            panel.setInput(QStringLiteral("sharpen"), QStringLiteral("false"));
            panel.setInput(QStringLiteral("steps"), QStringLiteral("20"));
            panel.setInput(QStringLiteral("strength"), QStringLiteral("80"));
            panel.setInput(QStringLiteral("reference"), QStringLiteral("relative.png")); // not a path Fugue can find: refused
            QVERIFY(panel.optionsSummary().indexOf(QStringLiteral(".png")) < 0);
            QCOMPARE(panel.blocker(), QStringLiteral("Choose a picture for Reference.")); // the run needs one
            panel.setInput(QStringLiteral("reference"), QUrl::fromLocalFile(picture).toString()); // the file dialog's answer
            QVariantMap row;
            for (const QVariant &each : panel.inputs())
                if (each.toMap().value("name") == QLatin1String("reference"))
                    row = each.toMap();
            QVERIFY(row.value("file").toBool() && !row.value("missing").toBool());
            // Taken into Fugue's inputs folder, as the window's Load Image takes a picture: a run may read it wherever it was.
            stored = row.value("current").toString();
            QCOMPARE(QFileInfo(stored).absolutePath(), QDir::cleanPath(inputsDir()));
            QVERIFY2(row.value("fileName").toString().startsWith(QStringLiteral("my_ref-")), qPrintable(stored));
            QCOMPARE(panel.optionsSummary(), QStringLiteral("Look flat · sharpen Off · Steps 20 · Strength 80% · ") + QFileInfo(stored).fileName());
            QVERIFY(panel.blocker().isEmpty());
            QVERIFY(panel.generate());
            SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
            const QString line = m_scene->started("run").last();
            QVERIFY2(line.contains(QStringLiteral(" --set look=flat --set sharpen=false --set extra=true --set steps=20 --set strength=0.8 --set reference=%1 --json").arg(stored)),
                     qPrintable(line));
        }
        // Opened again: the file is still chosen. Gone meanwhile, it is said, in its row and as what holds the run back; × takes it away.
        QVERIFY(QFile::remove(stored));
        PhotoCraftPanel again;
        tune(again);
        again.setChoicePath(kept);
        again.setOwnWorkflows([&] { return entries; }, &registry);
        again.refresh();
        SOON_COMPARE(again.phaseName(), QStringLiteral("ready"));
        again.selectAction(QStringLiteral("workflow:knobs"));
        QCOMPARE(again.optionsSummary(), QFileInfo(stored).fileName());
        for (const QVariant &each : again.inputs())
            if (each.toMap().value("name") == QLatin1String("reference"))
                QVERIFY(each.toMap().value("missing").toBool());
        QCOMPARE(again.blocker(), QStringLiteral("The picture %1 is no longer there.").arg(QFileInfo(stored).fileName()));
        QVERIFY(!again.canGenerate());
        again.setInput(QStringLiteral("reference"), QString());
        QVERIFY(again.optionsSummary().isEmpty());
        again.setInput(QStringLiteral("reference"), QStringLiteral("/no/such/picture.png")); // a file that cannot be taken: said, and nothing kept
        QVERIFY(again.blocker().startsWith(QStringLiteral("Could not take the picture: ")));
        again.setInput(QStringLiteral("reference"), picture);
        QVERIFY(again.blocker().isEmpty());
        QVERIFY(again.generate());
        SOON_COMPARE(again.phaseName(), QStringLiteral("ready"));
        QVERIFY2(m_scene->started("run").last().contains(QStringLiteral("reference=") + QDir::cleanPath(inputsDir())), qPrintable(m_scene->started("run").last()));
    }

    // The own rows follow Fugue's actions when the panel is idle, hold still while a run goes, and follow again when it ends.
    void ownRowsFollowFuguesActionsButNotDuringARun() {
        m_scene->write("actions.json", R"([{"name": "workflow", "fugue_action": "workflow", "selection": "optional", "prompt": "optional", "seed": true, "inputs": [], "result": "layer"}])");
        m_scene->write("workflow.script", QStringLiteral("until %1\n{\"event\": \"done\", \"layer\": \"x\", \"seconds\": {\"out\": 1, \"fugue\": 1, \"back\": 1}}\n").arg(m_scene->gate(1)));
        QList<canvas::ActionEntry> entries{Own("one").entry()};
        PhotoCraftPanel panel;
        tune(panel);
        panel.setOwnWorkflows([&] { return entries; });
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        const auto names = [&] {
            QStringList out;
            for (const QVariant &row : panel.actionOptions())
                out << row.toMap().value("value").toString();
            return out;
        };
        QCOMPARE(names(), QStringList{"workflow:one"});
        entries << Own("two").entry();
        panel.readinessChanged();
        QCOMPARE(names(), (QStringList{"workflow:one", "workflow:two"}));
        QVERIFY(panel.generate());
        SOON_VERIFY(panel.running());
        entries.removeFirst(); // deleted while it runs
        panel.readinessChanged();
        QCOMPARE(names(), (QStringList{"workflow:one", "workflow:two"}));
        m_scene->open(1);
        SOON_COMPARE(names(), QStringList{"workflow:two"});
    }

    // The words of slice 2 (spec 4.3): the action bar's order and groups, the primary says what pressing it does, a form with nothing to fill in
    // says what the action does, and Options lists what is not at its default and is kept across opens with the action and the count.
    void theActionsVerbsAndOptionsAreWordedAndKept() {
        QTemporaryDir kept;
        const QString file = kept.filePath(QStringLiteral("photocraft.json"));
        PhotoCraftPanel panel;
        tune(panel);
        panel.setChoicePath(file);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QStringList order, groups;
        for (const QVariant &row : panel.actionOptions()) {
            order << row.toMap().value(QStringLiteral("short")).toString();
            groups << row.toMap().value(QStringLiteral("group")).toString();
        }
        QCOMPARE(order, (QStringList{"Fill", "Remove", "Expand", "Remove background", "Upscale"})); // Fugue's order, not the companion's
        QCOMPARE(groups, (QStringList{"bar", "bar", "bar", "picture", "picture"}));
        QCOMPARE(panel.primaryText(), QStringLiteral("Generate"));
        QVERIFY(panel.description().isEmpty());
        panel.setVariationCount(3);
        QCOMPARE(panel.primaryText(), QStringLiteral("Generate 3"));
        const QList<std::pair<QString, QString>> verbs{{"remove", "Remove"}, {"expand", "Expand"}, {"upscale", "Upscale"}, {"cutout", "Remove background"}};
        for (const auto &[name, verb] : verbs) {
            panel.selectAction(name);
            QCOMPARE(panel.primaryText(), verb);
        }
        panel.selectAction(QStringLiteral("remove"));
        QCOMPARE(panel.description(), QStringLiteral("Removes what is selected and fills in from around it."));
        panel.selectAction(QStringLiteral("fill"));
        QVERIFY(panel.optionsSummary().isEmpty()); // all at their defaults
        panel.setInput(QStringLiteral("strength"), QStringLiteral("80"));
        panel.setSeedText(QStringLiteral("42"));
        QCOMPARE(panel.optionsSummary(), QStringLiteral("Strength 80% · Seed 42"));
        panel.setInput(QStringLiteral("strength"), QStringLiteral("100"));
        panel.setSeedText(QString());
        QVERIFY(panel.optionsSummary().isEmpty());
        QVERIFY(!panel.optionsOpen());
        panel.setOptionsOpen(true);
        const Result<QJsonObject> read = readJsonObject(file);
        QVERIFY(read);
        QCOMPARE(read->value(QStringLiteral("action")).toString(), QStringLiteral("fill"));
        QCOMPARE(read->value(QStringLiteral("variations")).toInt(), 3);
        QVERIFY(read->value(QStringLiteral("options")).toBool());
        PhotoCraftPanel again;
        tune(again);
        again.setChoicePath(file);
        again.refresh();
        SOON_COMPARE(again.phaseName(), QStringLiteral("ready"));
        QVERIFY(again.optionsOpen());
        QCOMPARE(again.variationCount(), 3);
    }

    // One field (spec 4.2): empty is random, digits fix it, the dice fixes a new number, Up and Down step a fixed one.
    void theSeedIsOneFieldEmptyIsRandom() {
        PhotoCraftPanel panel;
        QVERIFY(panel.seedText().isEmpty());
        QVERIFY(!panel.stepSeed(1)); // random has no number to step
        panel.rollSeed();
        QVERIFY(!panel.seedText().isEmpty());
        panel.setSeedText(QStringLiteral("7"));
        QVERIFY(panel.stepSeed(1));
        QCOMPARE(panel.seedText(), QStringLiteral("8"));
        QVERIFY(panel.stepSeed(-1));
        panel.setSeedText(QStringLiteral("0"));
        QVERIFY(!panel.stepSeed(-1)); // held at the end
        panel.setSeedText(QStringLiteral("not a number"));
        QCOMPARE(panel.seedText(), QStringLiteral("0"));
        panel.setSeedText(QStringLiteral("-5"));
        QCOMPARE(panel.seedText(), QStringLiteral("0"));
        panel.setSeedText(QStringLiteral("9999999999999999")); // past the largest seed (2^53 - 1): the largest, so the field shows what is sent
        QCOMPARE(panel.seedText(), QStringLiteral("9007199254740991"));
        panel.setSeedText(QString());
        QVERIFY(panel.seedText().isEmpty());
    }

    // Doors from PhotoCraft (#847 slice 4): from the first time the window is shown, `doors` runs. Fugue… brings the window; an action's door runs
    // it with no words; a run that ends while the window has not the keyboard is a notice in PhotoCraft; quitting ends the companion's input.
    void aDoorBringsTheWindowOrRunsItsActionAndTheEndIsToldInPhotoCraft() {
        m_scene->write("remove.script", QStringLiteral(R"({"event": "done", "layer": "Remove", "seconds": {"out": 0.1, "fugue": 1.0, "back": 0.1}})"
                                                       "\n"));
        m_scene->write("doors.script", QStringLiteral("{\"event\": \"ready\"}\n{\"event\": \"door\", \"door\": \"panel\"}\nuntil %1\n"
                                                      "{\"event\": \"door\", \"door\": \"remove\"}\nuntil %2\n{\"event\": \"door\", \"door\": \"select-subject\"}\n")
                                           .arg(m_scene->gate(1), m_scene->gate(2)));
        {
            PhotoCraftPanel panel;
            tune(panel);
            QSignalSpy raised(&panel, &PhotoCraftPanel::raiseRequested);
            panel.setActive(true);
            SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
            SOON_COMPARE(raised.size(), 1); // Fugue…
            QCOMPARE(m_scene->started("doors"), QStringList{QStringLiteral("doors --json FUGUE_BIN=/opt/this/fugue")});
            m_scene->open(1);
            SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
            QVERIFY(m_scene->started("run").value(0).startsWith(QStringLiteral("run remove ")));
            QCOMPARE(panel.action(), QStringLiteral("remove"));
            QCOMPARE(raised.size(), 1); // it ran: the window stays where it is
            SOON_VERIFY(m_scene->read("notices").contains(QStringLiteral(R"({"notice":{"title":"Fugue: Remove done","tone":"good"}})")));
            // An action this companion does not list brings the window; with the window focused no notice is sent.
            panel.setFocused(true);
            m_scene->open(2);
            SOON_COMPARE(raised.size(), 2);
        }
        QVERIFY(m_scene->saw(QStringLiteral("end doors"))); // the panel went: the end of its input ended it
        QCOMPARE(m_scene->read("notices").count('\n'), 1);
    }

    // A run from a door that fails is told in PhotoCraft in the window's own line, which names the action once (driven 2026-12-08: the notice said
    // "Remove background failed. Remove background did not finish. …").
    void aDoorsFailedRunIsToldInTheWindowsOwnLine() {
        m_scene->write("remove.script", QStringLiteral(R"({"event": "failed", "reason": "The model is busy."})" "\n"));
        m_scene->write("doors.script", QStringLiteral("{\"event\": \"ready\"}\nuntil %1\n{\"event\": \"door\", \"door\": \"remove\"}\n").arg(m_scene->gate(1)));
        PhotoCraftPanel panel;
        tune(panel);
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        m_scene->open(1);
        SOON_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        SOON_COMPARE(m_scene->read("notices").trimmed(),
                     QStringLiteral(R"({"notice":{"title":"Fugue: Remove did not finish. The model is busy.","tone":"bad"}})"));
    }

    // A door's run is for the document it was picked in: `--document` goes with it, and the companion's refusal once another picture is active
    // (code document_changed) asks for the pick again, in the window and in PhotoCraft.
    void aDoorsRunNamesItsDocumentAndARefusalAsksForThePickAgain() {
        m_scene->write("remove.script", QStringLiteral(R"({"event": "failed", "reason": "The active document is now nook.jpg, not photo.png.", )"
                                                       R"("code": "document_changed"})" "\n"));
        m_scene->write("doors.script", QStringLiteral("{\"event\": \"ready\"}\nuntil %1\n{\"event\": \"door\", \"door\": \"remove\", \"document\": \"0:photo.png\"}\n")
                                           .arg(m_scene->gate(1)));
        PhotoCraftPanel panel;
        tune(panel);
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        m_scene->open(1);
        SOON_COMPARE(panel.resultKind(), QStringLiteral("failed"));
        QVERIFY(m_scene->started("run").value(0).contains(QStringLiteral(" --document 0:photo.png ")));
        QCOMPARE(panel.failureLine(), QStringLiteral("You switched pictures before Remove started. Pick it again."));
        QCOMPARE(panel.failureDetails(), QStringLiteral("The active document is now nook.jpg, not photo.png.\nCode: document_changed")); // which pictures
        SOON_COMPARE(m_scene->read("notices").trimmed(),
                     QStringLiteral(R"({"notice":{"title":"Fugue: You switched pictures before Remove started. Pick it again.","tone":"bad"}})"));
    }

    // A companion the person chose that is older than `doors` (argparse's usage error, exit 2) is said by where it was chosen, with the path
    // on PATH; it is not asked again, and the line goes when dismissed. Another end of `doors` is not this.
    void aChosenCompanionWithoutDoorsIsSaidNamingWhereItIs() {
        m_scene->write("doors.exit", "2");
        {
            PhotoCraftPanel panel;
            tune(panel);
            panel.setActive(true);
            SOON_VERIFY(panel.doorsProblem().startsWith(QStringLiteral("The companion that FUGUE_PHOTOCRAFT names, %1, is older than this Fugue").arg(fake())));
            panel.dismissDoorsProblem();
            QVERIFY(panel.doorsProblem().isEmpty());
        }
        QTemporaryDir bin;
        const QString onPath = bin.filePath("fugue-photocraft");
        QVERIFY(QFile::copy(fake(), onPath));
        QVERIFY(QFile::setPermissions(onPath, QFile::permissions(onPath) | QFile::ExeUser));
        qunsetenv("FUGUE_PHOTOCRAFT");
        {
            PhotoCraftPanel panel;
            tune(panel);
            panel.setSearchPaths({bin.path()});
            panel.setActive(true);
            SOON_COMPARE(panel.doorsProblem(), QStringLiteral("The fugue-photocraft at %1 is older than this Fugue, so PhotoCraft's Filter menu has no "
                                                              "Fugue rows. Update or remove it.").arg(onPath));
            QCOMPARE(m_scene->started("doors").size(), 2); // once per panel: never again
        }
        m_scene->write("doors.exit", "1"); // a `doors` that fails another way says nothing
        PhotoCraftPanel panel;
        tune(panel);
        panel.setSearchPaths({bin.path()});
        panel.setActive(true);
        SOON_COMPARE(m_scene->started("doors").size(), 3);
        QTest::qWait(200);
        QVERIFY(panel.doorsProblem().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestPhotoCraftPanel)
#include "test_photocraft_panel.moc"
