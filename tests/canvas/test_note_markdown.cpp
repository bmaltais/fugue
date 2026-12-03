// Markdown notes (spec 4.5 `comments`): what a note's text becomes, and what a hostile one cannot make it do. A template's notes are
// written by a stranger, so each safety rule has a test that feeds it the attack: raw HTML, a picture from the network, a link to a
// local file, a path out of the template's folder.

#include <QDir>
#include <QFile>
#include <QImage>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTextDocumentFragment>
#include <QtTest>

#include "canvas/note_markdown.h"
#include "canvas/note_pictures.h"

using namespace fugue;

namespace {

NoteStyle plainStyle(const QString &baseDir = {}) {
    NoteStyle style;
    style.strong = QColor("#eeeeee");
    style.link = QColor("#88aaff");
    style.baseDir = baseDir;
    return style;
}

bool writePicture(const QString &path, int width = 40, int height = 20) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::darkGreen);
    return image.save(path);
}

} // namespace

class NoteMarkdownTest : public QObject {
    Q_OBJECT
private slots:
    void rendersGithubMarkdown();
    void aLineBreakIsALineBreak();
    void rawHtmlStaysText();
    void hostileNoteMakesNothingActive();
    void noPictureFromTheNetwork();
    void aPictureOnlyFromTheWorkflowsFolder();
    void aPictureNeverLeavesTheFolder();
    void onlyThreeKindsOfLinkSurvive();
    void linksAreListedInReadingOrder();
    void aLinkAroundAPictureIsCleanedAndListed();
    void aNoteIsCutAtTheLimitAndItsPicturesCounted();
    void aTablesAndADefinitionsLinesAreNotBrokenIntoThem();
    void theListIndentIsRewrittenOnlyInStyles();
    void hiddenCharactersAreNotDrawn();
    void aPictureNeedsAFolderOfItsOwnAndAReasonableSize();
    void aPictureIsHeldAtTheSizeItIsDrawnAt();
    void picturesStayWithinTheirPixelBudgets();
    void aFileIsKnownByItsBytesNotItsName();
    void anEntityCannotWriteAHiddenCharacter();
    void linkedPicturesSideBySideAreEachAPicture();
    void indentedCodeIsLeftAsTyped();
    void aHardBreakTheParserWritesIsKept();
    void anEntityCannotWriteOurMarkers();
    void aTallPictureIsDrawnWithinAHeight();
    void aPictureIsDecodedOnlyWhenTheCacheHasNotGotIt();
    void theDecoderHasOneBudgetAndAHitCostsNone();
    void theCacheDropsTheLeastRecentlyUsedByBytes();
};

void NoteMarkdownTest::rendersGithubMarkdown() {
    const RenderedNote note = renderNote(QStringLiteral("# How to use\n\n1. Pick a picture\n2. Press **Run**\n\n- one\n- *two*\n\n"
                                                        "Use `steps: 8` here.\n\n```\nsteps = 8\n```\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\n~~old~~"),
                                         plainStyle());
    QVERIFY2(note.html.contains(QStringLiteral("<h1")), qPrintable(note.html));
    QVERIFY(note.html.contains(QStringLiteral("How to use")));
    QVERIFY(note.html.contains(QStringLiteral("<ol")));
    QVERIFY(note.html.contains(QStringLiteral("<ul")));
    QVERIFY(note.html.contains(QStringLiteral("<table")));
    QVERIFY(note.html.contains(QStringLiteral("font-weight")));          // bold
    QVERIFY(note.html.contains(QStringLiteral("font-style:italic")));    // italic
    QVERIFY(note.html.contains(QStringLiteral("line-through")));         // strikethrough
    QVERIFY(note.html.contains(QStringLiteral("monospace")));            // code
    QVERIFY(note.html.contains(QStringLiteral("steps = 8")));
    // The type scale: the heading is a step above the 12 px text, in px as the Text item reads them.
    QVERIFY2(note.html.contains(QStringLiteral("font-size:16px")), qPrintable(note.html));
}

void NoteMarkdownTest::aLineBreakIsALineBreak() {
    const RenderedNote note = renderNote(QStringLiteral("Try 8 steps\nthen 20\n\n```\nkept\nas typed\n```"), plainStyle());
    QVERIFY(note.html.contains(QStringLiteral("Try 8 steps<br")));
    QVERIFY(note.html.contains(QStringLiteral("kept")));
    QVERIFY(!note.html.contains(QStringLiteral("kept<br")));
}

void NoteMarkdownTest::rawHtmlStaysText() {
    const RenderedNote note = renderNote(QStringLiteral("<b>bold?</b> <u>under</u> <a href=\"https://example.com\">raw anchor</a>"), plainStyle());
    QVERIFY(note.links.isEmpty());
    QVERIFY(!note.html.contains(QStringLiteral("<a ")));
    QVERIFY(note.html.contains(QStringLiteral("&lt;b&gt;bold?&lt;/b&gt;")));
}

void NoteMarkdownTest::hostileNoteMakesNothingActive() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("inputs/ok.png"))));
    const QString hostile = QStringLiteral(
        "<img src=\"http://evil.example/pixel.gif\">\n"
        "<script>alert(1)</script>\n"
        "<iframe src=\"file:///etc/passwd\"></iframe>\n"
        "<style>body{background:url(//evil.example/x)}</style>\n"
        "[passwd](file:///etc/passwd) [js](javascript:alert(1)) [mail](mailto:a@b.c) [data](data:text/html,<b>x</b>) [rel](#top)\n"
        "![t](http://evil.example/track.png) ![u](//evil.example/track.png) ![up](../secret.png) ![abs](/etc/passwd) ![f](file:///etc/passwd)\n"
        "[creds](https://google.com@evil.example/)\n");
    const RenderedNote note = renderNote(hostile, plainStyle(folder.path()));
    QVERIFY2(!note.html.contains(QStringLiteral("<img")), qPrintable(note.html));
    QVERIFY(!note.html.contains(QStringLiteral("<script")));
    QVERIFY(!note.html.contains(QStringLiteral("<iframe")));
    QVERIFY(!note.html.contains(QStringLiteral("<style>body")));
    QVERIFY2(!note.html.contains(QStringLiteral("<a ")), qPrintable(note.html));
    QVERIFY(!note.html.contains(QStringLiteral("href=")));
    QVERIFY(!note.html.contains(QStringLiteral("src=\"")));
    QVERIFY(note.links.isEmpty());
    QCOMPARE(note.droppedImages, 5);
    QVERIFY(note.droppedLinks >= 5);
    // What was typed is still there to read.
    QVERIFY(note.html.contains(QStringLiteral("passwd")));
}

