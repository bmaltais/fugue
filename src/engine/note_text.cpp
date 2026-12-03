#include "engine/note_text.h"

#include <QFileInfo>
#include <QTextBoundaryFinder>

namespace fugue {
namespace {

bool hidden(char32_t c) {
    if (c == '\n' || c == '\t')
        return false;
    if (c < 0x20 || (c >= 0x7f && c < 0xa0))
        return true; // C0 and C1 controls
    if (c == 0x200c || c == 0x200d)
        return false; // the joiners that spell words
    if (c == 0x061c || (c >= 0x200b && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff || c == 0x00ad
        || c == 0x180e || (c >= 0xfff9 && c <= 0xfffb) || (c >= 0xe0000 && c <= 0xe007f))
        return true;
    return QChar::category(c) == QChar::Other_Format;
}

// `keepLines`: a CR, LF, LS or PS becomes a line break (source text); not: a CR, LS and PS are dropped (text a parser has decoded).
QString filtered(const QString &text, bool keepLines) {
    QString out;
    out.reserve(text.size());
    for (qsizetype i = 0; i < text.size(); ++i) {
        char32_t c = text.at(i).unicode();
        if (QChar::isHighSurrogate(c) && i + 1 < text.size() && QChar::isLowSurrogate(text.at(i + 1).unicode())) {
            c = QChar::surrogateToUcs4(QChar(c), text.at(i + 1));
            ++i;
        } else if (QChar::isSurrogate(c)) {
            continue; // a lone half of a pair is no character
        }
        if (c == '\r') {
            if (!keepLines || (i + 1 < text.size() && text.at(i + 1) == QLatin1Char('\n')))
                continue; // the LF of this CRLF follows
            c = '\n';
        } else if (c == 0x2028 || c == 0x2029) {
            if (!keepLines)
                continue;
            c = '\n';
        } else if (hidden(c)) {
            continue;
        }
        out += QString::fromUcs4(&c, 1);
    }
    return out;
}

} // namespace

QString cleanNoteText(const QString &text) { return filtered(text, true); }

QString stripHiddenNoteChars(const QString &text) { return filtered(text, false); }

QString cutAtGrapheme(const QString &text, qsizetype limit) {
    if (limit < 0 || text.size() <= limit)
        return text;
    const QString head = text.left(limit + 64); // a boundary after `limit` is looked for among a few more units, not the whole text
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, head);
    finder.setPosition(int(limit));
    if (!finder.isAtBoundary())
        finder.toPreviousBoundary();
    return text.left(finder.position());
}

QString noteFolderFor(const QString &workflowFile) {
    const QFileInfo file(workflowFile);
    return file.absolutePath() + QLatin1Char('/') + file.completeBaseName() + QStringLiteral(".assets");
}

} // namespace fugue
