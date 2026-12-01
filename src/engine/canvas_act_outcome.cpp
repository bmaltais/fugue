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
    return error.code == code || (error.code == QLatin1String("node_failed") && error.message.contains(QStringLiteral(" (%1)").arg(code)));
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

std::optional<Error> nothingSelected(const Errors &errors, const ActionGraph &graph, const QString &words) {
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
        return makeError(QStringLiteral("selection_nothing"),
                         words.isEmpty() ? QCoreApplication::translate("CanvasActions", "No clear subject found.")
                                         : QCoreApplication::translate("CanvasActions", "Nothing matched “%1”. Try fewer words.").arg(quotable(words)),
                         error.message);
    }
    return std::nullopt;
}

Error failureOf(const Errors &errors, const QString &actionName) {
    const auto hard = std::find_if(errors.cbegin(), errors.cend(), [](const Error &e) { return e.severity == Error::Severity::Error; });
    const Error first = hard != errors.cend()
                            ? *hard
                            : makeError(QStringLiteral("node_failed"), QCoreApplication::translate("CanvasActions", "%1 did not finish.").arg(actionName));
    const QString words = plainWords(first, actionName);
    return makeError(first.code, words, first.message != words ? first.message : QString());
}

ActOutcome::ActOutcome(const ActionGraph &graph, const ActPlan &plan, const QString &actionName)
    : m_graph(graph), m_words(plan.words), m_actionName(actionName) {
    m_growth.canvas = plan.canvas;
    m_growth.grew = plan.grew;
    m_growth.growRevision = plan.growRevision;
}

QString ActOutcome::note(const QString &run, const QJsonObject &event) {
    const QString kind = event.value("event").toString();
    if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) {
        const QString node = event.value("node").toString();
        const bool cached = kind == QLatin1String("node.cached");
        const QJsonObject meta = event.value("outputs").toObject().value("canvas").toObject().value("meta").toObject();
        const QString canvas = meta.value("canvas").toString();
        if (m_graph.selects.contains(node))
            m_selected.insert(run, {cached, event.value("outputs").toObject().value("selection").toString()});
        if (!cached && m_graph.news.contains(node) && !canvas.isEmpty())
            m_made[run] << canvas;
        if (m_graph.writes.contains(node)) {
            const QString revision = meta.value("revision").toString();
            m_writes[run] << Written{cached, canvas, revision};
            return revision;
        }
    } else if (kind == QLatin1String("node.error")) {
        m_errors[run] << Error::fromJson(event.value("error").toObject());
    } else if (kind == QLatin1String("run.done")) {
        for (const QJsonValue &value : event.value("errors").toArray())
            m_errors[run] << Error::fromJson(value.toObject());
    }
    return {};
}

ActOutcome::RunEnd ActOutcome::endRun(const QString &run, const QString &status, const Errors &errors) {
    const QList<Written> writes = m_writes.take(run);
    const QStringList made = m_made.take(run);
    const Errors seen = m_errors.take(run) + errors;
    const Selected selected = m_selected.take(run);
    RunEnd end;
    if (status != QLatin1String("ok")) {
        if (m_firstNotOk.isEmpty())
            m_firstNotOk = status;
        if (status != QLatin1String("cancelled"))
            end.error = nothingSelected(seen, m_graph, m_words).value_or(failureOf(seen, m_actionName));
        return end;
    }
    end.made = made;
    if (m_graph.makesSelection()) {
        Errors gone; // a frozen Canvas Select stores nothing: its selection may not be there any more
        if (selected.cached)
            gone = CanvasStore::forSession().selection(selected.hash).errors();
        if (!isSha256(selected.hash) || hasErrors(gone))
            end.error = failureOf(gone, m_actionName);
        else
            end.selection = selected.hash;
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