void NoteMarkdownTest::noPictureFromTheNetwork() {
    QTemporaryDir folder;
    const QStringList urls{QStringLiteral("http://evil.example/p.png"), QStringLiteral("https://evil.example/p.png"),
                           QStringLiteral("ftp://evil.example/p.png"), QStringLiteral("//evil.example/p.png"),
                           QStringLiteral("http:/evil.example/p.png"), QStringLiteral("HTTP://EVIL.EXAMPLE/p.png"),
                           QStringLiteral("data:image/png;base64,iVBORw0KGgo="), QStringLiteral("qrc:/fugue/x.png"),
                           QStringLiteral("image://provider/p.png")};
    for (const QString &url : urls) {
        const RenderedNote note = renderNote(QStringLiteral("![alt](%1)").arg(url), plainStyle(folder.path()));
        QVERIFY2(!note.html.contains(QStringLiteral("<img")), qPrintable(url));
        QVERIFY2(!note.html.contains(QStringLiteral("evil")), qPrintable(url));
        QCOMPARE(note.droppedImages, 1);
        QVERIFY(note.html.contains(QStringLiteral("alt")));
    }
}

void NoteMarkdownTest::aPictureOnlyFromTheWorkflowsFolder() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("inputs/ok.png")), 400, 200));
    const RenderedNote note = renderNote(QStringLiteral("![the form](inputs/ok.png)"), plainStyle(folder.path()));
    QCOMPARE(note.droppedImages, 0);
    // The picture is in the html itself (a copy at the size it is drawn at), never a path the Text item would read for itself.
    QVERIFY2(note.html.contains(QStringLiteral("<img src=\"data:image/png;base64,")), qPrintable(note.html.left(300)));
    QVERIFY2(!note.html.contains(QStringLiteral("file:")) && !note.html.contains(folder.path()), qPrintable(note.html.left(300)));
    // Scaled down to the note's width, never up.
    QVERIFY(note.html.contains(QStringLiteral("width=\"232\"")));
    QVERIFY(note.html.contains(QStringLiteral("height=\"116\"")));
    // A workflow with no folder (one not saved yet, a pasted one) shows no picture.
    const RenderedNote none = renderNote(QStringLiteral("![the form](inputs/ok.png)"), plainStyle());
    QVERIFY(!none.html.contains(QStringLiteral("<img")));
    QCOMPARE(none.droppedImages, 1);
}

void NoteMarkdownTest::aPictureNeverLeavesTheFolder() {
    QTemporaryDir parent;
    QVERIFY(writePicture(parent.filePath(QStringLiteral("secret.png"))));
    QVERIFY(writePicture(parent.filePath(QStringLiteral("template/inputs/ok.png"))));
    const QString folder = parent.filePath(QStringLiteral("template"));
    QVERIFY(QFile::copy(parent.filePath(QStringLiteral("secret.png")), parent.filePath(QStringLiteral("template-sibling.png"))));
    // A link inside the folder to a file outside it, and one to a folder outside it.
    QVERIFY(QFile::link(parent.filePath(QStringLiteral("secret.png")), folder + QStringLiteral("/inputs/link.png")));
    QVERIFY(QFile::link(parent.path(), folder + QStringLiteral("/outside")));
    QVERIFY(QFile::exists(folder + QStringLiteral("/outside/secret.png")));
    QVERIFY(QFile::exists(folder + QStringLiteral("/inputs/ok.png")));

    const QStringList refused{QStringLiteral("../secret.png"),        QStringLiteral("inputs/../../secret.png"),
                              QStringLiteral("./inputs/ok.png"),      QStringLiteral("inputs//ok.png"),
                              QStringLiteral("..\\secret.png"),       QStringLiteral("%2e%2e/secret.png"),
                              QStringLiteral("/etc/hostname"),        parent.filePath(QStringLiteral("secret.png")),
                              QStringLiteral("file:///etc/hostname"), QStringLiteral("inputs/link.png"),
                              QStringLiteral("outside/secret.png"),   QStringLiteral("inputs/missing.png"),
                              QStringLiteral("inputs"),               QStringLiteral("inputs/ok.png.txt"),
                              QStringLiteral("inputs/ok.png?x=1"),    QStringLiteral("inputs/ok.png#x")};
    for (const QString &name : refused) {
        const RenderedNote note = renderNote(QStringLiteral("![x](<%1>)").arg(name), plainStyle(folder));
        QVERIFY2(!note.html.contains(QStringLiteral("<img")), qPrintable(name + QLatin1Char('\n') + note.html));
        QCOMPARE(note.droppedImages, 1);
    }
    const RenderedNote shown = renderNote(QStringLiteral("![x](inputs/ok.png)"), plainStyle(folder));
    QVERIFY(shown.html.contains(QStringLiteral("<img")));
}

void NoteMarkdownTest::onlyThreeKindsOfLinkSurvive() {
    const RenderedNote note = renderNote(QStringLiteral("[web](https://example.com/a?b=1) [go](node:gen) [stage](frame:f1) [bad](file:///etc/passwd) "
                                                        "[ftp](ftp://example.com/x) [none](https:///nohost) [empty](node:) https://auto.example/link"),
                                         plainStyle());
    QStringList hrefs;
    for (const NoteLink &link : note.links)
        hrefs << link.href;
    QCOMPARE(hrefs, (QStringList{QStringLiteral("https://example.com/a?b=1"), QStringLiteral("node:gen"), QStringLiteral("frame:f1"),
                                 QStringLiteral("https://auto.example/link")}));
    QCOMPARE(note.links.at(1).kind, NoteLink::Kind::Node);
    QCOMPARE(note.links.at(1).target, QStringLiteral("gen"));
    QCOMPARE(note.links.at(2).kind, NoteLink::Kind::Frame);
    QCOMPARE(note.links.at(2).target, QStringLiteral("f1"));
    QCOMPARE(note.links.at(0).kind, NoteLink::Kind::Web);
    QVERIFY(note.html.contains(QStringLiteral("href=\"node:gen\"")));
    QVERIFY(!note.html.contains(QStringLiteral("file:")));
    QVERIFY(!note.html.contains(QStringLiteral("ftp:")) || !note.html.contains(QStringLiteral("href=\"ftp")));
}

