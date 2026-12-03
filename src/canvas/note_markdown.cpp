#include "canvas/note_markdown.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextImageFormat>
#include <QTextList>
#include <QUrl>

#include <algorithm>
#include <vector>

namespace fugue {
namespace {

constexpr int maxLinkLength = 2048;
constexpr qint64 maxImageBytes = 16 * 1024 * 1024;

bool plainName(const QString &name) {
    if (name.isEmpty() || name.size() > maxLinkLength)
        return false;
    return std::none_of(name.cbegin(), name.cend(), [](QChar c) { return c.isSpace() || c.unicode() < 0x20 || c.unicode() == 0x7f; });
}

// Whether a line begins something other than a plain paragraph line (a heading, a quote, a list item, a table row, a fence, a rule, indented code).
bool startsBlock(const QString &line) {
    if (line.startsWith(QStringLiteral("    ")) || line.startsWith(QLatin1Char('\t')))
        return true;
    const QString t = line.trimmed();
    if (t.isEmpty())
        return true;
    static const QString marks = QStringLiteral("#>|-*+<=_`~");
    if (marks.contains(t.at(0)))
        return true;
    qsizetype digits = 0;
    while (digits < t.size() && t.at(digits).isDigit())
        ++digits;
    return digits > 0 && digits < t.size() && (t.at(digits) == QLatin1Char('.') || t.at(digits) == QLatin1Char(')'));
}

// A line break typed in a note is a line break, as in a GitHub comment (Markdown alone would join the lines): inside a paragraph, each end of
// line becomes U+2028, which the document keeps in its block and the rich text draws as a break. Fenced code and the other blocks are left as typed.
QString withHardBreaks(const QString &markdown) {
    QStringList lines = QString(markdown).replace(QStringLiteral("\r\n"), QStringLiteral("\n")).split(QLatin1Char('\n'));
    QString fence;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const QString trimmed = lines.at(i).trimmed();
        if (trimmed.startsWith(QStringLiteral("```")) || trimmed.startsWith(QStringLiteral("~~~"))) {
            const QString mark = trimmed.left(3);
            if (fence.isEmpty())
                fence = mark;
            else if (fence == mark)
                fence.clear();
            continue;
        }
        if (!fence.isEmpty() || i + 1 >= lines.size() || startsBlock(lines.at(i)) || startsBlock(lines.at(i + 1)))
            continue;
        lines[i] = lines.at(i).trimmed() + QChar(0x2028);
    }
    return lines.join(QLatin1Char('\n'));
}

// The picture file a note may show, as its canonical path: a plain relative path of picture-named files inside `baseDir`, found there
// with every link resolved. Empty when it may not be shown.
QString localPicture(const QString &name, const QString &baseDir) {
    if (baseDir.isEmpty() || !plainName(name) || name.contains(QLatin1Char(':')) || name.contains(QLatin1Char('\\'))
        || name.contains(QLatin1Char('%')) || name.contains(QLatin1Char('?')) || name.contains(QLatin1Char('#')) || name.startsWith(QLatin1Char('/')))
        return {};
    for (const QString &part : name.split(QLatin1Char('/')))
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String(".."))
            return {};
    static const QStringList extensions{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("webp"),
                                        QStringLiteral("gif"), QStringLiteral("bmp")};
    if (!extensions.contains(QFileInfo(name).suffix().toLower()))
        return {};
    const QString root = QDir(baseDir).canonicalPath();
    const QFileInfo file(QDir(root).filePath(name));
    const QString path = file.canonicalFilePath();
    if (root.isEmpty() || path.isEmpty() || !path.startsWith(root + QLatin1Char('/')) || !file.isFile() || file.size() > maxImageBytes)
        return {};
    return path;
}

struct Piece {
    int position = 0;
    int length = 0;
    QTextCharFormat format;
    int heading = 0; // the heading level of its block, 0 for none
    int link = -1;   // the index of the link it belongs to, -1 for none
};

} // namespace

