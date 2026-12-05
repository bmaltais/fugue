#pragma once

// A node's help page (spec 12.14, #946): one Markdown page per node type, built from what the type declares (purpose, every input and
// output with its type, default and one-line description, version, pack), so every node has one and it cannot go stale, followed by the
// optional `help.md` beside its node.json. The window's help panel draws it with the note renderer and `fugue node describe` gives the
// same text. A pack's strings and help.md are untrusted: what the page takes from a manifest is escaped, so it is words and never a
// link or markup of its own; help.md is Markdown under the note renderer's rules (canvas/note_markdown.h).

#include "engine/node_type.h"

#include <QString>

namespace fugue {

// The bytes of a help.md that are read; what is past them is a "…".
inline constexpr qint64 kMaxNodeHelpBytes = 16 * 1024;

// The text of `help.md` in the type's folder, without the characters that hide or reorder text; empty when there is none. A help.md
// that is a symbolic link or not a plain file is none: a pack must not hand another file's text to the window or to an agent.
QString nodeHelpGuide(const NodeType &type);

// A name or a value of a file or a manifest in a code span, where nothing is markup; one that cannot be is escaped words.
QString nodeHelpCode(const QString &text);

// The whole page. The headings and words of the generated part are translated.
QString nodeHelpPage(const NodeType &type);

} // namespace fugue
