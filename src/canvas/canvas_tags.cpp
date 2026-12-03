// Tagged links (docs/spec.md 4.5, docs/canvas-look.md 8.4): which links are tagged, the tag command, the link selection and the marks
// the window draws. The geometry and the collision rule are link_tags.cpp's; here the model hands it the ends and the nodes.

#include "canvas/canvas_model.h"

#include "canvas/link_tags.h"

#include <QFont>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QJsonObject>
#include <QMetaObject>

#include <algorithm>

using namespace fugue;

QString CanvasModel::linkKey(const LinkRow &link) {
    return link.toNode + '.' + link.toInput + (link.item >= 0 ? '#' + QString::number(link.item) : QString());
}

QString CanvasModel::linkIdentity(const LinkRow &link) {
    return link.from.node + '.' + link.from.port + QLatin1Char('>') + linkKey(link);
}

bool CanvasModel::isTagged(int row) const {
    return row >= 0 && row < int(m_links.size()) && m_links[size_t(row)].tagged;
}

int CanvasModel::taggedCount() const {
    return int(std::count_if(m_links.begin(), m_links.end(), [](const LinkRow &link) { return link.tagged; }));
}

int CanvasModel::linkRowInto(const QString &node, const QString &input, int item) const {
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        if (link.toNode == node && link.toInput == input && link.item == item)
            return i;
    }
    return -1;
}

// A tagged link is a stub until a node at either end, or the link, is selected, or Show tagged is on.
bool CanvasModel::linkDrawnReal(const LinkRow &link) const {
    return !link.tagged || m_showTagged || m_selected.contains(link.from.node) || m_selected.contains(link.toNode)
           || (!m_selectedLinks.isEmpty() && m_selectedLinks.contains(linkIdentity(link)));
}

void CanvasModel::refreshLinkDrawn() {
    bool changed = false;
    for (int i = 0; i < int(m_links.size()); ++i) {
        LinkRow &link = m_links[size_t(i)];
        if (!link.tagged)
            continue;
        const bool now = linkDrawnReal(link);
        if (now == link.drawn)
            continue;
        link.drawn = now;
        changed = true;
        const QModelIndex index = m_linkList->index(i, 0);
        emit m_linkList->dataChanged(index, index, {LinkList::Drawn});
    }
    if (changed)
        emit reroutesChanged(); // the reroute dots follow the wire's visibility
}

void CanvasModel::setShowTagged(bool shown) {
    if (shown == m_showTagged)
        return;
    m_showTagged = shown;
    emit showTaggedChanged();
    markTagsDirty();
}

// --- the link selection ------------------------------------------------------------------------------

void CanvasModel::selectLinks(const QList<int> &rows) {
    select({}, QStringLiteral("replace")); // clears the link selection too
    QStringList keys;
    for (const int row : rows)
        if (row >= 0 && row < int(m_links.size()))
            keys << linkIdentity(m_links[size_t(row)]);
    if (keys == m_selectedLinks)
        return;
    m_selectedLinks = keys;
    emit linkSelectionChanged();
    markTagsDirty();
    refreshLinkDrawn();
}

void CanvasModel::clearLinkSelection() {
    if (m_selectedLinks.isEmpty())
        return;
    m_selectedLinks.clear();
    emit linkSelectionChanged();
    markTagsDirty();
    refreshLinkDrawn();
}

void CanvasModel::pruneLinkSelection() {
    if (m_selectedLinks.isEmpty())
        return;
    QSet<QString> there;
    for (const LinkRow &link : m_links)
        there.insert(linkIdentity(link));
    const qsizetype before = m_selectedLinks.size();
    m_selectedLinks.erase(std::remove_if(m_selectedLinks.begin(), m_selectedLinks.end(), [&](const QString &key) { return !there.contains(key); }),
                          m_selectedLinks.end());
    if (m_selectedLinks.size() == before)
        return;
    emit linkSelectionChanged();
    markTagsDirty();
    refreshLinkDrawn();
}

QList<int> CanvasModel::linkSelectionRows() const {
    QList<int> rows;
    if (m_selectedLinks.isEmpty())
        return rows;
    for (int i = 0; i < int(m_links.size()); ++i)
        if (m_selectedLinks.contains(linkIdentity(m_links[size_t(i)])))
            rows << i;
    return rows;
}

// --- the Tag command ---------------------------------------------------------------------------------

