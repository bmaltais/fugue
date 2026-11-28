#pragma once

// Run on (#405, spec 8.3): where the workflow and each node run, as the window offers it. The run bar, the Get ready sheet and the App
// view show one choice for the whole workflow (`graph.run_on`: Automatic, This computer, a paired helper host, a RunPod instance); a node
// card shows where its node goes and lists the targets that can run that node's kind (`Node.provider`, the person's own pin); a selection or
// a group card pins all the nodes the chosen target can run in one undo step. The capability rules are engine/run_targets.h's: the
// same ones selectProvider applies, so a pin is never set on a target that cannot run the node.
//
// The targets' states come from describing every enabled instance (refresh(), when a menu opens and then at most every half minute);
// nothing is asked at start, and a RunPod instance with no pod up is never asked (nothing here starts a pod).

#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

#include "engine/run_targets.h"

class CanvasModel;

namespace fugue {

class RunOnModel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The workflow's choice: "" is Automatic, "local" This computer, else an instance's name.
    Q_PROPERTY(QString workflow READ workflow NOTIFY changed)
    Q_PROPERTY(QString workflowText READ workflowText NOTIFY changed) // "Automatic", "This computer" or the instance's name
    Q_PROPERTY(QString workflowState READ workflowState NOTIFY changed) // "ready", "not_running", "not_answering" or "unknown"
    // The menu rows of the workflow's choice (WidgetMenu entries): {text, value, detail, checked, place, placeHost, dim}.
    Q_PROPERTY(QVariantList workflowEntries READ workflowEntries NOTIFY changed)
    // Changes with everything a badge reads (the choice, the targets' states): a binding that calls badgeFor() passes it.
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(bool asking READ asking NOTIFY changed) // the instances are being asked

public:
    using InstancesFn = std::function<QList<ProviderInstance>()>;
    // `instances` is the providers.json of now (default: loadProviderInstances(providersPath())); `make` makes a provider (default:
    // createProvider; a test gives fakes).
    explicit RunOnModel(CanvasModel *canvas, InstancesFn instances = {}, MakeProvider make = {}, QObject *parent = nullptr);

    QString workflow() const { return m_workflow; }
    QString workflowText() const;
    QString workflowState() const;
    QVariantList workflowEntries() const;
    int revision() const { return m_revision; }
    bool asking() const { return m_asking; }

    // Describes the instances (not when it was done in the last 30 s, unless `force`); `changed` follows.
    Q_INVOKABLE void refresh(bool force = false);
    // The workflow's choice, as one undo step ("auto" and "" are Automatic). A target nothing offers is still set: it is the person's, and the
    // run says why it cannot go there.
    Q_INVOKABLE void setWorkflow(const QString &target);

    // The menu rows for placing `nodes` (a node's, the selection's, a group's): "Follow the workflow", then each target that can run at least
    // one of them (the detail says "3 of 5 nodes" when not all, else its state), checked when every node is pinned there.
    Q_INVOKABLE QVariantList nodeEntries(const QStringList &nodes) const;
    // Pins the nodes the target can run ("auto" clears), in one undo step; {pinned, refused, text} (`text` is what to tell the person, empty
    // when all were pinned). A group card takes the pin as one node (its inner nodes inherit it), and only when every provider node inside
    // can run there.
    Q_INVOKABLE QVariantMap pinNodes(const QStringList &nodes, const QString &target);
    // What a node's card says: {text, kind, state, pinned, inherited, placeable}. `capabilities` and `pin` are the node's roles; `revision` only makes a
    // binding that calls this read again when the choice or a state changes. `text` is empty for a node that goes where Automatic puts it.
    // `inherited`: the pin is not the node's own but the one its group (or the workflow) gives it: `inherited` is in the answer, and the node is
    // not `pinned`.
    Q_INVOKABLE QVariantMap badgeFor(const QStringList &capabilities, const QString &pin, int revision, bool inherited = false) const;
    // The note under a pinned badge: data goes between targets each run, when a neighbour of the node runs elsewhere; else empty.
    Q_INVOKABLE QString mixNote(const QString &node) const;
    // The pin a node's card shows as its own: `pin` (the node's provider), unless it is one a model pick made on its own and the workflow runs
    // somewhere (Run on): that pin gives way, as the compiler resolves it, so the card names where the node really goes. `revision` as above.
    Q_INVOKABLE QString ownPin(const QString &node, const QString &pin, int revision) const;
    // How a node's target reads in words ("This computer", "RunPod gx10").
    Q_INVOKABLE QString targetText(const QString &target) const;

signals:
    void changed();
    // The workflow's choice changed (a pick, an undo, another tab): Get ready counts the models by it.
    void workflowChanged();
    // What to tell the person (a pin that left nodes out).
    void message(const QString &text);

private:
    QList<ProviderInstance> instances() const;
    QList<Candidate> candidates() const; // made once per change (instances, answers): the cards ask for them for every node
    void forgetCandidates() { m_candidatesValid = false; }
    QString stateOf(const Candidate &candidate) const;
    QString effective(const QStringList &capabilities, const QString &pin) const;
    void syncWorkflow();
    void syncAutomatic();

    CanvasModel *m_canvas;
    InstancesFn m_instances;
    MakeProvider m_make;
    QList<Candidate> m_candidates; // the last answers, for the instances as they were then
    QString m_workflow;
    QSet<QString> m_automatic; // top-level nodes whose pin is a model pick's own (the layout's host_pin marker)
    mutable QList<Candidate> m_candidatesMade;
    mutable bool m_candidatesValid = false;
    mutable QString m_candidatesStamp; // the files they were made from, as they were (filesStamp): a change elsewhere (Settings, pairing, a pod) shows
    bool m_asked = false;
    bool m_asking = false;
    qint64 m_askedAt = 0;
    int m_revision = 0;
    int m_ticket = 0;
};

} // namespace fugue
