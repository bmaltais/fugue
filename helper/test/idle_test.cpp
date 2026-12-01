// The pod's idle stop (helper/src/runpod_idle.h) with an injected clock, sleep and exit, against a fake RunPod API on loopback:
// no engine, no network beyond loopback, no real wait.
// Run: cmake --build build-helper-<backend> --target fugue-helper-idle-test && ctest --test-dir build-helper-<backend>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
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
    std::vector<std::string> bodies;

    FakeApi() {
        server.Post(R"(/v2/pods/([^/]+)/action)", [this](const httplib::Request &req, httplib::Response &res) {
            std::lock_guard<std::mutex> lock(mutex);
            lastPath = req.path;
            lastAuth = req.get_header_value("Authorization");
            lastBody = req.body;
            bodies.push_back(req.body);
            const int status = statuses[std::min(calls, statuses.size() - 1)];
            ++calls;
            res.status = status;
            if (status == 302)
                res.set_header("Location", "/v2/pods/other/action");
            else if (status >= 400)
                res.set_content("{\"detail\":\"no\\u0007\\r\\nINJECT\"}", "application/problem+json");
        });
        server.Get("/v2/pods/other/action", [this](const httplib::Request &req, httplib::Response &) { // a followed 302 comes as a GET
            std::lock_guard<std::mutex> lock(mutex);
            lastPath = req.path;
            ++calls;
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
    std::vector<long> sleeps;
    std::function<void()> onSleep; // what happens while it waits between attempts
    IdleConfig config;
    std::unique_ptr<IdleStop> stop;

    Fixture() {
        config.idleMinutes = 15;
        config.keyFile = keyFile;
        config.podId = "podabc123";
        config.apiBase = api.base();
        config.backoff = {milliseconds(100), milliseconds(200), milliseconds(400)};
        stop = std::make_unique<IdleStop>(config, [this] { return busy; }, [this] { return now; },
                                         [this](milliseconds time) {
                                             sleeps.push_back(static_cast<long>(time.count()));
                                             if (onSleep)
                                                 onSleep();
                                         });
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
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 0 && !f.stop->refusing(), "14 of 15 minutes: nothing is called");
        f.stop->admit("status");
        f.now += minutes(14);
        expect(f.stop->step() == IdleStop::Outcome::Waiting, "activity starts the 15 minutes again");
        f.busy = true;
        f.now += minutes(30);
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 0, "a running job is never idle");
        f.busy = false;
        f.now += minutes(14);
        expect(f.stop->step() == IdleStop::Outcome::Waiting, "the clock starts when the job ends");
        f.now += minutes(2);
        expect(f.stop->step() == IdleStop::Outcome::Accepted, "15 idle minutes end the pod");
        expect(f.api.calls == 1 && f.stop->refusing() && f.stop->info().state == "ending", "one call; new work is refused from now on");
        expect(!f.stop->admit("submit") && !f.stop->admit("fetch") && !f.stop->admit("upload_begin") && f.stop->admit("upload_status"),
               "while it ends, submit, fetch and upload_begin are refused; status is not");
        expect(f.api.lastPath == "/v2/pods/podabc123/action" && f.api.lastAuth == "Bearer rp_pod_key" && f.api.lastBody == "{\"action\":\"terminate\"}",
               "path, bearer key (trimmed from its file) and body are right");
        f.stop->admit("status");
        f.now += minutes(5);
        expect(f.stop->step() == IdleStop::Outcome::Accepted && f.api.calls == 1 && f.stop->refusing(), "once accepted it neither exits nor asks again nor takes work back");
    }
    {
        Fixture f;
        f.api.statuses = {404};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Failed && f.api.calls == 4 && !f.stop->refusing(), "404 is not success: it is tried again, and the pod takes work after the last failure");
        expect(f.stop->info().failed.find("404") != std::string::npos, "a 404 reaches describe at once (failed)");
    }
    {
        Fixture f;
        f.api.statuses = {409};
        f.now += minutes(16);
        f.stop->step();
        expect(f.stop->info().failed.empty() && f.stop->info().state == "watching", "one failed batch is not yet a warning");
        f.now += minutes(16);
        f.stop->step();
        expect(f.stop->info().failed.find("2 tries") != std::string::npos, "two failed batches say so in describe");
    }
    {
        Fixture f;
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Accepted, "accepted");
        f.now += minutes(9);
        expect(f.stop->step() == IdleStop::Outcome::Accepted && f.stop->refusing() && f.stop->info().failed.empty(), "9 minutes after the accept it is still ending");
        f.now += minutes(2);
        expect(f.stop->step() == IdleStop::Outcome::Waiting && !f.stop->refusing() && f.stop->info().state == "watching" &&
                   f.stop->info().failed == "RunPod accepted terminate but the pod is still running",
               "10 minutes after the accept with the pod still here: it takes work again and says why");
        expect(f.stop->admit("submit"), "work is taken again");
    }
    {
        Fixture f;
        f.now += minutes(16);
        f.stop->step();
        f.now += minutes(11);
        f.stop->step(); // the accepted end did not take effect: back to watching, failed says why
        const std::string why = f.stop->info().failed;
        expect(!why.empty(), "an ignored end is reported");
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Accepted && f.stop->info().failed == why, "a later accept keeps that warning: the pod has shown it can ignore an end");
    }
    {
        Fixture f;
        f.api.statuses = {500, 429, 204};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Accepted && f.api.calls == 3 && f.sleeps == std::vector<long>({100, 200}), "5xx and 429 are retried with a growing wait until it works");
    }
    {
        Fixture f;
        f.api.statuses = {403, 204};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Accepted && f.api.bodies.size() == 2 && f.api.bodies[0] == "{\"action\":\"terminate\"}" && f.api.bodies[1] == "{\"action\":\"stop\"}",
               "terminate refused (403): it stops the pod instead");
    }
    {
        Fixture f;
        f.api.statuses = {401, 400};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::GaveUp && f.api.calls == 2, "terminate and stop both refused: it gives up");
        expect(!f.stop->refusing() && f.stop->info().state == "failed" && !f.stop->info().failed.empty(), "it takes work again and says in describe that the pod will not end itself");
        f.now += minutes(60);
        expect(f.stop->step() == IdleStop::Outcome::GaveUp && f.api.calls == 2, "and it never asks again");
    }
    {
        Fixture f;
        f.api.statuses = {403, 500, 204};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Accepted && f.api.bodies.back() == "{\"action\":\"stop\"}" && f.api.calls == 3, "after the switch a transient failure retries stop, not terminate");
    }
    {
        Fixture f;
        f.api.statuses = {409};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Failed && f.api.calls == 4 && f.sleeps.size() == 3, "when every attempt fails it stays up");
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 4, "and it waits another idle period before it tries again");
    }
    {
        Fixture f;
        f.api.statuses = {500};
        f.now += minutes(16);
        f.onSleep = [&f] { f.stop->admit("status"); }; // a request arrives while it waits
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 1 && !f.stop->refusing(), "a request between attempts stops the ending");
    }
    {
        Fixture f;
        f.api.statuses = {500};
        f.now += minutes(16);
        f.onSleep = [&f] { f.busy = true; }; // a job starts while it waits
        expect(f.stop->step() == IdleStop::Outcome::Waiting && f.api.calls == 1 && !f.stop->refusing(), "a job between attempts stops the ending");
    }
    {
        Fixture f;
        f.api.statuses = {302};
        f.now += minutes(16);
        expect(f.stop->step() == IdleStop::Outcome::Failed && f.api.calls == 4 && f.api.lastPath == "/v2/pods/podabc123/action", "a redirect is not followed and is a failure");
    }
    {
        // The request line takes no control character, and only GET or POST.
        HttpGetOptions options;
        options.scheme = "http";
        options.host = "127.0.0.1";
        options.port = 1;
        options.method = "POST";
        std::string why;
        bool stopped = false;
        const auto none = [](int, const HttpHeaders &) { return true; };
        const auto nobody = [](const char *, size_t) { return true; };
        options.target = "/a\r\nX-Evil: 1";
        expect(!HttpGet::run(options, none, nobody, why, stopped) && why.find("control") != std::string::npos, "a line break in the target is refused");
        options.target = "/ok";
        options.method = "POST\r\nX: y";
        expect(!HttpGet::run(options, none, nobody, why, stopped) && why.find("control") != std::string::npos, "a line break in the method is refused");
        options.method = "DELETE";
        expect(!HttpGet::run(options, none, nobody, why, stopped), "only GET and POST");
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
        bad.podId = "Pod_1";
        expect(!IdleStop::check(bad, true, why), "a pod id is 6 to 32 lower case letters and digits");
        bad.podId = "abc";
        expect(!IdleStop::check(bad, true, why), "a short pod id is refused");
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
