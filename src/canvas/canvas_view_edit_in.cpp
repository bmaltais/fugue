// Edit in an external editor, the Canvas view's part (#847, slice 8): the editors the menu lists, the canvas's session as a map for
// the status line and the question, and the notice when a save comes back. The work is canvas/edit_in_session.h.

#include "canvas/canvas_view_model.h"

namespace fugue {

void CanvasViewModel::setEditIn(EditInSessions *sessions) {
    if (m_editIn == sessions)
        return;
    if (m_editIn)
        disconnect(m_editIn, nullptr, this, nullptr);
    m_editIn = sessions;
    connect(m_editIn, &EditInSessions::changed, this, &CanvasViewModel::editInChanged);
    connect(m_editIn, &EditInSessions::landed, this, &CanvasViewModel::editInLanded);
    connect(m_editIn, &EditInSessions::failed, this, &CanvasViewModel::editInFailed);
    emit editInChanged();
}

QVariantList CanvasViewModel::editors() const {
    QVariantList rows;
    for (const ExternalEditor &editor : m_editIn->editors())
        rows.append(QVariantMap{{"id", editor.id}, {"name", editor.name}, {"icon", editor.icon}});
    return rows;
}

QVariantMap CanvasViewModel::editIn() const {
    const EditInSession *session = canvasId().isEmpty() ? nullptr : m_editIn->find(storeRoot(), canvasId());
    if (!session)
        return {{"active", false}, {"asking", false}};
    const QString name = session->editor().name;
    const bool asking = session->state() == EditInSession::State::Asking;
    QString status = asking ? tr("%1 saved a change that needs your answer").arg(name) : tr("Editing in %1 · each save comes back as a revision").arg(name);
    if (session->left()) // Edit in was asked for another revision: its file is the one watched now
        status += tr(" · saves to the earlier file no longer come back");
    return {{"active", true},
            {"asking", asking},
            {"editor", name},
            {"editorId", session->editor().id},
            {"status", status},
            {"movedOn", asking && session->movedOn()},
            {"losses", asking ? session->lossLines() : QStringList()},
            {"hasMerged", session->preview().hasMerged},
            {"layersReadable", session->preview().layersReadable},
            {"problem", session->problem()}};
}

bool CanvasViewModel::startEditIn(const QString &editorId) {
    if (canvasId().isEmpty() || revisionB().isEmpty()) {
        showError(tr("There is no canvas to open."));
        return false;
    }
    const QString why = m_editIn->start(storeRoot(), canvasId(), editorId, revisionB());
    if (!why.isEmpty()) {
        showError(why);
        return false;
    }
    emit editInChanged();
    if (const EditInSession *session = m_editIn->find(storeRoot(), canvasId()); session && session->state() == EditInSession::State::Asking)
        emit editInQuestion(); // nothing was started: the save that waits for an answer is asked about again
    return true;
}

void CanvasViewModel::stopEditIn() {
    m_editIn->stop(storeRoot(), canvasId());
    emit editInChanged();
}

void CanvasViewModel::answerEditIn(const QString &choice) {
    EditInSession *session = m_editIn->find(storeRoot(), canvasId());
    if (!session)
        return;
    if (choice == QLatin1String("picture"))
        session->answer(EditInSession::Choice::BringPicture);
    else if (choice == QLatin1String("layers"))
        session->answer(EditInSession::Choice::BringLayers);
    else if (choice == QLatin1String("keep"))
        session->answer(EditInSession::Choice::KeepEditing);
}

void CanvasViewModel::editInLanded(const QString &root, const QString &canvas, const QString &notice, bool moved) {
    if (root != storeRoot() || canvas != canvasId())
        return;
    const bool onHead = !m_head.isEmpty() && revisionB() == m_head;
    refresh(); // the view on the Head goes along to the revision the save made
    if (moved && onHead && revisionB() == m_head) {
        m_noticeHead = m_head;
        m_headNotice = notice; // with Undo, as for a run's layer
        emit headNoticeChanged();
    } else {
        showNotice(notice);
    }
}

void CanvasViewModel::editInFailed(const QString &root, const QString &canvas, const QString &why) {
    if (root == storeRoot() && canvas == canvasId())
        showError(why);
}

} // namespace fugue
