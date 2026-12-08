#include "engine/canvas_act_outcome.h"

#include <QCoreApplication>
#include <QJsonArray>

#include <algorithm>
#include <utility>

#include "engine/canvas_store.h"
#include "engine/hash.h"
#include "engine/sandbox.h"

namespace fugue::canvas {

namespace {

// A pack node's own code: the engine reports it as node_failed with the code after the message (command_node.cpp, reportedError).
bool reported(const Error &error, QLatin1String code) {
    return error.code == code || (error.code == QLatin1String("node_failed") && error.message.endsWith(QStringLiteral(" (%1)").arg(code)));
}

// Words that are not Fugue's, for a sentence: no control characters, one line, at most 60 characters.
QString quotable(const QString &words) {
    constexpr int most = 60;
    const QString line = sandbox::printable(words.left(1000)).simplified();
    if (line.size() <= most)
        return line;
    const bool split = line.at(most - 2).isHighSurrogate();
    return line.left(split ? most - 2 : most - 1).trimmed() + QChar(0x2026);
}

} // namespace

std::optional<Error> nothingSelected(const Errors &errors, const ActionGraph &graph, const QString &words, bool inArea, Aim aim) {
    if (!graph.makesSelection())
        return std::nullopt;
    for (const Error &error : errors) {
        if (error.severity != Error::Severity::Error)
            continue;
        // A node that reads what the words went to, or one inside a group they went into.
        const QString top = error.node.section(QLatin1Char('/'), 0, 0);
        const bool afterWords = graph.afterWords.contains(top) || (graph.words.contains(top) && top != error.node);
        const bool noBox = !words.isEmpty() && afterWords && reported(error, QLatin1String("prompt_missing"));
        if (!noBox && error.code != QLatin1String("selection_nothing"))
            return std::nullopt; // the first error is what went wrong
        const QString said = aim == Aim::Points  ? QCoreApplication::translate("CanvasActions", "Nothing found there. Click nearer the middle of the object.")
                           : aim == Aim::Box     ? QCoreApplication::translate("CanvasActions", "Nothing found in that box. Drag it closer around the object.")
                           : words.isEmpty()     ? QCoreApplication::translate("CanvasActions", "No clear subject found.")
                           : inArea              ? QCoreApplication::translate("CanvasActions", "Nothing matched “%1” in the area. Try fewer words, or look in the whole picture.").arg(quotable(words))
                                                 : QCoreApplication::translate("CanvasActions", "Nothing matched “%1”. Try fewer words.").arg(quotable(words));
        return makeError(QStringLiteral("selection_nothing"), said, error.message);
    }
    return std::nullopt;
}

Error failureOf(const Errors &errors, const QString &actionName, const QHash<QString, QString> &hosts) {
    const auto hard = std::find_if(errors.cbegin(), errors.cend(), [](const Error &e) { return e.severity == Error::Severity::Error; });
    const Error first = hard != errors.cend()
                            ? *hard
                            : makeError(QStringLiteral("node_failed"), QCoreApplication::translate("CanvasActions", "%1 did not finish.").arg(actionName));
    const QString words = plainWords(first, actionName, hosts.value(first.node));
    return makeError(first.code, words, first.message != words ? first.message : QString());
}

ActOutcome::ActOutcome(const ActionGraph &graph, const ActPlan &plan, const QString &actionName)
    : m_graph(graph), m_canvas(plan.canvas), m_revision(plan.revision), m_width(plan.width), m_height(plan.height), m_words(plan.words), m_inArea(plan.inArea), m_aim(plan.aim), m_actionName(actionName) {
    m_growth.canvas = plan.canvas;
    m_growth.grew = plan.grew;
    m_growth.growRevision = plan.growRevision;
    m_growth.base = plan.base;
    m_growth.chain = plan.chain;
    m_growth.later = plan.later;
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
            if (m_graph.selects.contains(node)) {
                const QJsonObject outputs = event.value("outputs").toObject();
                m_selected[run] << Selected{canvas, revision, outputs.value("selection").toString(), outputs.value("width").toInt(), outputs.value("height").toInt()};
            }
            if (m_graph.writes.contains(node)) {
                m_writes[run] << Written{cached && !answered.isArray(), canvas, revision};
                if (canvas == m_canvas)
                    landed = revision;
            }
        }
        if (!landed.isEmpty()) {
            m_landed = landed;
            // A round with rounds after it: its Write is part of the growth, taken back with it if the run then ends cancelled or failed.
            if (m_growth.grew && !m_growth.later.isEmpty() && !m_growth.chain.contains(landed))
                m_growth.chain << landed;
        }
        return landed;
    } else if (kind == QLatin1String("node.error")) {
        m_errors[run] << Error::fromJson(event.value("error").toObject());
        if (const QString host = event.value("host").toString(); !host.isEmpty())
            m_hosts[run].insert(event.value("node").toString(), host);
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
    return notTheShown();
}

Error ActOutcome::notTheShown() const {
    return makeError(QStringLiteral("action_invalid"), QCoreApplication::translate("CanvasActions", "%1 did not work on the canvas that was shown, so its result is not used.").arg(m_actionName),
                     QStringLiteral("Its workflow reads or writes another canvas: Edit workflow to fix it."));
}

ActOutcome::RunEnd ActOutcome::endRun(const QString &run, const QString &status, const Errors &errors) {
    RunEnd end = settle(run, status, errors);
    // An ok run whose result is not placed has landed nothing of its own either: Expand's growth goes back as after a failed run.
    if (end.error && m_firstNotOk.isEmpty())
        m_firstNotOk = QStringLiteral("failed");
    return end;
}

ActOutcome::RunEnd ActOutcome::settle(const QString &run, const QString &status, const Errors &errors) {
    const QList<Written> writes = m_writes.take(run);
    const QStringList made = m_made.take(run);
    const QList<Selected> selected = m_selected.take(run);
    const Errors seen = m_errors.take(run) + errors;
    const QHash<QString, QString> hosts = m_hosts.take(run);
    RunEnd end;
    if (status != QLatin1String("ok")) {
        if (m_firstNotOk.isEmpty())
            m_firstNotOk = status;
        if (status != QLatin1String("cancelled"))
            end.error = nothingSelected(seen, m_graph, m_words, m_inArea, m_aim).value_or(failureOf(seen, m_actionName, hosts));
        return end;
    }
    if ((end.error = elsewhere(run, writes, made)))
        return end;
    end.made = made;
    if (m_graph.makesSelection()) {
        if (selected.size() != 1 || !isSha256(selected.first().hash)) {
            end.error = failureOf({}, m_actionName); // it answered nothing, or one for each item of a list
            return end;
        }
        const Selected &one = selected.first();
        const Result<mask::MaskPaint> stored = CanvasStore::forSession().selection(one.hash); // whole: every tile is read and hashed
        if (!stored)
            end.error = failureOf(stored.errors(), m_actionName);
        else if (one.canvas != m_canvas || one.revision != m_revision || one.width != m_width || one.height != m_height || stored->width() != m_width || stored->height() != m_height)
            end.error = notTheShown();
        else
            end.selection = one.hash;
    }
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
