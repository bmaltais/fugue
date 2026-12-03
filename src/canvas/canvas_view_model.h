#pragma once

// The backend of the Canvas view (#221, epics #216 and #217, spec 14.5): the picture of one canvas at a revision you
// choose, built to live in an area of the workspace as well as in the File > Canvas… dialog, so it takes a small
// context (the canvas, a follow target) and knows no dialog. It is CanvasHistory (canvas/canvas_history.h: the
// canvases, revisions, candidates, compare, accept, drop, export) plus what a view of the canvas needs:
//
//  - `choices`: the head first, then the few latest revisions; `earlier` is the rest of the history, for a menu.
//    `show(id)` picks one. `pictureSource` and `pictureSize` are what the viewer draws.
//  - a follow target: `followNode` is a Canvas Region node (read through WidgetEdit, as the region picker does) whose
//    rectangle `region` describes in canvas pixels, with the padded context box and which revision the node reads;
//    `useForRegion()` writes the shown revision to the node's `revision` as one undo step. Setting the target
//    moves the view to the node's canvas.
//  - auto-refresh: the store's folders are watched, so a head moved by a run, a candidate that arrived or a
//    canvas made elsewhere shows within a moment; a view on the head moves along with it.
//  - a run lands on the head (Canvas Write, #228, #239: candidate review is no part of the product): the view on the head
//    goes along and `headNotice` says what came, with Undo.
//  - layers (#226): `layers` are the shown revision's layers, top first, as {position (0 is the bottom), name, kind,
//    visible, opacity, blend (an id of blendModes, or "" for an op Fugue does not draw), compositeOp, hasMask, maskEnabled, locked,
//    producer, from (the producer as a person reads it), created, depth (groups above it), children (a group's layer count), open (a group
//    whose children are listed under it), shown (its eye and every group's above it: a hidden group dims what is inside it), lockedAbove (a
//    locked group above it), thumbnail, maskThumbnail (small PNGs of the layer's own pixels and of its mask)}. The list is a tree shown as a list
//    (#278, engine/canvas_layer_tree.h): the groups start closed, `toggleOpen` opens one, the layers inside an open group follow it,
//    indented by `depth`; `position` is the layer's id there: the position at the top level (0 is the bottom), a number after those inside a
//    group, the same whether the group is open or not. An edit takes layers of one group (the top level is one), so a Shift or Ctrl pick across
//    groups is changed one group at a time (`error` says so); the group's own look edits (visible, opacity, blend, lock, rename, mask switch),
//    delete, duplicate, move, new layer, group and ungroup all work inside a group. Merge down, Flatten, Move, Free Transform, the mask brush and
//    Generate's layer read the top level only for now. `selection` is a list of positions (ctrl/shift add, as an
//    outliner does), kept across an edit. Every edit (setVisible, setOpacity, setBlend, rename, removeLayers, duplicate,
//    moveLayers, raise/lower, setMaskEnabled, removeMask) is CanvasStore::editLayers on the shown revision when it is
//    the head (`layersEditable`): ONE new revision each, producer `canvas-view:<op>`, the view moving on to it. undo()
//    and redo() move the head along its parents (CanvasStore::undo, redo). `solo` shows one layer alone: a view-only
//    state, never a revision, dropped when the shown revision changes.
//  - the mask brush (#230): `maskTarget` is the position of the layer whose layer mask the view's brush paints (-1: none),
//    set by targetMask() (a click on the mask's thumbnail) or addMask() (a new, fully revealing mask: one revision, and
//    the brush then targets it, as Photoshop does). The mask is painted into `maskLayer` (the view's MaskLayer item); each
//    maskPainted() (a stroke or shape ended) restarts a short idle (`maskIdle` ms), and when it runs out the strokes made
//    meanwhile are stored as ONE revision (CanvasStore::setLayerMask, producer `canvas-view:mask-paint`; its unchanged tiles
//    shared). Anything that needs the head first (undo, redo, another layer, another tool) commits at once
//    (commitMask). invertMask, fillMask and clearMask are one revision each. Undo goes back one revision and the mask
//    is read again from it. useSelection() stores a selection painted in the view (Quick Mask) by content and writes its
//    hash and bounds into the followed Canvas Region's `selection` input as one undo step (Region 1.2).
// It makes no window. The `region` map is {valid, reason, x, y, width, height, context: {x, y, width, height}, reads,
// readsId, readsShown, writable, editable, active, pinned, padding, scale, cap, multiple}: `editable` is false while X, Y, Width or
// Height is linked to another node (the rectangle is then drawn but not edited); `active` is true for a node with no
// canvas chosen (it reads the Active canvas, #246: edits here leave its `canvas` empty), `pinned` for one that names a canvas. Not valid, `reason` says why in plain words and `problem` names it: "notRegion", "linked" (the canvas
// input is linked), "otherCanvas" (with `nodeCanvas`, `known`, `nodeCanvasName`: useCanvasForNode, showNodeCanvas).

