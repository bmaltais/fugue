#include "engine/canvas_act_outcome.h"

#include <QCoreApplication>
#include <QJsonArray>

#include <algorithm>
#include <utility>

#include "engine/canvas_store.h"

namespace fugue::canvas {

Error failureOf(const Errors &errors, const QString &actionName) {
    const auto hard = std::find_if(errors.cbegin(), errors.cend(), [](const Error &e) { return e.severity == Error::Severity::Error; });
    const Error first = hard != errors.cend()
                            ? *hard
                            : makeError(QStringLiteral("node_failed"), QCoreApplication::translate("CanvasActions", "%1 did not finish.").arg(actionName));
    const QString words = plainWords(first, actionName);
    return makeError(first.code, words, first.message != words ? first.message : QString());
}

ActOutcome::ActOutcome(const ActionGraph &graph, const ActPlan &plan, const QString &actionName)
    : m_graph(graph), m_canvas(plan.canvas), m_revision(plan.revision), m_width(plan.width), m_height(plan.height), m_actionName(actionName) {
    m_growth.canvas = plan.canvas;
    m_growth.grew = plan.grew;
    m_growth.growRevision = plan.growRevision;
}

QString ActOutcome::note(const QString &run, const QJsonObject &event) {
    const QString kind = event.value("event").toString();
    if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) {
        const QString node = event.value("node").toString();
        const bool cached = kind == QLatin1String("node.cached");
        // One handle, or one for each item of a node that ran over a list.
        const QJsonValue answered = event.value("outputs").toObject().value("canvas");
        QString landed;
        for (const QJsonValue &each : answered.isArray() ? answered.toArray() : QJsonArray{answered}) {
            const QJsonObject meta = each.toObject().value("meta").toObject();
            const QString canvas = meta.value("canvas").toString(), revision = meta.value("revision").toString();
            if (m_graph.sources.contains(node) && !each.isUndefined() && (canvas != m_canvas || revision != m_revision))
                m_readElsewhere.insert(run);
            if (!cached && m_graph.news.contains(node) && !canvas.isEmpty())
                m_made[run] << canvas;
            if (m_graph.writes.contains(node)) {
                m_writes[run] << Written{cached && !answered.isArray(), canvas, revision};
                if (canvas == m_canvas)
                    landed = revision;
            }
        }
        return landed;
    } else if (kind == QLatin1String("node.error")) {
        m_errors[run] << Error::fromJson(event.value("error").toObject());
    } else if (kind == QLatin1String("run.done")) {
        for (const QJsonValue &value : event.value("errors").toArray())
            m_errors[run] << Error::fromJson(value.toObject());
    }
    return {};
}

std::optional<Error> ActOutcome::elsewhere(const QString &run, const QList<Written> &writes, const QStringList &made) const {
    const CanvasStore store = CanvasStore::forSession();
    bool other = m_readElsewhere.contains(run);
    for (const Written &write : writes) {
        other = other || write.canvas != m_canvas;
        if (other || write.revision.isEmpty())
            continue;
        const Result<Shown> landed = shownOf(m_canvas, write.revision);
        if (!landed)
            return failureOf(landed.errors(), m_actionName);
        other = landed->width != m_width || landed->height != m_height;
    }
    for (const QString &canvas : made)
        other = other || canvas == m_canvas || !store.info(canvas);
    if (!other)
        return std::nullopt;
    return makeError(QStringLiteral("action_invalid"), QCoreApplication::translate("CanvasActions", "%1 did not work on the canvas that was shown, so its result is not used.").arg(m_actionName),
                     QStringLiteral("Its workflow reads or writes another canvas: Edit workflow to fix it."));
}

ActOutcome::RunEnd ActOutcome::endRun(const QString &run, const QString &status, const Errors &errors) {
    const QList<Written> writes = m_writes.take(run);
    const QStringList made = m_made.take(run);
    const Errors seen = m_errors.take(run) + errors;
    RunEnd end;
    if (status != QLatin1String("ok")) {
        if (m_firstNotOk.isEmpty())
            m_firstNotOk = status;
        if (status != QLatin1String("cancelled"))
            end.error = failureOf(seen, m_actionName);
        return end;
    }
    if ((end.error = elsewhere(run, writes, made)))
        return end;
    end.made = made;
    for (const Written &write : writes) {
        if (!write.cached || write.revision.isEmpty())
            continue;
        const Result<PlacedAgain> placed = placeWriteAgain(write.canvas, write.revision);
        if (!placed)
            end.error = failureOf(placed.errors(), m_actionName);
        else if (!placed->moved && !placed->layer.isEmpty())
            end.notice = QCoreApplication::translate("CanvasActions", "Same prompt, seed and selection as “%1”. Change the seed to get another.").arg(placed->layer);
    }
    return end;
}

QString ActOutcome::finish() {
    const QString ended = std::exchange(m_firstNotOk, QString());
    const ActPlan growth = std::exchange(m_growth, ActPlan{});
    if (ended.isEmpty() || !takeBackGrowth(growth))
        return {};
    return growthTakenBack(m_actionName, ended == QLatin1String("cancelled"));
}

} // namespace fugue::canvas
