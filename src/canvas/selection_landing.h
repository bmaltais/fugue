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
//   the selection was changed since: Replace                                 refused, in words (what the person did stays)
//                                    Add, Subtract, Intersect                lands on the selection as it is now
//   the stored selection cannot be read, or is of another size               refused, in words
//   Subtract or Intersect with nothing selected                              refused, in words
//   otherwise                                                                lands
//
// A landing is one undo step of the selection: Ctrl+Z gives back the area that was there. A selection that is a rectangle (`rectangle`: the
// free one, or the Region node's) is painted into the selection first, as Select > Modify does, so that it is what the step goes back to.
// A cancelled or failed run lands nothing. A later request takes the place of an earlier one, which then says nothing.

#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QSize>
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
    // The selection when nothing is painted: a rectangle in canvas pixels, empty for none.
    Q_PROPERTY(QRectF rectangle READ rectangle WRITE setRectangle NOTIFY stateChanged FINAL)
    Q_PROPERTY(bool comparing READ comparing WRITE setComparing NOTIFY stateChanged FINAL)
    // Something a landing must not come into is going: a stroke, a drag, a text edit.
    Q_PROPERTY(bool busy READ busy WRITE setBusy NOTIFY stateChanged FINAL)
    // A result is here and waits for `busy` to end.
    Q_PROPERTY(bool waiting READ waiting NOTIFY stateChanged FINAL)

public:
    explicit SelectionLanding(QObject *parent = nullptr) : QObject(parent) {}

    CanvasActions *actions() const { return m_actions; }
    void setActions(CanvasActions *actions);
    CanvasViewModel *view() const { return m_view; }
    void setView(CanvasViewModel *view);
    MaskLayer *selection() const { return m_selection; }
    void setSelection(MaskLayer *selection);
    QRectF rectangle() const { return m_rectangle; }
    void setRectangle(const QRectF &rectangle);
    bool comparing() const { return m_comparing; }
    void setComparing(bool on);
    bool busy() const { return m_busy; }
    void setBusy(bool on);
    bool waiting() const { return m_waiting; }

    // The view asked for this run: what is shown now is what the result is for. `mode` is "replace", "add", "subtract" or "intersect".
    // An earlier request is forgotten.
    Q_INVOKABLE void expect(const QString &run, const QString &mode);
    // Whatever is expected lands nothing (the view was closed).
    Q_INVOKABLE void forget();

signals:
    void partsChanged();
    void stateChanged();
    // A result was put into the selection (`changed` false: it is what was selected already, nothing was done).
    void landed(bool changed);
    // Words for the person: why a result was not put in (`refused`), or what to know about one that was.
    void said(const QString &words, bool refused);

private:
    struct Request {
        QString run, canvas, revision, store, mode, hash; // `hash`: the result, empty until the run ends ok
        QSize size;
        quint64 edits = 0;
    };

    void onMade(const QString &run, const QString &canvas, const QString &hash);
    void onFinished(const QString &run, const QString &status);
    void settleLater();
    void settle();
    void refuse(const QString &words);
    void setWaiting(bool on);
    void selectionEdited();
    QString storeRoot() const;

    QPointer<CanvasActions> m_actions;
    QPointer<CanvasViewModel> m_view;
    QPointer<MaskLayer> m_selection;
    QRectF m_rectangle;
    bool m_comparing = false;
    bool m_busy = false;
    bool m_waiting = false;
    bool m_wasEmpty = true;
    quint64 m_edits = 0; // how often the selection was changed
    std::optional<Request> m_request;
};

} // namespace fugue