#include <QFileSystemWatcher>
#include <QPointer>
#include <QTimer>
#include <QtQmlIntegration/qqmlintegration.h>

#include <utility>

#include "canvas/canvas_history.h"
#include "canvas/edit_in_session.h"
#include "canvas/mask_layer.h"
#include "canvas/selection_ants.h" // registers SelectionAnts for QML (the type registration finds a type through a header it includes)
#include "canvas/checker_item.h" // registers CheckerItem for QML (the Canvas view's transparency squares; same reason)
#include "engine/canvas_layer_ops.h"
#include "engine/canvas_layer_tree.h"
#include "engine/canvas_transform.h"
#include "canvas/undo_merge.h"
#include "canvas/widget_edit.h"

namespace fugue {

class CanvasViewModel : public CanvasHistory {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(WidgetEdit *edits READ edits WRITE setEdits NOTIFY followChanged)
    Q_PROPERTY(QString followNode READ followNode WRITE setFollowNode NOTIFY followChanged)
    Q_PROPERTY(QVariantList choices READ choices NOTIFY choicesChanged)
    Q_PROPERTY(QVariantList earlier READ earlier NOTIFY choicesChanged)
    Q_PROPERTY(QUrl headSource READ headSource NOTIFY pictureChanged)
    Q_PROPERTY(QUrl pictureSource READ pictureSource NOTIFY pictureChanged)
    Q_PROPERTY(QSize pictureSize READ pictureSize NOTIFY pictureChanged)
    Q_PROPERTY(QString head READ head NOTIFY choicesChanged)
    // The canvas's history as a person reads it (#228, the owner's decision: Photoshop's History panel, no hashes): the
    // Head's revisions newest first, each {id, name, time, timeText, kind ("head" or "history"), latest}, `name` a step
    // in words from what changed against its parent ("Layer added: A wooden table", "Opacity 50%: Fill", "Layer
    // deleted: Sketch", "Mask added: Fill", "Painted: Base", "Canvas made"), whoever made it (a run, this view, the
    // command line). `allSteps` adds the candidates the command line made, open and dropped ("Candidate: …", "Dropped: …"),
    // first, for `Show all revisions` (#239: candidate review is no part of the view; they are only listed).
    Q_PROPERTY(QVariantList steps READ steps NOTIFY choicesChanged)
    Q_PROPERTY(QVariantList allSteps READ allSteps NOTIFY choicesChanged)
    Q_PROPERTY(QVariantMap region READ region NOTIFY regionChanged)
    // The Head moved by itself to a run's result while the view was on the Head (a Canvas Write that lands on the Head,
    // the normal flow since #228): the view went along, and this says what came ("Layer Fill 1 added"), for a short
    // notice with Undo; "" otherwise. It ends when anything else is shown (an undo included) or clearHeadNotice().
    Q_PROPERTY(QString headNotice READ headNotice NOTIFY headNoticeChanged)
    // The layers panel (#226): see the header.
    Q_PROPERTY(QVariantList layers READ layers NOTIFY layersChanged)
    Q_PROPERTY(QVariantList selection READ selection NOTIFY layersChanged)
    Q_PROPERTY(bool layersEditable READ layersEditable NOTIFY layersChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY layersChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY layersChanged)
    // One Undo for a view that follows a Region node (spec 12.11, canvas/undo_merge.h): what Undo (Redo) takes now, "canvas" (the head
    // back one revision), "document" (the region's step in the workflow) or "" (nothing). A free view has only the canvas's.
    Q_PROPERTY(QString undoTakes READ undoTakes NOTIFY historyChanged)
    Q_PROPERTY(QString redoTakes READ redoTakes NOTIFY historyChanged)
    Q_PROPERTY(int solo READ solo WRITE setSolo NOTIFY layersChanged)
    // The layer a Generate reads instead of the whole picture (#226, Canvas Region's Layer input): its name, "" for the picture as
    // it looks. Like `solo` a view state, not a revision; it ends with the canvas, or when a revision has no such layer.
    Q_PROPERTY(QString regionLayer READ regionLayer NOTIFY layersChanged)
    // The name of the current layer for a task bar action that works on one (Remove background, #231): the one selected layer when it
    // is a paint layer Canvas Region can read by name (no layer above shares its name); "" otherwise.
    Q_PROPERTY(QString currentLayer READ currentLayer NOTIFY layersChanged)
    // A Move or Free Transform in progress (#236): see the header.
    Q_PROPERTY(bool transforming READ transforming NOTIFY transformChanged)
    Q_PROPERTY(QUrl transformImage READ transformImage NOTIFY transformChanged)
    Q_PROPERTY(double transformOpacity READ transformOpacity NOTIFY transformChanged)
    // The mask brush (#230): see the header.
    Q_PROPERTY(fugue::MaskLayer *maskLayer READ maskLayer WRITE setMaskLayer NOTIFY maskChanged)
    Q_PROPERTY(int maskTarget READ maskTarget NOTIFY maskChanged)
    Q_PROPERTY(bool maskPending READ maskPending NOTIFY maskChanged)
    Q_PROPERTY(int maskIdle READ maskIdle WRITE setMaskIdle NOTIFY maskChanged)
    // [{id, label}] of the blend modes, Normal first.
    Q_PROPERTY(QVariantList blendModes READ blendModes CONSTANT)
    // Edit in an external editor (#847, slice 8, canvas/edit_in_session.h): `editors` are the installed programs that open a Photoshop
    // file, [{id, name, icon}], PhotoCraft first (empty: the menu hides the row). `editIn` is the canvas's session now: {active, asking,
    // editor, editorId, status (the line to show while it waits), movedOn, losses (lines, counted), hasMerged, layersReadable, problem};
    // {active: false} when there is none. Asking is the question of a save that would lose something, whose layers cannot be read, or
    // that would replace what changed in Fugue meanwhile.
    Q_PROPERTY(QVariantList editors READ editors NOTIFY editInChanged)
    Q_PROPERTY(QVariantMap editIn READ editIn NOTIFY editInChanged)

public:
    explicit CanvasViewModel(QObject *parent = nullptr);

