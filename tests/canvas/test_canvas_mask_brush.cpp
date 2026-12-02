// The Canvas view's mask brush (#230), the model alone: Add mask is one revision with a fully revealing mask and the
// brush then targets it; strokes painted into the view's MaskLayer are batched into ONE revision once the brush rests
// (producer canvas-view:mask-paint), their unchanged tiles shared; undo goes back one revision and the mask is read again;
// invert, fill and clear are one revision each; another layer ends the target; a painted selection (Quick Mask) is
// stored by content and written to the followed Canvas Region's `selection` input as one undo step.
// No window: CanvasViewModel on a store of the test's own, and a MaskLayer item outside any scene.

#include <QQuickStyle>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas/canvas_view_model.h"
#include "canvas/mask_layer.h"
#include "canvas/paint_target.h"
#include "canvas_app.h"
#include "engine/canvas_store.h"

using namespace fugue;
using namespace fugue::mask;

namespace {

MaskPaint solid(int w, int h, Rgba c) {
    MaskPaint m(w, h, 4);
    m.fill(c);
    return m;
}

// Base (0), Top (1), on a 512 px canvas: four tiles a side of 256.
PaintDocument sample() {
    PaintDocument d(512, 512);
    d.loadLayer(LayerKind::Paint, "Base", true, 1, solid(512, 512, {30, 60, 200, 255}));
    d.loadLayer(LayerKind::Paint, "Top", true, 1, solid(512, 512, {200, 10, 10, 255}));
    return d;
}

void stroke(MaskLayer &layer, double x0, double y0, double x1, double y1, bool erase) {
    layer.beginStroke(erase, 30, 1, x0, y0);
    layer.strokeTo((x0 + x1) / 2, (y0 + y1) / 2);
    layer.strokeTo(x1, y1);
    layer.endStroke();
}

} // namespace

