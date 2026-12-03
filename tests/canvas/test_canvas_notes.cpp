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
#include "canvas/note_pictures.h"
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

// A workflow of no nodes and `count` empty notes n0, n1, ...
QByteArray notesWorkflow(int count) {
    QJsonArray comments;
    for (int i = 0; i < count; ++i)
        comments.append(QJsonObject{{"id", QString("n%1").arg(i)}, {"text", QString()}, {"pos", QJsonArray{i * 300, 0}}, {"size", QJsonArray{240, 0}}});
    return QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{}}}}, {"layout", QJsonObject{{"comments", comments}}}}).toJson();
}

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

    // An older workflow's comment may have no id, or an id another has: each gets its own on load, so each can be selected, edited and deleted.
    void aNoteWithNoIdOrASharedIdGetsItsOwnOnLoad() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {}},
          "layout": {"comments": [
            {"text": "no id", "pos": [0, 0]},
            {"id": "c1", "text": "first c1", "pos": [10, 0]},
            {"id": "c1", "text": "second c1", "pos": [20, 0]},
            {"id": "", "text": "empty id", "pos": [30, 0]},
            {"id": "c2", "text": "c2", "pos": [40, 0]}]}})"));
        const QStringList ids = canvas.noteIds();
        QCOMPARE(ids.size(), 5);
        QCOMPARE(QSet<QString>(ids.begin(), ids.end()).size(), 5);
        QVERIFY(!ids.contains(""));
        QCOMPARE(ids.at(1), QString("c1")); // the first of a shared id and the ids that were fine keep theirs
        QCOMPARE(ids.at(4), QString("c2"));
        QCOMPARE(canvas.noteText(ids.at(1)), QString("first c1"));
        QCOMPARE(canvas.noteText(ids.at(2)), QString("second c1"));
        // Each acts on itself: the second c1 is edited, selected and deleted alone.
        canvas.typeNote(ids.at(2), "edited");
        canvas.endNoteEdit();
        QCOMPARE(canvas.noteText(ids.at(1)), QString("first c1"));
        QCOMPARE(canvas.noteText(ids.at(2)), QString("edited"));
        canvas.selectNote(ids.at(0));
        QCOMPARE(canvas.selectedNote(), ids.at(0));
        canvas.deleteNote(ids.at(0));
        QCOMPARE(canvas.noteIds().size(), 4);
        QVERIFY(!canvas.hasNote(ids.at(0)));
        // Written on the next save.
        for (const QJsonValue &comment : QJsonDocument::fromJson(canvas.document().save()).object().value("layout").toObject().value("comments").toArray())
            QVERIFY(!comment.toObject().value("id").toString().isEmpty());
        // A note added afterwards never takes one in use.
        const QString added = canvas.addNote(0, 0);
        const QStringList now = canvas.noteIds();
        QCOMPARE(now.size(), 5);
        QCOMPARE(QSet<QString>(now.begin(), now.end()).size(), 5);
    }

    // A note is drawn once for a text, a look and a folder: asking again (a selection, a focus) is a lookup, until a picture file it looked at
    // changes (one added later, replaced or removed), which is a new drawing.
    void aRenderIsMadeOnceForAnUnchangedNote() {
        QTemporaryDir folder;
        QImage image(10, 10, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("a.png")));
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        const QVariantMap style{{"folder", folder.path()}};
        const QString text = "![a](a.png)";
        const QString first = canvas.renderNote(text, style).value("html").toString();
        QVERIFY(first.contains("<img"));
        QCOMPARE(canvas.renderNote(text, style).value("html").toString(), first);
        QVERIFY(first.contains("data:image/png")); // the bytes that were read, not a path the Text item would read again
        QVERIFY(!first.contains(folder.path()));
        QVERIFY(QFile::remove(folder.filePath("a.png")));
        QVERIFY(!canvas.renderNote(text, style).value("html").toString().contains("<img")); // the picture is gone: drawn again
        QVERIFY(!canvas.renderNote(text, {{"folder", folder.path()}, {"textPx", 14}}).value("html").toString().contains("<img")); // another look: drawn again
    }

    // A picture added to the folder after the note was drawn shows at the next drawing (the preview while a person writes the note and copies the
    // picture in), and one replaced by another shows the other.
    void aPictureAddedLaterShowsInTheNote() {
        QTemporaryDir folder;
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        const QVariantMap style{{"folder", folder.path()}};
        const QString text = "![a](a.png)";
        const QString before = canvas.renderNote(text, style).value("html").toString();
        QVERIFY(!before.contains("<img"));
        QImage image(10, 10, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("a.png")));
        const QString added = canvas.renderNote(text, style).value("html").toString();
        QVERIFY2(added.contains("<img"), qPrintable(added));
        QImage other(30, 20, QImage::Format_RGB32);
        other.fill(Qt::red);
        QVERIFY(other.save(folder.filePath("a.png")));
        const QString replaced = canvas.renderNote(text, style).value("html").toString();
        QVERIFY(replaced.contains("<img"));
        QVERIFY(replaced != added);
    }

    // The pictures of one workflow's notes share a budget of pixels: the notes drawn after it is used show fewer pictures, their words in place.
    void theNotesOfAWorkflowShareAPictureBudget() {
        QTemporaryDir folder;
        QImage image(1000, 1000, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("a.png"))); // held at 464 x 464
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(notesWorkflow(6).constData()));
        QString text;
        for (int i = 0; i < 9; ++i) // a note's own share holds nine of them
            text += "![p](a.png) ";
        int total = 0;
        QList<int> counts;
        for (const QString &id : canvas.noteIds()) {
            const int shown = canvas.renderNote(text, {{"folder", folder.path()}, {"noteId", id}}).value("html").toString().count("<img");
            counts << shown;
            total += shown;
        }
        QCOMPARE(counts.first(), 9);
        QVERIFY2(counts.last() < 9, qPrintable(QString::number(counts.last())));
        QVERIFY2(qint64(total) * 464 * 464 <= noteImagePixelsPerDocument, qPrintable(QString::number(total)));
        QVERIFY(canvas.noteImagePixels() <= noteImagePixelsPerDocument);
        // The same note asked for again keeps its own share (it is not counted against itself).
        QCOMPARE(canvas.renderNote(text, {{"folder", folder.path()}, {"noteId", "n0"}}).value("html").toString().count("<img"), 9);
        // A render with no id is the note's own share only (the template details).
        QCOMPARE(canvas.renderNote(text, {{"folder", folder.path()}}).value("html").toString().count("<img"), 9);
    }

    // The canvas's note and the text window's preview draw the same pictures at the same size (the preview is given the note's width, not the
    // window's), so they are one entry of the picture cache and one share of the workflow's budget, whichever draws last, and a note's pictures
    // are counted once.
    void theCanvasNoteAndItsPreviewShareOnePictureAndOneShare() {
        QTemporaryDir folder;
        QImage image(900, 600, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("a.png")));
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(notesWorkflow(3).constData()));
        const QString text = "![a](a.png) text";
        const int start = notePictureDecodes();
        const QVariantMap onCanvas{{"folder", folder.path()}, {"noteId", "n0"}, {"textPx", 12}, {"imageWidth", 232}};
        const QVariantMap inPreview{{"folder", folder.path()}, {"noteId", "n0"}, {"textPx", 14}, {"imageWidth", 232}, {"link", "#88aaff"}};
        QVERIFY(canvas.renderNote(text, onCanvas).value("html").toString().contains("<img"));
        const qint64 held = canvas.noteImagePixels();
        QCOMPARE(held, qint64(464) * 309);
        QVERIFY(canvas.renderNote(text, inPreview).value("html").toString().contains("<img"));
        QVERIFY(canvas.renderNote(text + " typed", inPreview).value("html").toString().contains("<img"));
        QVERIFY(canvas.renderNote(text, onCanvas).value("html").toString().contains("<img"));
        QCOMPARE(notePictureDecodes(), start + 1);
        QCOMPARE(canvas.noteImagePixels(), held);
    }

    // A note that is gone holds none of the workflow's picture budget: deleted, or undone, its entry is dropped at the next drawing.
    void aRemovedNotesPicturesAreNoLongerCounted() {
        QTemporaryDir folder;
        QImage image(1000, 1000, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("a.png")));
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(notesWorkflow(2).constData()));
        const QVariantMap look{{"folder", folder.path()}};
        const auto draw = [&](const QString &id, const QString &text) {
            QVariantMap style = look;
            style.insert("noteId", id);
            return canvas.renderNote(text, style).value("html").toString().count("<img");
        };
        QCOMPARE(draw("n0", "![a](a.png)"), 1);
        QCOMPARE(draw("n1", "![a](a.png) ![a](a.png)"), 2);
        const qint64 each = qint64(464) * 464;
        QCOMPARE(canvas.noteImagePixels(), 3 * each);
        canvas.deleteNote("n1");
        QCOMPARE(draw("n0", "![a](a.png)"), 1);
        QCOMPARE(canvas.noteImagePixels(), each); // n1's entry went with the note
        // An added note, written with a picture, then undone (the typing and the note): the same.
        const QString added = canvas.addNote(0, 0);
        canvas.typeNote(added, "![a](a.png)");
        canvas.endNoteEdit();
        QCOMPARE(draw(added, "![a](a.png)"), 1);
        QCOMPARE(canvas.noteImagePixels(), 2 * each);
        canvas.undo();
        canvas.undo();
        QVERIFY(!canvas.hasNote(added));
        QCOMPARE(draw("n0", "![a](a.png)"), 1);
        QCOMPARE(canvas.noteImagePixels(), each);
        // An id that is no note of the workflow is never counted.
        QCOMPARE(draw("nowhere", "![a](a.png)"), 1);
        QCOMPARE(canvas.noteImagePixels(), each);
    }

    // The hostile workflow (the third review of the Markdown notes): about 150 notes each naming a big picture four times, from the public feed or
    // a community pull request. What opening it may cost does not depend on the number of notes or of references: the file is decoded once (a
    // hit in the process-wide cache costs nothing), distinct files stop at the workflow's budget, a file past the per-file cap is words, and a
    // keystroke or a focus decodes nothing. The bound asserted is on decoder runs; the time and the peak memory are printed for the record.
    void aHostileWorkflowOpensWithinABound() {
        const auto peakMegabytes = [] {
            QFile status("/proc/self/status");
            if (!status.open(QIODevice::ReadOnly))
                return qint64(-1);
            for (const QByteArray &line : status.readAll().split('\n'))
                if (line.startsWith("VmHWM"))
                    return line.simplified().split(' ').value(1).toLongLong() / 1024;
            return qint64(-1);
        };
        const auto resetPeak = [] {
            QFile reset("/proc/self/clear_refs"); // the peak counts from here (Linux)
            if (reset.open(QIODevice::WriteOnly))
                reset.write("5");
        };
        const auto noise = [](int width, int height, const QString &path) {
            QImage image(width, height, QImage::Format_RGB32);
            quint32 x = 2463534242u;
            for (int y = 0; y < image.height(); ++y) {
                quint32 *line = reinterpret_cast<quint32 *>(image.scanLine(y));
                for (int i = 0; i < image.width(); ++i) {
                    x ^= x << 13;
                    x ^= x >> 17;
                    x ^= x << 5;
                    line[i] = 0xff000000u | ((x & 1u) ? 0x40u : 0u);
                }
            }
            return image.save(path);
        };
        QTemporaryDir folder;
        const auto open = [&](const char *what, const QStringList &names) {
            QJsonArray comments;
            for (int i = 0; i < 150; ++i) {
                const QString name = names.at(i % names.size());
                comments.append(QJsonObject{{"id", QString("c%1").arg(i + 1)},
                                            {"text", QString("note %1\n\n![a](%2)\n\n![b](%2)\n\n![c](%2)\n\n![d](%2)").arg(i).arg(name)},
                                            {"pos", QJsonArray{i * 10, 0}}, {"size", QJsonArray{240, 0}}});
            }
            const QJsonObject doc{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{}}}}, {"layout", QJsonObject{{"comments", comments}}}};
            CanvasModel canvas(&m_registry);
            canvas.setDocument(document(QJsonDocument(doc).toJson().constData()));
            struct Result { int shown; int decodes; qint64 ms; };
            const auto drawAll = [&] {
                const int start = notePictureDecodes();
                QElapsedTimer timer;
                timer.start();
                int shown = 0;
                for (const QString &id : canvas.noteIds())
                    shown += canvas.renderNote(canvas.noteText(id), {{"folder", folder.path()}, {"noteId", id}, {"imageWidth", 232}, {"textPx", 12}})
                                 .value("html").toString().count("<img");
                return Result{shown, notePictureDecodes() - start, timer.elapsed()};
            };
            clearNotePictureCache();
            resetPeak();
            const Result opened = drawAll();
            const qint64 peak = peakMegabytes();
            // Drawn again (a level loaded, the look changed): the pictures come from the cache.
            canvas.setDocument(document(QJsonDocument(doc).toJson().constData()));
            const Result again = drawAll();
            qInfo().noquote() << QString("HOSTILE %1: 150 notes x 4 pictures: opened in %2 ms, %3 decoder runs, %4 pictures shown, peak %5 MB; opened again: %6 ms, %7 runs")
                                     .arg(what).arg(opened.ms).arg(opened.decodes).arg(opened.shown).arg(peak).arg(again.ms).arg(again.decodes);
            return std::pair{opened, again};
        };

        // 16384 x 976, as hostile as the premise allows (16 megapixels): past the per-file cap, so words, and not read again at each of 600 mentions.
        {
            QImage flat(16384, 976, QImage::Format_RGB32); // what is in it does not matter: it is refused by its size, without a decode
            flat.fill(Qt::darkCyan);
            QVERIFY(flat.save(folder.filePath("wide.png")));
        }
        const auto wide = open("one 16384x976 file", {"wide.png"});
        QCOMPARE(wide.first.decodes, 0);
        QCOMPARE(wide.first.shown, 0);
        QCOMPARE(wide.second.decodes, 0);

        // A file within the cap (8.4 megapixels): decoded once for the 600 mentions, and not again when the workflow is opened again.
        QVERIFY(noise(4096, 2048, folder.filePath("big.png")));
        const auto big = open("one 4096x2048 file", {"big.png"});
        QCOMPARE(big.first.decodes, 1);
        QVERIFY(big.first.shown > 0);
        QCOMPARE(big.second.decodes, 0);

        // Distinct files of 4 megapixels, as many as notes: the decoder stops at the workflow's budget, the rest are words.
        QVERIFY(noise(2000, 2000, folder.filePath("d0.png")));
        QStringList names;
        for (int i = 0; i < 150; ++i) {
            if (i > 0)
                QVERIFY(QFile::copy(folder.filePath("d0.png"), folder.filePath(QString("d%1.png").arg(i))));
            names << QString("d%1.png").arg(i);
        }
        const auto distinct = open("150 distinct 2000x2000 files", names);
        const int most = int(noteImageSourcePixelsPerWorkflow / (2000 * 2000));
        QVERIFY2(distinct.first.decodes <= most, qPrintable(QString::number(distinct.first.decodes)));
        QVERIFY(distinct.first.decodes > 0);
        QVERIFY2(distinct.first.shown < 4 * 150, "the files past the budget are words");
        // Opened again the cache has the ones that were decoded, and the budget is whole again: each opening is bounded the same.
        QVERIFY2(distinct.second.decodes <= most, qPrintable(QString::number(distinct.second.decodes)));
    }

    // A keystroke, a Tab to another link and the text window opening decode nothing: the render is made again, the pictures come from the cache.
    void typingAndFocusNeverDecode() {
        QTemporaryDir folder;
        QImage image(900, 600, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(folder.filePath("a.png")));
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        const QString id = canvas.addNote(0, 0);
        const int start = notePictureDecodes();
        QString text;
        for (int i = 0; i < 30; ++i) {
            text += i == 0 ? "![a](a.png) see [one](node:gen) and [two](https://example.com/) " : "x";
            canvas.typeNote(id, text);
            const QVariantMap drawn = canvas.renderNote(canvas.noteText(id), {{"folder", folder.path()}, {"noteId", id}, {"focusedLink", i % 3 - 1}});
            QVERIFY(drawn.value("html").toString().contains("<img"));
        }
        canvas.endNoteEdit();
        QCOMPARE(notePictureDecodes(), start + 1);
    }
    // A web address is shown as it opens: the host in ASCII (punycode), so a look-alike letter or a character that reorders text cannot pass for
    // another address; and it is that address that opens.
    void aWebAddressIsShownAsAsciiAndOpensAsShown() {
        CanvasModel canvas(&m_registry);
        QStringList opened;
        canvas.setOpenUrl([&opened](const QUrl &url) { opened << url.toString(QUrl::FullyEncoded); });
        canvas.setDocument(document(workflow));
        const QString lookalike = QString::fromUtf8("https://\u0430pple.com/\u202egpj.exe");
        const QVariantMap info = canvas.noteLinkInfo(lookalike);
        QVERIFY2(info.value("tip").toString().contains("xn--"), qPrintable(info.value("tip").toString()));
        const QString address = info.value("address").toString();
        QVERIFY(address.startsWith("https://xn--"));
        for (const QChar c : address)
            QVERIFY2(c.unicode() < 0x80, qPrintable(address)); // nothing but ASCII: a bidi control is escaped as %E2%80%AE
        QVERIFY(address.contains("%E2%80%AE"));
        QVERIFY(canvas.followNoteLink(lookalike));
        QCOMPARE(opened, QStringList{address});
        // The rendering lists it with an address of the same kind; the bidi control typed in the note is not drawn, and so not in its link.
        const QVariantList links = canvas.renderNote("[x](" + lookalike + ")", {}).value("links").toList();
        QCOMPARE(links.size(), 1);
        QCOMPARE(links.at(0).toMap().value("address").toString(), QString("https://xn--pple-43d.com/gpj.exe"));
    }

    // A note drawn over no graph of its own (a template's details) keeps no node or Frame link, and follows none.
    void aNoteOverNoGraphFollowsOnlyWebLinks() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        QStringList opened;
        canvas.setOpenUrl([&opened](const QUrl &url) { opened << url.toString(); });
        const QString text = "[a](node:gen) [b](frame:f1) [c](https://example.com/)";
        QCOMPARE(canvas.renderNote(text, {}).value("links").toList().size(), 3);
        QCOMPARE(canvas.renderNote(text, {{"graphLinks", false}}).value("links").toList().size(), 1);
        QVERIFY(!canvas.renderNote(text, {{"graphLinks", false}}).value("html").toString().contains("node:gen"));
        QVERIFY(!canvas.followNoteLink("node:gen", false));
        QVERIFY(!canvas.followNoteLink("frame:f1", false));
        QVERIFY(canvas.selectedIds().isEmpty());
        QVERIFY(canvas.followNoteLink("https://example.com/", false));
        QCOMPARE(opened, QStringList{"https://example.com/"});
    }

    // The keys of a note's links are live only while the selected note has one.
    void aNoteHasLinksToMoveToOnlyWhenItHasSome() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow));
        QVERIFY(!canvas.noteHasLinks());
        canvas.selectNote("c1");
        QVERIFY(canvas.noteHasLinks());
        canvas.selectNote("c2");
        QVERIFY(!canvas.noteHasLinks());
        canvas.typeNote("c2", "now [one](node:gen)");
        QVERIFY(canvas.noteHasLinks());
        canvas.typeNote("c2", "none again");
        QVERIFY(!canvas.noteHasLinks());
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
        QVERIFY(html.contains("data:image/png"));
        QVERIFY(!html.contains("evil"));
        dir.clear(); // a workflow with no file: none
        QVERIFY(!canvas.renderNote(text, {}).value("html").toString().contains("<img"));
    }
};

QTEST_MAIN(TestCanvasNotes)
#include "test_canvas_notes.moc"
