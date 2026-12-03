// Notes on the canvas model (spec 4.5 `comments`): adding, writing, moving and deleting them as undo steps, the links in them, and
// what a link may do. A note's text is untrusted (a template's), so the one thing a link may do outside the canvas, open a web address,
// is checked here to need a followed link and to be only http or https.

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QUndoStack>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

Document document(const char *json) {
    const Result<Document> loaded = Document::load(QByteArray(json));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// prompt -> gen in a Frame "f1" (Inputs); a note with three links and one more note.
const char *workflow = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [0, 100], "title": "Prompt"}, "gen": {"pos": [300, 80]}, "save": {"pos": [640, 120]}},
             "frames": [{"id": "f1", "title": "Inputs", "rect": [-20, 60, 200, 200], "nodes": ["prompt"]}],
             "comments": [
               {"id": "c1", "text": "# How to use\n\nWrite in [Prompt](node:prompt), see [Inputs](frame:f1) and [the card](https:\/\/example.com\/card).", "pos": [0, -200], "size": [240, 0]},
               {"id": "c2", "text": "Nothing to follow here", "pos": [400, -200], "size": [240, 0]}]}
})";

} // namespace

class TestCanvasNotes : public QObject {
    Q_OBJECT
    Registry m_registry;

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(m_registry); }

    void aNoteIsAddedWrittenAndUndoneAsSteps() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        const int steps = canvas.undoStack()->count();
        const QString id = canvas.addNote(120, 340);
        QCOMPARE(id, QString("c3"));
        QCOMPARE(canvas.selectedNote(), id);
        QVERIFY(canvas.selectedIds().isEmpty());
        QCOMPARE(canvas.undoStack()->count(), steps + 1);
        // Typing is one step for the whole visit, however many keys.
        canvas.typeNote(id, "H");
        canvas.typeNote(id, "He");
        canvas.typeNote(id, "# Hello");
        canvas.endNoteEdit();
        QCOMPARE(canvas.undoStack()->count(), steps + 2);
        QCOMPARE(canvas.noteText(id), QString("# Hello"));
        canvas.undo();
        QCOMPARE(canvas.noteText(id), QString());
        canvas.undo();
        QVERIFY(!canvas.hasNote(id));
        QVERIFY2(canvas.selectedNote().isEmpty(), "an undone note is not selected");
        canvas.redo();
        canvas.redo();
        QCOMPARE(canvas.noteText(id), QString("# Hello"));
        // It is in the file, where a person or a template would write it.
        const QJsonObject saved = QJsonDocument::fromJson(canvas.document().save()).object().value("layout").toObject();
        QCOMPARE(saved.value("comments").toArray().size(), 3);
    }

    void anotherEditEndsTheTypingStep() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        const QString id = canvas.addNote(0, 0);
        const int steps = canvas.undoStack()->count();
        canvas.typeNote(id, "one");
        canvas.moveNote("c2", 10, 10); // another edit: the typing is a step of its own, then the move
        QCOMPARE(canvas.undoStack()->count(), steps + 2);
        canvas.typeNote(id, "one two");
        canvas.endNoteEdit();
        QCOMPARE(canvas.undoStack()->count(), steps + 3);
    }

    void aNoteMovesAndIsDeleted() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        canvas.moveNote("c2", 10.4, 20.6);
        const QVariantMap moved = canvas.comments().at(1).toMap();
        QCOMPARE(moved.value("x").toReal(), 10.0);
        QCOMPARE(moved.value("y").toReal(), 21.0);
        canvas.selectNote("c2");
        canvas.deleteNote("c2");
        QCOMPARE(canvas.comments().size(), 1);
        QVERIFY(canvas.selectedNote().isEmpty());
        canvas.undo();
        QCOMPARE(canvas.comments().size(), 2);
    }

    void selectingANodeAndSelectingANoteExcludeEachOther() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        canvas.select({"gen"});
        canvas.selectNote("c1");
        QCOMPARE(canvas.selectedNote(), QString("c1"));
        QVERIFY(canvas.selectedIds().isEmpty());
        canvas.select({"gen"});
        QVERIFY(canvas.selectedNote().isEmpty());
        QCOMPARE(canvas.selectedIds(), QStringList{"gen"});
        canvas.selectNote("c2");
        canvas.select({});
        QVERIFY(canvas.selectedNote().isEmpty());
        canvas.selectNote("missing");
        QVERIFY(canvas.selectedNote().isEmpty());
    }

    // The keyboard reaches a note and each of its links without the mouse: next note, Tab round the links, Enter.
    void theKeysReachANoteAndItsLinks() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        QStringList opened;
        canvas.setOpenUrl([&opened](const QUrl &url) { opened << url.toString(); });
        QSignalSpy edit(&canvas, &CanvasModel::noteEditRequested);
        QSignalSpy view(&canvas, &CanvasModel::viewMoveRequested);

        canvas.stepNote(1);
        QCOMPARE(canvas.selectedNote(), QString("c1"));
        QVERIFY2(view.count() >= 1, "the note is brought into view");
        QCOMPARE(canvas.noteLink(), -1);
        QVERIFY(canvas.stepNoteLink(1));
        QCOMPARE(canvas.noteLink(), 0);
        QVERIFY(canvas.stepNoteLink(1));
        QVERIFY(canvas.stepNoteLink(1));
        QCOMPARE(canvas.noteLink(), 2);
        QVERIFY(canvas.stepNoteLink(1));
        QCOMPARE(canvas.noteLink(), 0); // round
        QVERIFY(canvas.stepNoteLink(-1));
        QCOMPARE(canvas.noteLink(), 2);
        // Enter on the web link opens it; on the node link it selects the node.
        canvas.activateNote();
        QCOMPARE(opened, QStringList{"https://example.com/card"});
        canvas.stepNote(1); // c2: no links, Enter asks for the text window
        QCOMPARE(canvas.selectedNote(), QString("c2"));
        QVERIFY(!canvas.stepNoteLink(1));
        canvas.activateNote();
        QCOMPARE(edit.count(), 1);
        QCOMPARE(edit.takeFirst().at(0).toString(), QString("c2"));
        canvas.stepNote(-1);
        QCOMPARE(canvas.selectedNote(), QString("c1"));
        QVERIFY(canvas.stepNoteLink(1));
        canvas.activateNote();
        QCOMPARE(canvas.selectedIds(), QStringList{"prompt"});
        QVERIFY(canvas.selectedNote().isEmpty());
    }

    void aNodeLinkSelectsTheNodeAndShowsIt() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        QSignalSpy view(&canvas, &CanvasModel::viewMoveRequested);
        QVERIFY(canvas.followNoteLink("node:gen"));
        QCOMPARE(canvas.selectedIds(), QStringList{"gen"});
        QCOMPARE(view.count(), 1);
        QVERIFY(!canvas.followNoteLink("node:nothing"));
        QCOMPARE(canvas.selectedIds(), QStringList{"gen"});
        const QVariantMap info = canvas.noteLinkInfo("node:prompt");
        QCOMPARE(info.value("tip").toString(), QString("Go to Prompt"));
        QVERIFY(canvas.noteLinkInfo("node:nothing").value("exists").toBool() == false);
    }

    void aFrameLinkSelectsItsNodesAndShowsTheFrame() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        QSignalSpy view(&canvas, &CanvasModel::viewMoveRequested);
        QVERIFY(canvas.followNoteLink("frame:f1"));
        QCOMPARE(canvas.selectedIds(), QStringList{"prompt"});
        QCOMPARE(view.count(), 1);
        QCOMPARE(canvas.view().value("center").toList().at(0).toReal(), 80.0); // the Frame's middle: -20 + 200 / 2
        QCOMPARE(canvas.view().value("center").toList().at(1).toReal(), 160.0);
        QVERIFY(!canvas.followNoteLink("frame:none"));
        QCOMPARE(canvas.noteLinkInfo("frame:f1").value("tip").toString(), QString("Go to Inputs"));
    }

    // A web link opens only when it is followed, only http and https, and nothing else leaves the canvas.
    void onlyAFollowedWebLinkOpensAndOnlyHttp() {
        CanvasModel canvas(&m_registry);
        QStringList opened;
        canvas.setOpenUrl([&opened](const QUrl &url) { opened << url.toString(); });
        canvas.setDocument(document(workflow));
        // Reading, selecting, hovering (noteLinkInfo) and drawing never open anything.
        canvas.selectNote("c1");
        const QVariantMap drawn = canvas.renderNote(canvas.noteText("c1"), {});
        QVERIFY(!drawn.value("html").toString().isEmpty());
        QCOMPARE(canvas.noteLinkInfo("https://example.com/card").value("tip").toString(), QString("Open https://example.com/card in the browser"));
        QVERIFY(opened.isEmpty());
        QVERIFY(canvas.followNoteLink("https://example.com/card"));
        QVERIFY(canvas.followNoteLink("http://example.com/plain"));
        QCOMPARE(opened, (QStringList{"https://example.com/card", "http://example.com/plain"}));
        opened.clear();
        for (const QString &href : {QString("file:///etc/passwd"), QString("javascript:alert(1)"), QString("mailto:a@b.c"), QString("ftp://example.com/x"),
                                    QString("https://user@example.com/"), QString("https:///nohost"), QString("data:text/html,x"), QString("/etc/passwd"),
                                    QString("smb://host/share"), QString("")}) {
            QVERIFY2(!canvas.followNoteLink(href), qPrintable(href));
            QVERIFY2(canvas.noteLinkInfo(href).isEmpty(), qPrintable(href));
        }
        QVERIFY(opened.isEmpty());
    }

    // The note's picture folder is the workflow's own (the model asks the provider each time).
    void aNoteShowsPicturesOnlyFromTheWorkflowsFolder() {
        QTemporaryDir folder;
        QDir(folder.path()).mkpath("inputs");
        QImage image(10, 10, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("inputs/a.png")));
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        const QString text = "![a](inputs/a.png) ![net](http://evil.example/p.png) ![up](../a.png)";
        QVERIFY(!canvas.renderNote(text, {}).value("html").toString().contains("<img"));
        QString dir = folder.path();
        canvas.setNoteFolder([&dir] { return dir; });
        const QString html = canvas.renderNote(text, {}).value("html").toString();
        QCOMPARE(html.count("<img"), 1);
        QVERIFY(html.contains("file://"));
        QVERIFY(!html.contains("evil"));
        dir.clear(); // a workflow with no file: none
        QVERIFY(!canvas.renderNote(text, {}).value("html").toString().contains("<img"));
    }
};

QTEST_MAIN(TestCanvasNotes)
#include "test_canvas_notes.moc"
