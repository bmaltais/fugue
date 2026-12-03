#pragma once

// The pictures of notes (note_markdown.h, spec 4.5.1), decoded once for the whole process. A workflow comes from a template or a stranger, so
// what it makes the app do must have a bound that does not depend on how often it is drawn: a note is drawn again on a selection, a Tab, a
// keystroke, and by each of the surfaces that show it (the canvas, the text window's preview, a template's details). So no drawing decodes a
// file: it takes the picture from this cache, and the decoder runs only on a miss.
//   - The key is the file (its real path, size and modified time, from the one open handle) and the width the note draws it at; the value is
//     the picture scaled to the size it is held at, as PNG bytes (a screenshot is a few hundred KB held, 4 MB as pixels), or the fact that
//     the file may not be shown (a refused file is looked at once, not at each drawing).
//   - The cache is bounded by bytes and drops the least recently used.
//   - A miss costs the pixels of the file as the decoder reads them (a PNG is decoded whole before it is scaled), taken from a budget the caller
//     holds: a workflow's (CanvasModel). A hit costs nothing. A file past the budget is not decoded and not cached (the budget is not a property
//     of the file): the caller shows its words.

#include <QByteArray>
#include <QSize>
#include <QSizeF>
#include <QString>

namespace fugue {

constexpr qint64 noteImageBytes = 16 * 1024 * 1024;              // a file larger than this is not read
constexpr int noteImageSide = 16384;                              // a side longer than this is refused
// Real notes hold diagrams and screenshots: a 4K screenshot (3840 x 2160) is 8.3 megapixels, a phone photo 12. A template author who wants
// more scales it down (the note draws it 232 px wide). A file past the cap is words, not a decode.
constexpr qint64 noteImageSourcePixels = 10 * 1000 * 1000;       // one picture's file, as the decoder reads it
// All the decoding one workflow may make from the time it is opened: 64 megapixels, which is 1 to 1.5 seconds of work on this machine (measured 45 to
// 125 megapixels a second, noise and flat PNGs). It holds a dozen screenshots at 5 megapixels or thirty at full HD. A hit in the cache costs
// nothing against it, a distinct picture beyond it shows its words.
constexpr qint64 noteImageSourcePixelsPerWorkflow = 64 * 1000 * 1000;
constexpr qint64 noteImagePixelsPerPicture = 1000 * 1000;        // one picture as held (a screenshot at twice the width is 0.3 million)
constexpr int noteImageMaxHeight = 600;                          // a picture is drawn at most this tall, and at most twice the note's width
constexpr qint64 notePictureCacheBytes = 64 * 1024 * 1024;       // what the cache holds, as PNG bytes

struct NotePicture {
    QByteArray png;     // the picture at the size it is held at; empty when the file may not be shown
    QSizeF drawn;       // the size it is drawn at
    QSize held;         // the size of `png`, at most twice `drawn` and at most noteImagePixelsPerPicture
};

// The picture at `path` (a real path, already checked to be inside the workflow's folder) for a note that draws pictures `drawWidth` wide at
// most. `sourcePixelsLeft` is the caller's decoding budget: what a decode costs is taken from it. `heldPixelsLeft` is what the note may still
// hold: a picture whose held copy is larger is not decoded (it could not be shown). An empty `png` when it may not be shown.
NotePicture notePicture(const QString &path, int drawWidth, qint64 &sourcePixelsLeft, qint64 heldPixelsLeft = noteImagePixelsPerPicture);

// The size a picture of `source` pixels is drawn at in a note `drawWidth` wide: never larger than it is, never wider than the note, never
// taller than twice the note's width (and noteImageMaxHeight), the ratio kept.
QSizeF noteDrawnSize(const QSize &source, int drawWidth);

// For the tests and the status of the app: how many times the decoder has run since the program began, what the cache holds (bytes, as
// counted against its limit), and the means to empty it or change its limit.
int notePictureDecodes();
qint64 notePictureCacheCost();
void clearNotePictureCache();
void setNotePictureCacheLimit(qint64 bytes);

} // namespace fugue
