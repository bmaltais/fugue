#pragma once

// Talking to the person on a terminal: whether there is one, a line on stderr, and one yes/no question. A command that changes
// something outside Fugue asks once through yesNo; with no terminal the answer is NoHuman and the command is needs_confirmation (13.6).

#include <QString>

#include "engine/pack_manager.h"

namespace fugue::cli {

bool onTerminal();
void say(const QString &text);
// "<question> [y/N]" on stderr, the answer read from stdin a byte at a time so Ctrl-C ends the wait (counts as No). NoHuman with no terminal.
// `discardTypeAhead`: what was typed before the question is thrown away, so a stray keystroke cannot answer a plan it was not typed for.
Answer yesNo(const QString &question, bool discardTypeAhead = false);

} // namespace fugue::cli
