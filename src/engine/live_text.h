#pragma once

// The answer a text model is writing, as the `node.text` events (spec 9.4) give it: each adds its `text`, or starts again with it when it
// says `reset`. Every face of a run (the canvas, the App view, the command line) follows a node with one of these. It is what a person
// watches, never the answer: that is the node's output, with node.done.

#include <QHash>
#include <QJsonObject>
#include <QString>

namespace fugue {

struct LiveText {
    QString text;
    QString stage;         // "thinking" or "writing": there is nothing of it to show yet, and why; else empty
    int item = -1;         // the item of a mapped node (2.7) that is being written, else -1

    bool isEmpty() const { return text.isEmpty() && stage.isEmpty(); }
    void take(const QJsonObject &event);
    // The last `most` characters, from a whole character on: what a small place shows of a long text.
    QString tail(qsizetype most) const;

    static constexpr qsizetype kMost = 256 * 1024; // characters held; the engine's events stop there too
};

// The ones of a run, by node path.
class LiveTexts {
public:
    // Takes any event of the run: a node.text adds to its node's; a node that starts or ends, an item that ends, and the run's end drop
    // theirs. The path whose text changed, or empty.
    QString take(const QJsonObject &event);
    // The node's own, else that of a node inside it (a group instance) that wrote last.
    LiveText of(const QString &path) const;
    // The node of the run that wrote last.
    LiveText newest() const { return m_texts.value(m_newest); }
    QString newestPath() const { return m_newest; }
    bool isEmpty() const { return m_texts.isEmpty(); }
    void clear();

private:
    QHash<QString, LiveText> m_texts;
    QString m_newest;
};

} // namespace fugue
