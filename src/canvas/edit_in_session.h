#pragma once

// Edit in an external editor (#847, slice 8): one canvas's revision opened as a .psd in an installed image editor, and each save
// of that file brought back as ONE new head revision of the same canvas (producer `canvas-view:edit-in`), so Compare and Undo work
// as for any canvas action. The editor is started through its desktop entry and the file is watched; no editor-specific route.
// It makes no window: the Canvas view (canvas_view_model.h) shows the status and asks the question this raises.
//
// A session is a small state machine:
//   Opening   the file is made and the editor is being started
//   Waiting   the editor has the file; a save will be looked at
//   Asking    a save came that Fugue cannot bring back whole (see below) or the canvas moved on in Fugue meanwhile: `answer()` decides
//   Closed    the person stopped it, the editor could not be started, or the canvas is gone (the file stays)
// A save is looked at after a short settle (an editor writes a file in pieces, or by replacing it: the file and its folder are both
// watched and the file is watched again after each replace), when it is a Photoshop file that parses. Then:
//   - nothing would be lost and the canvas did not move on: its layers come back at once, a notice says so;
//   - else the session asks: what the import would drop (psd_file.h PsdLoss, counted), whether the canvas changed in Fugue after
//     the file was opened ("moved on": bringing the file back replaces those changes, Undo gets them back), and the choices:
//     the editor's merged picture as one layer, the layers without what is lost, or keep editing.
// The base is the head after the last bring-back (or the export): moved on means the head is not it. The file, named by the
// revision it was made from, is `<canvas folder>/edit-in/<short hash>.psd` (CanvasStore::editInFolder) and is kept: the editor's side
// is never lost, and Edit in again on the same revision opens it as it is.

#include <QFileSystemWatcher>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <QHash>

#include <memory>
#include <vector>

#include "canvas/external_editors.h"
#include "engine/canvas_psd.h"
#include "engine/canvas_store.h"
#include "engine/psd_file.h"

namespace fugue {

class EditInSession : public QObject {
    Q_OBJECT
public:
    enum class State { Opening, Waiting, Asking, Closed };
    enum class Choice { BringPicture, BringLayers, KeepEditing };

    static inline const QString producer = QStringLiteral("canvas-view:edit-in");

    // `storeRoot` empty is the session's store.
    EditInSession(QString storeRoot, QString canvasId, ExternalEditor editor, EditorLauncher launcher, QObject *parent = nullptr);

    // Makes the file of `revision` (the canvas's head when empty) and starts the editor on it, then waits for saves. A file already
    // there from an earlier session on the same revision is kept as it is (what the editor saved and Fugue did not take stays).
    // Calling it again on a session that waits, with the canvas not moved on, only starts the editor on the same file again.
    // Returns why not, in words, or empty.
    QString open(const QString &revision = {});
    // Ends the session; the file stays.
    void stop();

    State state() const { return m_state; }
    QString canvasId() const { return m_canvas; }
    QString storeRoot() const { return m_root; }
    ExternalEditor editor() const { return m_editor; }
    QString file() const { return m_file; }
    QString base() const { return m_base; }
    // How long a change to the file settles before it is read (ms).
    void setSettle(int ms) { m_settle.setInterval(ms); }

    // While Asking: what the save would lose (counted, in the enum's order), whether its merged picture can be read, and whether the
    // canvas changed in Fugue after the file was opened.
    const mask::PsdImportPreview &preview() const { return m_preview; }
    bool movedOn() const { return m_moved; }
    // The losses in words, one line each (counted, translated).
    QStringList lossLines() const;
    // The last save that could not be read or brought back, in words ("" when the last one was fine).
    QString problem() const { return m_problem; }
    // What the last bring-back said, in words.
    QString lastNotice() const { return m_notice; }
    // Whether the last bring-back made a revision (false: the picture was the head's already).
    bool lastMoved() const { return m_lastMoved; }

    // While Asking. BringPicture needs the merged picture (`preview().hasMerged`); KeepEditing leaves the file as it is until the
    // next save.
    void answer(Choice choice);
    // The canvas's head moved (a run, an undo, an edit in Fugue): the "moved on" of a question being asked is read again.
    void headMoved();
    // Looks at the file now (a test; the watch does it after the settle).
    void check();

signals:
    // The state, the question or the problem changed.
    void changed();
    // A save came back as a revision (or was the picture already): what happened, in words.
    void landed(const QString &notice);

private:
    canvas::CanvasStore store() const;
    void land(canvas::PsdBringBack what);
    void watchFile();
    void unwatch();
    void close(State to);

    QString m_root, m_canvas;
    ExternalEditor m_editor;
    EditorLauncher m_launcher;
    State m_state = State::Closed;
    QString m_file;
    QString m_base;         // the head after the last bring-back, or the export
    QString m_shown;        // the revision the file was made from
    QByteArray m_handled;   // the hash of the last content looked at and answered
    QByteArray m_pending;   // the save being asked about, and its hash
    QByteArray m_pendingHash;
    mask::PsdImportPreview m_preview;
    bool m_moved = false;
    bool m_lastMoved = false;
    QString m_problem, m_notice;
    QFileSystemWatcher m_watcher;
    QTimer m_settle;
};

// The sessions of the process, one per canvas (a second Canvas view of the same canvas shares it), and the editors installed.
// A session lives on while the view shows another canvas; it ends when it is stopped, its editor cannot be started or its canvas
// is deleted. The program is started through `launcher` (gio launch by default: a test gives its own and no program starts) and the
// editors are read from `dataDirs` (the XDG data folders by default).
class EditInSessions : public QObject {
    Q_OBJECT
public:
    explicit EditInSessions(QObject *parent = nullptr);
    // The one the app's views use.
    static EditInSessions &shared();

    void setLauncher(EditorLauncher launcher) { m_launcher = std::move(launcher); }
    void setDataDirs(QStringList dirs);
    // The editors that open a Photoshop file now (PhotoCraft first); read again at most every few seconds.
    std::vector<ExternalEditor> editors();

    // The running session of the canvas (Waiting or Asking), or null.
    EditInSession *find(const QString &storeRoot, const QString &canvasId) const;
    // Opens `revision` (the head when empty) of the canvas in the editor with this id, as EditInSession::open does; a session
    // of another editor on the canvas is ended first. Returns why not, or empty.
    QString start(const QString &storeRoot, const QString &canvasId, const QString &editorId, const QString &revision);
    void stop(const QString &storeRoot, const QString &canvasId);

signals:
    void changed();
    // A save of the canvas's file came back (or was nothing new): in words.
    void landed(const QString &storeRoot, const QString &canvasId, const QString &notice, bool moved);

private:
    static QString keyOf(const QString &storeRoot, const QString &canvasId) { return storeRoot + QLatin1Char('|') + canvasId; }
    EditorLauncher m_launcher;
    QStringList m_dataDirs;
    bool m_dirsGiven = false;
    std::vector<ExternalEditor> m_editors;
    qint64 m_editorsAt = 0;
    QHash<QString, EditInSession *> m_sessions;
};

} // namespace fugue
