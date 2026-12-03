#include "canvas/note_markdown.h"

#include "engine/note_text.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextImageFormat>
#include <QTextList>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace fugue {
namespace {

constexpr int maxLinkLength = 2048;
constexpr qint64 maxImageBytes = 16 * 1024 * 1024;
constexpr int maxImageSide = 16384;

// What a line break typed in a paragraph is carried as through the parser (withHardBreaks), then made a line break in the document. A private-use
// character, not U+2028 itself: the document is cleaned of U+2028 after parsing (an entity can write one), and a break of ours must survive that.
constexpr char16_t hardBreakMark = 0xF8FF;

bool plainName(const QString &name) {
    if (name.isEmpty() || name.size() > maxLinkLength)
        return false;
    return std::none_of(name.cbegin(), name.cend(), [](QChar c) { return c.isSpace() || c.unicode() < 0x20 || c.unicode() == 0x7f; });
}

// Whether a line begins something other than a plain paragraph line (a heading, a quote, a list item, a table row, a fence, a rule, indented
// code, a reference definition `[label]: address` or a footnote `[^1]: text`).
bool startsBlock(const QString &line) {
    if (line.startsWith(QStringLiteral("    ")) || line.startsWith(QLatin1Char('\t')))
        return true;
    const QString t = line.trimmed();
    if (t.isEmpty())
        return true;
    static const QString marks = QStringLiteral("#>|-*+<=_`~");
    if (marks.contains(t.at(0)))
        return true;
    static const QRegularExpression definition(QStringLiteral("^\\[[^\\]]+\\]:"));
    if (definition.match(t).hasMatch())
        return true;
    qsizetype digits = 0;
    while (digits < t.size() && t.at(digits).isDigit())
        ++digits;
    return digits > 0 && digits < t.size() && (t.at(digits) == QLatin1Char('.') || t.at(digits) == QLatin1Char(')'));
}

// The delimiter row under a table's header: cells of dashes (with colons) between pipes.
bool isTableDelimiter(const QString &line) {
    static const QRegularExpression delimiter(QStringLiteral("^\\s*\\|?\\s*:?-+:?\\s*(\\|\\s*:?-+:?\\s*)*\\|?\\s*$"));
    return line.contains(QLatin1Char('|')) && delimiter.match(line).hasMatch();
}

// A line break typed in a note is a line break, as in a GitHub comment (Markdown alone would join the lines): inside a paragraph, each end of
// line gets a mark (hardBreakMark) that becomes a U+2028 in the parsed document, which the rich text draws as a break. Fenced code and the other blocks are left as
// typed. A table (its header, its delimiter row and every row to the next blank line, with or without the outer pipes) and a reference
// definition are not paragraphs: a break written into one would end up in the last cell or in the address.
QString withHardBreaks(const QString &markdown) {
    QStringList lines = QString(markdown).replace(QStringLiteral("\r\n"), QStringLiteral("\n")).split(QLatin1Char('\n'));
    QString fence;
    bool inTable = false;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const QString trimmed = lines.at(i).trimmed();
        if (trimmed.startsWith(QStringLiteral("```")) || trimmed.startsWith(QStringLiteral("~~~"))) {
            const QString mark = trimmed.left(3);
            if (fence.isEmpty())
                fence = mark;
            else if (fence == mark)
                fence.clear();
            inTable = false;
            continue;
        }
        if (!fence.isEmpty())
            continue;
        if (trimmed.isEmpty())
            inTable = false;
        else if (!inTable && lines.at(i).contains(QLatin1Char('|')) && i + 1 < lines.size() && isTableDelimiter(lines.at(i + 1)))
            inTable = true;
        if (inTable || i + 1 >= lines.size() || startsBlock(lines.at(i)) || startsBlock(lines.at(i + 1)))
            continue;
        lines[i] = lines.at(i).trimmed() + QChar(hardBreakMark);
    }
    return lines.join(QLatin1Char('\n'));
}

// Qt's Markdown importer drops the link of a picture (`[![shot](a.png)](https://…)` is a picture with no link), so a link whose whole text is a
// picture is put back by hand: the picture is swapped for one private-use marker character in the text handed to the parser, the link then
// survives on that character, and the marker becomes the picture again (with the link on it) in renderNote. Code is left as typed: the lines of
// a fence or an indented code block (CodeLines), and a match in an inline code span.
constexpr char16_t markerBase = 0xE000;
constexpr int maxMarkers = 64;

struct LinkedPicture {
    QString alt;
    QString src;
    QString literal; // what was typed, put back where the marker turns out to be in code
};

