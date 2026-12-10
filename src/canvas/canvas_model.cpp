#include "canvas/canvas_model.h"
#include "canvas/card_stack.h"

#include <QRegularExpression>
#include "canvas/input_links.h"
#include "canvas/node_size.h"

#include "engine/compare_scale.h"
#include "engine/compiler.h"
#include "engine/followed_type.h"
#include "engine/group_library.h"
#include "engine/groups.h"
#include "engine/input_use.h"
#include "engine/model_name.h"
#include "engine/node_type.h"
#include "engine/panorama_view.h"
#include "engine/registry.h"
#include "nodes/picture_sizes.h"
#include "search/node_search.h"

#include <QFileInfo>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QLineF>
#include <QRandomGenerator>
#include <QScopedValueRollback>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

using namespace fugue;
using namespace canvas_detail;

namespace {

// The height under a Video Frame face's picture, in units: VideoFrameView.qml's two 7u bars and the 1u gap above them.
constexpr qreal kFrameControlsUnits = 15;
constexpr qreal columnGap = 80;
constexpr qreal stackGap = 40;

QString number(qreal value) { return QString::number(value, 'f', 1); }

// A wire's cubic from p to q with horizontal tangents (docs/canvas-look.md 8.1): half the run
// apart, between 6u and 40u; a backward link loops out and back, 12u plus a quarter of the run.
std::array<QPointF, 4> cubic(const QPointF &p, const QPointF &q, qreal u) {
    const qreal run = q.x() - p.x();
    const qreal dx = run >= 6 * u ? std::clamp(run * 0.5, 6 * u, 40 * u) : 12 * u + std::min(std::abs(run), 100 * u) * 0.25;
    return {p, QPointF(p.x() + dx, p.y()), QPointF(q.x() - dx, q.y()), q};
}

QPointF at(const std::array<QPointF, 4> &c, qreal t) {
    const qreal s = 1 - t;
    return s * s * s * c[0] + 3 * s * s * t * c[1] + 3 * s * t * t * c[2] + t * t * t * c[3];
}

qreal distanceToSegment(const QPointF &p, const QPointF &a, const QPointF &b) {
    const QPointF ab = b - a;
    const qreal length = QPointF::dotProduct(ab, ab);
    const qreal t = length > 0 ? std::clamp(QPointF::dotProduct(p - a, ab) / length, 0.0, 1.0) : 0.0;
    return QLineF(p, a + t * ab).length();
}

} // namespace

// --- the list models ---------------------------------------------------------

NodeList::NodeList(CanvasModel *canvas) : QAbstractListModel(canvas), m_canvas(canvas) {}

int NodeList::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(m_canvas->m_rows.size());
}

QString NodeList::idAt(int row) const {
    return row >= 0 && row < int(m_canvas->m_rows.size()) ? m_canvas->m_rows[size_t(row)].id : QString();
}

QVariant NodeList::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= int(m_canvas->m_rows.size()))
        return {};
    const auto &row = m_canvas->m_rows[size_t(index.row())];
    switch (role) {
    case NodeId: return row.id;
    case TypeId: return m_canvas->m_document.graph.nodes.value(row.id).type;
    case Title: return row.title;
    case Missing: return row.missing;
    case X: return row.pos.x();
    case Y: return row.pos.y();
    case Width: return row.shownWidth();
    case Height: return row.height;
    case Collapsed: return row.collapsed;
    case Mode: return nodeModeName(m_canvas->m_document.graph.nodes.value(row.id).mode);
    case Selected: return m_canvas->m_selected.contains(row.id);
    case Inputs: return m_canvas->portMaps(row, false);
    case Outputs: return m_canvas->portMaps(row, true);
    case Color: return row.color;
    case Pinned: return row.pinned;
    case ThumbnailRect: return row.thumbnail;
    case StripRect: return row.strip;
    case ActionRect: return row.action;
    case Item: return m_canvas->item(row.id);
    case UpdateAvailable: return m_canvas->updateAvailable(row.id);
    case Category: return row.category;
    case GroupSize: return row.groupSize;
    case NewerMajor: return m_canvas->newerMajor(row.id);
    case Stack: return m_canvas->m_stack.value(row.id, 0);
    case NodePin: return m_canvas->m_document.graph.nodes.value(row.id).provider;
    case RunCapabilities: {
        QStringList all;
        for (const QStringList &each : m_canvas->needsOf(row.id))
            for (const QString &capability : each)
                if (!all.contains(capability))
                    all << capability;
        return all;
    }
    default: break;
    }
    const CanvasModel::RunInfo run = m_canvas->m_run.value(row.id);
    switch (role) {
    case RunState: return run.state;
    case Progress: return run.progress;
    case Seconds: return run.seconds;
    case Error: return run.error;
    case Warnings: return run.warnings;
    case Thumbnail: return run.thumbnail;
    case ThumbnailInfo: return run.thumbnailInfo;
    case Footer: return m_canvas->footerOf(row.id).first;
    case FooterTip: return m_canvas->footerOf(row.id).second;
    case ThumbnailFile: return run.thumbnailFile;
    case ThumbnailText: return run.thumbnailText;
    case ThumbnailDim: return run.thumbnailDim;
    case ThumbnailCrop: return run.thumbnailCrop;
    case LiveFrame: return run.liveFrame;
    case LiveAspect: return run.liveAspect;
    case LiveText: return run.liveText;
    case LiveStage: return run.liveStage;
    case Compare: return run.compare;
    case Media: return run.media;
    case FrameVideo: return run.frameVideo;
    case Viewport: return run.viewport;
    case CompareView: return m_canvas->isCompare(row.id) ? QVariant(m_canvas->compareView(row.id)) : QVariant(QVariantMap());
    case Notice: return run.notice;
    case RunsOn: return run.runsOn;
    case ErrorDetail: return run.errorDetail;
    case ErrorPack: return run.errorPack;
    case Items: return run.items;
    case Action: return run.action;
    default: return {};
    }
}

QHash<int, QByteArray> NodeList::roleNames() const {
    return {{NodeId, "nodeId"}, {TypeId, "typeId"},   {Title, "title"},       {Missing, "missing"},
            {X, "posX"},        {Y, "posY"},          {Width, "nodeWidth"},   {Height, "nodeHeight"},
            {Collapsed, "collapsed"}, {Mode, "mode"}, {Selected, "selected"}, {Inputs, "inputs"}, {Outputs, "outputs"},
            {Color, "color"}, {Pinned, "pinned"}, {RunState, "runState"}, {Progress, "progress"},
            {Seconds, "seconds"}, {Error, "error"}, {Warnings, "warnings"}, {Thumbnail, "thumbnail"},
            {ThumbnailInfo, "thumbnailInfo"}, {Footer, "footer"}, {FooterTip, "footerTip"}, {ThumbnailFile, "thumbnailFile"}, {ThumbnailRect, "thumbnailRect"}, {ThumbnailText, "thumbnailText"}, {ThumbnailDim, "thumbnailDim"}, {ThumbnailCrop, "thumbnailCrop"}, {LiveFrame, "liveFrame"}, {LiveAspect, "liveAspect"}, {LiveText, "liveText"}, {LiveStage, "liveStage"},
            {Compare, "compare"}, {CompareView, "compareView"}, {Media, "media"}, {FrameVideo, "frameVideo"}, {Viewport, "viewport"},
            {Notice, "notice"}, {UpdateAvailable, "updateAvailable"}, {Category, "category"}, {GroupSize, "groupSize"}, {NewerMajor, "newerMajor"}, {Stack, "stack"},
            {ErrorDetail, "errorDetail"}, {ErrorPack, "errorPack"}, {RunsOn, "runsOn"},
            {NodePin, "nodePin"}, {RunCapabilities, "runCapabilities"},
            {Items, "items"}, {Item, "item"}, {StripRect, "stripRect"}, {ActionRect, "actionRect"}, {Action, "action"}};
}

LinkList::LinkList(CanvasModel *canvas) : QAbstractListModel(canvas), m_canvas(canvas) {}

int LinkList::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(m_canvas->m_links.size());
}

QVariant LinkList::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= int(m_canvas->m_links.size()))
        return {};
    const auto &link = m_canvas->m_links[size_t(index.row())];
    switch (role) {
    case FromNode: return link.from.node;
    case FromPort: return link.from.port;
    case ToNode: return link.toNode;
    case ToPort: return link.toInput;
    case Item: return link.item;
    case Color: return link.color;
    case X1: return link.a.x();
    case Y1: return link.a.y();
    case X2: return link.b.x();
    case Y2: return link.b.y();
    case Path: return link.path;
    case Tagged: return link.tagged;
    case Drawn: return link.drawn;
    case Muted: {
        const auto from = m_canvas->m_document.graph.nodes.constFind(link.from.node);
        return from != m_canvas->m_document.graph.nodes.constEnd() && from->mode == NodeMode::Mute;
    }
    default: return {};
    }
}

QHash<int, QByteArray> LinkList::roleNames() const {
    return {{FromNode, "fromNode"}, {FromPort, "fromPort"}, {ToNode, "toNode"}, {ToPort, "toPort"},
            {Item, "item"},         {Color, "color"},       {X1, "x1"},         {Y1, "y1"},
            {X2, "x2"},             {Y2, "y2"},             {Path, "path"},     {Muted, "muted"},
            {Tagged, "tagged"},     {Drawn, "drawn"}};
}

// --- the canvas model --------------------------------------------------------

CanvasModel::CanvasModel(const Registry *registry, QObject *parent)
    : QObject(parent), m_registry(registry), m_nodeList(new NodeList(this)), m_linkList(new LinkList(this)),
      m_search(new NodeSearch(registry, this, this)), m_widgets(new WidgetEdit(registry, this, this)),
      m_groups(new GroupEdit(registry, this, this)), m_appBuilder(new AppBuilder(registry, this, this)), m_gesture(new CanvasGesture(this, this)),
      m_jumps(new LinkJump(this, this)), m_undo(makeUndoStack()) {
    watchUndoStack();
    connectTags();
    m_warningTimer.setSingleShot(true);
    connect(&m_warningTimer, &QTimer::timeout, this, &CanvasModel::warningPass);
    connect(this, &CanvasModel::documentReset, this, [this] {
        m_warnings.clear(); // another document or level, and new node types: ids and answers are others
        m_warningHash.clear();
        m_warningMemo.clear();
    });
    connect(this, &CanvasModel::framesChanged, this, &CanvasModel::switchesDue);
    connect(this, &CanvasModel::undoChanged, this, &CanvasModel::switchesDue);
    connect(this, &CanvasModel::documentReset, this, &CanvasModel::switchesDue);
    connect(this, &CanvasModel::scopeChanged, this, &CanvasModel::inheritedPinChanged);
    m_lensNodes = new QSortFilterProxyModel(this);
    m_lensNodes->setSourceModel(m_nodeList);
    m_lensNodes->setFilterRole(NodeList::NodeId);
    setLensNode({});
}

void CanvasModel::setLensNode(const QString &node) {
    // An exact id, or nothing at all (no id holds a newline).
    const QString pattern = node.isEmpty() ? QStringLiteral("\n")
                                           : QRegularExpression::anchoredPattern(QRegularExpression::escape(node));
    m_lensNodes->setFilterRegularExpression(QRegularExpression(pattern));
}

// The undo stack clears itself as it goes, after members its signals would reach (the switches' timer) are gone.
CanvasModel::~CanvasModel() {
    if (m_undo)
        m_undo->disconnect(this);
}

QString CanvasModel::colorKey(const std::optional<PortSpec> &type, PortKind kind) {
    if (!type)
        return QStringLiteral("unknown");
    if (type->type.isAny())
        return QStringLiteral("any");
    return kind == PortKind::Builtin ? type->type.id : QStringLiteral("declared");
}

QString CanvasModel::shape(const std::optional<PortSpec> &type, PortKind kind) {
    if (!type)
        return QStringLiteral("circle");
    if (type->type.isAny())
        return QStringLiteral("ring");
    if (kind != PortKind::Builtin)
        return QStringLiteral("diamond");
    static const QSet<QString> media{"image", "video", "audio"};
    return media.contains(type->type.id) ? QStringLiteral("square") : QStringLiteral("circle");
}

void CanvasModel::setDocument(const Document &document) {
    const bool wasInGroup = !m_scope.isEmpty();
    m_scope.clear();
    m_outerViews.clear();
    m_root = Document();
    m_undo->clear();
    m_cropSeen.clear();   // and the pictures its Crops saw: another document's node may have the same id
    m_itemChoice.clear(); // the items chosen belong to the results of the document left
    emit documentReplaced();
    m_noteSession.clear();
    m_notePictureSource = noteImageSourcePixelsPerWorkflow; // a workflow opened has its whole decoding budget
    loadLevel(document);
    if (wasInGroup)
        emit scopeChanged();
}

void CanvasModel::loadLevel(const Document &document, const QVariantMap *view) {
    m_nodeList->beginResetModel();
    m_linkList->beginResetModel();
    m_document = document;
    ensureNoteIds(m_document);
    m_noteRenders.clear(); // the pictures a note names may have changed since it was drawn
    m_notePixels.clear();
    updateKeptExtensions();
    // The run state is the level left's: an inner node's id may be an outer one's (the runs give the new level's at documentReset).
    m_run.clear();
    m_rows.clear();
    m_errorChips.clear(); // ids repeat across workflows and groups: a chip of the old card is no hit area of a new one
    m_rowOf.clear();
    m_selected.clear();
    m_drag.clear();
    m_dragUnreachable.clear();
    m_moving.clear();
    m_moveStart.clear();
    m_moveOpen = m_cloneOpen = m_dragOpen = m_resizeOpen = false;
    m_resizeFrame.clear();
    m_movingFrames.clear();
    m_frameStart.clear();
    m_movingPanels.clear();
    m_editDepth = 0;

    const QJsonObject layoutNodes = m_document.layout.value("nodes").toObject();
    QSet<QString> unplaced;
    for (auto it = m_document.graph.nodes.cbegin(); it != m_document.graph.nodes.cend(); ++it) {
        NodeRow row = makeRow(it.key());
        if (const auto pos = point(layoutNodes.value(it.key()).toObject().value("pos")))
            row.pos = *pos;
        else
            unplaced.insert(it.key());
        m_rowOf.insert(row.id, int(m_rows.size()));
        m_rows.push_back(std::move(row));
    }
    if (!unplaced.isEmpty())
        autoPlace(unplaced);

    m_view.clear();
    if (view) {
        m_view = *view;
    } else {
        const QJsonObject saved = m_document.layout.value("view").toObject();
        if (const auto center = point(saved.value("center")); center && saved.value("zoom").toDouble() > 0)
            m_view = {{"center", QVariantList{center->x(), center->y()}}, {"zoom", saved.value("zoom").toDouble()}};
    }

    m_links.clear();
    rebuildLinks();
    m_nodeList->endResetModel();
    m_linkList->endResetModel();
    clearLinkSelection(); // another document or level: its links are others
    emit framesChanged();
    emit panelsChanged();
    emit reroutesChanged();
    emit linkDragChanged();
    emit selectionChanged();
    clearItemFocus(); // another document or level: its rows are others
    checkNoteSelection();
    emit documentReset();
}

Document CanvasModel::document() const {
    return m_scope.isEmpty() ? scopeDocument() : merged(scopeDocument());
}

Document CanvasModel::scopeDocument() const {
    Document document = m_document;
    QJsonObject layout = document.layout;
    QJsonObject nodes = layout.value("nodes").toObject();
    for (const NodeRow &row : m_rows) {
        QJsonObject entry = nodes.value(row.id).toObject();
        entry.insert("pos", QJsonArray{qRound64(row.pos.x()), qRound64(row.pos.y())});
        // A pinned size is [width, height], 0 for the part left automatic (4.5).
        if (row.sized || row.pinnedHeight > 0) {
            entry.insert("size", QJsonArray{qRound64(row.sized ? row.width : 0), qRound64(row.pinnedHeight)});
        } else {
            const QJsonArray was = entry.value("size").toArray();
            if (was.at(0).toDouble() > 0 || was.at(1).toDouble() > 0)
                entry.remove("size"); // auto again
        }
        nodes.insert(row.id, entry);
    }
    // Entries of nodes that are gone would only confuse a reader.
    for (const QString &id : nodes.keys())
        if (!m_rowOf.contains(id))
            nodes.remove(id);
    if (!nodes.isEmpty())
        layout.insert("nodes", nodes);
    if (!m_view.isEmpty()) {
        const QVariantList center = m_view.value("center").toList();
        layout.insert("view", QJsonObject{{"center", QJsonArray{qRound64(center.value(0).toDouble()),
                                                                 qRound64(center.value(1).toDouble())}},
                                          {"zoom", std::round(m_view.value("zoom").toDouble() * 1000) / 1000}});
    }
    document.layout = layout;
    return document;
}

