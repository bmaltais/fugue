#pragma once

// The launcher entries of apps (#398, epic #397, spec 12.18): an XDG desktop entry per app, so an app shows in the desktop's
// launcher like any program and starts as `fugue --project <session> --app <ref>` in its own window, in the session (the Default
// or a project) it was made in. This is the whole store: one small file in
// $XDG_DATA_HOME/applications and, when the app has a picture, a copy of it in $XDG_DATA_HOME/fugue/app-icons (the entry's
// Icon is that path, so no icon theme or cache is needed). Nothing here knows the window or the App view: a test gives it a
// scratch data folder.
//
// An app is named by its `ref`, what `fugue --app` takes: a template's id, or the absolute path of a workflow file, a template
// folder or a package. The entry's file is `fugue-app-<key>.desktop` in the Default and `fugue-app-<project>-<key>.desktop` in a
// project (`<project>` a short hash of its root, its Name followed by the project's name), so the same app kept in two sessions has two entries; the key is the id as it
// is, or for a path the file's stem and a short hash of the path, so two apps of the same name never share an entry. The window an entry starts takes the
// same name as its desktop file (QGuiApplication::setDesktopFileName), which is what ties the window to the entry in the
// launcher and the task bar; entries Fugue did not write are never touched.

#include <QString>

#include <optional>

namespace fugue {

struct LauncherApp {
    QString ref;     // what follows `--app`
    QString name;    // the entry's Name
    QString comment; // one line, may be empty
    QString icon;    // a picture file to copy beside the entry; empty or missing: the entry uses Fugue's own icon
};

class LauncherEntries {
public:
    // `dataHome`: where the entries go; empty is the user's own (userDataHome(): the ordinary session's $XDG_DATA_HOME, else
    // ~/.local/share, also from inside a project), or for a root that is not a project (a scratch --home) the root's own data/.
    // `program`: what the entry runs; empty is `fugue`, or the AppImage's own path when run from one.
    // `root`: the session the entries open, a project's root or empty for the Default; none is this process's (fugueHome()).
    explicit LauncherEntries(QString dataHome = {}, QString program = {}, std::optional<QString> root = std::nullopt);

    // The name the entry and the window share (without `.desktop`): `fugue-app-<key>`, `fugue-app-<project>-<key>` for a root.
    static QString desktopName(const QString &ref, const QString &root);

    bool has(const QString &ref) const;
    // Writes the entry (and its icon), replacing the one the app had. Returns why not, or empty.
    QString add(const LauncherApp &app) const;
    // Removes the entry and its icon; none is not a problem. Returns why not, or empty.
    QString remove(const QString &ref) const;

    // The window's start: tidies Fugue's entries in `dataHome` (empty: userDataHome()), reading no project's root. An entry of a
    // bare root (those stay in the root) goes, with its picture; one made before an entry named its session (`fugue --app <ref>`)
    // whose name has no project part, the Default's, gets today's Exec. A project's entries are never removed here.
    static void tidy(QString dataHome = {});

    QString entryPath(const QString &ref) const;
    QString iconPath(const QString &ref, const QString &suffix) const;

    // `Exec` quoted as the desktop entry spec asks (a path with a space, a quote or a `$` stays one argument): the program, the
    // session (`--project default`, `--project <root>` for a project, `--home <root>` for a root without project.json), `--app <ref>`.
    static QString execLine(const QString &program, const QString &ref, const QString &root);

private:
    QString m_dataHome;
    QString m_program;
    QString m_root;
};

} // namespace fugue
