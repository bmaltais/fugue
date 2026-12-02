// Photoshop files and the canvas store (#227): a canvas with groups goes out as a PSD with layer groups and comes back with
// the same groups, in one revision; what Fugue cannot keep as a group is flattened and said. Seam: engine/canvas_psd.h.

#include <QTemporaryDir>
#include <QtTest>

#include <functional>

#include "engine/canvas_layer_ops.h"
#include "engine/canvas_psd.h"
#include "engine/canvas_store.h"
#include "../psd_raw.h"

using namespace fugue;
using namespace fugue::canvas;
using namespace fugue::mask;

namespace {

MaskPaint solid(int w, int h, Rgba c) {
    MaskPaint m(w, h, 4);
    m.fill(c);
    return m;
}

LayerEdit op(LayerOp o, std::vector<int> layers) {
    LayerEdit e;
    e.op = o;
    e.layers = std::move(layers);
    return e;
}

// Base, then a group "Pair" (A, B) at 50 % in Multiply, hidden C on top; B has a layer mask.
Result<CanvasInfo> groupedCanvas(CanvasStore &store, QString *head) {
    PaintDocument d(20, 12);
    d.loadLayer(LayerKind::Paint, "Base", true, 1, solid(20, 12, {40, 80, 120, 255}));
    d.loadLayer(LayerKind::Paint, "A", true, 1, solid(20, 12, {200, 30, 30, 255}));
    LayerInfo b;
    b.name = "B";
    b.opacity = 0.75;
    const MaskPaint mask(20, 12, std::vector<uint8_t>(20 * 12, 100), 1);
    d.loadLayer(b, solid(20, 12, {10, 200, 10, 200}), &mask);
    d.loadLayer(LayerKind::Paint, "C", false, 1, solid(20, 12, {0, 0, 0, 90}));
    Result<CanvasInfo> made = store.create("g", d, "test");
    if (!made)
        return made;
    LayerEdit group = op(LayerOp::Group, {1, 2});
    group.text = "Pair";
    Result<Commit> c = store.editLayers(made->id, made->head, group, "test");
    if (!c)
        return Result<CanvasInfo>(c.errors());
    LayerEdit fade = op(LayerOp::Opacity, {1});
    fade.number = 0.5;
    c = store.editLayers(made->id, c->revision.id, fade, "test");
    LayerEdit blend = op(LayerOp::Blend, {1});
    blend.text = "multiply";
    c = store.editLayers(made->id, c->revision.id, blend, "test");
    if (!c)
        return Result<CanvasInfo>(c.errors());
    *head = c->revision.id;
    return made;
}

// The revision exported, an editor's layer added on top and written again (what a save in an editor looks like), with `extra`
// done to the image first.
QByteArray editedPsd(const CanvasStore &store, const QString &canvas, const QString &revision, const std::function<void(PsdImage &)> &extra = {}) {
    PictureExport options;
    options.format = "psd";
    const QByteArray out = exportRevisionAsPsd(store, canvas, revision, options)->bytes;
    Result<PsdImported> read = paintFromPsdLayers(out, true);
    PsdImage image;
    image.width = read->width, image.height = read->height;
    image.layers = read->layers;
    PsdLayer added;
    added.info.name = "Edit";
    added.pixels = solid(read->width, read->height, {250, 10, 10, 128});
    image.layers.push_back(added);
    image.merged = solid(read->width, read->height, {90, 90, 90, 255});
    if (extra)
        extra(image);
    return paintToPsd(image)->bytes;
}

// A canvas with what a .psd cannot hold: a locked, 70 % background with an origin, a painted selection layer between two pictures.
Result<CanvasInfo> canvasWithFugueOnlyData(CanvasStore &store, QString *head) {
    PaintDocument d(8, 8);
    LayerInfo background;
    background.name = "Background";
    background.opacity = 0.7;
    background.locked = true;
    background.producer = "canvas-write:node-1";
    background.created = "2026-12-01T10:00:00Z";
    d.loadLayer(background, solid(8, 8, {10, 20, 30, 255}));
    d.loadLayer(LayerKind::Mask, "Selection", true, 1, MaskPaint(8, 8, std::vector<uint8_t>(64, 200), 1));
    d.loadLayer(LayerKind::Paint, "Top", true, 1, solid(8, 8, {200, 100, 50, 128}));
    Result<CanvasInfo> made = store.create("fugue-only", d, "test");
    if (made)
        *head = made->head;
    return made;
}

} // namespace