int indentOf(const QString &line) {
    int column = 0;
    for (const QChar c : line) {
        if (c == QLatin1Char(' '))
            ++column;
        else if (c == QLatin1Char('\t'))
            column += 4 - column % 4;
        else
            break;
    }
    return column;
}

// Which lines are code, as CommonMark has it: the lines between fences, and an indented code block: four columns past where the text of the
// block we are in starts (a list item moves it right), after a blank line or another block, since it cannot interrupt a paragraph.
struct CodeLines {
    QString fence;
    int listContent = 0;    // the column the text of the list item we are in starts at
    bool paragraph = false; // the line before was paragraph text
    bool blank = true;

    bool isCode(const QString &line) {
        static const QRegularExpression item(QStringLiteral("^(\\s*)([-+*]|\\d{1,9}[.)])(\\s+)\\S"));
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(QStringLiteral("```")) || trimmed.startsWith(QStringLiteral("~~~"))) {
            const QString mark = trimmed.left(3);
            if (fence.isEmpty())
                fence = mark;
            else if (fence == mark)
                fence.clear();
            paragraph = false;
            blank = false;
            return true;
        }
        if (!fence.isEmpty())
            return true;
        const bool wasBlank = blank;
        blank = trimmed.isEmpty();
        if (blank) {
            paragraph = false;
            return false;
        }
        const int indent = indentOf(line);
        if (wasBlank && indent < listContent)
            listContent = 0; // the list ended
        if (indent - listContent >= 4 && !paragraph)
            return true;
        const QRegularExpressionMatch match = item.match(line);
        if (match.hasMatch()) {
            listContent = indentOf(match.captured(1)) + int(match.captured(2).size()) + int(std::min<qsizetype>(match.captured(3).size(), 4));
            paragraph = true;
        } else {
            paragraph = !trimmed.startsWith(QLatin1Char('#'));
        }
        return false;
    }
};

QString markLinkedPictures(const QString &markdown, std::vector<LinkedPicture> &out) {
    static const QRegularExpression linkedPicture(QStringLiteral("\\[!\\[([^\\]\\n]*)\\]\\(([^)\\s]+)\\)\\]\\(([^)\\s]*)\\)"));
    QStringList lines = markdown.split(QLatin1Char('\n'));
    CodeLines code;
    for (QString &line : lines) {
        if (code.isCode(line) || !line.contains(QStringLiteral("](")))
            continue;
        QString made;
        qsizetype from = 0;
        for (QRegularExpressionMatchIterator it = linkedPicture.globalMatch(line); it.hasNext() && int(out.size()) < maxMarkers;) {
            const QRegularExpressionMatch match = it.next();
            if (line.left(match.capturedStart()).count(QLatin1Char('`')) % 2 != 0)
                continue; // in an inline code span
            made += line.mid(from, match.capturedStart() - from);
            made += QStringLiteral("[%1](%2)").arg(QChar(char16_t(markerBase + out.size())), match.captured(3));
            out.push_back({match.captured(1), match.captured(2), match.captured(0)});
            from = match.capturedEnd();
        }
        if (from > 0)
            line = made + line.mid(from);
    }
    return lines.join(QLatin1Char('\n'));
}

struct Picture {
    QString url; // a data: image, the picture at the size it is held at
    QSizeF drawn; // the size it is drawn at
    qint64 pixels = 0; // what the Text item holds
};

// What the pictures of one note may still cost.
struct Budget {
    qint64 pixels;
    qint64 source = noteImageSourcePixelsPerNote;
};

} // namespace

PictureState pictureStateOf(const QString &path) {
    const QFileInfo info(path);
    return info.exists() ? PictureState{path, info.size(), info.lastModified().toMSecsSinceEpoch()} : PictureState{path, -1, 0};
}

bool pictureStatesCurrent(const QList<PictureState> &states) {
    return std::all_of(states.cbegin(), states.cend(), [](const PictureState &state) { return pictureStateOf(state.path) == state; });
}

