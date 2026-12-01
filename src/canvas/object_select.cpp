#include "canvas/object_select.h"

#include <QMetaObject>

#include <algorithm>

namespace fugue {

namespace {

// The errors of a run that cannot go on until the person has done something: the task bar says what and offers it.
bool needsPerson(const QString &code) {
    return code == QLatin1String("pack_untrusted") || code == QLatin1String("model_missing") || code == QLatin1String("pack_missing");
}

QVariantMap pointOf(const QPoint &point) { return {{"x", point.x()}, {"y", point.y()}}; }

} // namespace

ObjectSelect::ObjectSelect(QObject *parent) : QObject(parent) {}

void ObjectSelect::setActions(CanvasActions *actions) {
    if (actions == m_actions)
        return;
    if (m_actions)
        disconnect(m_actions, nullptr, this, nullptr);
    m_actions = actions;
    if (actions) {
        connect(actions, &CanvasActions::finished, this, &ObjectSelect::onFinished);
        connect(actions, &CanvasActions::stateChanged, this, &ObjectSelect::advanceLater); // another run ended: the next click may start
        connect(actions, &CanvasActions::cancelling, this, &ObjectSelect::onCancelling);
    }
    emit partsChanged();
}

void ObjectSelect::setView(CanvasViewModel *view) {
    if (view == m_view)
        return;
    if (m_view)
        disconnect(m_view, nullptr, this, nullptr);
    m_view = view;
    m_key = keyOfView();
    if (view) {
        connect(view, &CanvasViewModel::canvasChanged, this, &ObjectSelect::checkKey);
        connect(view, &CanvasViewModel::compareChanged, this, &ObjectSelect::checkKey);
        connect(view, &CanvasViewModel::pictureChanged, this, &ObjectSelect::checkKey);
    }
    emit partsChanged();
}

void ObjectSelect::setSelection(MaskLayer *selection) {
    if (selection == m_selection)
        return;
    m_selection = selection;
    emit partsChanged();
}

void ObjectSelect::setLanding(SelectionLanding *landing) {
    if (landing == m_landing)
        return;
    if (m_landing)
        disconnect(m_landing, nullptr, this, nullptr);
    m_landing = landing;
    if (landing) {
        connect(landing, &SelectionLanding::pendingChanged, this, &ObjectSelect::advanceLater);
        connect(landing, &SelectionLanding::landed, this, &ObjectSelect::onLanded);
        connect(landing, &SelectionLanding::resultChanged, this, &ObjectSelect::syncLater);
        connect(landing, &SelectionLanding::changedElsewhere, this, &ObjectSelect::onForeignEdit);
    }
    emit partsChanged();
}

void ObjectSelect::setAction(const QString &id) {
    if (id == m_action)
        return;
    m_action = id;
    emit partsChanged();
}

void ObjectSelect::setArmed(bool on) {
    if (on == m_armed)
        return;
    m_armed = on;
    if (on)
        m_key = keyOfView();
    else
        end();
    emit stateChanged();
}

ObjectSelect::State ObjectSelect::state() const {
    return (m_running && !m_running->dropped) || !m_waiting.empty() ? State::Running : m_held ? State::Held : State::Idle;
}

QString ObjectSelect::stateName() const {
    switch (state()) {
    case State::Running: return QStringLiteral("running");
    case State::Held: return QStringLiteral("held");
    case State::Idle: break;
    }
    return QStringLiteral("idle");
}

QString ObjectSelect::keyOfView() const {
    if (!m_view)
        return {};
    const QSize size = m_view->pictureSize();
    return QStringLiteral("%1|%2|%3x%4").arg(m_view->canvasId(), m_view->revisionB()).arg(size.width()).arg(size.height());
}

// Another canvas, another revision (a version picked, a layer landed) or another size: what was clicked is for a picture that is not shown.
void ObjectSelect::checkKey() {
    const QString key = keyOfView();
    if (key == m_key)
        return;
    m_key = key;
    end();
}

void ObjectSelect::changed() {
    if (held() != m_wasHeld) {
        m_wasHeld = held();
        emit heldChanged();
    }
    emit stateChanged();
    readMarkers();
}

void ObjectSelect::readMarkers() {
    QVariantList now = markersNow();
    if (now == m_markers)
        return;
    m_markers = std::move(now);
    emit markersChanged();
}

// --- the markers ---

QVariantMap ObjectSelect::markerOf(const ClickedObject &object, bool hollow) const {
    QVariantMap marker{{"sign", object.mode == QLatin1String("subtract") ? QStringLiteral("−") : QStringLiteral("+")}, {"hollow", hollow}};
    if (const auto *box = std::get_if<canvas::BoxCorners>(&object.aim)) {
        marker.insert(QStringLiteral("kind"), QStringLiteral("box"));
        marker.insert(QStringLiteral("x1"), std::min(box->first.x(), box->second.x()));
        marker.insert(QStringLiteral("y1"), std::min(box->first.y(), box->second.y()));
        marker.insert(QStringLiteral("x2"), std::max(box->first.x(), box->second.x()));
        marker.insert(QStringLiteral("y2"), std::max(box->first.y(), box->second.y()));
    } else {
        const QPoint point = std::get<QPoint>(object.aim);
        marker.insert(QStringLiteral("kind"), QStringLiteral("point"));
        marker.insert(QStringLiteral("x"), point.x());
        marker.insert(QStringLiteral("y"), point.y());
    }
    return marker;
}

QVariantList ObjectSelect::markersNow() const {
    QVariantList list;
    if (m_landing && m_landing->resultShown())
        for (const ClickedObject &object : m_done)
            list << markerOf(object, false);
    if (m_running && !m_running->dropped && !m_running->ended)
        list << markerOf(m_running->object, true);
    for (const ClickedObject &object : m_waiting)
        list << markerOf(object, true);
    if (m_held)
        list << markerOf(*m_held, true);
    return list;
}

// What the selection shown is made of. A landing of ours puts its click in (a New one starts the list), anything else that changes the
// selection takes them away; so does a selection that is no result any more. Looked at after the landing is over, not inside it: its own
// edit says "not a result" for a moment before the result is shown again.
void ObjectSelect::syncLater() {
    if (m_syncQueued)
        return;
    m_syncQueued = true;
    QMetaObject::invokeMethod(this, &ObjectSelect::syncDone, Qt::QueuedConnection);
}

void ObjectSelect::onLanded(bool changedNow, const QString &run) {
    if (m_running && m_running->run == run) {
        m_running->landed = true;
        if ((changedNow || m_running->object.mode == QLatin1String("replace")) && !m_running->ended)
            m_justLanded = m_running->object;
    } else {
        m_foreign = true;
    }
    syncLater();
}

void ObjectSelect::syncDone() {
    m_syncQueued = false;
    if (!m_landing || !m_landing->resultShown() || m_foreign) {
        m_done.clear();
    } else if (m_justLanded) {
        // New starts the list. Intersect keeps only what is in both, so the clicks of what it cut away are no longer marks of the selection.
        if (m_justLanded->mode == QLatin1String("replace") || m_justLanded->mode == QLatin1String("intersect"))
            m_done.clear();
        m_done << *m_justLanded;
        if (m_done.size() > mostMarkers)
            m_done.removeFirst();
    }
    m_justLanded.reset();
    m_foreign = false;
    readMarkers();
}

// --- clicks ---

void ObjectSelect::click(int x, int y, const QString &mode) { submit({mode, QPoint(x, y)}); }

void ObjectSelect::drag(int x1, int y1, int x2, int y2, const QString &mode) {
    const QSize size = m_view ? m_view->pictureSize() : QSize();
    const auto held = [](int v, int most) { return std::clamp(v, 0, std::max(0, most)); };
    submit({mode, canvas::BoxCorners{QPoint(held(std::min(x1, x2), size.width()), held(std::min(y1, y2), size.height())),
                                     QPoint(held(std::max(x1, x2) + 1, size.width()), held(std::max(y1, y2) + 1, size.height()))}});
}

QVariantMap ObjectSelect::row() const {
    for (const QVariant &row : m_actions->actions())
        if (row.toMap().value(QStringLiteral("id")).toString() == m_action)
            return row.toMap();
    return {};
}

bool ObjectSelect::somethingIsComing() const {
    const auto selects = [](const ClickedObject &object) { return object.mode == QLatin1String("replace") || object.mode == QLatin1String("add"); };
    return (m_running && !m_running->dropped && selects(m_running->object)) || std::any_of(m_waiting.begin(), m_waiting.end(), selects);
}

// Why this click cannot run, in words; "" when it can. `queued`: its turn has come (it was let in before, so the queue and the run that is going are
// no matter).
QString ObjectSelect::whyNot(const ClickedObject &object, bool queued) const {
    if (!m_actions || !m_view || !m_landing || !m_selection || m_view->canvasId().isEmpty())
        return tr("Open a canvas first.");
    if (m_landing->comparing())
        return tr("Turn Compare off to select an object.");
    if (m_view->head().isEmpty() || m_view->revisionB() != m_view->head())
        return tr("Select works on the latest version.");
    if (const QString why = m_actions->whyNotSelect(m_action, false); !why.isEmpty())
        return why;
    if (!row().value(QStringLiteral("needsPoints")).toBool())
        return tr("The action “%1” of your library takes no click, so it was not run. Give its template another name.").arg(m_action);
    const auto *point = std::get_if<QPoint>(&object.aim);
    const auto *box = std::get_if<canvas::BoxCorners>(&object.aim);
    if (const Result<canvas::PointPrompt> prompt = canvas::PointPrompt::make(point ? QList<QPoint>{*point} : QList<QPoint>{},
                                                                             box ? std::optional(*box) : std::nullopt, m_view->pictureSize()); !prompt)
        return prompt.error().message;
    const bool nothingSelected = m_selection->isEmpty() && m_selection->rectangle().isEmpty();
    if (nothingSelected && !somethingIsComing()) {
        if (object.mode == QLatin1String("subtract"))
            return tr("Nothing is selected to take it from.");
        if (object.mode == QLatin1String("intersect"))
            return tr("Nothing is selected to intersect it with.");
    }
    if (m_actions->othersGoing() || (!m_running && m_actions->busy()))
        return tr("Another run is going. Click again when it is done.");
    if (!queued) {
        if (int(m_waiting.size()) >= most && object.mode != QLatin1String("replace"))
            return tr("Wait for the clicks before.");
    }
    return {};
}

void ObjectSelect::submit(ClickedObject object) {
    if (!m_armed) {
        emit said(tr("Pick Object select first."), true);
        return;
    }
    if (m_actions && row().isEmpty())
        m_actions->refresh(); // a template added to the library since the actions were read, as the bar's menus look again
    if (const QString why = whyNot(object, false); !why.isEmpty()) {
        emit said(why, true);
        return;
    }
    emit taken();
    m_held.reset(); // a new click takes the place of the one that could not run
    if (object.mode == QLatin1String("replace")) {
        // The latest New wins: what waits is dropped and what runs lands nowhere. Nothing is cancelled for it (a run is short, and the model keeps its
        // picture): it starts when the run that goes has ended.
        m_waiting.clear();
        drop();
    }
    m_waiting.push_back(std::move(object));
    advance();
}

void ObjectSelect::select() {
    if (!m_held)
        return;
    if (const QString why = whyNot(*m_held, false); !why.isEmpty()) {
        emit said(why, true);
        return;
    }
    emit taken();
    m_waiting.clear();
    m_waiting.push_back(*m_held);
    m_held.reset();
    advance();
}

// The result of the run that goes is not wanted: its request is the landing's to forget, if it is still the open one.
void ObjectSelect::drop() {
    if (!m_running || m_running->dropped)
        return;
    m_running->dropped = true;
    if (m_landing && m_landing->pendingRun() == m_running->run)
        m_landing->forget();
}

void ObjectSelect::dropWaiting(const QString &words) {
    if (m_waiting.empty())
        return;
    m_waiting.clear();
    if (!words.isEmpty())
        emit said(words, true);
}

void ObjectSelect::hold(const ClickedObject &object) {
    m_held = object;
    m_waiting.clear();
    emit holding();
}

ObjectSelect::Start ObjectSelect::startOne(const ClickedObject &object) {
    if (const QString why = whyNot(object, true); !why.isEmpty()) {
        emit said(why, true);
        return Start::Refused;
    }
    QVariantMap request{{"action", m_action}, {"canvas", m_view->canvasId()}, {"revision", m_view->revisionB()}};
    if (const QString layer = m_view->regionLayer(); !layer.isEmpty())
        request.insert(QStringLiteral("layer"), layer); // the Layers panel's one-layer reading, as Generate has it
    if (const auto *box = std::get_if<canvas::BoxCorners>(&object.aim))
        request.insert(QStringLiteral("box"), QVariantMap{{"x1", box->first.x()}, {"y1", box->first.y()}, {"x2", box->second.x()}, {"y2", box->second.y()}});
    else
        request.insert(QStringLiteral("include"), QVariantList{pointOf(std::get<QPoint>(object.aim))});
    const QVariantMap started = m_actions->generate(request);
    if (!started.value(QStringLiteral("ok")).toBool()) {
        if (needsPerson(m_actions->errorCode()))
            return Start::Held; // the pack or the models: the task bar offers them
        m_actions->clearError(); // said once, over the picture
        emit said(started.value(QStringLiteral("reason")).toString(), true);
        return Start::Refused;
    }
    m_running = Running{object, started.value(QStringLiteral("run")).toString()};
    m_landing->expect(m_running->run, object.mode);
    return Start::Started;
}

// Starts the next click that waits, once the run before it has ended and its result is in (or was dropped): `expect` forgets the request before
// it, so a start inside the run's own event would lose that result. Looked at again whenever the actions or the landing change.
void ObjectSelect::advanceLater() {
    if (m_advanceQueued)
        return;
    m_advanceQueued = true;
    QMetaObject::invokeMethod(this, &ObjectSelect::advance, Qt::QueuedConnection);
}

void ObjectSelect::advance() {
    m_advanceQueued = false;
    if (!m_actions || !m_landing)
        return;
    if (m_running && m_running->finished && m_landing->pendingRun() != m_running->run) {
        if (!m_running->landed && !m_running->dropped)
            m_waiting.clear(); // refused, or of no use: the landing or the task bar has said why
        m_running.reset();
    }
    while (!m_running && !m_held && !m_waiting.empty() && !m_actions->busy() && !m_landing->pending()) {
        const ClickedObject next = m_waiting.front();
        m_waiting.pop_front();
        switch (startOne(next)) {
        case Start::Started: break;
        case Start::Held: hold(next); break;
        case Start::Refused: m_waiting.clear(); break;
        }
    }
    changed();
}

void ObjectSelect::onFinished(const QString &run, const QString &status) {
    if (!m_running || m_running->run != run)
        return;
    m_running->finished = true;
    if (status != QLatin1String("ok")) {
        const Running gone = *m_running;
        m_running.reset();
        if (!gone.dropped) { // what waits was made behind this click; behind a dropped one it was made after
            if (status == QLatin1String("cancelled")) {
                dropWaiting(tr("The run was cancelled, so the waiting clicks were dropped."));
            } else {
                m_waiting.clear(); // it failed (nothing found, no model): the clicks behind it would fail the same, and the task bar says why
                if (!gone.ended && needsPerson(m_actions->errorCode()))
                    hold(gone.object);
            }
        }
    }
    changed();
    advanceLater();
}

// The selection was changed by anything but a landing: what waits was meant for the one before.
void ObjectSelect::onForeignEdit() {
    checkKey(); // another canvas empties the selection too: nothing to say then
    if (m_waiting.empty())
        return;
    dropWaiting(tr("The selection changed, so the waiting clicks were dropped."));
    changed();
}

// The actions are being cancelled (the bar's Cancel, its Escape, another view's bar): as Escape here, if the run is ours.
void ObjectSelect::onCancelling() {
    if (m_running && !m_running->finished)
        escape();
}

bool ObjectSelect::escape() {
    if (!active())
        return false;
    m_waiting.clear();
    m_held.reset();
    drop();
    changed();
    if (m_running && !m_running->finished && m_actions)
        m_actions->cancel();
    return true;
}

void ObjectSelect::end() {
    m_waiting.clear();
    m_held.reset();
    m_done.clear();
    m_justLanded.reset();
    if (m_running)
        m_running->ended = true; // a run that goes stays: the landing judges where its result goes
    changed();
}

} // namespace fugue
