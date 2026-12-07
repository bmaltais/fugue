#pragma once

// Every web page, file and folder Fugue opens in the person's own program (the browser, the file manager, the default application). In a
// project, Qt's own opener would start the program with the project's redirected XDG folders (engine/fugue_home.h): a browser or a viewer
// would make a fresh profile inside the project and miss the person's default applications. In a root, openOutsideInProjects() routes the
// file, http and https addresses to `xdg-open` in the ordinary session's environment instead (userEnvironment(), engine/project.h, the one
// rule for the person's programs). Without a root, or without xdg-open on PATH, nothing is routed: Qt's own opener.
//
// C++ opens with openOutside(), which says whether a program could be started for it. QML's Qt.openUrlExternally goes through
// QDesktopServices::openUrl, which the route takes over too, but which then always answers yes (a URL handler cannot answer).

class QUrl;

namespace fugue {

// Installs the route when this process runs in a root (fugueHome()) and xdg-open is on PATH; once, before the window opens. The route is
// taken back when the application object goes.
void openOutsideInProjects();

// Opens `url`: through the route when it is installed, else with QDesktopServices::openUrl. False when nothing could be started, or
// when `url` is a file the person set no program to show (xdg-mime's default for its type; nothing is started then).
bool openOutside(const QUrl &url);

} // namespace fugue
