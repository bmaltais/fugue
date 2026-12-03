#pragma once

// Tagged links (docs/spec.md 4.5, docs/canvas-look.md 8.4): a link drawn as a short fading stub with the source's title,
// at each of its ends, instead of a long wire. This is the geometry and the collision rule, with no model and no window, so
// a test can set it down on a few rectangles. CanvasModel builds the ends, calls place() and hands the marks to the window.
//
// A mark is a stub of `stubLength` leaving a port (a source's output to the right, a reader's input to the left) and, on
// the line beyond it, the source node's title. The title is never stored: the model passes the node's current title, so a
// rename moves every tag at once.
//
// The collision rule: a title that would run into a node or into a title placed before it is shortened to the room there
// is (elided in the middle, here, so the model knows what is left), and hidden when fewer than `labelMinChars` of its own
// characters remain; a title of `shortTitle` characters or fewer is shown whole or not at all, never as "P...t". The stub stays:
// it is the tag, and the full title is in its tooltip. Marks are placed from the top of the canvas down (then left to right),
// so the first one keeps its room.

#include <QList>
#include <QPointF>
#include <QRectF>
#include <QString>

#include <functional>

namespace linktags {

constexpr qreal stubLength = 40;   // world units, the wire's fade
constexpr qreal labelGap = 4;      // between the stub's end and the title
constexpr qreal labelMax = 96;     // the widest title, at the base font
constexpr int labelMinChars = 5;   // a shortened title keeps at least this many of its characters (about 48 px at the base size), or goes
constexpr int shortTitle = 8;      // a title this short or shorter is shown whole or not at all
constexpr qreal labelMargin = 4;   // kept clear of a node or another title
constexpr qreal hitHalfScreen = 10; // half the hit area's height on screen: the area is at least 20 px (ui-ergonomics)
constexpr qreal floorScreen = 8;   // the title never draws smaller than this on screen (below 0.75 zoom it holds here)

// One end of a tagged link to mark. `source`: the output end (the wire leaves), else the input end (it arrives).
struct End {
    bool source = true;
    QPointF port;     // the port's centre
    QString title;    // the source node's title
    int row = -1;     // the link's row, and for a source end the first of its port's links
    QString key;      // "s:<node>.<port>" for a source end, "t:<row>" for an input end: the mark's identity
    QString color;    // the link's colour key (CanvasModel::colorKey)
    QList<int> rows;  // the links the mark stands for: a source end's are all the tagged ones of its output
};

// A mark as it is drawn and hit.
struct Mark {
    End end;
    qreal dir = 1;        // +1 leaves to the right, -1 to the left
    qreal fontPx = 11;    // the title's size in world units
    qreal labelX = 0;     // where the title starts, next to the stub's end
    QString text;         // what is drawn: the title whole, or elided in the middle; empty: hidden
    qreal labelWidth = 0; // the text's width (0: hidden)
    bool elided = false;  // the title was shortened or hidden: its tooltip says it whole
    QRectF hit;           // world area a pointer is over the tag in: the stub and the title, at least 20 screen px tall
};

// The title's size in world units: the base size, or the floor on screen when the zoom makes that larger.
qreal fontSize(qreal base, qreal zoom);

// The text's measures, in world units at a pixel size: `width(text, px)`, and `elide(text, px, room)`, the text cut in the
// middle to fit `room` with an ellipsis (QFontMetricsF::elidedText(text, Qt::ElideMiddle, room) in the model).
struct Text {
    std::function<qreal(const QString &, qreal)> width;
    std::function<QString(const QString &, qreal, qreal)> elide;
};

// Whether `shown` (the title, or an elision of it) keeps enough of the title to be drawn.
bool legible(const QString &title, const QString &shown);

// Places the marks. `nodes`: every node's rectangle (a stub or title is drawn under a node it runs into, and a title is kept
// off it).
QList<Mark> place(const QList<End> &ends, const QList<QRectF> &nodes, qreal baseFont, qreal zoom, const Text &text);

} // namespace linktags
