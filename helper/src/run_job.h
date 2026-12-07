// One job in a child process of the helper: how a job whose op may use CUDA still runs on CUDA after Fugue's ONNX CUDA add-on was installed
// beside a helper that had opened ONNX Runtime already (ONNX Runtime loads once per process, and a second one in the same process is unsafe:
// onnx_addon.h onnxAddonNewer). main.cpp's worker writes the job's one-shot request to a file and starts `/proc/self/exe --run-job FILE
// [--cache DIR]`, which loads the add-on fresh, prints {"progress": x} lines on stdout as it goes, and its reply as the last line. The
// parent relays the progress, kills the child on cancel, and keeps every file, blob and work folder of the job, as it does for a job it runs
// itself. Pure parts here (the rule, the reader); the spawn is POSIX only.
#pragma once

#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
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

// A child's stdout, read in pieces as they come: each progress line goes to `progress`, any other whole line is kept, and the last one
// kept is the reply (an engine that prints to stdout too cannot hide it).
class ChildLines {
public:
    void feed(std::string_view bytes, const std::function<void(double)> &progress) {
        m_partial.append(bytes);
        std::string::size_type end;
        while ((end = m_partial.find('\n')) != std::string::npos) {
            take(m_partial.substr(0, end), progress);
            m_partial.erase(0, end + 1);
        }
    }
    // At the end of the stream: a last line without its newline counts too.
    void finish(const std::function<void(double)> &progress) {
        if (!m_partial.empty())
            take(m_partial, progress);
        m_partial.clear();
    }
    const std::string &last() const { return m_last; }

private:
    void take(const std::string &line, const std::function<void(double)> &progress) {
        if (line.empty())
            return;
        const double done = progressOfLine(line);
        if (done < 0)
            m_last = line;
        else if (progress)
            progress(done);
    }
    std::string m_partial, m_last;
};

// How a child ended, as waitpid's status says: "exited with 3", "was killed by signal 9 (Killed)".
inline std::string childEnd(int status) {
    if (WIFEXITED(status))
        return "exited with " + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return "was killed by signal " + std::to_string(WTERMSIG(status)) + " (" + ::strsignal(WTERMSIG(status)) + ")";
    return "ended";
}

// Starts `args` (args[0] the program) with stdin from /dev/null, stdout into a pipe whose read end goes to `out`, stderr shared, and no
// other descriptor (the helper's sockets and files stay its own); it dies with the thread that started it (PR_SET_PDEATHSIG). The helper
// has threads, so between fork and exec only async-signal-safe calls. The child's pid, or -1 with `why`.
inline pid_t spawnChild(const std::vector<std::string> &args, int &out, std::string &why) {
    std::vector<char *> argv;
    for (const std::string &arg : args)
        argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);
    const int devNull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    int pipeFds[2];
    if (devNull < 0 || ::pipe2(pipeFds, O_CLOEXEC) != 0) {
        why = std::strerror(errno);
        if (devNull >= 0)
            ::close(devNull);
        return -1;
    }
    const long openMax = ::sysconf(_SC_OPEN_MAX);
    const int lastFd = openMax > 0 && openMax < 65536 ? int(openMax) : 65536;
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) // the parent ended before the line above
            ::_exit(127);
        sigset_t none;
        ::sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr); // the helper blocks SIGINT and SIGTERM in its threads for its sigwait
        if (::dup2(devNull, STDIN_FILENO) < 0 || ::dup2(pipeFds[1], STDOUT_FILENO) < 0)
            ::_exit(127);
#ifdef SYS_close_range
        if (::syscall(SYS_close_range, 3U, ~0U, 0U) != 0)
#endif
            for (int fd = 3; fd < lastFd; ++fd)
                ::close(fd);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    const int forkError = errno;
    ::close(devNull);
    ::close(pipeFds[1]);
    if (pid < 0) {
        ::close(pipeFds[0]);
        why = std::strerror(forkError);
        return -1;
    }
    out = pipeFds[0];
    return pid;
}

} // namespace fugue_helper
