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
    return m_running ? State::Running : m_held ? State::Held : State::Idle;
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
    emit markersChanged();
}

// --- the markers ---

QVariantMap ObjectSelect::markerOf(const ClickedObject &object, bool hollow) const {
    QVariantMap marker{{"mode", object.mode}, {"sign", object.mode == QLatin1String("subtract") ? QStringLiteral("−") : QStringLiteral("+")}, {"hollow", hollow}};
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

QVariantList ObjectSelect::markers() const {
    QVariantList list;
    if (m_landing && m_landing->resultShown())
        for (const ClickedObject &object : m_done)
            list << markerOf(object, false);
    if (m_running && !m_running->superseded)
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

void ObjectSelect::onLanded(bool changedNow) {
    if (m_running && m_running->finished && !m_running->superseded) {
        if (changedNow)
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
    }
    m_justLanded.reset();
    m_foreign = false;
    emit markersChanged();
}

// --- clicks ---

void ObjectSelect::click(int x, int y, const QString &mode) { submit({mode, QPoint(x, y)}); }

void ObjectSelect::drag(int x1, int y1, int x2, int y2, const QString &mode) {
    const QSize size = m_view ? m_view->pictureSize() : QSize();
    const auto held = [](int v, int most) { return std::clamp(v, 0, most); };
    canvas::BoxCorners box{QPoint(held(std::min(x1, x2), size.width()), held(std::min(y1, y2), size.height())),
                           QPoint(held(std::max(x1, x2), size.width()), held(std::max(y1, y2), size.height()))};
    submit({mode, box});
}

// The action the tool asks for is in the library and takes a click or a box.
bool ObjectSelect::takesClick() const {
    for (const QVariant &row : m_actions->actions())
        if (row.toMap().value(QStringLiteral("id")).toString() == m_action)
            return row.toMap().value(QStringLiteral("needsPoints")).toBool();
    return false;
}

bool ObjectSelect::knowsAction() const {
    for (const QVariant &row : m_actions->actions())
        if (row.toMap().value(QStringLiteral("id")).toString() == m_action)
            return true;
    return false;
}

bool ObjectSelect::somethingIsComing() const {
    const auto selects = [](const ClickedObject &object) { return object.mode == QLatin1String("replace") || object.mode == QLatin1String("add"); };
    return (m_running && !m_running->superseded && selects(m_running->object)) || std::any_of(m_waiting.begin(), m_waiting.end(), selects);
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
    if (!takesClick())
        return tr("The action “%1” of your library takes no click, so it was not run. Give its template another name.").arg(m_action);
    const bool nothingSelected = m_selection->isEmpty() && m_selection->rectangle().isEmpty();
    if (nothingSelected && !somethingIsComing()) {
        if (object.mode == QLatin1String("subtract"))
            return tr("Nothing is selected to take it from.");
        if (object.mode == QLatin1String("intersect"))
            return tr("Nothing is selected to intersect it with.");
    }
    if (!queued) {
        if (!m_running && m_actions->busy())
            return tr("Another run is going. Click again when it is done.");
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
    if (m_actions && !knowsAction())
        m_actions->refresh(); // a template added to the library since the actions were read, as the bar's menus look again
    if (const QString why = whyNot(object, false); !why.isEmpty()) {
        emit said(why, true);
        return;
    }
    m_held.reset(); // a new click takes the place of the one that could not run
    if (object.mode == QLatin1String("replace")) {
        // The latest New wins: what waits is dropped and what runs lands nowhere. Nothing is cancelled for it (a run is short, and the model keeps its
        // picture): it starts when the run that goes has ended.
        m_waiting.clear();
        if (m_running && !m_running->superseded) {
            m_running->superseded = true;
            if (m_landing)
                m_landing->forget();
        }
    }
    m_waiting.push_back(std::move(object));
    advance();
}

void ObjectSelect::select() {
    if (!m_held)
        return;
    m_waiting.clear();
    m_waiting.push_back(*m_held);
    m_held.reset();
    advance();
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
    if (m_running && m_running->finished && !m_landing->pending())
        m_running.reset();
    while (!m_running && !m_held && !m_waiting.empty() && !m_actions->busy() && !m_landing->pending()) {
        const ClickedObject next = m_waiting.front();
        m_waiting.pop_front();
        if (startOne(next) == Start::Held) {
            m_held = next;
            m_waiting.clear();
        }
    }
    changed();
}

void ObjectSelect::onFinished(const QString &run, const QString &status) {
    if (!m_running || m_running->run != run)
        return;
    m_running->finished = true;
    if (status != QLatin1String("ok")) {
        const Running ended = *m_running;
        m_running.reset();
        const QString code = m_actions->errorCode();
        if (status == QLatin1String("cancelled")) {
            m_waiting.clear();
        } else if (!ended.superseded) {
            m_waiting.clear(); // it failed (nothing found, no model): the clicks behind it would fail the same
            if (needsPerson(code))
                m_held = ended.object;
        }
    }
    changed();
    advanceLater();
}

bool ObjectSelect::escape() {
    if (!active())
        return false;
    m_waiting.clear();
    m_held.reset();
    if (m_running) {
        const bool going = !m_running->finished;
        m_running->superseded = true;
        if (m_landing)
            m_landing->forget();
        if (going && m_actions)
            m_actions->cancel();
    }
    changed();
    return true;
}

void ObjectSelect::end() {
    m_waiting.clear();
    m_held.reset();
    m_done.clear();
    m_justLanded.reset();
    if (m_running)
        m_running->superseded = true; // a run that goes stays: the landing judges where its result goes
    changed();
}

} // namespace fugue
