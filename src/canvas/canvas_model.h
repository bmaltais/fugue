#pragma once

// The canvas's model of one workflow (spec 12): the document's nodes and links as two
// list models the QML canvas draws (src/canvas/*.qml), and the edits the canvas makes.
//
// The document is the truth. The model holds a fugue::Document, reads node types from
// the Registry it is given (built-in manifests now, packs from M3) and works out each
// node's face from them: which ports it has, their type, shape and color, and where on
// the node they sit. Port positions are computed here, not in QML, so a wire's ends are
// plain numbers (x1, y1, x2, y2 on the link rows) and moving a node updates only its own
// row and the rows of its links. Link checks use the engine's own rules (port_type.h
// compatibility and explain), plus the ones the compiler would reject: a node into
// itself, a cycle, a node type that is not installed. connect() checks again, so QML is
// never trusted.
//
// Nodes whose type is not installed show as placeholders with the inputs and links the
// document has (3.6), so nothing is lost. A group instance (4.4) shows its definition's
// exposed inputs and outputs. Nodes the layout does not place (an agent-written file)
// are put in columns by how far downstream they are.
//
// Edits and undo (#17, spec 12.11): every edit is one command on the model's undo stack, one
// stack per workflow. An edit takes the document as document() gives it (positions folded
// in), changes it, and hands it to restore(), which works out what differs by node id and
// updates only those rows and their links; the command keeps the document before and after,
// so undo and redo are the same restore. A gesture is one command however many steps it
// takes: a drag (beginMove to endMove), a link dragged from a port (beginLinkDrag to
// endLinkDrag, a picked-up link included), an Alt+drag clone and its move. An edit that
// changes nothing pushes nothing. The viewport and the selection are not edits.
//
// setDocument() starts the document with an empty undo stack.
//
// The seam for the tickets that build on this:
// - #20 save, open, recovery (done): Workflows swaps each tab's document in with
//   setDocument() and reads it back with document(); document() writes positions back into
//   layout.nodes.<id>.pos and the viewport into layout.view, keeping every other layout key.
//   Each tab keeps its own undo stack: takeUndoStack() before another tab's document comes
//   in, setUndoStack() when the tab is shown again. `edited` fires after every change to
//   the content, undo and redo included; "unsaved" is workflow/content_hash.h, by content.
// - #18 search (done): NodeSearch, owned here as `search`, adds a node with addNode(type,
//   x, y) and links it with connectPorts inside beginEdit()/endEdit(), so the two are one
//   undo step; the canvas emits searchRequested (double-click on empty canvas) and
//   linkReleased (a dragged link let go on empty canvas) with the world point and the
//   dragged port, for search filtered by port type.
// - #48 widgets (done): WidgetEdit (canvas/widget_edit.h), owned here as `widgets`, edits an
//   input's value from the widget on the node face; each port map carries `widgetType` and
//   the stored `literal` for it. A resource input is a value row (the model picker). When a
//   run starts, #19 calls widgets->advanceSeeds() for the seeds set to increment.
// - #19 run state (done; run/canvas_runs.h fills it): setRunState(node, {...}) fills the
//   NodeList roles a run shows (runState, progress, seconds, error, warnings, thumbnail, output
//   values); setRunProgress() changes the progress alone; clearRunState() empties them. With no
//   run they are empty and a node shows no state. previewSize()/previewSizeChanged() are the
//   seam for node sizing (#49): the last image's pixel size, signalled after the re-layout.
//   A node's row is found by id in O(1) (rowOf).
// - #47 look (docs/canvas-look.md): the geometry here is the spec's. u = textSize / 3; a node is
//   60u wide by default, its header 7u, then 1u of padding, outputs first and then inputs in
//   their order, one 6u row each (an unlinked multiline input 16u), a row saying so on a node
//   whose type is not installed, 2u under the last row, and a thumbnail, when the run gave
//   one, 1u under the rows. Wires are cubics with horizontal
//   tangents (8.1); linkAt() finds the wire under the pointer.
// - The window's commands (edit.*, node.bypass, node.mute, node.collapse, view.*) call the
//   edits below; canvas_commands.h registers them.
// - Text size: FugueCanvas binds textSize to the theme's; rows and titles follow it.

#include "canvas/canvas_gesture.h"
#include "canvas/card_stack.h"
#include "engine/control_panel.h"
#include "canvas/group_edit.h"
#include "canvas/link_jump.h"
#include "canvas/link_tags.h"
#include "apps/app_builder.h"
#include "canvas/widget_edit.h"
#include "engine/document.h"
#include "engine/node_picture.h"
#include "engine/node_type.h"
#include "engine/port_type.h"
#include "search/node_search.h"

#include <QAbstractListModel>
#include <QCache>
#include <QFont>
#include <QFontMetricsF>
#include <QSortFilterProxyModel>
#include <QUrl>
#include <functional>
#include <QHash>
#include <QMap>
#include <QObject>
#include <QPointF>
#include <QQuickItem>
#include <QRectF>
#include <QSize>
#include <QSizeF>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include "canvas/note_markdown.h"
#include "canvas/note_pictures.h"

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace fugue {
class ImageInputs;
class Registry;
namespace panorama {
struct View;
}
}

class CanvasModel;
class QUndoStack;

// One row per node, in drawing order (later rows on top).
class NodeList : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")

public:
    enum Role {
        NodeId = Qt::UserRole + 1,
        TypeId,
        Title,
        Missing,   // the type is not installed: a placeholder
        X,
        Y,
        Width,
        Height,
        Collapsed,
        Mode,      // "normal", "bypass" or "mute" (3.5)
        Selected,
        Inputs,    // list of port maps, see CanvasModel::portMap
        Outputs,
        Color,     // layout color: a theme role (4.5), or empty
        Pinned,    // layout: pinned in place
        // Set by a run (#19, setRunState); empty or -1 when there is none.
        RunState,  // "", "cached", "stale", "running", "frozen", "error" or "skipped" (10.3)
        Progress,  // 0 to 1 while running, else -1
        Seconds,   // time taken, else -1
        Error,     // the error message
        Warnings,  // list of warning messages
        Thumbnail, // the last image or video frame, as a URL
        ThumbnailInfo, // its info chip ("1024 × 1024")
        Footer,        // the footer's words (docs/canvas-look.md 4.8, #758): [state, time, size, memory, folder], each when known; empty: no footer
        FooterTip,     // the same in sentences, one a line: its tooltip and the node's accessible description
        ThumbnailFile, // the file a Save Image wrote, shown beside the size
        ThumbnailRect, // where it sits in the node, from the node's top left
        ThumbnailText, // text in the thumbnail's place: a shown text or number, a label ("Video · 0:04")
        ThumbnailDim,  // drawn at half strength: a placeholder ("No result yet"), or the last run's
                       // picture while the node runs again, until this run's preview comes
        ThumbnailCrop, // the part of the picture a cropping node keeps, in its pixels (the card dims the rest), else empty
        LiveFrame,     // a running node's live frame, drawn over the canvas beside the card (never in it, #297), else empty
        LiveAspect,    // its height / width
        LiveText,      // the end of the answer a running text node is writing, drawn there too (#837), else empty
        LiveStage,     // "thinking" or "writing" while there is nothing of it to show, else empty
        Compare,       // a Compare Images node's result: {a, b, difference, composite: {url, source, width, height}, labelA, labelB}, else empty
        CompareView,   // its viewer's state (compareView), session only
        Media,         // a video or sound result's player: {type, url, label, width, height, duration, file}, else empty
        FrameVideo,    // Video Frame: the video at its input, as Media's map with its frames and fps, for its face; else empty
        Viewport,      // a 3D view's (spec 14.6): {points, overlay}, else empty
        Notice,        // why the node cannot run now and how to fix it (8.5), from a check
        UpdateAvailable, // a group whose library version is newer: that version (5.3), else empty
        Category,        // the node type's top-level category ("Image"), else empty: the colour of a Compact header's dot (#476)
        GroupSize,       // a group instance: how many nodes its definition holds (its caption row), else 0
        NewerMajor,      // a node running on an older installed major: the newest version it can move to (3.6, #118), else empty
        ErrorDetail,     // the whole error text when `error` is the short words of a missing pack (#264), else empty: the chip's tooltip
        ErrorPack,       // a node of a pack that is not installed: {id, name, text, installable}, else empty (the chip's Install button)
        Stack,           // its place in the stacking order, session only: a node that was selected or moved last is the highest (the node's z)
        RunsOn,          // a node routed to a service off this machine: "<instance> (<host>)" (8.2, #404), else empty
        NodePin,         // the node's own provider pin (Node.provider, #405), else empty
        RunCapabilities, // the capabilities its type asks a provider for (a group's: every inner node's), empty for a node no provider serves: the nodes "Run on" can place
        Items,           // a list result's items (2.7): [{state ("pending", "running", "cached" or "done"), thumbnail, text}], else empty
        Item,            // the item the card has selected (layout.nodes.<id>.item), 0-based
        StripRect,       // where the strip of thumbnails sits in the node, from its top left; empty without a list
        ActionRect,      // where the waiting node's action row sits (its count and Continue, #784), from its top left; empty when it is not waiting
        Action,          // that row: {text, enabled, label} (CanvasRuns::actionOf), else empty
    };

    explicit NodeList(CanvasModel *canvas);
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    // The id of the node in `row`, or empty (QML reads it without knowing the role's number).
    Q_INVOKABLE QString idAt(int row) const;

private:
    friend class CanvasModel;
    CanvasModel *m_canvas;
};

// One row per link, a list input's items each their own.
class LinkList : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")

public:
    enum Role {
        FromNode = Qt::UserRole + 1,
        FromPort,
        ToNode,
        ToPort,
        Item,  // the list item it fills, or -1 for the whole value
        Color, // the source's color key, see CanvasModel::colorKey
        X1,    // the output's end, in world coordinates
        Y1,
        X2,    // the input's end
        Y2,
        Path,  // the wire as SVG path data, through the layout's reroute points
        Muted, // the source node is muted: its outgoing wires fade (docs/canvas-look.md 9)
        Tagged, // layout.links[key].tag: drawn as a tag at rest (docs/canvas-look.md 8.4)
        Drawn,  // the wire is drawn: not a tagged link at rest (a node at an end or the link selected, or Show tagged, make it so)
    };

    explicit LinkList(CanvasModel *canvas);
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

private:
    friend class CanvasModel;
    CanvasModel *m_canvas;
};

// A tag mark as the window draws it (docs/canvas-look.md 8.4): a tagged link's stub and title at one end.
struct TagRow {
    QString id;           // "s:<node>.<output>" for a source end, "t:<node>.<input>[#item]" for a reader: the mark's identity
    int row = -1;         // the link's row (a source mark: the first of its output's links)
    QList<int> rows;      // the links the mark stands for
    bool source = false;  // the output end
    qreal x = 0, y = 0;   // the port
    qreal dir = 1;        // +1 leaves to the right, -1 arrives from the left
    QString color;
    QString title;        // the source node's title, whole
    QString text;         // what the mark draws of it: the title or its elision, empty when hidden
    qreal fontPx = 11;
    qreal lineX = 0;      // the stub's left end
    qreal labelX = 0;
    qreal labelWidth = 0;
    bool elided = false;  // the text is not the whole title: the tooltip says it
    QString name;         // the accessible name, "Tagged link from Seed to Generate Image, seed"
    QRectF hit;           // the area a pointer is over the tag in: the stub and the title, at least 20 screen px tall
    bool operator==(const TagRow &o) const {
        return id == o.id && row == o.row && rows == o.rows && source == o.source && x == o.x && y == o.y && dir == o.dir && color == o.color
               && title == o.title && text == o.text && fontPx == o.fontPx && lineX == o.lineX && labelX == o.labelX
               && labelWidth == o.labelWidth && elided == o.elided && name == o.name && hit == o.hit;
    }
    bool operator!=(const TagRow &o) const { return !(*this == o); }
};

// One row per tag mark, kept by the mark's id: a mark that stays is changed in place, so the window's item for it is not made again when
// another one moves.
class TagList : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")

public:
    enum Role {
        Id = Qt::UserRole + 1,
        Row,       // the link's row (a source mark: the first of its output's links)
        Rows,      // the links the mark stands for
        Source,    // the output end
        X,         // the port
        Y,
        Dir,       // +1 leaves to the right, -1 arrives from the left
        Color,
        Title,     // the source node's title, whole
        Text,      // what the mark draws of it: the title or its elision, empty when hidden
        FontPx,
        LineX,     // the stub's left end
        LabelX,
        LabelWidth,
        Elided,    // the text is not the whole title: the tooltip says it
        Name,      // the accessible name, "Tagged link from Seed to Generate Image, seed"
        Hit,       // the area a pointer is over the tag in: the stub and the title, at least 20 screen px tall
    };

    explicit TagList(QObject *parent = nullptr) : QAbstractListModel(parent) {}
    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_marks.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    // Takes the marks the model worked out: removes the rows that are gone, changes those that stay, adds the new.
    void update(const QList<TagRow> &marks);

private:
    QList<TagRow> m_marks;
};

