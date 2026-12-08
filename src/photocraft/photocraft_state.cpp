#include "photocraft/photocraft_state.h"

#include <array>

namespace fugue::photocraft {

namespace {

// Where an event takes a phase. `No`: the phase does not take it (nothing changes). `Keep`: the phase stays, the event's data is applied.
// `ByResult` and `BySettled` are decided by what the event carries: a done line with variations ends in Choosing, any other ending in Finished;
// a pick answered stays in Choosing, a keep or a discard answered, or a refusal that ends the job, is Finished, any other refusal is Choosing again.
enum class Go { No, Keep, Unavailable, NotRunning, Starting, ByStatus, Running, ByResult, Settling, BySettled };

constexpr int kPhases = 11;
constexpr int kEvents = 16;

// Rows are Phase in enum order, columns Ev in enum order. Read across: what a phase does with each event.
//
//                  Status  StatusFailed NoCompanion Launch   Launched LaunchFailed FillStart FillStep FillProgress FillBadLine FillEnd     CancelAsked ActionChanged Settle      Settled        Dismiss
constexpr std::array<std::array<Go, kEvents>, kPhases> kTable{{
    /* Checking    */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::No,       Go::No,  Go::Keep},
    /* Unavailable */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::No,       Go::No,  Go::Keep},
    /* NotRunning  */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::Starting, Go::No,  Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::No,       Go::No,  Go::Keep},
    /* Starting    */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::Keep, Go::NotRunning, Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::No,       Go::No,  Go::Keep},
    /* NoDocument  */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::ByStatus, Go::No,       Go::No,  Go::Keep},
    /* NoSelection */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::ByStatus, Go::No,       Go::No,  Go::Keep},
    /* Ready       */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::Running, Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::ByStatus, Go::No,       Go::No,  Go::Keep},
    /* Running     */ {Go::No,       Go::No,          Go::No,          Go::No,      Go::No,   Go::No,         Go::No,      Go::Keep, Go::Keep,     Go::Keep,    Go::ByResult, Go::Keep, Go::No,       Go::No,       Go::No,  Go::No},
    /* Choosing    */ {Go::Keep,     Go::Keep,        Go::Keep,        Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::Settling, Go::No,  Go::No},
    /* Settling    */ {Go::No,       Go::No,          Go::No,          Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::No,       Go::BySettled,  Go::No},
    /* Finished    */ {Go::ByStatus, Go::Unavailable, Go::Unavailable, Go::No,      Go::No,   Go::No,         Go::No,      Go::No,   Go::No,       Go::No,      Go::No,       Go::No,  Go::Keep,     Go::No,       Go::No,  Go::Keep},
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
    return a.step == b.step && a.variation == b.variation && a.variations == b.variations && a.at == b.at && a.of == b.of && a.preview == b.preview && a.cancelling == b.cancelling && a.problem == b.problem;
}

bool sameRequest(const Request &a, const Request &b) {
    if (a.action != b.action || a.prompt != b.prompt || a.result != b.result || a.count != b.count || a.inputs.size() != b.inputs.size())
        return false;
    for (qsizetype i = 0; i < a.inputs.size(); ++i)
        if (a.inputs.at(i).name != b.inputs.at(i).name || a.inputs.at(i).value != b.inputs.at(i).value)
            return false;
    return true;
}

bool sameVariations(const Variations &a, const Variations &b) {
    if (a.job != b.job || a.visible != b.visible || a.problem != b.problem || a.items.size() != b.items.size())
        return false;
    for (qsizetype i = 0; i < a.items.size(); ++i)
        if (a.items.at(i).index != b.items.at(i).index || a.items.at(i).layer != b.items.at(i).layer || a.items.at(i).preview != b.items.at(i).preview
            || a.items.at(i).seed != b.items.at(i).seed)
            return false;
    return true;
}

