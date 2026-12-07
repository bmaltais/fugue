#pragma once

// The image editors installed on this machine, for Canvas > Edit in (#847, slice 8): the programs whose desktop entry says
// they open a MIME type (a Photoshop file, for the round trip). The XDG applications folders are read as the desktop does:
// $XDG_DATA_HOME first, then $XDG_DATA_DIRS, and an entry id found in an earlier folder hides the same id in a later one.
// Pure: it reads the folders it is given and starts nothing (editor_launch.h starts one).

#include <QString>
#include <QStringList>

#include <functional>
#include <vector>

namespace fugue {

struct ExternalEditor {
    QString id;          // the desktop file's name without `.desktop` ("ai.storyteller.photocraft")
    QString name;        // its Name
    QString desktopFile; // the file's absolute path
    QString icon;        // its Icon (a name or a path), may be empty
};

// The MIME types a Photoshop file goes by.
QStringList psdMimeTypes();

// The data folders of the ordinary session, in the order the desktop reads them (its $XDG_DATA_HOME or ~/.local/share, never a
// project's, then $XDG_DATA_DIRS or /usr/local/share:/usr/share).
QStringList xdgDataDirs();

// The applications that list any of `mimeTypes` in their `MimeType=`, found under `<dir>/applications` for each of `dataDirs`.
// Left out: Hidden=true, a Type other than Application, an entry whose TryExec is not an executable, and Fugue's own entries
// (`fugue.desktop`, `fugue-app-*.desktop`). PhotoCraft (`ai.storyteller.photocraft`) is first, the rest by name.
std::vector<ExternalEditor> editorsFor(const QStringList &mimeTypes, const QStringList &dataDirs);

// Called later, once, when the program was started and then failed (the launcher's own failure, in words).
using EditorFailed = std::function<void(const QString &why)>;
// Starts `editor` with `file` (its desktop entry's Exec, field codes filled in). Returns why it could not at once, or empty; a failure
// that comes only when the launcher has run (the program is not found, exits with an error) is given to `failed` instead, from the
// event loop, once.
using EditorLauncher = std::function<QString(const ExternalEditor &editor, const QString &file, const EditorFailed &failed)>;
// `gio launch <desktop file> <file>`, run without blocking the window and in the ordinary session's environment (userEnvironment()):
// it starts the program and does not wait for it. When gio itself
// cannot run or exits with an error, `failed` gets what it said.
QString launchWithGio(const ExternalEditor &editor, const QString &file, const EditorFailed &failed);

} // namespace fugue
