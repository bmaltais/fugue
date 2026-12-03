// Tidy and the arrange gap (#839): the model's side of canvas/tidy.h. The layout is a pure function;
// this gathers the boxes, wires and Frames from the rows, applies the answer as one edit and keeps the
// gap in layout.gap.

#include "canvas/align.h"
#include "canvas/canvas_model.h"
#include "canvas/tidy.h"

#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

#include <algorithm>
#include <cmath>

using namespace fugue;

// The whole workflow's, also while a group's inside is shown: one setting, not one per level.
const QJsonObject &CanvasModel::workflowLayout() const { return m_scope.isEmpty() ? m_document.layout : m_root.layout; }

bool CanvasModel::arrangeGapIsSet() const {
    const QJsonValue gap = workflowLayout().value("gap");
    return gap.isDouble() && gap.toDouble() > 0;
}

qreal CanvasModel::arrangeGap() const {
    return arrangeGapIsSet() ? std::round(std::clamp<qreal>(workflowLayout().value("gap").toDouble(), align::kMinGap, align::kMaxGap))
                             : align::kDefaultGap;
}

void CanvasModel::setArrangeGap(qreal gap) {
    Document whole = document();
    if (gap > 0)
        whole.layout.insert("gap", std::round(std::clamp<qreal>(gap, align::kMinGap, align::kMaxGap)));
    else
        whole.layout.remove("gap");
    if (whole.layout.value("gap") == workflowLayout().value("gap"))
        return;
    whole.present.layout = true;
    commitWhole(whole, tr("Set gap"));
}

namespace {
// A coordinate as it is written: a whole unit, and a number a hand-edited file put out of any canvas stays one qRound64 can hold.
qint64 wholeUnit(qreal value) { return std::isfinite(value) ? qRound64(std::clamp<qreal>(value, -1e9, 1e9)) : 0; }
} // namespace

bool CanvasModel::tidySelection() {
    // Every node of the level: the ones that are not selected stay, and are in the way.
    const QStringList ids = selectedIds();
    const QSet<QString> chosen(ids.begin(), ids.end());
    QList<tidy::Node> nodes;
    for (const NodeRow &row : m_rows) {
        // On the whole units the edit is written in: a drag leaves a row between two, and a layout of those would move again next time.
        QRectF rect = nodeRect(row.id), room = reservedRect(row.id); // the room: its largest picture too, so a result never covers what is below
        rect.moveTo(wholeUnit(rect.x()), wholeUnit(rect.y()));
        room.moveTo(rect.topLeft());
        nodes.append({row.id, rect, row.pinned, chosen.contains(row.id), room});
    }
    // The wires, from the row each one really leaves and enters.
    QList<tidy::Link> links;
    for (const LinkRow &link : m_links)
        links.append({link.from.node, link.toNode, link.a.y() - nodeRect(link.from.node).top(),
                      link.b.y() - nodeRect(link.toNode).top()});
    // A Frame is known by its place in the list. The nodes it names are not read: it holds what lies in it now.
    QList<tidy::Frame> frames;
    const QJsonArray kept = m_document.layout.value("frames").toArray();
    for (qsizetype i = 0; i < kept.size(); ++i) {
        const QJsonArray rect = kept.at(i).toObject().value("rect").toArray();
        if (rect.size() == 4)
            frames.append({QString::number(i), QRectF(rect[0].toDouble(), rect[1].toDouble(), rect[2].toDouble(), rect[3].toDouble())});
    }
    tidy::Options options;
    options.gap = arrangeGap();
    options.maxPadding = 12 * unit(); // a Frame's title band, what Frame selection leaves above its nodes
    options.mirrored = QGuiApplication::layoutDirection() == Qt::RightToLeft;
    const tidy::Result result = tidy::tidy(nodes, links, frames, options);
    if (result.moves.isEmpty() && result.frames.isEmpty())
        return false;

    Document document = this->scopeDocument();
    QJsonObject entries = document.layout.value("nodes").toObject();
    for (auto it = result.moves.cbegin(); it != result.moves.cend(); ++it) {
        QJsonObject entry = entries.value(it.key()).toObject();
        entry.insert("pos", QJsonArray{wholeUnit(it.value().x()), wholeUnit(it.value().y())});
        entries.insert(it.key(), entry);
    }
    document.layout.insert("nodes", entries);
    if (!result.frames.isEmpty()) {
        QJsonArray list = document.layout.value("frames").toArray();
        for (qsizetype i = 0; i < list.size(); ++i) {
            QJsonObject frame = list.at(i).toObject();
            const auto at = result.frames.constFind(QString::number(i));
            if (at == result.frames.constEnd())
                continue;
            frame.insert("rect", QJsonArray{wholeUnit(at->x()), wholeUnit(at->y()), wholeUnit(at->width()), wholeUnit(at->height())});
            list.replace(i, frame);
        }
        document.layout.insert("frames", list);
    }
    // A reroute point is a bend in the old route: a wire between selected nodes that moved runs straight now.
    QJsonObject wires = document.layout.value("links").toObject();
    for (const LinkRow &link : m_links) {
        const QString key = linkKey(link);
        if (!chosen.contains(link.from.node) || !chosen.contains(link.toNode) || !wires.contains(key)
            || (!result.moves.contains(link.from.node) && !result.moves.contains(link.toNode)))
            continue;
        QJsonObject wire = wires.value(key).toObject();
        wire.remove("points");
        if (wire.isEmpty())
            wires.remove(key);
        else
            wires.insert(key, wire);
    }
    if (wires.isEmpty())
        document.layout.remove("links");
    else
        document.layout.insert("links", wires);
    document.present.layout = true;
    commit(document, tr("Tidy"));
    return true;
}
