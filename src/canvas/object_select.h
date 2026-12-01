#pragma once

// Object select in the Canvas view (#238, slice 4; docs/masking.md "Select by click"; docs/ui-ergonomics.md Decisions, 2026-12-01): the tool where a
// click selects the part of the picture under the pointer and a drag draws a box around an object and selects the whole object. This is the
// model; the pointer (ObjectSelectPointer.qml) only maps the mouse to canvas pixels and draws `markers`. It is an object of the view with no
// window, beside SelectionLanding, and it asks the action `select-object` through CanvasActions::generate (the click is the request's `include`
// point, the drag its `box`) and lands the result through SelectionLanding::expect: a click is one run, one landing, one undo step.
//
// One click or one drag is one `ClickedObject`: how its result joins the selection (`mode`: replace, add, subtract, intersect) and one point or
// one box. The modes are the tool's own and the row's (MaskTools::modeFor: Shift adds, Alt subtracts, Shift+Alt intersects, else the row's), not
// the action's. A click gives SAM's best mask for the part under it (a shirt, a face), a box the whole object (PR 1's proof); there is no exclude
// point, no refinement of an earlier click and no base for the landing: each click is its own object, joined by its own mode.
//
// What is where. `waiting` clicks are in the order made (at most 8), `running` is the click whose run is going or whose result is not yet in the
// selection, `held` the click that cannot run yet (the pack is not installed or not trusted, the models are not here), `done` the clicks whose result
// is shown as the selection now. `running` knows three more things, each its own: its run has ended (`finished`); its result is not wanted, the
// landing has forgotten it (`dropped`: a newer New, Escape, Cancel); it belongs to an object that has ended (`ended`: no marker, and the landing
// judges its result). The state is derived and stored nowhere else: Running (a click that is not dropped runs, or one waits), Held, Idle. A dropped run
// that is still ending (the pack ignores a cancel for seconds) is Idle: a click then waits for its end and starts.
//
//   State    Event                                           Next      Does
//   Idle     click or drag that can run                      Running   generate(include or box), landing.expect(run, mode); behind a dropped run that
//                                                                       is still ending it waits for that end
//   Idle     click, something is missing                     Held      the pack, trust or the models: the task bar says it and offers it
//   any      click that is refused (see below)               same      said(words); nothing is dropped for it
//   Running  New                                             Running   the run is dropped (landing.forget() while its request is the open one) and the
//                                                                       waiting clicks go; this one waits for the run to end (nothing is cancelled
//                                                                       for a newer click)
//   Running  Add, Subtract or Intersect                      Running   appended (at most 8, else refused)
//   Running  its run ends ok and the result is in            Idle or   the next waiting click starts (never from the run's own event, and
//                                                            Running   never while the landing has a request open: expect() forgets it)
//   Running  its run ends ok and nothing is in (the landing  Idle      the waiting clicks go; the landing or the task bar has said why
//            refused it, or the result is of no use)
//   Running  its run fails, nothing found                    Idle      the waiting clicks go; the task bar says why
//   Running  its run fails: pack not trusted, no model       Held      the waiting clicks go
//   Running  its run is cancelled by someone else (the       Idle      the waiting clicks go, said(words)
//            Queue, the command line)
//   Running  a dropped run ends, in whatever way             same      the next waiting click starts; those made since it was dropped are not its
//   Running  Escape; any cancel of the actions (the bar's    Idle      the waiting clicks go, the run is dropped and cancelled; the selection as it was
//            Cancel, another view's bar)
//   Running  the next click's turn, and it is refused        Idle      the ones behind it go too, said(words)
//   Running  the selection is changed by anything else       same or   the waiting clicks go, said(words): they were for the selection before. What
//            (a stroke, a rectangle, Deselect, an undo)      Idle      runs stays for the landing to judge
//   Held     select() (the bar's Select)                     Running   or Held again: it is tried against the head as it is now; refused, it stays held
//   Held     any click that is not refused                   as Idle   it replaces the held one
//   any      another canvas, revision or size; the tool is   Idle      the waiting, the held and the markers go; a run that goes has ended
//            put down; Compare                                         (no marker, the landing judges its result)
//   any      the selection is no result of ours any more     same      the markers of what was done go
//
// Refused at once, in words, with no run and nothing dropped: no canvas, Compare on, an older version shown ("Select works on the latest version."),
// the action missing or broken or one that takes no click, a point outside the canvas (PointPrompt, the engine's own check), Subtract or Intersect
// with nothing selected (and nothing coming that selects), another run of this window going, a Graph's or a Batch's too ("Another run is going.
// Click again when it is done."; a run of the command line is not seen: the click waits in the queue behind it), 8 clicks waiting.
//
// Markers (`markers`): per click {kind: "point" with x and y, or "box" with x1, y1, x2, y2 (canvas pixels, the box's edges), sign ("+" or "−"),
// hollow}. Hollow: waiting, running or held. Filled: the result is the selection shown (the landing's `resultShown`), and only then. A New or an
// Intersect that landed starts the list again (what Intersect cut away is no longer marked); Add and Subtract add theirs, the newest `mostMarkers`.

#include <QList>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <deque>
#include <optional>
#include <variant>

#include "canvas/canvas_actions.h"
#include "canvas/canvas_view_model.h"
#include "canvas/mask_layer.h"
#include "canvas/selection_landing.h"
#include "engine/canvas_action.h"