class TestCanvasPsd : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

private slots:
    void aGroupGoesOutAsALayerGroupAndComesBackAsAGroup() {
        CanvasStore store(m_dir.filePath("a"));
        QString head;
        const Result<CanvasInfo> made = groupedCanvas(store, &head);
        QVERIFY2(made, qPrintable(made.error().message));
        QVERIFY(treeHasGroup(store.loadTree(made->id, head).value()));
        PictureExport options;
        options.format = "psd";
        const Result<ExportedPicture> out = exportRevisionAsPsd(store, made->id, head, options);
        QVERIFY2(out, qPrintable(out.error().message));
        QVERIFY(out->notes.isEmpty());
        QCOMPARE(out->bytes, exportRevisionAsPsd(store, made->id, head, options)->bytes); // deterministic

        CanvasStore other(m_dir.filePath("b"));
        const Result<CanvasInfo> back = importPsd(other, "back", out->bytes, "import");
        QVERIFY2(back, qPrintable(back.error().message));
        QVERIFY(back.warnings().isEmpty());
        const Tree before = store.loadTree(made->id, head).value();
        const Tree after = other.loadTree(back->id, back->head).value();
        QCOMPARE(other.log(back->id)->size(), size_t(1)); // one revision, not an import and then an edit
        QCOMPARE(after.layers.size(), before.layers.size());
        for (size_t i = 0; i < before.layers.size(); ++i) {
            QCOMPARE(after.layers[i].name, before.layers[i].name);
            QCOMPARE(after.layers[i].group, before.layers[i].group);
            QCOMPARE(after.layers[i].visible, before.layers[i].visible);
            QCOMPARE(after.layers[i].compositeOp, before.layers[i].compositeOp);
            QVERIFY(qAbs(after.layers[i].opacity - before.layers[i].opacity) < 1.0 / 255);
            QCOMPARE(after.layers[i].children.size(), before.layers[i].children.size());
        }
        const LayerRecord &pair = after.layers[1];
        QVERIFY(pair.group);
        QCOMPARE(pair.children[0].name, QString("A"));
        QCOMPARE(pair.children[1].name, QString("B"));
        QVERIFY(pair.children[1].hasMask);
        // the picture is the same
        QCOMPARE(other.load(back->id, back->head)->flatten().pixels(), store.load(made->id, head)->flatten().pixels());
        // and writing what came back gives the same file
        QCOMPARE(exportRevisionAsPsd(other, back->id, back->head, options)->bytes, out->bytes);
    }

    void aCanvasWithoutGroupsIsTheDocumentPath() {
        CanvasStore store(m_dir.filePath("c"));
        PaintDocument d(8, 8);
        d.loadLayer(LayerKind::Paint, "One", true, 1, solid(8, 8, {1, 2, 3, 255}));
        d.loadLayer(LayerKind::Mask, "Sel", true, 1, MaskPaint(8, 8, 1));
        const Result<CanvasInfo> made = store.create("flat", d, "test");
        PictureExport options;
        options.format = "psd";
        const Result<ExportedPicture> out = exportRevisionAsPsd(store, made->id, made->head, options);
        QVERIFY(out);
        QCOMPARE(out->bytes, paintToPsd(store.load(made->id, made->head).value())->bytes);
        QCOMPARE(out->notes.size(), 1);
    }

    void aResizedExportFlattensGroupsAndSaysSo() {
        CanvasStore store(m_dir.filePath("d"));
        QString head;
        const Result<CanvasInfo> made = groupedCanvas(store, &head);
        PictureExport options;
        options.format = "psd";
        options.scale = 0.5; // resized: the groups are one layer each, and it says so
        const Result<ExportedPicture> out = exportRevisionAsPsd(store, made->id, head, options);
        QVERIFY(out);
        QCOMPARE(out->width, 10);
        QCOMPARE(out->notes.size(), 1);
    }

    void aGroupThatHoldsNothingIsDroppedWithAWarning() {
        PsdImage image;
        image.width = 20, image.height = 12;
        PsdLayer group;
        group.group = true;
        group.info.name = "Folder";
        image.layers.push_back(group);
        image.merged = solid(20, 12, {5, 6, 7, 255});
        const Result<PsdExported> bytes = paintToPsd(image);
        QVERIFY(bytes);
        const Result<PsdImported> none = paintFromPsdSettled(bytes->bytes);
        QVERIFY(none);
        QVERIFY(none->layers.empty());
        QCOMPARE(none.warnings().size(), 1);
    }

    void aSaveComesBackAsOneNewRevisionOfTheSameCanvas() {
        CanvasStore store(m_dir.filePath("h"));
        QString head;
        const Result<CanvasInfo> made = groupedCanvas(store, &head);
        const size_t before = store.log(made->id)->size();
        const QByteArray saved = editedPsd(store, made->id, head);
        const Result<Commit> back = bringBackPsd(store, made->id, saved, PsdBringBack::Layers, head, "canvas-view:edit-in");
        QVERIFY2(back, qPrintable(back.error().message));
        QVERIFY(back->move.moved);
        QCOMPARE(back->revision.parent, head);
        QCOMPARE(back->revision.producer, QString("canvas-view:edit-in"));
        QCOMPARE(store.info(made->id)->head, back->revision.id);
        QCOMPARE(store.log(made->id)->size(), before + 1);
        QVERIFY(store.candidates(made->id)->empty()); // on the head, not a candidate to review
        const Tree tree = store.loadTree(made->id, back->revision.id).value();
        QCOMPARE(tree.layers.size(), size_t(4)); // Base, Pair, C and the new one: groups kept, the head's layers beside it
        QCOMPARE(tree.layers.back().name, QString("Edit"));
        QVERIFY(tree.layers[1].group);
        QCOMPARE(tree.layers[1].children.size(), size_t(2));
        // undo goes back to where it was exported from
        const Result<HeadMove> undone = store.undo(made->id, back->revision.id);
        QVERIFY(undone);
        QVERIFY(undone->moved);
        QCOMPARE(undone->head, head);
    }

    void aSaveOnAHeadThatMovedOnIsRefusedAndStoresNothing() {
        CanvasStore store(m_dir.filePath("i"));
        QString head;
        const Result<CanvasInfo> made = groupedCanvas(store, &head);
        const QByteArray saved = editedPsd(store, made->id, head);
        const Result<Commit> other = bringBackPsd(store, made->id, saved, PsdBringBack::Layers, head, "canvas-view:edit-in");
        QVERIFY(other && other->move.moved);
        const size_t length = store.log(made->id)->size();
        const Result<Commit> stale = bringBackPsd(store, made->id, editedPsd(store, made->id, head), PsdBringBack::Layers, head, "canvas-view:edit-in");
        QVERIFY(stale);
        QVERIFY(!stale->move.moved);
        QCOMPARE(stale->move.head, other->revision.id);
        QCOMPARE(store.info(made->id)->head, other->revision.id);
        QCOMPARE(store.log(made->id)->size(), length);
        // the moved-on head takes it when it is the expected one: the file replaces what was there (Undo gets it back)
        const QByteArray again = editedPsd(store, made->id, head, [](PsdImage &image) { image.layers.back().info.name = "Edit 2"; });
        const Result<Commit> onNew = bringBackPsd(store, made->id, again, PsdBringBack::Layers, other->revision.id, "canvas-view:edit-in");
        QVERIFY(onNew && onNew->move.moved);
        QCOMPARE(onNew->revision.parent, other->revision.id);
    }

    void thePictureAsTheEditorDrewItIsOneLayer() {
        CanvasStore store(m_dir.filePath("j"));
        QString head;
        const Result<CanvasInfo> made = groupedCanvas(store, &head);
        const QByteArray saved = editedPsd(store, made->id, head);
        const Result<Commit> back = bringBackPsd(store, made->id, saved, PsdBringBack::Merged, head, "canvas-view:edit-in");
        QVERIFY2(back, qPrintable(back.error().message));
        QVERIFY(back->move.moved);
        QCOMPARE(back->revision.parent, head);
        const Tree tree = store.loadTree(made->id, back->revision.id).value();
        QCOMPARE(tree.layers.size(), size_t(1));
        QVERIFY(!tree.layers[0].group);
        const MaskPaint drawn = store.load(made->id, back->revision.id)->flatten();
        QCOMPARE(int(drawn.pixels()[0]), 90); // the merged picture of the file, not the layers'
    }

    void aSaveWithNothingNewMakesNoRevision() {
        CanvasStore store(m_dir.filePath("k"));
        PaintDocument d(8, 8);
        d.loadLayer(LayerKind::Paint, "One", true, 1, solid(8, 8, {1, 2, 3, 255}));
        const Result<CanvasInfo> made = store.create("flat", d, "test");
        const QByteArray same = paintToPsd(store.load(made->id, made->head).value())->bytes;
        const Result<Commit> back = bringBackPsd(store, made->id, same, PsdBringBack::Layers, made->head, "canvas-view:edit-in");
        QVERIFY(back);
        QVERIFY(!back->move.moved);
        QCOMPARE(back->move.head, made->head);
        QCOMPARE(store.log(made->id)->size(), size_t(1));
        QVERIFY(!bringBackPsd(store, made->id, QByteArray("junk"), PsdBringBack::Layers, made->head, "x"));
    }

    void aSavedPsdKeepsTheSelectionLayersAndTheLockAndOriginOfTheRevisionItCameFrom() {
        CanvasStore store(m_dir.filePath("keep"));
        QString head;
        const Result<CanvasInfo> made = canvasWithFugueOnlyData(store, &head);
        QVERIFY(made);
        // an editor adds a layer on top; the file never held the selection layer, the lock or the origin
        const QByteArray saved = editedPsd(store, made->id, head);
        const Result<Commit> back = bringBackPsd(store, made->id, saved, PsdBringBack::Layers, head, "canvas-view:edit-in", head);
        QVERIFY2(back, qPrintable(back.error().message));
        QVERIFY(back->move.moved);
        const Tree tree = store.loadTree(made->id, back->revision.id).value();
        QCOMPARE(tree.layers.size(), size_t(4)); // Background, Selection, Top, Edit
        QCOMPARE(tree.layers[1].name, QString("Selection"));
        QCOMPARE(int(tree.layers[1].kind), int(LayerKind::Mask));
        QCOMPARE(tree.layers[1].tiles, store.loadTree(made->id, head)->layers[1].tiles); // as it was
        QVERIFY(tree.layers[0].locked);
        QCOMPARE(tree.layers[0].producer, QString("canvas-write:node-1"));
        QCOMPARE(tree.layers[0].created, QString("2026-12-01T10:00:00Z"));
        QCOMPARE(tree.layers[0].opacity, 0.7); // the file's byte (179) rounds to it: the exact value stays
        QVERIFY(!tree.layers[2].locked);
        // without the revision it came from, they are what was lost before
        CanvasStore other(m_dir.filePath("keep-lost"));
        QString otherHead;
        const Result<CanvasInfo> twin = canvasWithFugueOnlyData(other, &otherHead);
        const Result<Commit> lost = bringBackPsd(other, twin->id, editedPsd(other, twin->id, otherHead), PsdBringBack::Layers, otherHead, "canvas-view:edit-in");
        const Tree bare = other.loadTree(twin->id, lost->revision.id).value();
        QCOMPARE(bare.layers.size(), size_t(3));
        QVERIFY(!bare.layers[0].locked);
    }

    void anUnchangedSaveOfTheRealExportMakesNoRevision() {
        CanvasStore store(m_dir.filePath("same"));
        QString head;
        const Result<CanvasInfo> made = canvasWithFugueOnlyData(store, &head);
        PictureExport options;
        options.format = "psd";
        const QByteArray exported = exportRevisionAsPsd(store, made->id, head, options)->bytes;
        const Result<Commit> back = bringBackPsd(store, made->id, exported, PsdBringBack::Layers, head, "canvas-view:edit-in", head);
        QVERIFY2(back, qPrintable(back.error().message));
        QVERIFY2(!back->move.moved, "the selection layer, the lock and the origin were not carried over");
        QCOMPARE(store.log(made->id)->size(), size_t(1));
    }

    void thePictureOnlyBringBackKeepsTheSelectionLayersToo() {
        CanvasStore store(m_dir.filePath("picture"));
        QString head;
        const Result<CanvasInfo> made = canvasWithFugueOnlyData(store, &head);
        const Result<Commit> back = bringBackPsd(store, made->id, editedPsd(store, made->id, head), PsdBringBack::Merged, head, "canvas-view:edit-in", head);
        QVERIFY(back && back->move.moved);
        const Tree tree = store.loadTree(made->id, back->revision.id).value();
        QCOMPARE(tree.layers.size(), size_t(2)); // the picture, and the selection
        QVERIFY(std::any_of(tree.layers.begin(), tree.layers.end(), [](const LayerRecord &l) { return l.kind == LayerKind::Mask && l.name == "Selection"; }));
    }

    void aLayerThatMovedOrWasRenamedByTheEditorTakesNothingFromAnotherLayer() {
        CanvasStore store(m_dir.filePath("moved"));
        QString head;
        const Result<CanvasInfo> made = canvasWithFugueOnlyData(store, &head);
        const QByteArray saved = editedPsd(store, made->id, head, [](PsdImage &image) { image.layers[0].info.name = "Renamed"; });
        const Result<Commit> back = bringBackPsd(store, made->id, saved, PsdBringBack::Layers, head, "canvas-view:edit-in", head);
        QVERIFY(back && back->move.moved);
        const Tree tree = store.loadTree(made->id, back->revision.id).value();
        QCOMPARE(tree.layers[0].name, QString("Renamed"));
        QVERIFY(!tree.layers[0].locked); // a different layer now: the lock is not its
        QVERIFY(tree.layers[0].producer.isEmpty());
    }

    void thePictureComesBackFromAFileWhoseLayersCannotBeRead() {
        CanvasStore store(m_dir.filePath("unreadable"));
        QString head;
        const Result<CanvasInfo> made = canvasWithFugueOnlyData(store, &head);
        psdraw::RawLayer bad;
        bad.name = "Bad", bad.zip = QByteArray("not a zlib stream");
        const QByteArray file = psdraw::rawPsd({bad});
        QVERIFY(!bringBackPsd(store, made->id, file, PsdBringBack::Layers, head, "canvas-view:edit-in", head));
        const Result<Commit> picture = bringBackPsd(store, made->id, file, PsdBringBack::Merged, head, "canvas-view:edit-in", head);
        QVERIFY2(picture, qPrintable(picture.error().message));
        QVERIFY(picture->move.moved);
    }

    void nestedGroupsRoundTrip() {
        CanvasStore store(m_dir.filePath("f"));
        PsdImage image;
        image.width = 6, image.height = 6;
        const auto leaf = [](const QString &name) {
            PsdLayer l;
            l.info.name = name;
            l.pixels = solid(6, 6, {9, 9, 9, 255});
            return l;
        };
        PsdLayer inner;
        inner.group = true;
        inner.info.name = "Inner";
        inner.children = {leaf("x"), leaf("y")};
        PsdLayer outer;
        outer.group = true;
        outer.info.name = "Outer";
        outer.children = {leaf("w"), inner};
        image.layers = {leaf("bottom"), outer};
        image.merged = solid(6, 6, {9, 9, 9, 255});
        const Result<CanvasInfo> made = importPsd(store, "nested", paintToPsd(image)->bytes, "import");
        QVERIFY2(made, qPrintable(made.error().message));
        const Tree tree = store.loadTree(made->id, made->head).value();
        QCOMPARE(tree.layers.size(), size_t(2));
        QCOMPARE(tree.layers[1].name, QString("Outer"));
        QCOMPARE(tree.layers[1].children.size(), size_t(2));
        QCOMPARE(tree.layers[1].children[1].name, QString("Inner"));
        QCOMPARE(tree.layers[1].children[1].children.size(), size_t(2));
        QCOMPARE(groupDepth(tree.layers[1]), 2);
    }
};

QTEST_GUILESS_MAIN(TestCanvasPsd)
#include "test_canvas_psd.moc"