    // How many of the latest revisions the strip lists before the rest go to `earlier`.
    static constexpr int recentCount = 5;

    WidgetEdit *edits() const { return m_edits; }
    void setEdits(WidgetEdit *edits);
    QString followNode() const { return m_follow; }
    void setFollowNode(const QString &node);
    QVariantList choices() const { return m_choices; }
    QVariantList earlier() const { return m_earlier; }
    QVariantList steps() const { return m_steps; }
    QVariantList allSteps() const { return m_allSteps; }
    // The name of the step a revision is (see `steps`); read once per revision (they never change).
    Q_INVOKABLE QString stepName(const QString &revision);
    QUrl headSource() const { return m_headSource; }
    QUrl pictureSource() const;
    QSize pictureSize() const;
    QString head() const { return m_head; }
    QVariantMap region() const { return m_region; }
    QString headNotice() const { return m_headNotice; }
    Q_INVOKABLE void clearHeadNotice();
    QVariantList layers() const { return m_layers; }
    QVariantList selection() const;
    bool layersEditable() const;
    bool canUndo() const { return m_canUndo && layersEditable(); }
    bool canRedo() const { return m_canRedo && layersEditable(); }
    QString undoTakes() const;
    QString redoTakes() const;
    // The step undoTakes (redoTakes) names, taken. False when there is none.
    Q_INVOKABLE bool undoLast();
    Q_INVOKABLE bool redoNext();
    int solo() const { return m_solo; }
    void setSolo(int position);
    QString regionLayer() const { return m_regionLayer; }
    QString currentLayer() const;
    // Reads the layer at `position` in a Generate (the same one again, or -1, goes back to the picture). False, with `error`, for a
    // layer Canvas Region cannot read by name: a group, a mask or picture layer, or one a layer above has the same name as.
    Q_INVOKABLE bool setRegionLayer(int position);
    static QVariantList blendModes();