class CanvasModel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    Q_PROPERTY(NodeList *nodes READ nodes CONSTANT)
    // The one node the canvas's magnifier shows (#74), as a model of the same rows: the node
    // setLensNode() names, or none.
    Q_PROPERTY(QAbstractItemModel *lensNodes READ lensNodes CONSTANT)
    Q_PROPERTY(LinkList *links READ links CONSTANT)
    Q_PROPERTY(QVariantList frames READ frames NOTIFY framesChanged)
    Q_PROPERTY(QVariantMap frameSwitches READ frameSwitches NOTIFY frameSwitchesChanged)
    // Control panels ({id, title, color, x, y, sections: [{title, color, items: [{node, type, input, status}]}]}), see panels().
    Q_PROPERTY(QVariantList panels READ panels NOTIFY panelsChanged)
    // Comments ({id, text, x, y, width}) and reroute points ({x, y, color}) from the layout.
    Q_PROPERTY(QVariantList comments READ comments NOTIFY framesChanged)
    Q_PROPERTY(QVariantList reroutes READ reroutes NOTIFY reroutesChanged)
    Q_PROPERTY(QVariantMap view READ view NOTIFY documentReset)
    // Node search (src/search/node_search.h): it adds nodes through addNode() and connectPorts().
    Q_PROPERTY(fugue::NodeSearch *search READ search CONSTANT)
    // Editing input values in place (canvas/widget_edit.h), for the widgets on the node face.
    Q_PROPERTY(WidgetEdit *widgets READ widgets CONSTANT)
    // Group scope and interface editing (canvas/group_edit.h): enter and leave a group, Make
    // group, the exposed inputs and outputs, the library.
    Q_PROPERTY(GroupEdit *groups READ groups CONSTANT)
    Q_PROPERTY(LinkJump *jumps READ jumps CONSTANT)
    // Make an app (apps/app_builder.h, spec 12.19): the builder dialog's store and the canvas's click-to-expose mode.
    Q_PROPERTY(AppBuilder *appBuilder READ appBuilder CONSTANT)
    // What a press, a drag and a release on the canvas do (canvas/canvas_gesture.h).
    Q_PROPERTY(CanvasGesture *gesture READ gesture CONSTANT)
    // The base text size in px (theme.textSize); a node's title and rows are sized from it.
    Q_PROPERTY(int textSize READ textSize WRITE setTextSize NOTIFY metricsChanged)
    // The node card's face, "compact" (the Drift card) or "flat" (today's); only the metrics below differ, so a port's y and a wire's end follow
    // the style (docs/canvas-look.md 20.14, #466). The model alone is flat; FugueCanvas binds it to the look's node style.
    Q_PROPERTY(QString nodeStyle READ nodeStyle WRITE setNodeStyle NOTIFY metricsChanged)
    Q_PROPERTY(qreal headerHeight READ headerHeight NOTIFY metricsChanged)
    Q_PROPERTY(qreal rowHeight READ rowHeight NOTIFY metricsChanged)
    // The footer's band at the bottom of a node that has one, in place of the body's bottom padding (docs/canvas-look.md 4.8): that
    // padding and 3u, 20 px Flat and 18 px Compact at the default text size.
    Q_PROPERTY(qreal footerHeight READ footerHeight NOTIFY metricsChanged)
    // The body's padding under its last item: 2u Flat, 1.5u Compact (the footer's band takes it).
    Q_PROPERTY(qreal padBottom READ padBottom NOTIFY metricsChanged)
    Q_PROPERTY(qreal unit READ unit NOTIFY metricsChanged)
    // While a link is dragged: the port it started from ({node, port, output, color, x, y}),
    // else empty. Ports bind their dimming to this, so it changes at the start and end only.
    Q_PROPERTY(QVariantMap linkDrag READ linkDrag NOTIFY linkDragChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY undoChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY undoChanged)
    Q_PROPERTY(QString undoText READ undoText NOTIFY undoChanged)
    Q_PROPERTY(QString redoText READ redoText NOTIFY undoChanged)
    Q_PROPERTY(QVariant pointer READ pointer WRITE setPointer)
    // `L` (view.toggle-links): the wires are hidden; the view's choice, not an edit.
    Q_PROPERTY(bool linksHidden READ linksHidden WRITE setLinksHidden NOTIFY linksHiddenChanged)
    // Tagged links (spec 4.5, docs/canvas-look.md 8.4): `Shift+L` (view.toggle-tagged) draws every tagged link as a wire; the view's
    // choice, not an edit. The marks are the stubs and titles that stand for the tagged links not drawn as wires, at the full tier;
    // the font is the node rows' label size, set by the window.
    Q_PROPERTY(bool showTagged READ showTagged WRITE setShowTagged NOTIFY showTaggedChanged)
    Q_PROPERTY(TagList *tagList READ tagList CONSTANT)
    Q_PROPERTY(qreal tagFont READ tagFont WRITE setTagFont NOTIFY tagFontChanged)
    // The links the person selected by a click on a wire or a tag (a link has no node to select): their rows. Cleared by any selection
    // of nodes, Select none, an undo or redo, a change of level and Escape.
    Q_PROPERTY(QList<int> linkSelection READ linkSelectionRows NOTIFY linkSelectionChanged)
    // A list input's items each have a row, a socket and their own wire end (12.6) while this holds: the canvas binds it to the
    // full-detail tier. Off (the map and the overview), every wire into the list ends at its one port, as on a collapsed node.
    Q_PROPERTY(bool itemRows READ itemRows WRITE setItemRows NOTIFY itemRowsChanged)
    // The list item row the keys act on (Alt+Up and Alt+Down, 12.4): {node, port, item}, or empty. Session state, never saved;
    // a click on an item row sets it, a press anywhere else clears it.
    Q_PROPERTY(QVariantMap itemFocus READ itemFocus NOTIFY itemFocusChanged)
    // The selected node ids, in drawing order.
    Q_PROPERTY(QStringList selection READ selectedIds NOTIFY selectionChanged)
    // The group levels entered (spec 5.2): [{id, title}] from the outside in; empty at the top.
    Q_PROPERTY(QVariantList breadcrumb READ breadcrumb NOTIFY scopeChanged)
    Q_PROPERTY(bool inGroup READ inGroup NOTIFY scopeChanged)
    // The pin the level on screen's nodes inherit (#405): the nearest pin of the instances entered, else the workflow's own `provider`.
    // Empty at the top without one. A node's own pin wins over it; the compiler resolves it the same way.
    Q_PROPERTY(QString inheritedPin READ inheritedPin NOTIFY inheritedPinChanged)

