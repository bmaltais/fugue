#pragma once

// Run on (#405, spec 8.3): where the workflow and each node run, as the window offers it. The run bar, the Get ready sheet and the App
// view show one choice for the whole workflow (`graph.run_on`: Automatic, This computer, a paired helper host, a RunPod instance); a node
// card shows where its node goes and lists the targets that can run that node's kind (`Node.provider`, the person's own pin); a selection or
// a group card pins all the nodes the chosen target can run in one undo step. The capability rules are engine/run_targets.h's: the
// same ones selectProvider applies, so a pin is never set on a target that cannot run the node.
//
// A workflow left on Automatic follows this computer's "Run AI nodes on" (settings.json run_on, #941; engine/run_targets.h
// effectiveRunOn): the summary, the badges and the menus show where that is, and `workflow` stays what the file says.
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
    // The workflow's choice as the file says it: "" is Automatic, "local" This computer, else an instance's name.
    Q_PROPERTY(QString workflow READ workflow NOTIFY changed)
    Q_PROPERTY(QString workflowText READ workflowText NOTIFY changed) // "Automatic", "This computer", the instance's name, or "gx10 (your default)"
    // The workflow is left on Automatic and this computer's setting says where that is.
    Q_PROPERTY(bool following READ following NOTIFY changed)
    // This computer's "Run AI nodes on" as it applies ("" Automatic), and the name it holds that is not set up any more.
    Q_PROPERTY(QString computerDefault READ computerDefault NOTIFY changed)
    Q_PROPERTY(QString missingDefault READ missingDefault NOTIFY changed)
    // The workflow's choice is a place this computer's setting could be set to and is not ("Always use on this computer").
    Q_PROPERTY(bool canSetDefault READ canSetDefault NOTIFY changed)
    Q_PROPERTY(QString workflowState READ workflowState NOTIFY changed) // "ready", "not_running", "not_answering" or "unknown"
    // The menu rows of the workflow's choice (WidgetMenu entries): {text, value, detail, checked, place, placeHost, dim}.
    Q_PROPERTY(QVariantList workflowEntries READ workflowEntries NOTIFY changed)
    // Changes with everything a badge reads (the choice, the targets' states): a binding that calls badgeFor() passes it.
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(bool asking READ asking NOTIFY changed) // the instances are being asked
    // The run bar's summary of where the workflow runs (changes with every edit, as a pin does): "Automatic", "RunPod", or "RunPod · 1 differs".
    Q_PROPERTY(QString summaryText READ summaryText NOTIFY summaryChanged)
    // The glyph kind of where the workflow runs ("local", "host", "cloud"), empty for Automatic.
    Q_PROPERTY(QString summaryKind READ summaryKind NOTIFY summaryChanged)
    // The top-level nodes that do not run on the default: [{node, title, text, kind}].
    Q_PROPERTY(QVariantList differing READ differing NOTIFY summaryChanged)
    // The default or any node resolves to a RunPod instance (the pod bills while it is up).
    Q_PROPERTY(bool billed READ billed NOTIFY summaryChanged)