void NoteMarkdownTest::linksAreListedInReadingOrder() {
    const RenderedNote note = renderNote(QStringLiteral("## Steps\n\n1. Set the [prompt](node:prompt).\n2. Read **[the model card](https://huggingface.co/x)**.\n"
                                                        "\n| where | link |\n|---|---|\n| stage | [Upscale](frame:up) |\n"),
                                         plainStyle());
    QCOMPARE(note.links.size(), 3);
    QCOMPARE(note.links.at(0).text, QStringLiteral("prompt"));
    QCOMPARE(note.links.at(1).text, QStringLiteral("the model card"));
    QCOMPARE(note.links.at(2).text, QStringLiteral("Upscale"));
}


// A link around a picture is as much a link as any: cleaned the same way, listed so the keys reach it, whether the picture is shown or not.
void NoteMarkdownTest::aLinkAroundAPictureIsCleanedAndListed() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("ok.png"))));
    // Dangerous targets around a picture that is shown and around one that is not: the link goes, the picture or its words stay.
    for (const QString &href : {QStringLiteral("javascript:alert(1)"), QStringLiteral("file:///etc/passwd"), QStringLiteral("mailto:a@b.c"),
                                QStringLiteral("https://user@evil.example/")}) {
        for (const QString &picture : {QStringLiteral("ok.png"), QStringLiteral("missing.png")}) {
            const RenderedNote note = renderNote(QStringLiteral("[![the shot](%1)](%2)").arg(picture, href), plainStyle(folder.path()));
            QVERIFY2(!note.html.contains(QStringLiteral("href=")), qPrintable(href + picture + note.html));
            QVERIFY2(!note.html.contains(QStringLiteral("<a ")), qPrintable(href + picture + note.html));
            QVERIFY(note.links.isEmpty());
            QVERIFY2(note.droppedLinks == 1, qPrintable(href + QLatin1Char(' ') + picture + QLatin1Char('\n') + note.html));
            QCOMPARE(note.html.contains(QStringLiteral("<img")), picture == QStringLiteral("ok.png"));
            QVERIFY(picture == QStringLiteral("ok.png") || note.html.contains(QStringLiteral("the shot")));
        }
    }
    // A good link around a picture is listed (by the picture's alt text), kept on the picture or on its words, and in the same place for both.
    for (const QString &picture : {QStringLiteral("ok.png"), QStringLiteral("missing.png")}) {
        const RenderedNote note = renderNote(QStringLiteral("See [![the shot](%1)](node:gen) and [text](https://example.com/).").arg(picture),
                                             plainStyle(folder.path()));
        QCOMPARE(note.links.size(), 2);
        QCOMPARE(note.links.at(0).href, QStringLiteral("node:gen"));
        QCOMPARE(note.links.at(0).text, QStringLiteral("the shot"));
        QCOMPARE(note.links.at(1).text, QStringLiteral("text"));
        QVERIFY2(note.html.contains(QStringLiteral("href=\"node:gen\"")), qPrintable(note.html));
        QCOMPARE(note.droppedLinks, 0);
    }
    // The focused one is the picture's link, and the keys' index counts it.
    NoteStyle style = plainStyle(folder.path());
    style.focusedLink = 0;
    style.focusBackground = QColor("#334455");
    QVERIFY(renderNote(QStringLiteral("[![the shot](missing.png)](node:gen)"), style).html.contains(QStringLiteral("#334455")));
}

// A note longer than the limit draws its first part and a "…"; pictures past the limit are words.
void NoteMarkdownTest::aNoteIsCutAtTheLimitAndItsPicturesCounted() {
    const QString line = QStringLiteral("0123456789 abcdefghij klmnopqrst uvwxyz\n\n");
    QString big;
    while (big.size() < noteTextLimit * 3)
        big += line;
    const RenderedNote cut = renderNote(big, plainStyle());
    QVERIFY(cut.truncated);
    QVERIFY(cut.html.contains(QStringLiteral("…")));
    QVERIFY2(cut.html.size() < noteTextLimit * 6, qPrintable(QString::number(cut.html.size())));
    QVERIFY(!renderNote(line, plainStyle()).truncated);
    // Cut on a grapheme: no lone surrogate or half of an emoji sequence before the "…".
    const QString family = QString::fromUtf8("\U0001F468\u200D\U0001F469\u200D\U0001F467");
    QString emoji;
    while (emoji.size() < noteTextLimit + 40)
        emoji += family;
    const RenderedNote emojiCut = renderNote(emoji, plainStyle());
    QVERIFY(emojiCut.truncated);
    const QString plain = QTextDocumentFragment::fromHtml(emojiCut.html).toPlainText();
    QVERIFY(!plain.isEmpty());
    for (qsizetype i = 0; i < plain.size(); ++i) {
        if (plain.at(i).isHighSurrogate()) {
            QVERIFY(i + 1 < plain.size() && plain.at(i + 1).isLowSurrogate());
            ++i;
        } else {
            QVERIFY(!plain.at(i).isLowSurrogate());
        }
    }
    QVERIFY(plain.contains(QChar(0x200D))); // the sequences are whole, joiners kept
    // Pictures: the first noteImageLimit are drawn, the rest are their words.
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("ok.png"))));
    QString many;
    for (int i = 0; i < noteImageLimit + 5; ++i)
        many += QStringLiteral("![p%1](ok.png) ").arg(i);
    const RenderedNote pictures = renderNote(many, plainStyle(folder.path()));
    QCOMPARE(int(pictures.html.count(QStringLiteral("<img"))), noteImageLimit);
    QCOMPARE(pictures.droppedImages, 5);
    QVERIFY(pictures.html.contains(QStringLiteral("p%1").arg(noteImageLimit + 4)));
}