public:
    explicit CanvasModel(const fugue::Registry *registry, QObject *parent = nullptr);
    ~CanvasModel() override;

    NodeList *nodes() const { return m_nodeList; }
    QAbstractItemModel *lensNodes() const { return m_lensNodes; }
    Q_INVOKABLE void setLensNode(const QString &node);
    LinkList *links() const { return m_linkList; }
    TagList *tagList() const { return m_tagList; }
    fugue::NodeSearch *search() const { return m_search; }
    WidgetEdit *widgets() const { return m_widgets; }
    GroupEdit *groups() const { return m_groups; }
    // Jumping along a link and back (#838): canvas/link_jump.h.
    LinkJump *jumps() const { return m_jumps; }
    AppBuilder *appBuilder() const { return m_appBuilder; }
    CanvasGesture *gesture() const { return m_gesture; }
    // Pasting and dropping images (workflow/image_inputs.h): set by Workflows; the paste command
    // and the Paste button of Load Image go through it. Null without one.
    fugue::ImageInputs *images() const { return m_images; }
    void setImages(fugue::ImageInputs *images) { m_images = images; }
    // The saved file of the document shown (empty when unsaved), told by whoever holds the tabs: what a relative path on
    // a face is relative to.
    void setWorkflowFileSource(std::function<QString()> source) { m_workflowFile = std::move(source); }
    QString workflowFile() const { return m_workflowFile ? m_workflowFile() : QString(); }

    // The painted mask and the crop of a node's own file (Load Image, spec 14.1, 14.4) belong to that picture. Called for a
    // window edit that is about to set `input` of `node` to `value` in `document` (the level shown), before it is inserted: a
    // file holding other content takes mask and crop away in the same edit (the same content keeps them); a mask or crop set
    // records, in `mask_source` or `crop_source`, which picture it belongs to. A document opened or run from outside is not
    // edited here, so what it sets together stays.
    void followPicture(fugue::Document &document, const QString &node, const QString &input, const QString &value) const;
    // The same hook for a 3D view's camera and window numbers (#1110): a number of a node with a painted mask (Select Splat Region) that
    // this write changes takes the mask away in the same write, so the one undo step brings both back.
    void followCamera(fugue::Document &document, const QString &node, const QString &input, const QJsonValue &value) const;
    // A live run took the node's file: when it is no longer the picture a record names (the file was written over), that mask
    // or crop goes, as one undo step "Reset mask", "Reset crop" or both, on the next pass of the event loop. The top level only.
    void pictureRan(const QString &node);

    // The registry was filled again (#70, engine/registry_reloader.h): every node is made again
    // from the types it has now, so a placeholder whose type came shows as the node, a node whose
    // pack went as a placeholder, and a library group newer than the workflow's shows "update
    // available"; node search lists the new types. Nothing of the document changes: no undo step.
    void refreshNodeTypes();

    // Starts the workflow at its top level, with an empty undo stack.
    void setDocument(const fugue::Document &document);
    // The whole workflow, with the canvas's positions and viewport in its layout: what is
    // saved and run. While a group is entered, the level on screen is in its definition.
    fugue::Document document() const;
    // Two facts of the whole workflow, without making it: its `app` block (undefined when it has none) and its Run on choice.
    QJsonValue appBlock() const { return whole().extra.value(QLatin1String("app")); }
    QString runOn() const { return whole().graph.runOn; }
    // Commits a change of the whole workflow (document() with an edit made to it: a face edit, which instances elsewhere follow, the
    // app block, a model swapped wherever it sits) as one undo step, whatever level is shown. commit() takes the level on screen
    // instead, and inside a group would put the top level into the group's definition.
    void commitWhole(const fugue::Document &whole, const QString &text);
    // The level on screen (spec 5.2), with its positions: the whole workflow at the top; inside
    // a group, a document whose graph.nodes are the group's inner nodes and whose layout is the
    // group's layout.groups entry, with every definition in `groups`. Every edit starts from
    // it and hands it to commit(), which puts it back where it belongs.
    fugue::Document scopeDocument() const;

    // --- groups (spec 5) ---
    //
    // Entering a group shows its definition's inside; editing it edits the definition, so every
    // instance changes (5.3). Entering and leaving are not edits, like the viewport; an undo
    // restores the whole workflow and the canvas stays on its level, or goes up to the nearest
    // level that is still there. canvas/group_edit.h has the group edits (`groups`); the scope itself is kept here.

    // The instances entered, outside in ({id, title}), for the breadcrumb; empty at the top.
    QVariantList breadcrumb() const;
    bool inGroup() const { return !m_scope.isEmpty(); }
    QString inheritedPin() const;
    QStringList scope() const { return m_scope; }
    // The level's path id prefix (4.8): the instance ids joined with '/', empty at the top.
    QString scopePath() const { return m_scope.join(QLatin1Char('/')); }
    // The id of the group whose inside is shown, empty at the top.
    QString scopeGroup() const;
    // What the group's exposed inputs do to an inner input of the level shown (spec 5.4, as Compiler::effective reads them): the value
    // the run gives it is the instance entered's (an outer level's wins over it), else the exposed input's default; what is written on
    // the inner node itself is not used. Nothing when no exposed input drives it, or none gives a value (the node's own then runs).
    struct GroupSet {
        fugue::InputValue value;
        bool isDefault = false;  // the exposed input's default, not a value an instance holds
        QStringList level;       // where it is set: the instance ids around the node holding the card input
        QString node;            // the instance, and the group input on it, that hold the value
        QString input;
    };
    std::optional<GroupSet> groupSet(const QString &node, const QString &input) const;
    // Why an input of the level shown cannot be edited there (groupSet), in words naming the card; empty when it can.
    QString setOnGroupProblem(const QString &node, const QString &input) const;
    // Whether an instance of this group of the workflow may be added to the level shown (not
    // when the level is inside it, 5.2).
    bool canAddGroup(const QString &group) const { return canHoldGroup(m_document, group); }
    // Whether the node of the level is a group instance.
    Q_INVOKABLE bool isGroup(const QString &node) const;
    // One input of a node of the level as the face's rows have it (the same map, for an InputWidget drawn outside a node:
    // the task bar's Advanced popover, #231); empty when the node or the input is not there.
    Q_INVOKABLE QVariantMap inputPort(const QString &node, const QString &input) const;
    // How many nodes in the whole workflow (inside groups too) are instances of the group `node`
    // is one of; 0 when it is not a group.
    int groupInstances(const QString &node) const;
    // Frame the selection (5.1, Ctrl+G): a Frame around the selected nodes, holding them.
    Q_INVOKABLE QString frameSelection();
    // Moving a Frame moves the nodes it holds with it (5.1): beginFrameMove, then moveBy and
    // endMove as for nodes.
    Q_INVOKABLE void beginFrameMove(const QString &frame);
    // The topmost Frame whose title bar (its top `band` world units) holds the point.
    Q_INVOKABLE QString frameAt(qreal x, qreal y, qreal band) const;
    // Resizing a Frame (spec 5.1): any edge or corner. frameEdgeAt finds the topmost Frame whose edge or corner holds the point, as
    // {frame, edge}, `edge` being "n", "s", "e", "w", "nw", "ne", "sw" or "se" (empty when none). `band` is the width of the hit band
    // along an edge, half on each side of it (the window passes the larger of 2u and 8 screen px); a corner is a square 1.5 bands each way.
    // The caller leaves out a point over a node or a port. beginFrameResize, then resizeBy and endResize as for a node: one undo step
    // ("Resize Frame"). A dragged edge stops where the Frame would no longer hold what it holds (its nodes' reserved bounds, the Frames in
    // it, and the room around them) or would fall under its least size; at the end it holds the nodes whose middle lies in it (4.5).
    Q_INVOKABLE QVariantMap frameEdgeAt(qreal x, qreal y, qreal band) const;
    // The topmost Frame whose rectangle, grown by half the `band`, holds the point: the one that shows its resize marks.
    Q_INVOKABLE QString frameUnder(qreal x, qreal y, qreal band) const;
    // A Frame's switch (5.1, canvas/canvas_frame_switch.cpp): {state, title, warning}. `state` is "on", "off", "mixed" or
    // "none" (nothing in it to switch); `warning` is the compile check's words when switching off would starve a node outside.
    Q_INVOKABLE QVariantMap frameSwitch(const QString &frame) const;
    // The same for every Frame of the level, by id, for the window.
    QVariantMap frameSwitches() const;
    // Off bypasses the nodes in the Frame that run; on gives back the ones it took, or, when it took none of those that are
    // bypassed, all of them. One undo step. False when there is nothing to change.
    Q_INVOKABLE bool setFrameSwitch(const QString &frame, bool on);
    // On when off, else off.
    Q_INVOKABLE bool toggleFrameSwitch(const QString &frame);
    // The smallest Frame holding every selected node, empty when none: what the keys switch.
    Q_INVOKABLE QString frameOfSelection() const;
    Q_INVOKABLE QString frameOfNode(const QString &node) const;
    // Selects the nodes in the Frame and brings it to the middle of the view.
    Q_INVOKABLE void revealFrame(const QString &frame);
    Q_INVOKABLE void beginFrameResize(const QString &frame, const QString &edge);
    Q_INVOKABLE void renameFrame(const QString &frame, const QString &title);
    Q_INVOKABLE void deleteFrame(const QString &frame);

    // Control panels (spec 4.5.2) of the level shown; canvas_panels.cpp. Each edit is one undo step. Sections and items are named by
    // their place in panels(). addPanel makes a panel with one untitled section and returns its id.
    Q_INVOKABLE QString addPanel(qreal x, qreal y);
    Q_INVOKABLE void renamePanel(const QString &panel, const QString &title);
    // The color of the panel (`section` -1) or of a section: a theme role or a hex color, empty for none.
    void setPanelColor(const QString &panel, int section, const QString &color);
    // Moving a panel: beginPanelMove, then moveBy and endMove as for nodes.
    Q_INVOKABLE void beginPanelMove(const QString &panel);
    Q_INVOKABLE void deletePanel(const QString &panel);
    // The new section's place, or -1 when there is no such panel.
    Q_INVOKABLE int addPanelSection(const QString &panel, const QString &title = QString());
    Q_INVOKABLE void renamePanelSection(const QString &panel, int section, const QString &title);
    // Not the last section: a panel with none could take no items.
    Q_INVOKABLE void deletePanelSection(const QString &panel, int section);
    // Adds the node's result, or with `input` that input of it. False when nothing was added: no such panel, section, node or input,
    // or the panel already has that node and input.
    Q_INVOKABLE bool addPanelItem(const QString &panel, int section, const QString &node, const QString &input = QString());
    Q_INVOKABLE void removePanelItem(const QString &panel, int section, int item);
    // A new panel holding that input of the node, in one undo step; its id, empty when the node has no such input.
    Q_INVOKABLE QString addPanelWith(qreal x, qreal y, const QString &node, const QString &input);
    // The same for a Frame's switch.
    Q_INVOKABLE bool addPanelFrame(const QString &panel, int section, const QString &frame);
    Q_INVOKABLE QString addPanelWithFrame(qreal x, qreal y, const QString &frame);
    // The node's inputs a panel can mirror, those with a control on its card: {input, label}.
    Q_INVOKABLE QVariantList panelInputs(const QString &node) const;

    // Notes (spec 4.5 `comments`, docs/canvas-look.md 10): a comment is a Markdown note. One note at a time is selected, with the nodes
    // unselected (a click on it, Select next note, Add note); Tab then walks its links, Enter follows one or edits the note.
    Q_PROPERTY(QString selectedNote READ selectedNote NOTIFY noteSelectionChanged)
    // The link of the selected note the keys are on (its index in the note's links), -1 for none.
    Q_PROPERTY(int noteLink READ noteLink NOTIFY noteSelectionChanged)
    QString selectedNote() const { return m_selectedNote; }
    int noteLink() const { return m_noteLink; }
    // The note's rendering (note_markdown.h) for the drawing's look: {html, links: [{href, text, kind, target}]}. `style` is {textPx,
    // mono, strong, link}; the workflow's own folder is the picture folder.
    // `style` also takes `folder` (the picture folder) and `graphLinks: false` (node and Frame links are not kept, for a note drawn over no graph
    // of its own), and `noteId`, the workflow's note this is: the pictures of the notes of one workflow share a budget of pixels
    // (noteImagePixelsPerDocument), a note's own pictures count there and the notes drawn after the budget is used show their alt text; with an id
    // the pictures that have to be decoded (a file the process-wide cache of note_pictures.h does not have) are paid from the workflow's decoding
    // budget, without one from a budget of the call's own.
    // The answer is kept by the text and the style, so asking again for a selection or a focus is a lookup, as long as the picture files are
    // as they were.
    Q_INVOKABLE QVariantMap renderNote(const QString &text, const QVariantMap &style) const;
    qint64 noteImagePixels() const; // the pixels the pictures of this workflow's notes hold as drawn (the tests, and the status)
    qint64 notePictureSourceLeft() const { return m_notePictureSource; }
    Q_INVOKABLE QString noteText(const QString &note) const;
    Q_INVOKABLE bool hasNote(const QString &note) const;
    QStringList noteIds() const;
    // A new empty note at the point, selected: one undo step. Returns its id.
    Q_INVOKABLE QString addNote(qreal x, qreal y);
    // Selects the note alone (no node stays selected); an unknown id selects none.
    Q_INVOKABLE void selectNote(const QString &note);
    // The next (by = 1) or previous (-1) note in the file's order, brought into view; the first or last when none is selected.
    Q_INVOKABLE void stepNote(int by);
    Q_INVOKABLE void moveNote(const QString &note, qreal x, qreal y);
    // The height the window drew a note at (its text decides it): a Frame move and a resize need the note's middle. Not stored in the file;
    // a note not reported yet counts as a short one.
    Q_INVOKABLE void setNoteHeight(const QString &note, qreal height);
    // The notes whose middle lies in `area` (the nodes' rule of membership, computed, never stored).
    QStringList notesIn(const QRectF &area) const;
    QRectF noteRect(const QString &note) const;
    Q_INVOKABLE void deleteNote(const QString &note);
    // Typing into a note's text (the text window): the first key of a visit opens an undo step, which ends with endNoteEdit, with
    // another edit of the canvas, or with typing into another note.
    Q_INVOKABLE void typeNote(const QString &note, const QString &text);
    Q_INVOKABLE void endNoteEdit();
    // What a note link does, for the tooltip and the status: {kind: "web"|"node"|"frame", target, exists, address, tip}; empty for a
    // link a note may not carry.
    Q_INVOKABLE QVariantMap noteLinkInfo(const QString &href) const;
    // Follows a link: a node is selected and brought into view, a Frame's nodes are selected and the Frame is brought into view, and a
    // web address is opened in the browser (only here, only from a click or a key). False when the link leads nowhere. Every surface that draws a
    // note follows its links through here (NoteText.qml), and none hands an address to the system itself; `graphLinks` false refuses a node or
    // Frame link (a note shown over no graph of its own).
    Q_INVOKABLE bool followNoteLink(const QString &href, bool graphLinks = true);
    // Whether the selected note has a link for Tab to move to: the `note-links` context of the registry follows it.
    bool noteHasLinks() const;
    // Tab and Shift+Tab on the selected note: the next or previous link, round the note's links. Enter: follows the focused link; with
    // none focused it asks for the text window (noteEditRequested). False when the note has no link.
    Q_INVOKABLE bool stepNoteLink(int by);
    Q_INVOKABLE void activateNote();
    // Where a web link opens (the system's browser; a test sets its own) and the workflow's own folder, which a note's pictures come from
    // (a template's folder, or the folder of the file): read each time a note is drawn.
    void setOpenUrl(std::function<void(const QUrl &)> openUrl) { m_openUrl = std::move(openUrl); }
    void setNoteFolder(std::function<QString()> folder) { m_noteFolder = std::move(folder); }

    // The version the library has of the node's group when it is newer than the workflow's
    // definition ("update available"), else empty.
    QString updateAvailable(const QString &node) const;
    // A node that runs on an older major of its type while a newer one is installed (3.6, #90):
    // the newest version it can move to, else empty. Never a group instance (it has its update).
    Q_INVOKABLE QString newerMajor(const QString &node) const;
    // What moving the node would change: {name, from, to, addedInputs, removedInputs,
    // addedOutputs, removedOutputs}; empty when there is no newer major.
    Q_INVOKABLE QVariantMap majorMove(const QString &node) const;
    // Rewrites the node's version to the newest one (values and links stay, the compiler flags
    // what the new version lacks). One undo step.
    Q_INVOKABLE bool moveToNewerMajor(const QString &node);
    // The node.move-version command: nodeMoveAsked(majorMove(selected)) for the window to show.
    Q_INVOKABLE void requestMajorMove();
    // What a node asks a provider for (#405), one list per provider node, any of whose capabilities serves it (a group instance has one
    // for each provider node inside it, groups within groups too); empty for a node no provider serves.
    QList<QStringList> needsOf(const QString &node) const;
    // The node.run-on command: runOnAsked(the nodes it acts on) for the window to show the menu of targets.
    void requestRunOn(const QString &node);
    QVariantList frames() const;
    // `input` is empty for a result item, `status` is panelItemStatusName's.
    QVariantList panels() const;
    QVariantList comments() const;
    QVariantList reroutes() const;
    // {center: [x, y], zoom} from layout.view, or empty when the file has none.
    QVariantMap view() const;
    // Records the view the canvas shows (the canvas calls it as it pans and zooms).
    Q_INVOKABLE void setView(qreal centerX, qreal centerY, qreal zoom);
    // Moves the canvas's view there: setView, and viewMoveRequested for the canvas to follow.
    void moveView(qreal centerX, qreal centerY, qreal zoom);

    int textSize() const { return m_textSize; }
    // Lays every node and wire out again: one reset of each list.
    void setTextSize(int size);
    QString nodeStyle() const { return m_compact ? QStringLiteral("compact") : QStringLiteral("flat"); }
    void setNodeStyle(const QString &style);
    qreal headerHeight() const { return m_headerHeight; }
    qreal rowHeight() const { return m_rowHeight; }
    qreal footerHeight() const { return m_footerHeight; }
    qreal padBottom() const { return m_padBottom; }
    qreal unit() const { return m_textSize / 3.0; }
    // A node's width when the layout sets none: 60u (Compact 56u). Its content never changes it.
    qreal defaultWidth() const { return m_defaultWidth; }
    // What a manual resize allows (docs/canvas-look.md 4.1): 40u to 120u wide.
    qreal minWidth() const { return qRound(40 * unit()); }
    qreal maxWidth() const { return qRound(120 * unit()); }

    // --- hit tests, in world coordinates ---

    // The port within `radius` of the point, nearest first: {node, port, output, x, y, shape}
    // (x and y: its center), or empty.
    Q_INVOKABLE QVariantMap portAt(qreal x, qreal y, qreal radius) const;
    // Where cards overlap (FugueCanvas): whether a card lies under another at a point, and whether something of `item` (the
    // card on top) takes a press at a point of the scene: a mouse area, a control, a tap handler.
    Q_INVOKABLE bool cardUnderAt(qreal x, qreal y) const;
    // Whether card `a` is drawn over card `b` (the stacking order, then the row order between equals, as portAt reads it).
    Q_INVOKABLE bool drawnAbove(const QString &a, const QString &b) const;
    // The card that takes the pointer at a world point: the one on top by its body or its error chip ("": none).
    Q_INVOKABLE QString cardOwnerAt(qreal x, qreal y) const;
    // Whether card `node` takes the pointer there (CardTopMask asks, through FugueCanvas.isTopAt).
    Q_INVOKABLE bool cardOnTopAt(const QString &node, qreal x, qreal y) const;
    // The window reports where a card's error chip hangs, from the card's top left (y, height; 0 height: none), as it is
    // part of the card's hit shape (card_stack.h).
    Q_INVOKABLE void setErrorChip(const QString &node, qreal y, qreal height);
    Q_INVOKABLE bool takesPointer(QQuickItem *item, const QPointF &scene) const;
    // What a wheel at the point moves on this card, or null: the scroll bar of a text that scrolls in its slot, or a viewer
    // that leaves its wheel to the canvas (ownWheel false).
    Q_INVOKABLE QQuickItem *wheelTargetAt(QQuickItem *item, const QPointF &scene) const;
    // The topmost node under the point, or empty.
    Q_INVOKABLE QString nodeAt(qreal x, qreal y) const;
    // Every node the rectangle touches, as ComfyUI's marquee selects.
    Q_INVOKABLE QStringList nodesIn(const QRectF &rect) const;
    // The wire within `radius` of the point, nearest first: {row, fromNode, fromPort, toNode,
    // toPort, item, midX, midY} (mid: where its cut handle goes), or empty. Only wires whose
    // bounds hold the point are measured, each in 16 straight pieces per curve.
    // A tagged link not drawn as a wire is found by its tag (the stub and the title, at least 20 screen px tall): the same map, plus
    // `rows` (the links the tag stands for: a source's tag all the tagged links of its output), `mark` (the tag's identity) and
    // `stub` ({node, port, output, item}: the port the tag is at, which J acts on).
    Q_INVOKABLE QVariantMap linkAt(qreal x, qreal y, qreal radius) const;

    // --- insert on a wire (canvas_splice.cpp, #949) ---

    // The drawn wire this node's box lies on and fits into, the nearest: {row, fromNode, fromPort, toNode, toPort, item,
    // input, output (the node's ports it would use), segment}, or empty. A node that holds a wire of that type already,
    // that would close a loop, or that has no fitting input and output does not fit.
    Q_INVOKABLE QVariantMap spliceAt(const QString &node) const;
    // The same for a node of `type` not yet added, held at the point by the middle of its title bar (a drag out of the
    // node library; dropCorner()).
    Q_INVOKABLE QVariantMap spliceTypeAt(const QString &type, qreal x, qreal y) const;
    // spliceAt() for the node being moved; empty unless exactly one node is.
    QVariantMap spliceForMove() const;
    // A drop of the library's drag: addNode() at dropCorner(), and with `splice` into the wire it lies on, one undo step.
    Q_INVOKABLE QString addNodeOnWire(const QString &type, qreal x, qreal y, bool splice = true);

    // --- links ---

    // Why the output `fromNode.output` cannot feed the input `toNode.input`, in one
    // translated sentence; empty when it can.
    Q_INVOKABLE QString linkProblem(const QString &fromNode, const QString &output, const QString &toNode,
                                    const QString &input) const;
    // Links the output into the input when linkProblem() is empty. A single input's old link
    // is replaced; a list input gains an item at `item` (-1: at the end). False when refused.
    Q_INVOKABLE bool connectPorts(const QString &fromNode, const QString &output, const QString &toNode,
                                  const QString &input, int item = -1);
    // Removes the link into the input (one list item, or all of them with -1). False when
    // there was none.
    Q_INVOKABLE bool disconnectInput(const QString &node, const QString &input, int item = -1);

    // --- list items (2.7, 12.6) ---
    //
    // A list input with links shows one row per item under its label ("Picture 1 ← Load Image · cat.png"), each with its own socket
    // where that item's wire ends, then a "+" row to add one at the end. The rows are the order the node reads its list in.

    // The item row, "+" row or label row of a list input with items under the world point: {node, port, item (-1 on the label row,
    // the item count on the "+" row), count (the items), grip (on the item's grip, which drags it), link (the wire's row in `links`, -1 for none),
    // fromNode}; empty elsewhere, on a collapsed node and while itemRows is off.
    Q_INVOKABLE QVariantMap listItemAt(qreal x, qreal y) const;
    // While a link is dragged from an output: where a drop at the world point puts it in a list input with items, as {node, port,
    // item (the index it takes), x, y, width (the insertion line in the world), hint ("becomes Picture 2")}. On an item row's upper
    // half it goes before that item, on its lower half after; on the label row and the "+" row at the end. The "+" row is the row's
    // height under the last item, drawn only during the drag, over what lies there. Empty elsewhere, and where the drag cannot end
    // on that input.
    Q_INVOKABLE QVariantMap listDropAt(qreal x, qreal y) const;
    // While item `from` of a list input is dragged by its grip: where letting go at the world point moves it, as listDropAt's map
    // with `item` the index it ends at. Above the first item it goes first, below the last it goes last; empty when that is where
    // it is, and when the point is off the node's width (letting go there moves nothing).
    Q_INVOKABLE QVariantMap listMoveAt(const QString &node, const QString &input, int from, qreal x, qreal y) const;
    // Moves item `from` of the list input to index `to` (the order the node reads it in changes, so its result does): one undo
    // step. False when either is out of range or they are the same.
    Q_INVOKABLE bool moveListItem(const QString &node, const QString &input, int from, int to);
    // The label of item `index` (from 0) of a list input: the manifest's `item_label` with its number ("Picture 2"), else "Image 2"
    // for pictures, else the input's label and the number.
    Q_INVOKABLE QString itemLabel(const QString &node, const QString &input, int index) const;
    QVariantMap itemFocus() const { return m_itemFocus; }
    Q_INVOKABLE void setItemFocus(const QString &node, const QString &input, int item);
    Q_INVOKABLE void clearItemFocus();
    // The list item a command acts on: the context menu's target when it names one, else the focused row of a selected node;
    // {node, port, item} or empty.
    QVariantMap itemTarget(const QVariantMap &target) const;
    // node.item-up and node.item-down: the item one place up or down (the focus follows it). False when it cannot move.
    bool moveItemBy(const QVariantMap &target, int delta);
    bool canMoveItemBy(const QVariantMap &target, int delta) const;
    // node.item-disconnect: the item is a link.
    bool canDisconnectItem(const QVariantMap &target) const;
    bool itemRows() const { return m_itemRows; }
    void setItemRows(bool shown);

    // Dragging a link (12.6): start from a port. From an output, or from an unlinked input,
    // the wire runs from that port. From a linked single input the link is picked up, as in
    // ComfyUI: it is removed and the drag continues from its source output.
    // From an item's socket of a list input (`item`), that item's link is picked up the same way: it leaves the list.
    Q_INVOKABLE void beginLinkDrag(const QString &node, const QString &port, bool output, int item = -1);
    QVariantMap linkDrag() const { return m_drag; }
    // Why the dragged link cannot end on this port; empty when it can. Cheap: what the drag
    // cannot reach is worked out once when it starts. Styled, it is StyledText for the reason
    // chip: the type names bold (docs/canvas-look.md 8.2), everything else escaped.
    Q_INVOKABLE QString dragProblem(const QString &node, const QString &port, bool output,
                                    bool styled = false) const;
    // A drag let go on a node's body (#74): the ports of `node` it can end on, free ones first
    // (an input with no link; any output), as [{port, label, output, free}]. Empty for the node
    // the drag comes from, or with no drag.
    Q_INVOKABLE QVariantList dropTargets(const QString &node) const;
    // Ends the drag on a port (connecting when allowed), or anywhere else with an empty node.
    // On a list input, `item` is the index the link takes (listDropAt); -1 adds it at the end.
    Q_INVOKABLE bool endLinkDrag(const QString &node = {}, const QString &port = {}, bool output = false, int item = -1);

    // Removes every link into the input (all list items) or out of the output (12.4:
    // Ctrl+Alt+click on a port). False when there was none.
    Q_INVOKABLE bool disconnectPort(const QString &node, const QString &port, bool output);
    // Shift+drag from an output moves all its links (12.4): the drag holds the inputs they
    // lead to and looks for another output; endLinkDrag on one that can feed every one of
    // them moves them all, anywhere else leaves them as they were. With no links it is a
    // plain drag from the output.
    Q_INVOKABLE void beginLinksMove(const QString &node, const QString &output);
    // The type of a port of a node on the canvas, or nothing when the node or port is not
    // there or its type is not known (a placeholder's port). Node search uses it to filter
    // by the port a link was dragged from.
    // The type of a port as links see it: its own, except an `any` output that follows inputs (a Switch's value) takes the
    // type of the first followed input linked here, and a followed input takes the type of another one linked (3.2, #591).
    // Nothing linked leaves `any`, a wildcard. A link that no longer fits is kept: the compiler reports type_mismatch.
    std::optional<fugue::PortSpec> portType(const QString &node, const QString &port, bool output) const;
    // Whether an input is an `any` side that took a type from what is linked to the other side (so a link into it must match that
    // type's list-ness too, as the compiler requires).
    bool takesLinkedType(const QString &node, const QString &port) const;

    // --- nodes ---

    // A new node of an installed type at the point; its id, or empty for an unknown type.
    // Its seed widgets start as setNewNodeOptions says, and so does a Save node's embed.
    Q_INVOKABLE QString addNode(const QString &type, qreal x, qreal y);
    // What new nodes start with (settings.json's new_seed and embed_workflow): seed widgets
    // on "random" (randomize) or "fixed" (a random number kept), and an `embed` choice input
    // (Save Image, 11.7) on that choice when the input offers it.
    void setNewNodeOptions(const QString &seed, const QString &embed);
    // --- node pictures (#263, spec 12.7) ---

    // The picture mode (settings.json's picture_mode, pushed by the settings model): the picture a
    // node shows depends on it, on the node type's role and on the node's own override.
    fugue::PictureMode pictureMode() const { return m_pictureMode; }
    void setPictureMode(fugue::PictureMode mode);
    // The node's override, layout.nodes.<id>.picture: show, hide or default (no key).
    fugue::PictureOverride pictureOverride(const QString &node) const;
    // Whether the node shows its picture now (a hidden one is shorter and its thumbnail is not made).
    bool showsPicture(const QString &node) const;
    // Whether the node has a picture to show or hide at all (a number or a text node has none).
    bool canHavePicture(const QString &node) const;
    // node.picture-show, -hide and -default: the override of every selected node that can have a
    // picture. One undo step. `value` is "show", "hide" or "" (default).
    Q_INVOKABLE void setPictureOverride(const QString &value);
    // Whether that command would change a selected node: show: one is hidden now; hide: one shows
    // now; default: one has an override.
    bool pictureCommandApplies(fugue::PictureOverride value) const;

    // A list result on a node (2.7, 12.7): the item the card shows, 0-based. Session state only (ComfyUI's batch preview selection is not
    // saved either): never in the workflow, the layout or a key, and 0 again for each new result. item() is held to the items the node
    // has now (0 without a list); itemChoice() is the choice as made, for a caller that knows the count better (CanvasRuns::show, which
    // builds the node's state before it is set).
    Q_INVOKABLE int item(const QString &node) const;
    int itemChoice(const QString &node) const;
    // Back to the first item: a new result.
    void resetItem(const QString &node);
    Q_INVOKABLE void setItem(const QString &node, int index);
    // How many items the node's list result has now; 0 when it has none (a single value shows no strip).
    Q_INVOKABLE int itemCount(const QString &node) const;
    // graph.item-previous and graph.item-next: the selected node, one item back or forward (no wrap). False when nothing moved.
    Q_INVOKABLE bool stepItem(int delta);
    // Whether the selected node has an item to step to in that direction.
    bool canStepItem(int delta) const;

    // Removes the selected nodes and every link into or out of them, after linking what fed each one to what it fed (spec 3.5a).
    Q_INVOKABLE void deleteSelection();
    // Bypass or mute (3.5) the selection, `mode` being "bypass" or "mute": every selected
    // node takes the mode, unless all of them have it already, and then all go back to normal.
    Q_INVOKABLE void toggleMode(const QString &mode);
    // Collapses the selection, or expands it when all of it is collapsed already.
    Q_INVOKABLE void toggleCollapsed();
    // The node.pin command (#55): pins the selection in place, or unpins it when all are pinned;
    // a pinned node does not move with a drag or its Frame. One undo step.
    Q_INVOKABLE void togglePinned();
    // The node.align-* and node.distribute-* commands (#58): `mode` is "left", "right", "top" or
    // "bottom" (the selection shares that edge) or "horizontal" or "vertical" (equal gaps between
    // the nodes; three or more). A pinned node stays. One undo step; false when nothing moved.
    Q_INVOKABLE bool alignSelection(const QString &mode);
    // Tidy (#839): the selected nodes laid out left to right by their links (canvas/tidy.h), in the
    // gap below. One undo step; false when nothing moved.
    Q_INVOKABLE bool tidySelection();
    // The room Tidy and Distribute leave between nodes: layout.gap, remembered with the workflow (its groups
    // included), 24 until set. setArrangeGap clamps it to 8..400 and is one undo step; 0 puts it back to unset.
    Q_INVOKABLE qreal arrangeGap() const;
    Q_INVOKABLE bool arrangeGapIsSet() const;
    Q_INVOKABLE void setArrangeGap(qreal gap);
    // The edit.rename command (#55): the title the canvas shows, layout.nodes.<id>.title; empty
    // goes back to the type's name. One undo step.
    // On a group card it renames the group (#74, as ComfyUI renames a subgraph from its node's
    // title), and when the group is in the library offers to rename it there (libraryRenameOffered).
    Q_INVOKABLE void renameNode(const QString &node, const QString &title);
    // True when the selection is not empty and every selected node has the state the toggle
    // commands act on: "bypass", "mute", "collapsed" or "pinned" (what they would remove).
    bool selectionAll(const QString &state) const;
    // Freeze (10.4): each node of `keys` (id -> the key its result is frozen to, empty to unfreeze) takes it, in one undo step named
    // `text`. The decision is engine/freeze.h's (chooseFreeze); this only writes it.
    void setFrozenKeys(const QMap<QString, QString> &keys, const QString &text);

    // --- run state (#19) ---

    // What a run shows on a node, replacing what it showed: {state, progress, seconds, error,
    // warnings, thumbnail, thumbnailAspect (height / width), thumbnailInfo, values (output
    // name -> the last value as text)}. Missing keys are empty. Kept across edits of the node.
    Q_INVOKABLE void setRunState(const QString &node, const QVariantMap &state);
    Q_INVOKABLE void clearRunState();
    // Every node's run state at once: the listed ones set, the others cleared, each node laid out once (a level or a tab shown).
    void setRunStates(const QHash<QString, QVariantMap> &states);
    // Only a running node's progress (0 to 1): one role, no layout, for a run's frequent updates.
    void setRunProgress(const QString &node, qreal progress);
    // The end of the answer a running text node is writing (NodeList::LiveText): nothing else of the card changes, and its layout never does.
    void setLiveText(const QString &node, const QString &text, const QString &stage);
    // The node's title as the canvas shows it; empty when there is no such node.
    Q_INVOKABLE QString nodeTitle(const QString &node) const;
    // The node as a sentence names it (#228): its title, with its id after it only when another node shown has the same
    // title ("Canvas Region (12)"); empty when there is no such node. User text names a node so, never by its id alone.
    Q_INVOKABLE QString nodeName(const QString &node) const;

    // A Compare Images node's viewer (#62): what a person changed on it, kept here so the node's
    // face, the large view and the keys share one state. It is session state, like a node's
    // last result: no undo step, no unsaved mark, not in the workflow file. Keys: mode
    // ("slider", "slider_horizontal", "side_by_side", "flip", "difference"), position (0..1),
    // showB, zoom (1 = fit), actual (1:1), centerX, centerY. Unset keys start from the node's own
    // Mode and Position widgets.
    Q_INVOKABLE bool isCompare(const QString &node) const;
    Q_INVOKABLE QVariantMap compareView(const QString &node) const;
    // Its last result's pictures (the `compare` role): a, b, difference, composite and the labels.
    Q_INVOKABLE QVariantMap compareResult(const QString &node) const { return m_run.value(node).compare; }
    // A video or sound result's player data (the `media` role): what the large view plays.
    Q_INVOKABLE QVariantMap mediaResult(const QString &node) const { return m_run.value(node).media; }
    // The whole text each output of the node made in its last run, by output name (#715): what a linked text input
    // got. Empty before a run, and after the run state is cleared.
    QVariantMap runTexts(const QString &node) const { return m_run.value(node).texts; }
    // The node's error as its card shows it (a run's or a check's); empty when none.
    Q_INVOKABLE QString runError(const QString &node) const { return m_run.value(node).error; }
    // The node the text window (node.edit-text) opens on: `target` (the node a menu was opened on) when it has a text input,
    // else the one selected node when it has; empty when there is none.
    QString textEditNode(const QString &target) const;
    // Selects the node alone and puts its header in the middle of the view, at the zoom the view has.
    Q_INVOKABLE void reveal(const QString &node);
    Q_INVOKABLE void setCompareView(const QString &node, const QVariantMap &changes);
    // One of "flip", "next-mode", "fit", "actual" on the node, as the keys do. False when the
    // node is no Compare Images or the step is unknown.
    bool compareStep(const QString &node, const QString &step);
    // Hold-to-peek (#420): begin goes to 100% of the larger picture centered on `imagePoint` (0..1 of A's frame; a
    // point outside keeps the center) and remembers the view; end gives it back after a hold, or toggles 100% as `1`
    // does after a tap (under 200 ms). A second begin (key autorepeat) and an end with no begin do nothing.
    Q_INVOKABLE void comparePeekBegin(const QString &node, const QPointF &imagePoint);
    Q_INVOKABLE void comparePeekEnd(const QString &node, double heldMs);
    // The one selected node when it is a Compare Images, else empty.
    Q_INVOKABLE QString selectedCompare() const;
    // Node help (12.14, canvas_help.cpp): the page of a node of this level, empty for none; and of a node type as the search lists it.
    Q_INVOKABLE QString nodeHelpPage(const QString &node) const;
    Q_INVOKABLE QString typeHelpPage(const QString &typeId) const;
    // F1, a node's Help and the search's Help ask for the help panel: on a node, else on a type. `toggle` (the key) closes the panel
    // when it shows that node already.
    Q_INVOKABLE void requestHelp(const QString &node, const QString &typeId, bool toggle = false) {
        emit nodeHelpRequested(node, typeId, toggle);
    }
