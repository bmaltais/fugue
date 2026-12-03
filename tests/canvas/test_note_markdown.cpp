// Markdown notes (spec 4.5 `comments`): what a note's text becomes, and what a hostile one cannot make it do. A template's notes are
// written by a stranger, so each safety rule has a test that feeds it the attack: raw HTML, a picture from the network, a link to a
// local file, a path out of the template's folder.

#include <QDir>
#include <QFile>
#include <QImage>
#include <QTemporaryDir>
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

QTEST_MAIN(NoteMarkdownTest)
#include "test_note_markdown.moc"
