#pragma once

// Jumping along a link (#838): from a port to the node at the other end of its link, selecting it and bringing it into
// view, and back. Split out of CanvasModel like GroupEdit and exposed to QML as `model.jumps`.
//
// - destinations(): where a port leads, as a list. An input has its source (a list input one per linked item, or the one
//   item when a row names it). An output has every input it feeds. A reroute point is only a bend in a wire (layout.links),
//   so it never stands in the way. A group's face is crossed: from a group card's exposed port to the inner node it feeds
//   (an output: the inner node that gives it), and from an exposed port inside a group out to the other end of the outer
//   link (the card's own link), leaving the group.
// - jump(): the key. The first press goes to the first destination, a press on the same port again to the next, round and
//   round in a stable order (the nodes' reading order, then input and item). Each jump that starts from a new port
//   remembers the node it came from; back() returns to the last of them, then the one before.
// - the choice: the port's context menu has "Go to source" and "Go to target"; with several destinations the model asks
//   the window for a list (choiceAsked) and goTo() takes the one picked.
//
// Jumping is not an edit: no undo step, no unsaved mark, nothing in the file. The history is session state; it belongs to
// the tab (the Workflows swap it with the document: takeMemory(), setMemory()), starts empty for a document that is set
// (documentReplaced), and loses a node when the node is gone, so a node id that is used again is never mistaken for it.

#include "engine/document.h"

#include <QJsonObject>
#include <QList>
#include <QPointF>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

class CanvasModel;

class LinkJump : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The port the pointer is over, as CanvasModel::portAt gives it ({node, port, output, item?}), set by the window: the
    // keys act on it. Empty when none.
    Q_PROPERTY(QVariantMap hovered READ hovered WRITE setHovered NOTIFY hoveredChanged)
    // Whether back() has a place to go to.
    Q_PROPERTY(bool canGoBack READ canGoBack NOTIFY historyChanged)

public:
    // A node of the workflow: the level it is on (the instances entered, outside in), its id and its type.
    struct Spot {
        QStringList scope;
        QString node;
        QString type;
        bool operator==(const Spot &other) const { return scope == other.scope && node == other.node; }
    };
    // What the last key jump started from and reached, so a press on the same port steps on.
    struct Step {
        Spot origin;
        QString port;
        bool output = false;
        int item = -1;
        int index = -1; // of the destination reached, in destinations()
        Spot reached;
        bool valid() const { return index >= 0; }
    };
    // What a tab keeps while it is not shown.
    struct Memory {
        QList<Spot> back;
        Step step;
    };

    explicit LinkJump(CanvasModel *canvas, QObject *parent = nullptr);

    QVariantMap hovered() const { return m_hovered; }
    void setHovered(const QVariantMap &port);
    bool canGoBack() const { return !m_memory.back.isEmpty(); }

    // The port a command acts on: the context menu's target when it names a port ({node, port, output, item?}), else the
    // hovered port, else the focused row of a list input; empty when there is none.
    // A target that names a node without a port (a menu opened on the node by key, the selection toolbar's "…") never falls
    // through to the pointer or the row: it names the node, and there is no port.
    Q_INVOKABLE QVariantMap portFor(const QVariantMap &target) const;
    // Where the port of the level shown leads, in the order the key steps through them: [{node, port, output, item, scope,
    // title, text, detail, pin, place, crossing}]. `crossing` is "into" or "out of" a group, else empty; `detail` says it;
    // `text` is "<node title> > <port label>" (and the item's label); `pin` is where the node runs as the document says
    // (its own pin, a group's, the workflow's), and `place` is empty here: the window names the places when they differ.
    // Empty for a port with no link, and for one that is not there.
    Q_INVOKABLE QVariantList destinations(const QVariantMap &port) const;
    // Whether the command can act: the port resolved from `target` is an output (`output`) or an input and leads somewhere.
    Q_INVOKABLE bool canGo(const QVariantMap &target, bool output) const;
    // Whether the key can act: a port that leads somewhere; else the last jump's node shown (the key goes on); else one selected
    // node with a link (the keyboard's way in: jump() offers its links in one list).
    Q_INVOKABLE bool canJump(const QVariantMap &target) const;
    // The "Go to source" and "Go to target" commands: one destination is gone to at once, several are asked for with
    // choiceAsked. False when there is none.
    Q_INVOKABLE bool goFrom(const QVariantMap &target);
    // The key: the first destination, or on the same port again the next one; with no port to act on, the selected node's links
    // as a list (see canJump). False when there is none.
    Q_INVOKABLE bool jump(const QVariantMap &target);
    // Goes to a destination the window offered (a choice made), as a jump from the port the choice was asked for.
    Q_INVOKABLE bool goTo(const QVariantMap &destination);
    // Back to the node the last jump came from; the one before it next. A node deleted since is skipped. False when there
    // is none.
    Q_INVOKABLE bool back();
    // The window says the pointer moved (a real move, not the view moving under it): until it does, the port under it is not
    // asked after a jump, since the jump moved the view and another port may lie under the still pointer.
    Q_INVOKABLE void pointerMoved() { m_still = false; }
    // Forgets the history (a new document does, with documentReplaced).
    void clear();
    // Hands the history over (a tab keeps it while another is shown) and starts an empty one; setMemory() takes it back.
    Memory takeMemory();
    void setMemory(Memory memory);
    // How many places back() has: for tests.
    int depth() const { return int(m_memory.back.size()); }