signals:
    void compareViewChanged(const QString &node);
public:
    // The Crop node's frame (#73): its x, y, width and height as the node cuts them (the values the
    // node holds, the defaults for one never set), {x, y, width, height, editable}; `editable` is false
    // when any of the four is linked, whose value is not known before a run. Empty for another node.
    // cropRect and setCropRect also serve a node with a `crop` input over its own file (Load Image): the rectangle is that
    // text, {set: false} and larger than any picture without one; the whole picture is written as no crop.
    Q_INVOKABLE bool isCrop(const QString &node) const;
    Q_INVOKABLE QVariantMap cropRect(const QString &node) const;
    // Writes the four numbers as one undo step (named "Crop"), only those that changed; false when
    // nothing changed, the node is no Crop or one of the four is linked.
    Q_INVOKABLE bool setCropRect(const QString &node, const QVariantMap &rect);
    // Rotate's Straighten (#953): the node's `angle` as the canvas draws and edits it, {angle, editable}; `editable` is false while the
    // angle is linked (its value is not known before a run). Empty for another node. setStraightenAngle writes it, rounded to a
    // hundredth of a degree, as one undo step named "Straighten"; false when nothing changed, the node is no Rotate or the angle is linked.
    Q_INVOKABLE bool isRotate(const QString &node) const;
    Q_INVOKABLE QVariantMap straightenAngle(const QString &node) const;
    Q_INVOKABLE bool setStraightenAngle(const QString &node, double angle);
    // 360 View (spec 14.2): the node's views as its face draws and edits them, {views: [{yaw, pitch, roll, focal, aspect}], selected,
    // editable, problem}. `editable` is false while `views` or `selected` is linked (their values are not known before a run) or the
    // views text is no list of views (`problem` says what is wrong, `views` is empty then). Empty for another node.
    // Each write is one undo step and false when nothing changed, the node is no 360 View, or the views cannot be edited:
    //  - setPanoramaCamera: the numbers of `camera` ({yaw, pitch, roll, focal}, any of them) into view `index` (the selected one when
    //    -1; any other becomes the selected one in the same step: a view moved on the map is the view shown), held to their ranges,
    //    "Look around";
    //  - setPanoramaAspect: the selected view's shape (one of panorama::aspectChoices), "Change view shape";
    //  - addPanoramaView: a view centred at `yaw`, `pitch` (a click on the map), with the selected view's focal length and shape and no
    //    roll, at the end, now selected, "Add view" (false at the limit of 32); the other views do not change;
    //  - selectPanoramaView: which view the face shows, "Select view";
    //  - removePanoramaView: view `index` (the last one stays), "Remove view".
    Q_INVOKABLE bool isPanorama(const QString &node) const;
    Q_INVOKABLE QVariantMap panoramaViews(const QString &node) const;
    Q_INVOKABLE bool setPanoramaCamera(const QString &node, const QVariantMap &camera, int index = -1);
    Q_INVOKABLE bool setPanoramaAspect(const QString &node, const QString &aspect);
    Q_INVOKABLE bool addPanoramaView(const QString &node, double yaw, double pitch);
    Q_INVOKABLE bool selectPanoramaView(const QString &node, int index);
    Q_INVOKABLE bool removePanoramaView(const QString &node, int index);
    // The 3D view (spec 14.6): a node with an output of type `fugue/points` or `fugue/splat` gets a viewport on its face once it has
    // made one. `viewCamera` is {camera: {azimuth, elevation, roll, distance, target_x, target_y, target_z, lens} (the
    // values the node holds, its defaults for those never set; an input the node lacks is left out), limits: {name:
    // [min, max]}, editable, shape: {aspect, width, height}}; `editable` is false while any of them is linked, `shape` (the frame's,
    // view3d::FrameShape) is empty for the photo's. Empty for another node.
    Q_INVOKABLE bool isViewport(const QString &node) const;
    Q_INVOKABLE bool isSplatView(const QString &node) const; // and its viewport shows a Gaussian splat (14.7)
    // `window` is the part of the view the node draws, {x, y, w, h, whole} as fractions (empty for a node without one); a linked `camera` gives the
    // numbers and the window of the node it comes from.
    Q_INVOKABLE QVariantMap viewCamera(const QString &node) const;
    // Writes the camera numbers that changed as one undo step ("Move view"); false when nothing changed, the node has
    // no viewport or one of them is linked.
    Q_INVOKABLE bool setViewCamera(const QString &node, const QVariantMap &camera);
    // Select Splat Region's paint (#1110): `viewCamera().paint` is {available, path, hint} for a node with a `painted` input, empty for
    // another. `path` is the stored mask as it is (empty for none); `available` is false while a mask, a camera or a camera or window number
    // is linked, or the window is part of the view (the mask is painted over the whole view), and `hint` says which. The mask is stored with
    // the view it was painted at (`painted_view`), which the run checks. `window.whole` says the window is the whole view. `regionMaskSize` is the
    // pixel size the mask is painted at for a photo of that size: the frame the node renders (view3d::frameSize). `setRegionMask`
    // writes the stored mask (empty: none) as one undo step, "Paint mask" or "Clear mask"; the problem as text, or empty.
    Q_INVOKABLE QSize regionMaskSize(int photoWidth, int photoHeight) const;
    Q_INVOKABLE QString setRegionMask(const QString &node, const QString &path);