public:
    using InstancesFn = std::function<QList<ProviderInstance>()>;
    // `instances` is the providers.json of now (default: loadProviderInstances(providersPath())); `make` makes a provider (default:
    // createProvider; a test gives fakes).
    explicit RunOnModel(CanvasModel *canvas, InstancesFn instances = {}, MakeProvider make = {}, QObject *parent = nullptr);

    QString workflow() const { return m_workflow; }
    QString workflowText() const;
    QString workflowState() const;
    QVariantList workflowEntries() const;
    bool following() const { return m_workflow.isEmpty() && !m_default.target.isEmpty(); }
    QString computerDefault() const { return m_default.target; }
    QString missingDefault() const { return m_default.missing; }
    bool canSetDefault() const;
    int revision() const { return m_revision; }
    bool asking() const { return m_asking; }
    QString summaryText() const;
    QString summaryKind() const;
    QVariantList differing() const;
    bool billed() const;

    // Describes the instances (not when it was done in the last 30 s, unless `force`); `changed` follows.
    Q_INVOKABLE void refresh(bool force = false);
    // The workflow's choice, as one undo step ("auto" and "" are Automatic). A target nothing offers is still set: it is the person's, and the
    // run says why it cannot go there.
    Q_INVOKABLE void setWorkflow(const QString &target);
    // "Make X the workflow default" from a node's menu: the workflow's choice becomes `target`, and the nodes of `nodes` (this level's ids)
    // that were pinned to it follow it instead, as one undo step.
    Q_INVOKABLE void makeDefault(const QStringList &nodes, const QString &target);

    // Reads this computer's setting again (settings.json or providers.json may have changed).
    void syncDefault();

    // The menu rows for placing `nodes` (a node's, the selection's, a group's): "Workflow default (X)", then each target that can run at least
    // one of them (the detail says "3 of 5 nodes" when not all, else its state), checked when every node is pinned there.
    Q_INVOKABLE QVariantList nodeEntries(const QStringList &nodes) const;
    // Pins the nodes the target can run ("auto" clears), in one undo step; {pinned, refused, text} (`text` is what to tell the person, empty
    // when all were pinned). A group card takes the pin as one node (its inner nodes inherit it), and only when every provider node inside
    // can run there.
    Q_INVOKABLE QVariantMap pinNodes(const QStringList &nodes, const QString &target);
    // What a node's header mark says: {text, kind, state, pinned, inherited, placeable, differs, source, billed}.
    // `differs`: the node runs somewhere other than the workflow's default and the person (or a limit) put it there: its own pin, or a node
    // the default cannot run. `source`: "pin" (its own), "group" (inherited), "model" (a pin a model pick made, `model` true) or "default".
    // `billed`: it runs on a RunPod instance. `capabilities` and `pin` are the node's roles; `revision` only makes a
    // binding that calls this read again when the choice or a state changes. `text` is empty for a node that goes where Automatic puts it.
    // `inherited`: the pin is not the node's own but the one its group (or the workflow) gives it: `inherited` is in the answer, and the node is
    // not `pinned`.
    Q_INVOKABLE QVariantMap badgeFor(const QStringList &capabilities, const QString &pin, int revision, bool inherited = false, bool model = false) const;
    // True when the node's pin is one a model pick made on its own (the layout's host_pin marker) and still stands (no workflow default).
    Q_INVOKABLE bool modelPick(const QString &node, int revision) const;
    // The note under a pinned badge: data goes between targets each run, when a neighbour of the node runs elsewhere; else empty.
    Q_INVOKABLE QString mixNote(const QString &node) const;
    // The pin a node's card shows as its own: `pin` (the node's provider), unless it is one a model pick made on its own and the workflow runs
    // somewhere (Run on): that pin gives way, as the compiler resolves it, so the card names where the node really goes. `revision` as above.
    Q_INVOKABLE QString ownPin(const QString &node, const QString &pin, int revision) const;
    // Where the first of `nodes` (this level's ids) that a provider serves runs: the instance's name, or empty for this computer. Its own
    // pin, else its group's, else the workflow's Run on, else where Automatic sends its work now (the scheduler's choice over the last
    // answers; this computer while none is known). No such node: where the workflow's helper work goes. The model picker's chip (#848).
    QString runsOn(const QStringList &nodes) const;
    // Where Automatic sends a node that asks for `needs` (any of them; none: the helper's work): a host's name, or empty for this computer.
    // runsOn's last step, and Get ready's for the nodes with no pin under Automatic (ReadinessEnv::automaticOn, #848).
    QString automaticTarget(const QStringList &needs) const;
    // How a node's target reads in words ("This computer", "RunPod gx10").
    Q_INVOKABLE QString targetText(const QString &target) const;

signals:
    void changed();
    // This computer's setting, as it applies, changed: what is checked and planned is made again.
    void defaultChanged();
    // The workflow's choice changed (a pick, an undo, another tab): Get ready counts the models by it.
    void workflowChanged();
    // Anything the summary reads changed (the default, a pin, a group's, an undo).
    void summaryChanged();
    // Where nodes run may have changed: Run on, this computer's default, a pin (a model pick's too) or the providers' answers (#848). Not
    // emitted for an edit that changes none of them, so what it drives (the banner) is not re-read on every edit.
    void targetsChanged();
    // What to tell the person (a pin that left nodes out).
    void message(const QString &text);
    // A "Start pod: X" row was picked (value "start:X"): the window opens X's Start in Settings > Providers. Nothing is placed or started here.
    void startPodRequested(const QString &name);

private:
    QList<ProviderInstance> instances() const;
    QVariantList podStartEntries(const QStringList &only = {}) const; // `only`: those instances (empty: every one)
    bool askedToStartPod(const QString &value); // value is "start:X": says so to the window and returns true
    QList<Candidate> candidates() const; // made once per change (instances, answers): the cards ask for them for every node
    QString hostOf(const QString &target) const; // `target` as runsOn names it: empty for this computer's own instances and "local"
    void forgetCandidates() { m_candidatesValid = false; }
    void summarize(); // summaryChanged, and targetsChanged when targetsKey() moved
    QString targetsKey() const;
    QString m_targetsKey;
    QString stateOf(const Candidate &candidate) const;
    QString effective(const QStringList &capabilities, const QString &pin) const;
    QString kindOfTarget(const QString &target) const; // "local", "host" or "cloud"
    bool isPod(const QString &target) const;
    struct Placed {
        QString node, target, source;
        bool differs = false;
    };
    QList<Placed> placed() const; // every top-level node a provider can serve, where it goes and whether that differs from the default
    void syncWorkflow();
    void syncAutomatic();
    QString choice() const { return m_workflow.isEmpty() ? m_default.target : m_workflow; } // where the workflow runs

    CanvasModel *m_canvas;
    InstancesFn m_instances;
    MakeProvider m_make;
    QList<Candidate> m_candidates; // the last answers, for the instances as they were then
    QString m_workflow;
    ComputerRunOn m_default;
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