bool sameResult(const FillResult &a, const FillResult &b) {
    return a.outcome == b.outcome && a.code == b.code && a.seen == b.seen && a.settled == b.settled && a.keptCount == b.keptCount && a.keptIndex == b.keptIndex && sameVariations(a.variations, b.variations) && a.layer == b.layer && a.document == b.document && a.documents == b.documents && sameRequest(a.request, b.request) && a.reason == b.reason && a.savedTo == b.savedTo && a.seconds.out == b.seconds.out
           && a.seconds.fugue == b.seconds.fugue && a.seconds.back == b.seconds.back;
}

// The same picture and the same selection in it.
bool samePicture(const StatusReply &a, const StatusReply &b) {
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
    return sameDocument() && sameSelection();
}

bool sameStatus(const StatusReply &a, const StatusReply &b) {
    return a.connected == b.connected && a.version == b.version && a.reason == b.reason && a.code == b.code && samePicture(a, b);
}

} // namespace

bool sameState(const State &a, const State &b) {
    return a.phase == b.phase && a.reason == b.reason && a.launchError == b.launchError && sameStatus(a.status, b.status) && a.need == b.need
           && sameRequest(a.request, b.request) && sameRun(a.run, b.run) && a.settle.kind == b.settle.kind && a.settle.index == b.settle.index
           && sameResult(a.last, b.last);
}

namespace {

// What the companion's answer to a pick, a keep or a discard does to the variations and to the result (the phase is the table's).
void settled(State &next, const State &before, const SettleAnswer &answer) {
    FillResult result;
    result.request = before.request;
    switch (answer.kind) {
    case SettleAnswer::Kind::Picked:
        next.last.variations.visible = answer.visible;
        return;
    case SettleAnswer::Kind::Refused:
        if (!answer.endsJob()) {
            next.last.variations.problem = answer.reason;
            return;
        }
        result.outcome = Outcome::Failed;
        result.reason = answer.reason;
        result.code = answer.code;
        break;
    case SettleAnswer::Kind::Kept:
        result.outcome = Outcome::Done;
        result.settled = before.settle.kind == SettleKind::KeepAll ? Settled::KeptAll : Settled::Kept;
        result.keptCount = int(answer.kept.size());
        result.keptIndex = answer.kept.first();
        result.layer = answer.layer;
        break;
    case SettleAnswer::Kind::Discarded:
        result.outcome = Outcome::Done;
        result.settled = Settled::Discarded;
        break;
    }
    next.last = result; // the variations are gone with the job
}

} // namespace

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
    case Go::ByResult:
        next.phase = event.result.outcome == Outcome::Done && event.result.variations.items.size() > 1 ? Phase::Choosing : Phase::Finished;
        break;
    case Go::Settling:
        next.phase = Phase::Settling;
        break;
    case Go::BySettled:
        // A pick, or a refusal that left the variations as they were, goes back to the choice; a keep, a discard and a refusal that ends the job end it.
        next.phase = event.answer.kind == SettleAnswer::Kind::Picked || (event.answer.kind == SettleAnswer::Kind::Refused && !event.answer.endsJob())
                         ? Phase::Choosing
                         : Phase::Finished;
        break;
    }
    // The data the event carries, by the event.
    switch (event.kind) {
    case Ev::Status:
        if (next.phase != Phase::Choosing && (state.last.outcome == Outcome::Done || state.last.outcome == Outcome::Cancelled)) {
            if (!state.last.seen)
                next.last.seen = true;
            else if (!samePicture(state.status, event.status))
                next.last = FillResult(); // the caption was about a picture that is no longer as it was
        }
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
        if (event.variations > 0) {
            next.run.variation = event.variation;
            next.run.variations = event.variations;
        }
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
    case Ev::ResultDismissed:
        next.last = FillResult();
        break;
    case Ev::ActionChanged:
        next.need = event.need;
        break;
    case Ev::Settle:
        next.settle = event.ask;
        next.last.variations.problem.clear();
        break;
    case Ev::Settled:
        next.settle = SettleAsk();
        settled(next, state, event.answer);
        break;
    }
    return next;
}

} // namespace fugue::photocraft