// A table's last cell and a reference definition's address take no line break written into them.
void NoteMarkdownTest::aTablesAndADefinitionsLinesAreNotBrokenIntoThem() {
    const QChar separator(0x2028);
    const QStringList notes{
        QStringLiteral("a | b\n--|--\n1 | 2\n3 | 4\n\nafter"),
        QStringLiteral("| a | b |\n|---|---|\n| 1 | 2 |\n| 3 | 4 |\n"),
        QStringLiteral("[label]: https://example.com/x\nnext line\n\n[go][label] and a paragraph\nof two lines"),
        QStringLiteral("[^1]: a footnote\nsecond line\n\ntext[^1]")};
    for (const QString &note : notes) {
        const RenderedNote drawn = renderNote(note, plainStyle());
        const QString plain = QTextDocumentFragment::fromHtml(drawn.html).toPlainText();
        QVERIFY2(!plain.contains(separator) || note.contains(QStringLiteral("two lines")), qPrintable(note));
        // Only the typed two-line paragraph keeps its break.
        if (!note.contains(QStringLiteral("two lines")))
            QVERIFY2(!drawn.html.contains(QStringLiteral("<br")), qPrintable(note + QLatin1Char('\n') + drawn.html));
    }
    // The table's cells are what was typed.
    const RenderedNote table = renderNote(notes.at(0), plainStyle());
    QVERIFY(table.html.contains(QStringLiteral("<table")));
    const QString plain = QTextDocumentFragment::fromHtml(table.html).toPlainText();
    QVERIFY(plain.contains(QStringLiteral("2")) && plain.contains(QStringLiteral("4")));
    QVERIFY(!plain.contains(QChar(0x2028)));
    // The rows after a paragraph still break where the person broke the line.
    QVERIFY(renderNote(QStringLiteral("one\ntwo\n\n| a |\n|---|\n| 1 |"), plainStyle()).html.contains(QStringLiteral("one<br")));
}

// The 40 px indent of a list is rewritten where the writer puts it (a style attribute); the same words typed in a note are text.
void NoteMarkdownTest::theListIndentIsRewrittenOnlyInStyles() {
    const RenderedNote list = renderNote(QStringLiteral("- one\n  - two\n"), plainStyle());
    QVERIFY2(list.html.contains(QStringLiteral("margin-left: 18px; -qt-list-indent: 0;")), qPrintable(list.html));
    QVERIFY(!list.html.contains(QRegularExpression(QStringLiteral("-qt-list-indent: [1-9]"))));
    const RenderedNote typed = renderNote(QStringLiteral("Write -qt-list-indent: 5; in the style and `-qt-list-indent: 7;` in code"), plainStyle());
    QVERIFY2(typed.html.contains(QStringLiteral("Write -qt-list-indent: 5; in the style")), qPrintable(typed.html));
    QVERIFY(typed.html.contains(QStringLiteral("-qt-list-indent: 7;")));
    QVERIFY(!typed.html.contains(QStringLiteral("margin-left: 7")));
    QVERIFY(!typed.html.contains(QStringLiteral("margin-left: 5")));
}

// What reorders or hides text is not drawn, the emoji joiner is, and a web address is shown in ASCII.
void NoteMarkdownTest::hiddenCharactersAreNotDrawn() {
    const QString bidi = QString::fromUtf8("safe\u202Etxt.exe\u202C \u2066x\u2069 \u200Bzero\u200E\u200F \uFEFFbom");
    const RenderedNote note = renderNote(bidi, plainStyle());
    const QString plain = QTextDocumentFragment::fromHtml(note.html).toPlainText();
    for (const char16_t c : {u'\u202E', u'\u202C', u'\u2066', u'\u2069', u'\u200B', u'\u200E', u'\u200F', u'\uFEFF'})
        QVERIFY2(!plain.contains(QChar(c)), qPrintable(QString::number(c, 16)));
    QVERIFY(plain.contains(QStringLiteral("safetxt.exe")));
    const RenderedNote joined = renderNote(QString::fromUtf8("\U0001F468\u200D\U0001F469"), plainStyle());
    QVERIFY(QTextDocumentFragment::fromHtml(joined.html).toPlainText().contains(QChar(0x200D)));
    NoteLink link;
    QVERIFY(classifyNoteLink(QString::fromUtf8("https://\u0430pple.com/a b"), link) == false); // a space is no address
    QVERIFY(classifyNoteLink(QString::fromUtf8("https://\u0430pple.com/%E2%80%AE"), link));
    QVERIFY2(link.address.startsWith(QStringLiteral("https://xn--")), qPrintable(link.address));
    QCOMPARE(link.href, QString::fromUtf8("https://\u0430pple.com/%E2%80%AE"));
}

// A picture comes only from the folder the caller names, which must be the workflow's own: a link in its place, or a file or a size the note may
// not show, is words.
void NoteMarkdownTest::aPictureNeedsAFolderOfItsOwnAndAReasonableSize() {
    QTemporaryDir parent;
    QVERIFY(writePicture(parent.filePath(QStringLiteral("flow.assets/ok.png"))));
    QVERIFY(writePicture(parent.filePath(QStringLiteral("other.png"))));
    QVERIFY(QFile::link(parent.filePath(QStringLiteral("flow.assets")), parent.filePath(QStringLiteral("linked.assets"))));
    const QString note = QStringLiteral("![x](ok.png)");
    QVERIFY(renderNote(note, plainStyle(parent.filePath(QStringLiteral("flow.assets")))).html.contains(QStringLiteral("<img")));
    // The folder given is itself a link (the way into another folder): none.
    QVERIFY(!renderNote(note, plainStyle(parent.filePath(QStringLiteral("linked.assets")))).html.contains(QStringLiteral("<img")));
    // A picture of the folder the workflow shares with others is out of reach of the one named.
    QVERIFY(!renderNote(QStringLiteral("![x](other.png)"), plainStyle(parent.filePath(QStringLiteral("flow.assets")))).html.contains(QStringLiteral("<img")));
    // A file named like a picture that is not one, and one too large in its dimensions: words.
    QFile fake(parent.filePath(QStringLiteral("flow.assets/fake.png")));
    QVERIFY(fake.open(QIODevice::WriteOnly));
    fake.write("not a picture");
    fake.close();
    const RenderedNote refused = renderNote(QStringLiteral("![a](fake.png)"), plainStyle(parent.filePath(QStringLiteral("flow.assets"))));
    QVERIFY(!refused.html.contains(QStringLiteral("<img")));
    QCOMPARE(refused.droppedImages, 1);
    QVERIFY(writePicture(parent.filePath(QStringLiteral("flow.assets/wide.png")), 17000, 2));
    QVERIFY(!renderNote(QStringLiteral("![a](wide.png)"), plainStyle(parent.filePath(QStringLiteral("flow.assets")))).html.contains(QStringLiteral("<img")));
}