    // ---- the layers panel (#226); positions are bottom first, as the store has them ----
    // `mode` "only" selects one, "toggle" adds or takes it away (Ctrl), "range" from the last one picked (Shift).
    Q_INVOKABLE void selectLayer(int position, const QString &mode = QStringLiteral("only"));
    Q_INVOKABLE void selectNone();
    // Each is one revision of the head (false when nothing changed or it could not be done; `error` says why).
    Q_INVOKABLE bool setVisible(const QVariantList &positions, bool visible);
    // Hides them all when any is shown, else shows them all (the H key).
    Q_INVOKABLE bool toggleVisible(const QVariantList &positions);
    // Lock (#226): a locked layer refuses a delete, a merge, a transform and a layer-mask edit (the store says so in `error`);
    // toggleLocked locks them all when any is open, else unlocks them all. Locking is a revision of its own (Undo takes it back).
    Q_INVOKABLE bool setLocked(const QVariantList &positions, bool locked);
    Q_INVOKABLE bool toggleLocked(const QVariantList &positions);
    Q_INVOKABLE bool setOpacity(const QVariantList &positions, double opacity);
    Q_INVOKABLE bool setBlend(const QVariantList &positions, const QString &blend);
    Q_INVOKABLE bool rename(int position, const QString &name);
    Q_INVOKABLE bool removeLayers(const QVariantList &positions);
    Q_INVOKABLE bool duplicate(const QVariantList &positions);
    // `to` is where the lowest of them ends among the others (bottom first); raise and lower move them one place.
    Q_INVOKABLE bool moveLayers(const QVariantList &positions, int to);
    Q_INVOKABLE bool raise(const QVariantList &positions);
    Q_INVOKABLE bool lower(const QVariantList &positions);
    // The drop of a drag in the top-first list: the line above row `gap` (0 is above the top row, the count below the last).
    // A layer moves within its group: a line in another group, or inside a sibling, is not a drop (`error` says so; canDropAt asks first).
    Q_INVOKABLE bool dropAt(const QVariantList &positions, int gap);
    Q_INVOKABLE bool canDropAt(const QVariantList &positions, int gap) const;
    // Opens or closes a group (the arrow of its row); a closing group takes the selection of the layers it hides. False for a layer that is no
    // group with layers.
    Q_INVOKABLE bool setOpen(int position, bool open);
    Q_INVOKABLE bool toggleOpen(int position);
    Q_INVOKABLE void setAllOpen(bool open);
    Q_INVOKABLE bool setMaskEnabled(const QVariantList &positions, bool enabled);
    Q_INVOKABLE bool removeMask(const QVariantList &positions);
    // #252, the Layer menu: each is one revision of the head. newLayer puts an empty paint layer above the current one (on top
    // when none is) and selects it; mergeDown draws the layer at `position` into the one under it (selected after); flatten
    // makes every shown layer one; groupLayers puts the layers into a new group (selected); ungroup takes the children of the
    // groups out (selected). setProperties applies what a Layer properties dialog changed to one layer as ONE revision: any of
    // `name`, `opacity` (0 to 1), `blend` (an id of blendModes), `maskEnabled` and `removeMask` (true), those that differ.
    Q_INVOKABLE bool newLayer();
    Q_INVOKABLE bool mergeDown(int position);
    Q_INVOKABLE bool flatten();
    Q_INVOKABLE bool groupLayers(const QVariantList &positions);
    Q_INVOKABLE bool ungroup(const QVariantList &positions);
    Q_INVOKABLE bool setProperties(int position, const QVariantMap &changes);
    // #236, Edit > Paste as new layer and a picture file dropped on the view: the picture (untrusted: canvas/picture_import.h) goes on the
    // Head as a new layer right above the current one (on top when none), centered on (`cx`, `cy`) canvas pixels (a negative
    // `cx` or `cy`: the canvas's center), named "Pasted N" (a file: its name). It is kept whole as the layer's original, so a
    // picture bigger than the canvas can be scaled down later. ONE revision, producer `canvas-view:paste`, history "Layer
    // pasted: <name>". False, with `error` in words, when nothing could be placed (no picture, too large, not the Head).
    Q_INVOKABLE bool pasteLayer(double cx = -1, double cy = -1);
    // Whether the clipboard holds a picture (else Ctrl+V over this view is the Graph's: it pastes nodes).
    Q_INVOKABLE bool clipboardHasPicture() const;
    // #327, Edit > Copy, Copy Merged and Copy selection as mask: the shown revision's pixels (`what` "layer": the one at `position`, a
    // top-level layer; "merged": every shown layer flattened; "mask": the selection as a gray picture of the canvas's size) cut to
    // the selection and put on the system clipboard as a picture (a copy carries the selection as its alpha; engine/canvas_copy.h).
    // The selection is `selection` (a painted one) when it has pixels, else the rectangle x, y, width, height (width 0: none = the
    // whole canvas). Nothing is stored. False, with `error` in words, when nothing could be copied; else a notice names what went.
    Q_INVOKABLE bool copyPicture(const QString &what, fugue::MaskLayer *selection, int position, double x = 0, double y = 0, double width = 0,
                                 double height = 0);
    // Edit > Cut: what Copy ("layer") puts on the clipboard from the layer at `position`, and the same pixels taken out of the layer (the
    // Eraser's way: the alpha is multiplied by what is not selected, so a soft edge fades), as ONE revision, producer `canvas-view:cut`,
    // History "Cut: <layer>"; Undo brings them back (the clipboard keeps the picture). Unlike Copy, nothing selected is refused ("Nothing is
    // selected.") rather than the whole layer. An area with no pixels left cuts nothing: false, no revision, no error. False, with `error` in words, for no selection, a locked layer, a mask or group layer, or
    // not the Head shown; nothing is cut then and the clipboard is as it was.
    Q_INVOKABLE bool cutPicture(fugue::MaskLayer *selection, int position, double x = 0, double y = 0, double width = 0, double height = 0);
    Q_INVOKABLE bool placeFile(const QString &pathOrUrl, double cx = -1, double cy = -1);
    // Whether a dragged file is one placeFile reads (a drop takes only pictures; the window's own drop keeps the rest).
    Q_INVOKABLE bool isPictureFile(const QString &pathOrUrl) const;
    // #236, Move and Free Transform, Layer > Transform: the layer at `position` placed anew from its original (engine/canvas_transform.h).
    // `layerBox` says where it is now: {valid, reason, original (an original is kept: a pasted or transformed layer), x, y, width, height
    // (the box before it is turned: the original scaled), cx, cy (its center), angle (degrees clockwise), flipX, flipY, filter
    // ("lanczos", "bicubic" or "nearest"), sourceWidth, sourceHeight, corners [{x, y} x4: top left, top right, bottom right, bottom left,
    // as drawn]}; a layer with no original is its pixels' bounds. Not valid (`reason` in words): a group, a mask or picture layer, an empty
    // layer, or not the Head shown. `transformLayer` takes {cx, cy, width, height, angle, flipX, flipY, filter} (any left out stays as it
    // is) and makes ONE revision, producer `canvas-view:transform`, History "Layer moved/scaled/rotated/flipped/transformed: <name>".
    // `flipLayer` mirrors on screen about the box's center, `turnLayer` a quarter turn, `moveLayerBy` shifts by whole pixels.
    Q_INVOKABLE QVariantMap layerBox(int position) const;
    Q_INVOKABLE bool transformLayer(int position, const QVariantMap &placement);
    Q_INVOKABLE bool flipLayer(int position, bool horizontal);
    Q_INVOKABLE bool turnLayer(int position, bool clockwise);
    Q_INVOKABLE bool moveLayerBy(int position, double dx, double dy);
    // While a layer is dragged or Free Transform is open the picture shows the canvas WITHOUT that layer (`pictureSource`) and the view
    // draws the layer's original (`transformImage`, at `transformOpacity`) at the placement being made, so nothing is stored until it is
    // committed (transformLayer). beginTransform makes both pictures (once per revision and layer; false, with `error`, when the layer
    // cannot be transformed); endTransform drops them. A change of canvas or revision ends it too.
    Q_INVOKABLE bool beginTransform(int position);
    Q_INVOKABLE void endTransform();
    bool transforming() const { return m_xPosition >= 0; }
    QUrl transformImage() const { return m_xImage; }
    double transformOpacity() const { return m_xOpacity; }
    // Empties the canvas (File > Clear canvas): ONE new revision of the Head, the same size, one empty layer; Undo takes it
    // back. False when the Head is not what is shown.
    Q_INVOKABLE bool clearCanvas();
    Q_INVOKABLE bool undo();
    Q_INVOKABLE bool redo();