QVariantList CanvasModel::frames() const {
    QVariantList frames;
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const QJsonObject frame = value.toObject();
        const QJsonArray rect = frame.value("rect").toArray();
        if (rect.size() != 4)
            continue;
        frames.append(QVariantMap{{"id", frame.value("id").toString()},
                                  {"title", frame.value("title").toString()},
                                  {"color", frame.value("color").toString()},
                                  {"x", rect[0].toDouble()},
                                  {"y", rect[1].toDouble()},
                                  {"width", rect[2].toDouble()},
                                  {"height", rect[3].toDouble()}});
    }
    return frames;
}

QVariantList CanvasModel::comments() const {
    QVariantList comments;
    for (const QJsonValue &value : m_document.layout.value("comments").toArray()) {
        const QJsonObject comment = value.toObject();
        const auto pos = point(comment.value("pos"));
        if (!pos)
            continue;
        const qreal width = comment.value("size").toArray().at(0).toDouble();
        comments.append(QVariantMap{{"id", comment.value("id").toString()},
                                    {"text", comment.value("text").toString()},
                                    {"x", pos->x()},
                                    {"y", pos->y()},
                                    {"width", width > 0 ? width : 58 * unit()}});
    }
    return comments;
}

QVariantList CanvasModel::reroutes() const {
    QVariantList points;
    for (const LinkRow &link : m_links)
        for (size_t i = link.drawn ? 1 : link.curves.size(); i < link.curves.size(); ++i) // a tagged link drawn as a stub has no dots
            points.append(QVariantMap{{"x", link.curves[i][0].x()}, {"y", link.curves[i][0].y()}, {"color", link.color}});
    return points;
}

QVariantMap CanvasModel::view() const { return m_view; }

void CanvasModel::setView(qreal centerX, qreal centerY, qreal zoom) {
    m_view = {{"center", QVariantList{centerX, centerY}}, {"zoom", zoom}};
}

void CanvasModel::moveView(qreal centerX, qreal centerY, qreal zoom) {
    setView(centerX, centerY, zoom);
    emit viewMoveRequested();
}

namespace {
void addModelNames(const Nodes &nodes, QStringList &names) {
    for (auto it = nodes.cbegin(); it != nodes.cend(); ++it)
        for (auto in = it->inputs.cbegin(); in != it->inputs.cend(); ++in) {
            if (in->kind() == InputValue::Kind::Resource)
                names << in->handle().value(QStringLiteral("name")).toString();
            else if (in->kind() == InputValue::Kind::List)
                for (const InputValue &item : in->items())
                    if (item.kind() == InputValue::Kind::Resource)
                        names << item.handle().value(QStringLiteral("name")).toString();
        }
}
} // namespace

// The model names this document uses that another used name matches but for the extension (#840): they keep it on the node field,
// so X.gguf and X.safetensors read apart. A function of the document only (this level, the whole graph above it, every group
// definition), never of the disk; the same name with two hashes is not this rule's concern. True when the set changed.
bool CanvasModel::updateKeptExtensions() {
    QStringList names;
    for (const Document *doc : {&m_document, &m_root}) {
        addModelNames(doc->graph.nodes, names);
        for (auto it = doc->groups.cbegin(); it != doc->groups.cend(); ++it)
            addModelNames(it->nodes, names);
    }
    names.removeDuplicates();
    const QSet<QString> keep = modelNamesKeepingExtension(names);
    if (keep == m_keepExtension)
        return false;
    m_keepExtension = keep;
    return true;
}

void CanvasModel::setTextSize(int size) {
    if (size <= 0 || size == m_textSize)
        return;
    m_nodeList->beginResetModel();
    m_linkList->beginResetModel();
    m_textSize = size;
    applyMetrics();
    for (NodeRow &row : m_rows)
        layOut(row);
    for (int i = 0; i < int(m_links.size()); ++i)
        refreshLinkEnds(i);
    m_nodeList->endResetModel();
    m_linkList->endResetModel();
    emit metricsChanged();
}

// The face metrics (docs/canvas-look.md 4 and 20.14). Flat: 7u header, 6u rows, 60u wide. Compact: the same header, 6.5u rows,
// 56u wide (224 px) and a picture inset of 2.5u (the board's 10px padding), so the card is a little denser across and airier down.
// They are the layout's only inputs from the style, so the stored sizes in the file mean the same in both.
void CanvasModel::applyMetrics() {
    const qreal u = m_textSize / 3.0;
    m_headerHeight = qRound(7 * u);
    m_rowHeight = qRound((m_compact ? 6.5 : 6) * u);
    m_tallRowHeight = qRound(16 * u);
    m_emptyTallRowHeight = qRound(11 * u);
    m_padTop = qRound((m_compact ? 0.5 : 1) * u);
    m_padBottom = qRound((m_compact ? 1.5 : 2) * u);
    // The footer takes the body's bottom padding and 3u more (#758): a node grows by 12 px, which the shipped templates' gaps hold.
    m_footerHeight = m_padBottom + qRound(3 * u);
    m_defaultWidth = qRound((m_compact ? 56 : 60) * u);
    m_thumbInset = qRound((m_compact ? 2.5 : 1.5) * u);
}

void CanvasModel::setNodeStyle(const QString &style) {
    const bool compact = style == QLatin1String("compact");
    if (compact == m_compact)
        return;
    m_nodeList->beginResetModel();
    m_linkList->beginResetModel();
    m_compact = compact;
    applyMetrics();
    for (NodeRow &row : m_rows)
        layOut(row);
    for (int i = 0; i < int(m_links.size()); ++i)
        refreshLinkEnds(i);
    m_nodeList->endResetModel();
    m_linkList->endResetModel();
    emit metricsChanged();
}

// --- a node's face -----------------------------------------------------------

CanvasModel::NodeRow CanvasModel::makeRow(const QString &id) const {
    const Node node = m_document.graph.nodes.value(id);
    NodeRow row;
    row.id = id;
    const QJsonObject layout = m_document.layout.value("nodes").toObject().value(id).toObject();
    portsFromType(row, node);
    for (const InputSpec &spec : row.specs)
        for (const ShownClause &clause : spec.shownWhen.clauses)
            row.readsUpstream = row.readsUpstream || clause.kind == ShownClause::Kind::Carries;

    // Inputs the document sets but the face lacks (an older or newer minor version, or a
    // placeholder), and outputs other nodes link from: kept as ports of unknown type, so
    // every link has its ends and nothing in the file is hidden. Such an input shows its
    // value read-only: with no spec there is nothing to check a typed value against.
    const NodeType *installed = m_registry && !row.missing ? m_registry->nodeTypeFor(node.type, node.version.major) : nullptr;
    for (auto it = node.inputs.cbegin(); it != node.inputs.cend(); ++it) {
        // The value of a row that is not there (a file written by hand): not used, and not shown unless it is a link.
        if (installed && installed->rowInput(it.key()) && linksIn(it.value()).isEmpty())
            continue;
        if (std::none_of(row.inputs.begin(), row.inputs.end(), [&](const Port &p) { return p.name == it.key(); })) {
            Port port;
            port.name = port.label = it.key();
            port.widget = linksIn(it.value()).isEmpty();
            row.inputs.push_back(port);
        }
    }
    QStringList linkedOutputs;
    for (const Node &other : m_document.graph.nodes)
        for (const InputValue &value : other.inputs)
            for (const auto &[from, item] : linksIn(value))
                if (from.node == id && !linkedOutputs.contains(from.port))
                    linkedOutputs << from.port;
    linkedOutputs.sort();
    for (const QString &name : linkedOutputs) {
        if (std::none_of(row.outputs.begin(), row.outputs.end(), [&](const Port &p) { return p.name == name; })) {
            Port port;
            port.name = port.label = name;
            port.output = true;
            row.outputs.push_back(port);
        }
    }

    const QString title = layout.value("title").toString();
    if (!title.isEmpty())
        row.title = title;
    const QJsonArray size = layout.value("size").toArray();
    row.sized = size.size() == 2 && size[0].toDouble() > 0;
    row.pinnedHeight = size.size() == 2 ? std::max(0.0, size[1].toDouble()) : 0;
    row.width = row.sized ? size[0].toDouble() : m_defaultWidth;
    row.collapsed = layout.value("collapsed").toBool();
    row.color = layout.value("color").toString();
    row.pinned = layout.value("pinned").toBool();
    row.advancedOpen = layout.value("advanced").toBool();
    row.picture = pictureOverrideFromName(layout.value("picture").toString());
    layOut(row);
    return row;
}

void CanvasModel::portsFromType(NodeRow &row, const Node &node) const {
    auto fromInput = [this](const InputSpec &spec, const QString &name, const QString &label) {
        Port port;
        port.name = name;
        port.label = label.isEmpty() ? (spec.label.isEmpty() ? spec.name : spec.label) : label;
        port.description = spec.description;
        port.type = spec.type;
        port.kind = m_registry ? m_registry->portKind(spec.type.type) : PortKind::Unknown;
        // A resource input is a value row too: unwired, it shows the model picker (2.5). A list
        // keeps its row but has no widget to edit it with (its value shows as "[n]").
        if (!spec.type.list)
            port.widgetType = port.kind == PortKind::Resource ? QStringLiteral("model") : spec.widget();
        port.widget = !port.widgetType.isEmpty() || (spec.type.list && !spec.widget().isEmpty());
        port.role = spec.role;
        port.over = spec.over;
        port.required = spec.required();
        port.section = spec.section;
        port.advanced = spec.advanced || spec.section == QLatin1String(kAdvancedSection);
        port.defaultValue = spec.defaultValue;
        port.min = spec.min;
        port.max = spec.max;
        return port;
    };
    auto fromOutput = [this](const OutputSpec &spec, const QString &name) {
        Port port;
        port.name = name;
        port.label = spec.label.isEmpty() ? spec.name : spec.label;
        port.output = true;
        port.description = spec.description;
        port.type = spec.type;
        port.role = spec.role;
        port.bypassFrom = spec.bypassFrom;
        port.kind = m_registry ? m_registry->portKind(spec.type.type) : PortKind::Unknown;
        return port;
    };

    if (m_document.group(node.type)) {
        // The face of a group instance (engine/groups.h): its exposed inputs and outputs, typed
        // by the inner ports they lead to through every level, in its order and sections. An
        // exposed port that does not resolve keeps its row, untyped.
        static const Registry none;
        const NodeType face = groupFace(m_document, m_registry ? *m_registry : none, node.type);
        const GroupDefinition *group = m_document.group(node.type);
        row.title = face.name;
        row.groupSize = int(group->nodes.size());
        row.specs = face.inputs;
        for (const GroupInput &exposed : group->inputs) {
            if (const InputSpec *spec = face.input(exposed.name)) {
                row.exposed.insert_or_assign(exposed.name, *spec);
                row.inputs.push_back(fromInput(*spec, exposed.name, spec->label));
            } else {
                Port port;
                port.name = port.label = exposed.name;
                port.section = exposed.section;
                port.advanced = exposed.section == QLatin1String(kAdvancedSection);
                row.inputs.push_back(port);
            }
        }
        for (const GroupOutput &exposed : group->outputs) {
            if (const OutputSpec *spec = face.output(exposed.name)) {
                row.outputs.push_back(fromOutput(*spec, exposed.name));
            } else {
                Port port;
                port.name = port.label = exposed.name;
                port.output = true;
                row.outputs.push_back(port);
            }
        }
        return;
    }
    if (const NodeType *type = m_registry ? m_registry->nodeTypeFor(node.type, node.version.major) : nullptr) {
        row.title = type->name;
        row.category = type->category.section(QLatin1Char('/'), 0, 0);
        row.specs = type->inputs;
        // A repeating input (6.1, #714): its rows that are there, then one empty row, of its key alone: filling it makes
        // the next one. Rows are listed by number and keep their gaps.
        // Inside a group a key the group's face drives is there too (its value or link is on the instance), as the compiler
        // and dropEmptyRows see it.
        const QSet<QString> exposed = exposedOn(m_document, row.id);
        const auto has = [&node, &exposed](const QString &name) { return !node.inputs.value(name).isEmpty() || exposed.contains(name); };
        QHash<int, QString> nextKey; // by repeat
        for (int r = 0; r < type->repeats.size(); ++r) {
            const QList<int> rows = type->rowsOf(r, has);
            const int next = rows.isEmpty() ? 1 : rows.last() + 1;
            if (next <= type->repeats.at(r).max)
                nextKey.insert(r, NodeType::rowInputName(type->repeats.at(r).items.first().name, next));
        }
        const auto shown = [&](const QString &name) { return has(name) || nextKey.values().contains(name); };
        for (const InputSpec *spec : type->inputsWhere(shown)) {
            const std::optional<RowInput> at = type->rowInput(spec->name);
            const bool empty = at && nextKey.value(at->repeat) == NodeType::rowInputName(type->repeats.at(at->repeat).items.first().name, at->row);
            if (empty && at->item > 0)
                continue; // the empty row shows its key only
            QString label;
            if (empty) { // "Add LoRA"
                const InputSpec &key = type->repeats.at(at->repeat).items.first();
                label = tr("Add %1").arg(key.label.isEmpty() ? key.name : key.label);
            }
            Port port = fromInput(*spec, spec->name, label);
            port.grows = empty;
            if (at && !empty && type->repeats.at(at->repeat).items.at(at->item).name != QLatin1String("enabled")) {
                const InputValue enabled = node.inputs.value(NodeType::rowInputName(QStringLiteral("enabled"), at->row));
                port.rowOff = enabled.kind() == InputValue::Kind::Literal && enabled.literal() == QJsonValue(false);
            }
            row.inputs.push_back(port);
        }
        for (const OutputSpec &spec : type->outputs)
            row.outputs.push_back(fromOutput(spec, spec.name));
        return;
    }
    // Not installed: a placeholder keeping what the document has (3.6).
    row.title = node.type;
    row.missing = true;
}

