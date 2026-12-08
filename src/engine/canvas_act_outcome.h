#pragma once

// What one Generate of a canvas action came to (#231, #337): the end of what canvas_act.h starts, shared by the window's task bar
// (canvas/canvas_actions.h) and `fugue canvas act --wait` (cli/canvas_act.cpp), which only show the answer. Feed it the events of the
// Generate's runs, end each run, then finish the Generate:
//   - note() reads a run's Canvas Write, Canvas New and Canvas Select results and its errors from the events;
//   - endRun() settles one run. An ok run reports the canvases it made and the selection it stored (#238), and has a fully cached Write
//     placed on the head again (design decision 5). A failed or cancelled run lands nothing of its own;
//     What the run answered is checked against the plan (the second guard of canvas_action.h's rule): a Region that read another
//     canvas or revision, a Write that landed on another canvas or at another size, a New that answered with the shown canvas or one that
//     is not there, a Select of another canvas, revision or size, or whose stored selection is not whole, end the run as `action_invalid`, and nothing of it is reported or placed;
//   - finish() takes an Expand's growth back when a run did not end ok, or ended ok with its result not placed, and the canvas is still as
//     the growth left it. A Write that landed in a round that is not the last is part of the growth (it goes back with it); one of the last
//     round is the result (a variation that landed keeps the growth).
// Call endRun() as each run ends, so a variation that landed keeps the growth it was written on. No queue and no Qt GUI.

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <optional>

#include "engine/canvas_act.h"
#include "engine/canvas_action.h"
#include "engine/error.h"

namespace fugue::canvas {

// The error a failed run is reported by: its first hard error, else "<action> did not finish." `message` is in plain words (design 4),
// naming the place off this computer its node ran on (`hosts`, node to instance: node.error's `host`); `hint` holds the original sentence
// when the plain words replaced it.
Error failureOf(const Errors &errors, const QString &actionName, const QHash<QString, QString> &hosts = {});

// A select action's run that found nothing (#238), in plain words: "Nothing matched “mug”. Try fewer words.", "Nothing matched “mug” in the
// area. Try fewer words, or look in the whole picture." when the run looked only in an area (`inArea`), or, for an action with no
// words, "No clear subject found.", with the code `selection_nothing` and the original sentence as the hint. It is Canvas Select's own
// `selection_nothing`, or a node after the words that got nothing to work on (Segment's `prompt_missing` when Find by Text found no
// box). `words` are a person's or a file's: shown plain, on one line, at most 60 characters. Nothing for any other error.
// After a click (`aim`, #238) there are no words: "Nothing found there. Click nearer the middle of the object."; after a drag, "Nothing found in that box. Drag it closer around the object."
std::optional<Error> nothingSelected(const Errors &errors, const ActionGraph &graph, const QString &words, bool inArea = false, Aim aim = Aim::Words);

class ActOutcome {
public:
    struct RunEnd {
        QString selection;          // the hash of the selection an ok run of a select action stored
        QStringList made;           // the canvases an ok run's Canvas New nodes made
        QString notice;             // a cached Write that is still on the head: why nothing new came
        std::optional<Error> error; // the run failed, or its cached Write could not be placed (see failureOf)
    };

    ActOutcome() = default;
    ActOutcome(const ActionGraph &graph, const ActPlan &plan, const QString &actionName);

    // One event of `run`, in order. The revision a Canvas Write of this event reported, else empty.
    QString note(const QString &run, const QJsonObject &event);
    // `run` ended with `status` ("ok", "failed" or "cancelled"). `errors`: any the events did not carry.
    RunEnd endRun(const QString &run, const QString &status, const Errors &errors = {});
    // Every run has ended (or was cancelled): the line saying the growth was taken back, else empty.
    QString finish();
    // The revision a Canvas Write of these runs last reported landing on the shown canvas, else empty (after finish() too): what
    // planNextRound() takes for an Expand round's own Write.
    QString landed() const { return m_landed; }

private:
    struct Written {
        bool cached = false;
        QString canvas, revision;
    };

    RunEnd settle(const QString &run, const QString &status, const Errors &errors);
    // Why the results are not of the shown canvas; nothing when they are.
    std::optional<Error> elsewhere(const QString &run, const QList<Written> &writes, const QStringList &made) const;
    Error notTheShown() const;

    ActionGraph m_graph;
    QString m_canvas, m_revision;
    int m_width = 0, m_height = 0;
    QSet<QString> m_readElsewhere; // the runs whose Region read another canvas or revision
    QString m_words;
    bool m_inArea = false;
    Aim m_aim = Aim::Words;
    QString m_actionName;
    ActPlan m_growth; // only what takeBackGrowth reads, and `later`; a round's Write that landed joins its chain when a round is left
    QString m_landed;
    QString m_firstNotOk;
    QHash<QString, QList<Written>> m_writes;
    QHash<QString, QStringList> m_made;
    struct Selected {
        QString canvas, revision, hash;
        int width = 0, height = 0;
    };
    QHash<QString, QList<Selected>> m_selected;
    QHash<QString, Errors> m_errors;
    QHash<QString, QHash<QString, QString>> m_hosts; // by run: a failed node's place off this computer (node.error's `host`)
};

} // namespace fugue::canvas
