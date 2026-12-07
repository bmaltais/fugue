// One job in a child process of the helper: how a job whose op may use CUDA still runs on CUDA after Fugue's ONNX CUDA add-on was installed
// beside a helper that had opened ONNX Runtime already (ONNX Runtime loads once per process, and a second one in the same process is unsafe:
// onnx_addon.h onnxAddonNewer). main.cpp's worker hands the job's one-shot request to `fugue-helper --run-job --parent PID
// [--cache DIR]` (its own binary, /proc/self/exe, under its own name), which loads the add-on fresh, prints {"progress": x} lines on stdout as it goes, and writes its reply to a descriptor of
// its own. The parent relays the progress, kills the child on cancel, and keeps every file, blob and work folder of the job, as it does for
// a job it runs itself. Pure parts here (the rule, the reader) and the child (RunJobChild); Linux only.
#pragma once

#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"

namespace fugue_helper {

// Whether an ONNX job may run on CUDA, so a helper whose ONNX Runtime is stale runs it in a child process: `device` cuda, or auto where a
// CUDA device shows. On a machine with none, auto runs on the processor with either library, so the helper runs it itself.
inline bool jobMayUseCuda(bool onnxOp, const std::string &device, bool cudaDevice) {
    return onnxOp && (device == "cuda" || (device != "cpu" && cudaDevice));
}

// A child's progress line, {"progress": x} with nothing else, as x; or a negative number for any other line.
inline double progressOfLine(std::string_view line) {
    const nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
    if (!value.is_object() || value.size() != 1 || !value.contains("progress") || !value["progress"].is_number())
        return -1;
    return value["progress"].get<double>();
}

// A child's stdout, read in pieces as they come: each whole {"progress": x} line goes to `progress`. Anything else an engine prints there is
// passed over; the reply comes on its own descriptor (RunJobChild), so no output can hide or fake it. A line longer than kMaxLine is dropped
// as it comes, not kept: a progress line is a few bytes, so a longer one is engine text, which is passed over anyway, and the job goes on.
class ProgressLines {
public:
    static constexpr std::size_t kMaxLine = std::size_t(1) << 20;

    void feed(std::string_view bytes, const std::function<void(double)> &progress) {
        for (;;) {
            const std::string_view::size_type end = bytes.find('\n');
            const std::string_view piece = bytes.substr(0, end);
            if (!m_dropping && m_partial.size() + piece.size() > kMaxLine) {
                m_partial.clear();
                m_partial.shrink_to_fit();
                m_dropping = true;
            }
            if (!m_dropping)
                m_partial.append(piece);
            if (end == std::string_view::npos)
                return;
            if (const double done = m_dropping ? -1 : progressOfLine(m_partial); done >= 0 && progress)
                progress(done);
            m_partial.clear();
            m_dropping = false;
            bytes.remove_prefix(end + 1);
        }
    }

private:
    std::string m_partial;
    bool m_dropping = false; // in a line past kMaxLine, until its newline
};

// How a child ended, as waitpid's status says: "exited with 3", "was killed by signal 9 (Killed)".
inline std::string childEnd(int status) {
    if (WIFEXITED(status))
        return "exited with " + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return "was killed by signal " + std::to_string(WTERMSIG(status)) + " (" + ::strsignal(WTERMSIG(status)) + ")";
    return "ended";
}

// All of `text` to `fd`, through short writes and signals.
inline bool writeAll(int fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t put = ::write(fd, text.data(), text.size());
        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return false;
        text.remove_prefix(size_t(put));
    }
    return true;
}

// The child's descriptors: its request to read, its reply to write (both memory files: nothing on disk for another user to read or swap,
// nothing left behind when the helper ends at once), and the first one it closes from.
constexpr int kRunJobRequestFd = 3;
constexpr int kRunJobReplyFd = 4;

// The child's own start (`--run-job --parent PID`): it dies with the thread that started it (PR_SET_PDEATHSIG), and ends at once when that
// parent ended before it could say so.
inline bool runJobChildStart(pid_t parent) {
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    return ::getppid() == parent;
}

// Kills a child RunJobChild started and every process it started in turn (its process group, which is its own): a grandchild left holding
// its stdout would keep the parent's read from ending.
inline void killRunJob(pid_t pid) {
    ::kill(-pid, SIGKILL);
}