    // ---- the mask brush (#230) ----
    MaskLayer *maskLayer() const { return m_maskLayer; }
    void setMaskLayer(MaskLayer *layer);
    int maskTarget() const { return m_maskTarget; }
    bool maskPending() const { return m_maskDirty; }
    int maskIdle() const { return m_maskIdle.interval(); }
    void setMaskIdle(int ms);
    // A fully revealing (white) layer mask on the layer, one revision of the head; the brush then targets it. A layer that
    // has one already is only targeted. False when nothing could be done (not the head, a mask layer).
    Q_INVOKABLE bool addMask(int position);
    // The brush paints this layer's mask (selects the layer alone and reads its mask into `maskLayer`); false when it has none.
    Q_INVOKABLE bool targetMask(int position);
    // The brush paints no layer mask any more (what was painted is stored first).
    Q_INVOKABLE void untargetMask();
    // A stroke or shape ended on `maskLayer`: the idle starts again.
    Q_INVOKABLE void maskPainted();
    // Stores what was painted since the last revision now, as one revision (`what` names it: canvas-view:<what>).
    Q_INVOKABLE bool commitMask(const QString &what = QStringLiteral("mask-paint"));
    Q_INVOKABLE bool invertMask();
    Q_INVOKABLE bool fillMask();
    Q_INVOKABLE bool clearMask();
    // The selection painted in `selection` (a MaskLayer, Quick Mask) for the followed Canvas Region: stored by content and
    // written to its `selection` input with its bounds, one undo step. {ok, hash, reason}: `reason` says in words why not.
    Q_INVOKABLE QVariantMap useSelection(fugue::MaskLayer *selection);
    // A selection from a layer (#231): its layer mask (`fromMask`) or its alpha, put into `selection` as `how` says ("replace",
    // "add", "subtract"; MaskLayer::combine), one undo step of the selection. False, with a notice, when the layer has none.
    Q_INVOKABLE bool selectFromLayer(int position, bool fromMask, fugue::MaskLayer *selection, const QString &how);

