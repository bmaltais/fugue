// The pod's idle stop (helper/src/runpod_idle.h) with an injected clock, sleep and exit, against a fake RunPod API on loopback:
// no engine, no network beyond loopback, no real wait.
// Run: cmake --build build-helper-<backend> --target fugue-helper-idle-test && ctest --test-dir build-helper-<backend>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "httplib.h"

#include "runpod_idle.h"

using namespace fugue_helper;
using std::chrono::milliseconds;
using std::chrono::minutes;
using std::chrono::steady_clock;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

// A fake of POST /v2/pods/<id>/action: answers from `statuses` in turn (the last repeats), and keeps what it was sent.
struct FakeApi {
    httplib::Server server;
    std::thread thread;
    int port = 0;
    std::mutex mutex;
    std::vector<int> statuses{204};
    size_t calls = 0;
    std::string lastPath, lastAuth, lastBody;

    FakeApi() {
        server.Post(R"(/v2/pods/([^/]+)/action)", [this](const httplib::Request &req, httplib::Response &res) {
            std::lock_guard<std::mutex> lock(mutex);
            lastPath = req.path;
            lastAuth = req.get_header_value("Authorization");
            lastBody = req.body;
            const int status = statuses[std::min(calls, statuses.size() - 1)];
            ++calls;
            res.status = status;
            if (status == 302)
                res.set_header("Location", "https://evil.example/steal");
            else if (status >= 400)
                res.set_content("{\"detail\":\"no\\u0007\\r\\nINJECT\"}", "application/problem+json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~FakeApi() {
        server.stop();
        thread.join();
    }
    std::string base() const { return "http://127.0.0.1:" + std::to_string(port); }
};

std::string writeKey(const std::string &text) {
    const std::string path = "idle-test-key-" + std::to_string(::getpid());
    std::ofstream(path) << text << "\n";
    return path;
}

struct Fixture {
    FakeApi api;
    std::string keyFile = writeKey("  rp_pod_key  ");
    steady_clock::time_point now = steady_clock::now();
    bool busy = false;
    int exits = 0;
    std::vector<long> sleeps;
    IdleConfig config;
    std::unique_ptr<IdleStop> stop;

    Fixture() {
        config.idleMinutes = 15;
        config.keyFile = keyFile;
        config.podId = "pod_abc-1";
        config.apiBase = api.base();
        config.backoff = {milliseconds(100), milliseconds(200), milliseconds(400)};
        stop = std::make_unique<IdleStop>(config, [this] { return busy; }, [this] { return now; }, [this] { ++exits; },
                                         [this](milliseconds time) { sleeps.push_back(static_cast<long>(time.count())); });
    }
    ~Fixture() { std::remove(keyFile.c_str()); }
};

} // namespace

int main() {
    expect(countsAsActivity("submit") && countsAsActivity("status") && countsAsActivity("result") && countsAsActivity("cancel") && countsAsActivity("fetch") &&
               countsAsActivity("fetch_cancel"),
           "submit, status, result, cancel, fetch and fetch_cancel are activity");
    expect(!countsAsActivity("describe") && !countsAsActivity("models") && !countsAsActivity("fetch_status") && !countsAsActivity("shutdown"),
           "describe, models, fetch_status and shutdown are not");
    expect(logSafe(std::string("a\x07\r\nb\xff") + std::string(300, 'x')).find_first_of("\r\n\x07\xff") == std::string::npos && logSafe(std::string(300, 'x')).size() < 210,
           "a log line from server text has no control bytes and is cut short");

    {
        Fixture f;
        expect(f.stop->step() == IdleStop::Outcome::Waiting, "a new pod is not idle");
        f.now += minutes(14);
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 0, "14 of 15 minutes: nothing is called");
        f.stop->touch();
        f.now += minutes(14);
        expect(f.stop->step() == IdleStop::Outcome::Waiting, "activity starts the 15 minutes again");
        f.busy = true;
        f.now += minutes(30);
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 0, "a running job is never idle");
        f.busy = false;
        f.now += minutes(14);
        expect(f.stop->step() == IdleStop::Outcome::Waiting, "the clock starts when the job ends");
        f.now += minutes(2);
        expect(f.stop->step() == IdleStop::Outcome::Terminated, "15 idle minutes end the pod");
        expect(f.exits == 1 && f.api.calls == 1, "it called once and exited");
        expect(f.api.lastPath == "/v2/pods/pod_abc-1/action" && f.api.lastAuth == "Bearer rp_pod_key" && f.api.lastBody == "{\"action\":\"terminate\"}",
               "path, bearer key (trimmed from its file) and body are right");
    }
    {
        Fixture f;
        f.api.statuses = {404};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Terminated, "404 (the pod is already gone) counts as ended");
    }
    {
        Fixture f;
        f.api.statuses = {500, 429, 204};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Terminated && f.api.calls == 3 && f.sleeps == std::vector<long>({100, 200}) && f.exits == 1,
               "a failure is retried with a growing wait until it works");
    }
    {
        Fixture f;
        f.api.statuses = {409};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Failed && f.exits == 0 && f.api.calls == 4 && f.sleeps.size() == 3, "when every attempt fails it does not exit");
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 4, "and it waits another idle period before it tries again");
    }
    {
        Fixture f;
        f.api.statuses = {302};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Failed && f.exits == 0, "a redirect is not followed and is a failure");
    }
    {
        Fixture f;
        std::string why;
        expect(IdleStop::check(f.config, true, why), "good settings pass: " + why);
        IdleConfig bad = f.config;
        for (const char *base : {"http://example.com", "https://evil.example", "https://api.runpod.io.evil.example", "http://127.0.0.1.evil.example:80", "http://127.0.0.1:", "http://127.0.0.1:99999",
                                 "http://127.0.0.1:80/x", "ftp://127.0.0.1:80", "http://10.0.0.1:80"}) {
            bad.apiBase = base;
            expect(!IdleStop::check(bad, true, why), std::string("refused: ") + base);
        }
        bad = f.config;
        bad.apiBase = "https://api.runpod.io";
        expect(IdleStop::check(bad, true, why) && !IdleStop::check(bad, false, why), "the real API needs TLS");
        bad = f.config;
        bad.podId = "../x";
        expect(!IdleStop::check(bad, true, why), "a pod id is letters, digits, - and _");
        bad = f.config;
        bad.idleMinutes = 0;
        expect(!IdleStop::check(bad, true, why), "no minutes, no stop");
        bad = f.config;
        bad.keyFile = "/nonexistent/key";
        expect(!IdleStop::check(bad, true, why), "a key file that cannot be read is refused");
    }
    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
