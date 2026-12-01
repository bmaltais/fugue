#pragma once

// Where a select action's result goes in the Canvas view (#238; docs/masking.md "A mask as a canvas selection"): the view says which run it
// asked for (expect()), CanvasActions says what the run made (selectionMade), and this puts it into the view's selection, or says in words
// why not. It is an object of the view, with no window of its own, and it dies with the view: a view that is gone lands nothing.
//
// What it knows of the request: the run, the canvas, the revision and size that were shown, the mode (replace, add, subtract, intersect:
// view state, in no node, key or replay) and how many times the selection had been changed. Nothing is done in the run's event: the result is
// put in by a queued call, and everything is looked at again then.
//
//   the view shows another canvas, the canvas is gone, or another store     nothing, and no words
//   a stroke, a drag or a text edit is going (`busy`, or a stroke on the     waits for its end, then looks at everything again; the result is
//   selection itself)                                                        kept however long that takes
//   an older revision is shown, or Compare is on                             refused, in words
//   the latest version is another, of the same size                          lands, with a notice
//   the canvas has another size                                              refused, in words
//   the selection was changed since: Replace                                 refused, in words (the newer edit wins and stays)
//                                    Add, Subtract, Intersect                lands on the selection as it is now
//   the stored selection cannot be read, or is of another size               refused, in words
//   Subtract or Intersect with nothing selected                              refused, in words
//   otherwise                                                                lands
//
// What the shown selection came from (#238 slice 2): the person's own, or a result made in an area (a rectangle, with the hash of the painted
// selection when there was one) or in the whole picture. A landing makes it the latter and remembers the area the request
// carried (an Add, Subtract or Intersect that changed nothing leaves it, and one that leaves nothing selected forgets it); it holds until the selection is changed by anything else (a stroke, a new rectangle, a deselect, an undo or redo, another canvas, another
// size, the view emptied: whatever moves the count of changes). The landing's own edit is not one, nor what the view does about it at once (the free
// rectangle gives way to the painted selection). A refused, cancelled or failed run leaves
// what was remembered. The task bar reads it (`resultShown`, `resultArea`) so that trying other words looks again where the person pointed,
// not in the result.
//
// What the view does itself is no edit: another canvas shown and this one again, or a picture read again, empties the selection, and an
// empty one (or the rectangle that was there) is nobody's newer work, so Replace lands.
// A landing is one undo step of the selection: Ctrl+Z gives back the area that was there, the rectangle itself when it was one
// (MaskLayer::rectangle).
// A cancelled or failed run lands nothing. A later request takes the place of an earlier one, which then says nothing.

#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QSize>
#include <QVariantMap>
#include <QString>
#include <QtQmlIntegration/qqmlintegration.h>

#include <optional>

#include "canvas/canvas_actions.h"
#include "canvas/canvas_view_model.h"
#include "canvas/mask_layer.h"

namespace fugue {

class SelectionLanding : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(fugue::CanvasActions *actions READ actions WRITE setActions NOTIFY partsChanged FINAL)
    Q_PROPERTY(fugue::CanvasViewModel *view READ view WRITE setView NOTIFY partsChanged FINAL)
    Q_PROPERTY(fugue::MaskLayer *selection READ selection WRITE setSelection NOTIFY partsChanged FINAL)
    Q_PROPERTY(bool comparing READ comparing WRITE setComparing NOTIFY stateChanged FINAL)
    // Something a landing must not come into is going: a stroke, a drag, a text edit.
    Q_PROPERTY(bool busy READ busy WRITE setBusy NOTIFY stateChanged FINAL)
    // A result is here and waits for `busy` to end.
    Q_PROPERTY(bool waiting READ waiting NOTIFY stateChanged FINAL)
    // A request is open: asked for with expect() and not yet landed, refused, forgotten or ended without a result. The next click of Object select
    // (canvas/object_select.h) starts only when it is false: expect() forgets the one before, which would lose a result that is made and not yet in.
    Q_PROPERTY(bool pending READ pending NOTIFY pendingChanged FINAL)
    // The selection shown is a select action's result (not the person's own), and the area it was made in: {x, y, width, height[, selection]}
    // in canvas pixels, empty for the whole picture.
    Q_PROPERTY(bool resultShown READ resultShown NOTIFY resultChanged FINAL)
    Q_PROPERTY(QVariantMap resultArea READ resultArea NOTIFY resultChanged FINAL)

public:
    explicit SelectionLanding(QObject *parent = nullptr) : QObject(parent) {}

    CanvasActions *actions() const { return m_actions; }
    void setActions(CanvasActions *actions);
    CanvasViewModel *view() const { return m_view; }
    void setView(CanvasViewModel *view);
    MaskLayer *selection() const { return m_selection; }
    void setSelection(MaskLayer *selection);
    bool comparing() const { return m_comparing; }
    void setComparing(bool on);
    bool busy() const { return m_busy; }
    void setBusy(bool on);
    bool waiting() const { return m_waiting; }
    bool pending() const { return m_request.has_value(); }
    QString pendingRun() const { return m_request ? m_request->run : QString(); } // the run of the open request
    bool resultShown() const { return m_shown.has_value(); }
    QVariantMap resultArea() const { return m_shown.value_or(QVariantMap()); }

    // The view asked for this run: what is shown now is what the result is for. `mode` is "replace", "add", "subtract" or "intersect".
    // `area`: where the run looks, {x, y, width, height[, selection]} in canvas pixels; empty (or no width) is the whole picture.
    // An earlier request is forgotten.
    Q_INVOKABLE void expect(const QString &run, const QString &mode, const QVariantMap &area = {});
    // Whatever is expected lands nothing (the view was closed).
    Q_INVOKABLE void forget();

signals:
    void partsChanged();
    void stateChanged();
    void pendingChanged();
    void resultChanged();
    // The result of `run` was put into the selection (`changed` false: it is what was selected already, nothing was done).
    void landed(bool changed, const QString &run);
    // The selection was changed by anything but a landing: a stroke, a rectangle, a deselect, an undo, the view that emptied it.
    void changedElsewhere();
    // Words for the person: why a result was not put in (`refused`), or what to know about one that was.
    void said(const QString &words, bool refused);

private:
    struct Request {
        QString run, canvas, revision, store, mode, hash; // `hash`: the result, empty until the run ends ok
        QVariantMap area; // where the run looks: empty is the whole picture
        QSize size;
        quint64 edits = 0;
        QRectF rectangle;
        bool viewReset = false; // the view emptied the selection since
    };

    void onMade(const QString &run, const QString &canvas, const QString &hash);
    void onFinished(const QString &run, const QString &status);
    void settleLater();
    void settle();
    void refuse(const QString &words);
    void setWaiting(bool on);
    void selectionEdited();
    void edited();
    void rectangleEdited();
    void forgetResult();
    void viewReset();
    bool editedSince() const;
    QString storeRoot() const;

    QPointer<CanvasActions> m_actions;
    QPointer<CanvasViewModel> m_view;
    QPointer<MaskLayer> m_selection;
    bool m_comparing = false;
    bool m_busy = false;
    bool m_waiting = false;
    bool m_wasEmpty = true;
    bool m_settling = false; // a landing's own edit, and what the view does about it, is going
    quint64 m_edits = 0; // how often the selection was changed
    std::optional<QVariantMap> m_shown; // the selection shown is a result: made in this area (empty: the whole picture)
    std::optional<Request> m_request;
};

} // namespace fugue