    // Looks at a revision: the head, a candidate (against the head) or any other (against its parent).
    Q_INVOKABLE void show(const QString &revision);
    // Writes the shown revision to the followed node's `revision` (the head as "head", so the node keeps reading the
    // head) as one undo step. False when nothing was written: no node, it reads this already, or the input is linked.
    Q_INVOKABLE bool useForRegion();
    // Editing the followed region on the picture (#224). `previewRegion` gives the numbers a
    // rectangle means for the node, on the shown picture: {x, y, width, height, context: {x, y, width, height},
    // modelWidth, modelHeight, capped}, computed by the node's own functions. `setRegion` writes x, y, width and
    // height as ONE undo step (WidgetEdit::setRegion); false when nothing was written (no valid
    // target, a number linked to another node, or the same numbers).
    Q_INVOKABLE QVariantMap previewRegion(const QVariantMap &rect) const;
    Q_INVOKABLE bool setRegion(const QVariantMap &rect);
    // When the followed node reads another canvas (`region.problem` "otherCanvas"): its `canvas` input becomes the one
    // shown (one undo step), or the view goes to the node's canvas (when this root has it).
    Q_INVOKABLE bool useCanvasForNode();
    Q_INVOKABLE void showNodeCanvas();
    // A pinned node goes back to the Active canvas: its `canvas` input is emptied (one undo step).
    Q_INVOKABLE bool useActiveCanvasForNode();
    // Reads the store again now (the watch does this on its own; a test and a person's refresh ask).
    Q_INVOKABLE void refresh();

