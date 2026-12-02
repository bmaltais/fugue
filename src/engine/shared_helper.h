#pragma once

// The helper of the command line that stays after the call (spec 8.10, "The command line's helper").
//
// A call of `fugue canvas act`, `fugue run` or `fugue app run` is a process of its own, so a helper it started as its child ended with
// it and the next call loaded every model again. With this, the helper of a command-line process is started detached
// (`fugue-helper --serve --socket PATH --idle-exit SECONDS`), and the next call finds it by its socket.
//
// Where it is: `<baseRuntimeDir()>/fugue-helper/<backend>-<16 hex>.sock`, in a folder that is made mode 0700 and must be the user's own
// (never a link). The 16 hex digits are made from the Fugue home (FUGUE_HOME, or none), the helper program's real path, its size and
// its modification time, and the variables that choose its device and backend (kBackendVariables: CUDA_VISIBLE_DEVICES and the like, as
// they are when it is started), so a scratch home, another GPU or a project root never reaches another's helper and a rebuilt or replaced
// helper never reuses an older one. The `.lock` beside it is flock'ed while a helper is started, so two calls at once start one; the
// `.log` is the helper's stderr (kept to its last 256 KB; what a failed start and a crash say is read from it); `<socket>.live` is flock'ed
// by the helper for as long as it serves.
//
// A helper that is not there (no socket, or a socket nobody listens on) is started. A socket file is removed only when `.live` can be
// taken, which proves that no helper serves it (its process is gone: killed, or the machine went down); a helper that lives but does not
// answer yet (slow to listen) keeps its socket and is waited for. Starting waits for the helper to listen, up to a limit, and gives up
// at once when its process has ended (an older helper that does not know --socket). The caller then falls back to a helper of its own
// process, with a note.
//
// A process that does not share (the window, or FUGUE_HELPER_PER_PROCESS) retires the shared helpers before it starts a helper of its
// own (retireSharedHelpers): two helpers on one card are how a big run runs out of memory.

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
    QString live; // flock'ed by the helper for as long as it serves (`<socket>.live`; helper/src/main.cpp serveSocket)
    QString log;
    QString problem; // not empty: there is no place (no runtime folder, a path too long for a Unix socket, a folder that is not safe)
};
// Where the shared helper of `program` is. Makes the folder (0700) when it is not there.
SharedHelperPlace sharedHelperPlace(const QString &program);

// The environment variables that choose which device and which backend library a helper uses: they are part of the key, so a call with
// another GPU (CUDA_VISIBLE_DEVICES=1) gets a helper of its own and never the first caller's. Read by the helper's libraries (ggml-cuda,
// ggml-vulkan, stable-diffusion.cpp's SD_VK_DEVICE, the HIP and SYCL runtimes, the Vulkan loader) and by helper/src/main.cpp
// (FUGUE_ONNXRUNTIME); a variable that is set but empty is another key than one that is not set.
extern const char *const kBackendVariables[];

// Connects `socket` to the shared helper of `program`, starting it first when none answers (`idleSeconds`, at least 1, is its
// --idle-exit). Empty when connected, else why not. Blocks, for at most `timeoutMs` while another call starts it and for the start. The
// helper is started with the socket's folder as its working directory.
QString connectSharedHelper(QLocalSocket &socket, const QString &program, int idleSeconds, int timeoutMs = 20000);
// The same without starting one: false when none runs.
bool connectRunningSharedHelper(QLocalSocket &socket, const QString &program);

// Ends the shared helpers of this user for `program`'s backend (every home's and every build's: they all hold this one card) that no
// call is using, and returns when each process has ended, so its memory is free. For a process that starts a helper of its own and does
// not share (the window), which holds the engine lock and the GPU lock of every root for its run, so no command-line job of any root
// runs in a shared helper meanwhile. It never ends a helper a call is using, all the same: the helper serves one client at a time, so it
// asks first (a status of no job, which every helper answers) and sends `shutdown` only once it is served, when no other client's job
// is there; a helper that does not answer within `waitMs` is busy and is left alone. A helper that has been asked and does not end within
// `waitMs` is killed (nobody else is using it). Returns the helpers it ended and the ones it left (a note for the caller's log).
struct RetiredHelpers {
    int ended = 0;
    QStringList left; // each why not: "pid 1234 is serving a client"
};
RetiredHelpers retireSharedHelpers(const QString &program, int waitMs);

// Whether the process `pid` is there and not a zombie (a helper that has ended and is not yet collected).
bool processRuns(qint64 pid);
// Waits until it is not, at most `ms`; true when it is gone (also for pid <= 0).
bool waitForProcessEnd(qint64 pid, int ms);

// The process at the other end of a connected Unix socket (its SO_PEERCRED), or 0.
qint64 peerProcessId(const QLocalSocket &socket);

// The last `lines` lines of a text file ("" when it cannot be read), of what is there from byte `from` on (a file that is shorter, as the
// helper keeps its log short, is read whole).
QStringList tailOfFile(const QString &path, int lines, qint64 from = 0);

} // namespace fugue
