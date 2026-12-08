#pragma once

// What the PhotoCraft panel knows, as one value and one table (#847, docs/photocraft-panel.md).
//
// The panel is a window that drives `fugue-photocraft`, the companion that talks to PhotoCraft over its control channel and to Fugue
// over `fugue canvas act`. Everything the window shows is one State: where the fill can go from here (the phase), what PhotoCraft
// said last, the fill that is going, and the result of the last one. State changes by Events only, through `transition()`, a table of
// which event moves which phase to which (kTable in photocraft_state.cpp). The process side (photocraft_panel.h) turns what a
// companion prints into events and holds no state of its own; this file knows no process, no window and no word the person reads.
//
//   phase         meaning                                                   left by
//   ------------  --------------------------------------------------------  ----------------------------------------------
//   Checking      the first status has not come yet                         Status, StatusFailed, NoCompanion
//   Unavailable   no companion found, or its status could not be read       Status
//   NotRunning    PhotoCraft is not running with the control channel on     Launch (Start PhotoCraft), Status
//   Starting      `launch` is running, then PhotoCraft is coming up          Status (connected), LaunchFailed
//   NoDocument    PhotoCraft runs, no picture is open                       Status
//   NoSelection   a picture is open, nothing is selected, and the action    Status, ActionChanged
//                 needs a selection
//   Ready         Generate may go: a selection, or an action that needs     FillStart, Status, ActionChanged
//                 none
//   Running       a fill is going (hand out, generate, hand back)           FillEnd; Cancel keeps the phase until it ends
//   Choosing      a fill made variations (a count above 1) and they wait   Settle (a pick, Keep, Keep all, Discard), Status
//                 in PhotoCraft as one group: the strip shows them
//   Settling      a pick, a keep or a discard is being done                 Settled (the companion's answer)
//   Finished      the fill ended: done, failed or cancelled; or the          Status (read again at once)
//                 variations were kept, discarded or refused
//
// What a selection means to the chosen action (`need`, the companion's `selection`) is part of the state, and a change of action is an event
// (ActionChanged): the same status is NoSelection for Fill and Ready for Cut out, decided in one place (phaseOfStatus).
//
// Status is read once a second while no fill runs (the panel's timer, not this file's business); during a fill nothing but the fill's
// own events counts, so a status that was already on its way when Generate was pressed is ignored.

#include <optional>
#include <QList>
#include <QString>

