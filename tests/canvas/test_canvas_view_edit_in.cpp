// Edit in an external editor, in the Canvas view's model (#847, slice 8): the editors the menu lists, the canvas's session as the
// status line and the question read it, the notice with Undo when a save comes back, and the registry of sessions (one per canvas).
// Seam: canvas/canvas_view_model.h and canvas/edit_in_session.h with a store, a data folder and a launcher of the test's own: no
// program starts and no window opens.

#include <QDir>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "../psd_raw.h"
#include "canvas/canvas_view_model.h"
#include "engine/canvas_layer_ops.h"
#include "engine/canvas_store.h"
#include "engine/psd_file.h"

using namespace fugue;
using namespace psdraw;

namespace {

void entry(const QString &dir, const QString &id, const QString &name) {
    QVERIFY(QDir().mkpath(dir + "/applications"));
    QFile f(dir + "/applications/" + id + ".desktop");
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(("[Desktop Entry]\nType=Application\nName=" + name + "\nExec=" + name.toLower() + " %F\nMimeType=image/vnd.adobe.photoshop;\n").toUtf8());
}

void write(const QString &path, const QByteArray &bytes) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(bytes);
}

QByteArray savedLayers(const QStringList &names) {
    mask::PsdImage image;
    image.width = 2, image.height = 2;
    for (const QString &name : names) {
        mask::PsdLayer l;
        l.info.name = name;
        l.pixels = mask::MaskPaint(2, 2, 4);
        l.pixels.fill({200, 10, 10, 255});
        image.layers.push_back(l);
    }
    image.merged = mask::MaskPaint(2, 2, 4);
    image.merged.fill({77, 77, 77, 255});
    return mask::paintToPsd(image)->bytes;
}

QByteArray savedWithLoss() {
    RawLayer base, adjust;
    base.name = "Base";
    adjust.name = "Curves 1", adjust.pixels = false, adjust.tags = block("curv", QByteArray(4, '\0'));
    return rawPsd({base, adjust});
}

} // namespace

class TestCanvasViewEditIn : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_n = 0;

    struct Rig {
        EditInSessions sessions;
        CanvasViewModel view;
        QString root, canvas, head;
        QStringList launched;
        EditorFailed failed;
    };
    std::unique_ptr<Rig> rig(const QStringList &editorNames) {
        auto r = std::make_unique<Rig>();
        const QString base = m_dir.filePath(QString("r%1").arg(m_n++));
        const QString data = base + "/data";
        for (const QString &name : editorNames)
            entry(data, name == "PhotoCraft" ? "ai.storyteller.photocraft" : name.toLower(), name);
        r->sessions.setDataDirs({data});
        Rig *raw = r.get();
        r->sessions.setLauncher([raw](const ExternalEditor &, const QString &file, const EditorFailed &failed) {
            raw->launched << file;
            raw->failed = failed;
            return QString();
        });
        r->root = base + "/store";
        canvas::CanvasStore store(r->root);
        mask::PaintDocument d(2, 2);
        mask::MaskPaint solid(2, 2, 4);
        solid.fill({10, 20, 30, 255});
        d.loadLayer(mask::LayerKind::Paint, "Base", true, 1, solid);
        const auto made = store.create("c", d, "test");
        r->canvas = made->id, r->head = made->head;
        r->view.setEditIn(&r->sessions);
        r->view.setStoreRoot(r->root);
        r->view.setCanvasId(r->canvas);
        return r;
    }

