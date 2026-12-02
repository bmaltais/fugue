#include "canvas/edit_in_session.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#include <QCoreApplication>

#include "engine/canvas_export.h"
#include "engine/canvas_psd.h"
#include "engine/paint_file.h"

namespace fugue {

using canvas::CanvasStore;
using canvas::PsdBringBack;

namespace {

QByteArray hashOf(const QByteArray &bytes) { return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256); }

// "sha256:ab12..." as the first 12 hex digits.
QString shortOf(const QString &revision) { return revision.mid(revision.indexOf(QLatin1Char(':')) + 1, 12); }

} // namespace

EditInSession::EditInSession(QString storeRoot, QString canvasId, ExternalEditor editor, EditorLauncher launcher, QObject *parent)
    : QObject(parent), m_root(std::move(storeRoot)), m_canvas(std::move(canvasId)), m_editor(std::move(editor)), m_launcher(std::move(launcher)) {
    m_settle.setSingleShot(true);
    m_settle.setInterval(400);
    connect(&m_settle, &QTimer::timeout, this, &EditInSession::check);
    // An editor that saves by replacing the file drops the watch on it: the folder's change brings it back (check() adds it again).
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_settle.start(); });
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_settle.start(); });
}

CanvasStore EditInSession::store() const { return m_root.isEmpty() ? CanvasStore::forSession() : CanvasStore(m_root); }

QString EditInSession::open(const QString &revision) {
    CanvasStore canvases = store();
    const Result<canvas::CanvasInfo> info = canvases.info(m_canvas);
    if (!info)
        return info.error().message;
    const QString wanted = revision.isEmpty() ? info->head : revision;
    // Waiting, the canvas as it was when the file was opened or last came back, and that picture is the one asked for: the same
    // file, the editor started again on it (a new file would leave the editor's open document saving to a file nobody watches).
    if ((m_state == State::Waiting || m_state == State::Asking) && info->head == m_base && (wanted == m_shown || wanted == m_base))
        return m_launcher(m_editor, m_file);
    const Result<canvas::Revision> shown = canvases.revision(m_canvas, wanted);
    if (!shown)
        return shown.error().message;
    const QString folder = canvases.editInFolder(m_canvas);
    if (!QDir().mkpath(folder))
        return tr("The folder for the editor's file could not be made.");
    const QString path = folder + QStringLiteral("/") + shortOf(shown->id) + QStringLiteral(".psd");
    canvas::PictureExport options;
    options.format = QStringLiteral("psd");
    const Result<canvas::ExportedPicture> exported = canvas::exportRevisionAsPsd(canvases, m_canvas, shown->id, options);
    if (!exported)
        return exported.error().message;

    unwatch();
    m_state = State::Opening;
    m_file = path;
    m_shown = shown->id;
    m_base = info->head;
    m_moved = false;
    m_problem.clear();
    m_pending.clear();
    m_handled = hashOf(exported->bytes);
    // A file of an earlier session on this revision stays as the editor left it, and is looked at as a save when it differs.
    const bool keep = QFileInfo::exists(path) && QFileInfo(path).size() > 0;
    if (!keep) {
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly) || out.write(exported->bytes) != exported->bytes.size() || !out.commit()) {
            close(State::Closed);
            return tr("The file for the editor could not be written.");
        }
    }
    m_watcher.addPath(folder);
    watchFile();
    if (const QString why = m_launcher(m_editor, path); !why.isEmpty()) {
        close(State::Closed);
        return why;
    }
    m_state = State::Waiting;
    emit changed();
    if (keep)
        m_settle.start();
    return {};
}

void EditInSession::stop() { close(State::Closed); }

void EditInSession::close(State to) {
    m_settle.stop();
    unwatch();
    m_pending.clear();
    const bool was = m_state != to;
    m_state = to;
    if (was)
        emit changed();
}

void EditInSession::unwatch() {
    const QStringList paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);
}

void EditInSession::watchFile() {
    if (QFileInfo::exists(m_file) && !m_watcher.files().contains(m_file))
        m_watcher.addPath(m_file);
}

void EditInSession::check() {
    if (m_state != State::Waiting && m_state != State::Asking)
        return;
    watchFile();
    CanvasStore canvases = store();
    const Result<canvas::CanvasInfo> info = canvases.info(m_canvas);
    if (!info) { // the canvas is gone
        close(State::Closed);
        return;
    }
    QFile file(m_file);
    if (!file.open(QIODevice::ReadOnly))
        return; // between the old file and the new one of a replace: the folder's next change brings us back
    if (file.size() > mask::paintFileMaxBytes) {
        const QString why = tr("The last save is larger than a canvas can take.");
        if (m_problem != why) {
            m_problem = why;
            emit changed();
        }
        return;
    }
    const QByteArray bytes = file.readAll();
    file.close();
    if (bytes.isEmpty() || hashOf(bytes) == m_handled)
        return;
    if (!mask::looksLikePsd(bytes))
        return; // an editor still writing it
    Errors problems;
    const mask::PsdImportPreview preview = mask::previewPsdImport(bytes, &problems);
    if (!preview.ok) {
        const QString why = problems.isEmpty() ? tr("it could not be read") : problems.first().message;
        if (m_problem != why) {
            m_problem = tr("The last save could not be read: %1").arg(why);
            emit changed();
        }
        return;
    }
    m_problem.clear();
    m_pending = bytes;
    m_pendingHash = hashOf(bytes);
    m_preview = preview;
    m_moved = info->head != m_base;
    if (preview.losses.empty() && !m_moved) {
        land(PsdBringBack::Layers);
        return;
    }
    m_state = State::Asking;
    emit changed();
}

