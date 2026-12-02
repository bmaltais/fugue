#include "photocraft/photocraft_state.h"

#include <array>

namespace fugue::photocraft {

namespace {

// Where an event takes a phase. `No`: the phase does not take it (nothing changes). `Keep`: the phase stays, the event's data is applied.
enum class Go { No, Keep, Unavailable, NotRunning, Starting, ByStatus, Running, Finished };

constexpr int kPhases = 9;
constexpr int kEvents = 13;

// Rows are Phase in enum order, columns Ev in enum order. Read across: what a phase does with each event.
//
//                  Status  StatusFailed NoCompanion Launch   Launched LaunchFailed FillStart FillStep FillProgress FillBadLine FillEnd  CancelAsked ActionChanged
constexpr std::array<std::array<Go, kEvents>, kPhases> kTable{{
    /* Checking    */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep},
    /* Unavailable */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep},
    /* NotRunning  */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::Starting, Go::No,  Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep},
    /* Starting    */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::Keep, Go::NotRunning, Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep},
    /* NoDocument  */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::ByStatus},
    /* NoSelection */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::ByStatus},
    /* Ready       */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::Running, Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::ByStatus},
    /* Running     */ {Go::No,       Go::No,          Go::No,          Go::No,      Go::No,   Go::No,         Go::No,      Go::Keep, Go::Keep,     Go::Keep,    Go::Finished, Go::Keep, Go::No},
    /* Finished    */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep},
}};

Go cell(Phase phase, Ev kind) { return kTable[size_t(phase)][size_t(kind)]; }

} // namespace

bool takes(Phase phase, Ev kind) { return cell(phase, kind) != Go::No; }

Phase phaseOfStatus(const StatusReply &status, Need need) {
    if (!status.connected)
        return Phase::NotRunning;
    if (!status.document)
        return Phase::NoDocument;
    if (!status.selection && need == Need::Required)
        return Phase::NoSelection;
    return Phase::Ready;
}

namespace {

bool sameRun(const Running &a, const Running &b) {
    return a.step == b.step && a.at == b.at && a.of == b.of && a.preview == b.preview && a.cancelling == b.cancelling && a.problem == b.problem;
}

bool sameRequest(const Request &a, const Request &b) {
    if (a.action != b.action || a.result != b.result || a.inputs.size() != b.inputs.size())
        return false;
    for (qsizetype i = 0; i < a.inputs.size(); ++i)
        if (a.inputs.at(i).name != b.inputs.at(i).name || a.inputs.at(i).value != b.inputs.at(i).value)
            return false;
    return true;
}

bool sameResult(const FillResult &a, const FillResult &b) {
    return a.outcome == b.outcome && a.layer == b.layer && a.document == b.document && sameRequest(a.request, b.request) && a.reason == b.reason && a.savedTo == b.savedTo && a.seconds.out == b.seconds.out
           && a.seconds.fugue == b.seconds.fugue && a.seconds.back == b.seconds.back;
}

bool sameStatus(const StatusReply &a, const StatusReply &b) {
    const auto sameDocument = [&] {
        if (a.document.has_value() != b.document.has_value())
            return false;
        return !a.document || (a.document->name == b.document->name && a.document->width == b.document->width && a.document->height == b.document->height);
    };
    const auto sameSelection = [&] {
        if (a.selection.has_value() != b.selection.has_value())
            return false;
        return !a.selection || (a.selection->x == b.selection->x && a.selection->y == b.selection->y && a.selection->width == b.selection->width
                                && a.selection->height == b.selection->height);
    };
    return a.connected == b.connected && a.version == b.version && a.reason == b.reason && a.code == b.code && sameDocument() && sameSelection();
}

} // namespace

bool sameState(const State &a, const State &b) {
    return a.phase == b.phase && a.reason == b.reason && a.launchError == b.launchError && sameStatus(a.status, b.status) && a.need == b.need
           && sameRequest(a.request, b.request) && sameRun(a.run, b.run) && sameResult(a.last, b.last);
}

State transition(const State &state, const Event &event) {
    const Go go = cell(state.phase, event.kind);
    if (go == Go::No)
        return state;
    State next = state;
    switch (go) {
    case Go::No:
        break;
    case Go::Keep:
        break;
    case Go::Unavailable:
        next.phase = Phase::Unavailable;
        break;
    case Go::NotRunning:
        next.phase = Phase::NotRunning;
        break;
    case Go::Starting:
        next.phase = Phase::Starting;
        break;
    case Go::ByStatus:
        // A status stands for a phase by what the chosen action asks of a selection; a change of action reads the last status again.
        next.phase = event.kind == Ev::ActionChanged ? phaseOfStatus(state.status, event.need) : phaseOfStatus(event.status, state.need);
        break;
    case Go::Running:
        next.phase = Phase::Running;
        break;
    case Go::Finished:
        next.phase = Phase::Finished;
        break;
    }
    // The data the event carries, by the event.
    switch (event.kind) {
    case Ev::Status:
        next.status = event.status;
        next.reason = next.phase == Phase::NotRunning ? event.status.reason : QString();
        if (event.status.connected)
            next.launchError.clear();
        break;
    case Ev::StatusFailed:
    case Ev::NoCompanion:
        next.reason = event.text;
        break;
    case Ev::Launch:
        next.reason.clear();
        next.launchError.clear();
        break;
    case Ev::Launched:
        break;
    case Ev::LaunchFailed:
        next.launchError = event.text;
        break;
    case Ev::FillStart:
        next.request = event.request;
        next.run = Running();
        next.last = FillResult(); // the last result goes when the next fill starts
        next.reason.clear();
        break;
    case Ev::FillStep:
        next.run.step = event.step;
        break;
    case Ev::FillProgress:
        next.run.at = event.at;
        next.run.of = event.of;
        if (!event.preview.isEmpty())
            next.run.preview = event.preview; // a null preview keeps the last frame: there was one
        break;
    case Ev::FillBadLine:
        next.run.problem = event.text;
        break;
    case Ev::FillEnd:
        next.last = event.result;
        next.last.request = state.request;
        next.run = Running();
        break;
    case Ev::CancelAsked:
        next.run.cancelling = true;
        break;
    case Ev::ActionChanged:
        next.need = event.need;
        break;
    }
    return next;
}

} // namespace fugue::photocraft
