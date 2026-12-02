#pragma once

// The helper of the command line that stays after the call (spec 8.10, "The command line's helper").
//
// A call of `fugue canvas act`, `fugue run` or `fugue app run` is a process of its own, so a helper it started as its child ended with
// it and the next call loaded every model again. With this, the helper of a command-line process is started detached
// (`fugue-helper --serve --socket PATH --idle-exit SECONDS`), and the next call finds it by its socket.
//
// Where it is: `<baseRuntimeDir()>/fugue-helper/<backend>-<16 hex>.sock`, in a folder that is made mode 0700 and must be the user's own
// (never a link). The 16 hex digits are made from the Fugue home (FUGUE_HOME, or none), the helper program's real path, its size and
// its modification time, so a scratch home or a project root never reaches another's helper and a rebuilt or replaced helper never reuses
// an older one. The `.lock` beside it is flock'ed while a helper is started, so two calls at once start one; the `.log` is the helper's
// stderr (the last lines are what a failed start and a crash say).
//
// A helper that is not there (no socket, or a socket nobody listens on: its process is gone) is started: the stale socket is removed
// first. Starting waits for the helper to listen, up to a limit, and gives up at once when its process has ended (an older helper that
// does not know --socket). The caller then falls back to a helper of its own process, with a note.

#include <QLocalSocket>
#include <QString>

namespace fugue {

// Whether the command line shares its helper: `HelperProvider::setSharedWithNextCommand`, and no FUGUE_HELPER_PER_PROCESS in the
// environment (any value but empty and "0").
bool perProcessHelperRequested();

struct SharedHelperPlace {
    QString folder;
    QString socket;
    QString lock;
    QString log;
    QString problem; // not empty: there is no place (no runtime folder, a path too long for a Unix socket, a folder that is not safe)
};
// Where the shared helper of `program` is. Makes the folder (0700) when it is not there.
SharedHelperPlace sharedHelperPlace(const QString &program);

// Connects `socket` to the shared helper of `program`, starting it first when none answers (`idleSeconds`, at least 1, is its
// --idle-exit). Empty when connected, else why not. Blocks, for at most `timeoutMs` while another call starts it and for the start.
QString connectSharedHelper(QLocalSocket &socket, const QString &program, int idleSeconds, int timeoutMs = 20000);
// The same without starting one: false when none runs.
bool connectRunningSharedHelper(QLocalSocket &socket, const QString &program);

// Whether the process `pid` is there and not a zombie (a helper that has ended and is not yet collected).
bool processRuns(qint64 pid);
// Waits until it is not, at most `ms`; true when it is gone (also for pid <= 0).
bool waitForProcessEnd(qint64 pid, int ms);

// The process at the other end of a connected Unix socket (its SO_PEERCRED), or 0.
qint64 peerProcessId(const QLocalSocket &socket);

// The last `lines` lines of a text file ("" when it cannot be read).
QStringList tailOfFile(const QString &path, int lines);

} // namespace fugue