namespace fugue::photocraft {

// What an action asks of a selection or a prompt, as the companion's `actions` list says it: `None` it takes none, `Optional` it may use one,
// `Required` it cannot run without one.
enum class Need { None, Optional, Required };

// What an action brings back: one layer, a canvas grown on a side, another picture opened in PhotoCraft, or PhotoCraft's own selection (Select by
// words, Select subject: no layer, no pixel changes).
enum class ResultKind { Layer, Grow, Document, Selection };

enum class Phase { Checking, Unavailable, NotRunning, Starting, NoDocument, NoSelection, Ready, Running, Choosing, Settling, Finished };

struct DocumentInfo {
    QString name;
    int width = 0;
    int height = 0;
};

struct SelectionInfo {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// What `status --json` said.
struct StatusReply {
    bool connected = false;
    QString version; // empty: not said
    std::optional<DocumentInfo> document;
    std::optional<SelectionInfo> selection;
    QString reason; // the companion's own words for what is missing; empty: none
    // The companion's stable name for it: not_launched, not_answering, unsupported_version, no_document, no_selection, refused, agent_link_off; empty: none, or
    // an older companion that says none. The window words each code itself and never matches `reason`.
    QString code;
};

// The three parts of a fill, as the companion names them in `state` events.
enum class Step { HandingOut, Generating, HandingBack };

struct FillSeconds {
    double out = 0;
    double fugue = 0;
    double back = 0;
    double total() const { return out + fugue + back; }
};

enum class Outcome { None, Done, Failed, Cancelled };

// One of the variations a fill made (`--count` above 1), as the companion's `done` line lists them: its number from 1, the layer's name, the picture of
// PhotoCraft's canvas with only that variation shown (a file; empty: the companion could not make one) and the seed it was made with (-1: not said).
struct Variation {
    int index = 0;
    QString layer;
    QString preview;
    qint64 seed = -1;
};

// The variations waiting for a choice: the companion's `job`, which one is shown now (1 at first) and `items` in order. `problem` is the companion's
// plain words for the last pick, keep or discard it refused and left alone (the strip stays), empty: none.
struct Variations {
    QString job;
    int visible = 1;
    QList<Variation> items;
    QString problem;
};

// What is asked of the variations: show one, keep the shown one, keep them all, discard them. `index` (from 1) for a pick and a keep.
enum class SettleKind { Pick, Keep, KeepAll, Discard };
struct SettleAsk {
    SettleKind kind = SettleKind::Pick;
    int index = 0;
};

// The companion's answer to it (`picked`, `kept`, `discarded`, or `failed` with a `code`).
struct SettleAnswer {
    enum class Kind { Picked, Kept, Discarded, Refused };
    Kind kind = Kind::Refused;
    int visible = 0;         // Picked: the shown variation
    QList<int> kept;         // Kept: the variations kept
    QString layer;           // Kept: the layer's name (the group's for all of them)
    QString reason;          // Refused: plain words
    // Refused: the companion's code. `moved` and `unknown_job` end the variations (the document is not as the job left it, or the job is gone): the
    // strip goes. Any other leaves them as they were.
    QString code;
    bool endsJob() const { return code == QLatin1String("moved") || code == QLatin1String("unknown_job"); }
};

// A choice of one input of the action, as it is sent (`--input name=value`).
struct InputChoice {
    QString name;
    QString value;
};

// What was asked of the companion when Generate was pressed: the action, how it answers, and the choice of each input. It is kept with the
// result, so the words of the result (“Expanded right by 25%”) follow what was asked and not what the form shows by then.
struct Request {
    QString action;
    QString prompt; // the words that were sent (trimmed), for a result that says them (“Selected “the left flower pot””); empty: none
    ResultKind result = ResultKind::Layer;
    QList<InputChoice> inputs;
    int count = 1; // how many variations (`--count`); 1: one result, as before
};

// What a result says when it is the end of variations and not of a run.
enum class Settled { None, Kept, KeptAll, Discarded };

// How the last fill ended. `layer`, `document` and `seconds` for Done (a null name is empty); `reason` and `savedTo` (where the result was kept
// when it could not be pasted back) for Failed; `request` is what the run was.
struct FillResult {
    Outcome outcome = Outcome::None;
    QString layer;
    QString document;
    int documents = 0; // Done with a count above 1 on an action that opens a picture for each: how many (the first is `document`); 0 otherwise
    Request request;
    FillSeconds seconds;
    QString reason;
    QString code; // Failed: the companion's code ("not_pasted": the run finished and its result is kept in `savedTo`; "moved"), empty: none said
    QString savedTo;
    // A Done or Cancelled is a caption about the picture as the run left it: it goes once PhotoCraft's document or selection changes. The
    // first status after the end is that picture (an Expand grows the canvas, a Create opens another), so it is only taken in (`seen`).
    bool seen = false;
    Variations variations; // Done with a count above 1: what waits for a choice (Choosing); moved out of the result when it ends
    Settled settled = Settled::None; // Done after Choosing: kept, kept all or discarded
    int keptCount = 0;               // Settled::Kept and KeptAll: how many variations stay
    int keptIndex = 0;               // Settled::Kept: which one
};

// The fill that is going. `at` and `of` are the sampler's step (0 and 0 before the first); `preview` is the newest preview picture's file.
// `problem` is the last line of the companion that could not be read: the fill goes on, the window says it.
struct Running {
    Step step = Step::HandingOut;
    int variation = 0;  // with a count above 1: which variation the sampler is on (from 1) and how many there are; 0 and 0 before the first
    int variations = 0;
    int at = 0;
    int of = 0;
    QString preview;
    bool cancelling = false;
    QString problem;
};

struct State {
    Phase phase = Phase::Checking;
    // Unavailable: why. NotRunning: the companion's own reason. Otherwise empty.
    QString reason;
    // Why the last Start PhotoCraft failed, kept until PhotoCraft is seen running or Start is pressed again (a status that says it is
    // still not running must not take the answer away).
    QString launchError;
    StatusReply status; // the last status that was read: the picture and the selection the panel names
    Need need = Need::Required; // what the chosen action asks of a selection (ActionChanged): decides NoSelection or Ready
    Request request;    // the run that is going, or that went last (FillStart)
    Running run;        // while Phase::Running
    SettleAsk settle;   // while Phase::Settling: what is being done to the variations
    FillResult last;        // the last fill's result: kept through the phases that follow it, until the next fill starts
};

enum class Ev {
    Status,       // `status` answered: `status`
    StatusFailed, // `status` could not be run or read: `text` says why
    NoCompanion,  // no companion is installed: `text` says what to install
    Launch,       // Start PhotoCraft was pressed
    Launched,     // `launch` answered with a pid and a port
    LaunchFailed, // `launch` failed: `text` says why
    FillStart,    // Generate was pressed with what it needs: `request`
    FillStep,     // a `state` event: `step`
    FillProgress, // a `progress` event: `at`, `of`, `preview`
    FillBadLine,  // a line of the fill that is not an event: `text`
    FillEnd,      // done, failed or cancelled: `result`
    CancelAsked,  // Cancel or Escape while a fill runs
    ActionChanged, // another action was chosen, or the list was read: `need` (what it asks of a selection)
    Settle,       // a pick, Keep, Keep all or Discard was pressed: `ask`
    Settled,      // the companion answered it: `answer`
    ResultDismissed, // the last result was dismissed (its × in the window): it goes, as when the next fill starts
};

struct Event {
    Ev kind = Ev::Status;
    StatusReply status;
    QString text;
    Step step = Step::HandingOut;
    int at = 0;
    int of = 0;
    QString preview;
    FillResult result;
    Need need = Need::Required;
    Request request;
    int variation = 0; // FillProgress: which variation, and of how many (0: none)
    int variations = 0;
    SettleAsk ask;
    SettleAnswer answer;

