#pragma once

// Markdown notes (spec 4.5 `comments`, docs/canvas-look.md 10, docs/ui-ergonomics.md 2026-12-03): a note's text is GitHub-flavoured
// Markdown, drawn as rich text. A workflow comes from a template or a stranger, so its notes are untrusted. The rendering is
// the only thing that turns note text into anything a Text item could act on, and it is closed:
//   - no raw HTML (the parser's own switch: `<script>`, `<img>`, `<a>` typed in a note stay the text that was typed);
//   - no picture from the network, and no other URL a Text item would fetch: a picture is shown only when it is a plain relative
//     path inside the folder that belongs to this workflow alone (`baseDir`: a template's own folder, or `<name>.assets` beside a
//     workflow's file), a picture file that exists with a size and dimensions the note may show, and its real path (links resolved)
//     is inside the folder; anything else is replaced by its alt text. At most `noteImageLimit` pictures a note. A picture is never handed to the
//     Text item as a file: it is read once (the bytes the checks were made on), decoded at the size it is drawn at (at most twice its width,
//     never up) and written into the html as a `data:` image, so what the Text item decodes is bounded by the pixel budgets below, whatever
//     size the file claims, and a file swapped afterwards changes nothing;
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

// What pictures may cost, in pixels. `Output` is what the Text item decodes and holds (the scaled copy in the html); `Source` is what the
// decoder reads to make it (a PNG is decoded whole before it is scaled, so one picture is at most `noteImageSourcePixels`).
constexpr qint64 noteImageSourcePixels = 16 * 1000 * 1000;       // one picture's file, as decoded
constexpr qint64 noteImageSourcePixelsPerNote = 64 * 1000 * 1000; // all the files of one note read
constexpr qint64 noteImagePixelsPerPicture = 1000 * 1000;        // one picture as drawn (a screenshot at twice the width is 0.3 million)
constexpr qint64 noteImagePixelsPerNote = 2 * 1000 * 1000;       // all the pictures of one note as drawn: 8 MB in the Text item
constexpr qint64 noteImagePixelsPerDocument = 8 * 1000 * 1000;   // all the notes of one workflow together: 32 MB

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
    int maxImageWidth = 232;                // a picture is scaled down to this, never up (and decoded at twice this at most)
    qint64 pixelBudget = noteImagePixelsPerNote; // the pictures of this note may be this many pixels as drawn: the note's own, less what the other notes of the workflow hold
    int focusedLink = -1;                   // the link the keys are on (its index in `links`), drawn on `focusBackground`
    QColor focusBackground;
};

// The state of a picture file a rendering depended on, to know when it is out of date: a name that was missing is as much a dependency as
// one that was read (the picture may be added to the folder later). `size` is -1 for no such file.
struct PictureState {
    QString path;
    qint64 size = -1;
    qint64 modified = 0; // ms since the epoch
    bool operator==(const PictureState &other) const { return path == other.path && size == other.size && modified == other.modified; }
};

PictureState pictureStateOf(const QString &path);
bool pictureStatesCurrent(const QList<PictureState> &states);

struct RenderedNote {
    QString html;            // for a Text item with textFormat RichText (never anything else)
    QList<PictureState> pictures; // the files the rendering looked at
    qint64 imagePixels = 0;  // the pixels of the pictures drawn, as the Text item holds them
    QList<NoteLink> links;   // every link kept, in reading order, each once per place it appears
    int droppedImages = 0;   // pictures replaced by their alt text
    int droppedLinks = 0;    // links that lost their link
    bool truncated = false;  // the text was longer than noteTextLimit
};

RenderedNote renderNote(const QString &markdown, const NoteStyle &style);

// A note's link target `href`: its kind and target, or false when a note may not link to it.
bool classifyNoteLink(const QString &href, NoteLink &out);

} // namespace fugue