private slots:
    void theMenuListsTheInstalledEditorsPhotoCraftFirst() {
        auto r = rig({"Krita", "PhotoCraft", "GIMP"});
        const QVariantList rows = r->view.editors();
        QStringList names;
        for (const QVariant &row : rows)
            names << row.toMap().value("name").toString();
        QCOMPARE(names, (QStringList{"PhotoCraft", "GIMP", "Krita"}));
        QCOMPARE(rows[0].toMap().value("id").toString(), QString("ai.storyteller.photocraft"));
        auto none = rig({});
        QVERIFY(none->view.editors().isEmpty());
    }

    void startingOpensTheShownRevisionAndTheStatusLineSaysSo() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(!r->view.editIn().value("active").toBool());
        QSignalSpy changed(&r->view, &CanvasViewModel::editInChanged);
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        QVERIFY(changed.count() > 0);
        QCOMPARE(r->launched.size(), 1);
        const QVariantMap now = r->view.editIn();
        QVERIFY(now.value("active").toBool());
        QVERIFY(!now.value("asking").toBool());
        QCOMPARE(now.value("editor").toString(), QString("PhotoCraft"));
        QVERIFY(now.value("status").toString().contains("PhotoCraft"));
        // one session per canvas: starting again opens the same file
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        QCOMPARE(r->launched.size(), 2);
        QCOMPARE(r->launched[0], r->launched[1]);
        r->view.stopEditIn();
        QVERIFY(!r->view.editIn().value("active").toBool());
        QVERIFY(QFileInfo::exists(r->launched[0])); // the file stays
    }

    void anEditorThatIsGoneOrCannotStartIsAnErrorInWords() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(!r->view.startEditIn("nope"));
        QVERIFY(!r->view.error().isEmpty());
        r->sessions.setLauncher([](const ExternalEditor &editor, const QString &, const EditorFailed &) { return editor.name + " could not be started."; });
        QVERIFY(!r->view.startEditIn("ai.storyteller.photocraft"));
        QCOMPARE(r->view.error(), QString("PhotoCraft could not be started."));
        QVERIFY(!r->view.editIn().value("active").toBool());
    }

    void aSaveThatLosesNothingMovesTheHeadWithANoticeAndUndo() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        r->sessions.find(r->root, r->canvas)->setSettle(15);
        write(r->launched[0], savedLayers({"Base", "Edit"}));
        QTRY_VERIFY(r->view.head() != r->head);
        QCOMPARE(r->view.revisionB(), r->view.head()); // the view went along
        QVERIFY(r->view.headNotice().contains("PhotoCraft"));
        QCOMPARE(r->view.layers().size(), 2);
        QVERIFY(r->view.canUndo());
        QVERIFY(r->view.undo());
        QCOMPARE(r->view.head(), r->head);
    }

    void aSaveThatWouldLoseSomethingAsksAndEachAnswerIsOneRevision() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        r->sessions.find(r->root, r->canvas)->setSettle(15);
        write(r->launched[0], savedWithLoss());
        QTRY_VERIFY(r->view.editIn().value("asking").toBool());
        QVariantMap ask = r->view.editIn();
        QCOMPARE(ask.value("losses").toStringList().size(), 1);
        QVERIFY(ask.value("losses").toStringList()[0].contains("adjustment layer"));
        QVERIFY(ask.value("hasMerged").toBool());
        QVERIFY(!ask.value("movedOn").toBool());
        QVERIFY(ask.value("status").toString().contains("answer"));
        QCOMPARE(r->view.head(), r->head); // nothing stored yet
        r->view.answerEditIn("picture");
        QVERIFY(!r->view.editIn().value("asking").toBool());
        QVERIFY(r->view.head() != r->head);
        QVERIFY(r->view.headNotice().contains("one layer"));
        QCOMPARE(r->view.layers().size(), 1);
        // keep editing stores nothing
        const QString head = r->view.head();
        write(r->launched[0], savedWithLoss() + QByteArray(2, '\0'));
        QTRY_VERIFY(r->view.editIn().value("asking").toBool());
        r->view.answerEditIn("keep");
        QVERIFY(!r->view.editIn().value("asking").toBool());
        QCOMPARE(r->view.head(), head);
    }

    void noEditorNamedIsTheFirstOneAsFromThePaletteOrAShortcut() {
        auto r = rig({"Krita", "PhotoCraft"});
        QVERIFY(r->view.startEditIn(""));
        QCOMPARE(r->view.editIn().value("editor").toString(), QString("PhotoCraft"));
    }

    void editInAgainWhileTheQuestionWaitsShowsItAgainAndStartsNothing() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        r->sessions.find(r->root, r->canvas)->setSettle(15);
        write(r->launched[0], savedWithLoss());
        QTRY_VERIFY(r->view.editIn().value("asking").toBool());
        QSignalSpy asked(&r->view, &CanvasViewModel::editInQuestion);
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        QCOMPARE(asked.count(), 1);
        QCOMPARE(r->launched.size(), 1); // no second editor start, no new file
        QVERIFY(r->view.editIn().value("asking").toBool());
        // asking for another editor's start shows the same question too
        QVERIFY(r->view.startEditIn(""));
        QCOMPARE(asked.count(), 2);
        QCOMPARE(r->view.editIn().value("editor").toString(), QString("PhotoCraft"));
    }

    void anEditorThatFailsLaterIsAnErrorAndTheLineGoes() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        QVERIFY(r->view.editIn().value("active").toBool());
        r->failed("PhotoCraft could not be started: no such application");
        QTRY_VERIFY(!r->view.editIn().value("active").toBool());
        QCOMPARE(r->view.error(), QString("PhotoCraft could not be started: no such application"));
    }

    void anotherRevisionSaysThatSavesToTheEarlierFileNoLongerComeBack() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        QVERIFY(!r->view.editIn().value("status").toString().contains("earlier"));
        canvas::CanvasStore store(r->root);
        canvas::LayerEdit hide;
        hide.op = canvas::LayerOp::Visible;
        hide.layers = {0};
        hide.flag = false;
        const auto edit = store.editLayers(r->canvas, r->head, hide, "test");
        QVERIFY(edit && edit->move.moved);
        r->view.refresh();
        QCOMPARE(r->view.revisionB(), edit->revision.id);
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        QCOMPARE(r->launched.size(), 2);
        QVERIFY(r->launched[1] != r->launched[0]);
        QVERIFY(r->view.editIn().value("status").toString().contains("earlier file"));
    }

    void aSaveWhoseLayersCannotBeReadAsksWithTheLayersOffered() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        r->sessions.find(r->root, r->canvas)->setSettle(15);
        RawLayer bad;
        bad.name = "Bad", bad.zip = QByteArray("not a zlib stream");
        write(r->launched[0], rawPsd({bad}));
        QTRY_VERIFY(r->view.editIn().value("asking").toBool());
        const QVariantMap ask = r->view.editIn();
        QVERIFY(ask.value("hasMerged").toBool());
        QVERIFY(!ask.value("layersReadable").toBool());
        QVERIFY(ask.value("losses").toStringList().first().contains("cannot be brought back"));
        r->view.answerEditIn("picture");
        QVERIFY(r->view.head() != r->head);
    }

    void theSessionOutlivesTheViewShowingAnotherCanvasAndComesBack() {
        auto r = rig({"PhotoCraft"});
        QVERIFY(r->view.startEditIn("ai.storyteller.photocraft"));
        canvas::CanvasStore store(r->root);
        mask::PaintDocument d(2, 2);
        d.loadLayer(mask::LayerKind::Paint, "Other", true, 1, mask::MaskPaint(2, 2, 4));
        const QString other = store.create("other", d, "test")->id;
        r->view.setCanvasId(other);
        QVERIFY(!r->view.editIn().value("active").toBool());
        QVERIFY(r->sessions.find(r->root, r->canvas) != nullptr);
        r->view.setCanvasId(r->canvas);
        QVERIFY(r->view.editIn().value("active").toBool());
    }
};

QTEST_MAIN(TestCanvasViewEditIn)
#include "test_canvas_view_edit_in.moc"
