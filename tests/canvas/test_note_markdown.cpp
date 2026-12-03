// Markdown notes (spec 4.5 `comments`): what a note's text becomes, and what a hostile one cannot make it do. A template's notes are
// written by a stranger, so each safety rule has a test that feeds it the attack: raw HTML, a picture from the network, a link to a
// local file, a path out of the template's folder.

#include <QDir>
#include <QFile>
#include <QImage>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTextDocumentFragment>
#include <QtTest>

#include "canvas/note_markdown.h"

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
    const QString url = QUrl::fromLocalFile(QDir(folder.path()).canonicalPath() + QStringLiteral("/inputs/ok.png")).toString();
    QVERIFY2(note.html.contains(QStringLiteral("<img src=\"%1\"").arg(url)), qPrintable(note.html));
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

QTEST_MAIN(NoteMarkdownTest)
#include "test_note_markdown.moc"
