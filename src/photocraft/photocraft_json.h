#pragma once

// What the companion prints, read into the panel's own types (docs/photocraft-panel.md). Three shapes, all JSON, all from
// `fugue-photocraft <command> --json`:
//
//   status  one object: {"connected", "version", "document": {"name","width","height"}|null, "selection": {"x","y","width","height"}|null, "reason", "code"}
//   launch  {"pid","port"} on success; {"error"} with a non-zero exit
//   actions a list of rows (photocraft_actions.h): {"name","fugue_action","selection","prompt","seed","inputs":[{"name","choices","default"[,"fugue_actions","results","depends_on"]}],"result"}
//   run     (and `fill`, which is `run fill`) one object a line: {"event":"state","state":"handing_out|generating|handing_back"},
//           {"event":"progress","step","of","preview"[,"variation","variations"]}, and one ending: {"event":"done","layer","document","seconds":{"out","fugue","back"}
//           [,"job","visible","variations":[{"index","layer","preview","seed"}]]}, {"event":"failed","reason","saved_to"} or {"event":"cancelled"}
//   pick, keep, discard   (of a job that made variations) one object: {"event":"picked","job","visible"}, {"event":"kept","job","kept":[N],"layer"},
//           {"event":"discarded","job"} or, with a non-zero exit, {"event":"failed","reason","code"}
//
// Everything here is a boundary: a value of the wrong type, a line that is no JSON, a missing key is a refusal with a reason in plain words
// (never a crash and never a guess). A fill line that is valid JSON with an `event` this version does not know is ignored, so a newer companion
// may say more. Pure functions: no process, no window.

#include <optional>
#include <QByteArray>
#include <QString>

#include "photocraft/photocraft_actions.h"
#include "photocraft/photocraft_state.h"

namespace fugue::photocraft {

// The companion's words for a selection or prompt need (`required`, `optional`, `none`) and a result (`layer`, `grow`, `document`, `selection`),
// both ways: a word this version does not know is nothing.
std::optional<Need> needOf(const QString &word);
std::optional<ResultKind> resultKindOf(const QString &word);
QString wordOf(Need need);
QString wordOf(ResultKind kind);

// The status object, or nothing with `*why` set.
std::optional<StatusReply> parseStatus(const QByteArray &text, QString *why);

struct LaunchReply {
    int pid = 0;
    int port = 0;
};
// What `launch --json` printed with the exit code it ended with (and the end of what it wrote on stderr, the reason when it said none): the
// pid and the port of PhotoCraft, or nothing with `*why` set.
std::optional<LaunchReply> parseLaunch(const QByteArray &out, int exitCode, const QString &stderrTail, QString *why);

struct FillLine {
    enum class Kind { Event, Ignored, Bad };
    Kind kind = Kind::Bad;
    Event event; // Kind::Event: FillStep, FillProgress or FillEnd
    QString why; // Kind::Bad
};
// One line of the run's stdout, without its newline.
FillLine parseFillLine(const QByteArray &line);

// What `pick`, `keep` or `discard` printed with the exit code it ended with and the end of its stderr: the answer, or a refusal in plain words (never
// nothing: an answer that cannot be read is a refusal with the code `failed`, which leaves the variations as they were).
SettleAnswer parseSettle(const QByteArray &out, int exitCode, const QString &stderrTail);

} // namespace fugue::photocraft