// One child running a job: started by posix_spawn (glibc's is clone(CLONE_VM | CLONE_VFORK) and exec, so a big helper with many threads
// is neither copied nor left with a lock another thread held), in a process group of its own (killRunJob), with stdin /dev/null, stdout a pipe (out()), stderr shared, the request on
// kRunJobRequestFd, the reply on kRunJobReplyFd and no other descriptor (the helper's sockets and files stay its own). However the caller
// leaves (an exception too), the child is killed and reaped and every descriptor closed.
class RunJobChild {
public:
    RunJobChild() = default;
    RunJobChild(const RunJobChild &) = delete;
    RunJobChild &operator=(const RunJobChild &) = delete;
    ~RunJobChild() {
        if (m_pid > 0) {
            killRunJob(m_pid);
            wait();
        }
        for (int fd : {m_out, m_request, m_reply})
            if (fd >= 0)
                ::close(fd);
    }

    // Starts `program` with `args` (args[0] the name it shows, as in ps) and `request` to read. False with `why` when it could not.
    bool start(const char *program, const std::vector<std::string> &args, std::string_view request, std::string &why) {
        int pipeFds[2] = {-1, -1};
        m_request = high(::memfd_create("fugue-run-job-request", MFD_CLOEXEC));
        m_reply = high(::memfd_create("fugue-run-job-reply", MFD_CLOEXEC));
        if (m_request < 0 || m_reply < 0 || !writeAll(m_request, request) || ::lseek(m_request, 0, SEEK_SET) != 0 ||
            ::pipe2(pipeFds, O_CLOEXEC) != 0) {
            why = std::strerror(errno);
            return false;
        }
        m_out = high(pipeFds[0]);
        const int writeEnd = high(pipeFds[1]);
        if (m_out < 0 || writeEnd < 0) {
            why = std::strerror(errno);
            if (writeEnd >= 0)
                ::close(writeEnd);
            return false;
        }
        std::vector<char *> argv;
        for (const std::string &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        // Every source is 10 or above (high()), so no dup2 below overwrites one that a later one reads. addclosefrom_np needs glibc 2.34
        // (the helper's floor is 2.35, its Ubuntu 22.04 build); glibc closes by /proc/self/fd where the kernel has no close_range.
        // Each setup call's error stops the start: a child without one of them would keep the helper's descriptors or signal mask.
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attributes;
        ::posix_spawn_file_actions_init(&actions);
        ::posix_spawnattr_init(&attributes);
        sigset_t none;
        ::sigemptyset(&none);
        int failed = 0;
        for (const int step : {::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0),
                               ::posix_spawn_file_actions_adddup2(&actions, writeEnd, STDOUT_FILENO),
                               ::posix_spawn_file_actions_adddup2(&actions, m_request, kRunJobRequestFd),
                               ::posix_spawn_file_actions_adddup2(&actions, m_reply, kRunJobReplyFd),
                               ::posix_spawn_file_actions_addclosefrom_np(&actions, kRunJobReplyFd + 1),
                               // the helper blocks SIGINT and SIGTERM in its threads for its sigwait
                               ::posix_spawnattr_setsigmask(&attributes, &none),
                               ::posix_spawnattr_setpgroup(&attributes, 0),
                               ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP)})
            if (failed == 0)
                failed = step;
        const bool prepared = failed == 0;
        pid_t pid = -1;
        if (prepared)
            failed = ::posix_spawn(&pid, program, &actions, &attributes, argv.data(), environ);
        ::posix_spawn_file_actions_destroy(&actions);
        ::posix_spawnattr_destroy(&attributes);
        ::close(writeEnd);
        if (failed != 0) {
            why = (prepared ? "" : "cannot prepare its start: ") + std::string(std::strerror(failed));
            return false;
        }
        m_pid = pid;
        return true;
    }

    pid_t pid() const { return m_pid; }
    int out() const { return m_out; }

    // Waits for its end: waitpid's status. Once only; the pid is not the child's after it.
    int wait() {
        int status = 0;
        while (::waitpid(m_pid, &status, 0) < 0 && errno == EINTR) {
        }
        m_pid = -1;
        return status;
    }

    // What it wrote to its reply descriptor (after wait()).
    std::string reply() const {
        std::string text;
        char buffer[4096];
        for (off_t at = 0;;) {
            const ssize_t got = ::pread(m_reply, buffer, sizeof buffer, at);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                return text;
            text.append(buffer, size_t(got));
            at += got;
        }
    }

private:
    // `fd` moved to 10 or above (close-on-exec), the original closed; -1 stays -1.
    static int high(int fd) {
        if (fd < 0)
            return -1;
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
        ::close(fd);
        return moved;
    }

    pid_t m_pid = -1;
    int m_out = -1, m_request = -1, m_reply = -1;
};

} // namespace fugue_helper