private:
    // Writes `views` and `selected` of a 360 View as one undo step `text`, only what changed.
    bool writePanorama(const QString &node, const QList<fugue::panorama::View> &views, int selected, const QString &text);
private:
    QVariantMap paintOf(const QString &node, bool editable, const QVariantMap &window) const;
    QVariantMap viewCameraOf(const QString &node, int depth) const;
    QVariantMap viewWindow(const QString &node) const;
    // A run showed a Crop the picture `id` (the hash it is kept under), `size` its pixels. A node that has no recorded picture takes the one it last saw this session (none: nothing); one set for another picture is reset to the whole of this one (x, y 0, the size), as one undo step "Reset crop", and
    // records it. The same picture again (a cache hit) keeps the crop. Nothing while a number is linked. The reset is queued to the
    // next pass of the event loop: this is called while a run event is shown, where an edit would rebuild what that caller loops over
    // (the crashes of 2026-11-30); it is dropped if by then the document was replaced, the level changed or the crop holds this picture.
    void cropSees(const QString &node, const QString &id, const QSize &size);
    // A run gave a 3D view (with a `source` input) the cloud of the photo `id`. A camera moved away from the photo's own view belongs to
    // the photo in `source`: with none yet this photo is recorded (no undo step, through the whole history), and with another one every
    // camera number goes neutral, as one undo step "Reset view". Nothing while a number is linked, the camera is
    // neutral or the level shown is a group's.
    void viewSees(const QString &node, const QString &id);
    // The inputs of a node that belong to the picture of its own file input: those of a Load Image (its type records them), or
    // of a group instance whose ports lead to one inner Load Image with its file. `file` is empty when there are none.
    struct PictureBound {
        struct Input {
            QString name, record;
            bool records = false; // the node has the record input (a group instance has none)
        };
        QString file;
        QString innerFile; // a group instance: the inner Load Image's own file, what its mask was painted on while the instance has none
        QList<Input> inputs;
    };
    PictureBound pictureBound(const QString &node) const;
    bool setFileCrop(const QString &node, const QRect &rect);
    // The edit `reset` on the next pass of the event loop (onNextPass), when `stands` still says so and `source` is another picture's. The step before it already holds the new `source`, so an undo gives the old values to this picture.
    void resetForPicture(const QString &node, const QString &id, const QString &text, const std::function<bool()> &stands, const std::function<void()> &reset);
    void onNextPass(const QString &node, const std::function<void()> &act);
    // In endEdit: a 3D view whose camera numbers the edit changed holds them for the photo it shows now, in the same step; while
    // that is not known (a file reopened, another photo picked and not run) `source` stays as it is.
    void recordViewPhotos();
    // In endEdit: Object to 3D (a splat output) that the edit gave another photo is seen from that photo's own view again, in the same
    // step (spec 14.7). Opening, undo, redo and a run are no edits, and never come here.
    void resetCamerasForNewPhotos();
    // photoOrigin's pictures with each file that can be read named by its content, as the workflow's file reads it now, so the
    // same picture under another path (Save's "Move images") is the same photo. Hashes are kept by path, size and time.
    QStringList photoContents(const QStringList &photos);
