#pragma once

// The PhotoCraft panel's model (#847, docs/photocraft-panel.md): App.photoCraft in QML, `fugue photocraft` and File > PhotoCraft panel…
//
// A compact window that runs `fugue-photocraft` (the companion, which owns the PhotoCraft protocol) and shows what it says. This class owns the
// processes and the words; what the window knows at any moment is one `photocraft::State` (photocraft_state.h) changed only by `transition()`:
//
//  - `status --json`: asked once a second while the window is `active` (shown) and no fill or launch is going, never two at once (one process
//    at a time; a poll that finds one still running waits for the next tick), and once more as soon as a fill ends. A status that does not answer
//    in 5 seconds is ended and said.
//  - `launch --json`: Start PhotoCraft. Its answer is a pid and a port; the state then reads PhotoCraft's own status.
//  - `actions --json`: what the companion can do (photocraft_actions.h). Read when the companion is first found and again when it changes or
//    on `refreshActions()`, before the first status; the form is built from that table and from nothing else.
//  - `run NAME [--prompt TEXT] [--seed N] [--count N] [--input k=v]... --json`: Generate. JSON lines on stdout become events; a line that cannot be read is said (`problem`) and the
//    fill goes on. Cancel (Escape) sends SIGINT to the companion's whole process group, as Ctrl+C in a terminal does, so a wrapper (`uv run`)
//    passes it on; a companion that has not ended 10 seconds later is killed.
//
//  - `pick JOB N`, `keep JOB [N|all]` and `discard JOB` (each `--json`, one answer line): what a run with a count above 1 leaves to choose from, one
//    process at a time and only from the Choosing phase. The companion refuses any of them in plain words when PhotoCraft's document is no longer as the
//    run left it (`moved`), and the variations are then over.
//
// Every process gets `FUGUE_BIN` set to this program, so the companion uses this Fugue and not an older one on PATH. The companion is found by
// photocraft_companion.h each time it is run, so installing it while the window is open is enough.
//
// What Generate needs besides a Ready phase: the models of the chosen action (its `fugue_action`). That is the Canvas task bar's own question,
// asked of the same store (CanvasActions) through `setReadiness()` and answered by the same download (`Get ready`, CanvasActions::download): the
// panel keeps no list of models. The chosen action is kept across opens in a small state file (`setChoicePath`).

#include <functional>
#include <optional>
#include <QByteArray>
#include <QElapsedTimer>
#include <QMap>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include "engine/canvas_act.h"
#include "photocraft/photocraft_actions.h"
#include "photocraft/photocraft_companion.h"
#include "photocraft/photocraft_places.h"
#include "photocraft/photocraft_state.h"