namespace {

// The picture a note may show: a plain relative path of picture-named files inside `baseDir`, the folder that belongs to this workflow alone
// (note_markdown.h), found there with every link resolved. The file is opened once and read once: the size, the format, the dimensions and the
// pixels all come from those bytes, so it cannot be swapped between a check and the read. What comes back is a copy at the size the note draws
// it at (at most twice its width, so a sharper screen has pixels to use; never larger than the file), held in the html itself: the Text item
// decodes that copy, never the file, so whatever the file claims is never decoded at its own size by anything but the one decoder here, which
// the limits of note_markdown.h bound. Nothing when it may not be shown. `states` gets the file's state for a plain name, found or not.
std::optional<Picture> localPicture(const QString &name, const QString &baseDir, int drawWidth, Budget &budget, QList<PictureState> &states) {
    if (baseDir.isEmpty() || !plainName(name) || name.contains(QLatin1Char(':')) || name.contains(QLatin1Char('\\'))
        || name.contains(QLatin1Char('%')) || name.contains(QLatin1Char('?')) || name.contains(QLatin1Char('#')) || name.startsWith(QLatin1Char('/')))
        return std::nullopt;
    for (const QString &part : name.split(QLatin1Char('/')))
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String(".."))
            return std::nullopt;
    static const QStringList extensions{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("webp"),
                                        QStringLiteral("gif"), QStringLiteral("bmp")};
    if (!extensions.contains(QFileInfo(name).suffix().toLower()))
        return std::nullopt;
    // A picture added to the folder later is a change to this rendering: the name is a dependency whether or not a file is there yet.
    states.push_back(pictureStateOf(QDir(baseDir).filePath(name)));
    if (QFileInfo(baseDir).isSymLink()) // the folder is this workflow's own, never a way into another one
        return std::nullopt;
    const QString root = QDir(baseDir).canonicalPath();
    const QFileInfo info(QDir(root).filePath(name));
    const QString path = info.canonicalFilePath();
    if (root.isEmpty() || path.isEmpty() || !path.startsWith(root + QLatin1Char('/')) || !info.isFile())
        return std::nullopt;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > maxImageBytes)
        return std::nullopt;
    QByteArray bytes = file.read(maxImageBytes + 1); // a file that grows is cut
    if (bytes.size() > maxImageBytes)
        return std::nullopt;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    static const QList<QByteArray> formats{"png", "jpeg", "webp", "gif", "bmp"};
    if (!formats.contains(reader.format().toLower())) // what the bytes are, not what the name says
        return std::nullopt;
    const QSize size = reader.size();
    if (!size.isValid() || size.isEmpty() || size.width() > maxImageSide || size.height() > maxImageSide)
        return std::nullopt;
    const qint64 sourcePixels = qint64(size.width()) * size.height();
    if (sourcePixels > noteImageSourcePixels || sourcePixels > budget.source)
        return std::nullopt;
    // The size it is held at: twice the width it is drawn at, no more than the file has, and no more than a picture may cost.
    const qreal toWidth = std::min<qreal>(size.width(), qreal(drawWidth) * 2);
    QSizeF held(toWidth, toWidth * size.height() / size.width());
    if (held.width() * held.height() > noteImagePixelsPerPicture)
        held *= std::sqrt(qreal(noteImagePixelsPerPicture) / (held.width() * held.height()));
    const QSize target(std::max(1, qRound(held.width())), std::max(1, qRound(held.height())));
    const qint64 pixels = qint64(target.width()) * target.height();
    if (pixels > budget.pixels)
        return std::nullopt;
    budget.source -= sourcePixels; // the decoder runs: that is the cost, whatever comes of it
    reader.setScaledSize(target);
    reader.setAutoTransform(false);
    QImage image = reader.read();
    if (image.isNull())
        return std::nullopt;
    if (image.size() != target) // a format whose decoder cannot scale as it reads
        image = image.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QByteArray encoded;
    QBuffer out(&encoded);
    out.open(QIODevice::WriteOnly);
    if (!image.save(&out, "PNG"))
        return std::nullopt;
    budget.pixels -= pixels;
    const qreal scale = std::min<qreal>(1.0, qreal(drawWidth) / size.width());
    return Picture{QStringLiteral("data:image/png;base64,") + QString::fromLatin1(encoded.toBase64()), QSizeF(size.width() * scale, size.height() * scale), pixels};
}

struct Piece {
    int position = 0;
    int length = 0;
    QTextCharFormat format;
    int heading = 0;      // the heading level of its block, 0 for none
    int link = -1;        // the index of the link it belongs to, -1 for none
    bool marker = false;  // a picture that stood in a link (markLinkedPictures): its character is no picture yet
    QString literal;      // a marker found outside a link (in code): the text that was typed, put back
    std::optional<Picture> picture; // the picture to draw in place of an image, when it may be shown
};

Piece pieceOf(int position, int length, const QTextCharFormat &format, int heading) {
    Piece piece;
    piece.position = position;
    piece.length = length;
    piece.format = format;
    piece.heading = heading;
    return piece;
}