// Outputs first, then inputs in their order, one row each, as in Blender (docs/canvas-look.md
// 4.3): nothing shares a row, so a widget can span the node. An unlinked multiline input is a
// tall row, taller for the lines its text wraps to (up to 40u); its port stays level with a
// normal row's middle. The run's thumbnail goes under. Auto-size (#49): the height follows the
// content; a pinned height gives what the content does not need to the thumbnail, else to the
// last multiline input. The width never follows the content (the owner, 2026-12-04): a width the
// layout does not pin is the default, and what is too long for it is cut on the face.
// `assumed` lays the node out as if that run had happened (reservedRect), else with the run it has.
void CanvasModel::layOut(NodeRow &row, const RunInfo *assumed) const {
    row.thumbnail = {};
    row.strip = {};
    row.action = {};
    const Node node = m_document.graph.nodes.value(row.id);
    // A list input's items, each a row of its own on an open node (12.6).
    for (Port &port : row.inputs) {
        const auto spec = std::find_if(row.specs.cbegin(), row.specs.cend(), [&](const InputSpec &s) { return s.name == port.name; });
        if (row.collapsed) {
            port.items.clear();
            port.addRow = false;
        } else {
            listItemsOf(port, node, spec == row.specs.cend() ? nullptr : &*spec);
        }
    }
    row.width = row.sized ? std::clamp(row.width, minWidth(), maxWidth()) : m_defaultWidth;
    if (row.collapsed) {
        // The title plus room for the kind mark, the meta and the padding, at most 60u and
        // never wider than the node open (docs/canvas-look.md 9).
        const qreal u = m_textSize / 3.0;
        QFont font = qGuiApp ? QGuiApplication::font() : QFont();
        font.setPixelSize(m_textSize);
        font.setWeight(QFont::DemiBold);
        const qreal title = QFontMetricsF(font).horizontalAdvance(row.title);
        row.collapsedWidth = std::ceil(std::min({title + 24 * u, 60 * u, row.width}));
        for (Port &port : row.inputs)
            port.y = port.rowTop = m_headerHeight / 2;
        for (Port &port : row.outputs)
            port.y = port.rowTop = m_headerHeight / 2;
        row.height = m_headerHeight;
        return;
    }
    // The order rows are laid out in: each section's rows together, so a section has one header: the rows with no
    // section first, then the named sections in the order they first appear, Advanced last; the manifest's order
    // within each. A manifest may list a plain input between advanced ones (the Sampler's denoise after flow_shift,
    // denoise_mode after it), which gave two "Advanced" headers. row.inputs keeps the manifest's order: bypass and
    // other rules read it (a bypassed node passes its first input it may, bypassPassesOn).
    std::vector<Port *> laidOut;
    {
        const auto sectionOf = [](const Port &port) {
            return port.advanced && port.section.isEmpty() ? QString::fromLatin1(kAdvancedSection) : port.section;
        };
        QStringList seen;
        for (Port &port : row.inputs) {
            laidOut.push_back(&port);
            if (const QString section = sectionOf(port); !section.isEmpty() && !seen.contains(section))
                seen.append(section);
        }
        const auto rank = [&](const Port *port) {
            const QString section = sectionOf(*port);
            if (section.isEmpty())
                return -1;
            return section == QLatin1String(kAdvancedSection) ? int(seen.size()) : int(seen.indexOf(section));
        };
        std::stable_sort(laidOut.begin(), laidOut.end(), [&](const Port *a, const Port *b) { return rank(a) < rank(b); });
    }
    // The rows that do not apply with the node's values now (`shown_when`, #429), each hidden like a folded
    // Advanced row; its value is kept and a link on it (never listed) shows it.
    QSet<QString> notUsed;
    if (m_registry)
        for (const UnusedInput &unused : unusedInputs(m_document.graph.nodes, m_document, *m_registry, node, row.specs))
            notUsed.insert(unused.input);
    // An internal input (6.1, #784) has no row at all: the node's own controls write it.
    for (const InputSpec &spec : row.specs)
        if (spec.internal)
            notUsed.insert(spec.name);
    const auto found = m_run.constFind(row.id);
    const RunInfo *run = assumed ? assumed : found != m_run.constEnd() ? &*found : nullptr;
    const bool hasThumbnail = run && !run->thumbnail.isEmpty();
    // A list result shows a strip of its items under the picture (12.7): a row of small squares, 6u high, 1u under the picture.
    const bool hasStrip = run && run->items.size() >= 2;
    // The strip is 6u high; one with checks to pick by (Choose Images waiting, #784) is 12u, so a cell holds a 6u check and still shows the picture.
    const auto stripUnits = [](const RunInfo *at) {
        return at && !at->action.isEmpty() && !at->items.isEmpty() && at->items.first().toMap().contains("picked") ? 12 : 6;
    };
    const qreal maxTall = qRound(40 * unit());
    const qreal textWidth = row.width - 10 * unit(); // the well's inset and padding, both sides
    bool canGrow = hasThumbnail; // an item takes what a pinned height adds
    // The footer's band (docs/canvas-look.md 4.8) takes the bottom padding and 3u more. A pinned height is the body's without it, so a
    // footer that comes or goes moves the node's bottom by its 3u and the spare room stays.
    const qreal growth = footerGrowth(row);
    // One pass; `extra` is what a pinned height adds to the item that grows.
    auto build = [&](qreal extra) {
        qreal top = m_headerHeight + m_padTop;
        auto place = [&](Port &port, qreal height) {
            port.rowTop = top;
            port.rowHeight = height;
            port.y = top + m_rowHeight / 2;
            top += height;
        };
        // Compact: an output shares its row with the next socket-only input (a picture in, a picture out: the board puts them on
        // one line), so the card is a row shorter for each pair. Only a plain input with no widget, no section and no
        // `shown_when` pairs, so its row never gains a control or vanishes. Flat keeps one row per port.
        for (Port &port : row.inputs)
            port.sharesRow = false;
        for (Port &port : row.outputs) {
            port.sharesRow = false;
            place(port, m_rowHeight);
        }
        if (m_compact) {
            // Any `shown_when`, not only one that hides the row now: when its condition flips, the pairs would change.
            QSet<QString> conditional;
            for (const InputSpec &spec : row.specs)
                if (!spec.shownWhen.clauses.isEmpty())
                    conditional.insert(spec.name);
            size_t next = 0;
            for (Port *laid : laidOut) {
                if (next >= row.outputs.size())
                    break;
                if (laid->widget || laid->advanced || !laid->section.isEmpty() || conditional.contains(laid->name)
                    || !laid->items.empty())
                    continue;
                Port &output = row.outputs[next++];
                output.sharesRow = laid->sharesRow = true;
                laid->rowTop = output.rowTop;
                laid->rowHeight = output.rowHeight;
                laid->y = output.y;
                laid->headerTop = -1;
                laid->header.clear();
                laid->hidden = laid->notUsed = false;
            }
        }
        Port *grows = nullptr;
        QString section;
        for (Port *laid : laidOut) {
            Port &port = *laid;
            if (port.sharesRow)
                continue; // already on its output's row
            const InputValue value = node.inputs.value(port.name);
            // A section starts with its header row; Advanced stays folded unless open or linked.
            const QString portSection = port.advanced && port.section.isEmpty() ? QString::fromLatin1(kAdvancedSection) : port.section;
            port.headerTop = -1;
            port.header.clear();
            port.hidden = port.notUsed = notUsed.contains(port.name);
            if (port.notUsed) {
                // No row, and no header of its own: the section's header goes above the next row that applies.
                port.rowTop = top;
                port.rowHeight = 0;
                port.y = top - m_rowHeight / 2;
                continue;
            }
            if (!portSection.isEmpty() && portSection != section) {
                port.headerTop = top;
                port.header = portSection;
                top += m_rowHeight;
            }
            section = portSection;
            // A crop has no row of its own where the node's mask row carries its button (Load Image); linked, or beside a
            // linked mask, it has one.
            if (port.widgetType == QLatin1String("crop") && value.kind() != InputValue::Kind::Link
                && std::any_of(row.inputs.cbegin(), row.inputs.cend(), [&](const Port &other) {
                       return other.widgetType == QLatin1String("mask") && node.inputs.value(other.name).kind() != InputValue::Kind::Link;
                   })) {
                port.hidden = port.notUsed = true;
                port.rowTop = top;
                port.rowHeight = 0;
                port.y = top - m_rowHeight / 2;
                continue;
            }
            if (port.advanced && !row.advancedOpen && linksIn(value).isEmpty()) {
                port.hidden = true;
                port.rowTop = top;
                port.rowHeight = 0;
                port.y = top - m_rowHeight / 2;
                continue;
            }
            const bool tall = port.widgetType == QLatin1String("multiline") && port.widget && linksIn(value).isEmpty();
            // A list input with items: a row per item, in place of its label row (the items name it on hover). The "+" row is
            // drawn only while a link is dragged, over what is under the list, so a layout grows by one row per item and no more.
            qreal height = m_rowHeight * std::max<qreal>(1, qreal(port.items.size()));
            if (tall) {
                height = m_tallRowHeight;
                // Empty: the caption and one line, so Text Template's four empty wells are not four tall boxes (#715).
                const bool empty = value.isEmpty() ? !(port.defaultValue.isString() && !port.defaultValue.toString().isEmpty())
                                   : value.kind() == InputValue::Kind::Literal && value.literal().isString()
                                         && value.literal().toString().isEmpty();
                if (empty)
                    height = m_emptyTallRowHeight;
                else if (value.kind() == InputValue::Kind::Literal && value.literal().isString())
                    height = std::clamp(node_size::multilineHeight(
                                            node_size::wrappedLines(value.literal().toString(), textWidth, m_textSize,
                                                                    int(maxTall / 16) + 1),
                                            m_textSize),
                                        m_tallRowHeight, std::max(maxTall, m_tallRowHeight));
                grows = &port;
                canGrow = true;
            }
            place(port, height);
            if (tall && !hasThumbnail && extra > 0)
                port.rowHeight = height; // the last one takes the extra below
        }
        // A placeholder says so on a row of its own (spec 11.6), and a group how many nodes it
        // holds (docs/canvas-look.md 9).
        // The group's row is the card's footer, drawn at the bottom: under a picture, not over it.
        if (row.missing || (row.groupSize > 0 && !hasThumbnail))
            top += m_rowHeight;
        if (hasThumbnail) {
            // 1.5u in from the sides, 1u under the rows, its height from its aspect (0.5 to 1, so a tall picture
            // never grows the node over its neighbours, #163; a sound's, 0.2 to 1; 360 View's face, a map over a live view, is taller: 1.25,
            // so its live view is as large as the width gives).
            const qreal inset = m_thumbInset;
            const qreal width = row.width - 2 * inset;
            // A sound's player is a bar (its aspect is below the least a picture has).
            const qreal least = run->media.value(QStringLiteral("type")) == QLatin1String("audio") ? 0.2 : 0.5;
            const qreal most = node.type == QLatin1String("fugue/panorama-view") ? fugue::panorama::kFaceAspect : 1.0;
            const qreal height = qRound(width * std::clamp(run->thumbnailAspect, least, most));
            // Video Frame's face (VideoFrameView.qml) has its frame controls under the picture: two bars and a gap.
            const qreal controls = run->frameVideo.isEmpty() ? 0 : qRound(kFrameControlsUnits * unit());
            row.thumbnail = QRectF(inset, top + m_padTop, width, height + controls + extra);
            top = row.thumbnail.bottom();
            if (hasStrip) {
                row.strip = QRectF(inset, top + unit(), width, qRound(stripUnits(run) * unit()));
                top = row.strip.bottom();
            }
            if (row.groupSize > 0)
                top += m_rowHeight;
        } else if (hasStrip) {
            // No picture yet (the first items are still to come): the strip alone, under the rows.
            row.strip = QRectF(m_thumbInset, top + m_padTop, row.width - 2 * m_thumbInset, qRound(stripUnits(run) * unit()));
            top = row.strip.bottom();
        } else if (grows && extra > 0) {
            // The last multiline input is taller; what is below it moves down, section headers too.
            grows->rowHeight += extra;
            bool below = false;
            for (Port *laid : laidOut) {
                Port &port = *laid;
                if (below && !port.sharesRow) {
                    port.rowTop += extra;
                    port.y += extra;
                    if (port.headerTop >= 0)
                        port.headerTop += extra;
                }
                if (&port == grows)
                    below = true;
            }
            top += extra;
        }
        // The run ended at this node (Pause, Choose Images, #784): its count and Continue, in a row of their own under what it shows, 1u clear.
        if (run && !run->action.isEmpty()) {
            row.action = QRectF(m_thumbInset, top + unit(), row.width - 2 * m_thumbInset, qRound(8 * unit()));
            top = row.action.bottom();
        }
        row.height = top + m_padBottom + (hasThumbnail || grows ? 0 : extra) + growth;
    };
    build(0);
    const qreal content = row.height - growth;
    if (row.pinnedHeight <= 0)
        return;
    // Room that nothing takes, over content that has shrunk since (a thumbnail cleared), was
    // only spare: the node is its content's height, the pin kept for when the content is back.
    const bool spareOnly = !canGrow && content < row.pinnedOver - 0.5;
    row.pinnedOver = std::max(row.pinnedOver, content);
    if (row.pinnedHeight > content + 0.5 && !spareOnly)
        build(row.pinnedHeight - content);
}

qreal CanvasModel::footerGrowth(const NodeRow &row) const {
    return row.collapsed || footerOf(row.id).first.isEmpty() ? 0 : m_footerHeight - m_padBottom;
}

bool CanvasModel::relayOut(int r, QList<int> roles, bool resized) {
    NodeRow &row = m_rows[size_t(r)];
    const qreal width = row.shownWidth(), height = row.height;
    const QRectF thumbnail = row.thumbnail;
    const QRectF strip = row.strip;
    const QRectF action = row.action;
    QList<qreal> ys;
    for (const Port &port : row.inputs)
        ys << port.y;
    for (const Port &port : row.outputs)
        ys << port.y;
    layOut(row);
    QList<qreal> now;
    for (const Port &port : row.inputs)
        now << port.y;
    for (const Port &port : row.outputs)
        now << port.y;
    const bool moved = ys != now;
    const bool wider = width != row.shownWidth();
    if (wider)
        roles << NodeList::Width;
    if (height != row.height)
        roles << NodeList::Height;
    if (thumbnail != row.thumbnail)
        roles << NodeList::ThumbnailRect;
    if (strip != row.strip)
        roles << NodeList::StripRect;
    if (action != row.action)
        roles << NodeList::ActionRect;
    if (moved)
        roles << NodeList::Inputs << NodeList::Outputs;
    if (resized)
        roles << NodeList::Width << NodeList::Height << NodeList::ThumbnailRect << NodeList::StripRect << NodeList::Inputs << NodeList::Outputs;
    if (roles.isEmpty())
        return false;
    emitNodeChanged(r, roles);
    if (moved || wider || resized)
        refreshLinksOf(row.id);
    return true;
}

void CanvasModel::refreshLinksOf(const QString &node) {
    for (const int l : m_linksOf.value(node)) {
        refreshLinkEnds(l);
        const QModelIndex index = m_linkList->index(l, 0);
        emit m_linkList->dataChanged(index, index, {LinkList::X1, LinkList::Y1, LinkList::X2, LinkList::Y2, LinkList::Path});
    }
}

// Columns by depth: a node sits one column right of the deepest node it reads from.
void CanvasModel::autoPlace(const QSet<QString> &unplaced) {
    QHash<QString, int> depth;
    std::function<int(const QString &, QSet<QString> &)> depthOf = [&](const QString &id, QSet<QString> &visiting) {
        if (depth.contains(id))
            return depth.value(id);
        if (visiting.contains(id))
            return 0; // a cycle: the compiler reports it; here it only needs to end
        visiting.insert(id);
        int deepest = -1;
        for (const InputValue &value : m_document.graph.nodes.value(id).inputs)
            for (const auto &[from, item] : linksIn(value))
                if (unplaced.contains(from.node) && from.node != id)
                    deepest = std::max(deepest, depthOf(from.node, visiting));
        visiting.remove(id);
        depth.insert(id, deepest + 1);
        return deepest + 1;
    };

    QPointF origin(0, 0);
    bool anyPlaced = false;
    for (const NodeRow &row : m_rows) {
        if (unplaced.contains(row.id))
            continue;
        if (!anyPlaced)
            origin = QPointF(row.pos.x(), row.pos.y() + row.height);
        origin = QPointF(std::min(origin.x(), row.pos.x()), std::max(origin.y(), row.pos.y() + row.height));
        anyPlaced = true;
    }
    if (anyPlaced)
        origin.ry() += columnGap;

    QHash<int, qreal> columnBottom;
    for (NodeRow &row : m_rows) { // graph order, so the result is the same every time
        if (!unplaced.contains(row.id))
            continue;
        QSet<QString> visiting;
        const int column = depthOf(row.id, visiting);
        const qreal y = columnBottom.value(column, origin.y());
        row.pos = QPointF(origin.x() + column * (m_defaultWidth + columnGap), y);
        columnBottom.insert(column, y + row.height + stackGap);
    }
}

QVariantList CanvasModel::portMaps(const NodeRow &row, bool outputs) const {
    QVariantList maps;
    for (const Port &port : outputs ? row.outputs : row.inputs)
        maps.append(portMap(row, port));
    return maps;
}

