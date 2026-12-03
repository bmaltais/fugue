// What a node may grow into (spec 4.5): the card plus the largest picture a run can put on it, and the layout check that uses it.

#include "canvas/canvas_model.h"
#include "canvas/tidy.h"
#include "engine/groups.h"
#include "engine/node_picture.h"
#include "engine/registry.h"

#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>

using namespace fugue;

QRectF CanvasModel::reservedRect(const QString &node) const {
    const int r = rowOf(node);
    if (r < 0)
        return {};
    const NodeRow &row = m_rows[size_t(r)];
    QRectF rect(row.pos, QSizeF(row.shownWidth(), row.height));
    if (row.collapsed || row.missing)
        return rect; // a header, or a node that is not installed: no result comes
    // A run gives any node a footer (its time, what it used): the band that takes 3u more (#758). A node that has one holds it already.
    const qreal footer = footerGrowth(row) > 0 ? 0 : m_footerHeight - m_padBottom;
    const Node &found = m_document.graph.nodes.value(node);
    const NodeType *type = m_registry ? m_registry->nodeTypeFor(found.type, found.version.major) : nullptr;
    if (type ? !canPreview(*type) : !isGroup(node)) {
        rect.setHeight(rect.height() + footer);
    } else if (showsPicture(node)) {
        // In the card: the picture is the slot's largest, a square (0.5 to 1 of the width, #163), whatever it is now.
        RunInfo assumed = m_run.value(node);
        assumed.thumbnail = QStringLiteral("-");
        assumed.thumbnailAspect = 1;
        NodeRow laid = row;
        layOut(laid, &assumed);
        rect.setHeight(std::max(rect.height(), laid.height) + footer);
    } else if (pictureOverride(node) != PictureOverride::Hide) {
        // Its picture is hidden: a live preview is still drawn under the card, a gap clear, at most as high as the card is wide (LiveFrame.qml).
        rect.setHeight(rect.height() + footer + qRound(unit()) + rect.width());
    } else {
        rect.setHeight(rect.height() + footer);
    }
    return rect;
}

QList<CanvasModel::LayoutProblem> CanvasModel::layoutProblems() const {
    QList<LayoutProblem> problems;
    QHash<QString, QRectF> reserved;
    for (const NodeRow &row : m_rows)
        reserved.insert(row.id, reservedRect(row.id));
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const QJsonObject frame = value.toObject();
        const QJsonArray at = frame.value("rect").toArray();
        if (at.size() != 4)
            continue;
        const QRectF rect(at[0].toDouble(), at[1].toDouble(), at[2].toDouble(), at[3].toDouble());
        for (const NodeRow &row : m_rows) { // a Frame holds the nodes whose middle lies in it (4.5)
            if (!rect.contains(QRectF(row.pos, QSizeF(row.shownWidth(), row.height)).center()))
                continue;
            const QRectF room = reserved.value(row.id).adjusted(0, 0, tidy::kMinPad, tidy::kMinPad);
            if (rect.contains(room))
                continue;
            problems.append({QStringLiteral("frame_too_small"), frame.value("id").toString(), frame.value("title").toString(), row.id, {},
                             rect.united(room)});
        }
    }
    for (size_t a = 0; a < m_rows.size(); ++a)
        for (size_t b = a + 1; b < m_rows.size(); ++b) {
            const QRectF both = reserved.value(m_rows[a].id).intersected(reserved.value(m_rows[b].id));
            if (both.width() > 0.5 && both.height() > 0.5)
                problems.append({QStringLiteral("nodes_overlap"), {}, {}, m_rows[a].id, m_rows[b].id, both});
        }
    return problems;
}