namespace fugue {

class CanvasActions;

// Whether the models of the fill are here, as the panel says it.
struct ModelsReadiness {
    enum class Kind { Unknown, Ready, Missing, Downloading, Broken };
    Kind kind = Kind::Unknown; // Unknown: nothing was asked, nothing blocks
    int missing = 0;
    QString size;     // "8.9 GB", for a Missing
    QString license;  // a sentence on what the models may be used for ("License: Apache-2.0." or "License not stated."); empty: none to say
    QString progress; // "1 of 3 · 1.2 of 8.9 GB", for a Downloading
    QString reason;   // for a Broken: why the action cannot run (a file that does not read); empty for a pack missing (`packMissing`)
    bool packMissing = false; // Broken because the action's pack is not installed: the panel says which and where to get it
    bool canFetch = false; // there is something Get ready can download
};

// The models of the Fugue action `action` as the Canvas task bar asks for them (CanvasActions::actions(), downloading(), downloadLicense()). With
// `model` (a file's name from CanvasActions::modelChoices) the action as it runs with that file for its own model: a file that is here needs
// nothing, one only the catalog has is the download, with its size and licence.
ModelsReadiness readinessOfAction(CanvasActions &actions, const QString &action, const QString &model = {});

class PhotoCraftPanel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The phase by its name: checking, unavailable, not-running, starting, no-document, no-selection, ready, running, choosing, settling, finished.
    Q_PROPERTY(QString phase READ phaseName NOTIFY changed)
    // The actions: "loading" (not read yet), "ready" (the form is built from them), "failed" (`actionsProblem` says why) or "none" (the companion
    // lists none Fugue has words for). `actionOptions` is {value, text, short, glyph, group} for the action bar ("bar": a segment of its own; "make",
    // "select" or "picture": a heading of the More menu), `action` the chosen one's name (empty: none).
    Q_PROPERTY(QString actionsKind READ actionsKind NOTIFY changed)
    Q_PROPERTY(QString actionsProblem READ actionsProblem NOTIFY changed)
    Q_PROPERTY(QVariantList actionOptions READ actionOptions NOTIFY changed)
    Q_PROPERTY(QString action READ action NOTIFY changed)
    // The form of the chosen action, from its row: Generate's tip, whether the prompt shows (and is needed), whether the seed shows, and
    // one chooser for each input: {name, label, options: [{value, text}], current}.
    Q_PROPERTY(QString generateTip READ generateTip NOTIFY changed)
    Q_PROPERTY(bool showsPrompt READ showsPrompt NOTIFY changed)
    Q_PROPERTY(QString promptLabel READ promptLabel NOTIFY changed) // what the prompt is for: said by whether the action needs it
    Q_PROPERTY(bool showsSeed READ showsSeed NOTIFY changed)
    Q_PROPERTY(QString scopeHint READ scopeHint NOTIFY changed) // where an action that makes a selection looks; empty for any other
    Q_PROPERTY(QString description READ description NOTIFY changed) // one line for an action with nothing to fill in (Remove: what it does)
    // The primary's word: the chosen action's verb ("Generate", "Remove background"), "Generate 3" with variations, "Download and run" when the place
    // fetches models first, "Download 8.7 GB" when this computer lacks models it can get (the primary is then Get ready: `canGetReady`).
    Q_PROPERTY(QString primaryText READ primaryText NOTIFY changed)
    // The Options section (strength, margin, seed, model, run on): open or closed, kept across opens; closed, its header lists what is not at its
    // default ("Seed 42 · gx10"), empty when all are.
    Q_PROPERTY(bool optionsOpen READ optionsOpen WRITE setOptionsOpen NOTIFY changed)
    Q_PROPERTY(QString optionsSummary READ optionsSummary NOTIFY changed)
    Q_PROPERTY(QVariantList inputs READ inputs NOTIFY changed)
    // The Model of the chosen action, when its row has a model input (Fill, Expand, Create): {name, label, value (the file's name, "" the action's own),
    // text (what the chooser says), own}. Empty for any other action. `modelChoices()` lists what it can be.
    Q_PROPERTY(QVariantMap modelInput READ modelInput NOTIFY changed)
    // How many variations one Generate makes: only for an action whose row takes a count (`showsVariations`), 1 to `variationsMax`, 1 at first.
    Q_PROPERTY(bool showsVariations READ showsVariations NOTIFY changed)
    Q_PROPERTY(int variationsMax READ variationsMax NOTIFY changed)
    Q_PROPERTY(int variationCount READ variationCount NOTIFY changed)
    // The variations that wait for a choice (Choosing, and Settling while one is being done): `deciding` is either of them; the rows are {index,
    // preview (a picture file's url, empty: none), shown, text (its number), tip, name}; the title says which is shown ("Variation 2 of 3"); `settleWords` is
    // what is being done; `variationsProblem` what the companion refused and left as it was.
    Q_PROPERTY(bool deciding READ deciding NOTIFY changed)
    Q_PROPERTY(bool settling READ settling NOTIFY changed)
    Q_PROPERTY(QVariantList variationRows READ variationRows NOTIFY changed)
    Q_PROPERTY(QString variationsTitle READ variationsTitle NOTIFY changed)
    Q_PROPERTY(QString settleWords READ settleWords NOTIFY changed)
    Q_PROPERTY(QString variationsProblem READ variationsProblem NOTIFY changed)
    // While PhotoCraft cannot be used (Checking, Unavailable, NotRunning, Starting): the empty state's title ("PhotoCraft is not open"), its plain
    // line (`statusHint`), and the machine's own words (a path, an environment variable, the companion's reason) for its Details, empty when none.
    // Empty in the other phases.
    Q_PROPERTY(QString statusLine READ statusLine NOTIFY changed)
    Q_PROPERTY(QString statusDetails READ statusDetails NOTIFY changed)
    // The window's header caption: "nook.jpg · 200 × 330", "nook.jpg · no selection", "no picture open", or "not connected" while
    // PhotoCraft cannot be used; and PhotoCraft's version ("0.23.1"), empty when it has not said.
    Q_PROPERTY(QString documentLine READ documentLine NOTIFY changed)
    Q_PROPERTY(QString version READ version NOTIFY changed)
    // The status line is a problem to fix (no companion, a status that cannot be read, PhotoCraft not running), not a fact.
    Q_PROPERTY(bool statusIsProblem READ statusIsProblem NOTIFY changed)
    Q_PROPERTY(QString statusHint READ statusHint NOTIFY changed)
    Q_PROPERTY(bool canStart READ canStart NOTIFY changed)   // Start PhotoCraft is offered: PhotoCraft is not running (never while it runs)
    // The footer's way out of a dead end that Start PhotoCraft is not: "Check again" (PhotoCraft runs but cannot be used) or "Try again" (Fugue
    // cannot reach it); empty otherwise.
    Q_PROPERTY(QString recheckText READ recheckText NOTIFY changed)
    Q_PROPERTY(bool starting READ starting NOTIFY changed)   // `launch` is running
    // Generate: whether it may go, and when not, why in words (never empty then).
    Q_PROPERTY(bool canGenerate READ canGenerate NOTIFY changed)
    Q_PROPERTY(QString blocker READ blocker NOTIFY changed)
    Q_PROPERTY(QString prompt READ prompt WRITE setPrompt NOTIFY changed)
    // The seed: "" is random (a new one each time, none sent), digits the number that is sent.
    Q_PROPERTY(QString seedText READ seedText NOTIFY changed)
    // A fill is going: its state in words, the sampler's step (progress 0 to 1, -1 when it has none), the newest preview picture, Cancel.
    Q_PROPERTY(bool running READ running NOTIFY changed)
    // What the run that is going (or whose variations wait) was asked, as a caption: its words quoted and the count ("“a brass lamp” · 3
    // variations"), or the action's name when it has no words ("Remove").
    Q_PROPERTY(QString runCaption READ runCaption NOTIFY changed)
    Q_PROPERTY(QString runWords READ runWords NOTIFY changed)
    Q_PROPERTY(qreal progress READ progress NOTIFY changed)
    Q_PROPERTY(QUrl preview READ preview NOTIFY changed)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY changed)
    Q_PROPERTY(QString problem READ problem NOTIFY changed) // a line of the companion that could not be read
    // The last fill: "" (none), "done", "failed" or "cancelled", in words, and the file a failed one kept its result in.
    Q_PROPERTY(QString resultKind READ resultKind NOTIFY changed)
    Q_PROPERTY(QString resultText READ resultText NOTIFY changed)
    // The caption is a finished run's what and time ("Added “Fill” · 24.8 s"), one line beside the primary; not a sentence (Cancelled,
    // Kept, Discarded), which may take two.
    Q_PROPERTY(QString savedTo READ savedTo NOTIFY changed)
    // A failed run as the message says it: one line in plain words ("Generative fill did not finish. The graphics card ran out of memory.",
    // or for a run that finished but was not pasted the companion's own "Fugue's result is ready, but …"), and the machine's words for Details.
    Q_PROPERTY(QString failureLine READ failureLine NOTIFY changed)
    Q_PROPERTY(QString failureDetails READ failureDetails NOTIFY changed)
    // The models of the chosen action: "unknown", "ready", "missing", "downloading" or "broken", in words, with Get ready for a missing one.
    Q_PROPERTY(QString modelsKind READ modelsKind NOTIFY changed)
    Q_PROPERTY(QString modelsText READ modelsText NOTIFY changed)
    Q_PROPERTY(bool canGetReady READ canGetReady NOTIFY changed)
    // Where it runs (Run on): the places Fugue lists for the chosen action, the chosen one and what Fugue says of it (photocraft_places.h).
    Q_PROPERTY(fugue::PhotoCraftPlaces *places READ places CONSTANT)
    // The window is shown: the poll runs only then.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY changed)
    // The window has the keyboard: a run that ends while it has not is also told in PhotoCraft, as a notice (doors, below).
    Q_PROPERTY(bool focused READ focused WRITE setFocused NOTIFY changed)
    // The companion in use, as one line, or "" when none was found (the tip of the status line).
    Q_PROPERTY(QString companion READ companion NOTIFY changed)
    // A companion the person chose (PATH, the setting or the variable) that has no `doors`: one line that names it, else "" (doors, below).
    Q_PROPERTY(QString doorsProblem READ doorsProblem NOTIFY changed)

