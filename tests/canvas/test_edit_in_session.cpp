// Edit in an external editor (#847, slice 8): a canvas's revision opened as a .psd, each save of it one new revision of the same
// canvas, and the question a save that would lose something raises. Seam: canvas/edit_in_session.h with a store of the test's own and
// a launcher that records what it was asked to start (no program starts); no window.

#include <QDir>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "../psd_raw.h"
#include "canvas/edit_in_session.h"
#include "engine/canvas_layer_ops.h"
#include "engine/canvas_psd.h"
#include "engine/psd_file.h"

using namespace fugue;
using namespace fugue::canvas;
using namespace psdraw;

namespace {

mask::MaskPaint solid(int w, int h, mask::Rgba c) {
    mask::MaskPaint m(w, h, 4);
    m.fill(c);
    return m;
}

// What an editor's save is to the file system: the bytes, and a modified time of its own (a coarse clock gives two writes within a few
// milliseconds the same one, which a real editor, saving seconds after the file was made, never does).
void write(const QString &path, const QByteArray &bytes) {
    static int saves = 0;
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(bytes);
    f.flush();
    QVERIFY(f.setFileTime(QDateTime::currentDateTimeUtc().addSecs(++saves), QFileDevice::FileModificationTime));
}

// What an editor writes when it saves: a PSD of the canvas (2 x 2) with a layer more.
QByteArray savedLayers(const QStringList &names) {
    mask::PsdImage image;
    image.width = 2, image.height = 2;
    for (const QString &name : names) {
        mask::PsdLayer l;
        l.info.name = name;
        l.pixels = solid(2, 2, {200, 10, 10, 255});
        image.layers.push_back(l);
    }
    image.merged = solid(2, 2, {77, 77, 77, 255});
    return mask::paintToPsd(image)->bytes;
}

// A save with an adjustment layer, which Fugue cannot keep.
QByteArray savedWithLoss() {
    RawLayer base, adjust;
    base.name = "Base";
    adjust.name = "Curves 1", adjust.pixels = false, adjust.tags = block("curv", QByteArray(4, '\0'));
    return rawPsd({base, adjust});
}

} // namespace

class TestEditInSession : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    int m_n = 0;

    struct Rig {
        CanvasStore store;
        QString canvas, head;
        QStringList launched;
        QString refuse;
        EditorFailed failed; // what the last start was given, to tell a failure later
        std::unique_ptr<EditInSession> session;
    };
    ExternalEditor editor() const { return {"ai.storyteller.photocraft", "PhotoCraft", "/usr/share/applications/ai.storyteller.photocraft.desktop", "photocraft"}; }
    // A 2 x 2 canvas with the layers `build` loads (one layer when it is empty) and a session on it (a launcher that records).
    std::unique_ptr<Rig> rig(const std::function<void(mask::PaintDocument &)> &build = {}) {
        auto r = std::make_unique<Rig>(Rig{CanvasStore(m_dir.filePath(QString("s%1").arg(m_n++))), {}, {}, {}, {}, {}, {}});
        mask::PaintDocument d(2, 2);
        if (build)
            build(d);
        else
            d.loadLayer(mask::LayerKind::Paint, "Base", true, 1, solid(2, 2, {10, 20, 30, 255}));
        const Result<CanvasInfo> made = r->store.create("c", d, "test");
        r->canvas = made->id, r->head = made->head;
        Rig *raw = r.get();
        r->session = std::make_unique<EditInSession>(r->store.root(), r->canvas, editor(), [raw](const ExternalEditor &, const QString &file, const EditorFailed &failed) {
            raw->launched << file;
            raw->failed = failed;
            return raw->refuse;
        });
        r->session->setSettle(15);
        return r;
    }
    // The file as an editor that re-encodes it writes it: the layers as they are, the merged picture drawn a little differently.
    static QByteArray reEncoded(const QString &file) {
        QFile f(file);
        if (!f.open(QIODevice::ReadOnly))
            return {};
        const Result<mask::PsdImported> read = mask::paintFromPsdLayers(f.readAll(), true);
        mask::PsdImage image;
        image.width = read->width, image.height = read->height;
        image.layers = read->layers;
        image.merged = solid(read->width, read->height, {91, 92, 93, 255});
        return mask::paintToPsd(image)->bytes;
    }
    // Waits until the watch has looked at the file once more (the file changed and settled), so that "nothing happened" is a fact.
    static void lookedAgain(const EditInSession &session, int since) { QTRY_VERIFY(session.checks() > since); }

