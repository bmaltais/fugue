#pragma once

// Every web page, file and folder Fugue opens in the person's own program (the browser, the file manager, the default application) goes
// through QDesktopServices::openUrl, from C++ and from QML's Qt.openUrlExternally alike. In a project that would start the program with the
// project's redirected XDG folders (engine/fugue_home.h): a browser or a viewer would make a fresh profile inside the project and miss the
// person's default applications. openOutsideInProjects() takes the file, http and https addresses of this process over and runs
// `xdg-open` in the ordinary session's environment instead (userEnvironment(), engine/project.h, the one rule for the person's programs).
// Without a root it installs nothing: Qt's own opener is already in the ordinary session.

class QUrl;

namespace fugue {

// Installs the route when this process runs in a root (fugueHome()); once, before the window opens. Without xdg-open on PATH an address
// goes to Qt's own opener, as before.
void openOutsideInProjects();

// Opens `url` with xdg-open in userEnvironment(); false when xdg-open is missing or could not start.
bool openOutside(const QUrl &url);

} // namespace fugue