    static Event ofStatus(StatusReply reply) { Event e; e.kind = Ev::Status; e.status = std::move(reply); return e; }
    static Event ofText(Ev kind, QString text) { Event e; e.kind = kind; e.text = std::move(text); return e; }
    static Event plain(Ev kind) { Event e; e.kind = kind; return e; }
    static Event ofStep(Step step) { Event e; e.kind = Ev::FillStep; e.step = step; return e; }
    static Event ofProgress(int at, int of, QString preview, int variation = 0, int variations = 0) {
        Event e; e.kind = Ev::FillProgress; e.at = at; e.of = of; e.preview = std::move(preview); e.variation = variation; e.variations = variations; return e;
    }
    static Event ofAsk(SettleAsk ask) { Event e; e.kind = Ev::Settle; e.ask = ask; return e; }
    static Event ofAnswer(SettleAnswer answer) { Event e; e.kind = Ev::Settled; e.answer = std::move(answer); return e; }
    static Event ofResult(FillResult result) { Event e; e.kind = Ev::FillEnd; e.result = std::move(result); return e; }
    static Event ofNeed(Need need) { Event e; e.kind = Ev::ActionChanged; e.need = need; return e; }
    static Event ofRequest(Request request) { Event e; e.kind = Ev::FillStart; e.request = std::move(request); return e; }
};

// The state after `event`, or `state` itself when this phase does not take it (a late line of a fill that ended, a status that was on its
// way when Generate was pressed). The one place a phase changes.
State transition(const State &state, const Event &event);

// Whether two states are the same to a person: the panel says nothing when a status repeats what it said.
bool sameState(const State &a, const State &b);

// Whether `phase` takes `kind` at all: the table's cell is not empty. For the tests and the docs.
bool takes(Phase phase, Ev kind);

// The phase a status stands for: not connected is NotRunning, no document NoDocument, no selection NoSelection (unless the action needs
// none: `need` is not Required), else Ready.
Phase phaseOfStatus(const StatusReply &status, Need need = Need::Required);

} // namespace fugue::photocraft