QVariantMap CanvasModel::portMap(const NodeRow &row, const Port &port) const {
    // A placeholder's port has no type of its own: it shows the type of what it is linked to
    // (the output feeding it, or an input it feeds), so its mark is that type's shape.
    std::optional<PortSpec> type = port.type;
    PortKind kind = port.kind;
    if (!type) {
        for (const int i : m_linksOf.value(row.id)) {
            const LinkRow &link = m_links[size_t(i)];
            const Port *other = port.output ? (link.from.node == row.id && link.from.port == port.name
                                                   ? findPort(link.toNode, link.toInput, false) : nullptr)
                                            : (link.toNode == row.id && link.toInput == port.name
                                                   ? findPort(link.from.node, link.from.port, true) : nullptr);
            if (other && other->type) {
                type = other->type;
                kind = other->kind;
                break;
            }
        }
    }
    QVariantMap map{{"name", port.name},
                    {"label", port.label},
                    {"output", port.output},
                    {"type", type ? type->toString() : QString()},
                    {"list", type && type->list},
                    {"shape", shape(type, kind)},
                    {"color", colorKey(type, kind)},
                    {"y", port.y},
                    {"rowTop", port.rowTop},
                    {"rowHeight", port.rowHeight},
                    {"wired", isWired(row.id, port.name, port.output)},
                    {"widget", port.widget},
                    {"widgetType", port.widgetType},
                    {"required", port.required},
                    {"hidden", port.hidden},
                    {"notUsed", port.notUsed},
                    {"sharesRow", port.sharesRow},
                    {"grows", port.grows},
                    {"rowOff", port.rowOff}};
    if (!port.description.isEmpty())
        map.insert("description", port.description);
    // A list input with links (12.6): its item rows ({item, label, source, linked, fromNode, y: the row's center from the node's
    // top}), the "+" row's top (-1 for none), and the label with the count for where one port stands for them all ("References (2)").
    if (!port.items.empty()) {
        QVariantList items;
        const bool counted = std::none_of(port.items.begin(), port.items.end(), [](const Port::ItemRow &each) { return each.several; });
        for (int k = 0; k < int(port.items.size()); ++k) {
            const Port::ItemRow &item = port.items[size_t(k)];
            // The row's hover help names the input, as the label row no longer does: "References, picture 1 of 2".
            const QString tip = counted ? tr("%1, %2 of %3").arg(port.label, item.label.toLower()).arg(port.items.size())
                                        : tr("%1, %2").arg(port.label, item.label.toLower());
            items.append(QVariantMap{{"item", k}, {"label", item.label}, {"source", item.source}, {"linked", item.linked},
                                     {"fromNode", item.fromNode}, {"y", itemY(port, k)}, {"tip", tip}});
        }
        map.insert("items", items);
        map.insert("addTop", port.addRow ? addRowTop(port) : -1);
    }
    if (const int count = int(linksIn(m_document.graph.nodes.value(row.id).inputs.value(port.name)).size());
        !port.output && port.type && port.type->list && count > 0)
        map.insert("countLabel", tr("%1 (%2)").arg(port.label).arg(count));
    if (!port.role.isEmpty())
        map.insert("role", port.role);
    if (!port.over.isEmpty())
        map.insert("over", port.over);
    if (port.headerTop >= 0) {
        map.insert("headerTop", port.headerTop);
        map.insert("header", port.header);
        // The Advanced header shows whether it is open and how many it folds.
        if (port.header == QLatin1String(kAdvancedSection)) {
            map.insert("advancedHeader", true);
            map.insert("advancedOpen", row.advancedOpen);
            int folded = 0;
            for (const Port &other : row.inputs)
                folded += other.hidden && !other.notUsed ? 1 : 0;
            map.insert("folded", folded);
        }
    }
    // Inside a group: the inner port the group's face exposes, under that name (5.4), and what the
    // face shows for it, its label when it has one (#74).
    if (!m_scope.isEmpty()) {
        if (const GroupDefinition *group = m_document.group(scopeGroup())) {
            const auto expose = [&map](const QString &name, const QString &label) {
                map.insert("exposedAs", name);
                map.insert("exposedLabel", label.isEmpty() ? name : label);
            };
            if (port.output) {
                for (const GroupOutput &exposed : group->outputs)
                    if (exposed.from == PortRef{row.id, port.name})
                        expose(exposed.name, exposed.label);
            } else {
                for (const GroupInput &exposed : group->inputs)
                    if (exposed.targets.contains(PortRef{row.id, port.name}))
                        expose(exposed.name, exposed.label);
            }
        }
    }
    const Node &node = m_document.graph.nodes.value(row.id);
    if (port.widget) {
        bool isDefault = false;
        InputValue value = node.inputs.value(port.name);
        // Inside a group, an input an exposed input drives takes the value the instance entered holds (else the exposed input's
        // default), whatever the node itself holds (Compiler::effective): the face shows that, read only (spec 5.4).
        const std::optional<GroupSet> set = port.output ? std::nullopt : groupSet(row.id, port.name);
        if (set) {
            value = set->value;
            map.insert("setOnGroup", true);
            map.insert("setOnGroupDefault", set->isDefault);
            map.insert("setOnGroupLinked", value.kind() == InputValue::Kind::Link);
        }
        map.insert("value", displayValue(value, port, &isDefault));
        // The mask row's Crop button, for a crop that has no row: its size, empty for the whole picture.
        if (port.widgetType == QLatin1String("mask"))
            for (const Port &other : row.inputs)
                if (other.widgetType == QLatin1String("crop") && other.hidden) {
                    bool whole = false;
                    const QString size = displayValue(node.inputs.value(other.name), other, &whole);
                    map.insert("crop", whole ? QString() : size);
                }
        // A model file's name is shown without its extension (#840); the whole name is for the row's tooltip.
        if (value.kind() == InputValue::Kind::Resource) {
            const QString whole = value.handle().value("name").toString();
            if (whole != map.value("value").toString())
                map.insert("fullName", whole);
        }
        map.insert("isDefault", isDefault);
        // The word shown for an unset input that has no default: not a value to start typing from.
        map.insert("placeholder", isDefault && port.defaultValue.isUndefined() && !map.value("value").toString().isEmpty());
        // The stored value as it is, for the widget (undefined when unset).
        map.insert("literal", value.toJson().toVariant());
        // A Fixed seed's − and + (WidgetEdit::seedSteps): in the row, so a change of mode or value reaches the face with it.
        if (port.widgetType == QLatin1String("seed") && !port.output)
            map.insert("seedSteps", m_widgets->seedSteps(row.id, port.name));
        // A slider fills its value's share of its range.
        const QJsonValue number = value.isEmpty() ? port.defaultValue
                                  : value.kind() == InputValue::Kind::Literal ? value.literal() : QJsonValue();
        if (port.min && port.max && *port.max > *port.min && number.isDouble())
            map.insert("share", std::clamp((number.toDouble() - *port.min) / (*port.max - *port.min), 0.0, 1.0));
        // A toggle shows its state as a switch.
        if (number.isBool())
            map.insert("on", number.toBool());
    }
    if (port.output) {
        // Bypassed (3.5), the output takes the first input it may (the same rule as the engine's bypass, compiler.cpp).
        for (const Port &input : row.inputs)
            if (port.type && input.type && fugue::bypassPassesOn(port.name, *port.type, port.bypassFrom, input.name, *input.type)) {
                map.insert("passFrom", input.name);
                break;
            }
        const auto run = m_run.constFind(row.id);
        if (run != m_run.constEnd() && run->values.contains(port.name))
            map.insert("value", run->values.value(port.name).toString());
    }
    return map;
}

QString CanvasModel::displayValue(const InputValue &value, const Port &port, bool *isDefault) const {
    auto literal = [this](const QJsonValue &json) -> QString {
        if (json.isBool())
            return json.toBool() ? tr("on") : tr("off");
        if (json.isDouble()) {
            const double d = json.toDouble();
            if (std::abs(d) < 9007199254740992.0 && d == std::floor(d))
                return QString::number(qint64(d));
            return QString::number(d, 'g', 6);
        }
        return json.toString().section('\n', 0, 0);
    };
    *isDefault = false;
    // A painted mask or canvas shows the state of it, not the file's name.
    if (port.widgetType == QLatin1String("mask") || port.widgetType == QLatin1String("paint")) {
        const bool painted = value.kind() == InputValue::Kind::Literal && !value.literal().toString().isEmpty();
        *isDefault = !painted;
        return painted ? tr("Painted") : tr("None");
    }
    // A crop (Load Image) shows the size it cuts, as written ("x,y,width,height").
    if (port.widgetType == QLatin1String("crop") && value.kind() != InputValue::Kind::Link) {
        const std::optional<QRect> rect = nodes::picturesize::parseCrop(value.kind() == InputValue::Kind::Literal ? value.literal().toString() : QString());
        *isDefault = !rect;
        return rect ? QStringLiteral("%1 × %2").arg(rect->width()).arg(rect->height()) : tr("None");
    }
    if (value.isEmpty()) {
        *isDefault = true;
        if (!port.defaultValue.isUndefined())
            return literal(port.defaultValue);
        // An optional number with no default is left to the run: say so, dimmed, not an empty well.
        const QString kind = port.widgetType;
        return kind == QLatin1String("spin") || kind == QLatin1String("slider") || kind == QLatin1String("seed")
                   ? tr("auto") : QString();
    }
    switch (value.kind()) {
    case InputValue::Kind::Literal: return literal(value.literal());
    case InputValue::Kind::Auto: return tr("random");
    case InputValue::Kind::Resource: return modelShownName(value.handle().value("name").toString(), m_keepExtension);
    case InputValue::Kind::List: return QStringLiteral("[%1]").arg(value.items().size());
    case InputValue::Kind::Link: return {};
    }
    return {};
}

bool CanvasModel::isWired(const QString &node, const QString &port, bool output) const {
    for (const int i : m_linksOf.value(node)) {
        const LinkRow &link = m_links[size_t(i)];
        if (output ? (link.from.node == node && link.from.port == port)
                   : (link.toNode == node && link.toInput == port))
            return true;
    }
    return false;
}

const InputSpec *CanvasModel::inputSpec(const QString &node, const QString &input) const {
    if (!m_registry || !m_document.graph.nodes.contains(node))
        return nullptr;
    const Node &found = m_document.graph.nodes.value(node);
    const QString type = found.type;
    if (const NodeType *installed = m_registry->nodeTypeFor(type, found.version.major))
        return installed->input(input);
    // A group instance's input as the group narrows it, kept with the row (valid until the
    // row is made again: callers use it before they edit).
    if (const int r = rowOf(node); r >= 0) {
        const auto &exposed = m_rows[size_t(r)].exposed;
        if (const auto it = exposed.find(input); it != exposed.end())
            return &it->second;
    }
    return nullptr;
}

QVariantMap CanvasModel::inputPort(const QString &node, const QString &input) const {
    const int r = rowOf(node);
    const Port *port = findPort(node, input, false);
    return r < 0 || !port ? QVariantMap() : portMap(m_rows[size_t(r)], *port);
}

const CanvasModel::Port *CanvasModel::findPort(const QString &node, const QString &port, bool output) const {
    const int r = rowOf(node);
    if (r < 0)
        return nullptr;
    for (const Port &p : output ? m_rows[size_t(r)].outputs : m_rows[size_t(r)].inputs)
        if (p.name == port)
            return &p;
    return nullptr;
}

std::optional<PortSpec> CanvasModel::portType(const QString &node, const QString &port, bool output) const {
    return resolvedType(node, port, output);
}

bool CanvasModel::takesLinkedType(const QString &node, const QString &port) const {
    const Port *found = findPort(node, port, false);
    if (!found || !found->type || !found->type->type.isAny())
        return false;
    const std::optional<PortSpec> type = resolvedType(node, port, false);
    return type && !type->type.isAny();
}

QString CanvasModel::portColor(const QString &node, const Port &port) const {
    const std::optional<PortSpec> type = resolvedType(node, port.name, port.output);
    return colorKey(type, type && type != port.type && m_registry ? m_registry->portKind(type->type) : port.kind);
}

std::optional<PortSpec> CanvasModel::resolvedType(const QString &node, const QString &port, bool output) const {
    Resolving walk;
    return resolvedType(node, port, output, walk);
}

std::optional<PortSpec> CanvasModel::resolvedType(const QString &node, const QString &port, bool output, Resolving &walk) const {
    const Port *found = findPort(node, port, output);
    if (!found || !found->type)
        return found ? found->type : std::nullopt;
    const QString key = node + QLatin1Char(output ? '>' : '<') + port;
    if (const auto done = walk.done.constFind(key); done != walk.done.constEnd())
        return *done;
    // A document with a cycle of Switches reads a port it is resolving: that read is the port's own type, an `any` that types nothing.
    if (walk.active.contains(key))
        return found->type;
    const auto document = m_document.graph.nodes.constFind(node);
    const NodeType *type =
        m_registry && document != m_document.graph.nodes.constEnd() ? m_registry->nodeTypeFor(document->type, document->version.major) : nullptr;
    if (!type)
        return found->type;
    walk.active.insert(key);
    // What the node's own links give an input: the type of the output it reads, as that resolves.
    const LinkedTypeOf linked = [&](const QString &input) -> std::optional<PortSpec> {
        const auto value = document->inputs.constFind(input);
        return value != document->inputs.constEnd() && value->kind() == InputValue::Kind::Link
                   ? resolvedType(value->from().node, value->from().port, true, walk)
                   : std::nullopt;
    };
    std::optional<PortSpec> resolved;
    if (output) {
        if (const OutputSpec *spec = type->output(port))
            resolved = followedOutputType(*spec, linked);
    } else {
        resolved = followedInputType(type->outputs, port, linked);
    }
    walk.active.remove(key);
    const std::optional<PortSpec> result = resolved ? resolved : found->type;
    walk.done.insert(key, result);
    return result;
}

// --- links -------------------------------------------------------------------

void CanvasModel::rebuildLinks() {
    m_links.clear();
    for (auto it = m_document.graph.nodes.cbegin(); it != m_document.graph.nodes.cend(); ++it) {
        for (auto in = it->inputs.cbegin(); in != it->inputs.cend(); ++in) {
            for (const auto &[from, item] : linksIn(in.value())) {
                LinkRow link;
                link.from = from;
                link.toNode = it.key();
                link.toInput = in.key();
                link.item = item;
                if (rowOf(from.node) >= 0) // a link from a node that is not there has no wire
                    m_links.push_back(link);
            }
        }
    }
    m_linksOf.clear();
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        m_linksOf[link.from.node].append(i);
        if (link.toNode != link.from.node)
            m_linksOf[link.toNode].append(i);
    }
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        const Port *out = findPort(link.from.node, link.from.port, true);
        m_links[size_t(i)].color = out ? portColor(link.from.node, *out) : QStringLiteral("unknown");
        refreshLinkEnds(i);
    }
}

void CanvasModel::refreshLinkEnds(int index) {
    LinkRow &link = m_links[size_t(index)];
    const int from = rowOf(link.from.node), to = rowOf(link.toNode);
    const Port *out = findPort(link.from.node, link.from.port, true);
    const Port *in = findPort(link.toNode, link.toInput, false);
    if (from < 0 || to < 0 || !out || !in)
        return;
    const NodeRow &a = m_rows[size_t(from)];
    const NodeRow &b = m_rows[size_t(to)];
    link.a = a.pos + QPointF(a.shownWidth(), out->y);
    // Into a list input with item rows, the item's own row (a single link is its first item).
    qreal inY = in->y;
    if (const int k = std::max(0, link.item); showsItems(*in) && k < int(in->items.size()))
        inY = itemY(*in, k);
    link.b = b.pos + QPointF(0, inY);

    // Through the reroute points of layout.links (4.5), keyed by the target.
    const QString key = linkKey(link);
    QList<QPointF> points{link.a};
    for (const QJsonValue &p : m_document.layout.value("links").toObject().value(key).toObject().value("points").toArray())
        if (const auto at = point(p))
            points.append(*at);
    points.append(link.b);
    QString path = QStringLiteral("M %1 %2").arg(number(link.a.x()), number(link.a.y()));
    link.curves.clear();
    QPointF low = link.a, high = link.a;
    for (int i = 1; i < points.size(); ++i) {
        const auto c = cubic(points[i - 1], points[i], unit());
        link.curves.push_back(c);
        for (const QPointF &p : c) {
            low = QPointF(std::min(low.x(), p.x()), std::min(low.y(), p.y()));
            high = QPointF(std::max(high.x(), p.x()), std::max(high.y(), p.y()));
        }
        path += QStringLiteral(" C %1 %2 %3 %4 %5 %6")
                    .arg(number(c[1].x()), number(c[1].y()), number(c[2].x()), number(c[2].y()), number(c[3].x()),
                         number(c[3].y()));
    }
    link.bounds = QRectF(low, high); // the control points hold the curve
    link.path = path;
    link.tagged = m_document.layout.value("links").toObject().value(key).toObject().value("tag").toBool();
    link.drawn = linkDrawnReal(link);
}

// Every node `node` reads from, directly or not.
QSet<QString> CanvasModel::upstreamOf(const QString &node) const {
    QSet<QString> seen;
    QList<QString> todo{node};
    while (!todo.isEmpty()) {
        const QString id = todo.takeLast();
        for (const InputValue &value : m_document.graph.nodes.value(id).inputs)
            for (const auto &[from, item] : linksIn(value))
                if (!seen.contains(from.node)) {
                    seen.insert(from.node);
                    todo.append(from.node);
                }
    }
    return seen;
}

// Every node that reads from `node`, directly or not.
QSet<QString> CanvasModel::downstreamOf(const QString &node) const {
    QSet<QString> seen;
    QList<QString> todo{node};
    while (!todo.isEmpty()) {
        const QString id = todo.takeLast();
        for (const int i : m_linksOf.value(id)) {
            const LinkRow &link = m_links[size_t(i)];
            if (link.from.node == id && !seen.contains(link.toNode)) {
                seen.insert(link.toNode);
                todo.append(link.toNode);
            }
        }
    }
    return seen;
}

QString CanvasModel::problem(const QString &fromNode, const QString &output, const QString &toNode,
                             const QString &input, bool useDrag, bool styled) const {
    // Styled: a type name bold, any other name escaped.
    auto type = [styled](const QString &name) { return styled ? "<b>" + name.toHtmlEscaped() + "</b>" : name; };
    auto plain = [styled](const QString &name) { return styled ? name.toHtmlEscaped() : name; };
    const int from = rowOf(fromNode), to = rowOf(toNode);
    if (from < 0 || to < 0)
        return tr("That node is not on the canvas.");
    if (fromNode == toNode)
        return tr("A node cannot feed itself.");
    const Port *out = findPort(fromNode, output, true);
    const Port *in = findPort(toNode, input, false);
    if (!out || !in)
        return tr("That port is not on the node.");
    for (const int r : {from, to})
        if (m_rows[size_t(r)].missing)
            return tr("%1 is not installed, so its ports have no known type.")
                .arg(plain(m_document.graph.nodes.value(m_rows[size_t(r)].id).type));
    if (!out->type || !in->type)
        return tr("The type of this port is not known.");
    // A Switch's value and its sides are typed by what is linked to them (#591), not by their `any`.
    const PortSpec outType = resolvedType(fromNode, output, true).value_or(*out->type);
    const PortSpec inType = resolvedType(toNode, input, false).value_or(*in->type);
    switch (compatibility(outType, inType)) {
    case Compatibility::Compatible: break;
    case Compatibility::DifferentType:
        return tr("%1 cannot feed %2: the types differ, and Fugue does not convert between them.")
            .arg(type(outType.type.toString()), type(inType.type.toString()));
    }
    // A Switch side that took its type from the other side takes its list-ness too: the compiler refuses a list and a single value.
    if (outType.list != inType.list && takesLinkedType(toNode, input))
        return outType.list ? tr("A list of %1 cannot feed this side: the other side is a single value.").arg(type(outType.type.toString()))
                            : tr("A single %1 cannot feed this side: the other side is a list.").arg(type(outType.type.toString()));
    // A link into toNode from fromNode closes a cycle when fromNode already reads from toNode.
    const bool cycle = useDrag ? m_dragUnreachable.contains(m_drag.value("output").toBool() ? toNode : fromNode)
                               : upstreamOf(fromNode).contains(toNode);
    if (cycle)
        return tr("This link would make a cycle: %1 already feeds %2.")
            .arg(plain(m_rows[size_t(to)].title), plain(m_rows[size_t(from)].title));
    return {};
}