// The Text item decodes what the html names at the picture's own size, so the html names a copy at the size it is drawn at (twice the width at
// most): a big file costs the Text item no more than a small one.
void NoteMarkdownTest::aPictureIsHeldAtTheSizeItIsDrawnAt() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("shot.png")), 3000, 2250)); // 6.75 million pixels, a few KB as a file
    const RenderedNote note = renderNote(QStringLiteral("![shot](shot.png)"), plainStyle(folder.path()));
    QCOMPARE(note.droppedImages, 0);
    static const QRegularExpression source(QStringLiteral("src=\"data:image/png;base64,([^\"]+)\""));
    const QRegularExpressionMatch match = source.match(note.html);
    QVERIFY2(match.hasMatch(), qPrintable(note.html.left(300)));
    const QImage held = QImage::fromData(QByteArray::fromBase64(match.captured(1).toLatin1()));
    QCOMPARE(held.width(), 464);   // twice the 232 it is drawn at
    QCOMPARE(held.height(), 348);
    QCOMPARE(note.imagePixels, qint64(464) * 348);
    QVERIFY(note.html.contains(QStringLiteral("width=\"232\"")));
    QVERIFY(note.html.contains(QStringLiteral("height=\"174\"")));
    QVERIFY2(note.html.size() < 200000, qPrintable(QString::number(note.html.size())));
    // A small picture is never made larger.
    QVERIFY(writePicture(folder.filePath(QStringLiteral("icon.png")), 40, 20));
    const QRegularExpressionMatch icon = source.match(renderNote(QStringLiteral("![i](icon.png)"), plainStyle(folder.path())).html);
    QVERIFY(icon.hasMatch());
    QCOMPARE(QImage::fromData(QByteArray::fromBase64(icon.captured(1).toLatin1())).size(), QSize(40, 20));
    // A very tall one is held within what one picture may cost, and drawn within a height (aTallPictureIsDrawnWithinAHeight).
    QVERIFY(writePicture(folder.filePath(QStringLiteral("tall.png")), 1200, 3000));
    const RenderedNote tall = renderNote(QStringLiteral("![t](tall.png)"), plainStyle(folder.path()));
    QVERIFY(tall.imagePixels <= noteImagePixelsPerPicture);
    QVERIFY(tall.imagePixels > 0);
}

// What a note, and a workflow's notes together, may make the Text item hold; past it a picture is its words. And a file that decodes to more
// than a picture may be is words without being decoded.
void NoteMarkdownTest::picturesStayWithinTheirPixelBudgets() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("a.png")), 1000, 1000)); // held at 464 x 464
    QString many;
    for (int i = 0; i < noteImageLimit; ++i)
        many += QStringLiteral("![p%1](a.png) ").arg(i);
    const RenderedNote note = renderNote(many, plainStyle(folder.path()));
    const qint64 each = qint64(464) * 464;
    QCOMPARE(int(note.html.count(QStringLiteral("<img"))), int(noteImagePixelsPerNote / each));
    QCOMPARE(note.droppedImages, noteImageLimit - int(noteImagePixelsPerNote / each));
    QVERIFY(note.imagePixels <= noteImagePixelsPerNote);
    // The share of the workflow that is left: one picture, then none.
    NoteStyle share = plainStyle(folder.path());
    share.pixelBudget = each + 1;
    const RenderedNote one = renderNote(many, share);
    QCOMPARE(int(one.html.count(QStringLiteral("<img"))), 1);
    share.pixelBudget = 0;
    QVERIFY(!renderNote(many, share).html.contains(QStringLiteral("<img")));
    // The first pictures in reading order are the ones drawn.
    QVERIFY(one.html.contains(QStringLiteral("p1]")) || !one.html.contains(QStringLiteral("[picture: p0]")));
    // One file past the decoded size a picture may have: words, though its file is a few KB.
    QVERIFY(writePicture(folder.filePath(QStringLiteral("huge.png")), 5000, 4000)); // 20 million pixels
    const RenderedNote huge = renderNote(QStringLiteral("![h](huge.png)"), plainStyle(folder.path()));
    QVERIFY(!huge.html.contains(QStringLiteral("<img")));
    QCOMPARE(huge.droppedImages, 1);
}

// A file is judged by what its bytes are: a picture of another kind with a picture's name is words.
void NoteMarkdownTest::aFileIsKnownByItsBytesNotItsName() {
    QTemporaryDir folder;
    QImage image(20, 20, QImage::Format_RGB32);
    image.fill(Qt::red);
    QVERIFY(image.save(folder.filePath(QStringLiteral("really-a-ppm.png")), "PPM"));
    const RenderedNote note = renderNote(QStringLiteral("![x](really-a-ppm.png)"), plainStyle(folder.path()));
    QVERIFY(!note.html.contains(QStringLiteral("<img")));
    QCOMPARE(note.droppedImages, 1);
}

// An entity is text only after the parser has read it: what is cleaned must be the document, not only the source.
void NoteMarkdownTest::anEntityCannotWriteAHiddenCharacter() {
    const RenderedNote note = renderNote(QStringLiteral("a&#x202E;b&#8238;c&#x200B;d&#x2028;e&#xFEFF;g&#x61C;h&#x2066;i&#x7;j&#xAD;k &#x200D;l"), plainStyle());
    const QString plain = QTextDocumentFragment::fromHtml(note.html).toPlainText();
    for (const char16_t c : {u'\u202E', u'\u200B', u'\u2028', u'\u2029', u'\uFEFF', u'\u061C', u'\u2066', u'\u0007', u'\u00AD'})
        QVERIFY2(!plain.contains(QChar(c)) && !note.html.contains(QChar(c)), qPrintable(QString::number(c, 16) + QLatin1Char(' ') + note.html));
    QVERIFY2(plain.contains(QStringLiteral("abcdeghijk")), qPrintable(plain));
    QVERIFY(plain.contains(QChar(0x200D))); // the joiner still spells words
    // A paragraph separator an entity writes is a paragraph break at most (the document's own), never the character itself.
    QVERIFY(!renderNote(QStringLiteral("a&#x2029;b"), plainStyle()).html.contains(QChar(0x2029)));
    // In a link's words, a heading, code and a picture's alt text as well.
    for (const QString &text : {QStringLiteral("[go&#x202E;x](https://example.com/)"), QStringLiteral("# head&#x200B;ing"),
                                QStringLiteral("`co&#x202E;de` and *em&#x200B;*"), QStringLiteral("![al&#x202E;t](missing.png)")}) {
        const RenderedNote other = renderNote(text, plainStyle());
        QVERIFY2(!other.html.contains(QChar(0x202E)) && !other.html.contains(QChar(0x200B)), qPrintable(text + QLatin1Char('\n') + other.html));
        for (const NoteLink &link : other.links)
            QVERIFY(!link.text.contains(QChar(0x202E)));
    }
    // The line breaks a person typed are still breaks.
    QVERIFY(renderNote(QStringLiteral("one\ntwo"), plainStyle()).html.contains(QStringLiteral("one<br")));
}