public:
    // The painted mask of a node (spec 14.4, #174): the node's first input of widget `mask`, empty for
    // a node with none. `maskState` is {input, over, path, editable}: the input's name, the image
    // input it is painted over ("" for the node's own file, as Load Image), the stored literal as it
    // is (empty for none) and whether it can be changed (not linked). Empty without such an input.
    Q_INVOKABLE QString maskInput(const QString &node) const;
    Q_INVOKABLE QVariantMap maskState(const QString &node) const;
    // Sets the mask input to the file `path` (empty: no mask) as one undo step; the problem as text, or
    // empty. The mask editor's `saved(path)` goes here.
    Q_INVOKABLE QString setMaskPath(const QString &node, const QString &path);
    // The painted canvas of a node (spec 14.4, #181): the node's first input of widget `paint`, as the
    // mask above. `paintState` is {input, over, path, editable, linked, width, height}: `over` is the
    // picture input, `linked` whether a node feeds it (its picture is known only after a run), and
    // `width` and `height` the node's Width and Height when they are plain numbers (0 for unset or linked),
    // the size of a blank canvas. Empty without such an input.
    Q_INVOKABLE QString paintInput(const QString &node) const;
    Q_INVOKABLE QVariantMap paintState(const QString &node) const;
    // Sets the paint input to the file `path` (empty: nothing painted) as one undo step; the problem as
    // text, or empty. The paint window's `saved(path)` goes here.
    Q_INVOKABLE QString setPaintPath(const QString &node, const QString &path);
    // The world point (x, y) lies on the node's picture (a result or a file's image), not on a text
    // standing in its place: where a double click opens the large view.
    Q_INVOKABLE bool pictureAt(const QString &node, qreal x, qreal y) const;
    // The window that double click opens: "crop", "paint", "mask" or "image" (the large view).
    QString pictureViewer(const QString &node) const;
    // The world point (x, y) lies on the node's text result, the excerpt that stands in the picture's place (#715): where a double
    // click opens the text window on the whole result. Not on a placeholder ("No result yet"), a number or a video's player.
    Q_INVOKABLE bool textResultAt(const QString &node, qreal x, qreal y) const;
    // The whole text the node's last run made on its first text output, as the text window shows it: {has, output (its name),
    // label, text}; {has: false} before a run.
    Q_INVOKABLE QVariantMap resultText(const QString &node) const;
    // The world point (x, y) lies on the slot of the node's result, a placeholder too: a right-click there offers Add to panel.
    Q_INVOKABLE bool resultSlotAt(const QString &node, qreal x, qreal y) const;
    // The node's card has a slot for a result, so a control panel can show it (4.5.2): a sink, a node with an image, video or
    // audio output, a Load node, or a group with an image output or such a Load node on its face.
    Q_INVOKABLE bool canShowResult(const QString &node) const;
    // What the node card's slot shows (setRunState), for a control panel's result item: {kind: "picture", "text", "media",
    // "viewport" (a 3D view with no picture), "hidden" (the node's picture is off) or "empty", state, progress, thumbnail, aspect,
    // info, file, text (a text result's excerpt, or an empty slot's words), dim, crop, framed (a CropThumbnail), viewer (what a
    // double-click opens, empty for nothing), items, item}. It changes with the node's roles (NodeList's dataChanged).
    Q_INVOKABLE QVariantMap resultPreview(const QString &node) const;
    // The node whose output feeds the node's input, or empty (a literal, nothing, or a missing node).
    Q_INVOKABLE QString linkedFrom(const QString &node, const QString &input) const;
    // The seam for #49 (node size): the pixel size of the node's last image (setRunState's
    // `thumbnailSize`), empty without one. previewSizeChanged(node) fires when a thumbnail
    // comes, goes or changes size, after the node's rows were laid out again with it.
    Q_INVOKABLE QSizeF previewSize(const QString &node) const;
    // setRunState's `thumbnailCrop` (the ThumbnailCrop role), for the large view.
    Q_INVOKABLE QRectF previewCrop(const QString &node) const;
    // The node card made its rows (it came into view at a readable zoom), or a control panel shows the node's result:
    // rowsMade(node) tells whoever makes previews only for those (CanvasRuns, the image of a Load Image's file).
    Q_INVOKABLE void noteRowsMade(const QString &node) { emit rowsMade(node); }

    // --- clipboard ---

    // The selection as a workflow document (a `.fugue` file of just those nodes, their
    // layout, and the group definitions they use); empty when nothing is selected. Links to
    // nodes outside it are kept, so a paste with connections can restore them.
    Q_INVOKABLE QString copySelection() const;
    // Adds the nodes of a copied document (any `.fugue` text) with new ids, the copy's top
    // left at the pointer (else the view's center), and selects them. Links between them
    // are kept; with `connected` (Ctrl+Shift+V), so are links from nodes still in this
    // workflow that can feed them. Their ids, or none when the text is not a workflow.
    Q_INVOKABLE QStringList paste(const QString &text, bool connected = false);
    // Ctrl+D: a copy of the selection beside it, selected. Links between them are kept.
    Q_INVOKABLE QStringList cloneSelection();
    // Alt+drag: copies the node (the selection when the node is in it) where it is, selects
    // the copies and starts moving them; endMove() ends the gesture, one undo step in all.
    Q_INVOKABLE void beginCloneMove(const QString &node);
    // The pointer over the canvas, in world coordinates, where paste puts nodes; undefined
    // (clearPointer) when it is not over the canvas. The canvas binds it.
    QVariant pointer() const { return m_pointer ? QVariant(*m_pointer) : QVariant(); }
    void setPointer(const QVariant &point);
    void setPointer(qreal x, qreal y) { m_pointer = QPointF(x, y); }
    void clearPointer() { m_pointer.reset(); }

    // --- undo (12.11) ---

    QUndoStack *undoStack() const { return m_undo.get(); }
    // When the step Undo would take back (Redo bring back) was made, in ms since the epoch, if it changed the node `node`; 0 when
    // there is none or it left that node as it was. One history with a Canvas area's own revisions: canvas/undo_merge.h.
    qint64 undoStepTime(const QString &node) const;
    qint64 redoStepTime(const QString &node) const;
    // Hands the undo stack over (a tab keeps it while another is shown) and starts an empty one.
    std::unique_ptr<QUndoStack> takeUndoStack();
    // Uses this stack, taken earlier for the document now set, in place of the current one.
    void setUndoStack(std::unique_ptr<QUndoStack> stack);
    // Brackets several edits into one undo step: the first begin takes the document as it
    // is, the last end pushes one command named `text` when the content changed.
    // An edit that begins while a mouse gesture (a move, a link drag, a resize) is open ends
    // that gesture first, so the gesture's step holds the gesture alone.
    void bridgeDeleted(fugue::Document &document, const QStringList &ids) const;
    void beginEdit();
    void endEdit(const QString &text);
    // Makes the document this one as one undo step named `text`, touching only what differs
    // (every edit here ends in it; a reload from outside, 11.8, can use it too). Start from
    // document(), which has the positions on screen.
    // `followRoutes` false: the caller has set layout.links for the links it changed.
    void commit(const fugue::Document &document, const QString &text, bool followRoutes = true);
    // Rewrites the document on the canvas and every document the undo steps keep, as no step
    // of its own: for a change that names the same things another way, such as relative file
    // paths made absolute before a Save As to another folder (workflows.cpp), so an undo
    // afterwards still names the files it named before.
    void rewriteDocuments(const std::function<void(fugue::Document &)> &rewrite);
    bool canUndo() const;
    bool canRedo() const;
    QString undoText() const;
    QString redoText() const;
    // Steps kept per stack; the oldest go first.
    static constexpr int undoLimit = 50;
    // A gesture still in progress is finished first.
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    // The step undo (redo) would take changes the workflow's `app` block and nothing else: the one kind of step a body that hides the graph lets through
    // (apps/app_window.cpp). False while an edit is open, which would be a step of its own first.
    bool undoChangesApp() const;
    bool redoChangesApp() const;

    // --- view commands ---

    // Sets the view to fit the selection, or every node when none is selected, in a canvas
    // of this size (ComfyUI's `.`). False when there are no nodes.
    Q_INVOKABLE bool fitView(qreal width, qreal height, qreal reservedTop = 0, qreal reservedBottom = 0);
    // Ask the canvas to zoom by the factor at its center, or to fit (fitRequested).
    void requestZoom(qreal factor) { emit zoomRequested(factor); }
    void requestFit() { emit fitRequested(); }
    bool linksHidden() const { return m_linksHidden; }
    bool showTagged() const { return m_showTagged; }
    qreal tagFont() const { return m_tagFont; }
    void setTagFont(qreal px);
    void setShowTagged(bool shown);
    void setLinksHidden(bool hidden) {
        if (hidden != m_linksHidden) {
            m_linksHidden = hidden;
            if (hidden)
                clearLinkSelection(); // no wire to hold on to, and nothing to take Escape for
            emit linksHiddenChanged();
        }
    }
    static constexpr qreal minZoom = 0.1;
    static constexpr qreal maxZoom = 4;

    // Moving: beginMove picks what moves (the selection when the node is in it, else just
    // the node), moveBy offsets them from where they started, endMove finishes.
    // Resizing (#49). A node is auto-sized unless the layout pins its size: it has the
    // default width, its height fits its content (multiline text, the run's thumbnail) and
    // is recomputed only when that changes. A resize pins the width (40u to 120u) and height
    // (never below what the content needs); autoSize() unpins them. Any corner of an
    // open node resizes it (#63): resizeCornerAt finds the node and corner ("nw", "ne",
    // "sw", "se") whose square of `size` world units, inside the node, holds the point, or
    // empty. A top or left corner moves the node too, so the opposite corner stays put. A
    // resize, begin to end, is one undo step.
    Q_INVOKABLE QVariantMap resizeCornerAt(qreal x, qreal y, qreal size) const;
    Q_INVOKABLE void beginResize(const QString &node, const QString &corner = QStringLiteral("se"));
    Q_INVOKABLE void resizeBy(qreal dx, qreal dy); // the corner's travel since beginResize
    Q_INVOKABLE void endResize();
    Q_INVOKABLE bool autoSize(const QString &node);

    // The node whose Advanced section header (5.4, 6.1) holds the point, or empty; and showing
    // or folding that section (layout only, one undo step).
    Q_INVOKABLE QString advancedHeaderAt(qreal x, qreal y) const;
    Q_INVOKABLE void toggleAdvanced(const QString &node);

    Q_INVOKABLE void beginMove(const QString &node);
    Q_INVOKABLE void moveBy(qreal dx, qreal dy);
    // `splice`: the one node moved goes into the wire it lies on, in the move's own undo step.
    Q_INVOKABLE void endMove(bool splice = false);
    Q_INVOKABLE QPointF position(const QString &node) const;
    // The node's box in the world, as drawn (a collapsed one is its header); empty for none.
    Q_INVOKABLE QRectF nodeRect(const QString &node) const;
    // The room the node may need: nodeRect, plus the footer band a run gives it and the largest picture a run can put on it (a result or a
    // live preview, a square at the card's width, docs/canvas-look.md 10), whether it shows them now or not. Tidy fits its Frames to this, and
    // layoutProblems checks a layout against it, so a Frame never changes size while a run goes on.
    QRectF reservedRect(const QString &node) const;
    // What is wrong with the layout (spec 4.5): a Frame whose stored rectangle does not hold, with the room tidy keeps, the reserved
    // bounds of a node whose middle lies in it (`frame_too_small`, `need` is the rectangle that would), and two nodes whose reserved
    // bounds overlap (`nodes_overlap`). Empty when the layout is as Tidy would leave it.
    struct LayoutProblem {
        QString code, frame, frameTitle, node, other; // `frame` and `other` only where the code says
        QRectF need;
    };
    QList<LayoutProblem> layoutProblems() const;
    // The value input whose row the world point is on, as {node, input}, or empty: what the app builder's click-to-expose
    // mode reads (a linked input, a folded Advanced one and a collapsed node have none).
    Q_INVOKABLE QVariantMap inputRowAt(qreal x, qreal y) const;
    // That input's row in the world, as drawn; empty when it has none.
    Q_INVOKABLE QRectF inputRowRect(const QString &node, const QString &input) const;

    // --- selection ---

    // mode: "replace", "add", "subtract" or "toggle".
    Q_INVOKABLE void select(const QStringList &ids, const QString &mode = QStringLiteral("replace"));
    Q_INVOKABLE QStringList selectedIds() const;
    // The link rows into or out of these nodes (the wires a selection highlights).
    Q_INVOKABLE QList<int> linkRows(const QStringList &nodes) const;

    // --- tagged links (spec 4.5): layout.links["<node>.<input>"].tag, drawing only ---

    // Selects the links of these rows (a click on a wire or a tag), no node. An empty list clears, the nodes too.
    Q_INVOKABLE void selectLinks(const QList<int> &rows);
    // Clears the selected links only (Escape), leaving the nodes selected.
    Q_INVOKABLE void clearLinkSelection();
    // Lets go of the selected links that have no row any more (a link cut or a node deleted): drawn again, the same link is not selected.
    void pruneLinkSelection();
    QList<int> linkSelectionRows() const;
    // The links the Tag command acts on: the links a context menu was opened on (`target.links`), else the selected links, else the
    // links leaving the selected nodes.
    QList<int> tagTargets(const QVariantMap &target = {}) const;
    // Whether every link of `rows` is tagged (rows is not empty).
    bool allTagged(const QList<int> &rows) const;
    // Tags (or untags) the links of these rows: one undo step, "Tag links" or "Untag links". False when nothing changes.
    Q_INVOKABLE bool setTagged(const QList<int> &rows, bool tagged);
    // The Tag command: untags the targets when all are tagged, else tags them all.
    bool toggleTag(const QVariantMap &target = {});
    // The tag's place and text for each tagged link not drawn as a wire, as the window draws it: [{id, row, rows, source, x, y, dir,
    // color, title, text, fontPx, lineX, labelX, labelWidth, elided, name, hit}] (empty off the full tier and with Show tagged on). The
    // window reads tagList(), which follows this in place.
    QVariantList tagMarks() const;
    // The same, as the rows the window's list takes (what a recompute makes).
    const QList<TagRow> &tagRows() const;
    // The row of the link into `node.input` (item -1: the whole value), or -1.
    int linkRowInto(const QString &node, const QString &input, int item = -1) const;
    bool isTagged(int row) const;
    int taggedCount() const;
    Q_INVOKABLE void selectAll();
    // The Graph's Select menu (2026-12-02): no node selected, and the nodes of this level that are not selected, in place of those that are.
    Q_INVOKABLE void selectNone();
    Q_INVOKABLE void invertSelection();

    // A port type's color and shape (12.6). The color is a key for the theme's portColor()
    // (a built-in type's id, or "declared"), or "any" or "unknown" (a placeholder's port);
    // the QML picks the color. The shape: circle, square, diamond or ring.
    static QString colorKey(const std::optional<fugue::PortSpec> &type, fugue::PortKind kind);
    static QString shape(const std::optional<fugue::PortSpec> &type, fugue::PortKind kind);

signals:
    void documentReset();
    // setDocument() put another document in (a tab, a file opened); documentReset follows. Not
    // sent when a group is entered or left, or by an undo.
    void documentReplaced();
    // The level shown changed: a group was entered or left (the rows were reset just before).
    void scopeChanged();
    // With the scope, and when this computer's Run AI nodes on changes (a model pick's pin gives way to it, #941).
    void inheritedPinChanged();
    void nodeMoveAsked(const QString &node, const QVariantMap &changes);
    void runOnAsked(const QStringList &nodes);
    // The group.interface command: the window opens the interface editor of the group shown.
    void interfaceEditorRequested();
    // The frame.rename command: the window asks for the title.
    void frameRenameRequested(const QString &frame);
    // The node.color.custom command (#52): the window opens the color wheel for what `target` names
    // (applyLayoutColor, menu/menu_commands.h).
    void colorPickRequested(const QVariantMap &target);
    // The edit.rename command and a double-click on a title (#55) or on a group's port (#72): the
    // window asks for the new title or label.
    void nodeRenameRequested(const QString &node);
    // The node.edit-text command (#715): the window opens the text window on the node's first multiline input.
    void textEditRequested(const QString &node);
    // A node's run state became another (what its skill last ran with may have changed).
    void runStateChanged(const QString &node);
    // The node.view-skill command: the window shows the node's skill, read-only.
    void skillViewRequested(const QString &node);
    // A help page asked for before may read otherwise now: an edit (a node gone or of another version) or the node types read again.
    void helpPagesStale();
    void nodeHelpRequested(const QString &node, const QString &typeId, bool toggle);
    void portRenameRequested(const QString &node, const QString &port, bool output);
    // A paste added nodes from this document: the same questions as for opening it (missing
    // nodes, packs to trust) are asked of it (Workflows).
    void pasted(const fugue::Document &document);
    void framesChanged();
    void frameSwitchesChanged(); // once per turn of the event loop, however many changes there were
    // The panels changed, or what one of their items resolves to did.
    void panelsChanged();
    // What the panel commands ask of the view: a new panel at the menu's point (`target` {x, y}) or where the view says, a title
    // typed in place (`section` -1: the panel's), and the keys moved to the next (1) or previous (-1) panel.
    void panelAddRequested(const QVariantMap &target);
    void panelRenameRequested(const QString &panel, int section);
    void panelStepRequested(int step);
    void noteSelectionChanged();
    // The selected note's text window is asked for (Enter, Alt+T, a double-click): the window opens it.
    void noteEditRequested(const QString &note);
    // Add note: the window puts a note at the pointer, else in the middle of the view, and opens its text (`target` is the menu's point).
    void noteAddRequested(const QVariantMap &target);
    void reroutesChanged();
    void arrangeGapRequested(); // the Gap… command: the view asks for a number (#839)
    void metricsChanged();
    void linkDragChanged();
    // endMove() ran: the gesture's own release, or an edit, undo or redo that took the move away mid-drag.
    void moveEnded();
    void selectionChanged();
    void linksHiddenChanged();
    void showTaggedChanged();
    void tagFontChanged();
    void linkSelectionChanged();
    void itemRowsChanged();
    void itemFocusChanged();
    void pictureModeChanged();
    // A node's selected item changed (setItem, stepItem): the run's view of the node shows that item.
    void itemChanged(const QString &node);
    // An edit changed the document (not a selection or a viewport change), undo and redo
    // included.
    void edited();
    // An edit, an undo or a redo gave the document these frozen keys (10.4): it takes hold of them in the cache.
    void frozenKeysJoined(const QSet<QString> &keys);
    void undoChanged();
    void previewSizeChanged(const QString &node);
    void rowsMade(const QString &node);
    void zoomRequested(qreal factor);
    void fitRequested();
    void viewMoveRequested();