public:
    explicit PhotoCraftPanel(QObject *parent = nullptr);
    ~PhotoCraftPanel() override;

    static constexpr int kStatusLimitMs = 5000;
    static constexpr int kLaunchLimitMs = 60000;
    static constexpr int kCancelLimitMs = 10000;
    static constexpr int kActionsLimitMs = 10000;
    static constexpr int kDoorsRestartMs = 5000;

    // Where things come from, for a test or main(): the settings value of `photocraft_companion` (the environment variable is read at each run),
    // the PATH the companion is looked up on (empty: this process's), and what is set as FUGUE_BIN (empty: this program).
    void setSettingCommand(std::function<QString()> setting) { m_setting = std::move(setting); }
    void setSearchPaths(const QStringList &paths) { m_searchPaths = paths; }
    // The folder of the companion Fugue ships (bundledCompanionFolder(), the default); empty: none, as in a test that looks for none.
    void setBundledFolder(const QString &folder) { m_bundledFolder = folder; }
    void setFugueBinary(const QString &path) { m_fugueBin = path; }
    // The `fugue` that says where an action can run (`canvas places`): this program, from main(). None (the default) shows no Run on, as in the tests.
    void setPlacesProgram(const QString &program) { m_places->setProgram(program); }
    void setPollInterval(int ms);
    // Opens a file's folder (Show file); the default is the desktop's.
    void setOpener(std::function<void(const QUrl &)> opener) { m_opener = std::move(opener); }
    // The models of an action (a Fugue action's id): `read` says whether they are here, `fetch` downloads what is missing. Without them nothing
    // blocks. They are first read when the panel becomes active.
    // The second argument is the file chosen for the action's Model, "" for its own.
    void setReadiness(std::function<ModelsReadiness(const QString &, const QString &)> read, std::function<void(const QString &, const QString &)> fetch);
    // The models the Model chooser offers for a Fugue action (CanvasActions::modelChoices): [{value, title, size, here, own, note, id}]. Without it no
    // chooser lists anything.
    void setModelChoices(std::function<QVariantList(const QString &)> list) { m_listModels = std::move(list); }
    // Fugue's actions (CanvasActions::entries): the person's own become rows of their own (photocraft::ownActions) when the companion lists the
    // `workflow` route, read with the companion's actions and again with the models (a template saved meanwhile). Without it none show.
    // `registry` reads what each of their inputs is (a choice, a toggle, a range, a picture file: photocraft::ownActions); without it they run at their defaults.
    void setOwnWorkflows(std::function<QList<canvas::ActionEntry>()> list, const Registry *registry = nullptr) {
        m_listOwn = std::move(list);
        m_registry = registry;
    }
    // The prompt history is the Canvas task bar's own (CanvasActions::history and remember: per Fugue action, newest first, 200 of them, in canvas-prompts.json), so
    // what is typed here is there too and the other way round. Without it Up and Down do nothing.
    void setHistory(std::function<QStringList(const QString &)> read, std::function<void(const QString &, const QString &)> remember);
    // The file the chosen action, the Variations count and whether Options is open are kept in across opens (a small JSON file in the state
    // folder); empty keeps nothing. Read here.
    void setChoicePath(const QString &path);

    QString phaseName() const;
    photocraft::Phase phase() const { return m_state.phase; }
    const photocraft::State &state() const { return m_state; }
    QString statusLine() const;
    QString documentLine() const;
    QString version() const { return m_state.status.version; }
    bool statusIsProblem() const;
    QString statusHint() const;
    QString statusDetails() const;
    bool canStart() const;
    QString recheckText() const;
    bool starting() const { return m_state.phase == photocraft::Phase::Starting; }
    bool canGenerate() const { return blocker().isEmpty(); }
    QString blocker() const;
    QString actionsKind() const;
    QString actionsProblem() const;
    QVariantList actionOptions() const;
    QString action() const;
    QString generateTip() const;
    bool showsPrompt() const;
    QString promptLabel() const;
    bool showsSeed() const;
    QString scopeHint() const;
    QString description() const { return selected() ? selected()->description : QString(); }
    QString primaryText() const;
    bool optionsOpen() const { return m_optionsOpen; }
    void setOptionsOpen(bool open);
    QString optionsSummary() const;
    QVariantList inputs() const;
    QVariantMap modelInput() const;
    // What the Model chooser lists, from Fugue (`setModelChoices`): {value, title, detail (size, and that it is not here), note (the licence of one to
    // download), here, own, checked}, the action's own first, the files that are here, then the ones to download. Empty without a model input.
    Q_INVOKABLE QVariantList modelChoices() const;
    bool showsVariations() const;
    int variationsMax() const;
    int variationCount() const;
    bool deciding() const { return m_state.phase == photocraft::Phase::Choosing || m_state.phase == photocraft::Phase::Settling; }
    bool settling() const { return m_state.phase == photocraft::Phase::Settling; }
    QVariantList variationRows() const;
    QString variationsTitle() const;
    QString settleWords() const;
    QString variationsProblem() const { return deciding() ? m_state.last.variations.problem : QString(); }
    QString prompt() const { return m_prompts.value(action()); }
    void setPrompt(const QString &text);
    QString seedText() const;
    bool running() const { return m_state.phase == photocraft::Phase::Running; }
    QString runWords() const;
    qreal progress() const;
    QUrl preview() const;
    bool cancelling() const { return running() && m_state.run.cancelling; }
    QString problem() const { return m_state.run.problem; }
    QString resultKind() const;
    QString resultText() const;
    QString savedTo() const { return m_state.last.savedTo; }
    QString failureLine() const;
    QString failureDetails() const;
    // A reason as a message says it (spec 4.4): {line: its first sentence when that is plain words, else "", details: the rest, or all of it}. A
    // sentence with a path, a URL, an environment variable's name or a traceback in it is a machine's: only Details shows it.
    Q_INVOKABLE QVariantMap reasonWords(const QString &reason) const;
    QString runCaption() const;
    QString modelsKind() const;
    QString modelsText() const;
    bool canGetReady() const;
    bool active() const { return m_active; }
    void setActive(bool active);
    bool focused() const { return m_focused; }
    void setFocused(bool focused);
    QString companion() const;
    QString doorsProblem() const { return m_doorsProblem; }
    PhotoCraftPlaces *places() const { return m_places; }

    // Reads the status now, unless one is being read or a fill or a launch is going. The timer calls it.
    Q_INVOKABLE void refresh();
    // Start PhotoCraft (`launch`). Only from NotRunning.
    Q_INVOKABLE void start();
    // Generate: `run` the chosen action with what its form shows (the prompt, the seed when it is fixed, a choice for each input). Only when
    // canGenerate(); false (and nothing started) when not. `document` is the one a door was picked in (INDEX:NAME), which the companion refuses
    // to run on once another is active.
    Q_INVOKABLE bool generate(const QString &document = QString());
    // Cancel the run that is going (SIGINT). Nothing otherwise.
    Q_INVOKABLE void cancel();
    // Another action, by the companion's name (not while a run goes, and only one the list shows); kept for the next time the panel opens.
    Q_INVOKABLE void selectAction(const QString &name);
    // A choice of one input of the chosen action (a value it lists, a whole number in range for a numeric input, or for the Model a file's name from
    // `modelChoices()`, "" the action's own); kept while the panel is open. A picture file's input takes an absolute path or a file URL, "" for none,
    // and is kept in the choice file.
    Q_INVOKABLE void setInput(const QString &name, const QString &value);
    // How many variations the next Generate makes (kept while the panel is open; clamped to the chosen row's most).
    Q_INVOKABLE void setVariationCount(int count);
    // The variations of a finished run (only while they wait for a choice): show variation `index` (from 1), keep the shown one or one by its number,
    // keep them all, discard them. Each runs the companion once; the answer ends the variations or leaves them as they were.
    Q_INVOKABLE void pickVariation(int index);
    Q_INVOKABLE void keepVariation(int index = 0); // 0: the shown one
    Q_INVOKABLE void keepAllVariations();
    Q_INVOKABLE void discardVariations();
    // Read the companion's actions again (after a failure, or a companion updated in place).
    Q_INVOKABLE void refreshActions();
    // Get ready: download the models the chosen action lacks, through the same download the task bar uses.
    Q_INVOKABLE void getReady();
    // Show file: the folder a failed fill kept its result in.
    Q_INVOKABLE void showSavedFile();
    // The last result's × (a failure the window shows until the next run): it goes now. Nothing while a run goes or variations wait.
    Q_INVOKABLE void dismissResult();
    Q_INVOKABLE void dismissDoorsProblem();
    // The seed (not while a fill goes): digits fix it, "" makes it random again. The dice fixes a new random number; Up and Down step a fixed one by
    // one (false when there is none, or at the end of the range).
    Q_INVOKABLE void setSeedText(const QString &digits);
    // Up (`older`) and Down in the prompt step through the chosen action's earlier prompts, as the task bar's field does: only while the field is empty
    // or shows one of them (anything else is the person's text: false, and the key moves the cursor). False too when there is no history.
    Q_INVOKABLE bool stepHistory(bool older);
    Q_INVOKABLE void rollSeed();
    Q_INVOKABLE bool stepSeed(int steps);
    // The models changed (the actions were read again, a download moved): read them again and say so. Read the first time the window is shown.
    Q_INVOKABLE void readinessChanged();