QString CanvasModel::linkProblem(const QString &fromNode, const QString &output, const QString &toNode,
                                 const QString &input) const {
    return problem(fromNode, output, toNode, input, false);
}

bool CanvasModel::connectPorts(const QString &fromNode, const QString &output, const QString &toNode,
                               const QString &input, int item) {
    if (!problem(fromNode, output, toNode, input, false).isEmpty())
        return false;
    const Port *in = findPort(toNode, input, false);
    Document document = this->scopeDocument();
    Node &node = document.graph.nodes[toNode];
    const InputValue link = InputValue::link({fromNode, output});
    const InputValue old = node.inputs.value(input);
    // Into a list input a link adds an item; anything else it replaces, a literal included.
    if (in->type->list && !old.isEmpty()) {
        QList<InputValue> items = old.kind() == InputValue::Kind::List ? old.items() : QList<InputValue>{old};
        items.insert(item < 0 || item > items.size() ? items.size() : item, link);
        node.inputs.insert(input, InputValue::list(items));
    } else {
        node.inputs.insert(input, link);
    }
    commit(document, tr("Connect"));
    return true;
}

bool CanvasModel::disconnectInput(const QString &nodeId, const QString &input, int item) {
    if (!m_document.graph.nodes.contains(nodeId))
        return false;
    const InputValue old = m_document.graph.nodes.value(nodeId).inputs.value(input);
    const auto links = linksIn(old);
    // A single link into a list input is its item 0.
    if (std::none_of(links.begin(), links.end(),
                     [&](const auto &link) { return item < 0 || link.second == item || (item == 0 && link.second < 0); }))
        return false;
    Document document = this->scopeDocument();
    Node &node = document.graph.nodes[nodeId];
    if (old.kind() == InputValue::Kind::List) {
        QList<InputValue> items = old.items();
        for (int i = int(items.size()) - 1; i >= 0; --i)
            if (items[i].kind() == InputValue::Kind::Link && (item < 0 || item == i))
                items.removeAt(i);
        if (items.isEmpty())
            node.inputs.remove(input);
        else
            node.inputs.insert(input, InputValue::list(items));
    } else {
        node.inputs.remove(input);
    }
    commit(document, tr("Disconnect"));
    return true;
}

// --- list items (12.6) -------------------------------------------------------

namespace {

// An item's label with `number` in it: the manifest's `item_label`, else "Image 2" for pictures, else the input's label and the number.
QString itemLabelText(const InputSpec *spec, const QString &portLabel, const std::optional<PortSpec> &type, const QString &number) {
    if (spec && !spec->itemLabel.isEmpty())
        return spec->itemLabel.arg(number);
    if (type && type->type.id == QLatin1String("image"))
        return CanvasModel::tr("Image %1").arg(number);
    return CanvasModel::tr("%1 %2").arg(portLabel, number);
}

} // namespace

void CanvasModel::listItemsOf(Port &port, const Node &node, const InputSpec *spec) const {
    port.items.clear();
    port.addRow = false;
    if (port.output || !port.type || !port.type->list)
        return;
    const InputValue value = node.inputs.value(port.name);
    if (linksIn(value).isEmpty())
        return;
    const QList<InputValue> items = value.kind() == InputValue::Kind::List ? value.items() : QList<InputValue>{value};
    for (int k = 0; k < int(items.size()); ++k) {
        const InputValue &item = items.at(k);
        Port::ItemRow row;
        if (item.kind() == InputValue::Kind::Link) {
            row.linked = true;
            row.fromNode = item.from().node;
            row.source = itemSource(item.from());
            QSet<QString> seen;
            row.several = givesSeveral(item.from(), seen);
            if (spec) {
                const Node from = m_document.graph.nodes.value(item.from().node);
                const NodeType *type = m_registry ? m_registry->nodeTypeFor(from.type, from.version.major) : nullptr;
                row.eachItem = mapsWholeList(type ? type->output(item.from().port) : nullptr, *spec);
            }
        } else {
            bool isDefault = false;
            row.source = displayValue(item, port, &isDefault);
        }
        port.items.push_back(row);
    }
    std::vector<bool> several;
    for (const Port::ItemRow &row : port.items)
        several.push_back(row.several);
    for (int k = 0; k < int(port.items.size()); ++k) {
        Port::ItemRow &row = port.items[size_t(k)];
        // Each item's row is one item in every run, not a place in the list: "Picture (each item)". The rows after it keep their numbers.
        row.label = row.eachItem ? tr("%1 (each item)").arg(itemLabelText(spec, port.label, port.type, QString()).trimmed())
                                 : numberedLabel(spec, port, several, k);
    }
    // The "+" row while the list can take another item.
    port.addRow = !(spec && spec->maxItems && int(items.size()) >= *spec->maxItems);
}

QString CanvasModel::itemSource(const PortRef &from) const {
    const Node source = m_document.graph.nodes.value(from.node);
    QString title = m_document.layout.value("nodes").toObject().value(from.node).toObject().value("title").toString();
    const NodeType *type = m_registry ? m_registry->nodeTypeFor(source.type, source.version.major) : nullptr;
    if (title.isEmpty())
        title = type ? type->name : m_document.group(source.type) ? m_document.group(source.type)->name : source.type;
    // A node that reads a picture file (Load Image) says which.
    if (type)
        for (const InputSpec &spec : type->inputs)
            if (spec.widget() == QLatin1String("file"))
                if (const InputValue file = source.inputs.value(spec.name);
                    file.kind() == InputValue::Kind::Literal && !file.literal().toString().isEmpty())
                    return tr("%1 · %2").arg(title, QFileInfo(file.literal().toString()).fileName());
    return title;
}

bool CanvasModel::givesSeveral(const PortRef &from, QSet<QString> &seen) const {
    if (seen.contains(from.node))
        return false;
    seen.insert(from.node);
    const Node source = m_document.graph.nodes.value(from.node);
    const NodeType *type = m_registry ? m_registry->nodeTypeFor(source.type, source.version.major) : nullptr;
    if (!type) {
        // A group instance: what its face says of the output (its inside is not walked).
        if (!m_document.group(source.type))
            return false;
        static const Registry none;
        const NodeType face = groupFace(m_document, m_registry ? *m_registry : none, source.type);
        const OutputSpec *output = face.output(from.port);
        return output && output->type.list;
    }
    if (const OutputSpec *output = type->output(from.port); output && output->type.list)
        return true;
    for (const InputSpec &spec : type->inputs) {
        const InputValue value = source.inputs.value(spec.name);
        if (!spec.countOf.isEmpty()
            && (value.kind() == InputValue::Kind::Link
                || (value.kind() == InputValue::Kind::Literal && value.literal().toDouble() > 1)))
            return true;
        if (spec.type.list || spec.type.takesList)
            continue; // takes a list whole: no mapping
        for (const auto &[link, item] : linksIn(value))
            if (givesSeveral(link, seen))
                return true;
    }
    return false;
}

QString CanvasModel::numberedLabel(const InputSpec *spec, const Port &port, const std::vector<bool> &several, int index) const {
    const bool before = std::any_of(several.begin(), several.begin() + std::min<qsizetype>(index, qsizetype(several.size())),
                                    [](bool each) { return each; });
    const bool self = index < int(several.size()) && several[size_t(index)];
    const QString number = before ? QStringLiteral("…") : QString::number(index + 1) + (self ? QStringLiteral("…") : QString());
    return itemLabelText(spec, port.label, port.type, number);
}

QString CanvasModel::itemLabel(const QString &node, const QString &input, int index) const {
    const Port *port = findPort(node, input, false);
    if (!port)
        return {};
    std::vector<bool> several;
    for (const Port::ItemRow &item : port->items)
        several.push_back(item.several);
    // An index past the items (the "+" row, a link put down last) gives one item.
    if (index >= int(several.size()))
        several.resize(size_t(index) + 1, false);
    return numberedLabel(inputSpec(node, input), *port, several, index);
}

std::pair<int, qreal> CanvasModel::insertionAt(const NodeRow &row, const Port &port, qreal y) const {
    const int count = int(port.items.size());
    const qreal top = row.pos.y() + port.rowTop; // the first item's top
    if (y < top)
        return {0, top};
    const int k = int(std::floor((y - top) / m_rowHeight));
    if (k >= count)
        return {count, row.pos.y() + addRowTop(port)};
    const qreal within = y - top - k * m_rowHeight;
    const int at = within < m_rowHeight / 2 ? k : k + 1;
    return {at, top + at * m_rowHeight};
}

QVariantMap CanvasModel::listItemAt(qreal x, qreal y) const {
    if (!m_itemRows)
        return {};
    const QString id = nodeAt(x, y);
    const int r = rowOf(id);
    if (r < 0 || m_rows[size_t(r)].collapsed)
        return {};
    const NodeRow &row = m_rows[size_t(r)];
    for (const Port &port : row.inputs) {
        if (!showsItems(port))
            continue;
        const qreal top = row.pos.y() + port.rowTop;
        if (y < top || y >= top + port.rowHeight)
            continue;
        const int k = int(std::floor((y - top) / m_rowHeight));
        QVariantMap hit{{"node", id}, {"port", port.name}, {"item", std::min(k, int(port.items.size()))},
                        {"count", int(port.items.size())}, {"grip", false}, {"link", -1}, {"fromNode", QString()}};
        if (k >= 0 && k < int(port.items.size())) {
            // The grip sits right of the socket: 2u to 6u in from the node's left edge.
            const qreal in = x - row.pos.x();
            hit.insert("grip", in >= 2 * unit() && in < 6 * unit());
            hit.insert("fromNode", port.items[size_t(k)].fromNode);
            for (const int l : m_linksOf.value(id)) {
                const LinkRow &link = m_links[size_t(l)];
                if (link.toNode == id && link.toInput == port.name && std::max(0, link.item) == k)
                    hit.insert("link", l);
            }
        }
        return hit;
    }
    return {};
}

QVariantMap CanvasModel::listDropAt(qreal x, qreal y) const {
    if (m_drag.isEmpty() || !m_drag.value("output").toBool() || m_drag.contains("targets"))
        return {};
    QVariantMap at = listItemAt(x, y);
    if (at.isEmpty()) {
        // The "+" row under a list's items, shown while a link is dragged over what is below it: at the end.
        const int r = m_itemRows ? rowOf(nodeAt(x, y)) : -1;
        if (r >= 0 && !m_rows[size_t(r)].collapsed) {
            const NodeRow &row = m_rows[size_t(r)];
            for (const Port &port : row.inputs) {
                const qreal top = row.pos.y() + addRowTop(port);
                if (showsItems(port) && port.addRow && y >= top && y < top + m_rowHeight)
                    at = {{"node", row.id}, {"port", port.name}};
            }
        }
        if (at.isEmpty())
            return {};
    }
    const QString node = at.value("node").toString(), input = at.value("port").toString();
    if (!dragProblem(node, input, false).isEmpty())
        return {};
    const NodeRow &row = m_rows[size_t(rowOf(node))];
    const Port *port = findPort(node, input, false);
    const auto [index, lineY] = insertionAt(row, *port, y);
    // What it becomes is counted with the link in its place: it may give several items itself.
    std::vector<bool> several;
    for (const Port::ItemRow &item : port->items)
        several.push_back(item.several);
    QSet<QString> seen;
    several.insert(several.begin() + index, givesSeveral({m_drag.value("node").toString(), m_drag.value("port").toString()}, seen));
    return {{"node", node}, {"port", input}, {"item", index}, {"x", row.pos.x()}, {"y", lineY}, {"width", row.width},
            {"hint", tr("becomes %1").arg(numberedLabel(inputSpec(node, input), *port, several, index))}};
}

QVariantMap CanvasModel::listMoveAt(const QString &node, const QString &input, int from, qreal x, qreal y) const {
    const int r = rowOf(node);
    const Port *port = findPort(node, input, false);
    if (r < 0 || !port || !showsItems(*port) || from < 0 || from >= int(port->items.size()))
        return {};
    const NodeRow &row = m_rows[size_t(r)];
    if (x < row.pos.x() || x > row.pos.x() + row.width)
        return {}; // off the node: the move is called off
    // An item dragged above its list goes first, and below it last.
    const int count = int(port->items.size());
    const qreal top = row.pos.y() + port->rowTop;
    const int index = y < top ? 0 : y >= top + count * m_rowHeight ? count : insertionAt(row, *port, y).first;
    const int to = index > from ? index - 1 : index; // where the item ends once it has left its place
    if (to == from)
        return {};
    // What it becomes is counted in the order after the move.
    std::vector<bool> several;
    for (const Port::ItemRow &item : port->items)
        several.push_back(item.several);
    const bool moved = several[size_t(from)];
    several.erase(several.begin() + from);
    several.insert(several.begin() + to, moved);
    return {{"node", node}, {"port", input}, {"item", to}, {"x", row.pos.x()}, {"y", top + index * m_rowHeight}, {"width", row.width},
            {"hint", tr("becomes %1").arg(numberedLabel(inputSpec(node, input), *port, several, to))}};
}

bool CanvasModel::moveListItem(const QString &nodeId, const QString &input, int from, int to) {
    const InputValue value = m_document.graph.nodes.value(nodeId).inputs.value(input);
    if (value.kind() != InputValue::Kind::List)
        return false;
    QList<InputValue> items = value.items();
    if (from == to || from < 0 || to < 0 || from >= items.size() || to >= items.size())
        return false;
    items.move(from, to);
    Document document = scopeDocument();
    document.graph.nodes[nodeId].inputs.insert(input, InputValue::list(items));
    // A reroute of an item's wire goes with it: commit's followReroutes finds each key's link again by its source (4.5).
    // The edit clears the row the keys act on (restore); it follows the item when it was this one.
    const bool focused = m_itemFocus.value("node").toString() == nodeId && m_itemFocus.value("port").toString() == input
                         && m_itemFocus.value("item").toInt() == from;
    commit(document, tr("Reorder"));
    if (focused)
        setItemFocus(nodeId, input, to);
    return true;
}

void CanvasModel::setItemFocus(const QString &node, const QString &input, int item) {
    const QVariantMap focus{{"node", node}, {"port", input}, {"item", item}};
    if (focus == m_itemFocus)
        return;
    m_itemFocus = focus;
    emit itemFocusChanged();
}

void CanvasModel::clearItemFocus() {
    if (m_itemFocus.isEmpty())
        return;
    m_itemFocus.clear();
    emit itemFocusChanged();
}

QVariantMap CanvasModel::itemTarget(const QVariantMap &target) const {
    QVariantMap at = target.contains("item") ? target : m_itemFocus;
    if (at.isEmpty() || (!target.contains("item") && !m_selected.contains(at.value("node").toString())))
        return {};
    const Port *port = findPort(at.value("node").toString(), at.value("port").toString(), false);
    const int item = at.value("item").toInt();
    if (!port || item < 0 || item >= int(port->items.size()))
        return {};
    return {{"node", at.value("node")}, {"port", at.value("port")}, {"item", item}};
}

bool CanvasModel::canMoveItemBy(const QVariantMap &target, int delta) const {
    const QVariantMap at = itemTarget(target);
    if (at.isEmpty())
        return false;
    const Port *port = findPort(at.value("node").toString(), at.value("port").toString(), false);
    const int to = at.value("item").toInt() + delta;
    return to >= 0 && to < int(port->items.size());
}

bool CanvasModel::canDisconnectItem(const QVariantMap &target) const {
    const QVariantMap at = itemTarget(target);
    if (at.isEmpty())
        return false;
    const Port *port = findPort(at.value("node").toString(), at.value("port").toString(), false);
    return port->items[size_t(at.value("item").toInt())].linked;
}

bool CanvasModel::moveItemBy(const QVariantMap &target, int delta) {
    if (!canMoveItemBy(target, delta))
        return false;
    const QVariantMap at = itemTarget(target);
    const QString node = at.value("node").toString(), input = at.value("port").toString();
    const int from = at.value("item").toInt();
    if (!moveListItem(node, input, from, from + delta))
        return false;
    setItemFocus(node, input, from + delta);
    return true;
}

void CanvasModel::setItemRows(bool shown) {
    if (shown == m_itemRows)
        return;
    m_itemRows = shown;
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        const Port *in = findPort(link.toNode, link.toInput, false);
        if (!in || in->items.empty())
            continue;
        refreshLinkEnds(i);
        const QModelIndex index = m_linkList->index(i, 0);
        emit m_linkList->dataChanged(index, index, {LinkList::X2, LinkList::Y2, LinkList::Path});
    }
    emit itemRowsChanged();
}

void CanvasModel::refreshPorts(const QString &nodeId) {
    const int r = rowOf(nodeId);
    if (r >= 0)
        emitNodeChanged(r, {NodeList::Inputs, NodeList::Outputs});
}

