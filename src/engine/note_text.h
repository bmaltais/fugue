#pragma once

// The text of a note (spec 4.5.1) as it is shown: the same cleaning for a template's "How to use", a note on the canvas and the address a
// link names. A note comes from a template or a stranger, so it may carry characters that change what a person reads without being seen:
// the bidirectional controls that reorder text (U+202A to U+202E, U+2066 to U+2069, U+200E, U+200F, U+061C), zero-width and joiner
// characters that hide or split words (U+200B, U+2060 to U+2064, U+FEFF), the tag characters that smuggle text, and the C0 and C1 controls.

#include <QString>

namespace fugue {

// `text` without those characters. Kept: the line break (a CRLF or a Unicode line or paragraph separator becomes one), the tab, and the two
// joiners that spell words: U+200D (it joins an emoji sequence: a family, a skin tone, a flag) and U+200C (it spells Persian). The variation
// selectors are not format characters and stay. The text is looked at by code point, so a surrogate pair is never split.
QString cleanNoteText(const QString &text);

// The same characters out of text a parser has already decoded (an entity such as `&#x202E;` is a character only after parsing): the hidden ones
// are dropped, and so are CR, LS and PS, which in decoded text would be a break the parser did not make. LF and the tab stay.
QString stripHiddenNoteChars(const QString &text);

// The first `limit` UTF-16 units of `text` or fewer, cut at a grapheme boundary: never inside a surrogate pair, an emoji sequence or a letter
// with its marks. `text` itself when it is not longer.
QString cutAtGrapheme(const QString &text, qsizetype limit);

// The folder a workflow file's notes take their pictures from: `<name>.assets` beside `<name>.fugue` (Typora's way for `<name>.md`). It belongs
// to that workflow alone; the folder the file sits in is shared with other files, and a note may reach none of them.
QString noteFolderFor(const QString &workflowFile);

} // namespace fugue