bool classifyNoteLink(const QString &href, NoteLink &out) {
    if (!plainName(href))
        return false;
    for (const auto &[prefix, kind] : {std::pair{QStringLiteral("node:"), NoteLink::Kind::Node}, {QStringLiteral("frame:"), NoteLink::Kind::Frame}}) {
        if (href.startsWith(prefix) && href.size() > prefix.size()) {
            out.kind = kind;
            out.href = href;
            out.target = href.mid(prefix.size());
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
    return true;
}

RenderedNote renderNote(const QString &markdown, const NoteStyle &style) {
    RenderedNote out;
    QTextDocument doc;
    QFont body;
    body.setPixelSize(style.textPx);
    doc.setDefaultFont(body);
    doc.setDocumentMargin(0);
    // The parser's own switch: raw HTML stays the text that was typed.
    doc.setMarkdown(withHardBreaks(markdown), QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub | QTextDocument::MarkdownNoHTML));

    std::vector<Piece> pieces;
    for (QTextBlock block = doc.begin(); block.isValid(); block = block.next()) {
        const int heading = block.blockFormat().headingLevel();
        for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            pieces.push_back({fragment.position(), fragment.length(), fragment.charFormat(), heading});
        }
    }

    // Reading order first: the links, each fragment of one link joined to the one before it.
    const QString plain = doc.toPlainText();
    QString lastHref;
    int lastEnd = -1;
    for (Piece &piece : pieces) {
        const QTextCharFormat &format = piece.format;
        if (format.isImageFormat() || !format.isAnchor())
            continue;
        NoteLink link;
        if (!classifyNoteLink(format.anchorHref(), link))
            continue;
        const QString text = plain.mid(piece.position, piece.length);
        if (!out.links.isEmpty() && piece.position == lastEnd && link.href == lastHref)
            out.links.last().text += text;
        else {
            link.text = text;
            out.links.append(link);
        }
        piece.link = int(out.links.size()) - 1;
        lastHref = link.href;
        lastEnd = piece.position + piece.length;
    }

    // Then the edits, from the end so a replaced picture does not move the ones before it.
    for (auto it = pieces.rbegin(); it != pieces.rend(); ++it) {
        const Piece &piece = *it;
        QTextCursor cursor(&doc);
        cursor.setPosition(piece.position);
        cursor.setPosition(piece.position + piece.length, QTextCursor::KeepAnchor);
        QTextCharFormat format = piece.format;

        if (format.isImageFormat()) {
            QTextImageFormat image = format.toImageFormat();
            const QString path = localPicture(image.name(), style.baseDir);
            QSize size;
            if (!path.isEmpty()) {
                QImageReader reader(path);
                size = reader.size();
            }
            if (path.isEmpty() || !size.isValid() || size.isEmpty()) {
                const QString alt = format.stringProperty(QTextFormat::ImageAltText).trimmed();
                const QString words = alt.isEmpty() ? QCoreApplication::translate("Note", "not shown") : alt;
                QTextCharFormat plain;
                plain.setFontItalic(true);
                cursor.insertText(QCoreApplication::translate("Note", "[picture: %1]").arg(words), plain);
                ++out.droppedImages;
            } else {
                image.setName(QUrl::fromLocalFile(path).toString());
                const qreal scale = std::min<qreal>(1.0, qreal(style.maxImageWidth) / size.width());
                image.setWidth(size.width() * scale);
                image.setHeight(size.height() * scale);
                cursor.setCharFormat(image);
            }
            continue;
        }

        bool changed = false;
        if (format.isAnchor()) {
            NoteLink link;
            if (classifyNoteLink(format.anchorHref(), link)) {
                if (style.link.isValid())
                    format.setForeground(style.link);
                format.setFontUnderline(true);
                if (piece.link == style.focusedLink && style.focusBackground.isValid())
                    format.setBackground(style.focusBackground);
            } else {
                // Not a link a note may carry: the words stay, the link goes.
                format.setAnchor(false);
                format.setAnchorHref(QString());
                format.setAnchorNames(QStringList());
                format.clearForeground();
                format.setFontUnderline(false);
                ++out.droppedLinks;
            }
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
    // The rich text indents a list by 40 px a level, wide beside 12 px text: a level is the width of two letters of the text.
    static const QRegularExpression listIndent(QStringLiteral("-qt-list-indent: (\\d+);"));
    QString html;
    qsizetype from = 0;
    for (QRegularExpressionMatchIterator it = listIndent.globalMatch(out.html); it.hasNext();) {
        const QRegularExpressionMatch match = it.next();
        html += out.html.mid(from, match.capturedStart() - from);
        html += QStringLiteral("margin-left: %1px; -qt-list-indent: 0;").arg(match.captured(1).toInt() * qRound(style.textPx * 1.5));
        from = match.capturedEnd();
    }
    out.html = html + out.html.mid(from);
    return out;
}

} // namespace fugue