namespace fugue {

// One click or one drag: how its result joins the selection, and where.
struct ClickedObject {
    QString mode;                                         // replace, add, subtract, intersect
    std::variant<QPoint, canvas::BoxCorners> aim;         // the pixel under the pointer, or the two edges of a drag, in canvas pixels
    bool isBox() const { return std::holds_alternative<canvas::BoxCorners>(aim); }
};

class ObjectSelect : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(fugue::CanvasActions *actions READ actions WRITE setActions NOTIFY partsChanged FINAL)
    Q_PROPERTY(fugue::CanvasViewModel *view READ view WRITE setView NOTIFY partsChanged FINAL)
    Q_PROPERTY(fugue::MaskLayer *selection READ selection WRITE setSelection NOTIFY partsChanged FINAL)
    Q_PROPERTY(fugue::SelectionLanding *landing READ landing WRITE setLanding NOTIFY partsChanged FINAL)
    // The action it asks for, a template of the library (the person's own first).
    Q_PROPERTY(QString action READ action WRITE setAction NOTIFY partsChanged FINAL)
    // The tool is the current one and can be used (not while Compare is on). Put down, it ends the object.
    Q_PROPERTY(bool armed READ armed WRITE setArmed NOTIFY stateChanged FINAL)
    // "idle", "running" or "held".
    Q_PROPERTY(QString state READ stateName NOTIFY stateChanged FINAL)
    Q_PROPERTY(bool held READ held NOTIFY heldChanged FINAL)
    // Something that Escape drops: a click that waits, runs or is held.
    Q_PROPERTY(bool active READ active NOTIFY stateChanged FINAL)
    Q_PROPERTY(QVariantList markers READ markers NOTIFY markersChanged FINAL) // signalled when they differ, not at every change of a run

public:
    explicit ObjectSelect(QObject *parent = nullptr);

    static constexpr int most = 8; // clicks that wait
    static constexpr int mostMarkers = 12; // markers of what is done

    CanvasActions *actions() const { return m_actions; }
    void setActions(CanvasActions *actions);
    CanvasViewModel *view() const { return m_view; }
    void setView(CanvasViewModel *view);
    MaskLayer *selection() const { return m_selection; }
    void setSelection(MaskLayer *selection);
    SelectionLanding *landing() const { return m_landing; }
    void setLanding(SelectionLanding *landing);
    QString action() const { return m_action; }
    void setAction(const QString &id);
    bool armed() const { return m_armed; }
    void setArmed(bool on);
    enum class State { Idle, Running, Held };
    State state() const;
    QString stateName() const;
    bool held() const { return m_held.has_value(); }
    bool active() const { return (m_running && !m_running->dropped) || m_held.has_value() || !m_waiting.empty(); }
    QVariantList markers() const { return m_markers; }

    // A click: the pixel under the pointer (canvas pixels, whole numbers; one outside the canvas is refused in words). A drag: the pixel
    // pressed and the pixel released, in any order; the box has both (and so always an area) and is cut to the canvas. `mode`: how it joins the
    // selection (MaskTools::modeFor).
    Q_INVOKABLE void click(int x, int y, const QString &mode);
    Q_INVOKABLE void drag(int x1, int y1, int x2, int y2, const QString &mode);
    // The task bar's Select while a click is held: tried again.
    Q_INVOKABLE void select();
    // Escape or Cancel: drops what waits, runs or is held, cancels our run, and the selection stays as it was. True when there was something.
    Q_INVOKABLE bool escape();
    // The object ends: what waits, the held click and the markers go; a run that goes stays for the landing to judge.
    Q_INVOKABLE void end();

signals:
    void partsChanged();
    void stateChanged();
    void heldChanged();
    void markersChanged();
    // A click was taken (it runs, waits or is held): what was said of the ones before it is over.
    void taken();
    // A click is held now, also when one was held before: the task bar takes the action and offers what is missing.
    void holding();
    // Why a click was not run, in words (the view shows it over the picture).
    void said(const QString &words, bool refused);

private:
    struct Running {
        ClickedObject object;
        QString run;
        bool finished = false; // its run has ended
        bool landed = false;   // its result is in the selection (or changed nothing)
        bool dropped = false;  // its result is not wanted: the landing has forgotten it
        bool ended = false;    // its object has ended: no marker, and the landing judges its result
    };
    enum class Start { Started, Held, Refused };

    void submit(ClickedObject object);
    QString whyNot(const ClickedObject &object, bool queued) const;
    QVariantMap row() const; // the action's, empty when the library has none
    bool somethingIsComing() const;
    Start startOne(const ClickedObject &object);
    void advanceLater();
    void advance();
    void onFinished(const QString &run, const QString &status);
    void onLanded(bool changed, const QString &run);
    void onForeignEdit();
    void onCancelling();
    void drop();
    void dropWaiting(const QString &words = {});
    void hold(const ClickedObject &object);
    void syncDone();
    void syncLater();
    void checkKey();
    void changed(); // state and markers
    QString keyOfView() const;
    QVariantMap markerOf(const ClickedObject &object, bool hollow) const;
    QVariantList markersNow() const;
    void readMarkers();

    QPointer<CanvasActions> m_actions;
    QPointer<CanvasViewModel> m_view;
    QPointer<MaskLayer> m_selection;
    QPointer<SelectionLanding> m_landing;
    QString m_action = QStringLiteral("select-object");
    bool m_armed = false;
    QString m_key; // the canvas, revision and size the clicks are for
    std::deque<ClickedObject> m_waiting;
    std::optional<Running> m_running;
    std::optional<ClickedObject> m_held;
    QList<ClickedObject> m_done;                // what the selection shown is made of, by these clicks
    std::optional<ClickedObject> m_justLanded;  // a landing of ours, until the markers are brought up to date
    bool m_foreign = false;                     // a landing that is not ours came in
    bool m_advanceQueued = false, m_syncQueued = false;
    bool m_wasHeld = false;
    QVariantList m_markers; // as last signalled
};

} // namespace fugue