// Two linked pictures side by side, or a link before one, are one fragment of the document: each is still its own picture, and no marker
// character is drawn.
void NoteMarkdownTest::linkedPicturesSideBySideAreEachAPicture() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("a.png"))));
    QVERIFY(writePicture(folder.filePath(QStringLiteral("b.png"))));
    const QStringList notes{QStringLiteral("[![a](a.png)](node:gen)[![b](b.png)](node:gen)"),
                            QStringLiteral("[go](node:gen)[![b](b.png)](node:gen)"),
                            QStringLiteral("[![a](a.png)](https://example.com/)[![b](missing.png)](https://example.com/)")};
    for (const QString &text : notes) {
        const RenderedNote note = renderNote(text, plainStyle(folder.path()));
        const QRegularExpression privateUse(QStringLiteral("[\\x{E000}-\\x{F8FF}]"));
        QVERIFY2(!note.html.contains(privateUse) && !QTextDocumentFragment::fromHtml(note.html).toPlainText().contains(privateUse),
                 qPrintable(text + QLatin1Char('\n') + note.html));
        QVERIFY2(note.html.contains(QStringLiteral("<img")), qPrintable(text + QLatin1Char('\n') + note.html));
        QVERIFY2(!note.links.isEmpty(), qPrintable(text));
    }
    const RenderedNote two = renderNote(notes.at(0), plainStyle(folder.path()));
    QCOMPARE(int(two.html.count(QStringLiteral("<img"))), 2);
    QCOMPARE(two.droppedImages, 0);
    const RenderedNote mixed = renderNote(notes.at(2), plainStyle(folder.path()));
    QCOMPARE(int(mixed.html.count(QStringLiteral("<img"))), 1);
    QCOMPARE(mixed.droppedImages, 1);
    QVERIFY(mixed.html.contains(QStringLiteral("picture: b")));
}

// A linked picture typed in code is code: a fence, an indented block (after a blank line, where a paragraph is not running on), and a list
// item's own indented block. No marker is drawn in its place, and what was typed stays.
void NoteMarkdownTest::indentedCodeIsLeftAsTyped() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("a.png"))));
    const QRegularExpression privateUse(QStringLiteral("[\\x{E000}-\\x{F8FF}]"));
    const QString typed = QStringLiteral("[![a](a.png)](node:gen)");
    const QStringList notes{QStringLiteral("text\n\n    ") + typed, QStringLiteral("    ") + typed, QStringLiteral("text\n\n\t") + typed,
                            QStringLiteral("- item\n\n      ") + typed, QStringLiteral("```\n") + typed + QStringLiteral("\n```"),
                            QStringLiteral("# head\n    ") + typed};
    for (const QString &text : notes) {
        const RenderedNote note = renderNote(text, plainStyle(folder.path()));
        QVERIFY2(!note.html.contains(privateUse), qPrintable(text + QLatin1Char('\n') + note.html));
        const QString plain = QTextDocumentFragment::fromHtml(note.html).toPlainText();
        QVERIFY2(plain.contains(typed), qPrintable(text + QLatin1Char('\n') + plain));
        QVERIFY2(!note.html.contains(QStringLiteral("<img")), qPrintable(text));
    }
    // Indented four columns right after a paragraph line is the paragraph's own line, not code: the picture is a picture.
    const RenderedNote running = renderNote(QStringLiteral("text\n    ") + typed, plainStyle(folder.path()));
    QVERIFY2(running.html.contains(QStringLiteral("<img")), qPrintable(running.html));
    // And one in a list item's text, not in its code, is one.
    const RenderedNote item = renderNote(QStringLiteral("- item\n\n    ") + typed, plainStyle(folder.path()));
    QVERIFY2(item.html.contains(QStringLiteral("<img")), qPrintable(item.html));
}

// A hard break typed with two spaces or a backslash at the end of a line must not join the lines (`- a  \n  b` as `ab`), which it would if the
// clean of the parsed document dropped what the importer wrote for it. Measured: Qt's importer makes a block of it (a list item's second line
// is a new item), not a U+2028, so the clean's removal of U+2028 loses nothing; this test is the guard if that changes. An entity cannot write
// a separator either.
void NoteMarkdownTest::aHardBreakTheParserWritesIsKept() {
    for (const QString &text : {QStringLiteral("- alpha  \n  beta"), QStringLiteral("- alpha\\\n  beta"), QStringLiteral("1. alpha  \n   beta"),
                                QStringLiteral("para alpha  \nbeta"), QStringLiteral("> alpha  \n> beta"), QStringLiteral("alpha\\\nbeta"),
                                QStringLiteral("- one\n- alpha  \n  beta\n- three")}) {
        const RenderedNote note = renderNote(text, plainStyle());
        const QString plain = QTextDocumentFragment::fromHtml(note.html).toPlainText();
        QVERIFY2(plain.contains(QStringLiteral("alpha")) && plain.contains(QStringLiteral("beta")) && !plain.contains(QStringLiteral("alphabeta")),
                 qPrintable(text + QLatin1Char('\n') + plain + QLatin1Char('\n') + note.html));
        QVERIFY2(!note.html.contains(QChar(0x2028)), qPrintable(note.html));
    }
    // An entity cannot write one: it is nothing, as the other hidden characters are.
    const RenderedNote entity = renderNote(QStringLiteral("a&#x2028;b &#8232;c"), plainStyle());
    QVERIFY2(!entity.html.contains(QStringLiteral("<br")), qPrintable(entity.html));
    QVERIFY(QTextDocumentFragment::fromHtml(entity.html).toPlainText().contains(QStringLiteral("ab c")));
}