signals:
    void hoveredChanged();
    void historyChanged();
    // Several destinations: the window shows the list (each as destinations() gives it) near `node`, whose pin is `pin`; goTo()
    // takes the pick.
    void choiceAsked(const QVariantList &destinations, const QString &node, const QString &pin);

private:
    struct Level {
        const fugue::Nodes *nodes = nullptr;
    };
    Level levelAt(const QStringList &scope) const;
    const fugue::Node *nodeAt(const QStringList &scope, const QString &id) const;
    bool exists(const Spot &spot) const;
    Spot spotOf(const QStringList &scope, const QString &id) const;
    QVariantList destinationsAt(const QStringList &scope, const QString &node, const QString &port, bool output, int item) const;
    QVariantList rawAt(const QStringList &scope, const QString &node, const QString &port, bool output, int item) const;
    QVariantMap destination(const QStringList &scope, const QString &node, const QString &port, bool output, int item,
                            const QString &crossing) const;
    QString titleOf(const QStringList &scope, const QString &node) const;
    // `seen`: the groups the label was looked for in already; a group that holds itself (a loaded document may) ends the walk at the name.
    QString portLabel(const QStringList &scope, const QString &node, const QString &port, bool output, const QStringList &seen = {}) const;
    QString pinOf(const QStringList &scope, const QString &node) const;
    // Shows the node: the levels left and entered, then CanvasModel::reveal. False when it is not there.
    bool navigate(const Spot &spot);
    // The last key jump's node is the one selected and shown, so the key goes on with its port.
    bool continuing() const;
    // Every link of the one selected node, as destinations (inputs first, then outputs): the key with no port to act on.
    QVariantList nodeDestinations(const QString &node) const;
    // The key with no port: the links of `node`, else of the one selected node.
    bool jumpFromNode(const QString &named);
    // A mouse gesture is on (a link drag, a move, a resize): a jump would end it as an edit, so the keys do nothing.
    bool busy() const;
    QVariantList finish(QVariantList list) const;
    QPointF placeOf(const QStringList &scope, const QString &id) const;
    QJsonObject layoutOf(const QStringList &scope) const;
    QString itemWords(const QStringList &scope, const QString &node, const QString &input, int item) const;
    void remember(const Spot &spot);
    void prune();

    CanvasModel *m_canvas;
    QVariantMap m_hovered;
    Memory m_memory;
    bool m_navigating = false; // a jump is changing the selection: not the person's
    bool m_still = false;      // the view moved since the pointer did
    // The port a choice was asked for, and the destinations offered.
    Step m_asked;
};