QList<int> CanvasModel::tagTargets(const QVariantMap &target) const {
    // A context menu opened on a wire or a tag: that link, whatever is selected.
    QList<int> rows;
    for (const QVariant &row : target.value(QStringLiteral("links")).toList())
        if (const int at = row.toInt(); at >= 0 && at < int(m_links.size()))
            rows << at;
    if (!rows.isEmpty())
        return rows;
    rows = linkSelectionRows();
    if (!rows.isEmpty())
        return rows;
    for (int i = 0; i < int(m_links.size()); ++i)
        if (m_selected.contains(m_links[size_t(i)].from.node))
            rows << i;
    return rows;
}

bool CanvasModel::allTagged(const QList<int> &rows) const {
    return !rows.isEmpty() && std::all_of(rows.begin(), rows.end(), [this](int row) { return isTagged(row); });
}

bool CanvasModel::setTagged(const QList<int> &rows, bool tagged) {
    Document document = scopeDocument();
    QJsonObject links = document.layout.value("links").toObject();
    bool changed = false;
    for (const int row : rows) {
        if (row < 0 || row >= int(m_links.size()))
            continue;
        const QString key = linkKey(m_links[size_t(row)]);
        QJsonObject entry = links.value(key).toObject();
        if (entry.value("tag").toBool() == tagged)
            continue;
        changed = true;
        entry.remove("tag_inside"); // a group's face link that remembered which inner links were tagged: this is the user's say now
        if (tagged)
            entry.insert("tag", true);
        else
            entry.remove("tag");
        if (entry.isEmpty())
            links.remove(key);
        else
            links.insert(key, entry);
    }
    if (!changed)
        return false;
    if (links.isEmpty())
        document.layout.remove("links");
    else
        document.layout.insert("links", links);
    document.present.layout = true;
    commit(document, tagged ? tr("Tag links") : tr("Untag links"));
    return true;
}

bool CanvasModel::toggleTag(const QVariantMap &target) {
    const QList<int> rows = tagTargets(target);
    return !rows.isEmpty() && setTagged(rows, !allTagged(rows));
}

// --- the marks ---------------------------------------------------------------------------------------

void CanvasModel::connectTags() {
    // Anything that moves, names or selects what a mark stands for: worked out again once per pass of the event loop.
    const auto dirty = [this] { markTagsDirty(); };
    connect(m_nodeList, &QAbstractItemModel::dataChanged, this, dirty);
    connect(m_linkList, &QAbstractItemModel::dataChanged, this, dirty);
    connect(m_linkList, &QAbstractItemModel::rowsInserted, this, dirty);
    connect(m_linkList, &QAbstractItemModel::rowsRemoved, this, dirty);
    connect(m_linkList, &QAbstractItemModel::modelReset, this, dirty);
    // A node with no link, pasted or deleted next to a tag, still takes or gives back the room its title wants.
    connect(m_nodeList, &QAbstractItemModel::rowsInserted, this, dirty);
    connect(m_nodeList, &QAbstractItemModel::rowsRemoved, this, dirty);
    connect(m_nodeList, &QAbstractItemModel::modelReset, this, dirty);
    connect(this, &CanvasModel::selectionChanged, this, [this] {
        refreshLinkDrawn();
        markTagsDirty();
    });
    connect(this, &CanvasModel::showTaggedChanged, this, [this] { refreshLinkDrawn(); });
    connect(this, &CanvasModel::reroutesChanged, this, dirty);
    // The view: only its zoom and tier set what a mark is (the font, the room); a pan moves every mark with the world.
    connect(m_gesture, &CanvasGesture::viewChanged, this, [this] {
        if (m_gesture->tier() != m_tagTier || !qFuzzyCompare(m_gesture->zoom(), m_tagZoom))
            markTagsDirty();
    });
}

void CanvasModel::setTagFont(qreal px) {
    if (qFuzzyCompare(px, m_tagFont) || px <= 0)
        return;
    m_tagFont = px;
    emit tagFontChanged();
    markTagsDirty();
}

void CanvasModel::markTagsDirty() {
    m_tagsDirty = true;
    if (m_tagsPending)
        return;
    m_tagsPending = true;
    // Told once per pass: the list follows the new marks in place, and only the marks that changed are written to the window.
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_tagsPending = false;
            refreshTags();
            m_tagList->update(m_tagRows);
        },
        Qt::QueuedConnection);
}

const QList<TagRow> &CanvasModel::tagRows() const {
    refreshTags();
    return m_tagRows;
}

QVariantList CanvasModel::tagMarks() const {
    refreshTags();
    QVariantList marks;
    for (const TagRow &row : std::as_const(m_tagRows)) {
        QVariantList rows;
        for (const int link : row.rows)
            rows << link;
        marks.append(QVariantMap{{"id", row.id},         {"row", row.row},       {"rows", rows},          {"source", row.source},
                                 {"x", row.x},           {"y", row.y},           {"dir", row.dir},        {"color", row.color},
                                 {"title", row.title},   {"text", row.text},     {"fontPx", row.fontPx},  {"lineX", row.lineX},
                                 {"labelX", row.labelX}, {"labelWidth", row.labelWidth}, {"elided", row.elided}, {"name", row.name},
                                 {"hit", row.hit}});
    }
    return marks;
}

