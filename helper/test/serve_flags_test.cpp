// The options for a session someone else starts (helper/src/serve_flags.h): the exit on a closed stdin, the idle exit with an injected clock,
// the Unix socket (mode, folder rules) and the listener that does not share its port. No engine, no network beyond loopback.
// Also a job in a child process (src/run_job.h): which jobs go there, the start of the child, its request and reply, the reader of its
// progress, how its end is told.
// Run: cmake --build build-helper-<backend> --target fugue-helper-serve-flags-test && ctest --test-dir build-helper-<backend>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "httplib.h"

#include "run_job.h"
#include "serve_flags.h"

using namespace fugue_helper;
using std::chrono::seconds;
using std::chrono::steady_clock;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

bool waitFor(const std::function<bool()> &condition, int milliseconds = 3000) {
    for (int waited = 0; waited < milliseconds; waited += 5) {
        if (condition())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return condition();
}

mode_t modeOf(const std::string &path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 ? info.st_mode & 07777 : 0;
}

// The log of a helper that outlives its calls (capLogFile): a file that passes the limit is cut to its last lines, whole lines, and what is
// written after goes to the end of what is kept (no hole), whether the descriptor was opened for append or not; a terminal or a pipe is left.
void testCapLog() {
    char name[] = "/tmp/fugue-caplog-XXXXXX";
    const int made = ::mkstemp(name);
    if (made < 0) {
        expect(false, "mkstemp");
        return;
    }
    ::close(made);
    for (const bool append : {true, false}) {
        ::truncate(name, 0);
        const int fd = ::open(name, O_WRONLY | O_CREAT | (append ? O_APPEND : 0), 0600);
        std::string written;
        for (int i = 0; i < 400; ++i) {
            const std::string line = "line " + std::to_string(i) + " " + std::string(60, 'x') + "\n";
            written += line;
            if (::write(fd, line.data(), line.size()) < 0)
                break;
        }
        const std::string label = append ? "(append) " : "(offset) ";
        expect(!capLogFile(fd, static_cast<off_t>(written.size()), 4096), label + "a file at its limit is left");
        expect(capLogFile(fd, static_cast<off_t>(written.size() - 1), 4096), label + "a file over its limit is cut");
        struct stat info {};
        ::fstat(fd, &info);
        expect(info.st_size > 0 && info.st_size <= 4096, label + "it is kept to its last bytes: " + std::to_string(info.st_size));
        const std::string line = "after the cut\n";
        if (::write(fd, line.data(), line.size()) < 0)
            expect(false, "write");
        ::close(fd);
        std::string kept;
        char buffer[8192];
        const int in = ::open(name, O_RDONLY);
        for (ssize_t got; (got = ::read(in, buffer, sizeof buffer)) > 0;)
            kept.append(buffer, static_cast<size_t>(got));
        ::close(in);
        expect(kept.rfind("line ", 0) == 0, label + "it starts at a whole line");
        expect(kept.size() > line.size() && kept.compare(kept.size() - line.size(), line.size(), line) == 0, label + "the write after the cut follows the kept lines");
        expect(kept.find('\0') == std::string::npos, label + "no hole");
        expect(kept.find("line 399 ") != std::string::npos && kept.find("line 0 ") == std::string::npos, label + "the last lines are the ones kept");
    }
    ::unlink(name);
    int fds[2];
    if (::pipe(fds) == 0) {
        expect(!capLogFile(fds[1], 0, 1), "a pipe is left alone");
        ::close(fds[0]);
        ::close(fds[1]);
    }
}

void testEof() {
    int fds[2];
    if (::pipe(fds) != 0) {
        expect(false, "pipe");
        return;
    }
    std::atomic<bool> ended{false};
    watchForEof(fds[0], [&ended] { ended = true; });
    const char data[] = "job data nobody asked for";
    expect(::write(fds[1], data, sizeof data) == static_cast<ssize_t>(sizeof data), "bytes written to the pipe");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    expect(!ended, "data on stdin is not an end (it is read and dropped)");
    ::close(fds[1]);
    expect(waitFor([&ended] { return ended.load(); }), "a closed stdin ends the helper");
    ::close(fds[0]);
}

void testIdle() {
    steady_clock::time_point now = steady_clock::now();
    std::mutex lock;
    bool busy = false;
    const auto at = [&](int s) { std::lock_guard<std::mutex> g(lock); now = steady_clock::time_point() + seconds(1000 + s); };
    at(0);
    IdleExit idle(
        seconds(60), [&] { std::lock_guard<std::mutex> g(lock); return busy; }, [&] { std::lock_guard<std::mutex> g(lock); return now; });
    at(59);
    expect(!idle.due(), "not idle long enough at 59 s");
    at(60);
    expect(idle.due(), "idle at 60 s");
    at(100);
    idle.admit("describe");
    expect(idle.due(), "describe is not activity");
    idle.admit("models");
    idle.admit("fetch_status");
    expect(idle.due(), "models and fetch_status are not activity");
    idle.admit("submit");
    expect(!idle.due(), "submit restarts the clock");
    at(159);
    expect(!idle.due(), "59 s after the submit");
    at(160);
    expect(idle.due(), "60 s after the submit");
    { std::lock_guard<std::mutex> g(lock); busy = true; }
    at(500);
    expect(!idle.due(), "a running job is never idle");
    { std::lock_guard<std::mutex> g(lock); busy = false; }
    at(559);
    expect(!idle.due(), "the clock starts when the job ends");
    at(560);
    expect(idle.due(), "idle 60 s after the job ended");
    idle.admit("upload_chunk");
    expect(!idle.due(), "an upload chunk is activity");

    // The thread: a clock that is already past the limit makes it run onExit once.
    std::atomic<int> exits{0};
    IdleExit quick(seconds(0), [] { return false; });
    quick.start(std::chrono::milliseconds(5), [&exits] { ++exits; });
    expect(waitFor([&exits] { return exits.load() == 1; }), "the idle thread exits when due");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    expect(exits == 1, "and only once");
}

std::string makeFolder(mode_t mode) {
    char name[] = "/tmp/fugue-flags-XXXXXX";
    if (!::mkdtemp(name))
        return {};
    ::chmod(name, mode);
    return name;
}

void testSocket() {
    const std::string folder = makeFolder(0700);
    const std::string path = folder + "/sock";
    std::string why;
    const auto refused = [&why](const std::string &path, const std::string &what) {
        const bool ok = !checkSocketPath(path, why) && !why.empty();
        expect(ok, what + (ok ? ": " + why : ""));
    };
    httplib::Server server;
    server.Get("/ping", [](const httplib::Request &, httplib::Response &res) { res.set_content("pong", "text/plain"); });
    server.set_socket_options(listenSocketOptions);
    const bool bound = bindUnixSocket(server, path, why);
    expect(bound, "a socket in a 0700 folder of this user binds " + why);
    if (!bound)
        return;
    expect(modeOf(path) == 0600, "the socket is mode 0600");
    std::thread serving([&server] { server.listen_after_bind(); });
    server.wait_until_ready();
    httplib::Client client(path);
    client.set_address_family(AF_UNIX);
    const auto answer = client.Get("/ping");
    expect(answer && answer->status == 200 && answer->body == "pong", "it answers over the socket");
    server.stop();
    serving.join();
    ::unlink(path.c_str());

    refused(path + "x/sock", "a folder that does not exist is refused");
    { FILE *f = std::fopen(path.c_str(), "w"); if (f) std::fclose(f); }
    refused(path, "a path that exists is refused");
    ::unlink(path.c_str());

    ::chmod(folder.c_str(), 0755);
    refused(path, "a 0755 folder is refused");
    ::chmod(folder.c_str(), 0770);
    refused(path, "a 0770 folder is refused");
    ::chmod(folder.c_str(), 0500);
    refused(path, "a 0500 folder is refused (not exactly 0700)");
    ::chmod(folder.c_str(), 0700);
    expect(checkSocketPath(path, why), "back to 0700 it is accepted");

    const std::string link = folder + "-link";
    expect(::symlink(folder.c_str(), link.c_str()) == 0, "a link to the folder is made");
    refused(link + "/sock", "a link in place of the folder is refused");
    ::unlink(link.c_str());
    refused("relative/sock", "a relative path is refused");
    refused("/", "no path is refused");
    refused("/sock", "a socket in / (root's, 0755) is refused");
    refused(folder + "/" + std::string(200, 'a'), "a path longer than sockaddr_un is refused");
    httplib::Server badFolder;
    ::chmod(folder.c_str(), 0755);
    expect(!bindUnixSocket(badFolder, path, why) && modeOf(path) == 0, "bindUnixSocket makes no socket in a bad folder");
    ::chmod(folder.c_str(), 0700);
    ::rmdir(folder.c_str());
}

void testDoublePort() {
    httplib::Server first, second;
    first.set_socket_options(listenSocketOptions);
    second.set_socket_options(listenSocketOptions);
    const int port = first.bind_to_any_port("127.0.0.1");
    expect(port > 0, "the first helper binds a port");
    expect(!second.bind_to_port("127.0.0.1", port), "a second helper on the same port fails to bind");
    // What the library's own default would have done (why the option is set): the second bind succeeds and shares the port.
    httplib::Server shared, sharing;
    const int other = shared.bind_to_any_port("127.0.0.1");
    expect(other > 0 && sharing.bind_to_port("127.0.0.1", other), "(control) the library's default shares a port");
}

} // namespace