void CanvasModel::emitNodeChanged(int row, const QList<int> &roles) {
    const QModelIndex index = m_nodeList->index(row, 0);
    emit m_nodeList->dataChanged(index, index, roles);
}

void CanvasModel::beginLinkDrag(const QString &node, const QString &port, bool output, int item) {
    const Port *p = findPort(node, port, output);
    if (!p)
        return;
    if (!m_drag.isEmpty())
        endLinkDrag();
    // Picking a link up and putting it down is one edit.
    beginEdit();
    m_dragOpen = true;
    m_dragRow = {};
    QString startNode = node, startPort = port;
    bool startOutput = output;
    if (!output && !(p->type && p->type->list)) {
        const Node &picked = m_document.graph.nodes.value(node);
        const InputValue value = picked.inputs.value(port);
        if (value.kind() == InputValue::Kind::Link && findPort(value.from().node, value.from().port, true)) {
            // Pick the link up: the drag goes on from its source.
            startNode = value.from().node;
            startPort = value.from().port;
            startOutput = true;
            // From a row's key the row's other values wait to go where the link is put down.
            const NodeType *type = m_registry ? m_registry->nodeTypeFor(picked.type, picked.version.major) : nullptr;
            if (const std::optional<RowInput> at = type ? type->rowInput(port) : std::nullopt; at && at->item == 0) {
                m_dragRow.node = node;
                m_dragRow.repeat = at->repeat;
                const QList<InputSpec> &items = type->repeats.at(at->repeat).items;
                for (int item = 1; item < items.size(); ++item)
                    if (const InputValue other = picked.inputs.value(NodeType::rowInputName(items.at(item).name, at->row));
                        !other.isEmpty())
                        m_dragRow.values.append({item, other});
            }
            const QScopedValueRollback<bool> own(m_gestureEditing, true);
            disconnectInput(node, port);
        }
    } else if (!output && item >= 0) {
        // An item's socket of a list input: that item's link is picked up, and put down where the drop says (12.6).
        const InputValue value = m_document.graph.nodes.value(node).inputs.value(port);
        const QList<InputValue> items = value.kind() == InputValue::Kind::List ? value.items() : QList<InputValue>{value};
        if (item < items.size() && items.at(item).kind() == InputValue::Kind::Link
            && findPort(items.at(item).from().node, items.at(item).from().port, true)) {
            startNode = items.at(item).from().node;
            startPort = items.at(item).from().port;
            startOutput = true;
            const QScopedValueRollback<bool> own(m_gestureEditing, true);
            disconnectInput(node, port, item);
        }
    }
    const Port *start = findPort(startNode, startPort, startOutput);
    const NodeRow &row = m_rows[size_t(rowOf(startNode))];
    // From an output of A, a target that A already reads from closes a cycle; from an input
    // of B, a source that already reads from B does.
    m_dragUnreachable = startOutput ? upstreamOf(startNode) : downstreamOf(startNode);
    m_drag = {{"node", startNode},
              {"port", startPort},
              {"output", startOutput},
              {"color", portColor(startNode, *start)},
              {"x", row.pos.x() + (startOutput ? row.shownWidth() : 0)},
              {"y", row.pos.y() + start->y}};
    emit linkDragChanged();
}

QString CanvasModel::dragProblem(const QString &node, const QString &port, bool output, bool styled) const {
    if (m_drag.isEmpty())
        return {};
    const bool fromOutput = m_drag.value("output").toBool();
    if (output == fromOutput)
        return fromOutput ? tr("Connect an output to an input.") : tr("Connect an input to an output.");
    // Links being moved (Shift+drag): the output must feed every input they lead to.
    for (const QVariant &target : m_drag.value("targets").toList()) {
        const QVariantMap t = target.toMap();
        if (const QString why = problem(node, port, t.value("node").toString(), t.value("port").toString(), true, styled);
            !why.isEmpty())
            return why;
    }
    const QString dragNode = m_drag.value("node").toString(), dragPort = m_drag.value("port").toString();
    return fromOutput ? problem(dragNode, dragPort, node, port, true, styled)
                      : problem(node, port, dragNode, dragPort, true, styled);
}

QVariantList CanvasModel::dropTargets(const QString &node) const {
    const int r = rowOf(node);
    if (m_drag.isEmpty() || r < 0 || node == m_drag.value("node").toString())
        return {};
    const bool toInputs = m_drag.value("output").toBool();
    const NodeRow &row = m_rows[size_t(r)];
    QVariantList free, taken;
    for (const Port &port : toInputs ? row.inputs : row.outputs) {
        if (!dragProblem(node, port.name, !toInputs).isEmpty())
            continue;
        // An output feeds any number of inputs; an input with a link would lose it.
        const bool open = !toInputs || !isWired(node, port.name, false);
        (open ? free : taken) << QVariantMap{
            {"port", port.name}, {"label", port.label}, {"output", !toInputs}, {"free", open}};
    }
    return free + taken;
}

bool CanvasModel::endLinkDrag(const QString &node, const QString &port, bool output, int item) {
    if (m_drag.isEmpty())
        return false;
    const bool fromOutput = m_drag.value("output").toBool();
    const QString dragNode = m_drag.value("node").toString(), dragPort = m_drag.value("port").toString();
    const QVariantList targets = m_drag.value("targets").toList();
    const bool allowed = !node.isEmpty() && output != fromOutput && dragProblem(node, port, output).isEmpty();
    const QVariantMap source = m_drag.value("source").toMap();
    m_drag.clear();
    m_dragUnreachable.clear();
    emit linkDragChanged();
    const QScopedValueRollback<bool> own(m_gestureEditing, m_dragOpen); // putting it down is the drag's edit
    bool connected = false;
    if (!targets.isEmpty()) {
        // Moving an output's links: each one now comes from the new output.
        if (allowed) {
            const PortRef old{source.value("node").toString(), source.value("port").toString()};
            Document document = this->scopeDocument();
            for (const QVariant &target : targets) {
                const QVariantMap t = target.toMap();
                Node &into = document.graph.nodes[t.value("node").toString()];
                const QString input = t.value("port").toString();
                const InputValue value = into.inputs.value(input);
                const InputValue link = InputValue::link({node, port});
                if (value.kind() == InputValue::Kind::Link && value.from() == old) {
                    into.inputs.insert(input, link);
                } else if (value.kind() == InputValue::Kind::List) {
                    QList<InputValue> items = value.items();
                    for (InputValue &each : items)
                        if (each.kind() == InputValue::Kind::Link && each.from() == old)
                            each = link;
                    into.inputs.insert(input, InputValue::list(items));
                }
            }
            commit(document, tr("Move links"));
            connected = true;
        }
    } else if (allowed) {
        // A row's link put down on the empty key of a row of the same repeat: its values come along.
        const DragRow carried = std::exchange(m_dragRow, {});
        const NodeType *type = m_registry && fromOutput && carried.node == node && !carried.values.isEmpty()
                                   ? m_registry->nodeTypeFor(m_document.graph.nodes.value(node).type,
                                                             m_document.graph.nodes.value(node).version.major)
                                   : nullptr;
        const std::optional<RowInput> at = type ? type->rowInput(port) : std::nullopt;
        const bool carry = at && at->item == 0 && at->repeat == carried.repeat
                           && m_document.graph.nodes.value(node).inputs.value(port).isEmpty();
        connected = fromOutput ? connectPorts(dragNode, dragPort, node, port, item) : connectPorts(node, port, dragNode, dragPort);
        if (connected && carry) {
            Document document = this->scopeDocument();
            Node &into = document.graph.nodes[node];
            const QList<InputSpec> &items = type->repeats.at(at->repeat).items;
            for (const auto &[item, value] : carried.values)
                if (const QString name = NodeType::rowInputName(items.at(item).name, at->row); !into.inputs.contains(name))
                    into.inputs.insert(name, value);
            commit(document, tr("Connect"));
        }
    }
    m_dragRow = {};
    if (m_dragOpen) {
        m_dragOpen = false;
        endEdit(connected ? tr("Connect") : tr("Disconnect"));
    }
    return connected;
}

void CanvasModel::beginLinksMove(const QString &node, const QString &output) {
    if (!findPort(node, output, true))
        return;
    QVariantList targets;
    for (const LinkRow &link : m_links)
        if (link.from.node == node && link.from.port == output)
            targets.append(QVariantMap{{"node", link.toNode}, {"port", link.toInput}, {"item", link.item}});
    if (targets.isEmpty()) {
        beginLinkDrag(node, output, true);
        return;
    }
    if (!m_drag.isEmpty())
        endLinkDrag();
    beginEdit();
    m_dragOpen = true;
    // The drag holds the inputs' ends, so it looks for an output, and an output downstream
    // of any of them would close a cycle.
    m_dragUnreachable.clear();
    for (const QVariant &target : targets)
        m_dragUnreachable.unite(downstreamOf(target.toMap().value("node").toString()));
    const QVariantMap first = targets.first().toMap();
    const QString toNode = first.value("node").toString(), toInput = first.value("port").toString();
    const NodeRow &row = m_rows[size_t(rowOf(toNode))];
    const Port *in = findPort(toNode, toInput, false);
    const Port *out = findPort(node, output, true);
    m_drag = {{"node", toNode},
              {"port", toInput},
              {"output", false},
              {"color", portColor(node, *out)},
              {"x", row.pos.x()},
              {"y", row.pos.y() + (in ? in->y : 0)},
              {"targets", targets},
              {"source", QVariantMap{{"node", node}, {"port", output}}}};
    emit linkDragChanged();
}

bool CanvasModel::disconnectPort(const QString &nodeId, const QString &port, bool output) {
    if (!findPort(nodeId, port, output))
        return false;
    if (!output)
        return disconnectInput(nodeId, port);
    const PortRef source{nodeId, port};
    Document document = this->scopeDocument();
    bool any = false;
    for (Node &node : document.graph.nodes)
        any |= stripLinks(node, [&](const PortRef &from) { return from == source; });
    if (any)
        commit(document, tr("Disconnect"));
    return any;
}

// --- hit tests ---------------------------------------------------------------

// The cards as the stacking module reads them (card_stack.h), by row.
fugue::cardstack::Cards CanvasModel::cardShapes() const {
    fugue::cardstack::Cards cards;
    cards.reserve(m_rows.size());
    for (const NodeRow &row : m_rows) {
        fugue::cardstack::Card card;
        card.body = QRectF(row.pos, QSizeF(row.shownWidth(), row.height));
        card.frame = QRectF(row.pos, QSizeF(row.width, row.height));
        if (const auto chip = m_errorChips.constFind(row.id); chip != m_errorChips.constEnd() && chip->height() > 0)
            card.chip = QRectF(row.pos + chip->topLeft(), QSizeF(row.shownWidth(), chip->height()));
        card.stack = m_stack.value(row.id, 0);
        card.collapsed = row.collapsed;
        cards.push_back(card);
    }
    return cards;
}

int CanvasModel::topRowAt(const QPointF &at) const {
    return fugue::cardstack::topAt(cardShapes(), at);
}

void CanvasModel::setErrorChip(const QString &node, qreal y, qreal height) {
    if (height <= 0) {
        m_errorChips.remove(node);
        return;
    }
    m_errorChips.insert(node, QRectF(0, y, 0, height));
}

QString CanvasModel::cardOwnerAt(qreal x, qreal y) const {
    const int top = fugue::cardstack::ownerAt(cardShapes(), QPointF(x, y));
    return top < 0 ? QString() : m_rows[size_t(top)].id;
}

bool CanvasModel::cardOnTopAt(const QString &node, qreal x, qreal y) const {
    return !node.isEmpty() && cardOwnerAt(x, y) == node;
}

QVariantMap CanvasModel::portAt(qreal x, qreal y, qreal radius) const {
    const QPointF at(x, y);
    QVariantMap best;
    qreal bestDistance = radius;
    const fugue::cardstack::Cards cards = cardShapes();
    // The card the pointer is on, and whether it is on that card's resize corner (at full detail), a square as the canvas's.
    const int overPointer = fugue::cardstack::topAt(cards, at);
    const bool onCorner = m_itemRows && !fugue::cardstack::cornerAt(cards, at, std::max(4 * unit(), 1.2 * radius)).isEmpty();
    for (int i = 0; i < int(m_rows.size()); ++i) {
        const NodeRow &row = m_rows[size_t(i)];
        // A port is not there to find where a card on top covers it, nor from the resize corner of such a card.
        const auto hidden = [&](const QPointF &port) { return fugue::cardstack::portHidden(cards, i, port, onCorner, overPointer); };
        if (row.collapsed || !QRectF(row.pos, QSizeF(row.width, row.height)).adjusted(-radius, 0, radius, 0).contains(at))
            continue;
        for (const bool output : {false, true}) {
            for (const Port &port : output ? row.outputs : row.inputs) {
                const QPointF p = row.pos + QPointF(output ? row.shownWidth() : 0, port.y);
                const qreal d = QLineF(p, at).length();
                if (d <= bestDistance && !hidden(p)) {
                    bestDistance = d;
                    best = {{"node", row.id}, {"port", port.name}, {"output", output},
                            {"x", p.x()},       {"y", p.y()},          {"shape", shape(port.type, port.kind)}, {"role", port.role}};
                }
                // A list input's linked items each have a socket on their row (12.6): pressing one picks that item's link up.
                if (output || !showsItems(port))
                    continue;
                for (int k = 0; k < int(port.items.size()); ++k) {
                    const QPointF q = row.pos + QPointF(0, itemY(port, k));
                    const qreal e = QLineF(q, at).length();
                    if (port.items[size_t(k)].linked && e <= bestDistance && !hidden(q)) {
                        bestDistance = e;
                        best = {{"node", row.id}, {"port", port.name}, {"output", false}, {"x", q.x()}, {"y", q.y()},
                                {"shape", shape(port.type, port.kind)}, {"role", port.role}, {"item", k}};
                    }
                }
            }
        }
    }
    // Filled or hollow: the drag's target ring fits the mark (docs/canvas-look.md 5).
    if (!best.isEmpty())
        best.insert("wired", isWired(best.value("node").toString(), best.value("port").toString(),
                                     best.value("output").toBool()));
    return best;
}

bool CanvasModel::cardUnderAt(qreal x, qreal y) const {
    return fugue::cardstack::countAt(cardShapes(), QPointF(x, y)) > 1;
}

bool CanvasModel::drawnAbove(const QString &a, const QString &b) const {
    const int ra = rowOf(a), rb = rowOf(b);
    return ra >= 0 && rb >= 0 && fugue::cardstack::above(cardShapes(), ra, rb);
}

bool CanvasModel::takesPointer(QQuickItem *item, const QPointF &scene) const {
    if (!item || !item->isVisible() || !item->isEnabled())
        return false;
    const bool inside = item->contains(item->mapFromScene(scene));
    // Of a text that scrolls in its slot (Thumbnail's) only the bar takes a press: one on its words is the canvas's.
    const bool words = item->objectName() == QLatin1String("textScroller");
    if (inside && !words) {
        // A plain Item takes mouse buttons only because a pointer handler on it asked (any handler, a HoverHandler too: a card's
        // rows each have one for their hover help), so such an item is judged by its handlers below, never by the buttons (#957).
        if (item->acceptedMouseButtons()) {
            // Also a Rectangle or an Image (Thumbnail's info chip): the same, they only paint.
            const QMetaObject *base = item->metaObject();
            while (base && std::strstr(base->className(), "_QML_"))
                base = base->superClass();
            const QByteArrayView name = base ? QByteArrayView(base->className()) : QByteArrayView();
            if (name != "QQuickItem" && name != "QQuickRectangle" && name != "QQuickImage")
                return true;
        }
        for (const QObject *child : item->children())
            if (child->inherits("QQuickPointerHandler") && !child->inherits("QQuickHoverHandler") && child->property("enabled").toBool())
                return true;
    } else if (!inside && item->clip()) {
        return false;
    }
    const QList<QQuickItem *> children = item->childItems();
    return std::any_of(children.begin(), children.end(), [&](QQuickItem *child) {
        return (!words || child->objectName() == QLatin1String("fugueScrollBar")) && takesPointer(child, scene);
    });
}

QQuickItem *CanvasModel::wheelTargetAt(QQuickItem *item, const QPointF &scene) const {
    if (!item || !item->isVisible())
        return nullptr;
    const bool inside = item->contains(item->mapFromScene(scene));
    const QList<QQuickItem *> children = item->childItems();
    if (inside && item->objectName() == QLatin1String("textScroller")) {
        const auto bar = std::find_if(children.begin(), children.end(),
                                      [](const QQuickItem *child) { return child->objectName() == QLatin1String("fugueScrollBar"); });
        return bar == children.end() ? nullptr : *bar;
    }
    if (const QVariant own = item->property("ownWheel"); inside && own.isValid() && !own.toBool())
        return item;
    if (!inside && item->clip())
        return nullptr;
    for (QQuickItem *child : children)
        if (QQuickItem *target = wheelTargetAt(child, scene))
            return target;
    return nullptr;
}