QString CanvasModel::tagName(const linktags::Mark &mark) const {
    const auto linkOf = [this](int row) -> const LinkRow * { return row >= 0 && row < int(m_links.size()) ? &m_links[size_t(row)] : nullptr; };
    const LinkRow *link = linkOf(mark.end.row);
    if (!link)
        return {};
    if (mark.end.rows.size() > 1)
        return tr("Tagged links from %1, %2 links").arg(mark.end.title).arg(mark.end.rows.size());
    QString input = link->toInput;
    if (const int r = rowOf(link->toNode); r >= 0)
        for (const Port &port : m_rows[size_t(r)].inputs)
            if (port.name == link->toInput && !port.label.isEmpty())
                input = port.label;
    if (link->item >= 0)
        input = itemLabel(link->toNode, link->toInput, link->item);
    return tr("Tagged link from %1 to %2, %3").arg(mark.end.title, nodeTitle(link->toNode), input);
}

void CanvasModel::refreshTags() const {
    if (!m_tagsDirty)
        return;
    m_tagsDirty = false;
    m_tagRows.clear();
    m_tagPlaced.clear();
    m_tagTier = m_gesture->tier();
    m_tagZoom = m_gesture->zoom();
    if (m_showTagged || m_tagTier != 0)
        return;

    // One end for each tagged link into a reader, and one for each output with a tagged link; an output with a link drawn as a
    // wire (a node at the other end is selected) loses its mark, as that wire leaves it.
    QList<linktags::End> ends;
    QHash<QString, int> source; // "node.port" -> the index in ends
    QSet<QString> real;         // outputs with a tagged link drawn as a wire
    for (int i = 0; i < int(m_links.size()); ++i) {
        const LinkRow &link = m_links[size_t(i)];
        if (!link.tagged)
            continue;
        const QString output = link.from.node + '.' + link.from.port;
        if (linkDrawnReal(link)) {
            real.insert(output);
            continue;
        }
        const QString title = nodeTitle(link.from.node);
        linktags::End in;
        in.source = false;
        in.port = link.b;
        in.title = title;
        in.row = i;
        in.rows = {i};
        in.key = QStringLiteral("t:") + linkKey(link);
        in.color = link.color;
        ends.append(in);
        if (const auto at = source.constFind(output); at != source.constEnd()) {
            ends[*at].rows.append(i);
            continue;
        }
        linktags::End out;
        out.source = true;
        out.port = link.a;
        out.title = title;
        out.row = i;
        out.rows = {i};
        out.key = QStringLiteral("s:") + output;
        out.color = link.color;
        source.insert(output, int(ends.size()));
        ends.append(out);
    }
    if (ends.isEmpty())
        return;
    ends.erase(std::remove_if(ends.begin(), ends.end(),
                              [&](const linktags::End &end) {
                                  return end.source && real.contains(end.key.mid(2));
                              }),
               ends.end());

    QList<QRectF> nodes;
    nodes.reserve(qsizetype(m_rows.size()));
    for (const NodeRow &row : m_rows)
        nodes.append(QRectF(row.pos, QSizeF(row.shownWidth(), row.height)));

    // The measures: one QFontMetricsF for each pixel size, and the widths and elisions of a title kept, while the application's font holds.
    TagText &cache = m_tagText;
    if (qGuiApp && QGuiApplication::font() != cache.base) {
        cache = TagText();
        cache.base = QGuiApplication::font();
    }
    constexpr int cacheLimit = 8192;
    if (cache.widths.size() > cacheLimit || cache.elisions.size() > cacheLimit) {
        cache.widths.clear();
        cache.elisions.clear();
    }
    const auto metrics = [&cache](qreal px) -> const QFontMetricsF & {
        const int size = std::max(1, qRound(px));
        auto at = cache.metrics.find(size);
        if (at == cache.metrics.end()) {
            QFont font = cache.base;
            font.setPixelSize(size);
            at = cache.metrics.insert(size, QFontMetricsF(font));
        }
        return at.value();
    };
    linktags::Text text;
    text.width = [&](const QString &title, qreal px) -> qreal {
        if (!qGuiApp)
            return title.size() * px * 0.55; // no window system: a model test's estimate
        const QString key = QString::number(qRound(px)) + QLatin1Char('\n') + title;
        if (const auto at = cache.widths.constFind(key); at != cache.widths.constEnd())
            return *at;
        return cache.widths.insert(key, metrics(px).horizontalAdvance(title)).value();
    };
    text.elide = [&](const QString &title, qreal px, qreal room) -> QString {
        const qreal fit = std::floor(room * 4) / 4; // the room a quarter pixel down: the same title in about the same room is one answer
        if (!qGuiApp) {
            const int chars = int(fit / (px * 0.55));
            if (chars >= title.size())
                return title;
            const int kept = std::max(0, chars - 1);
            return title.left((kept + 1) / 2) + QChar(0x2026) + title.right(kept / 2);
        }
        const QString key = QString::number(qRound(px)) + QLatin1Char('\n') + QString::number(fit) + QLatin1Char('\n') + title;
        if (const auto at = cache.elisions.constFind(key); at != cache.elisions.constEnd())
            return *at;
        return cache.elisions.insert(key, metrics(px).elidedText(title, Qt::ElideMiddle, fit)).value();
    };
    m_tagPlaced = linktags::place(ends, nodes, m_tagFont, m_gesture->zoom(), text);
    m_tagRows.reserve(m_tagPlaced.size());
    for (const linktags::Mark &mark : std::as_const(m_tagPlaced)) {
        TagRow row;
        row.id = mark.end.key;
        row.row = mark.end.row;
        row.rows = mark.end.rows;
        row.source = mark.end.source;
        row.x = mark.end.port.x();
        row.y = mark.end.port.y();
        row.dir = mark.dir;
        row.color = mark.end.color;
        row.title = mark.end.title;
        row.text = mark.text;
        row.fontPx = mark.fontPx;
        row.lineX = mark.dir > 0 ? mark.end.port.x() : mark.end.port.x() - linktags::stubLength;
        row.labelX = mark.labelX;
        row.labelWidth = mark.labelWidth;
        row.elided = mark.elided;
        row.name = tagName(mark);
        row.hit = mark.hit;
        m_tagRows.append(std::move(row));
    }
}

