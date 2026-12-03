#pragma once

// Markdown notes (spec 4.5 `comments`, docs/canvas-look.md 10, docs/ui-ergonomics.md 2026-12-03): a note's text is GitHub-flavoured
// Markdown, drawn as rich text. A workflow comes from a template or a stranger, so its notes are untrusted. The rendering is
// the only thing that turns note text into anything a Text item could act on, and it is closed:
//   - no raw HTML (the parser's own switch: `<script>`, `<img>`, `<a>` typed in a note stay the text that was typed);
//   - no picture from the network, and no other URL a Text item would fetch: a picture is shown only when it is a plain relative
//     path inside the folder that belongs to this workflow alone (`baseDir`: a template's own folder, or `<name>.assets` beside a
//     workflow's file), a picture file that exists with a size and dimensions the note may show, and its real path (links resolved)
//     is inside the folder; anything else is replaced by its alt text. At most `noteImageLimit` pictures a note;
//   - a link is kept only when it is `http`/`https` with a host, `node:<id>` or `frame:<id>`; any other (`file:`, `javascript:`,
//     `mailto:`, a bare `#word`) loses its link and stays text, a link around a picture as well. The list of links is handed back so
//     the window can show where a web link goes and so a keyboard can reach each one;
//   - at most `noteTextLimit` characters are drawn (the rest is a "…"), and the characters that hide or reorder text are not drawn
//     (engine/note_text.h, the same cleaning as a template's "How to use").
// A surface that draws the rendering follows a link only through CanvasModel::followNoteLink, after showing the address it opens
// (NoteText.qml): a raw href is never handed to the system.
// Plain text reads as it was typed apart from Markdown's own marks: a single line break is a line break, as in a GitHub comment.

#include <QColor>
#include <QList>
#include <QString>

namespace fugue {

constexpr qsizetype noteTextLimit = 20000; // the characters of a note that are drawn
constexpr int noteImageLimit = 16;         // the pictures of a note that are drawn

// One link of a note, in reading order.
struct NoteLink {
    enum class Kind { Web, Node, Frame };
    Kind kind = Kind::Web;
    QString href;   // as the note says it (`https://…`, `node:gen`, `frame:f1`)
    QString address; // what a person is shown and what opens: a web link's encoded form (the host in ASCII), else the href
    QString target; // the node id or frame id; empty for a web link
    QString text;   // the words that carry it
};

// What the drawing needs from the look (all sizes in world units, so the note scales with the canvas as a node does).
struct NoteStyle {
    int textPx = 12;                       // the body: the look's text size
    QString monoFamily = QStringLiteral("monospace");
    QColor strong;                          // headings and bold: the theme's text colour; invalid leaves the body colour
    QColor link;                            // invalid leaves the Text item's link colour
    QString baseDir;                        // the folder that belongs to this workflow alone; empty shows no picture at all
    bool graphLinks = true;                 // node and Frame links: false where the note is not drawn over its own graph (a template's details)
    int maxImageWidth = 232;                // a picture is scaled down to this, never up
    int focusedLink = -1;                   // the link the keys are on (its index in `links`), drawn on `focusBackground`
    QColor focusBackground;
};

struct RenderedNote {
    QString html;            // for a Text item with textFormat RichText (never anything else)
    QList<NoteLink> links;   // every link kept, in reading order, each once per place it appears
    int droppedImages = 0;   // pictures replaced by their alt text
    int droppedLinks = 0;    // links that lost their link
    bool truncated = false;  // the text was longer than noteTextLimit
};

RenderedNote renderNote(const QString &markdown, const NoteStyle &style);

// A note's link target `href`: its kind and target, or false when a note may not link to it.
bool classifyNoteLink(const QString &href, NoteLink &out);

} // namespace fugue
