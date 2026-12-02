#pragma once

// What the companion prints, read into the panel's own types (docs/photocraft-panel.md). Three shapes, all JSON, all from
// `fugue-photocraft <command> --json`:
//
//   status  one object: {"connected", "version", "document": {"name","width","height"}|null, "selection": {"x","y","width","height"}|null, "reason", "code"}
//   launch  {"pid","port"} on success; {"error"} with a non-zero exit
//   fill    one object a line: {"event":"state","state":"handing_out|generating|handing_back"}, {"event":"progress","step","of","preview"},
//           and one ending: {"event":"done","layer","seconds":{"out","fugue","back"}}, {"event":"failed","reason","saved_to"} or {"event":"cancelled"}
//
// Everything here is a boundary: a value of the wrong type, a line that is no JSON, a missing key is a refusal with a reason in plain words
// (never a crash and never a guess). A fill line that is valid JSON with an `event` this version does not know is ignored, so a newer companion
// may say more. Pure functions: no process, no window.

#include <optional>
#include <QByteArray>
#include <QString>

#include "photocraft/photocraft_state.h"

namespace fugue::photocraft {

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
// One line of the fill's stdout, without its newline.
FillLine parseFillLine(const QByteArray &line);

} // namespace fugue::photocraft