// A job in a child process (run_job.h, main.cpp runInChild).
void testRunJob() {
    expect(jobMayUseCuda(true, "cuda", false) && jobMayUseCuda(true, "auto", true), "an ONNX job on cuda, or on auto with a CUDA device, may use CUDA");
    expect(!jobMayUseCuda(true, "auto", false), "... not on auto where no CUDA device shows: it runs on the processor with either library");
    expect(!jobMayUseCuda(true, "cpu", true) && !jobMayUseCuda(false, "cuda", true), "... nor on the processor, nor a job that is no ONNX op");

    expect(progressOfLine(R"({"progress":0.25})") == 0.25, "a progress line");
    expect(progressOfLine(R"({"outputs":[]})") < 0 && progressOfLine("log text") < 0, "a reply or other text is no progress");
    expect(progressOfLine(R"({"progress":0.5,"outputs":[]})") < 0, "a line with more than the progress is no progress");
    std::vector<double> seen;
    const auto progress = [&seen](double done) { seen.push_back(done); };
    ProgressLines lines;
    lines.feed("{\"progress\":0.1}\n{\"prog", progress); // a line split across two reads
    lines.feed("ress\":0.6}\n\nengine text with no newline{\"progress\":0.7}\n{\"outputs\":[]}\n", progress);
    expect(seen == std::vector<double>{0.1, 0.6}, "each whole progress line is relayed once, a split one too; other text is passed over");
    seen.clear();
    lines.feed(std::string(ProgressLines::kMaxLine + 1, 'x'), progress);
    lines.feed("{\"progress\":0.9}\n{\"progress\":0.3}\n", progress);
    expect(seen == std::vector<double>{0.3}, "a line past the cap is dropped up to its newline, and the next line is read");
    expect(childEnd(0) == "exited with 0", "a clean exit is told");
    expect(childEnd(SIGKILL).rfind("was killed by signal 9", 0) == 0, "a kill names its signal");

    // The child: stdin is /dev/null, stdout the pipe, the request on 3, the reply on 4, and a descriptor the parent holds (its sockets) is
    // not open in it.
    const int opened = ::open("/dev/null", O_RDONLY);
    const int held = ::fcntl(opened, F_DUPFD, 50); // not close-on-exec, as a socket may be; high, so no descriptor of `ls` itself is taken for it
    ::close(opened);
    std::string text, why, reply;
    int status = -1;
    {
        RunJobChild child;
        const bool started = child.start("/bin/sh", {"/bin/sh", "-c",
                                          "echo '{\"progress\":0.5}'; readlink /proc/$$/fd/0; ls /proc/$$/fd | tr '\\n' ' '; "
                                          "printf '%s' \"$(cat <&3)\" | tr a-z A-Z >&4"},
                                         R"({"op":"removebg"})", why);
        expect(started && child.pid() > 0, "the child starts: " + why);
        char buffer[256];
        for (ssize_t got; (got = ::read(child.out(), buffer, sizeof buffer)) > 0;)
            text.append(buffer, size_t(got));
        status = child.wait();
        reply = child.reply();
    }
    expect(childEnd(status) == "exited with 0", "it ends well: " + childEnd(status));
    expect(text.rfind("{\"progress\":0.5}\n/dev/null\n", 0) == 0, "its stdout is the pipe and its stdin /dev/null: " + text);
    expect(text.find(" " + std::to_string(held) + " ") == std::string::npos, "the parent's other descriptors are closed in it: " + text);
    expect(reply == R"({"OP":"REMOVEBG"})", "it reads the request on 3 and writes its reply on 4: " + reply);
    ::close(held);

    // Left without a wait (an exception in the parent): the child is killed and reaped, not left running nor a zombie.
    pid_t left = -1;
    {
        RunJobChild child;
        expect(child.start("/bin/sleep", {"/bin/sleep", "30"}, "", why), "a long child starts: " + why);
        left = child.pid();
    }
    expect(::kill(left, 0) != 0 && errno == ESRCH, "a child left without a wait is killed and reaped");
    RunJobChild missing;
    expect(!missing.start("/nonexistent/fugue-helper", {"fugue-helper"}, "", why) && !why.empty(),
           "a program that is not there is an error: " + why);

    // It shows the name it is given (the helper's, not /proc/self/exe); killed, a grandchild holding its stdout dies too, so the read ends.
    {
        RunJobChild child;
        expect(child.start("/bin/sh", {"fugue-helper-test", "-c", "tr '\\0' ' ' </proc/$$/cmdline; echo; sleep 30 & wait"}, "", why),
               "a child with a grandchild starts: " + why);
        std::string shown;
        char buffer[256];
        for (ssize_t got; shown.find('\n') == std::string::npos && (got = ::read(child.out(), buffer, sizeof buffer)) > 0;)
            shown.append(buffer, size_t(got));
        expect(shown.rfind("fugue-helper-test -c ", 0) == 0, "its argv[0] is the name given: " + shown);
        killRunJob(child.pid());
        while (::read(child.out(), buffer, sizeof buffer) > 0) {
        }
        expect(childEnd(child.wait()).rfind("was killed by signal 9", 0) == 0, "the read ends once the child and its grandchild are killed");
    }

    // The child's own start: it ends at once when the pid it was given is not its parent (the parent ended before it could say so).
    if (const pid_t pid = ::fork(); pid == 0)
        ::_exit(runJobChildStart(::getppid()) ? 0 : 1);
    else {
        int ended = -1;
        ::waitpid(pid, &ended, 0);
        expect(childEnd(ended) == "exited with 0", "a child whose parent is the one it was told goes on");
    }
    if (const pid_t pid = ::fork(); pid == 0)
        ::_exit(runJobChildStart(1) ? 0 : 1);
    else {
        int ended = -1;
        ::waitpid(pid, &ended, 0);
        expect(childEnd(ended) == "exited with 1", "a child told another parent ends");
    }
}

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    testEof();
    testCapLog();
    testIdle();
    testSocket();
    testDoublePort();
    testRunJob();
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