// A numeric reference to a private-use character is decoded by the parser after the source was cleaned of them, so it would write one of our
// markers (a linked picture's, a hard break's). It is U+FFFD instead.
void NoteMarkdownTest::anEntityCannotWriteOurMarkers() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("a.png"))));
    const QRegularExpression privateUse(QStringLiteral("[\\x{E000}-\\x{F8FF}]"));
    // The first linked picture of the note is marker U+E000: a link that says it by entity before it must stay words, not the picture.
    for (const QString &reference : {QStringLiteral("&#xE000;"), QStringLiteral("&#57344;"), QStringLiteral("&#xe000;"), QStringLiteral("&#x0E000;"),
                                     QStringLiteral("&#XE000;")}) {
        const RenderedNote note = renderNote(QStringLiteral("[%1](https://example.com/x) [![a](a.png)](https://example.com/y)").arg(reference),
                                             plainStyle(folder.path()));
        QCOMPARE(int(note.html.count(QStringLiteral("<img"))), 1);
        QVERIFY2(!note.html.contains(privateUse), qPrintable(reference + QLatin1Char('\n') + note.html));
        QVERIFY2(note.html.contains(QChar(0xFFFD)), qPrintable(reference));
        QCOMPARE(note.links.size(), 2);
        QCOMPARE(note.links.at(0).text, QString(QChar(0xFFFD)));
    }
    // The hard break's own mark, and the ends of the range, in the middle of a paragraph.
    for (const QString &reference : {QStringLiteral("&#xF8FF;"), QStringLiteral("&#63743;"), QStringLiteral("&#xE03F;"), QStringLiteral("&#xE040;"),
                                     QStringLiteral("&#xE001;")}) {
        const RenderedNote note = renderNote(QStringLiteral("a%1b").arg(reference), plainStyle(folder.path()));
        QVERIFY2(!note.html.contains(privateUse) && !note.html.contains(QStringLiteral("<br")), qPrintable(reference + QLatin1Char('\n') + note.html));
        QVERIFY2(note.html.contains(QChar(0xFFFD)), qPrintable(reference));
    }
    // Just outside the range they are the characters they name.
    QVERIFY(renderNote(QStringLiteral("a&#xF900;b&#xDFFF;c"), plainStyle()).html.contains(QChar(0xF900)));
    // A typed private-use character was already removed from the source, as before.
    QVERIFY(!renderNote(QString::fromUtf8("abc"), plainStyle()).html.contains(privateUse));
}

// A picture is drawn within a height as well as a width, so a thin file cannot make a note thousands of pixels tall.
void NoteMarkdownTest::aTallPictureIsDrawnWithinAHeight() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("strip.png")), 232, 16384));
    QVERIFY(writePicture(folder.filePath(QStringLiteral("portrait.png")), 1200, 3000));
    static const QRegularExpression height(QStringLiteral("height=\"([0-9.]+)\""));
    static const QRegularExpression width(QStringLiteral("width=\"([0-9.]+)\""));
    const RenderedNote strip = renderNote(QStringLiteral("![s](strip.png)"), plainStyle(folder.path()));
    QVERIFY2(strip.html.contains(QStringLiteral("<img")), qPrintable(strip.html));
    QVERIFY2(height.match(strip.html).captured(1).toDouble() <= 2 * 232, qPrintable(strip.html));
    QVERIFY(width.match(strip.html).captured(1).toDouble() > 0);
    QVERIFY2(strip.imagePixels < 100000, qPrintable(QString::number(strip.imagePixels))); // held at 2x the drawn size, not 464 x 32768
    // The ratio is kept: the portrait is made smaller as a whole.
    const RenderedNote portrait = renderNote(QStringLiteral("![p](portrait.png)"), plainStyle(folder.path()));
    const double h = height.match(portrait.html).captured(1).toDouble();
    const double w = width.match(portrait.html).captured(1).toDouble();
    QVERIFY2(h <= 464.01 && qAbs(w / h - 1200.0 / 3000.0) < 0.01, qPrintable(portrait.html));
    // Where a note is drawn wider (a template's details) the cap is 600 px.
    NoteStyle wide = plainStyle(folder.path());
    wide.maxImageWidth = 1200;
    const RenderedNote details = renderNote(QStringLiteral("![p](portrait.png)"), wide);
    QCOMPARE(int(height.match(details.html).captured(1).toDouble()), noteImageMaxHeight);
}

// A file is decoded when the cache does not have it (its path, size, modified time and the width it is drawn at) and then not again: not by
// the next drawing, a keystroke, a focus, another look, nor by another note naming it.
void NoteMarkdownTest::aPictureIsDecodedOnlyWhenTheCacheHasNotGotIt() {
    QTemporaryDir folder;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("a.png")), 600, 400));
    const int start = notePictureDecodes();
    NoteStyle style = plainStyle(folder.path());
    QVERIFY(renderNote(QStringLiteral("![a](a.png)"), style).html.contains(QStringLiteral("<img")));
    QCOMPARE(notePictureDecodes(), start + 1);
    // Typing after it, another look, the keys on a link, the same file named four times, another note of the workflow: nothing decodes.
    QString typed = QStringLiteral("![a](a.png) [x](https://example.com/)");
    for (int i = 0; i < 20; ++i) {
        typed += QLatin1Char('x');
        style.focusedLink = i % 2 - 1;
        style.textPx = 12 + i % 3;
        QVERIFY(renderNote(typed + QStringLiteral(" ![b](a.png) ![c](a.png) ![d](a.png)"), style).html.contains(QStringLiteral("<img")));
    }
    QCOMPARE(notePictureDecodes(), start + 1);
    // Another width to draw at is another picture; the same file changed is another picture; each once.
    style.maxImageWidth = 100;
    QVERIFY(renderNote(QStringLiteral("![a](a.png)"), style).html.contains(QStringLiteral("<img")));
    QVERIFY(renderNote(QStringLiteral("![a](a.png) again"), style).html.contains(QStringLiteral("<img")));
    QCOMPARE(notePictureDecodes(), start + 2);
    style.maxImageWidth = 232;
    QVERIFY(writePicture(folder.filePath(QStringLiteral("a.png")), 610, 400));
    QVERIFY(renderNote(QStringLiteral("![a](a.png)"), style).html.contains(QStringLiteral("<img")));
    QVERIFY(renderNote(QStringLiteral("![a](a.png) ![a](a.png)"), style).html.contains(QStringLiteral("<img")));
    QCOMPARE(notePictureDecodes(), start + 3);
    // A file that may not be shown is looked at once as well (not read again at each drawing), and costs no decode.
    QFile fake(folder.filePath(QStringLiteral("fake.png")));
    QVERIFY(fake.open(QIODevice::WriteOnly));
    fake.write("not a picture");
    fake.close();
    for (int i = 0; i < 5; ++i)
        QVERIFY(!renderNote(QStringLiteral("![f](fake.png) ").repeated(i + 1), style).html.contains(QStringLiteral("<img")));
    QCOMPARE(notePictureDecodes(), start + 3);
}