private slots:
    void openMakesThePsdInTheCanvasFolderAndStartsTheEditorOnIt() {
        auto r = rig();
        QCOMPARE(r->session->open(), QString());
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QCOMPARE(r->launched, QStringList{r->session->file()});
        QCOMPARE(QFileInfo(r->session->file()).absolutePath(), QDir(r->store.editInFolder(r->canvas)).absolutePath());
        QVERIFY(r->session->file().endsWith(".psd"));
        QVERIFY(r->session->file().contains(r->head.mid(7, 12)));
        QFile f(r->session->file());
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.read(4), QByteArray("8BPS"));
        QCOMPARE(r->session->base(), r->head);
        // the file goes with the canvas
        QVERIFY(r->store.remove(r->canvas));
        QVERIFY(!QFileInfo::exists(r->session->file()));
    }

    void anEditorThatCannotBeStartedClosesTheSessionAndSaysWhy() {
        auto r = rig();
        r->refuse = "PhotoCraft could not be started.";
        QCOMPARE(r->session->open(), QString("PhotoCraft could not be started."));
        QCOMPARE(r->session->state(), EditInSession::State::Closed);
    }

    void aSaveThatLosesNothingIsOneNewRevision() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(landed.count(), 1);
        const CanvasInfo info = r->store.info(r->canvas).value();
        QVERIFY(info.head != r->head);
        const Revision made = r->store.revision(r->canvas, info.head).value();
        QCOMPARE(made.parent, r->head);
        QCOMPARE(made.producer, QString("canvas-view:edit-in"));
        QCOMPARE(r->store.loadTree(r->canvas, info.head)->layers.size(), size_t(2));
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QCOMPARE(r->session->base(), info.head);
        QVERIFY(landed.first().first().toString().contains("PhotoCraft"));
        // the same bytes again make nothing
        const int looked = r->session->checks();
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        lookedAgain(*r->session, looked);
        QCOMPARE(landed.count(), 1);
        QCOMPARE(r->store.log(r->canvas)->size(), size_t(2));
        // a second save is the next revision, whose parent is the head the first made
        write(r->session->file(), savedLayers({"Base", "Edit", "More"}));
        QTRY_COMPARE(landed.count(), 2);
        QCOMPARE(r->store.revision(r->canvas, r->store.info(r->canvas)->head)->parent, info.head);
        QCOMPARE(r->store.log(r->canvas)->size(), size_t(3));
        // and Undo goes back one revision at a time
        const Result<HeadMove> undone = r->store.undo(r->canvas, r->store.info(r->canvas)->head);
        QCOMPARE(undone->head, info.head);
    }

    void aSaveByReplacingTheFileIsPickedUpAndSoIsTheNextOne() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        for (int i = 0; i < 2; ++i) {
            const QString temporary = r->session->file() + ".tmp";
            write(temporary, savedLayers(i == 0 ? QStringList{"Base", "One"} : QStringList{"Base", "One", "Two"}));
            QVERIFY(QFile::remove(r->session->file()));
            QVERIFY(QFile::rename(temporary, r->session->file())); // an atomic save: a new file under the old name
            QTRY_COMPARE(landed.count(), i + 1);
        }
        QCOMPARE(r->store.log(r->canvas)->size(), size_t(3));
    }

    void aSaveThatWouldLoseSomethingAsksFirstAndStoresNothing() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy changed(r->session.get(), &EditInSession::changed);
        write(r->session->file(), savedWithLoss());
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QCOMPARE(r->store.info(r->canvas)->head, r->head);
        QCOMPARE(r->session->preview().losses.size(), size_t(1));
        QCOMPARE(r->session->preview().losses[0].kind, mask::PsdLoss::AdjustmentLayer);
        QVERIFY(r->session->preview().hasMerged);
        QVERIFY(!r->session->movedOn());
        QCOMPARE(r->session->lossLines().size(), 1);
        QVERIFY(r->session->lossLines()[0].contains("adjustment layer"));
        // the layers without what is lost: one revision
        r->session->answer(EditInSession::Choice::BringLayers);
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        const CanvasInfo info = r->store.info(r->canvas).value();
        QCOMPARE(r->store.revision(r->canvas, info.head)->parent, r->head);
        QCOMPARE(r->store.loadTree(r->canvas, info.head)->layers.size(), size_t(1));
    }

    void thePictureAsTheEditorDrewItIsOneLayer() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        write(r->session->file(), savedWithLoss());
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        r->session->answer(EditInSession::Choice::BringPicture);
        const QString head = r->store.info(r->canvas)->head;
        QCOMPARE(r->store.revision(r->canvas, head)->parent, r->head);
        QCOMPARE(r->store.loadTree(r->canvas, head)->layers.size(), size_t(1));
        QCOMPARE(int(r->store.load(r->canvas, head)->flatten().pixels()[0]), 0x20); // the merged section of the file
    }

    void keepEditingStoresNothingAndTheNextSaveAsksAgain() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        write(r->session->file(), savedWithLoss());
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        r->session->answer(EditInSession::Choice::KeepEditing);
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QCOMPARE(r->store.info(r->canvas)->head, r->head);
        const int looked = r->session->checks();
        write(r->session->file(), savedWithLoss());
        lookedAgain(*r->session, looked);
        QCOMPARE(r->session->state(), EditInSession::State::Waiting); // the same bytes are not asked about again
        RawLayer a, b, c;
        a.name = "Base", b.name = "Curves 1", b.pixels = false, b.tags = block("curv", QByteArray(4, '\0'));
        c.name = "Curves 2", c.pixels = false, c.tags = block("curv", QByteArray(4, '\0'));
        write(r->session->file(), rawPsd({a, b, c}));
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QCOMPARE(r->session->preview().losses[0].count, 2);
    }

    void aCanvasThatMovedOnMeanwhileAsksEvenForAFileThatLosesNothing() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        // a change in Fugue after the file was opened
        LayerEdit rename;
        rename.op = LayerOp::Rename;
        rename.layers = {0};
        rename.text = "Renamed in Fugue";
        const Result<Commit> edit = r->store.editLayers(r->canvas, r->head, rename, "canvas-view:rename");
        QVERIFY(edit && edit->move.moved);
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QVERIFY(r->session->movedOn());
        QVERIFY(r->session->preview().losses.empty());
        QCOMPARE(r->store.info(r->canvas)->head, edit->revision.id);
        r->session->answer(EditInSession::Choice::BringLayers);
        // it lands on the head that is there now; Undo gets the change in Fugue back
        const QString head = r->store.info(r->canvas)->head;
        QCOMPARE(r->store.revision(r->canvas, head)->parent, edit->revision.id);
        QCOMPARE(r->store.undo(r->canvas, head)->head, edit->revision.id);
        QCOMPARE(r->store.loadTree(r->canvas, edit->revision.id)->layers[0].name, QString("Renamed in Fugue"));
    }

    void movedOnIsReadAgainWhileTheQuestionIsOpen() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        write(r->session->file(), savedWithLoss());
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QVERIFY(!r->session->movedOn());
        LayerEdit hide;
        hide.op = LayerOp::Visible;
        hide.layers = {0};
        hide.flag = false;
        QVERIFY(r->store.editLayers(r->canvas, r->head, hide, "canvas-view:visible")->move.moved);
        r->session->headMoved();
        QVERIFY(r->session->movedOn());
    }

    void aFileThatIsNotAPsdOrIsCutShortIsSaidAndNothingIsStored() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const int looked = r->session->checks();
        write(r->session->file(), QByteArray("not a photoshop file"));
        lookedAgain(*r->session, looked);
        QCOMPARE(r->store.info(r->canvas)->head, r->head);
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QByteArray cut = savedLayers({"Base", "Edit"});
        cut.truncate(cut.size() / 2);
        write(r->session->file(), cut);
        QTRY_VERIFY(!r->session->problem().isEmpty());
        QCOMPARE(r->store.info(r->canvas)->head, r->head);
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(landed.count(), 1);
        QVERIFY(r->session->problem().isEmpty());
    }

    void editInAgainOnTheSameRevisionStartsTheEditorOnTheSameFile() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const QString file = r->session->file();
        QVERIFY(r->session->open().isEmpty());
        QCOMPARE(r->launched, (QStringList{file, file}));
        // after a save came back the new head is the base: Edit in on it opens the same file as it is, with no new export
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        write(file, savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(landed.count(), 1);
        QVERIFY(r->session->open().isEmpty());
        QCOMPARE(r->launched.last(), file);
    }

    void aFileLeftByAStoppedSessionStaysAndOnlyANewSaveCounts() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const QString file = r->session->file();
        r->session->stop();
        QCOMPARE(r->session->state(), EditInSession::State::Closed);
        write(file, savedLayers({"Base", "Saved while stopped"}));
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        QVERIFY(r->session->open().isEmpty());
        QVERIFY(!landed.wait(60)); // four settles: what the editor saved while nobody watched is not a save of this session
        QCOMPARE(r->store.log(r->canvas)->size(), size_t(1));
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QVERIFY(QFileInfo::exists(file)); // the editor's side is kept as it is
        QCOMPARE(r->launched, (QStringList{file, file}));
        write(file, savedLayers({"Base", "Saved while stopped", "And again"}));
        QTRY_COMPARE(landed.count(), 1);
        QCOMPARE(r->store.loadTree(r->canvas, r->store.info(r->canvas)->head)->layers.size(), size_t(3));
    }

    void anUndoIsNotReversedByEditInOnTheRevisionItWentBackTo() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        const QString file = r->session->file();
        write(file, savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(landed.count(), 1); // B
        const QString b = r->store.info(r->canvas)->head;
        QCOMPARE(r->store.undo(r->canvas, b)->head, r->head); // back to A
        // Edit in on A again: the file holds B's layers, which the editor saved: that is not a new save
        QVERIFY(r->session->open(r->head).isEmpty());
        QCOMPARE(r->session->base(), r->head);
        QCOMPARE(r->session->file(), file);
        QVERIFY(!landed.wait(60));
        QCOMPARE(r->store.info(r->canvas)->head, r->head); // still where the Undo left it
        // the editor saves again: now it comes back
        write(file, savedLayers({"Base", "Edit", "More"}));
        QTRY_COMPARE(landed.count(), 2);
        QCOMPARE(r->store.revision(r->canvas, r->store.info(r->canvas)->head)->parent, r->head);
    }

    void aSaveKeepsTheSelectionLayersAndTheLockAndAnUnchangedOneIsNoRevision() {
        auto r = rig([](mask::PaintDocument &d) {
            mask::LayerInfo base;
            base.name = "Base";
            base.locked = true;
            base.opacity = 0.7;
            d.loadLayer(base, solid(2, 2, {10, 20, 30, 255}));
            d.loadLayer(mask::LayerKind::Mask, "Selection", true, 1, mask::MaskPaint(2, 2, std::vector<uint8_t>(4, 255), 1));
            d.loadLayer(mask::LayerKind::Paint, "Top", true, 1, solid(2, 2, {200, 10, 10, 255}));
        });
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        // an editor that opens the file and saves it as it is: the same layers, written again
        write(r->session->file(), reEncoded(r->session->file()));
        QTRY_COMPARE(landed.count(), 1);
        QVERIFY(!r->session->lastMoved());
        QVERIFY(landed.first().first().toString().contains("Nothing changed"));
        QCOMPARE(r->store.log(r->canvas)->size(), size_t(1));
        // a change: the revision keeps the selection layer, the lock and the exact opacity
        QByteArray edited = reEncoded(r->session->file());
        {
            const Result<mask::PsdImported> read = mask::paintFromPsdLayers(edited, true);
            mask::PsdImage image;
            image.width = 2, image.height = 2;
            image.layers = read->layers;
            mask::PsdLayer more;
            more.info.name = "Edit";
            more.pixels = solid(2, 2, {1, 2, 3, 255});
            image.layers.push_back(more);
            image.merged = solid(2, 2, {4, 4, 4, 255});
            edited = mask::paintToPsd(image)->bytes;
        }
        write(r->session->file(), edited);
        QTRY_COMPARE(landed.count(), 2);
        const Tree tree = r->store.loadTree(r->canvas, r->store.info(r->canvas)->head).value();
        QCOMPARE(tree.layers.size(), size_t(4));
        QCOMPARE(tree.layers[1].name, QString("Selection"));
        QCOMPARE(int(tree.layers[1].kind), int(mask::LayerKind::Mask));
        QVERIFY(tree.layers[0].locked);
        QCOMPARE(tree.layers[0].opacity, 0.7);
    }

    void aRevisionThatIsNotTheHeadAsksBeforeItReplacesTheHead() {
        auto r = rig();
        LayerEdit rename;
        rename.op = LayerOp::Rename;
        rename.layers = {0};
        rename.text = "Renamed in Fugue";
        const Result<Commit> edit = r->store.editLayers(r->canvas, r->head, rename, "canvas-view:rename");
        QVERIFY(edit && edit->move.moved);
        QVERIFY(r->session->open(r->head).isEmpty()); // the older revision, not the head
        QCOMPARE(r->session->base(), r->head);
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QVERIFY(r->session->movedOn());
        QCOMPARE(r->store.info(r->canvas)->head, edit->revision.id); // nothing stored without the answer
        r->session->answer(EditInSession::Choice::BringLayers);
        const QString head = r->store.info(r->canvas)->head;
        QCOMPARE(r->store.revision(r->canvas, head)->parent, edit->revision.id); // Undo gets the rename back
    }

    void aHeadThatMovesBetweenTheQuestionAndTheAnswerAsksAgainWithTheMovedOnLine() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        write(r->session->file(), savedWithLoss());
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QVERIFY(!r->session->movedOn());
        LayerEdit hide;
        hide.op = LayerOp::Visible;
        hide.layers = {0};
        hide.flag = false;
        const Result<Commit> edit = r->store.editLayers(r->canvas, r->head, hide, "canvas-view:visible");
        QVERIFY(edit && edit->move.moved);
        r->session->answer(EditInSession::Choice::BringLayers); // nobody told the session (headMoved) before the answer came
        QCOMPARE(r->session->state(), EditInSession::State::Asking);
        QVERIFY(r->session->movedOn());
        QCOMPARE(r->store.info(r->canvas)->head, edit->revision.id); // nothing was replaced
        r->session->answer(EditInSession::Choice::BringLayers); // now the line was there to be seen
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QCOMPARE(r->store.revision(r->canvas, r->store.info(r->canvas)->head)->parent, edit->revision.id);
    }

    void onlyTheSessionsFileIsLookedAtAndOnlyWhenItChanged() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const QString folder = QFileInfo(r->session->file()).absolutePath();
        // another file in the folder (an earlier revision's, another editor's): the watch fires, the session does not look
        QFileSystemWatcher other;
        other.addPath(folder);
        QSignalSpy folderChanged(&other, &QFileSystemWatcher::directoryChanged);
        write(folder + "/aaaaaaaaaaaa.psd", savedLayers({"Base", "Elsewhere"}));
        QTRY_VERIFY(folderChanged.count() > 0);
        QVERIFY(!QSignalSpy(r->session.get(), &EditInSession::landed).wait(60)); // four settles
        QCOMPARE(r->session->checks(), 0);
        // the file itself: one look at a save, one read
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(landed.count(), 1);
        QCOMPARE(r->session->reads(), 1);
        // looking again with nothing changed does not read it again
        const int checks = r->session->checks();
        r->session->check();
        r->session->check();
        QCOMPARE(r->session->checks(), checks + 2);
        QCOMPARE(r->session->reads(), 1);
    }

    void aFileThatChangedSinceTheChangeWasNoticedIsNotReadHalfWritten() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        QByteArray whole = savedLayers({"Base", "Edit"});
        // a slow write: the first part is there, the session is asked to look before it noticed anything
        write(r->session->file(), whole.left(whole.size() / 2));
        r->session->check();
        QCOMPARE(r->session->reads(), 0);
        QVERIFY(r->session->problem().isEmpty());
        // the rest arrives; after it settles the whole file is read once
        write(r->session->file(), whole);
        QTRY_COMPARE(landed.count(), 1);
        QCOMPARE(r->session->reads(), 1);
        QVERIFY(r->session->problem().isEmpty());
    }

    void aSaveWhoseLayersCannotBeReadOffersThePictureOnly() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        RawLayer bad;
        bad.name = "Bad", bad.zip = QByteArray("not a zlib stream");
        write(r->session->file(), rawPsd({bad}));
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        QVERIFY(r->session->preview().hasMerged);
        QVERIFY(!r->session->preview().layersReadable);
        QVERIFY(r->session->lossLines().first().contains("cannot be brought back"));
        r->session->answer(EditInSession::Choice::BringLayers); // not offered: nothing happens
        QCOMPARE(r->session->state(), EditInSession::State::Asking);
        QCOMPARE(r->store.info(r->canvas)->head, r->head);
        r->session->answer(EditInSession::Choice::BringPicture);
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
        QVERIFY(r->store.info(r->canvas)->head != r->head);
    }

    void editInAgainWhileAQuestionWaitsChangesNothing() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        write(r->session->file(), savedWithLoss());
        QTRY_COMPARE(r->session->state(), EditInSession::State::Asking);
        const QString file = r->session->file();
        QVERIFY(r->session->open().isEmpty());
        QCOMPARE(r->session->state(), EditInSession::State::Asking); // still asking about the same save
        QCOMPARE(r->session->file(), file);
        QCOMPARE(r->launched.size(), 1); // no editor was started again, no file was exported again
        r->session->answer(EditInSession::Choice::BringLayers);
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
    }

    void editInOnAnotherRevisionWatchesTheNewFileAndSaysTheEarlierOneIsLeft() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const QString first = r->session->file();
        QVERIFY(!r->session->left());
        LayerEdit rename;
        rename.op = LayerOp::Rename;
        rename.layers = {0};
        rename.text = "Renamed in Fugue";
        const Result<Commit> edit = r->store.editLayers(r->canvas, r->head, rename, "canvas-view:rename");
        QVERIFY(edit && edit->move.moved);
        QVERIFY(r->session->open(edit->revision.id).isEmpty());
        QVERIFY(r->session->file() != first);
        QVERIFY(r->session->left()); // saves to the first file no longer come back
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        const int looked = r->session->checks();
        write(first, savedLayers({"Base", "To the old file"}));
        QVERIFY(!landed.wait(60));
        QCOMPARE(r->session->checks(), looked);
        write(r->session->file(), savedLayers({"Renamed in Fugue", "Edit"}));
        QTRY_COMPARE(landed.count(), 1);
        // going back to the first revision watches that file again
        QVERIFY(r->session->open(r->head).isEmpty());
        QCOMPARE(r->session->file(), first);
        r->session->stop();
        QVERIFY(!r->session->left());
    }

    void anEditorThatFailsAfterItWasStartedEndsTheSessionWithWhatItSaid() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QSignalSpy failed(r->session.get(), &EditInSession::failed);
        QVERIFY(r->failed);
        r->failed("PhotoCraft could not be started: no such application");
        QCOMPARE(r->session->state(), EditInSession::State::Waiting); // told from the event loop, not inside the call
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.first().first().toString(), QString("PhotoCraft could not be started: no such application"));
        QCOMPARE(r->session->state(), EditInSession::State::Closed);
        QVERIFY(r->session->problem().contains("no such application"));
        // a failure of an earlier start does not end a session that was started again since
        QVERIFY(r->session->open().isEmpty());
        const EditorFailed earlier = r->failed;
        QVERIFY(r->session->open().isEmpty()); // same revision, started again
        QVERIFY(r->session->open(r->head).isEmpty());
        earlier("too late");
        QVERIFY(!QSignalSpy(r->session.get(), &EditInSession::failed).wait(40));
        QCOMPARE(r->session->state(), EditInSession::State::Waiting);
    }

    void aFileThatCannotBeWatchedIsSaidInWords() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const QString file = r->session->file();
        r->session->stop();
        QVERIFY(QFile::setPermissions(file, QFileDevice::Permissions())); // the inotify watch needs read access
        if (QFile(file).open(QIODevice::ReadOnly))
            QSKIP("this user can read a file with no permissions (root)");
        QVERIFY(r->session->open().isEmpty());
        QVERIFY(!r->session->problem().isEmpty());
        QVERIFY(r->session->problem().contains("watch"));
        QVERIFY(QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    }

    void theRegistryKeepsOneSessionPerCanvasAndReplacesItForAnotherEditor() {
        auto r = rig();
        const QString data = m_dir.filePath("apps");
        QVERIFY(QDir().mkpath(data + "/applications"));
        for (const QString &id : {QString("ai.storyteller.photocraft"), QString("krita")}) {
            QFile f(data + "/applications/" + id + ".desktop");
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(("[Desktop Entry]\nType=Application\nName=" + id + "\nExec=x %F\nMimeType=image/vnd.adobe.photoshop;\n").toUtf8());
        }
        EditInSessions sessions;
        QStringList launched;
        sessions.setDataDirs({data});
        sessions.setLauncher([&launched](const ExternalEditor &editor, const QString &file, const EditorFailed &) {
            launched << editor.id + " " + file;
            return QString();
        });
        QCOMPARE(sessions.editors().size(), size_t(2));
        QVERIFY(!sessions.start(r->store.root(), r->canvas, "nope", {}).isEmpty());
        QVERIFY(sessions.find(r->store.root(), r->canvas) == nullptr);
        // no editor named (the command palette): the first one, PhotoCraft
        QCOMPARE(sessions.start(r->store.root(), r->canvas, "", {}), QString());
        QCOMPARE(sessions.find(r->store.root(), r->canvas)->editor().id, QString("ai.storyteller.photocraft"));
        sessions.stop(r->store.root(), r->canvas);
        QCOMPARE(sessions.start(r->store.root(), r->canvas, "krita", {}), QString());
        EditInSession *first = sessions.find(r->store.root(), r->canvas);
        QVERIFY(first);
        QCOMPARE(sessions.start(r->store.root(), r->canvas, "krita", {}), QString());
        QCOMPARE(sessions.find(r->store.root(), r->canvas), first); // the same session opens the same file again
        QCOMPARE(launched.size(), 3);
        QCOMPARE(sessions.start(r->store.root(), r->canvas, "ai.storyteller.photocraft", {}), QString());
        QCOMPARE(sessions.find(r->store.root(), r->canvas)->editor().id, QString("ai.storyteller.photocraft"));
        sessions.stop(r->store.root(), r->canvas);
        QVERIFY(sessions.find(r->store.root(), r->canvas) == nullptr);
    }

    void aDeletedCanvasClosesTheSession() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        QVERIFY(r->store.remove(r->canvas));
        r->session->check();
        QCOMPARE(r->session->state(), EditInSession::State::Closed);
    }
};

QTEST_MAIN(TestEditInSession)
#include "test_edit_in_session.moc"