QVariantMap CanvasModel::inputRowAt(qreal x, qreal y) const {
    const QString id = nodeAt(x, y);
    for (const NodeRow &row : m_rows) {
        if (row.id != id || row.collapsed)
            continue;
        for (const Port &port : row.inputs)
            if (port.widget && !port.hidden && !port.notUsed && y >= row.pos.y() + port.rowTop && y < row.pos.y() + port.rowTop + port.rowHeight)
                return {{"node", id}, {"input", port.name}, {"label", port.label}};
    }
    return {};
}

QRectF CanvasModel::inputRowRect(const QString &node, const QString &input) const {
    for (const NodeRow &row : m_rows) {
        if (row.id != node || row.collapsed)
            continue;
        for (const Port &port : row.inputs)
            if (port.name == input && !port.hidden && !port.notUsed && port.rowHeight > 0)
                return QRectF(row.pos.x(), row.pos.y() + port.rowTop, row.width, port.rowHeight);
    }
    return {};
}

QString CanvasModel::nodeAt(qreal x, qreal y) const {
    const int top = topRowAt(QPointF(x, y));
    return top < 0 ? QString() : m_rows[size_t(top)].id;
}

QVariantMap CanvasModel::linkAt(qreal x, qreal y, qreal radius) const {
    if (m_linksHidden) // `L`: no wire and no tag is there to find (hover, a click, the context menu)
        return {};
    const QPointF p(x, y);
    QVariantMap best;
    qreal bestDistance = radius;
    auto describe = [&](int i) {
        const LinkRow &link = m_links[size_t(i)];
        const QPointF mid = at(link.curves[link.curves.size() / 2], link.curves.size() % 2 ? 0.5 : 0.0);
        return QVariantMap{{"row", i},          {"fromNode", link.from.node}, {"fromPort", link.from.port},
                           {"toNode", link.toNode}, {"toPort", link.toInput}, {"item", link.item},
                           {"midX", mid.x()},   {"midY", mid.y()}, {"rows", QVariantList{i}}};
    };
    // A tag (a tagged link drawn as a stub, 8.4) is found by its stub and title, which a wire does not cover. Where the areas of two
    // rows' tags overlap (zoomed out, the rows are closer than the 20 px), the nearer line wins.
    refreshTags();
    const linktags::Mark *tag = nullptr;
    for (const linktags::Mark &mark : std::as_const(m_tagPlaced))
        if (mark.hit.contains(p) && mark.end.row >= 0 && mark.end.row < int(m_links.size()) && !m_links[size_t(mark.end.row)].curves.empty()
            && (!tag || std::abs(mark.end.port.y() - y) < std::abs(tag->end.port.y() - y)))
            tag = &mark;
    if (tag) {
        QVariantMap found = describe(tag->end.row);
        QVariantList rows;
        for (const int row : tag->end.rows)
            rows << row;
        const LinkRow &link = m_links[size_t(tag->end.row)];
        found.insert("rows", rows);
        found.insert("mark", tag->end.key);
        // The port the tag is at: J goes along its link from there.
        found.insert("stub", tag->end.source ? QVariantMap{{"node", link.from.node}, {"port", link.from.port}, {"output", true}}
                                             : QVariantMap{{"node", link.toNode}, {"port", link.toInput}, {"output", false}, {"item", link.item}});
        return found;
    }
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        if (link.curves.empty() || !link.bounds.adjusted(-radius, -radius, radius, radius).contains(p) || !linkDrawnReal(link))
            continue;
        for (const auto &curve : link.curves) {
            QPointF previous = curve[0];
            for (int step = 1; step <= 16; ++step) {
                const QPointF next = at(curve, step / 16.0);
                const qreal d = distanceToSegment(p, previous, next);
                if (d <= bestDistance) {
                    bestDistance = d;
                    best = describe(i);
                }
                previous = next;
            }
        }
    }
    return best;
}

QStringList CanvasModel::nodesIn(const QRectF &rect) const {
    QStringList ids;
    const QRectF area = rect.normalized();
    for (const NodeRow &row : m_rows)
        if (area.intersects(QRectF(row.pos, QSizeF(row.shownWidth(), row.height))))
            ids << row.id;
    return ids;
}

// --- nodes -------------------------------------------------------------------

namespace {

// A fixed seed a new node starts on: random within the input's bounds and 2^53 - 1 (2.1),
// as WidgetEdit's randomize picks.
double newFixedSeed(const InputSpec &spec) {
    constexpr double maxSeed = 9007199254740991.0;
    const double low = std::max(0.0, spec.min.value_or(0)), high = std::min(maxSeed, spec.max.value_or(maxSeed));
    if (high <= low)
        return low;
    return low + double(QRandomGenerator::global()->bounded(quint64(high - low) + 1));
}

} // namespace

QString CanvasModel::addNode(const QString &typeId, qreal x, qreal y) {
    const QString id = placeNode(typeId, x, y);
    if (!id.isEmpty())
        m_search->noteAdded(typeId);
    return id;
}

QString CanvasModel::placeNode(const QString &typeId, qreal x, qreal y) {
    // A group of the library the workflow does not hold yet: its definition comes in with it,
    // as a paste of one instance does (nested groups that clash get new ids), so the workflow
    // never depends on the library to open (5.3).
    if (const NodeType *type = m_registry ? m_registry->nodeType(typeId) : nullptr;
        type && type->runtime.value("kind") == QLatin1String("group") && !m_document.group(typeId)) {
        const Result<Document> file = loadLibraryGroup(*type);
        if (!file) {
            m_groups->setProblem(file.error().message);
            return {};
        }
        Document copy = *file;
        Node node;
        node.type = typeId;
        node.version = copy.group(typeId)->version;
        copy.graph.nodes.insert(QStringLiteral("g"), node);
        copy.layout.insert("nodes", QJsonObject{{"g", QJsonObject{{"pos", QJsonArray{0, 0}}}}});
        const QStringList added = insertCopy(copy, QPointF(x, y), false, tr("Add node"), nullptr);
        return added.value(0);
    }
    // A group of this workflow: one more instance of its definition (5.3), unless the level
    // shown is inside it.
    if (const GroupDefinition *group = m_document.group(typeId)) {
        if (!canHoldGroup(m_document, typeId)) {
            m_groups->setProblem(tr("A group cannot hold itself: %1 holds the group shown.")
                                .arg(group->name.isEmpty() ? typeId : group->name));
            return {};
        }
        Document document = scopeDocument();
        const QString id = newNodeId(document.graph.nodes);
        Node node;
        node.type = typeId;
        node.version = group->version;
        document.graph.nodes.insert(id, node);
        QJsonObject layoutNodes = document.layout.value("nodes").toObject();
        layoutNodes.insert(id, QJsonObject{{"pos", QJsonArray{x, y}}});
        document.layout.insert("nodes", layoutNodes);
        commit(document, tr("Add node"));
        return id;
    }
    const NodeType *type = m_registry ? m_registry->nodeType(typeId) : nullptr;
    if (!type)
        return {};
    Document document = this->scopeDocument();
    const QString id = newNodeId(document.graph.nodes);
    Node node;
    node.type = type->id;
    node.version = type->version;
    // A seed starts on randomize, as ComfyUI's do: each run makes a new picture. The
    // manifest's own default (what the CLI and agents get) stays a number (spec Appendix A).
    // With new_seed "fixed" it starts on a random number that stays.
    for (const InputSpec &input : type->inputs) {
        if (input.widget() == QLatin1String("seed")) {
            node.inputs.insert(input.name, m_newSeed == QLatin1String("fixed")
                                               ? InputValue::literal(newFixedSeed(input))
                                               : InputValue::autoRandom());
        } else if (input.name == QLatin1String("embed") && input.choices && input.choices->contains(m_newEmbed)
                   && QJsonValue(m_newEmbed) != input.defaultValue) {
            node.inputs.insert(input.name, InputValue::literal(m_newEmbed));
        }
    }
    document.graph.nodes.insert(id, node);
    QJsonObject layoutNodes = document.layout.value("nodes").toObject();
    layoutNodes.insert(id, QJsonObject{{"pos", QJsonArray{x, y}}});
    document.layout.insert("nodes", layoutNodes);
    commit(document, tr("Add node"));
    return id;
}

void CanvasModel::setNewNodeOptions(const QString &seed, const QString &embed) {
    m_newSeed = seed;
    m_newEmbed = embed;
}

std::pair<qreal, qreal> CanvasModel::pinnedSize(const QJsonObject &entry) const {
    const QJsonArray size = entry.value("size").toArray();
    const qreal w = size.at(0).toDouble(), h = size.at(1).toDouble();
    return {w > 0 ? std::clamp(w, minWidth(), maxWidth()) : 0, std::max(0.0, h)};
}

// --- resizing (#49) ----------------------------------------------------------------

QVariantMap CanvasModel::resizeCornerAt(qreal x, qreal y, qreal size) const {
    int row = -1;
    const QString corner = fugue::cardstack::cornerAt(cardShapes(), QPointF(x, y), size, &row);
    if (corner.isEmpty())
        return {};
    return {{"node", m_rows[size_t(row)].id}, {"corner", corner}};
}

void CanvasModel::beginResize(const QString &node, const QString &corner) {
    if (m_resizeOpen)
        endResize();
    const int r = rowOf(node);
    if (r < 0)
        return;
    beginEdit();
    m_resizeOpen = true;
    m_resizeFrame.clear();
    const NodeRow &row = m_rows[size_t(r)];
    m_resizeNode = node;
    m_resizeWest = corner.endsWith('w');
    m_resizeNorth = corner.startsWith('n');
    m_resizeStart = QRectF(row.pos, QSizeF(row.width, row.height));
    m_resizeWasSized = row.sized;
    m_resizeWasWidth = row.width;
    m_resizeWasHeight = row.pinnedHeight;
}

void CanvasModel::resizeBy(qreal dx, qreal dy) {
    if (!m_resizeFrame.isEmpty()) {
        resizeFrameBy(dx, dy);
        return;
    }
    const int r = rowOf(m_resizeNode);
    if (!m_resizeOpen || r < 0)
        return;
    NodeRow &row = m_rows[size_t(r)];
    if (dx == 0 && dy == 0) {
        row.sized = m_resizeWasSized;
        row.width = m_resizeWasWidth;
        row.pinnedHeight = m_resizeWasHeight;
    } else {
        row.sized = true;
        row.width = std::round(std::clamp(m_resizeStart.width() + (m_resizeWest ? -dx : dx), minWidth(), maxWidth()));
        row.pinnedHeight = std::round(m_resizeStart.height() + (m_resizeNorth ? -dy : dy) - footerGrowth(row));
    }
    row.pinnedOver = 0; // pinned over the content as it is now
    relayOut(r, {}, true);
    if (row.pinnedHeight > 0)
        row.pinnedHeight = std::round(row.height - footerGrowth(row)); // never stored below what the content needs; without the footer's band
    // The opposite corner stays where it was, whatever size the limits allowed.
    const QPointF pos(m_resizeWest ? m_resizeStart.right() - row.width : m_resizeStart.x(),
                      m_resizeNorth ? m_resizeStart.bottom() - row.height : m_resizeStart.y());
    if (pos != row.pos) {
        row.pos = pos;
        emitNodeChanged(r, {NodeList::X, NodeList::Y});
        refreshLinksOf(row.id);
    }
}

void CanvasModel::endResize() {
    if (!m_resizeOpen)
        return;
    if (!m_resizeFrame.isEmpty()) {
        endFrameResize();
        return;
    }
    m_resizeOpen = false;
    endEdit(tr("Resize"));
}

bool CanvasModel::autoSize(const QString &node) {
    const int r = rowOf(node);
    if (r < 0 || (!m_rows[size_t(r)].sized && m_rows[size_t(r)].pinnedHeight <= 0))
        return false;
    beginEdit();
    NodeRow &row = m_rows[size_t(r)];
    row.sized = false;
    row.pinnedHeight = 0;
    relayOut(r, {}, true);
    endEdit(tr("Auto size"));
    return true;
}

void CanvasModel::beginMove(const QString &node) {
    if (m_moveOpen)
        endMove();
    m_moving.clear();
    m_moveStart.clear();
    if (rowOf(node) < 0)
        return;
    // The whole drag is one edit, however many steps it takes.
    beginEdit();
    m_moveOpen = true;
    startMoving(m_selected.contains(node) ? selectedIds() : QStringList{node});
    raise(node);
}

QStringList CanvasModel::startMoving(const QStringList &ids) {
    QStringList pinned;
    for (const QString &id : ids) {
        if (m_rows[size_t(rowOf(id))].pinned && !m_cloneOpen) { // a clone's drag places the copy, pinned or not
            pinned << id; // pinned in place (#55)
            continue;
        }
        m_moving << id;
        m_moveStart.push_back(m_rows[size_t(rowOf(id))].pos);
    }
    return pinned;
}

void CanvasModel::moveBy(qreal dx, qreal dy) {
    QSet<int> links;
    for (int i = 0; i < m_moving.size(); ++i) {
        const int r = rowOf(m_moving[i]);
        if (r < 0)
            continue;
        m_rows[size_t(r)].pos = m_moveStart[size_t(i)] + QPointF(dx, dy);
        emitNodeChanged(r, {NodeList::X, NodeList::Y});
        for (const int l : m_linksOf.value(m_moving[i]))
            links.insert(l);
    }
    for (const int l : links) {
        refreshLinkEnds(l);
        const QModelIndex index = m_linkList->index(l, 0);
        emit m_linkList->dataChanged(index, index,
                                     {LinkList::X1, LinkList::Y1, LinkList::X2, LinkList::Y2, LinkList::Path});
    }
    if (!m_movingFrames.isEmpty()) {
        // The Frames a Frame move carries (beginFrameMove) go along, whole units.
        QJsonArray frames = m_document.layout.value("frames").toArray();
        for (qsizetype i = 0; i < frames.size(); ++i) {
            QJsonObject frame = frames.at(i).toObject();
            const qsizetype at = m_movingFrames.indexOf(frame.value("id").toString());
            if (at < 0)
                continue;
            const QRectF rect = m_frameStart[size_t(at)].translated(dx, dy);
            frame.insert("rect", QJsonArray{qRound64(rect.x()), qRound64(rect.y()), qRound64(rect.width()),
                                            qRound64(rect.height())});
            frames.replace(i, frame);
        }
        m_document.layout.insert("frames", frames);
        emit framesChanged();
    }
    if (!m_movingNotes.isEmpty()) {
        // The notes the Frame held at the press go along by the same delta.
        QJsonArray comments = m_document.layout.value("comments").toArray();
        for (qsizetype i = 0; i < comments.size(); ++i) {
            QJsonObject note = comments.at(i).toObject();
            const qsizetype at = m_movingNotes.indexOf(note.value("id").toString());
            if (at < 0)
                continue;
            const QPointF to = m_noteStart[size_t(at)] + QPointF(dx, dy);
            note.insert("pos", QJsonArray{qRound64(to.x()), qRound64(to.y())});
            comments.replace(i, note);
        }
        m_document.layout.insert("comments", comments);
        emit framesChanged();
    }
    if (!m_movingPanels.isEmpty())
        movePanelsBy(dx, dy);
}

void CanvasModel::endMove(bool splice) {
    // Before what moves is forgotten, and inside the move's edit: one step, which an undo takes back with the position.
    const bool spliced = splice && m_moveOpen && m_moving.size() == 1 && applySplice(m_moving.first(), spliceForMove());
    m_movingPanels.clear();
    m_movingNotes.clear();
    m_noteStart.clear();
    if (!m_movingFrames.isEmpty() && !m_cloneOpen) {
        // Each Frame moved holds the moved nodes that are in it now. A cloned one keeps the members it was copied with.
        QJsonArray frames = m_document.layout.value("frames").toArray();
        for (qsizetype i = 0; i < frames.size(); ++i) {
            QJsonObject frame = frames.at(i).toObject();
            if (!m_movingFrames.contains(frame.value("id").toString()))
                continue;
            const QJsonArray r = frame.value("rect").toArray();
            const QRectF rect(r.at(0).toDouble(), r.at(1).toDouble(), r.at(2).toDouble(), r.at(3).toDouble());
            QJsonArray members;
            for (const QString &id : m_moving + m_pinnedMembers)
                if (const int row = rowOf(id); row >= 0
                    && rect.contains(QRectF(m_rows[size_t(row)].pos, QSizeF(m_rows[size_t(row)].shownWidth(),
                                                                            m_rows[size_t(row)].height)).center()))
                    members.append(id);
            frame.insert("nodes", members);
            frames.replace(i, frame);
        }
        m_document.layout.insert("frames", frames);
    }
    m_movingFrames.clear();
    m_frameStart.clear();
    m_pinnedMembers.clear();
    m_moving.clear();
    m_moveStart.clear();
    if (m_moveOpen) {
        m_moveOpen = false;
        endEdit(spliced ? tr("Insert node") : tr("Move"));
    }
    if (m_cloneOpen) {
        m_cloneOpen = false;
        endEdit(tr("Clone"));
    }
    emit moveEnded();
}