// The decoder's pixels are one budget for a workflow, spent only by a file the cache does not have; a hit costs none of it, and a picture past
// the budget is words (and is shown once the budget is there: it is not a fact about the file).
void NoteMarkdownTest::theDecoderHasOneBudgetAndAHitCostsNone() {
    QTemporaryDir folder;
    constexpr int side = 3000; // 9 million pixels: the largest a file may have is 10
    QVERIFY(writePicture(folder.filePath(QStringLiteral("p0.png")), side, side));
    const int files = int(noteImageSourcePixelsPerWorkflow / (qint64(side) * side)) + 1; // one more than the budget holds
    QString text;
    for (int i = 0; i < files; ++i) {
        if (i > 0)
            QVERIFY(QFile::copy(folder.filePath(QStringLiteral("p0.png")), folder.filePath(QStringLiteral("p%1.png").arg(i))));
        text += QStringLiteral("![p%1](p%1.png) ").arg(i);
    }
    QVERIFY(files <= noteImageLimit);
    NoteStyle style = plainStyle(folder.path());
    style.maxImageWidth = 20; // so what the Text item may hold is not what stops it here
    qint64 left = noteImageSourcePixelsPerWorkflow;
    style.sourcePixelsLeft = &left;
    const int start = notePictureDecodes();
    const RenderedNote first = renderNote(text, style);
    QCOMPARE(int(first.html.count(QStringLiteral("<img"))), files - 1);
    QCOMPARE(first.droppedImages, 1);
    QCOMPARE(notePictureDecodes(), start + files - 1);
    QCOMPARE(left, noteImageSourcePixelsPerWorkflow - qint64(files - 1) * side * side);
    // Drawn again, and by another note: the hits are free, the one past the budget is words again, nothing decodes.
    const qint64 spent = left;
    QCOMPARE(int(renderNote(text, style).html.count(QStringLiteral("<img"))), files - 1);
    QCOMPARE(int(renderNote(text + QStringLiteral("more"), style).html.count(QStringLiteral("<img"))), files - 1);
    QCOMPARE(left, spent);
    left = 0; // nothing left at all: the files the cache has are still shown
    QCOMPARE(int(renderNote(text + QStringLiteral("again"), style).html.count(QStringLiteral("<img"))), files - 1);
    QCOMPARE(notePictureDecodes(), start + files - 1);
    // The budget came back (another workflow opened): the picture that was words is decoded and shown.
    left = noteImageSourcePixelsPerWorkflow;
    QCOMPARE(int(renderNote(text + QStringLiteral("last"), style).html.count(QStringLiteral("<img"))), files);
    QCOMPARE(notePictureDecodes(), start + files);
    // A file over the per-file cap is words and costs no decode, however the budget stands.
    QVERIFY(writePicture(folder.filePath(QStringLiteral("big.png")), 4000, 2600)); // 10.4 million pixels
    QVERIFY(!renderNote(QStringLiteral("![b](big.png)"), style).html.contains(QStringLiteral("<img")));
    QCOMPARE(notePictureDecodes(), start + files);
}

// The cache holds a number of bytes and drops what was used least recently when a picture does not fit.
void NoteMarkdownTest::theCacheDropsTheLeastRecentlyUsedByBytes() {
    clearNotePictureCache();
    QTemporaryDir folder;
    QStringList paths;
    for (const QString &name : {QStringLiteral("a.png"), QStringLiteral("b.png"), QStringLiteral("c.png")}) {
        QImage image(120, 120, QImage::Format_RGB32);
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x)
                image.setPixel(x, y, 0xff000000u | (QRandomGenerator::global()->generate() & 0xffffffu));
        QVERIFY(image.save(folder.filePath(name)));
        paths << QFileInfo(folder.filePath(name)).canonicalFilePath();
    }
    qint64 left = noteImageSourcePixelsPerWorkflow;
    const int start = notePictureDecodes();
    for (const QString &path : paths)
        QVERIFY(!notePicture(path, 120, left).png.isEmpty()); // held at its own size (twice the width drawn is more than it has)
    QCOMPARE(notePictureDecodes(), start + 3);
    QVERIFY(!notePicture(paths.at(0), 120, left).png.isEmpty()); // a is the newest, then c, then b the oldest
    QCOMPARE(notePictureDecodes(), start + 3);
    const qint64 all = notePictureCacheCost();
    QVERIFY(all > 3 * 20000); // noise: tens of KB each
    setNotePictureCacheLimit(all - 1);
    QVERIFY(notePictureCacheCost() <= all - 1);
    QVERIFY(!notePicture(paths.at(0), 120, left).png.isEmpty()); // still there
    QVERIFY(!notePicture(paths.at(2), 120, left).png.isEmpty());
    QCOMPARE(notePictureDecodes(), start + 3);
    QVERIFY(!notePicture(paths.at(1), 120, left).png.isEmpty()); // b was the one dropped: decoded again
    QCOMPARE(notePictureDecodes(), start + 4);
    QVERIFY(notePictureCacheCost() <= all - 1);
    setNotePictureCacheLimit(notePictureCacheBytes);
    clearNotePictureCache();
    QCOMPARE(notePictureCacheCost(), qint64(0));
}

QTEST_MAIN(NoteMarkdownTest)
#include "test_note_markdown.moc"