void EditInSession::land(PsdBringBack what) {
    CanvasStore canvases = store();
    const Result<canvas::CanvasInfo> info = canvases.info(m_canvas);
    if (!info) {
        close(State::Closed);
        return;
    }
    m_state = State::Waiting;
    const Result<canvas::Commit> done = canvas::bringBackPsd(canvases, m_canvas, m_pending, what, info->head, producer);
    if (!done) {
        m_problem = done.error().message;
        emit changed();
        return;
    }
    if (!done->move.moved && done->move.head != info->head) { // another change landed between reading the head and storing
        m_problem = tr("The canvas changed meanwhile; nothing was changed. Save again to bring it back.");
        emit changed();
        return;
    }
    m_handled = m_pendingHash;
    m_pending.clear();
    m_problem.clear();
    m_lastMoved = done->move.moved;
    if (!done->move.moved) {
        m_notice = tr("Nothing changed in the picture from %1.").arg(m_editor.name);
    } else {
        m_base = done->revision.id;
        m_notice = what == PsdBringBack::Merged ? tr("The picture from %1 is back as one layer.").arg(m_editor.name) : tr("The layers from %1 are back.").arg(m_editor.name);
    }
    m_moved = false;
    emit changed();
    emit landed(m_notice);
}

void EditInSession::answer(Choice choice) {
    if (m_state != State::Asking)
        return;
    switch (choice) {
    case Choice::BringPicture:
        if (m_preview.hasMerged)
            land(PsdBringBack::Merged);
        return;
    case Choice::BringLayers:
        land(PsdBringBack::Layers);
        return;
    case Choice::KeepEditing:
        m_handled = m_pendingHash;
        m_pending.clear();
        m_state = State::Waiting;
        emit changed();
        return;
    }
}

void EditInSession::headMoved() {
    if (m_state != State::Asking)
        return;
    const Result<canvas::CanvasInfo> info = store().info(m_canvas);
    if (!info) {
        close(State::Closed);
        return;
    }
    if ((info->head != m_base) != m_moved) {
        m_moved = info->head != m_base;
        emit changed();
    }
}

QStringList EditInSession::lossLines() const {
    QStringList lines;
    for (const mask::PsdLossCount &loss : m_preview.losses) {
        const int n = loss.count;
        switch (loss.kind) {
        case mask::PsdLoss::AdjustmentLayer: lines << tr("%n adjustment layers are dropped: Fugue has none", nullptr, n); break;
        case mask::PsdLoss::LayerEffects: lines << tr("%n layers lose their effects (shadow, stroke, glow)", nullptr, n); break;
        case mask::PsdLoss::VectorMask: lines << tr("%n vector masks are dropped", nullptr, n); break;
        case mask::PsdLoss::Clipping: lines << tr("%n layers lose their clipping to the layer below", nullptr, n); break;
        case mask::PsdLoss::TextAsPixels: lines << tr("%n text layers become plain pixels", nullptr, n); break;
        case mask::PsdLoss::SmartObjectAsPixels: lines << tr("%n smart objects become plain pixels", nullptr, n); break;
        case mask::PsdLoss::FlattenedGroup: lines << tr("%n groups are flattened into plain layers", nullptr, n); break;
        case mask::PsdLoss::BlendMode: lines << tr("%n layers have a blend mode Fugue lacks and show as Normal", nullptr, n); break;
        case mask::PsdLoss::CutOff: lines << tr("%n layers reach past the canvas and are cut off", nullptr, n); break;
        }
    }
    return lines;
}

EditInSessions::EditInSessions(QObject *parent) : QObject(parent), m_launcher(launchWithGio) {}

EditInSessions &EditInSessions::shared() {
    static EditInSessions *all = new EditInSessions(QCoreApplication::instance());
    return *all;
}

void EditInSessions::setDataDirs(QStringList dirs) {
    m_dataDirs = std::move(dirs);
    m_dirsGiven = true;
    m_editorsAt = 0;
}

std::vector<ExternalEditor> EditInSessions::editors() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_editorsAt == 0 || now - m_editorsAt > 3000 || now < m_editorsAt) {
        m_editors = editorsFor(psdMimeTypes(), m_dirsGiven ? m_dataDirs : xdgDataDirs());
        m_editorsAt = now;
    }
    return m_editors;
}

EditInSession *EditInSessions::find(const QString &storeRoot, const QString &canvasId) const {
    EditInSession *session = m_sessions.value(keyOf(storeRoot, canvasId));
    return session && session->state() != EditInSession::State::Closed ? session : nullptr;
}

QString EditInSessions::start(const QString &storeRoot, const QString &canvasId, const QString &editorId, const QString &revision) {
    const std::vector<ExternalEditor> installed = editors();
    const auto editor = std::find_if(installed.begin(), installed.end(), [&](const ExternalEditor &e) { return e.id == editorId; });
    if (editor == installed.end())
        return tr("That editor is not installed any more.");
    EditInSession *session = find(storeRoot, canvasId);
    if (session && session->editor().id != editorId) {
        session->stop();
        session = nullptr;
    }
    if (!session) {
        const QString key = keyOf(storeRoot, canvasId);
        if (EditInSession *old = m_sessions.take(key))
            old->deleteLater();
        session = new EditInSession(storeRoot, canvasId, *editor, m_launcher, this);
        m_sessions.insert(key, session);
        connect(session, &EditInSession::changed, this, &EditInSessions::changed);
        connect(session, &EditInSession::landed, this, [this, storeRoot, canvasId, session](const QString &notice) {
            emit landed(storeRoot, canvasId, notice, session->lastMoved());
        });
    }
    const QString why = session->open(revision);
    emit changed();
    return why;
}

void EditInSessions::stop(const QString &storeRoot, const QString &canvasId) {
    if (EditInSession *session = find(storeRoot, canvasId))
        session->stop();
}

} // namespace fugue
