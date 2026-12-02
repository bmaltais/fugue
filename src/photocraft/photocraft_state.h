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
//   NoSelection   a picture is open, nothing is selected                    Status
//   Ready         a selection: Generate may go                              FillStart, Status
//   Running       a fill is going (hand out, generate, hand back)           FillEnd; Cancel keeps the phase until it ends
//   Finished      the fill ended: done, failed or cancelled                 Status (read again at once)
//
// Status is read once a second while no fill runs (the panel's timer, not this file's business); during a fill nothing but the fill's
// own events counts, so a status that was already on its way when Generate was pressed is ignored.

#include <optional>
#include <QString>

namespace fugue::photocraft {

enum class Phase { Checking, Unavailable, NotRunning, Starting, NoDocument, NoSelection, Ready, Running, Finished };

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
    // The companion's stable name for it: not_launched, not_answering, unsupported_version, no_document, no_selection, refused; empty: none, or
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

// How the last fill ended. `layer` and `seconds` for Done; `reason` and `savedTo` (where the result was kept when it could not be pasted
// back) for Failed.
struct FillResult {
    Outcome outcome = Outcome::None;
    QString layer;
    FillSeconds seconds;
    QString reason;
    QString savedTo;
};

// The fill that is going. `at` and `of` are the sampler's step (0 and 0 before the first); `preview` is the newest preview picture's file.
// `problem` is the last line of the companion that could not be read: the fill goes on, the window says it.
struct Running {
    Step step = Step::HandingOut;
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
    Running run;        // while Phase::Running
    FillResult last;        // the last fill's result: kept through the phases that follow it, until the next fill starts
};

enum class Ev {
    Status,       // `status` answered: `status`
    StatusFailed, // `status` could not be run or read: `text` says why
    NoCompanion,  // no companion is installed: `text` says what to install
    Launch,       // Start PhotoCraft was pressed
    Launched,     // `launch` answered with a pid and a port
    LaunchFailed, // `launch` failed: `text` says why
    FillStart,    // Generate was pressed with a selection
    FillStep,     // a `state` event: `step`
    FillProgress, // a `progress` event: `at`, `of`, `preview`
    FillBadLine,  // a line of the fill that is not an event: `text`
    FillEnd,      // done, failed or cancelled: `result`
    CancelAsked,  // Cancel or Escape while a fill runs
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

    static Event ofStatus(StatusReply reply) { Event e; e.kind = Ev::Status; e.status = std::move(reply); return e; }
    static Event ofText(Ev kind, QString text) { Event e; e.kind = kind; e.text = std::move(text); return e; }
    static Event plain(Ev kind) { Event e; e.kind = kind; return e; }
    static Event ofStep(Step step) { Event e; e.kind = Ev::FillStep; e.step = step; return e; }
    static Event ofProgress(int at, int of, QString preview) { Event e; e.kind = Ev::FillProgress; e.at = at; e.of = of; e.preview = std::move(preview); return e; }
    static Event ofResult(FillResult result) { Event e; e.kind = Ev::FillEnd; e.result = std::move(result); return e; }
};

// The state after `event`, or `state` itself when this phase does not take it (a late line of a fill that ended, a status that was on its
// way when Generate was pressed). The one place a phase changes.
State transition(const State &state, const Event &event);

// Whether two states are the same to a person: the panel says nothing when a status repeats what it said.
bool sameState(const State &a, const State &b);

// Whether `phase` takes `kind` at all: the table's cell is not empty. For the tests and the docs.
bool takes(Phase phase, Ev kind);

// The phase a status stands for: not connected is NotRunning, no document NoDocument, no selection NoSelection, else Ready.
Phase phaseOfStatus(const StatusReply &status);

} // namespace fugue::photocraft
