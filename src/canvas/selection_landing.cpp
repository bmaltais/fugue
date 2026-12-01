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
    if (m_view)
        disconnect(m_view, nullptr, this, nullptr);
    m_view = view;
    forgetResult();
    if (view)
        connect(view, &CanvasViewModel::canvasChanged, this, &SelectionLanding::viewReset);
    emit partsChanged();
}

void SelectionLanding::setSelection(MaskLayer *selection) {
    if (selection == m_selection)
        return;
    if (m_selection)
        disconnect(m_selection, nullptr, this, nullptr);
    m_selection = selection;
    m_wasEmpty = !selection || selection->isEmpty();
    edited();
    if (selection) {
        connect(selection, &MaskLayer::historyChanged, this, &SelectionLanding::selectionEdited);
        connect(selection, &MaskLayer::rectangleChanged, this, &SelectionLanding::rectangleEdited);
        connect(selection, &MaskLayer::imageSizeChanged, this, &SelectionLanding::viewReset);
        connect(selection, &MaskLayer::strokingChanged, this, &SelectionLanding::settleLater);
    }
    emit partsChanged();
}

// A mask that was empty and still is (a canvas shown again, a picture read) is no change.
void SelectionLanding::selectionEdited() {
    const bool empty = !m_selection || m_selection->isEmpty();
    if (!empty || !m_wasEmpty)
        edited();
    m_wasEmpty = empty;
}

// The selection was changed by someone: what is shown is nobody's result any more.
void SelectionLanding::edited() {
    ++m_edits;
    forgetResult();
    if (!m_settling)
        emit changedElsewhere();
}

// While something is painted the rectangle is not the selection (the followed Region node's moves with the Graph), so the result stays shown.
void SelectionLanding::rectangleEdited() {
    if (m_selection && !m_selection->isEmpty())
        ++m_edits;
    else
        edited();
}

void SelectionLanding::forgetResult() {
    if (!m_shown)
        return;
    m_shown.reset();
    emit resultChanged();
}

void SelectionLanding::viewReset() {
    if (m_request)
        m_request->viewReset = true;
    forgetResult();
}

// Whether the person changed the selection since the request: not when the view emptied it and nothing new is there.
bool SelectionLanding::editedSince() const {
    if (m_edits == m_request->edits)
        return false;
    const QRectF rectangle = m_selection->rectangle();
    return !m_request->viewReset || !m_selection->isEmpty() || !(rectangle.isEmpty() || rectangle == m_request->rectangle);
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

namespace {
// {x, y, width, height[, selection]} as the request carries it: nothing else, and an empty map when it has no size (the whole picture).
QVariantMap areaOf(const QVariantMap &given) {
    if (given.value(QStringLiteral("width")).toInt() <= 0 || given.value(QStringLiteral("height")).toInt() <= 0)
        return {};
    QVariantMap area;
    for (const char *key : {"x", "y", "width", "height"})
        area.insert(QLatin1String(key), given.value(QLatin1String(key)).toInt());
    if (const QString hash = given.value(QStringLiteral("selection")).toString(); !hash.isEmpty())
        area.insert(QStringLiteral("selection"), hash);
    return area;
}
} // namespace

void SelectionLanding::expect(const QString &run, const QString &mode, const QVariantMap &area) {
    forget();
    if (run.isEmpty() || !m_view || !m_selection || m_view->canvasId().isEmpty())
        return;
    Request request;
    request.run = run;
    request.canvas = m_view->canvasId();
    request.revision = m_view->revisionB();
    request.store = storeRoot();
    request.mode = mode;
    request.area = areaOf(area);
    request.size = m_view->pictureSize();
    request.edits = m_edits;
    request.rectangle = m_selection->rectangle();
    m_request = request;
    emit pendingChanged();
}

void SelectionLanding::forget() {
    const bool had = m_request.has_value();
    m_request.reset();
    setWaiting(false);
    if (had)
        emit pendingChanged();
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
    if (mode == QLatin1String("replace") && editedSince())
        return refuse(tr("You changed the selection since, so yours was kept. Run it again to replace it."));
    const Result<mask::MaskPaint> found = store.selection(m_request->hash);
    if (!found)
        return refuse(tr("The selection was not put in: %1").arg(found.error().message));
    if (found->width() != size.width() || found->height() != size.height())
        return refuse(tr("The selection was not put in: the canvas changed size meanwhile. Run it again."));
    // The selection as it is: what is painted, else the rectangle.
    const mask::MaskPaint area = m_selection->area();
    if (area.isEmpty() && mode == QLatin1String("subtract"))
        return refuse(tr("The selection was not put in: there is none to subtract it from."));
    if (area.isEmpty() && mode == QLatin1String("intersect"))
        return refuse(tr("The selection was not put in: there is none to intersect it with."));
    const std::optional<std::vector<uint8_t>> next = MaskLayer::combined(area, found.value(), mode);
    if (!next)
        return forget(); // no such mode
    const bool moved = m_request->revision != m_view->head();
    const QVariantMap lookedIn = m_request->area;
    const QString run = m_request->run;
    forget(); // before the edit: what it leads to may ask for the next one
    const bool changed = *next != area.pixels();
    m_settling = true;
    if (changed)
        m_selection->combine(found.value(), mode);
    const bool nothingLeft = changed && m_selection->isEmpty();
    emit landed(changed, run);
    m_settling = false;
    // After its own edit and what the view does about it (the rectangle gives way to the painted selection), which are no one else's: what is
    // shown is this run's result, made in the area it looked in. With nothing painted (a rectangle is the person's) there is no result, and one
    // that changed nothing by joining leaves what was there (the person's own, or an earlier result) as it was.
    if (!m_selection || m_selection->isEmpty()) {
        forgetResult();
    } else if ((changed || mode == QLatin1String("replace")) && m_shown != lookedIn) {
        m_shown = lookedIn;
        emit resultChanged();
    }
    if (nothingLeft)
        emit said(tr("Nothing is left selected. Undo brings the selection back."), false);
    else if (moved)
        emit said(tr("The canvas changed while the selection was being made, so it may not fit."), false);
}

} // namespace fugue