// What a picture says in place of itself: its alt text, else a word.
QString pictureWords(const QTextCharFormat &format) {
    const QString alt = stripHiddenNoteChars(format.stringProperty(QTextFormat::ImageAltText)).trimmed();
    return alt.isEmpty() ? QCoreApplication::translate("Note", "not shown") : alt;
}

// The text a parser has decoded, cleaned the way the source was (an entity such as `&#x202E;` is a character only after parsing), and the
// breaks of withHardBreaks made real. Fragment by fragment, from the end, so the positions before it hold.
void cleanDocument(QTextDocument &doc) {
    struct Edit {
        int position;
        int length;
        QString text;
        QTextCharFormat format;
    };
    std::vector<Edit> edits;
    for (QTextBlock block = doc.begin(); block.isValid(); block = block.next()) {
        for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            const QString text = fragment.text();
            QString clean = stripHiddenNoteChars(text);
            clean.replace(QChar(hardBreakMark), QChar(QChar::LineSeparator));
            if (clean != text)
                edits.push_back({fragment.position(), fragment.length(), clean, fragment.charFormat()});
        }
    }
    for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
        QTextCursor cursor(&doc);
        cursor.setPosition(it->position);
        cursor.setPosition(it->position + it->length, QTextCursor::KeepAnchor);
        if (it->text.isEmpty())
            cursor.removeSelectedText();
        else
            cursor.insertText(it->text, it->format);
    }
}

} // namespace

bool classifyNoteLink(const QString &href, NoteLink &out) {
    if (!plainName(href))
        return false;
    for (const auto &[prefix, kind] : {std::pair{QStringLiteral("node:"), NoteLink::Kind::Node}, {QStringLiteral("frame:"), NoteLink::Kind::Frame}}) {
        if (href.startsWith(prefix) && href.size() > prefix.size()) {
            out.kind = kind;
            out.href = href;
            out.target = href.mid(prefix.size());
            out.address = href;
            return true;
        }
    }
    const QUrl url(href, QUrl::StrictMode);
    const QString scheme = url.scheme();
    if (!url.isValid() || (scheme != QLatin1String("http") && scheme != QLatin1String("https")) || url.host().isEmpty() || !url.userInfo().isEmpty())
        return false;
    out.kind = NoteLink::Kind::Web;
    out.href = href;
    out.target.clear();
    // What a person is shown and what opens: the encoded form, whose host is in ASCII (punycode) and whose other characters are escaped, so a
    // look-alike letter or a character that reorders text cannot pass for another address.
    out.address = QString::fromLatin1(url.toEncoded());
    return true;
}