class TestCanvasMaskBrush : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_canvas, m_head;

    canvas::CanvasStore store() const { return canvas::CanvasStore(m_dir.filePath("store")); }
    void open(CanvasViewModel &model, MaskLayer &layer) {
        model.setStoreRoot(m_dir.filePath("store"));
        model.setCanvasId(m_canvas);
        model.setMaskLayer(&layer);
        model.setMaskIdle(60);
        QTRY_COMPARE(model.revisionB(), m_head);
    }
    int revisionCount() const { return int(store().log(m_canvas).value().size()); }
    canvas::LayerRecord top() const {
        const auto head = store().info(m_canvas)->head;
        return store().tree(store().revision(m_canvas, head)->tree)->layers[1];
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void init() {
        QDir(m_dir.filePath("store")).removeRecursively();
        const auto made = store().create("Masks", sample(), "new");
        QVERIFY(made);
        m_canvas = made->id;
        m_head = made->head;
    }

    void addMaskIsOneRevisionAndTargetsTheNewMask() {
        CanvasViewModel model;
        MaskLayer layer;
        open(model, layer);
        QCOMPARE(model.maskTarget(), -1);
        QVERIFY(model.addMask(1));
        QCOMPARE(revisionCount(), 2);
        QCOMPARE(store().revision(m_canvas, model.head())->producer, QString("canvas-view:mask-add"));
        QVERIFY(top().hasMask);
        QCOMPARE(model.maskTarget(), 1);
        QCOMPARE(model.selection(), (QVariantList{1}));
        QCOMPARE(layer.valueAt(10, 10), 255); // fully revealing
        QCOMPARE(layer.imageSize(), QSize(512, 512));
        QVERIFY(model.addMask(1)); // a layer with a mask is only targeted again
        QCOMPARE(revisionCount(), 2);
        QCOMPARE(model.stepName(model.head()), QString("Mask added: Top"));
    }

    void strokesAreBatchedIntoOneRevisionThatSharesItsTiles() {
        CanvasViewModel model;
        MaskLayer layer;
        open(model, layer);
        QVERIFY(model.addMask(1));
        const canvas::TileMap before = top().maskTiles;
        // Two strokes in a row in one corner (a layer mask's brush hides: it erases toward black), the idle between them
        // shorter than the rest: one revision.
        model.setMaskIdle(400);
        stroke(layer, 20, 20, 80, 30, true);
        model.maskPainted();
        stroke(layer, 20, 60, 80, 70, true);
        model.maskPainted();
        QVERIFY(model.maskPending());
        QCOMPARE(revisionCount(), 2);
        QTRY_COMPARE_WITH_TIMEOUT(revisionCount(), 3, 3000);
        QVERIFY(!model.maskPending());
        QCOMPARE(store().revision(m_canvas, model.head())->producer, QString("canvas-view:mask-paint"));
        QCOMPARE(model.revisionB(), model.head());
        QCOMPARE(model.stepName(model.head()), QString("Painted: Top"));
        const canvas::TileMap after = top().maskTiles;
        int shared = 0;
        for (const auto &[key, hash] : after)
            shared += before.count(key) && before.at(key) == hash ? 1 : 0;
        QCOMPARE(int(after.size()), 4);
        QCOMPARE(shared, 3); // 512 px is four tiles of 256; the strokes touched one
    }

    // #236: a transform asked for while a mask stroke is not stored yet puts the stroke in its own revision FIRST, and is worked out on the
    // revision after it (never read from one and applied to another, which would draw it twice or stale).
    void aTransformAfterAPendingMaskStrokeIsWorkedOutOnTheRevisionAfterIt() {
        CanvasViewModel model;
        MaskLayer layer;
        open(model, layer);
        QVERIFY(model.moveLayerBy(1, 10, 0)); // the layer gets an original and a placement
        QVERIFY(model.addMask(1));            // a mask: its original is not current any more
        model.setMaskIdle(5000);
        stroke(layer, 20, 20, 80, 30, true);
        model.maskPainted();
        QVERIFY(model.maskPending());
        const int before = revisionCount();
        QVERIFY(model.turnLayer(1, true));
        QVERIFY(!model.maskPending());
        QCOMPARE(revisionCount(), before + 2); // the stroke, then the turn
        const auto head = store().info(m_canvas)->head;
        const auto parent = store().revision(m_canvas, head)->parent;
        QCOMPARE(store().revision(m_canvas, head)->producer, QString("canvas-view:transform"));
        QCOMPARE(store().revision(m_canvas, parent)->producer, QString("canvas-view:mask-paint"));
        // Turned once, from the layer as it was after the stroke (its mask has the stroke).
        const canvas::LayerRecord layerNow = top();
        QCOMPARE(layerNow.source->transform.angle, 90.0);
        QVERIFY(canvas::hasCurrentOriginal(layerNow));
        QVERIFY(layerNow.source->hasMask);
        QVERIFY(!layerNow.source->maskTiles.empty());
    }

    // #319: with a selection (painted, else a rectangle) the layer mask's brush changes only inside it; one revision per stroke group.
    void aSelectionLimitsWhereTheMaskBrushPaints() {
        CanvasViewModel model;
        MaskLayer layer, selection;
        open(model, layer);
        QVERIFY(model.addMask(1));
        selection.setImageSize(QSize(512, 512));
        layer.setClipTo(&selection);
        layer.setClipRect(QRectF(0, 0, 100, 512)); // the painted selection wins over the rectangle
        selection.fillRect(200, 0, 100, 512, false);
        model.setMaskIdle(400);
        stroke(layer, 150, 100, 350, 100, true); // erases (hides) across x 150 to 350
        stroke(layer, 20, 300, 80, 300, true);   // outside the selection: nothing
        model.maskPainted();
        QCOMPARE(layer.valueAt(180, 100), 255);
        QCOMPARE(layer.valueAt(250, 100), 0);
        QCOMPARE(layer.valueAt(320, 100), 255);
        QCOMPARE(layer.valueAt(50, 300), 255);
        QTRY_COMPARE_WITH_TIMEOUT(revisionCount(), 3, 3000);
        // No painted selection: the rectangle limits it.
        selection.clear();
        stroke(layer, 20, 400, 300, 400, true);
        QCOMPARE(layer.valueAt(50, 400), 0);
        QCOMPARE(layer.valueAt(150, 400), 255);
        // Hide all (clearMask) goes through the same clip.
        QVERIFY(model.clearMask());
        QCOMPARE(layer.valueAt(50, 450), 0);
        QCOMPARE(layer.valueAt(150, 450), 255);
    }

    void undoGoesBackOneRevisionAndReadsTheMaskAgain() {
        CanvasViewModel model;
        MaskLayer layer;
        open(model, layer);
        QVERIFY(model.addMask(1));
        stroke(layer, 100, 100, 200, 100, true);
        model.maskPainted();
        QCOMPARE(layer.valueAt(150, 100), 0);
        // Undo while the strokes rest: they are stored first, then undone: the head is the Add mask again.
        const QString added = model.head();
        QVERIFY(model.undo());
        QVERIFY(!store().redoTarget(m_canvas)->isEmpty()); // the strokes' revision, undone
        QCOMPARE(model.head(), added);
        QCOMPARE(model.maskTarget(), 1);
        QCOMPARE(layer.valueAt(150, 100), 255); // read again from the revision shown
        QVERIFY(model.redo());
        QCOMPARE(layer.valueAt(150, 100), 0);
        // Undo the mask itself: the target goes.
        QVERIFY(model.undo());
        QVERIFY(model.undo());
        QCOMPARE(model.head(), m_head);
        QCOMPARE(model.maskTarget(), -1);
    }

    void invertFillAndClearAreOneRevisionEach() {
        CanvasViewModel model;
        MaskLayer layer;
        open(model, layer);
        // The row's mask thumbnail is named by the mask's pixels: a new picture when they change, the same one when they come back.
        const auto maskThumbnail = [&model] {
            for (const QVariant &row : model.layers())
                if (row.toMap().value("position").toInt() == 1)
                    return row.toMap().value("maskThumbnail").toUrl();
            return QUrl();
        };
        QVERIFY(model.addMask(1));
        const QUrl white = maskThumbnail();
        QVERIFY(QFile::exists(white.toLocalFile()));
        QVERIFY(model.invertMask());
        QCOMPARE(revisionCount(), 3);
        QCOMPARE(layer.valueAt(5, 5), 0);
        QVERIFY(top().maskTiles.empty()); // all black: no tiles
        QCOMPARE(store().revision(m_canvas, model.head())->producer, QString("canvas-view:mask-invert"));
        QVERIFY(maskThumbnail() != white);
        QVERIFY(QFile::exists(maskThumbnail().toLocalFile()));
        QVERIFY(model.fillMask());
        QCOMPARE(revisionCount(), 4);
        QCOMPARE(maskThumbnail(), white);
        QVERIFY(model.clearMask());
        QCOMPARE(revisionCount(), 5);
        QVERIFY(!model.clearMask()); // nothing changes: nothing written
        QCOMPARE(revisionCount(), 5);
    }

    void anotherLayerOrAnEarlierStepEndsTheTarget() {
        CanvasViewModel model;
        MaskLayer layer;
        open(model, layer);
        QVERIFY(model.addMask(1));
        stroke(layer, 10, 10, 50, 10, true);
        model.maskPainted();
        model.selectLayer(0); // what was painted is stored first, as its own step
        QCOMPARE(revisionCount(), 3);
        QCOMPARE(model.maskTarget(), -1);
        QVERIFY(!model.targetMask(0)); // Base has no mask
        QVERIFY(model.targetMask(1));
        model.show(m_head); // an earlier step: nothing is painted there
        QTRY_COMPARE(model.revisionB(), m_head);
        QCOMPARE(model.maskTarget(), -1);
    }

    void aLassoRasterisesAndCombinesAsOneUndoStepEach() {
        MaskLayer sel;
        sel.setImageSize({64, 64});
        const QVariantList triangle{QPointF(10, 10), QPointF(50, 10), QPointF(10, 50)};
        QVERIFY(sel.selectPolygon(triangle, "replace"));
        QCOMPARE(sel.valueAt(15, 15), 255);
        QCOMPARE(sel.valueAt(45, 45), 0);
        const int edge = sel.valueAt(29, 30); // the hypotenuse x + y = 60 cuts this pixel in half
        QVERIFY2(edge > 60 && edge < 200, qPrintable(QString::number(edge)));
        const auto square = [](double a, double b) { return QVariantList{QPointF(a, a), QPointF(b, a), QPointF(b, b), QPointF(a, b)}; };
        QVERIFY(sel.selectPolygon(square(40, 60), "add"));
        QCOMPARE(sel.valueAt(50, 50), 255);
        QCOMPARE(sel.valueAt(15, 15), 255);
        QVERIFY(sel.selectPolygon(square(5, 20), "subtract"));
        QCOMPARE(sel.valueAt(15, 15), 0);
        QCOMPARE(sel.valueAt(25, 15), 255);
        sel.undo();
        QCOMPARE(sel.valueAt(15, 15), 255);
        QVERIFY(sel.selectPolygon(square(12, 50), "intersect")); // only what both hold stays (#238)
        QCOMPARE(sel.valueAt(15, 15), 255);
        QCOMPARE(sel.valueAt(45, 45), 255);
        QCOMPARE(sel.valueAt(10, 10), 0); // the selection outside the new area
        QCOMPARE(sel.valueAt(55, 55), 0);
        QCOMPARE(sel.valueAt(30, 45), 0); // the new area outside the selection
        sel.undo();                       // one step
        QCOMPARE(sel.valueAt(55, 55), 255);
        // With a feathered one the softer of the two stays; with an empty one nothing does, and a second time changes nothing.
        mask::MaskPaint soft(64, 64, std::vector<uint8_t>(64 * 64, 100), 1);
        QVERIFY(sel.combine(soft, "intersect"));
        QCOMPARE(sel.valueAt(15, 15), 100);
        QCOMPARE(sel.valueAt(0, 0), 0);
        QVERIFY(!sel.combine(soft, "intersect"));
        sel.undo();
        QVERIFY(sel.combine(mask::MaskPaint(64, 64), "intersect"));
        QVERIFY(sel.isEmpty());
        QVERIFY(!sel.combine(soft, "intersect")); // an empty selection stays empty
        sel.undo();
        QVERIFY(sel.selectPolygon(square(40, 60), "replace")); // a new selection drops the old one
        QCOMPARE(sel.valueAt(15, 15), 0);
        QVERIFY(!sel.selectPolygon({QPointF(1, 1), QPointF(5, 5)}, "replace")); // two points are no area
        // The same polygon makes the same stored selection: content-addressed, so the replay is exact.
        MaskLayer again;
        again.setImageSize({64, 64});
        again.selectPolygon(square(40, 60), "replace");
        QCOMPARE(store().storeSelection(sel.paint()).value(), store().storeSelection(again.paint()).value());
    }

    void aSelectionFromALayerIsItsMaskOrItsAlpha() {
        CanvasViewModel model;
        MaskLayer layer, sel;
        open(model, layer);
        QVERIFY(!model.selectFromLayer(1, true, &sel, "replace")); // no mask yet
        QVERIFY(model.addMask(1));
        stroke(layer, 20, 20, 80, 30, true);
        model.maskPainted();
        QVERIFY(model.commitMask());
        QVERIFY(model.selectFromLayer(1, true, &sel, "replace"));
        QCOMPARE(sel.paint().pixels(), layer.paint().pixels());
        QVERIFY(model.selectFromLayer(1, false, &sel, "replace")); // Top is opaque all over
        QCOMPARE(sel.valueAt(25, 25), 255);
        sel.undo();
        QCOMPARE(sel.paint().pixels(), layer.paint().pixels());
        // Taken to a rectangle that is the same: false and no step, so the view keeps the rectangle.
        sel.reset();
        sel.setRectangle(QRectF(QPointF(0, 0), QSizeF(sel.imageSize())));
        QVERIFY(!model.selectFromLayer(1, false, &sel, "replace"));
        QVERIFY(!model.selectFromLayer(1, false, &sel, "add"));
        QVERIFY(sel.isEmpty() && !sel.canUndo());
    }

    void aPaintedSelectionGoesIntoTheFollowedRegionAsOneUndoStep() {
        canvas_test::App app(canvas_test::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {"region": {"type": "fugue/canvas-region", "version": "1.2.0", "inputs": {"canvas": "%1"}}}}, "layout": {"nodes": {"region": {"pos": [20, 20]}}, "view": {"center": [200, 200], "zoom": 1}}})")
                                                   .arg(m_canvas).toUtf8()));
        app.model.widgets()->canvasChoices()->setStoreRoot(m_dir.filePath("store"));
        QVERIFY(app.open());
        CanvasViewModel model;
        MaskLayer layer, selection;
        model.setEdits(app.model.widgets());
        open(model, layer);
        model.setFollowNode("region");
        QTRY_VERIFY(model.region().value("valid").toBool());
        selection.setImageSize({512, 512});
        QCOMPARE(model.useSelection(&selection).value("ok").toBool(), false); // nothing painted
        selection.fillRect(100, 120, 40, 30, false);
        const QVariantMap used = model.useSelection(&selection);
        QVERIFY2(used.value("ok").toBool(), qPrintable(used.value("reason").toString()));
        const QString hash = used.value("hash").toString();
        QCOMPARE(model.region().value("selection").toString(), hash);
        QCOMPARE(model.region().value("x").toInt(), 100);
        QCOMPARE(model.region().value("width").toInt(), 40);
        QCOMPARE(store().selection(hash)->pixels(), selection.paint().pixels());
        QCOMPARE(app.model.undoStack()->count(), 1);
        app.model.undoStack()->undo();
        QTRY_COMPARE(model.region().value("selection").toString(), QString());
        app.model.undoStack()->redo();
        QTRY_COMPARE(model.region().value("selection").toString(), hash);
        // A rectangle drawn replaces the selection, in the same step.
        QVERIFY(model.setRegion(QVariantMap{{"x", 10}, {"y", 10}, {"width", 64}, {"height", 64}}));
        QCOMPARE(model.region().value("selection").toString(), QString());
        QCOMPARE(app.model.undoStack()->count(), 2);
    }

    // #380: which target each tool paints. The Brush and Eraser paint the layer's mask only, the Selection Brush and the lasso the
    // selection; Quick Mask turns every brush into a selection painter; a brush with no mask to paint paints nothing.
    void eachToolPaintsItsOwnTarget() {
        PaintTarget mode;
        const auto target = [&](const char *tool, bool quick, int mask) {
            mode.setProperty("tool", tool);
            mode.setProperty("quickMask", quick);
            mode.setProperty("maskTarget", mask);
            return mode.property("target").toString();
        };
        QCOMPARE(target("brush", false, 1), QString("mask"));
        QCOMPARE(target("eraser", false, 1), QString("mask"));
        QCOMPARE(target("brush", false, -1), QString("none"));
        QCOMPARE(target("selbrush", false, 1), QString("selection")); // never the mask, a targeted one included
        QCOMPARE(target("selbrush", false, -1), QString("selection"));
        QCOMPARE(target("lasso", false, 1), QString("selection"));
        QCOMPARE(target("brush", true, 1), QString("selection")); // Quick Mask
        QCOMPARE(target("eraser", true, -1), QString("selection"));
        for (const char *tool : {"brush", "eraser", "selbrush"}) {
            mode.setProperty("tool", tool);
            QVERIFY(mode.property("brushing").toBool());
        }
        mode.setProperty("tool", "lasso");
        QVERIFY(!mode.property("brushing").toBool());
    }

    // #380: the covered area is there on every move of a stroke (the live trace reads it), `stroking` says a stroke is on, and it is
    // off again on release (the ants take over).
    void aStrokeExposesItsLiveCoverageWhileItIsOn() {
        MaskLayer selection;
        selection.setImageSize(QSize(256, 256));
        QSignalSpy spy(&selection, &MaskLayer::strokingChanged);
        QVERIFY(!selection.stroking());
        selection.beginStroke(false, 30, 1, 40, 40);
        QVERIFY(selection.stroking());
        QCOMPARE(selection.valueAt(40, 40), 255);
        QCOMPARE(selection.valueAt(120, 40), 0);
        selection.strokeTo(120, 40);
        QVERIFY(selection.stroking());
        QCOMPARE(selection.valueAt(120, 40), 255); // painted before the release
        selection.endStroke();
        QVERIFY(!selection.stroking());
        QCOMPARE(selection.valueAt(80, 40), 255);
        QCOMPARE(spy.count(), 2);
        selection.beginStroke(true, 30, 1, 40, 40); // Alt subtracts: the same stroke, erasing
        QVERIFY(selection.stroking());
        selection.endStroke();
        QCOMPARE(selection.valueAt(40, 40), 0);
        QCOMPARE(selection.valueAt(120, 40), 255);
    }

    // A selection that is a rectangle (#238): Select > Modify, Transform, a lasso and a stroke begin from it, each as ONE step that Undo takes
    // back to the rectangle; a Modify that changes nothing is no step.
    void aRectangleIsTheStartOfTheSelectionInOneStep_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"grow", "transform", "lasso", "stroke"})
            QTest::newRow(how) << how;
    }
    void aRectangleIsTheStartOfTheSelectionInOneStep() {
        QFETCH(QString, how);
        MaskLayer layer;
        layer.setImageSize(QSize(128, 128));
        layer.setRectangle(QRectF(40, 40, 20, 20));
        QSignalSpy returned(&layer, &MaskLayer::rectangleReturned);
        if (how == "grow")
            QVERIFY(layer.modify("grow", 4));
        else if (how == "transform")
            QVERIFY(layer.transformBy(2, 0, 1, 1, 0));
        else if (how == "lasso")
            QVERIFY(layer.selectPolygon({QPointF(60, 40), QPointF(90, 40), QPointF(90, 60), QPointF(60, 60)}, "add"));
        else {
            layer.beginStroke(false, 10, 1, 100, 100);
            layer.endStroke();
        }
        QCOMPARE(layer.valueAt(50, 50), 255);
        layer.undo();
        QVERIFY(layer.isEmpty());
        QCOMPARE(returned.size(), 1);
        QCOMPARE(returned.first().at(0).toRectF(), QRectF(40, 40, 20, 20));
        QVERIFY(!layer.canUndo());
        QVERIFY(!layer.modify("grow", 0)); // nothing to do: no step, the rectangle stays
        QVERIFY(!layer.canUndo());
        layer.redo();
        QCOMPARE(layer.valueAt(50, 50), 255);
        // With something painted the rectangle has no part in it.
        layer.modify("feather", 2);
        layer.undo();
        QCOMPARE(returned.size(), 1);
    }
};

QTEST_MAIN(TestCanvasMaskBrush)
#include "test_canvas_mask_brush.moc"