    // ---- Edit in (#847, slice 8) ----
    QVariantList editors() const;
    QVariantMap editIn() const;
    // Opens the shown revision as a .psd in the editor `editorId` (one of `editors`; empty: the first, PhotoCraft when installed) and
    // brings each save back as one revision of the Head. While a question is waiting it is shown again (`editInQuestion`) and nothing
    // else happens. False, with `error` in words, when it could not be started.
    Q_INVOKABLE bool startEditIn(const QString &editorId);
    // Ends the session of this canvas; its file stays.
    Q_INVOKABLE void stopEditIn();
    // The answer to the question of a save: "picture" (the editor's merged picture as one layer), "layers" (without what is lost) or
    // "keep" (keep editing).
    Q_INVOKABLE void answerEditIn(const QString &choice);
    // The sessions this view uses (the app's own by default; a test gives its own).
    void setEditIn(EditInSessions *sessions);

signals:
    void followChanged();
    void choicesChanged();
    void pictureChanged();
    void regionChanged();
    void headNoticeChanged();
    void layersChanged();
    void historyChanged(); // what Undo or Redo takes may have changed (the canvas's head, the workflow's stack, the followed node)
    void maskChanged();
    void transformChanged();
    void editInChanged();
    // Edit in was asked for while the question of a save is waiting: the window shows it again.
    void editInQuestion();

private:
    // Stores the edit on the shown head and moves the view to it, with `select` as the selection there.
    // `select` are top-level positions in the revision the edit makes; applyEditPaths takes any layers (paths from the top level).
    bool applyEdit(const canvas::LayerEdit &edit, const QList<int> &select);
    bool applyEditPaths(const canvas::LayerEdit &edit, const QList<canvas::LayerPath> &select);
    // The edit of these layers (`parent` and their places in it); empty, with `error`, when they are not of one group.
    canvas::LayerEdit editOf(canvas::LayerOp op, const QList<int> &positions);
    static QList<canvas::LayerPath> topPaths(const QList<int> &positions);
    QList<canvas::LayerPath> selectedPaths() const;
    const canvas::LayerRecord *layerAt(const canvas::LayerPath &path) const;
    QString thumbnailPath(const canvas::LayerRecord &layer, bool ofMask) const;
    void writeThumbnails(const canvas::CanvasStore &store, const QString &revision);
    void buildRows();
    // Says why a layer inside a group cannot be taken here yet, when `position` is one.
    bool insideGroup(int position);
    // A picture placed as a layer (pasteLayer, placeFile).
    bool placePicture(const mask::MaskPaint &picture, double cx, double cy, const QString &name);
    // The placement of the layer at `position` of the shown revision (an empty `why` when it can be moved).
    Result<canvas::CurrentPlacement> placementOf(int position, QString *why) const;
    bool applyTransform(int position, const canvas::LayerTransform &placement, const canvas::CurrentPlacement &seen);
    // A stored edit: the view moves on to it (false, with `error`, when it did not land).
    bool land(const Result<canvas::Commit> &done, const QList<int> &select);
    bool landPaths(const Result<canvas::Commit> &done, const QList<canvas::LayerPath> &select);
    // The target's mask read again from the shown revision when it is another one (an undo, a run's layer).
    void syncMask();
    bool loadMask(int position);
    bool lockedAt(int position) const; // the layer at `position` of the shown revision is locked (#226)
    void rebuildLayers();
    void updateSoloPicture();
    QList<int> positionsOf(const QVariantList &list) const;

