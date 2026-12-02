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

void write(const QString &path, const QByteArray &bytes) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(bytes);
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
        std::unique_ptr<EditInSession> session;
    };
    // A 2 x 2 canvas with one layer and a session on it (a launcher that records).
    std::unique_ptr<Rig> rig() {
        auto r = std::make_unique<Rig>(Rig{CanvasStore(m_dir.filePath(QString("s%1").arg(m_n++))), {}, {}, {}, {}, {}});
        mask::PaintDocument d(2, 2);
        d.loadLayer(mask::LayerKind::Paint, "Base", true, 1, solid(2, 2, {10, 20, 30, 255}));
        const Result<CanvasInfo> made = r->store.create("c", d, "test");
        r->canvas = made->id, r->head = made->head;
        ExternalEditor editor{"ai.storyteller.photocraft", "PhotoCraft", "/usr/share/applications/ai.storyteller.photocraft.desktop", "photocraft"};
        Rig *raw = r.get();
        r->session = std::make_unique<EditInSession>(r->store.root(), r->canvas, editor, [raw](const ExternalEditor &, const QString &file) {
            raw->launched << file;
            return raw->refuse;
        });
        r->session->setSettle(15);
        return r;
    }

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
        write(r->session->file(), savedLayers({"Base", "Edit"}));
        QTest::qWait(80);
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
        QTest::qWait(80);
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
        write(r->session->file(), QByteArray("not a photoshop file"));
        QTest::qWait(80);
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
        // after a save came back the head is the new base: a new file, named for the new head, is made
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        write(file, savedLayers({"Base", "Edit"}));
        QTRY_COMPARE(landed.count(), 1);
        QVERIFY(r->session->open().isEmpty());
        QCOMPARE(r->launched.last(), file); // the base moved with the save, so it is the file as it is, not a new export
    }

    void aFileLeftByAStoppedSessionStaysAndIsLookedAtWhenOpenedAgain() {
        auto r = rig();
        QVERIFY(r->session->open().isEmpty());
        const QString file = r->session->file();
        r->session->stop();
        QCOMPARE(r->session->state(), EditInSession::State::Closed);
        write(file, savedLayers({"Base", "Saved while stopped"}));
        QTest::qWait(80);
        QCOMPARE(r->store.log(r->canvas)->size(), size_t(1)); // nothing watched, nothing stored
        QSignalSpy landed(r->session.get(), &EditInSession::landed);
        QVERIFY(r->session->open().isEmpty());
        QTRY_COMPARE(landed.count(), 1); // the editor's side is not lost
        QCOMPARE(r->store.loadTree(r->canvas, r->store.info(r->canvas)->head)->layers.back().name, QString("Saved while stopped"));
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
        sessions.setLauncher([&launched](const ExternalEditor &editor, const QString &file) {
            launched << editor.id + " " + file;
            return QString();
        });
        QCOMPARE(sessions.editors().size(), size_t(2));
        QVERIFY(!sessions.start(r->store.root(), r->canvas, "nope", {}).isEmpty());
        QVERIFY(sessions.find(r->store.root(), r->canvas) == nullptr);
        QCOMPARE(sessions.start(r->store.root(), r->canvas, "krita", {}), QString());
        EditInSession *first = sessions.find(r->store.root(), r->canvas);
        QVERIFY(first);
        QCOMPARE(sessions.start(r->store.root(), r->canvas, "krita", {}), QString());
        QCOMPARE(sessions.find(r->store.root(), r->canvas), first); // the same session opens the same file again
        QCOMPARE(launched.size(), 2);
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
