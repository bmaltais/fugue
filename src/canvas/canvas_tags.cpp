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
           || m_selectedLinks.contains(linkKey(link));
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
            keys << linkKey(m_links[size_t(row)]);
    if (keys == m_selectedLinks)
        return;
    m_selectedLinks = keys;
    emit linkSelectionChanged();
    markTagsDirty();
}

QList<int> CanvasModel::linkSelectionRows() const {
    QList<int> rows;
    if (m_selectedLinks.isEmpty())
        return rows;
    for (int i = 0; i < int(m_links.size()); ++i)
        if (m_selectedLinks.contains(linkKey(m_links[size_t(i)])))
            rows << i;
    return rows;
}

// --- the Tag command ---------------------------------------------------------------------------------

QList<int> CanvasModel::tagTargets() const {
    QList<int> rows = linkSelectionRows();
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

bool CanvasModel::toggleTag() {
    const QList<int> rows = tagTargets();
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
    connect(this, &CanvasModel::selectionChanged, this, dirty);
    connect(this, &CanvasModel::reroutesChanged, this, dirty);
    connect(m_gesture, &CanvasGesture::viewChanged, this, dirty);
}

void CanvasModel::setTagFont(qreal px) {
    if (qFuzzyCompare(px, m_tagFont) || px <= 0)
        return;
    m_tagFont = px;
    markTagsDirty();
}

void CanvasModel::markTagsDirty() {
    m_tagsDirty = true;
    if (m_tagsPending)
        return;
    m_tagsPending = true;
    // Told once per pass, and only when the marks differ: a Repeater remakes every tag on a new list.
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_tagsPending = false;
            refreshTags();
            if (m_tagMarks != m_tagsAnnounced) // what the window holds: it reads the property, which sets this
                emit tagMarksChanged();
        },
        Qt::QueuedConnection);
}

QVariantList CanvasModel::tagMarks() const {
    refreshTags();
    m_tagsAnnounced = m_tagMarks;
    return m_tagMarks;
}

void CanvasModel::refreshTags() const {
    if (!m_tagsDirty)
        return;
    m_tagsDirty = false;
    m_tagMarks.clear();
    m_tagPlaced.clear();
    if (m_showTagged || m_gesture->tier() != 0)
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
    const auto measure = [](const QString &text, qreal px) -> qreal {
        if (!qGuiApp)
            return text.size() * px * 0.55; // no window system: a model test's estimate
        QFont font = QGuiApplication::font();
        font.setPixelSize(std::max(1, qRound(px)));
        return QFontMetricsF(font).horizontalAdvance(text);
    };
    m_tagPlaced = linktags::place(ends, nodes, m_tagFont, m_gesture->zoom(), measure);
    for (const linktags::Mark &mark : std::as_const(m_tagPlaced)) {
        QVariantList rows;
        for (const int row : mark.end.rows)
            rows << row;
        m_tagMarks.append(QVariantMap{{"id", mark.end.key},
                                      {"row", mark.end.row},
                                      {"rows", rows},
                                      {"source", mark.end.source},
                                      {"x", mark.end.port.x()},
                                      {"y", mark.end.port.y()},
                                      {"dir", mark.dir},
                                      {"color", mark.end.color},
                                      {"title", mark.end.title},
                                      {"fontPx", mark.fontPx},
                                      {"lineX", mark.dir > 0 ? mark.end.port.x() : mark.end.port.x() - linktags::stubLength},
                                      {"labelX", mark.labelX},
                                      {"labelWidth", mark.labelWidth},
                                      {"elided", mark.elided}});
    }
}