signals:
    void changed();
    // A run ended: "done", "failed" or "cancelled".
    void finished(const QString &outcome);
    // A door in PhotoCraft asked for the window: Fugue… was picked, or an action that cannot run from there now.
    void raiseRequested();

private:
    void dispatch(const photocraft::Event &event);
    void requestStatus();
    void requestActions();
    void endActions(int exitCode, QProcess::ExitStatus how);
    void actionsFailed(const QString &why);
    void buildActions(); // m_actions from the companion's rows, and the own workflows when it lists the route
    void rebuildRows();  // buildActions() again with Fugue's current actions, unless a run or its variations hold the list
    void abortActions();
    const photocraft::ShownAction *selected() const;
    void actionChanged();
    QString choiceOf(const photocraft::ShownAction &action, const photocraft::ShownInput &input) const;
    // Whether an input matters now: it has no `onlyWhen`, or that input's current value is one of its choices.
    bool appliesNow(const photocraft::ShownAction &action, const photocraft::ShownInput &input) const;
    // The choices an input offers now: those its `follows` input's current value picks, else all of them.
    QList<photocraft::ShownChoice> choicesOf(const photocraft::ShownAction &action, const photocraft::ShownInput &input) const;
    // How the run answers now: the chosen result's (an input with `results`), else the row's.
    photocraft::ResultKind resultOf(const photocraft::ShownAction &action) const;
    // The Fugue action that runs now: the chosen method's (an input with `fugueActions`), else the row's. Its models are the ones to have.
    QString fugueActionOf(const photocraft::ShownAction &action) const;
    void readModels();
    // The model input of the action, if it has one, and the file chosen for it ("" the action's own).
    const photocraft::ShownInput *modelInputOf(const photocraft::ShownAction &action) const;
    QString fileBlocker(const photocraft::ShownAction &action) const;
    QString chosenModel(const photocraft::ShownAction &action) const;
    ModelsReadiness::Kind localModels() const;
    void saveChoice() const;
    QString resultWords() const;
    void forgetCaption(); // a Done or Cancelled caption goes: the action or the words changed
    void abortStatus();
    void endStatus(int exitCode, QProcess::ExitStatus how);
    void endLaunch(int exitCode, QProcess::ExitStatus how);
    void readFillOutput();
    void endFill(int exitCode, QProcess::ExitStatus how);
    void handleFillLine(const QByteArray &line);
    void settle(const photocraft::SettleAsk &ask);
    void endSettle(int exitCode, QProcess::ExitStatus how);
    void dropSettle();
    void keepThumbnails(photocraft::Variations &variations);
    void dropThumbnails();
    void keepFrame(const QString &path);
    void dropFrames();
    QProcess *makeProcess(bool ownGroup);
    void dropProcess(QProcess *&process);
    bool askFor();
    QString whyNotFound(const photocraft::Lookup &lookup) const;
    QString couldNotAsk(const QString &why) const;
    QString hintToInstall(const photocraft::Lookup &lookup) const;

    photocraft::State m_state;
    photocraft::Lookup m_lookup; // the last companion looked for
    QHash<QString, QString> m_prompts; // each action's own words: Create's never show in Fill
    bool m_seedFixed = false;
    qint64 m_seed = 0;
    bool m_active = false;
    QTimer m_poll;
    std::function<QString()> m_setting;
    QStringList m_searchPaths;
    std::optional<QString> m_bundledFolder; // unset: the one beside this program
    QString m_fugueBin;
    std::function<void(const QUrl &)> m_opener;
    std::function<ModelsReadiness(const QString &, const QString &)> m_readModels;
    std::function<void(const QString &, const QString &)> m_fetchModels;
    std::function<QVariantList(const QString &)> m_listModels;
    std::function<QList<canvas::ActionEntry>()> m_listOwn;
    const Registry *m_registry = nullptr;
    std::function<QStringList(const QString &)> m_readHistory;
    std::function<void(const QString &, const QString &)> m_remember;
    int m_historyStep = -1; // the earlier prompt the field shows (0: the newest); -1: none
    ModelsReadiness m_models;
    QVariantList m_modelRows; // the Model chooser's list for the chosen action (m_listModels), read with the models
    PhotoCraftPlaces *m_places = nullptr;

    // The actions: the table the form is built from, read by `actions --json` from the companion in `m_actionsFrom` (one command line; a
    // change of it reads them again). `m_wanted` is the chosen one's name (kept in `m_choicePath`), `m_choices` the choice of each input, by
    // "action/input", kept while the panel is open.
    enum class Listing { NotAsked, Loading, Ready, Failed };
    Listing m_listing = Listing::NotAsked;
    QList<photocraft::ActionRow> m_rows; // as the companion listed them
    QList<photocraft::ShownAction> m_actions;
    QString m_actionsWhy;
    QStringList m_actionsFrom;
    QProcess *m_actionsProcess = nullptr;
    QTimer m_actionsLimit;
    QString m_wanted;
    QString m_choicePath;
    QMap<QString, QString> m_choices;
    // An own workflow's picture files, by `<action>/<input>` as m_choices: kept in the choice file, so a reference stays chosen across opens (D8).
    QMap<QString, QString> m_files;
    QString m_fileError; // why the last picture chosen could not be taken (until another is chosen or the action changes)
    int m_variationCount = 1;
    bool m_optionsOpen = false;

    // One process per command: a status, a launch and a fill, made when they start and dropped when they end.
    QProcess *m_statusProcess = nullptr;
    QTimer m_statusLimit;
    QProcess *m_launchProcess = nullptr;
    QTimer m_launchLimit;
    QProcess *m_fillProcess = nullptr;
    QProcess *m_settleProcess = nullptr; // a pick, a keep or a discard
    // Doors from PhotoCraft (#847 slice 4, docs/photocraft-panel.md "Doors"): `doors --json` keeps Fugue's rows in PhotoCraft's Filter > Plug-ins
    // from the first time the window is shown until Fugue quits, and says which one is picked. A line on its input is a notice in PhotoCraft;
    // the end of its input tells it Fugue is gone, and it takes the rows away. It is started again when it ends.
    QProcess *m_doorsProcess = nullptr;
    QByteArray m_doorsBuffer;
    QTimer m_doorsRestart;
    QString m_doorsProblem;
    bool m_focused = false;
    void startDoors();
    void readDoors();
    void olderCompanion();
    void openDoor(const QString &door, const QString &document);
    void tellPhotoCraft(const QString &outcome);
    QByteArray m_settleOut, m_settleErr;
    QStringList m_thumbnails; // copies of the variations' pictures, taken when the run ends (the companion's own files go with a keep or a discard)
    QByteArray m_launchOut, m_launchErr;
    QByteArray m_fillBuffer, m_fillErr;
    QElapsedTimer m_startedAt; // since `launch` answered: PhotoCraft may take a while to open its control channel
    // The preview frames, copied the moment their line is read (the companion takes its own files away when the fill ends).
    QTemporaryDir m_frames;
    QString m_frameFile;
    int m_frameCount = 0;
    int m_thumbCount = 0;
    bool m_fillEnded = false;      // a done, failed or cancelled line was read
    bool m_cancelAsked = false;
    QTimer m_cancelLimit;
};

} // namespace fugue