    void rebuild();
    void updateRegion();
    void watch();
    void editInLanded(const QString &root, const QString &canvas, const QString &notice, bool moved);
    void editInFailed(const QString &root, const QString &canvas, const QString &why);

    WidgetEdit *m_edits = nullptr;
    QString m_follow;
    QVariantList m_choices, m_earlier;
    QVariantList m_steps, m_allSteps;
    QHash<QString, QString> m_stepNames; // revision id -> its step's name
    QUrl m_headSource;
    QSize m_headSize;
    QVariantMap m_region;
    QFileSystemWatcher m_watcher;
    QTimer m_settle;
    QMetaObject::Connection m_undoLink, m_graphLink;
    undomerge::Side sideToTake(bool undo) const;
    std::pair<undomerge::Line, undomerge::Line> lines() const; // the canvas's, the document's
    // On every historyChanged (first, before the bindings read the sides): what an edit of one line ended of the other's redo.
    void noteNewSteps();
    undomerge::Endings m_endings;
    struct {
        QString canvas, follow;
        const QUndoStack *stack = nullptr;
    } m_linesOf; // what m_endings has seen the lines of
    QString m_headNotice;
    QString m_noticeHead; // the Head the notice is about
    int m_retries = 0;
    QVariantList m_layers;
    QList<int> m_selected;   // positions, in the order picked
    int m_anchor = -1;       // the last one picked, for a range
    QString m_layersOf;      // the revision m_layers is of
    QString m_layersCanvas;  // and its canvas
    QList<canvas::LayerPath> m_keepSelection; // what an edit selects in the revision it makes
    canvas::Tree m_tree;      // the shown revision's layers (what m_layers' rows read)
    canvas::LayerOutline m_outline; // the groups and which are open; ids are the rows' `position`
    bool m_editing = false;
    bool m_canUndo = false;
    bool m_canRedo = false;
    qint64 m_undoTime = 0, m_redoTime = 0; // when the head revision was made, and the one Redo would bring back (ms since the epoch)
    int m_solo = -1;
    QString m_regionLayer;
    QUrl m_soloSource;
    int m_xPosition = -1;   // the layer being transformed (a position), -1: none
    QUrl m_xImage, m_xBase; // its original, and the canvas without it
    double m_xOpacity = 1;
    QString m_xOf;          // the revision they were made for
    EditInSessions *m_editIn = nullptr;
    QPointer<MaskLayer> m_maskLayer;
    int m_maskTarget = -1;
    QString m_maskOf; // the revision whose mask `m_maskLayer` holds
    bool m_maskDirty = false;
    QTimer m_maskIdle;
};

} // namespace fugue