RenderedNote renderNote(const QString &markdown, const NoteStyle &style) {
    RenderedNote out;
    // The text that is drawn: at most noteTextLimit characters, cut at a grapheme boundary, with the characters that hide or reorder text gone.
    // The rest stays in the note's file and is shown as a "…", not drawn.
    QString text = cleanNoteText(cutAtGrapheme(markdown, noteTextLimit));
    out.truncated = markdown.size() > noteTextLimit;
    if (out.truncated)
        text += QStringLiteral("\n\n…");

    static const QRegularExpression privateUse(QStringLiteral("[\\x{E000}-\\x{F8FF}]"));
    text.remove(privateUse); // the markers below are ours alone
    std::vector<LinkedPicture> linked;
    text = markLinkedPictures(text, linked);

    QTextDocument doc;
    QFont body;
    body.setPixelSize(style.textPx);
    doc.setDefaultFont(body);
    doc.setDocumentMargin(0);
    // The parser's own switch: raw HTML stays the text that was typed.
    doc.setMarkdown(withHardBreaks(text), QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub | QTextDocument::MarkdownNoHTML));
    cleanDocument(doc);

    // The pieces of the document, character by character where a marker may be: two linked pictures side by side, or a link's words before one,
    // are one fragment of the document.
    std::vector<Piece> pieces;
    int pictures = 0;
    Budget budget{std::min(style.pixelBudget, noteImagePixelsPerNote)};
    for (QTextBlock block = doc.begin(); block.isValid(); block = block.next()) {
        const int heading = block.blockFormat().headingLevel();
        for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            const QString words = fragment.text();
            qsizetype runStart = 0;
            for (qsizetype i = 0; i <= words.size(); ++i) {
                const int at = i < words.size() ? int(words.at(i).unicode()) - int(markerBase) : -1;
                const bool isMarker = at >= 0 && at < int(linked.size());
                if (i < words.size() && !isMarker)
                    continue;
                if (i > runStart)
                    pieces.push_back(pieceOf(fragment.position() + int(runStart), int(i - runStart), fragment.charFormat(), heading));
                runStart = i + 1;
                if (!isMarker)
                    continue;
                Piece piece = pieceOf(fragment.position() + int(i), 1, fragment.charFormat(), heading);
                const LinkedPicture &picture = linked[size_t(at)];
                if (piece.format.isAnchor() && !piece.format.anchorHref().isEmpty()) {
                    QTextImageFormat image;
                    image.setName(picture.src);
                    image.setProperty(QTextFormat::ImageAltText, picture.alt);
                    image.setAnchor(true);
                    image.setAnchorHref(piece.format.anchorHref());
                    piece.format = image;
                    piece.marker = true;
                } else {
                    piece.literal = picture.literal; // in code, or in a link with nowhere to go: what was typed
                }
                pieces.push_back(piece);
            }
        }
    }
    // Pictures in reading order, so the budgets are spent in the order a person reads and a note draws the same each time.
    for (Piece &piece : pieces)
        if (piece.format.isImageFormat()) {
            piece.format.setProperty(QTextFormat::ImageAltText, stripHiddenNoteChars(piece.format.stringProperty(QTextFormat::ImageAltText)));
            if (++pictures <= noteImageLimit)
                piece.picture = localPicture(piece.format.toImageFormat().name(), style.baseDir, style.maxImageWidth, budget, out.pictures);
        }
    out.imagePixels = std::min(style.pixelBudget, noteImagePixelsPerNote) - budget.pixels;

    // A link a note may carry: a web link, and a node or Frame link where the note's graph is the one it is drawn over.
    const auto keep = [&style](const QString &href, NoteLink &link) {
        return classifyNoteLink(href, link) && (style.graphLinks || link.kind == NoteLink::Kind::Web);
    };

    // Reading order first: the links, each fragment of one link joined to the one before it. A link around a picture is a link, and its
    // words are the picture's alt text, whether or not the picture is shown.
    const QString plain = doc.toPlainText();
    QString lastHref;
    int lastEnd = -1;
    for (Piece &piece : pieces) {
        const QTextCharFormat &format = piece.format;
        if (!format.isAnchor())
            continue;
        NoteLink link;
        if (!keep(format.anchorHref(), link))
            continue;
        const QString words = format.isImageFormat() ? pictureWords(format) : plain.mid(piece.position, piece.length);
        if (!out.links.isEmpty() && piece.position == lastEnd && link.href == lastHref)
            out.links.last().text += words;
        else {
            link.text = words;
            out.links.append(link);
        }
        piece.link = int(out.links.size()) - 1;
        lastHref = link.href;
        lastEnd = piece.position + piece.length;
    }

    // A link's look, or its removal when it is not one a note may carry: the words stay, the link goes.
    const auto styleAnchor = [&](QTextCharFormat &format, const Piece &piece) {
        NoteLink link;
        if (keep(format.anchorHref(), link)) {
            if (style.link.isValid())
                format.setForeground(style.link);
            format.setFontUnderline(true);
            if (piece.link == style.focusedLink && style.focusBackground.isValid())
                format.setBackground(style.focusBackground);
        } else {
            format.setAnchor(false);
            format.setAnchorHref(QString());
            format.setAnchorNames(QStringList());
            format.clearForeground();
            format.setFontUnderline(false);
            ++out.droppedLinks;
        }
    };

    // Then the edits, from the end so a replaced picture does not move the ones before it.
    for (auto it = pieces.rbegin(); it != pieces.rend(); ++it) {
        const Piece &piece = *it;
        QTextCursor cursor(&doc);
        cursor.setPosition(piece.position);
        cursor.setPosition(piece.position + piece.length, QTextCursor::KeepAnchor);
        QTextCharFormat format = piece.format;

        if (!piece.literal.isEmpty()) {
            QTextCharFormat plain = format;
            plain.setAnchor(false);
            plain.setAnchorHref(QString());
            cursor.insertText(piece.literal, plain);
            continue;
        }
        if (format.isImageFormat()) {
            QTextImageFormat image = format.toImageFormat();
            if (!piece.picture) {
                // The words in its place, in the link when it was in one.
                QTextCharFormat words;
                if (format.isAnchor()) {
                    words.setAnchor(true);
                    words.setAnchorHref(format.anchorHref());
                    styleAnchor(words, piece);
                }
                words.setFontItalic(true);
                cursor.insertText(QCoreApplication::translate("Note", "[picture: %1]").arg(pictureWords(format)), words);
                ++out.droppedImages;
            } else {
                image.setName(piece.picture->url);
                image.setWidth(piece.picture->drawn.width());
                image.setHeight(piece.picture->drawn.height());
                if (image.isAnchor())
                    styleAnchor(image, piece);
                if (piece.marker) {
                    cursor.removeSelectedText();
                    cursor.insertImage(image);
                } else {
                    cursor.setCharFormat(image);
                }
            }
            continue;
        }

        bool changed = false;
        if (format.isAnchor()) {
            styleAnchor(format, piece);
            changed = true;
        }
        if (piece.heading > 0) {
            // The existing type scale: a heading is the frame title's size, then a step above the text, then the text, all demibold.
            static const qreal ratio[] = {0, 4.0 / 3.0, 7.0 / 6.0, 1.0, 1.0, 1.0, 1.0};
            format.clearProperty(QTextFormat::FontSizeAdjustment); // the importer's own step, which the exporter would write as a word
            format.setProperty(QTextFormat::FontPixelSize, qRound(style.textPx * ratio[std::min(piece.heading, 6)]));
            format.setFontWeight(QFont::DemiBold);
            if (style.strong.isValid() && !format.isAnchor())
                format.setForeground(style.strong);
            changed = true;
        } else if (format.fontWeight() > QFont::Medium && style.strong.isValid() && !format.isAnchor()) {
            format.setForeground(style.strong);
            changed = true;
        }
        if (format.fontFixedPitch() || format.fontFamilies().toStringList().contains(QStringLiteral("monospace"))) {
            format.setFontFamilies(QStringList{style.monoFamily});
            format.setFontFixedPitch(true);
            if (piece.heading == 0)
                format.setProperty(QTextFormat::FontPixelSize, qRound(style.textPx * 11 / 12.0));
            changed = true;
        }
        if (changed)
            cursor.setCharFormat(format);
    }

    // The room between blocks: a paragraph, a heading, a list and a code block each end with half a line; the rows of a table and the lines of a
    // list or a code block sit together.
    const int gap = qRound(style.textPx * 0.5);
    for (QTextBlock block = doc.begin(); block.isValid(); block = block.next()) {
        QTextCursor cursor(block);
        if (cursor.currentTable())
            continue;
        const QTextBlock next = block.next();
        const bool code = block.blockFormat().nonBreakableLines();
        // A list continues through its items and the lists inside them; another list at the same level is a new block of the note.
        const bool listRun = block.textList() && next.textList()
            && (block.textList() == next.textList() || block.textList()->format().indent() != next.textList()->format().indent());
        const bool sameRun = next.isValid() && (listRun || (code && next.blockFormat().nonBreakableLines()));
        if (!next.isValid() || sameRun)
            continue;
        QTextBlockFormat format = block.blockFormat();
        format.setBottomMargin(gap);
        cursor.setBlockFormat(format);
    }

    out.html = doc.toHtml();
    // The rich text indents a list by 40 px a level, wide beside 12 px text: a level is the width of two letters of the text. Only in a style
    // attribute, where the writer puts it: the same words typed in a note are text, and are escaped there.
    static const QRegularExpression styleAttribute(QStringLiteral("style=\"[^\"]*\""));
    static const QRegularExpression listIndent(QStringLiteral("-qt-list-indent: (\\d+);"));
    QString html;
    qsizetype from = 0;
    for (QRegularExpressionMatchIterator it = styleAttribute.globalMatch(out.html); it.hasNext();) {
        const QRegularExpressionMatch match = it.next();
        const QString attribute = match.captured();
        if (!attribute.contains(QStringLiteral("-qt-list-indent")))
            continue;
        QString replaced;
        qsizetype at = 0;
        for (QRegularExpressionMatchIterator inner = listIndent.globalMatch(attribute); inner.hasNext();) {
            const QRegularExpressionMatch found = inner.next();
            replaced += attribute.mid(at, found.capturedStart() - at);
            replaced += QStringLiteral("margin-left: %1px; -qt-list-indent: 0;").arg(found.captured(1).toInt() * qRound(style.textPx * 1.5));
            at = found.capturedEnd();
        }
        html += out.html.mid(from, match.capturedStart() - from) + replaced + attribute.mid(at);
        from = match.capturedEnd();
    }
    out.html = html + out.html.mid(from);
    return out;
}

} // namespace fugue