QPointF CanvasModel::position(const QString &node) const {
    const int r = rowOf(node);
    return r < 0 ? QPointF() : m_rows[size_t(r)].pos;
}

// A node that overlaps another comes to the front when it is selected or moved, as a click on it asks for.
void CanvasModel::raise(const QString &node) {
    const int r = rowOf(node);
    if (r < 0 || (m_stackTop > 0 && m_stack.value(node, 0) == m_stackTop))
        return;
    m_stack.insert(node, ++m_stackTop);
    emitNodeChanged(r, {NodeList::Stack});
}

void CanvasModel::select(const QStringList &ids, const QString &mode) {
    if (!m_keepNote && !m_selectedNote.isEmpty() && mode != QLatin1String("subtract"))
        setSelectedNote({});
    clearLinkSelection(); // a selection of nodes is not one of links
    const QSet<QString> before = m_selected;
    QSet<QString> given;
    for (const QString &id : ids)
        if (rowOf(id) >= 0)
            given.insert(id);
    if (mode == QLatin1String("add"))
        m_selected.unite(given);
    else if (mode == QLatin1String("subtract"))
        m_selected.subtract(given);
    else if (mode == QLatin1String("toggle"))
        for (const QString &id : given)
            m_selected.contains(id) ? void(m_selected.remove(id)) : void(m_selected.insert(id));
    else
        m_selected = given;
    const QSet<QString> changed = (before - m_selected) + (m_selected - before);
    for (const QString &id : changed)
        emitNodeChanged(rowOf(id), {NodeList::Selected});
    // The last node given and now selected is the one on top (a click on one of several that overlap).
    if (mode != QLatin1String("subtract"))
        for (const QString &id : ids)
            if (m_selected.contains(id))
                raise(id);
    if (!changed.isEmpty())
        emit selectionChanged();
}

QList<int> CanvasModel::linkRows(const QStringList &nodes) const {
    QList<int> rows;
    for (const QString &id : nodes)
        for (const int row : m_linksOf.value(id))
            if (!rows.contains(row))
                rows << row;
    std::sort(rows.begin(), rows.end());
    return rows;
}

void CanvasModel::setRunState(const QString &node, const QVariantMap &state) {
    const int r = rowOf(node);
    if (r < 0)
        return;
    RunInfo run;
    run.state = state.value("state").toString();
    run.progress = state.value("progress", -1).toReal();
    run.seconds = state.value("seconds", -1).toReal();
    run.error = state.value("error").toString();
    run.warnings = state.value("warnings").toStringList();
    run.thumbnail = state.value("thumbnail").toString();
    run.thumbnailAspect = state.value("thumbnailAspect", 1).toReal();
    run.thumbnailInfo = state.value("thumbnailInfo").toString();
    run.footer = state.value("footer").toStringList();
    run.footerTip = state.value("footerTip").toString();
    run.thumbnailFile = state.value("thumbnailFile").toString();
    run.thumbnailSize = state.value("thumbnailSize").toSizeF();
    run.thumbnailText = state.value("thumbnailText").toString();
    run.thumbnailId = state.value("thumbnailId").toString();
    run.thumbnailDim = state.value("thumbnailDim").toBool();
    run.thumbnailCrop = state.value("thumbnailCrop").toRectF();
    run.liveFrame = state.value("liveFrame").toString();
    run.liveAspect = state.value("liveAspect", 1).toReal();
    run.liveText = state.value("liveText").toString();
    run.liveStage = state.value("liveStage").toString();
    run.compare = state.value("compare").toMap();
    run.media = state.value("media").toMap();
    run.frameVideo = state.value("frameVideo").toMap();
    run.viewport = state.value("viewport").toMap();
    run.viewPhoto = state.value("viewPhoto").toString();
    run.viewRun = state.value("viewRun").toInt();
    run.values = state.value("values").toMap();
    run.texts = state.value("texts").toMap();
    run.textKey = state.value("textKey").toString();
    run.notice = state.value("notice").toString();
    run.runsOn = state.value("runsOn").toString();
    run.errorDetail = state.value("errorDetail").toString();
    run.errorPack = state.value("errorPack").toMap();
    run.items = state.value("items").toList();
    run.action = state.value("action").toMap();
    const RunInfo before = m_run.value(node);
    const bool stateChanged = before.state != run.state;
    const bool previewChanged = before.thumbnail.isEmpty() != run.thumbnail.isEmpty()
                                || before.thumbnailSize != run.thumbnailSize
                                || before.thumbnailAspect != run.thumbnailAspect;
    m_run.insert(node, run);
    relayOut(r, {NodeList::RunState, NodeList::Progress, NodeList::Seconds, NodeList::Error, NodeList::Warnings,
                 NodeList::Thumbnail, NodeList::ThumbnailInfo, NodeList::Footer, NodeList::FooterTip, NodeList::ThumbnailFile, NodeList::ThumbnailText, NodeList::ThumbnailDim, NodeList::ThumbnailCrop, NodeList::LiveFrame, NodeList::LiveAspect, NodeList::LiveText, NodeList::LiveStage,
                 NodeList::Compare, NodeList::Media, NodeList::FrameVideo, NodeList::Viewport, NodeList::Outputs, NodeList::Notice, NodeList::ErrorDetail, NodeList::ErrorPack, NodeList::RunsOn, NodeList::Items, NodeList::Item, NodeList::StripRect, NodeList::ActionRect, NodeList::Action});
    if (previewChanged)
        emit previewSizeChanged(node);
    if (!run.thumbnailId.isEmpty() && before.thumbnailId != run.thumbnailId && isCrop(node))
        cropSees(node, run.thumbnailId, run.thumbnailSize.toSize());
    if (!run.viewPhoto.isEmpty() && (before.viewPhoto != run.viewPhoto || before.viewRun != run.viewRun))
        viewSees(node, run.viewPhoto);
    if (stateChanged)
        emit runStateChanged(node);
}

QPair<QStringList, QString> CanvasModel::footerOf(const QString &node) const {
    const auto found = m_document.graph.nodes.constFind(node);
    const NodeMode mode = found != m_document.graph.nodes.cend() ? found->mode : NodeMode::Normal;
    // A bypassed or muted node does not run: its word is all there is to say (the header's mark is the glyph of it).
    if (mode == NodeMode::Bypass)
        return {{tr("Bypassed")}, tr("Bypassed: what it reads passes through to what it makes, and it does not run.")};
    if (mode == NodeMode::Mute)
        return {{tr("Muted")}, tr("Muted: it does not run, and the nodes that need its result are skipped.")};
    const auto run = m_run.constFind(node);
    return run == m_run.constEnd() ? QPair<QStringList, QString>{} : qMakePair(run->footer, run->footerTip);
}

int CanvasModel::itemCount(const QString &node) const {
    const auto run = m_run.constFind(node);
    return run == m_run.constEnd() || run->items.size() < 2 ? 0 : int(run->items.size());
}

int CanvasModel::itemChoice(const QString &node) const {
    return m_itemChoice.value(scopePath() + QLatin1Char('|') + node, 0);
}

int CanvasModel::item(const QString &node) const {
    const int count = itemCount(node);
    return count == 0 ? 0 : std::clamp(itemChoice(node), 0, count - 1);
}

void CanvasModel::setItem(const QString &node, int index) {
    const int r = rowOf(node);
    if (r < 0)
        return;
    const int count = itemCount(node);
    const int wanted = count == 0 ? std::max(0, index) : std::clamp(index, 0, count - 1);
    if (itemChoice(node) == wanted)
        return;
    m_itemChoice.insert(scopePath() + QLatin1Char('|') + node, wanted);
    emitNodeChanged(r, {NodeList::Item});
    emit itemChanged(node);
}

void CanvasModel::resetItem(const QString &node) {
    if (m_itemChoice.remove(scopePath() + QLatin1Char('|') + node) > 0) {
        const int r = rowOf(node);
        if (r >= 0)
            emitNodeChanged(r, {NodeList::Item});
    }
}

bool CanvasModel::canStepItem(int delta) const {
    const QStringList ids = selectedIds();
    if (ids.size() != 1)
        return false;
    const int count = itemCount(ids.first());
    const int now = item(ids.first());
    return count >= 2 && now + delta >= 0 && now + delta < count;
}

bool CanvasModel::stepItem(int delta) {
    if (!canStepItem(delta))
        return false;
    const QString node = selectedIds().first();
    setItem(node, item(node) + delta);
    return true;
}

void CanvasModel::setRunProgress(const QString &node, qreal progress) {
    const int r = rowOf(node);
    const auto run = m_run.find(node);
    if (r < 0 || run == m_run.end() || run->progress == progress)
        return;
    run->progress = progress;
    emitNodeChanged(r, {NodeList::Progress});
}

void CanvasModel::setLiveText(const QString &node, const QString &text, const QString &stage) {
    const int r = rowOf(node);
    const auto run = m_run.find(node);
    if (r < 0 || run == m_run.end() || (run->liveText == text && run->liveStage == stage))
        return;
    run->liveText = text;
    run->liveStage = stage;
    emitNodeChanged(r, {NodeList::LiveText, NodeList::LiveStage});
}

QRectF CanvasModel::nodeRect(const QString &node) const {
    const int r = rowOf(node);
    if (r < 0)
        return {};
    const NodeRow &row = m_rows[size_t(r)];
    return QRectF(row.pos, QSizeF(row.shownWidth(), row.height));
}

QString CanvasModel::nodeTitle(const QString &node) const {
    const int r = rowOf(node);
    return r < 0 ? QString() : m_rows[size_t(r)].title;
}

QString CanvasModel::nodeName(const QString &node) const {
    const int r = rowOf(node);
    if (r < 0)
        return {};
    const QString &title = m_rows[size_t(r)].title;
    const bool shared = std::any_of(m_rows.begin(), m_rows.end(), [&](const auto &row) { return row.id != node && row.title == title; });
    return shared ? tr("%1 (%2)").arg(title, node) : title;
}

bool CanvasModel::isCompare(const QString &node) const {
    return m_document.graph.nodes.value(node).type == QLatin1String("fugue/compare-images");
}

QString CanvasModel::selectedCompare() const {
    return m_selected.size() == 1 && isCompare(*m_selected.constBegin()) ? *m_selected.constBegin() : QString();
}

QVariantMap CanvasModel::compareView(const QString &node) const {
    // The node's widgets say how it starts: a Mode of A or B is the flip mode on that image.
    const fugue::Node &spec = m_document.graph.nodes.value(node);
    const auto literal = [&](const char *name) {
        const fugue::InputValue value = spec.inputs.value(QLatin1String(name));
        return value.kind() == fugue::InputValue::Kind::Literal ? value.literal() : QJsonValue();
    };
    const QString widgetMode = literal("mode").toString(QStringLiteral("slider"));
    const bool flipped = widgetMode == QLatin1String("a") || widgetMode == QLatin1String("b");
    QVariantMap view{{"mode", flipped ? QStringLiteral("flip") : widgetMode},
                     {"position", literal("position").toDouble(0.5)},
                     {"showB", widgetMode == QLatin1String("b")},
                     {"zoom", 1.0}, {"actual", false}, {"actualB", false}, {"centerX", 0.5}, {"centerY", 0.5}};
    const QVariantMap changed = m_compareView.value(node);
    for (auto it = changed.cbegin(); it != changed.cend(); ++it)
        view.insert(it.key(), it.value());
    return view;
}

void CanvasModel::setCompareView(const QString &node, const QVariantMap &changes) {
    const int r = rowOf(node);
    if (r < 0 || !isCompare(node))
        return;
    QVariantMap now = m_compareView.value(node);
    bool differs = false;
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        if (compareView(node).value(it.key()) != it.value())
            differs = true;
        now.insert(it.key(), it.value());
    }
    if (!differs)
        return;
    m_compareView.insert(node, now);
    emitNodeChanged(r, {NodeList::CompareView});
    emit compareViewChanged(node);
}

namespace {
QSizeF compareSizeOf(const QVariantMap &run, const char *which) {
    const QVariantMap p = run.value(QLatin1String(which)).toMap();
    return QSizeF(p.value("width").toDouble(), p.value("height").toDouble());
}
} // namespace

bool CanvasModel::compareStep(const QString &node, const QString &step) {
    if (!isCompare(node))
        return false;
    static const QStringList modes{"slider", "slider_horizontal", "side_by_side", "flip", "difference"};
    const QVariantMap view = compareView(node);
    const QString mode = view.value("mode").toString();
    if (step == QLatin1String("flip")) {
        // From another mode: the flip mode at A; in it, the other image.
        setCompareView(node, mode == QLatin1String("flip") ? QVariantMap{{"showB", !view.value("showB").toBool()}}
                                                            : QVariantMap{{"mode", "flip"}, {"showB", false}});
    } else if (step == QLatin1String("next-mode")) {
        setCompareView(node, {{"mode", modes.value((modes.indexOf(mode) + 1) % modes.size())}});
    } else if (step == QLatin1String("fit")) {
        setCompareView(node, {{"zoom", 1.0}, {"actual", false}, {"actualB", false}, {"centerX", 0.5}, {"centerY", 0.5}});
    } else if (step == QLatin1String("actual")) {
        // 100% of the larger picture; a second press toggles A and B when they differ (#420).
        const QVariantMap run = compareResult(node);
        const QSizeF a = compareSizeOf(run, "a"), b = compareSizeOf(run, "b");
        const compare::Actual next = compare::nextActual(a.width(), a.height(), b.width(), b.height(),
                                                          view.value("actual").toBool(), view.value("actualB").toBool());
        setCompareView(node, {{"actual", next.actual}, {"actualB", next.ofB}});
    } else {
        return false;
    }
    return true;
}

void CanvasModel::comparePeekBegin(const QString &node, const QPointF &imagePoint) {
    if (!isCompare(node) || m_comparePeek.contains(node))
        return;
    const QVariantMap view = compareView(node);
    QVariantMap before;
    for (const char *key : {"actual", "actualB", "zoom", "centerX", "centerY"})
        before.insert(QLatin1String(key), view.value(QLatin1String(key)));
    m_comparePeek.insert(node, before);
    const QVariantMap run = compareResult(node);
    const QSizeF a = compareSizeOf(run, "a"), b = compareSizeOf(run, "b");
    const compare::Actual target = compare::peekTarget(a.width(), a.height(), b.width(), b.height());
    QVariantMap changes{{"actual", target.actual}, {"actualB", target.ofB}};
    if (imagePoint.x() >= 0 && imagePoint.x() <= 1 && imagePoint.y() >= 0 && imagePoint.y() <= 1) {
        changes.insert("centerX", imagePoint.x());
        changes.insert("centerY", imagePoint.y());
    }
    setCompareView(node, changes);
}

void CanvasModel::comparePeekEnd(const QString &node, double heldMs) {
    const auto it = m_comparePeek.find(node);
    if (it == m_comparePeek.end())
        return;
    QVariantMap before = it.value();
    m_comparePeek.erase(it);
    if (compare::isTap(heldMs)) {
        // A tap is the `1` key from the view it had: its center stays.
        const QVariantMap run = compareResult(node);
        const QSizeF a = compareSizeOf(run, "a"), b = compareSizeOf(run, "b");
        const compare::Actual next = compare::nextActual(a.width(), a.height(), b.width(), b.height(),
                                                          before.value("actual").toBool(), before.value("actualB").toBool());
        before.insert("actual", next.actual);
        before.insert("actualB", next.ofB);
    }
    setCompareView(node, before);
}

QRectF CanvasModel::previewCrop(const QString &node) const {
    return m_run.value(node).thumbnailCrop;
}

QSizeF CanvasModel::previewSize(const QString &node) const {
    const auto run = m_run.constFind(node);
    return run == m_run.constEnd() || run->thumbnail.isEmpty() ? QSizeF() : run->thumbnailSize;
}

void CanvasModel::setRunStates(const QHash<QString, QVariantMap> &states) {
    const QStringList ids = m_run.keys();
    for (const QString &id : ids)
        if (!states.contains(id)) {
            setRunState(id, {});
            m_run.remove(id);
        }
    for (auto it = states.cbegin(); it != states.cend(); ++it)
        setRunState(it.key(), it.value());
}

void CanvasModel::clearRunState() {
    const QStringList ids = m_run.keys();
    for (const QString &id : ids)
        setRunState(id, {});
    m_run.clear();
}

QStringList CanvasModel::selectedIds() const {
    QStringList ids;
    for (const NodeRow &row : m_rows)
        if (m_selected.contains(row.id))
            ids << row.id;
    return ids;
}

void CanvasModel::reveal(const QString &node) {
    if (node.isEmpty() || rowOf(node) < 0)
        return;
    select({node});
    // Its header in the middle of the view, at the zoom the view has.
    const QPointF at = position(node) + QPointF(30 * unit(), 10 * unit());
    moveView(at.x(), at.y(), view().value("zoom", 1).toReal());
}

QString CanvasModel::textEditNode(const QString &target) const {
    const QString node = !target.isEmpty() ? target : selectedIds().size() == 1 ? selectedIds().first() : QString();
    return !node.isEmpty() && !m_widgets->textInputs(node).isEmpty() ? node : QString();
}
