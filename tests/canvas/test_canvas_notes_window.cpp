// Notes in the real window (Main.qml, offscreen; spec 4.5, docs/canvas-look.md 10): a comment is drawn as Markdown, the keyboard reaches
// a note and its links, a link says where it goes before it is followed, and the text window writes a note with its preview.
//
// FUGUE_SHOT_DIR=<folder> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>] [FUGUE_SHOT_RTL=1] takes the pictures (skipped otherwise).

#include <QJsonArray>
#include <QJsonObject>
#include <QQuickStyle>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"

using namespace canvas_test;
using namespace fugue;

namespace {

const char *board = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [40, 220], "title": "Prompt"}, "gen": {"pos": [380, 200]}, "save": {"pos": [720, 240]}},
             "frames": [{"id": "inputs", "title": "Inputs", "rect": [20, 180, 300, 200], "nodes": ["prompt"]}],
             "comments": [{"id": "c1", "text": "# How to use\n\n1. Write what you want in [Prompt](node:prompt).\n2. Press **Run** and wait for the picture.\n\n- Fewer steps is faster\n- *More* steps is finer\n\nSet `steps` to 8 for a draft, or read [the model card](https:\/\/example.com\/card).\n\nSee the [Inputs stage](frame:inputs).",
                           "pos": [20, -80], "size": [330, 0]}],
             "view": {"center": [420, 200], "zoom": 1}}
})";

QQuickItem *noteItem(App &app, const QString &id) { return item(app.window->contentItem(), "note_" + id); }

QQuickItem *shown(QQuickItem *from, const QString &name) {
    QQuickItem *found = item(from, name);
    return found && found->isVisible() ? found : nullptr;
}

void type(App &app, const char *text) {
    for (const char *c = text; *c; ++c) {
        if (*c == '\n')
            QTest::keyClick(app.window, Qt::Key_Return);
        else
            QTest::keyClick(app.window, *c);
    }
}

} // namespace

class TestCanvasNotesWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void aCommentIsDrawnAsMarkdown() {
        App app(load(board));
        QVERIFY(app.open());
        QQuickItem *note = noteItem(app, "c1");
        QVERIFY(note);
        QQuickItem *text = item(note, "noteText");
        QVERIFY(text);
        const QString html = text->property("text").toString();
        QVERIFY2(html.contains("<h1"), qPrintable(html));
        QVERIFY(html.contains("<ol"));
        QVERIFY(html.contains("href=\"node:prompt\""));
        QCOMPARE(text->property("textFormat").toInt(), int(Qt::RichText));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Nothing but a followed link leaves the canvas: drawing, hovering and selecting open nothing.
    void aWebLinkOpensOnlyWhenFollowed() {
        App app(load(board));
        QVERIFY(app.open());
        QQuickItem *text = item(noteItem(app, "c1"), "noteText");
        QVERIFY(app.openedUrls.isEmpty());
        QVERIFY(app.openedUrls.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(text, "linkActivated", Q_ARG(QString, "https://example.com/card")));
        QCOMPARE(app.openedUrls, QList<QUrl>{QUrl("https://example.com/card")});
        // A link a note may not carry does nothing, even when something asks.
        QVERIFY(QMetaObject::invokeMethod(text, "linkActivated", Q_ARG(QString, "file:///etc/passwd")));
        QVERIFY(QMetaObject::invokeMethod(text, "linkActivated", Q_ARG(QString, "https://user@example.com/")));
        QCOMPARE(app.openedUrls.size(), 1);
        // A node link selects the node.
        QVERIFY(QMetaObject::invokeMethod(text, "linkActivated", Q_ARG(QString, "node:gen")));
        QCOMPARE(app.model.selectedIds(), QStringList{"gen"});
    }

