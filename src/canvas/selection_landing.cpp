#include "canvas/selection_landing.h"

#include "engine/canvas_store.h"

namespace fugue {

void SelectionLanding::setActions(CanvasActions *actions) {
    if (actions == m_actions)
        return;
    if (m_actions)
        disconnect(m_actions, nullptr, this, nullptr);
    m_actions = actions;
    if (actions) {
        connect(actions, &CanvasActions::selectionMade, this, &SelectionLanding::onMade);
        connect(actions, &CanvasActions::finished, this, &SelectionLanding::onFinished);
    }
    emit partsChanged();
}

void SelectionLanding::setView(CanvasViewModel *view) {
    if (view == m_view)
        return;
    m_view = view;
    emit partsChanged();
}

void SelectionLanding::setSelection(MaskLayer *selection) {
    if (selection == m_selection)
        return;
    if (m_selection)
        disconnect(m_selection, nullptr, this, nullptr);
    m_selection = selection;
    m_wasEmpty = !selection || selection->isEmpty();
    ++m_edits;
    if (selection) {
        connect(selection, &MaskLayer::historyChanged, this, &SelectionLanding::selectionEdited);
        connect(selection, &MaskLayer::strokingChanged, this, &SelectionLanding::settleLater);
    }
    emit partsChanged();
}

// A mask that was empty and still is (a canvas shown again, a picture read) is no change.
void SelectionLanding::selectionEdited() {
    const bool empty = !m_selection || m_selection->isEmpty();
    if (!empty || !m_wasEmpty)
        ++m_edits;
    m_wasEmpty = empty;
}

void SelectionLanding::setRectangle(const QRectF &rectangle) {
    if (rectangle == m_rectangle)
        return;
    m_rectangle = rectangle;
    ++m_edits;
    emit stateChanged();
}

void SelectionLanding::setComparing(bool on) {
    if (on == m_comparing)
        return;
    m_comparing = on;
    emit stateChanged();
}

void SelectionLanding::setBusy(bool on) {
    if (on == m_busy)
        return;
    m_busy = on;
    emit stateChanged();
    if (!on)
        settleLater();
}

void SelectionLanding::setWaiting(bool on) {
    if (on == m_waiting)
        return;
    m_waiting = on;
    emit stateChanged();
}

QString SelectionLanding::storeRoot() const {
    return m_view && !m_view->storeRoot().isEmpty() ? canvas::CanvasStore(m_view->storeRoot()).root() : canvas::CanvasStore::forSession().root();
}

void SelectionLanding::expect(const QString &run, const QString &mode) {
    forget();
    if (run.isEmpty() || !m_view || !m_selection || m_view->canvasId().isEmpty())
        return;
    Request request;
    request.run = run;
    request.canvas = m_view->canvasId();
    request.revision = m_view->revisionB();
    request.store = storeRoot();
    request.mode = mode;
    request.size = m_view->pictureSize();
    request.edits = m_edits;
    m_request = request;
}

void SelectionLanding::forget() {
    m_request.reset();
    setWaiting(false);
}

void SelectionLanding::onMade(const QString &run, const QString &canvas, const QString &hash) {
    if (!m_request || m_request->run != run || m_request->canvas != canvas)
        return;
    m_request->hash = hash;
    settleLater(); // never here: this is the run's event
}

void SelectionLanding::onFinished(const QString &run, const QString &) {
    if (m_request && m_request->run == run && m_request->hash.isEmpty())
        forget(); // cancelled, failed, or it made nothing
}

void SelectionLanding::settleLater() {
    if (m_request && !m_request->hash.isEmpty())
        QMetaObject::invokeMethod(this, &SelectionLanding::settle, Qt::QueuedConnection);
}

void SelectionLanding::refuse(const QString &words) {
    forget();
    emit said(words, true);
}

void SelectionLanding::settle() {
    if (!m_request || m_request->hash.isEmpty())
        return;
    if (!m_view || !m_selection || m_view->canvasId() != m_request->canvas || storeRoot() != m_request->store)
        return forget(); // another canvas: nothing
    if (m_busy || m_selection->stroking())
        return setWaiting(true);
    const canvas::CanvasStore store(m_request->store);
    const Result<canvas::CanvasInfo> info = store.info(m_request->canvas);
    if (!info)
        return forget(); // the canvas is gone
    if (info->head != m_view->head()) {
        m_view->refresh(); // the view has not heard of it yet
        if (!m_request || !m_view || !m_selection || m_view->canvasId() != m_request->canvas)
            return forget();
        if (m_busy || m_selection->stroking())
            return setWaiting(true);
    }
    if (m_comparing)
        return refuse(tr("The selection was not put in: Compare is on. Turn it off and run it again."));
    if (m_view->head().isEmpty() || m_view->revisionB() != m_view->head())
        return refuse(tr("The selection was not put in: an older version of the canvas is shown. Go back to the latest and run it again."));
    const QSize size = m_view->pictureSize();
    if (size != m_request->size || m_selection->imageSize() != size)
        return refuse(tr("The selection was not put in: the canvas changed size meanwhile. Run it again."));
    const QString mode = m_request->mode;
    if (mode == QLatin1String("replace") && m_edits != m_request->edits)
        return refuse(tr("The selection was not put in: you changed the selection meanwhile. Run it again to replace it."));
    const Result<mask::MaskPaint> found = store.selection(m_request->hash);
    if (!found)
        return refuse(tr("The selection was not put in: %1").arg(found.error().message));
    if (found->width() != size.width() || found->height() != size.height())
        return refuse(tr("The selection was not put in: the canvas changed size meanwhile. Run it again."));
    // The selection as it is: what is painted, else the rectangle.
    const bool painted = !m_selection->isEmpty();
    mask::MaskPaint area = m_selection->paint();
    if (!painted && !m_rectangle.isEmpty())
        area.fillRect(m_rectangle.x(), m_rectangle.y(), m_rectangle.width(), m_rectangle.height());
    if (area.isEmpty() && mode == QLatin1String("subtract"))
        return refuse(tr("The selection was not put in: there is none to subtract it from."));
    if (area.isEmpty() && mode == QLatin1String("intersect"))
        return refuse(tr("The selection was not put in: there is none to intersect it with."));
    const std::optional<std::vector<uint8_t>> next = MaskLayer::combined(area, found.value(), mode);
    if (!next)
        return forget(); // no such mode
    const bool moved = m_request->revision != m_view->head();
    forget(); // before the edit: what it leads to may ask for the next one
    const bool changed = *next != area.pixels();
    if (changed) {
        if (!painted && !area.isEmpty())
            m_selection->fillRect(m_rectangle.x(), m_rectangle.y(), m_rectangle.width(), m_rectangle.height(), false);
        m_selection->combine(found.value(), mode);
    }
    const bool nothingLeft = changed && m_selection->isEmpty();
    emit landed(changed);
    if (nothingLeft)
        emit said(tr("Nothing is left selected. Undo brings the selection back."), false);
    else if (moved)
        emit said(tr("The canvas changed while the selection was being made, so it may not fit."), false);
}

} // namespace fugue