// --- the window's list of marks ----------------------------------------------------------------------

QHash<int, QByteArray> TagList::roleNames() const {
    // `x`, `y` and `id` are taken in an Item: the port's are portX and portY, and the mark's id is markId.
    return {{Id, "markId"},       {Row, "row"},       {Rows, "rows"},           {Source, "source"},   {X, "portX"},
            {Y, "portY"},         {Dir, "dir"},       {Color, "color"},         {Title, "title"},     {Text, "text"},
            {FontPx, "fontPx"},   {LineX, "lineX"},   {LabelX, "labelX"},       {LabelWidth, "labelWidth"},
            {Elided, "elided"},   {Name, "accessibleName"},                      {Hit, "hit"}};
}

QVariant TagList::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= int(m_marks.size()))
        return {};
    const TagRow &mark = m_marks.at(index.row());
    switch (role) {
    case Id: return mark.id;
    case Row: return mark.row;
    case Rows: return QVariant::fromValue(mark.rows);
    case Source: return mark.source;
    case X: return mark.x;
    case Y: return mark.y;
    case Dir: return mark.dir;
    case Color: return mark.color;
    case Title: return mark.title;
    case Text: return mark.text;
    case FontPx: return mark.fontPx;
    case LineX: return mark.lineX;
    case LabelX: return mark.labelX;
    case LabelWidth: return mark.labelWidth;
    case Elided: return mark.elided;
    case Name: return mark.name;
    case Hit: return mark.hit;
    }
    return {};
}

void TagList::update(const QList<TagRow> &marks) {
    QSet<QString> wanted;
    for (const TagRow &mark : marks)
        wanted.insert(mark.id);
    for (int i = int(m_marks.size()) - 1; i >= 0; --i) { // the marks that are gone
        if (wanted.contains(m_marks.at(i).id))
            continue;
        beginRemoveRows({}, i, i);
        m_marks.removeAt(i);
        endRemoveRows();
    }
    QHash<QString, int> at;
    for (int i = 0; i < int(m_marks.size()); ++i)
        at.insert(m_marks.at(i).id, i);
    QList<TagRow> added;
    for (const TagRow &mark : marks) { // the marks that stay change in place; the new ones come at the end
        const auto found = at.constFind(mark.id);
        if (found == at.constEnd()) {
            added.append(mark);
        } else if (m_marks.at(*found) != mark) {
            m_marks[*found] = mark;
            emit dataChanged(index(*found), index(*found));
        }
    }
    if (added.isEmpty())
        return;
    beginInsertRows({}, int(m_marks.size()), int(m_marks.size() + added.size()) - 1);
    m_marks.append(added);
    endInsertRows();
}
