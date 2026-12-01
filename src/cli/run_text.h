#pragma once

// The text a run's models write, on the command line as it comes (spec 9.4 `node.text`, #837). With --json each update is a node.text line
// among the run's events on stdout; without it the words go to stderr, where a person reads them and no script's output is touched. A
// follower of a run (`fugue run --wait`, `runs events --follow`) makes one of these and calls, in each pass, read(), then event() for each
// new event of the run before it prints it, then show().

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>

#include "cli/commands.h"
#include "engine/live_text.h"
#include "engine/run_folder.h"

namespace fugue::cli {

class RunText {
public:
    // `terminal`: stdout and stderr are the same person's screen, where the progress lines of a node that writes would cut its words up.
    RunText(const RunFolder &folder, Context &context, bool terminal);

    // What was written since the last pass. Read before the run's events, so every event that came before it is among them.
    void read();
    // Takes an event of the run that is about to be printed: what is missing of an answer that has ended is shown first, so the node.text
    // events of a node, applied in order, end as its answer. False: the event is not printed (see `terminal`).
    bool event(const QJsonObject &event);
    void show();

private:
    void say(const QJsonObject &text);
    void endLine();

    RunFolder m_folder;
    Context &m_context;
    bool m_terminal;
    qint64 m_offset = 0;
    QList<QJsonObject> m_read;
    struct Node {
        LiveText text;     // what was shown of its answer, or of the item that is being written
        QSet<int> ended;   // the items whose end was printed
        QString since;     // when it started
    };
    QHash<QString, Node> m_nodes; // the nodes that run, as far as the printed events go
    QString m_speaker;            // whose words the line on stderr holds
    bool m_midLine = false;
};

// A JSON line with the characters that could drive a terminal and JSON lets through (DEL, the C1 controls, the bidirectional
// overrides and isolates) written as JSON escapes, so it means the same and is safe to look at.
QByteArray terminalSafe(const QByteArray &json);

} // namespace fugue::cli