    // The keys, with the canvas focused and no mouse: select the note, Tab to a link, the pill names where it goes, Enter follows it.
    void theKeyboardReachesTheNoteAndItsLinks() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        QVERIFY(app.model.selectedNote().isEmpty());
        QTest::keyClick(app.window, Qt::Key_BracketRight, Qt::AltModifier);
        QCOMPARE(app.model.selectedNote(), QString("c1"));
        QQuickItem *tip = item(noteItem(app, "c1"), "noteLinkTip");
        QVERIFY(tip);
        QVERIFY(!tip->isVisible());
        QQuickItem *words = item(tip, "noteLinkTipText");
        QVERIFY(words);
        QTest::keyClick(app.window, Qt::Key_Tab);
        QCOMPARE(app.model.noteLink(), 0);
        QTRY_VERIFY(tip->isVisible());
        QCOMPARE(words->property("text").toString(), QString("Go to Prompt"));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(words->property("text").toString(), QString("Open https://example.com/card in the browser"));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_COMPARE(words->property("text").toString(), QString("Go to Inputs"));
        QTest::keyClick(app.window, Qt::Key_Tab); // round
        QCOMPARE(app.model.noteLink(), 0);
        QTest::keyClick(app.window, Qt::Key_Tab, Qt::ShiftModifier); // and back
        QCOMPARE(app.model.noteLink(), 2);
        QTest::keyClick(app.window, Qt::Key_Tab, Qt::ShiftModifier);
        QCOMPARE(app.model.noteLink(), 1);
        QTest::keyClick(app.window, Qt::Key_Return);
        QCOMPARE(app.openedUrls, QList<QUrl>{QUrl("https://example.com/card")});
        QCOMPARE(app.model.selectedNote(), QString("c1")); // following a web link leaves the note as it was
        // Enter on the Frame link selects the Frame's nodes, and the note's keys end with the note's selection.
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTest::keyClick(app.window, Qt::Key_Return);
        QCOMPARE(app.model.selectedIds(), QStringList{"prompt"});
        // With no note selected, Tab is the node search again.
        QVERIFY(app.model.selectedNote().isEmpty());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(shown(app.window->contentItem(), "searchField") || shown(app.window->contentItem(), "nodeSearch"));
    }

    // A selected note with no link has no link to move to, so Tab is what it is on the canvas: the node search.
    void tabIsTheNodeSearchWhileTheSelectedNoteHasNoLink() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        const QString id = app.model.addNote(0, 0);
        app.model.typeNote(id, "Nothing to follow here");
        app.model.endNoteEdit();
        app.model.selectNote(id);
        QVERIFY(!app.model.noteHasLinks());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(shown(app.window->contentItem(), "searchField") || shown(app.window->contentItem(), "nodeSearch"));
        QCOMPARE(app.model.noteLink(), -1);
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!shown(app.window->contentItem(), "searchField") && !shown(app.window->contentItem(), "nodeSearch"));
        // The same note once it has a link: Tab moves to it, and the search stays closed.
        app.canvas->forceActiveFocus();
        app.model.typeNote(id, "See [Prompt](node:prompt)");
        app.model.endNoteEdit();
        app.model.selectNote(id);
        QVERIFY(app.model.noteHasLinks());
        QTest::keyClick(app.window, Qt::Key_Tab);
        QCOMPARE(app.model.noteLink(), 0);
    }

    // The window's New canvas… key still works with a note selected (the notes' own keys are others).
    void newCanvasKeyIsStillTheWindowsOnTheCanvas() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        app.model.selectNote("c1");
        QCOMPARE(app.commands.ownerOf("Ctrl+Alt+N"), QString("canvas.new"));
        QTest::keyClick(app.window, Qt::Key_N, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(app.window->findChild<QObject *>("newCanvasDialog"));
        QCOMPARE(app.model.selectedNote(), QString("c1")); // the key did not step to another note
    }

    // Right to left, the text window's note mode: the scroll bar is on the left edge, and the text starts clear of it, in the editor and the preview.
    void inRightToLeftTheTextKeepsClearOfTheScrollBar() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        QString long_;
        for (int i = 0; i < 60; ++i)
            long_ += QString("line %1 of a long note\n\n").arg(i);
        app.model.typeNote("c1", long_);
        app.model.endNoteEdit();
        app.model.selectNote("c1");
        QTest::keyClick(app.window, Qt::Key_T, Qt::AltModifier);
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = shown(app.window->contentItem(), "textArea")) != nullptr);
        QQuickItem *preview = shown(app.window->contentItem(), "textPreviewText");
        QVERIFY(preview);
        QTRY_VERIFY(area->width() > 0);
        QQuickItem *previewBox = preview->parentItem(); // the NoteText the preview's Text is in
        QCOMPARE(area->x(), 0.0);
        QCOMPARE(previewBox->x(), 0.0);
        QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_VERIFY(area->x() > 0);
        QTRY_VERIFY(previewBox->x() > 0);
        QCOMPARE(area->x(), item(area->parentItem()->parentItem(), "fugueScrollBar")->width());
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        QTRY_COMPARE(area->x(), 0.0);
    }

    // Alt+T on a selected note opens the text window on its Markdown; each key writes the comment, the note and the preview follow, Escape
    // keeps the text, and the whole visit is one undo step.
    void theTextWindowWritesTheNoteAndPreviewsIt() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        app.model.selectNote("c1");
        const int steps = app.model.undoStack()->count();
        QTest::keyClick(app.window, Qt::Key_T, Qt::AltModifier);
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = shown(app.window->contentItem(), "textArea")) != nullptr);
        QTRY_VERIFY(area->hasActiveFocus());
        QCOMPARE(area->property("text").toString(), app.model.noteText("c1"));
        QCOMPARE(shown(app.window->contentItem(), "textTitle")->property("text").toString(), QString("Note"));
        QQuickItem *preview = shown(app.window->contentItem(), "textPreviewText");
        QVERIFY(preview);
        QVERIFY(preview->property("text").toString().contains("<h1"));
        QTest::keyClick(app.window, Qt::Key_End, Qt::ControlModifier);
        type(app, "\n\n## Added");
        QVERIFY(app.model.noteText("c1").endsWith("## Added"));
        QTRY_VERIFY(item(noteItem(app, "c1"), "noteText")->property("text").toString().contains("Added"));
        QVERIFY(preview->property("text").toString().contains("Added"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!shown(app.window->contentItem(), "textArea"));
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QVERIFY(app.model.noteText("c1").endsWith("## Added"));
        app.model.undo();
        QVERIFY(!app.model.noteText("c1").contains("Added"));
    }

    // Shift+N adds a note at the pointer and opens its text; Delete removes the selected note, and undo brings it back.
    void aNoteIsAddedAndDeletedByKeys() {
        App app(load(board));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_N, Qt::ShiftModifier);
        QTRY_VERIFY(app.model.hasNote("c2"));
        QCOMPARE(app.model.selectedNote(), QString("c2"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = shown(app.window->contentItem(), "textArea")) != nullptr);
        QTRY_VERIFY(area->hasActiveFocus());
        type(app, "Steps: 8");
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!shown(app.window->contentItem(), "textArea"));
        QCOMPARE(app.model.noteText("c2"), QString("Steps: 8"));
        app.canvas->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Delete);
        QVERIFY(!app.model.hasNote("c2"));
        QVERIFY(app.model.hasNote("c1"));
        app.model.undo();
        QVERIFY(app.model.hasNote("c2"));
    }

    // A click selects a note, a drag moves it as one step, a double-click writes in it and a right-click offers its menu.
    void theMouseSelectsMovesAndOpensANote() {
        App app(load(board));
        QVERIFY(app.open());
        QQuickItem *note = noteItem(app, "c1");
        QVERIFY(note);
        const QPointF inside(note->width() - 20, note->height() / 2); // clear of the text's own links
        const QPoint from = note->mapToScene(inside).toPoint();
        QTest::mouseClick(app.window, Qt::LeftButton, {}, from);
        QCOMPARE(app.model.selectedNote(), QString("c1"));
        app.drag(Qt::LeftButton, from, from + QPoint(40, 30));
        QTRY_COMPARE(app.model.comments().first().toMap().value("x").toReal(), 60.0);
        QCOMPARE(app.model.comments().first().toMap().value("y").toReal(), -50.0);
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, noteItem(app, "c1")->mapToScene(inside).toPoint());
        QTRY_VERIFY(shown(app.window->contentItem(), "textArea"));
    }

    // FUGUE_SHOT_DIR: the canvas with the Markdown note, a link's pill, and the text window with its preview.
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        App app(load(board), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12});
        QVERIFY(app.open());
        app.window->resize(1100, 640);
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/note-" + tag + ".png"));
        app.canvas->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_BracketRight, Qt::AltModifier);
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/note-selected-" + tag + ".png"));
        QTest::keyClick(app.window, Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(shown(app.window->contentItem(), "textArea"));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/note-window-" + tag + ".png"));
    }
};

QTEST_MAIN(TestCanvasNotesWindow)
#include "test_canvas_notes_window.moc"
