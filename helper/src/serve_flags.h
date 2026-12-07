#pragma once

// The options that make a helper started by someone else's session (an ssh session, spec 8.7 "An SSH host") safe to leave running:
//   --exit-on-stdin-eof   the helper ends, as on SIGTERM, when its stdin closes (the session's end, or ssh dying). It reads no job data there.
//   --idle-exit SECONDS   the helper ends after that long with no job queued or running, no download, and no request that counts as activity
//                         (countsAsActivity). It only exits.
//   --socket PATH         serve HTTP on a Unix socket (0600) in an existing folder that is the user's own and mode 0700; removed on exit.
//                         (With --serve, the provider protocol on it instead: a helper that outlives a command-line call, main.cpp serveSocket.)
// and one fix for every listener: no SO_REUSEPORT, so a second helper on the same port fails to bind instead of sharing it.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "httplib.h"

namespace fugue_helper {

// Whether a request is a person working (restarts the --idle-exit clock). describe, models, fetch_status and shutdown are what Fugue polls
// while it is merely connected, so they must not keep a helper alive for ever.
inline bool countsAsActivity(const std::string &op) { return op != "describe" && op != "models" && op != "fetch_status" && op != "shutdown"; }

// The restart for an ONNX CUDA add-on installed since the helper started (ops/op.h onnxRuntimeStale; ONNX Runtime loads once per process).
// Only a helper something else brings back does it: an ssh session's (--exit-on-stdin-eof; Fugue starts the next session) or a systemd
// unit's (INVOCATION_ID; Restart=on-failure, on the exit code). It ends once it has been quiet for kRestartQuietSeconds with no job, fetch
// or upload; until then a job that may use CUDA is refused with helper_restarting, and from its decision on every job and upload is.
constexpr int kRestartQuietSeconds = 5;
constexpr int kRestartExitCode = 75; // EX_TEMPFAIL: a failure to systemd, so Restart=on-failure starts it again
constexpr const char *kRestartLine = "fugue-helper: restarting to load the ONNX CUDA add-on installed since it started";
constexpr const char *kRestartingWhy = "the helper is restarting to load the ONNX CUDA add-on; send the job again";
inline bool restartsWhenStale(bool exitOnStdinEof, const char *invocationId) { return exitOnStdinEof || (invocationId && *invocationId); }

// Why a submit is refused with helper_restarting, or empty. `onnxOp`: the capability is an ONNX op; `device` its "device" param ("auto"
// when none).
inline std::string restartRefusal(bool closing, bool restarts, bool stale, bool onnxOp, const std::string &device) {
    if (closing)
        return kRestartingWhy;
    if (restarts && stale && onnxOp && device != "cpu")
        return "the helper restarts to load the ONNX CUDA add-on installed since it started; send the job again once it is back";
    return {};
}

// Reads `fd` until end of file (or an error) and throws what it reads away: it only learns when the other end is gone. Then `onEof` runs.
// The thread is detached; `fd` must stay open for the life of the process (stdin).
inline void watchForEof(int fd, std::function<void()> onEof) {
    std::thread([fd, onEof = std::move(onEof)] {
        char buffer[4096];
        for (;;) {
            // poll first: a non-blocking stdin answers read with EAGAIN at once, which would spin.
            pollfd waiting{fd, POLLIN, 0};
            if (::poll(&waiting, 1, -1) < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            const ssize_t got = ::read(fd, buffer, sizeof buffer);
            if (got > 0)
                continue;
            if (got < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            break;
        }
        onEof();
    }).detach();
}

// The exit after a quiet time. `busy` is true while a job is queued or running or a download runs.
class IdleExit {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Busy = std::function<bool()>;

    IdleExit(std::chrono::seconds idle, Busy busy, Clock clock = [] { return std::chrono::steady_clock::now(); })
        : m_idle(idle), m_busy(std::move(busy)), m_clock(std::move(clock)) {
        m_last = m_clock();
    }

    // A request, at its start: one that counts as activity restarts the clock.
    void admit(const std::string &op) {
        if (op.empty() || !countsAsActivity(op))
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_last = m_clock();
    }

    // One look at the clock: true when the helper has been idle long enough to exit.
    bool due() {
        const bool busy = m_busy();
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = m_clock();
        if (busy)
            m_last = now;
        return now - m_last >= m_idle;
    }

    // Looks once a `poll`, and runs `onExit` once when it is due.
    void start(std::chrono::milliseconds poll, std::function<void()> onExit) {
        std::thread([this, poll, onExit = std::move(onExit)] {
            for (;;) {
                std::this_thread::sleep_for(poll);
                if (due()) {
                    onExit();
                    return;
                }
            }
        }).detach();
    }

private:
    std::chrono::seconds m_idle;
    Busy m_busy;
    Clock m_clock;
    std::mutex m_mutex;
    std::chrono::steady_clock::time_point m_last;
};

// The helper of a command-line call (`--serve --socket`) is started by a process that its own parent may have given more than the three
// standard descriptors: the lock a script holds with `flock FILE fugue ...`, a pipe that a `$(fugue ...)` waits to see closed. The helper
// serves for minutes after that call and must keep none of it (a held lock would stop the next `flock` of the script for ten minutes, a held
// pipe would make the script wait for the helper), so it closes every descriptor but the standard three before it opens its own.
inline void closeInheritedDescriptors() {
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0)
        return;
#endif
    std::vector<int> open;
    if (DIR *dir = ::opendir("/proc/self/fd")) {
        const int own = ::dirfd(dir);
        while (const dirent *entry = ::readdir(dir)) {
            const int fd = std::atoi(entry->d_name);
            if (fd >= 3 && fd != own && entry->d_name[0] != '.')
                open.push_back(fd);
        }
        ::closedir(dir);
    }
    for (const int fd : open)
        ::close(fd);
}

// The helper of a command-line call (`--serve --socket`) lives for as long as calls follow each other, and its stderr is a file the starter
// gave it (in tmpfs): kept to its last `keep` bytes whenever it passes `max`. True when it was cut. `fd` is the file's descriptor, which is
// opened for append (the writes go to the new end after the cut, with no hole) and may be write-only; a descriptor that is not a regular file
// (a terminal, a pipe, a journal) is left alone. A line another thread writes while this cuts may be lost or out of order: it is a log.
inline bool capLogFile(int fd, off_t max, off_t keep) {
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= max || keep <= 0 || keep >= max)
        return false;
    // The descriptor is write-only (a process's stderr): the file is read through /proc/self/fd, as the same file.
    const std::string self = "/proc/self/fd/" + std::to_string(fd);
    const int in = ::open(self.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return false;
    std::string tail(static_cast<size_t>(keep), '\0');
    const ssize_t got = ::pread(in, tail.data(), tail.size(), info.st_size - keep);
    ::close(in);
    if (got <= 0)
        return false;
    tail.resize(static_cast<size_t>(got));
    if (const size_t end = tail.find('\n'); end != std::string::npos && end + 1 < tail.size())
        tail.erase(0, end + 1); // from the start of a line
    if (::ftruncate(fd, 0) != 0)
        return false;
    ::lseek(fd, 0, SEEK_SET); // for a descriptor that is not opened for append
    for (size_t put = 0; put < tail.size();) {
        const ssize_t wrote = ::write(fd, tail.data() + put, tail.size() - put);
        if (wrote > 0)
            put += static_cast<size_t>(wrote);
        else if (wrote < 0 && errno != EINTR)
            break;
    }
    return true;
}

// cpp-httplib's default sets SO_REUSEPORT on its listener, which lets a second process of the same user bind the same port and take a
// share of the connections (the key is the only thing between it and the requests). Only SO_REUSEADDR is wanted: a restart on a port in TIME_WAIT.
inline void listenSocketOptions(socket_t sock) {
    const int on = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&on), sizeof on);
}