private:
    bool hasViewOutput(const QString &node, QLatin1String type) const; // one value of `type`, not a list
    // addNode() without noting the type for node search's "Recently used".
    QString placeNode(const QString &type, qreal x, qreal y);
    // The first input of a node whose widget is `widget` (mask_edit.cpp: the mask and paint windows).
    QString widgetInput(const QString &node, const QString &widget) const;
    // {input, over, path, editable} of that input, empty without one.
    QVariantMap fileWidgetState(const QString &node, const QString &widget) const;
    void toggleLayoutFlag(const QString &flag, const QString &text);
    // Starts moving these nodes: all but the pinned ones (#55), which are returned. A clone's drag (m_cloneOpen) moves all.
    QStringList startMoving(const QStringList &ids);
    friend class NodeList;
    friend class LinkList;
    friend class EditCommand;
    friend class WidgetEdit;
    friend class GroupEdit;
    friend class LinkJump;

    // The document with positions folded in, and the nodes in drawing order.
    struct Snapshot {
        fugue::Document document;
        QStringList order;
    };

    struct Port {
        QString name;
        QString label;
        QString description; // the manifest's help text, shown on hover (empty: none)
        bool output = false;
        std::optional<fugue::PortSpec> type; // none: unknown (a placeholder's port)
        fugue::PortKind kind = fugue::PortKind::Unknown;
        bool widget = false; // a value input: its row shows its widget when unlinked
        QString widgetType;  // its 6.2 widget, or "model" for a resource input (2.5)
        QString bypassFrom;  // an output: the one input a bypass passes to it (the manifest's bypass_from; empty: the default rule)
        QString role;        // "mask" on a mask port (6.1, 14.4): drawn as a hollow square
        QString over;        // widget `mask`: the image input it is painted over (6.1)
        bool required = false;
        QJsonValue defaultValue = QJsonValue::Undefined;
        std::optional<double> min, max;
        qreal y = 0;         // the port's center, from the node's top
        qreal rowTop = 0;    // its row
        qreal rowHeight = 0;
        // Sections (6.1, 5.4): an input starting a section has its header row above it, at
        // headerTop; an advanced input stays folded (no row) until the node's Advanced section
        // is open, unless it is linked.
        QString section;
        bool advanced = false;
        qreal headerTop = -1; // -1: no header above it
        QString header;       // the header's section name
        bool hidden = false;
        // Hidden because its `shown_when` does not hold (#429), not folded as Advanced: the value is kept,
        // a link ends the hiding, and the section header goes with the last row that applies.
        bool notUsed = false;
        // Compact (#476): an output and a socket-only input on one row (the board's card): this port's row is shared, the output
        // with the input at its left. Never set in Flat.
        bool sharesRow = false;
        // The empty last row of a repeating input (#714), its key alone: filling it adds the next row.
        bool grows = false;
        // An input of a row its `enabled` item turns off (#714): drawn faded, as the row does nothing.
        bool rowOff = false;
        // A list input with links, on an open node (12.6): its items, each a row in place of the label row (rowTop + k rows).
        // `addRow`: it can take another, so a dragged link shows the "+" row under the last item, over what is below (not laid out).
        // Empty otherwise: the port is one row.
        struct ItemRow {
            QString label;    // "Picture 1"
            QString source;   // "Load Image · cat.png", or a written item's value
            QString fromNode; // the node its link comes from, empty for a written item
            bool linked = false;
            // Its link gives a number of items only a run says (a list output, a Count above 1, a node a list maps): the row is
            // "Picture 2…" and the rows after it have no number ("Picture …"), since their place is not known.
            bool several = false;
            // Its link comes from Each item (2.7): every run gets one item of it, so it is not a numbered item of the list.
            bool eachItem = false;
        };
        std::vector<ItemRow> items;
        bool addRow = false;
    };
    // The center of item `k`'s row of a list input with items, from the node's top; and the "+" row's top.
    qreal itemY(const Port &port, int k) const { return port.rowTop + (k + 0.5) * m_rowHeight; }
    qreal addRowTop(const Port &port) const { return port.rowTop + qreal(port.items.size()) * m_rowHeight; }
    // Whether the port's item rows are drawn now: its wires end at them, and their sockets and rows are hit.
    bool showsItems(const Port &port) const { return m_itemRows && !port.items.empty() && !port.hidden; }
    // The items of a list input as rows (Port::items), from the node's value.
    void listItemsOf(Port &port, const fugue::Node &node, const fugue::InputSpec *spec) const;
    // Where the source of a list item comes from, in words: its node's title, and the file name a Load Image reads.
    QString itemSource(const fugue::PortRef &from) const;
    // Whether an output may give several items, a number only a run says: a list output, a Count above 1 or linked, or a node whose
    // input that takes one value is fed by such an output (it is mapped). `seen` ends a walk through a cycle.
    bool givesSeveral(const fugue::PortRef &from, QSet<QString> &seen) const;
    // The label of item `index` of a list input whose items give several where `several` says: numbered while every item before it
    // gives one ("Picture 2", "Picture 2…" for one that gives several), else unnumbered ("Picture …").
    QString numberedLabel(const fugue::InputSpec *spec, const Port &port, const std::vector<bool> &several, int index) const;
    // Stacking order of nodes that overlap: raised when a node is selected or moved, not saved.
    QHash<QString, int> m_stack;
    int m_stackTop = 0;
    void raise(const QString &node);
    int topRowAt(const QPointF &at) const;
    fugue::cardstack::Cards cardShapes() const;
    QHash<QString, QRectF> m_errorChips; // node -> (0, y, 0, height) of its error chip, as the window reports it

    struct NodeRow {
        QString id;
        QString title;
        bool missing = false;
        QPointF pos;
        qreal width = 0;
        bool sized = false; // the layout pins the width (a manual resize, layout.nodes.<id>.size)
        qreal pinnedHeight = 0; // the height the layout pins, 0: automatic (never below the content's)
        // The tallest content the pinned height has stood over since it was pinned or read: when
        // the content is shorter again and nothing can take the room, the room was only spare
        // and the node is its content's height (Appendix A). Not saved.
        qreal pinnedOver = 0;
        qreal height = 0;
        bool collapsed = false;
        qreal collapsedWidth = 0; // the header alone: fits the title (docs/canvas-look.md 9)
        // What the canvas shows and hit tests: the width, or the collapsed header's.
        qreal shownWidth() const { return collapsed ? collapsedWidth : width; }
        QString color;      // layout color
        bool pinned = false;
        bool advancedOpen = false; // layout: the Advanced section shown (layout.nodes.<id>.advanced)
        fugue::PictureOverride picture = fugue::PictureOverride::Default; // layout.nodes.<id>.picture (#263)
        QString category;          // the top level of the node type's category, empty for a group or a placeholder
        int groupSize = 0;         // a group instance: its definition's node count, shown on a row of its own
        QRectF thumbnail;   // where the run's thumbnail goes, empty without one
        QRectF strip;       // the thumbnail strip of a list result, under the thumbnail, empty without one
        QRectF action;      // the action row of a node the run ended at (Pause, Choose Images, #784), under the strip, empty otherwise
        std::vector<Port> inputs;
        std::vector<Port> outputs;
        // A group instance's exposed inputs as the group narrows them (compiler.h's
        // exposedInputSpec), what its widgets offer and check.
        std::map<QString, fugue::InputSpec> exposed;
        // The inputs of the type, or of the group's face: what `shown_when` is read from at layout.
        QList<fugue::InputSpec> specs;
        // Some input's condition asks what a linked source carries, so a change to another node can change this face.
        bool readsUpstream = false;
    };
    // The insertion index (0 to the item count) a world height falls on in a list input with items, and the line's height.
    std::pair<int, qreal> insertionAt(const NodeRow &row, const Port &port, qreal y) const;
    struct LinkRow {
        fugue::PortRef from;
        QString toNode;
        QString toInput;
        int item = -1;
        QString color;
        bool tagged = false; // layout.links[key].tag (4.5): drawn as a tag until it is selected
        bool drawn = true;   // the wire is drawn: not tagged, or tagged and shown (linkDrawnReal)
        QPointF a, b;
        QString path;
        std::vector<std::array<QPointF, 4>> curves; // the path's cubics
        QRectF bounds;
    };
    struct RunInfo {
        QString state;
        qreal progress = -1;
        qreal seconds = -1;
        QString error;
        QStringList warnings;
        QString thumbnail;
        qreal thumbnailAspect = 1;
        QSizeF thumbnailSize;
        QRectF thumbnailCrop;
        QString thumbnailInfo;
        QStringList footer; // the footer's words from the run and the check (CanvasRuns::footerView); a mode's word replaces them (footerOf)
        QString footerTip;
        QString thumbnailFile;
        QString thumbnailText;
        QString thumbnailId; // a Crop: the identity of the picture at its input (empty for a live frame)
        bool thumbnailDim = false;
        QString liveFrame;
        qreal liveAspect = 1;
        QString liveText;
        QString liveStage;
        QVariantMap compare;
        QVariantMap media;
        QVariantMap frameVideo; // NodeList::FrameVideo
        QString viewPhoto;    // a 3D view: the identity of the photo of the cloud it holds (empty with none), and which result it is
        int viewRun = 0;
        QVariantMap viewport; // a 3D view (spec 14.6): {points: the last cloud's file, overlay: the photo's picture url}
        QVariantMap values;
        QVariantMap texts; // output name -> the whole text of the last run (runTexts)
        QString textKey;   // the key in `texts` of the text the node's excerpt shows (a Preview's input), or empty
        QString notice;
        QString runsOn;
        QString errorDetail;
        QVariantMap errorPack;
        QVariantList items; // a list result's items (see NodeList::Items); two or more, else empty
        QVariantMap action; // see NodeList::Action; empty unless the run ended at this node
    };

    Snapshot snapshot() const;
    // The level `scope` of the whole workflow `root` (scopeDocument's form), or nothing when the
    // scope does not lead through group instances of it.
    static std::optional<fugue::Document> levelOf(const fugue::Document &root, const QStringList &scope);
    // The whole workflow with this level (of the current scope) put back into its definition;
    // the group's face is pruned of what the level no longer has.
    fugue::Document merged(const fugue::Document &level) const;
    // Shows a level: the rows and links made again from it (setDocument without the undo), at
    // `view` (else the level's saved view, else none).
    void loadLevel(const fugue::Document &level, const QVariantMap *view = nullptr);
    // An instance of `group` may go in the level shown: false when it would hold itself (5.2).
    bool canHoldGroup(const fugue::Document &document, const QString &group) const;
    // Makes the document this one: only nodes that differ are touched, and their links.
    // With selectAdded, nodes that come back are selected (undo of a delete, redo of a paste).
    void restore(const Snapshot &target, bool selectAdded);
    void relink(const QSet<QString> &nodes);
    void finishGestures();
    // Ends the open mouse gestures, each as its own step (beginEdit's rule).
    void endMouseGestures();
    void contentChanged();
    // frozenKeysJoined, when the step from `before` to `after` gave the document frozen keys it did not have.
    void tellFrozen(const fugue::Document &before, const fugue::Document &after);
    static std::unique_ptr<QUndoStack> makeUndoStack();
    void watchUndoStack();
    // Adds a copy's nodes with new ids, its top left at topLeft, as one edit; selects them.
    QStringList insertCopy(const fugue::Document &copy, QPointF topLeft, bool connected, const QString &text,
                           QHash<QString, QString> *idMap);
    fugue::Document copyOf(const QStringList &ids) const;
    QRectF boundsOf(const QStringList &ids) const;

    void rebuildLinks();
    // Takes out the rows of repeating inputs whose key has no value (#714): every edit does, in commit().
    void dropEmptyRows(fugue::Document &document) const;
    // The inputs of `node` that an exposed input of the group shown drives (5.4), in `level` (the shown level's document):
    // inside a group such an input takes what the instance gives it, so a repeating input's row whose key is one of them is
    // there though the inner node holds nothing for it. Empty at the top.
    QSet<QString> exposedOn(const fugue::Document &level, const QString &node) const;
    void layOut(NodeRow &row, const RunInfo *assumed = nullptr) const;
    // A node's footer: a bypassed or muted node's word, else what the run and the check said ({parts, tip}); no parts, no footer.
    QPair<QStringList, QString> footerOf(const QString &node) const;
    // What the footer adds to the node's height: 3u while it has one (the band takes the bottom padding too), else 0.
    qreal footerGrowth(const NodeRow &row) const;
    // layOut again and emit what changed (plus `roles`); the node's wires follow.
    // `resized`: the caller already changed the size state, so nothing before it to compare with.
    bool relayOut(int row, QList<int> roles = {}, bool resized = false);
    void refreshLinksOf(const QString &node);
    std::pair<qreal, qreal> pinnedSize(const QJsonObject &entry) const;
    void autoPlace(const QSet<QString> &unplaced);
    const QJsonObject &workflowLayout() const;
    NodeRow makeRow(const QString &id) const;
    // The input and output a node would take the link through; `placed` false for a face of a node not yet added.
    std::optional<std::pair<QString, QString>> splicePorts(const NodeRow &node, bool placed, const LinkRow &link) const;
    QVariantMap spliceInto(const NodeRow &node, bool placed) const;
    QPointF dropCorner(qreal x, qreal y) const;
    bool applySplice(const QString &node, const QVariantMap &splice);
    void portsFromType(NodeRow &row, const fugue::Node &node) const;
    void refreshPorts(const QString &nodeId); // after a link change: wired flags
    void refreshLinkEnds(int linkRow);
    void emitNodeChanged(int row, const QList<int> &roles);
    QVariantList portMaps(const NodeRow &row, bool outputs) const;
    QVariantMap portMap(const NodeRow &row, const Port &port) const;
    const Port *findPort(const QString &node, const QString &port, bool output) const;
    // The node's slot holds a text result the text window can show whole (textResultAt, resultPreview).
    bool textResultOpens(const QString &node) const;
    // The one place an item's state is decided.
    fugue::PanelItemStatus panelItemStatus(const fugue::PanelItem &item) const;
    // Applies `edit` to the panel `id` as one undo step named `text`; false, and nothing done, when there is no such panel or
    // `edit` returns false.
    bool commitPanel(const QString &id, const QString &text, const std::function<bool(fugue::Panel &)> &edit);
    // portType() over one walk of the links: `active` are the ports being resolved (a cycle ends there), `done` the ports resolved, so
    // a chain of Switches with both sides linked is walked once.
    struct Resolving {
        QSet<QString> active;
        QHash<QString, std::optional<fugue::PortSpec>> done;
    };
    std::optional<fugue::PortSpec> resolvedType(const QString &node, const QString &port, bool output, Resolving &walk) const;
    std::optional<fugue::PortSpec> resolvedType(const QString &node, const QString &port, bool output) const;
    QString portColor(const QString &node, const Port &port) const;
    // The spec of a node's input: its type's, or for a group instance the inner input an
    // exposed input leads to. None for a placeholder or an unknown name.
    const fugue::InputSpec *inputSpec(const QString &node, const QString &input) const;
    QString problem(const QString &fromNode, const QString &output, const QString &toNode, const QString &input,
                    bool useDrag, bool styled = false) const;
    QSet<QString> upstreamOf(const QString &node) const;
    QSet<QString> downstreamOf(const QString &node) const;
    bool isWired(const QString &node, const QString &port, bool output) const;
    QString displayValue(const fugue::InputValue &value, const Port &port, bool *isDefault) const;
    int rowOf(const QString &node) const { return m_rowOf.value(node, -1); }

    const fugue::Registry *m_registry;
    QString m_newSeed = QStringLiteral("random");
    QString m_newEmbed = QStringLiteral("full");
    fugue::Document m_document;
    NodeList *m_nodeList;
    LinkList *m_linkList;
    fugue::NodeSearch *m_search;
    WidgetEdit *m_widgets;
    GroupEdit *m_groups;
    AppBuilder *m_appBuilder;
    CanvasGesture *m_gesture;
    LinkJump *m_jumps;
    std::function<QString()> m_workflowFile;
    fugue::ImageInputs *m_images = nullptr;
    std::vector<NodeRow> m_rows;
    QHash<QString, int> m_rowOf;
    std::vector<LinkRow> m_links;
    void reindexLinks(); // m_linksOf from m_links
    QHash<QString, QList<int>> m_linksOf; // node id -> link rows touching it
    QSet<QString> m_selected;
    QString m_selectedNote;
    int m_noteLink = -1;
    bool m_keepNote = false;    // select() is being called by selectNote
    QString m_noteSession;      // the note whose text is being typed: its undo step is open
    bool m_noteWriting = false; // typeNote is writing: its own edit does not end the step
    std::function<void(const QUrl &)> m_openUrl;
    std::function<QString()> m_noteFolder;
    // A rendering kept for a note: what it answers, the picture files it looked at (it is made again when one changed) and the pixels its pictures hold.
    struct NoteRender {
        QVariantMap drawn;
        QList<fugue::PictureState> pictures;
        qint64 pixels = 0;
    };
    mutable QCache<QString, NoteRender> m_noteRenders{512}; // cost: 1 + one per 64 K characters of html, so a note full of pictures is not kept many times
    // The pixels the pictures of each note of this workflow hold as drawn (a note that renderNote was given an id for, and that is in the workflow):
    // all together they stay within noteImagePixelsPerDocument. One entry a note: the canvas's note and the text window's preview draw the same
    // pictures at the same size (and so take them from the same entry of the picture cache), whichever drew last.
    mutable QHash<QString, qint64> m_notePixels;
    // What the decoder may still read for this workflow's notes (fugue::noteImageSourcePixelsPerWorkflow when it was opened): a picture the cache
    // has costs none of it, a distinct picture past it is words.
    mutable qint64 m_notePictureSource = fugue::noteImageSourcePixelsPerWorkflow;
    mutable QCache<QString, QVariantList> m_noteLinkLists{64};
    QVariantList noteLinks(const QString &text) const;
    // A comment with no id, or one an earlier comment has, gets its own, so it can be selected, edited and deleted; written on the next save.
    static void ensureNoteIds(fugue::Document &document);
    void setSelectedNote(const QString &note);
    void checkNoteSelection(); // a note that is gone (an undo, another level) is not selected
    QVariantMap m_view;
    QSet<QString> m_keepExtension;
    bool updateKeptExtensions();
    int m_textSize = 12;
    qreal m_headerHeight = 28;  // 7u, rounded
    qreal m_rowHeight = 24;     // 6u
    qreal m_tallRowHeight = 64; // 16u: an unlinked multiline input
    qreal m_emptyTallRowHeight = 44; // 11u: one that is empty (the caption and a line)
    qreal m_padTop = 4;         // 1u
    qreal m_padBottom = 8;      // 2u
    qreal m_footerHeight = 20;  // the bottom padding and 3u
    qreal m_defaultWidth = 240; // 60u
    qreal m_thumbInset = 6;     // 1.5u: a picture's inset from the sides
    bool m_compact = false;     // the Compact node style (setNodeStyle)
    void applyMetrics();        // the face metrics above, from the text size and the node style
    QHash<QString, RunInfo> m_run;
    QHash<QString, QVariantMap> m_comparePeek; // the view before a peek, while Z is held
    QHash<QString, QVariantMap> m_compareView; // a Compare Images node's viewer state, never saved

    QVariantMap m_drag;
    QSet<QString> m_dragUnreachable; // nodes the dragged link would make a cycle with
    // A link picked up from a repeating input's key (6.1.2): the node and repeat it left, and the values of the row's other items
    // (a LoRA's strength and On), which go with the link when it is put down on an empty key of the same repeat of that node: the
    // row moves, not only its key. Put down anywhere else, the row is gone with its values, as when its link is taken away.
    struct DragRow {
        QString node;
        int repeat = -1;
        QList<std::pair<int, fugue::InputValue>> values; // by item index
    };
    DragRow m_dragRow;

    QStringList m_moving;
    QStringList m_pinnedMembers; // a Frame move's pinned nodes: they stay, and stay its members (#55)
    std::vector<QPointF> m_moveStart;
    bool m_moveOpen = false;  // a move holds an edit open
    bool m_cloneOpen = false; // an Alt+drag clone holds one more
    bool m_dragOpen = false;  // a link drag holds an edit open
    bool m_resizeOpen = false; // a resize holds one too
    bool m_gestureEditing = false; // a gesture makes its own edits (a link put down, a clone)
    QString m_resizeNode;
    bool m_resizeWest = false, m_resizeNorth = false; // the corner dragged
    QRectF m_resizeStart;     // its box when the resize began
    // A Frame's resize is a resize with no node: m_resizeFrame names the Frame, m_resizeStart is its rectangle at the start,
    // the four flags are the edges that move, and m_resizeLeast is the rectangle that every edge leaves inside it.
    QString m_resizeFrame;
    bool m_resizeEast = false, m_resizeSouth = false;
    QRectF m_resizeLeast;
    void resizeFrameBy(qreal dx, qreal dy);
    void endFrameResize();
    bool m_resizeWasSized = false;
    qreal m_resizeWasWidth = 0, m_resizeWasHeight = 0;

    // The whole workflow while a group is entered (its entered level is stale: m_document has
    // it); m_scope the instances entered, m_outerViews the view of each level left behind.
    // groupSet against another workflow `root`, with `stored` the inner node's own value; and every group-set input of the level shown
    // (as "node.input" -> its value), to see which rows a change of the instance's values reaches.
    std::optional<GroupSet> groupSetIn(const fugue::Document &root, const QString &node, const QString &input,
                                       const fugue::InputValue &stored) const;
    QHash<QString, QString> groupHeld(const fugue::Document &root) const;
    fugue::Document m_root;
    const fugue::Document &whole() const { return m_scope.isEmpty() ? m_document : m_root; } // its top level, without the positions of the level shown
    bool stepChangesApp(int index) const;
    qint64 stepTime(int index, const QString &node) const;
    QStringList m_scope;
    QHash<QString, int> m_itemChoice; // scope|node -> the item of a list result the card shows (session only)
    std::vector<QVariantMap> m_outerViews;
    QSortFilterProxyModel *m_lensNodes = nullptr;
    QStringList m_movingFrames; // Frames a move carries (beginFrameMove)
    QStringList m_movingNotes;  // notes a Frame move carries: the ones whose middle lay in the Frame at the press
    std::vector<QPointF> m_noteStart;
    QHash<QString, qreal> m_noteHeights; // as drawn, reported by the window (setNoteHeight)
    std::vector<QRectF> m_frameStart;
    QList<std::pair<QString, QPointF>> m_movingPanels; // the panels a move carries and where they started
    void movePanelsBy(qreal dx, qreal dy);
    // After beginMove: the Frames and panels past these counts move with it (a clone's).
    void carryAdded(qsizetype frameCount, qsizetype panelCount);

    std::unique_ptr<QUndoStack> m_undo;
    QHash<QString, QString> m_photoHashes; // "<path>|<size>|<time>" -> the file's hash (photoContents)
    QHash<QString, QString> m_cropSeen; // a Crop (of the top level) -> the picture a run showed it last, for one with no recorded source
    int m_editDepth = 0;
    Snapshot m_editBefore;
    // The Frames as an edit found them, to tell at its end what went into or out of one (canvas_frame_switch.cpp).
    struct FrameHeld {
        QRectF rect;
        QSet<QString> members;  // the nodes whose middle was in it
        QSet<QString> bypassed; // what its switch had taken
        bool off = false;
    };
    struct FramesBefore {
        QStringList scope;
        QHash<QString, FrameHeld> frames;
        QHash<QString, QPointF> nodes; // where each was
    };
    FramesBefore m_framesBefore;
    FramesBefore captureFrames() const;
    bool settleFrames(); // true when it changed the document
    std::optional<QRectF> frameRect(const QString &frame) const;
    QSet<QString> nodesMiddleIn(const QRectF &area) const;
    bool appendPanelItem(const QString &panel, int section, const fugue::PanelItem &item);
    bool m_switchesDue = false;
    void switchesDue();
    void warningPass();
    QSet<QString> heldBy(const QJsonObject &frame, const QRectF &rect) const;
    QString frameAround(const QSet<QString> &ids) const;
    QTimer m_warningTimer;
    QHash<QString, QString> m_warnings, m_warningsFound; // Frame -> the check's words
    QHash<QString, QString> m_warningMemo;               // the nodes switched off -> the words, while the graph is m_warningHash
    QString m_warningHash;
    QStringList m_warningQueue; // the Frames the pass under way has still to check
    fugue::Document m_warningDocument;
    std::optional<QPointF> m_pointer;
    bool m_linksHidden = false;
    bool m_showTagged = false;
    qreal m_tagFont = 11;
    QStringList m_selectedLinks; // the identities (linkIdentity) of the selected links
    mutable QList<TagRow> m_tagRows;
    TagList *m_tagList = new TagList(this);
    void refreshTags() const; // works the marks out when something changed since
    mutable QList<linktags::Mark> m_tagPlaced;
    mutable bool m_tagsDirty = true;
    bool m_tagsPending = false;
    mutable int m_tagTier = 0; // what the marks were last worked out for: a pan changes neither
    mutable qreal m_tagZoom = 1;
    void markTagsDirty(); // the marks are worked out again at the next ask, and the window told (once per pass of the event loop)
    void connectTags();
    bool linkDrawnReal(const LinkRow &link) const;
    void refreshLinkDrawn(); // each tagged row's `drawn`, told to the window for the rows that changed
    // What the marks measure: the font at a pixel size, the widths and the elisions of a title, kept while the application font holds.
    struct TagText {
        QFont base;
        QHash<int, QFontMetricsF> metrics;                 // by pixel size
        QHash<QString, qreal> widths;                      // "<px>\n<title>"
        QHash<QString, QString> elisions;                  // "<px>\n<room>\n<title>"
    };
    mutable TagText m_tagText;
    QString tagName(const linktags::Mark &mark) const;
    // layout.links' key of a link (4.5): "<node>.<input>", with "#<item>" for a list item.
    static QString linkKey(const LinkRow &link);
    // A link's identity: its source's output and its key. A new link into the same input is another link.
    static QString linkIdentity(const LinkRow &link);
    bool m_itemRows = true;
    QVariantMap m_itemFocus;
    fugue::PictureMode m_pictureMode = fugue::PictureMode::Smart;
};
