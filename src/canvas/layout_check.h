#pragma once

// `fugue layout check [--json] <workflow.fugue>...` (spec 13): the layout of each file against the room its nodes may need
// (CanvasModel::layoutProblems). It lives with the window's code, not the command line's, because the card's size follows the
// font, which only a Qt GUI application has; it runs on Qt's offscreen platform, with no display. The font is the bundled one
// (layout_font.h), not the system's, so a file gets the same answer on every machine.
// Exit 0 when every layout is as Tidy would leave it, 1 when one is not, 2 when a file or the arguments are wrong.

namespace fugue {

// Whether the arguments (after --home) name this command.
bool wantsLayoutCheck(int argc, char **argv);
int runLayoutCheck(int argc, char **argv);

} // namespace fugue
