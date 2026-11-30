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

qreal CanvasModel::arrangeGap() const {
    const QJsonValue gap = m_document.layout.value("gap");
    return gap.isDouble() ? std::clamp<qreal>(gap.toDouble(), align::kMinGap, align::kMaxGap) : align::kDefaultGap;
}

bool CanvasModel::arrangeGapIsSet() const { return m_document.layout.value("gap").isDouble(); }

void CanvasModel::setArrangeGap(qreal gap) {
    Document document = this->scopeDocument();
    const qreal now = arrangeGapIsSet() ? arrangeGap() : -1;
    if (gap <= 0) {
        if (now < 0)
            return;
        document.layout.remove("gap");
    } else {
        gap = std::round(std::clamp<qreal>(gap, align::kMinGap, align::kMaxGap));
        if (gap == now)
            return;
        document.layout.insert("gap", gap);
    }
    document.present.layout = true;
    commit(document, tr("Set gap"));
}

bool CanvasModel::tidySelection() {
    const QStringList ids = selectedIds();
    const QSet<QString> chosen(ids.begin(), ids.end());
    QList<tidy::Node> nodes;
    for (const QString &id : ids)
        if (const int r = rowOf(id); r >= 0)
            nodes.append({id, nodeRect(id), m_rows[size_t(r)].pinned});
    // The wires between selected nodes, from the row each one really leaves and enters.
    QList<tidy::Link> links;
    QStringList keys; // the layout.links key of each, to drop reroute points that no longer fit
    for (const LinkRow &link : m_links) {
        if (!chosen.contains(link.from.node) || !chosen.contains(link.toNode))
            continue;
        links.append({link.from.node, link.toNode, link.a.y() - nodeRect(link.from.node).top(),
                      link.b.y() - nodeRect(link.toNode).top()});
        keys.append(link.toNode + '.' + link.toInput + (link.item >= 0 ? '#' + QString::number(link.item) : QString()));
    }
    QList<tidy::Frame> frames;
    for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
        const QJsonObject frame = value.toObject();
        const QJsonArray rect = frame.value("rect").toArray();
        if (rect.size() != 4)
            continue;
        QStringList members;
        for (const QJsonValue &id : frame.value("nodes").toArray())
            members.append(id.toString());
        frames.append({frame.value("id").toString(), QRectF(rect[0].toDouble(), rect[1].toDouble(), rect[2].toDouble(), rect[3].toDouble()),
                       members});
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
        entry.insert("pos", QJsonArray{qRound64(it.value().x()), qRound64(it.value().y())});
        entries.insert(it.key(), entry);
    }
    document.layout.insert("nodes", entries);
    if (!result.frames.isEmpty()) {
        QJsonArray list = document.layout.value("frames").toArray();
        for (qsizetype i = 0; i < list.size(); ++i) {
            QJsonObject frame = list.at(i).toObject();
            const auto at = result.frames.constFind(frame.value("id").toString());
            if (at == result.frames.constEnd())
                continue;
            frame.insert("rect", QJsonArray{qRound64(at->x()), qRound64(at->y()), qRound64(at->width()), qRound64(at->height())});
            list.replace(i, frame);
        }
        document.layout.insert("frames", list);
    }
    // A reroute point is a bend in the old route: a wire between nodes that moved runs straight now.
    QJsonObject wires = document.layout.value("links").toObject();
    const QSet<QString> moved(result.moves.keyBegin(), result.moves.keyEnd());
    for (qsizetype i = 0; i < links.size(); ++i)
        if ((moved.contains(links[i].from) || moved.contains(links[i].to)) && wires.contains(keys[i])) {
            QJsonObject wire = wires.value(keys[i]).toObject();
            wire.remove("points");
            if (wire.isEmpty())
                wires.remove(keys[i]);
            else
                wires.insert(keys[i], wire);
        }
    if (wires.isEmpty())
        document.layout.remove("links");
    else
        document.layout.insert("links", wires);
    document.present.layout = true;
    commit(document, tr("Tidy"));
    return true;
}