// A Unix socket path is acceptable: absolute, short enough for sockaddr_un, in a folder that exists, is this user's own and mode 0700 (not a
// link to one), and not taken. Else false, with why.
inline bool checkSocketPath(const std::string &path, std::string &why) {
    if (path.empty() || path[0] != '/') {
        why = "--socket needs an absolute path";
        return false;
    }
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        why = "--socket path is too long for a Unix socket";
        return false;
    }
    const size_t slash = path.rfind('/');
    const std::string folder = slash == 0 ? "/" : path.substr(0, slash);
    struct stat info {};
    if (::lstat(folder.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        why = "the folder of --socket (" + folder + ") is not a folder (a link is refused too)";
        return false;
    }
    if (info.st_uid != ::geteuid() || (info.st_mode & 0777) != 0700) {
        why = "the folder of --socket (" + folder + ") must be your own and mode 0700";
        return false;
    }
    if (::lstat(path.c_str(), &info) == 0) {
        why = "--socket " + path + " exists already";
        return false;
    }
    return true;
}

// Binds `server` to a new Unix socket at `path`, mode 0600. False with why.
inline bool bindUnixSocket(httplib::Server &server, const std::string &path, std::string &why) {
    if (!checkSocketPath(path, why))
        return false;
    server.set_address_family(AF_UNIX);
    // The port is not used for AF_UNIX, but 0 means "any port" to the library, which then reads one from the socket's address and fails.
    // (Not narrowing the process's umask for the bind: the folder is 0700, so no one else gets to the socket before the chmod.)
    const bool bound = server.bind_to_port(path, 1);
    if (!bound) {
        ::unlink(path.c_str());
        why = "cannot listen on " + path;
        return false;
    }
    if (::chmod(path.c_str(), 0600) != 0) {
        ::unlink(path.c_str());
        why = "cannot set mode 0600 on " + path;
        return false;
    }
    return true;
}

} // namespace fugue_helper
