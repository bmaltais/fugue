#pragma once

// The helper's own idle stop on a RunPod pod (#735): `--idle-terminate-minutes N --runpod-key-file FILE --runpod-pod-id ID`.
// RunPod bills a pod until it is ended and has no idle stop of its own, and Fugue ends the pod only while a Fugue window is open
// (the RunPod provider). This closes the gap when no window is: after N minutes with nothing to do the helper asks RunPod to
// end the pod it runs in (REST v2, `POST https://api.runpod.io/v2/pods/<id>/action` {"action":"terminate"}, then "stop" when the
// pod's own scoped key may not terminate; see IdleStop). Fugue then sees the pod gone (GET 404, TERMINATED) or stopped (EXITED, which it ends).
//
// Idle means: no job queued or running, no download running, and no request for N minutes that counts as activity: any keyed
// request except describe, models, fetch_status and shutdown (countsAsActivity). Those four are what Fugue polls while it is
// merely connected (the window's check, the picker), so they must not keep a paid pod alive for ever; submit, status, result,
// cancel, fetch, fetch_cancel and the upload operations (upload_begin, upload_chunk, ...: each chunk restarts the clock, so a long upload
// never ends the pod under it) are a person working. A job or download that runs resets the clock when it ends.
//
// The call goes only to api.runpod.io over https (certificate verified, http_get.h; no redirect is followed), never anywhere
// else: the one test option, --runpod-api-base, takes an http://127.0.0.1:PORT or localhost origin and nothing else. The key
// is read from its file at each attempt and never put in a log or the helper's environment.

#include <atomic>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "http_get.h"

namespace fugue_helper {

inline bool countsAsActivity(const std::string &op) { return op != "describe" && op != "models" && op != "fetch_status" && op != "shutdown"; }

// A line of a log from text a server sent: printable ASCII only, cut short.
inline std::string logSafe(const std::string &text, size_t most = 200) {
    std::string out;
    for (const char c : text) {
        if (out.size() >= most) {
            out += "...";
            break;
        }
        out += c >= 0x20 && c < 0x7f ? c : '?';
    }
    return out;
}

struct IdleConfig {
    int idleMinutes = 0;
    std::string keyFile;
    std::string podId;
    std::string apiBase = "https://api.runpod.io"; // a test: "http://127.0.0.1:PORT"
    std::chrono::seconds poll{10};                  // how often idleness is looked at
    std::vector<std::chrono::milliseconds> backoff{std::chrono::seconds(2), std::chrono::seconds(5), std::chrono::seconds(15), std::chrono::seconds(30), std::chrono::seconds(60)};
    int attemptSeconds = 30;                        // one call's whole time
    std::chrono::minutes endingTimeout{10};         // an accepted end that leaves the pod still running this long failed
};

// What the idle stop is doing, for `describe` (Fugue warns when `failed` is not empty).
struct IdleInfo {
    int minutes = 0;
    std::string state; // "watching", "ending" (asked, not over) or "failed"
    std::string failed; // why the pod will not end itself
};

// Ending the pod is asked of RunPod in this order, and what the answers mean:
//   terminate: 2xx the pod is going: the helper stops taking new work (503 for submit and fetch), keeps answering status and result,
//   and waits to be killed with its container (it does not exit: it may still be handing a result over). 401, 403 or 400: the pod's
//   key may not terminate (that is not documented for it), so `stop` is tried, which the docs show a pod doing to itself and which
//   ends the GPU billing (Fugue's provider ends a stopped pod, RunPod::refresh). Anything else (5xx, 429, 409, 404, no answer) is tried
//   again with a growing wait. After two failed batches (or a 404 at once: the pod id is not RunPod's) `describe` says so (failed), though it
//   keeps trying after each further idle period. An accepted end that leaves the pod still answering after endingTimeout (10 minutes) is a
//   failure too: the helper takes work again and says "RunPod accepted <action> but the pod is still running". When both are refused with 400, 401 or 403 it gives up for good, says so loudly in the log and in
//   `describe`, and takes work again: the pod will NOT end itself.
class IdleStop {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Busy = std::function<bool()>;
    using Sleep = std::function<void(std::chrono::milliseconds)>;
    enum class Outcome { Waiting, Accepted, Failed, GaveUp };

    IdleStop(IdleConfig config, Busy busy, Clock clock = [] { return std::chrono::steady_clock::now(); },
             Sleep sleep = [](std::chrono::milliseconds time) { std::this_thread::sleep_for(time); })
        : m_config(std::move(config)), m_busy(std::move(busy)), m_clock(std::move(clock)), m_sleep(std::move(sleep)) {
        m_last = m_clock();
    }

    // The settings are acceptable: why not, when they are not. Run before anything starts.
    static bool check(const IdleConfig &config, bool tlsBuilt, std::string &why) {
        std::string scheme, host;
        int port = 0;
        if (config.idleMinutes <= 0 || config.keyFile.empty() || config.podId.empty()) {
            why = "--idle-terminate-minutes needs a positive number of minutes, --runpod-key-file and --runpod-pod-id";
            return false;
        }
        if (!validPodId(config.podId)) {
            why = "--runpod-pod-id is not a RunPod pod id (6 to 32 lower case letters and digits)";
            return false;
        }
        if (!parseBase(config.apiBase, scheme, host, port)) {
            why = "--runpod-api-base must be http://127.0.0.1:PORT (a test option); the real API is https://api.runpod.io";
            return false;
        }
        if (scheme == "https" && !tlsBuilt) {
            why = "this build has no TLS, so it cannot call api.runpod.io";
            return false;
        }
        if (key(config.keyFile).empty()) {
            why = "--runpod-key-file is empty or cannot be read";
            return false;
        }
        return true;
    }

    // A request, at its start (before its body is read), under one lock: false when new work (submit, fetch, upload_begin) must be refused (503) because
    // the pod is being ended, from the first attempt on; otherwise a request that counts as activity (countsAsActivity) starts the idle
    // clock again, unless the pod is already being ended: nothing starts it again then.
    bool admit(const std::string &op) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if ((m_state == State::Asking || m_state == State::Ending) && (op == "submit" || op == "fetch" || op == "upload_begin"))
            return false;
        if ((m_state == State::Watching || m_state == State::Asking) && !op.empty() && countsAsActivity(op)) {
            m_last = m_clock();
            ++m_touches;
        }
        return true;
    }

    // Whether the pod is being ended (new work is refused).
    bool refusing() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_state == State::Asking || m_state == State::Ending;
    }

    IdleInfo info() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return {m_config.idleMinutes, m_state == State::GaveUp ? "failed" : m_state == State::Ending || m_state == State::Asking ? "ending" : "watching", m_failed};
    }

    // One look at the clock. Idle long enough: the flag that refuses new work is set, then the pod is asked to end (see the top). Before
    // each attempt a job or a request that has come meanwhile stops it (the flag is cleared and the pod goes on).
    Outcome step() {
        uint64_t started = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto now = m_clock();
            if (m_state == State::Ending && now - m_endingSince >= m_config.endingTimeout) { // asked and answered 2xx, yet still here
                m_state = State::Watching;
                m_endIgnored = true; // a later accept does not clear this: the pod has shown it can ignore an accepted end
                m_failed = std::string("RunPod accepted ") + m_acceptedAction + " but the pod is still running";
                std::fprintf(stderr, "fugue-helper: %s; taking work again\n", m_failed.c_str());
                m_last = now;
                return Outcome::Waiting;
            }
            if (m_state == State::Ending || m_state == State::GaveUp)
                return m_state == State::GaveUp ? Outcome::GaveUp : Outcome::Accepted;
            if (m_busy()) {
                m_last = now;
                return Outcome::Waiting;
            }
            if (now - m_last < std::chrono::minutes(m_config.idleMinutes))
                return Outcome::Waiting;
            m_state = State::Asking; // before the first attempt: no job gets in between
            started = m_touches;
        }
        std::fprintf(stderr, "fugue-helper: idle for %d minutes: ending pod %s\n", m_config.idleMinutes, m_config.podId.c_str());
        const char *action = "terminate";
        std::string lastWhy;
        bool switched = false;
        for (size_t attempt = 0;; ++attempt) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_busy() || m_touches != started) { // work came while it waited: the pod stays
                    m_state = State::Watching;
                    return Outcome::Waiting;
                }
            }
            int status = 0;
            std::string why;
            const bool sent = call(action, status, why);
            lastWhy = why;
            if (sent && status >= 200 && status < 300) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_state = State::Ending;
                m_endingSince = m_clock();
                m_acceptedAction = action;
                if (!m_endIgnored)
                    m_failed.clear();
                m_failedBatches = 0;
                std::fprintf(stderr, "fugue-helper: RunPod accepted \"%s\" for pod %s (%s); no new work is taken, the pod ends soon\n", action, m_config.podId.c_str(), logSafe(why).c_str());
                return Outcome::Accepted;
            }
            std::fprintf(stderr, "fugue-helper: \"%s\" for pod %s failed (attempt %zu): %s\n", action, m_config.podId.c_str(), attempt + 1, logSafe(why).c_str());
            if (sent && status == 404) { // the pod id is not one RunPod knows: retrying will not change that
                std::lock_guard<std::mutex> lock(m_mutex);
                m_failed = "RunPod does not know pod " + m_config.podId + " (404): the pod will not end itself";
            }
            if (sent && (status == 400 || status == 401 || status == 403)) {
                if (!switched) { // the pod's key may not be allowed to terminate; stopping itself is what the docs show
                    switched = true;
                    action = "stop";
                    continue;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                m_state = State::GaveUp;
                m_failed = "RunPod refused to end the pod (" + why + ")";
                std::fprintf(stderr, "fugue-helper: THE POD WILL NOT END ITSELF: RunPod refused terminate and stop (%s). It bills until it is ended from outside.\n", logSafe(why).c_str());
                return Outcome::GaveUp;
            }
            if (attempt >= m_config.backoff.size())
                break;
            m_sleep(m_config.backoff[attempt]);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::Watching;
        if (++m_failedBatches >= 2 && m_failed.empty())
            m_failed = "RunPod did not accept ending the pod after " + std::to_string(m_failedBatches) + " tries (" + logSafe(lastWhy) + ")";
        m_last = m_clock(); // tried again after another idle period, not in a loop
        return Outcome::Failed;
    }

    void start() {
        std::thread([this] {
            for (;;) {
                m_sleep(std::chrono::duration_cast<std::chrono::milliseconds>(m_config.poll));
                step();
            }
        }).detach();
    }

    // One call. `status` is the HTTP status when RunPod answered (true); false with `why` when nothing did.
    bool call(const std::string &action, int &status, std::string &why) const {
        const std::string token = key(m_config.keyFile);
        if (token.empty()) {
            why = "the key file is empty or cannot be read";
            return false;
        }
        HttpGetOptions options;
        int port = 0;
        if (!parseBase(m_config.apiBase, options.scheme, options.host, port)) {
            why = "the API address is not allowed";
            return false;
        }
        options.port = port;
        options.method = "POST";
        options.target = "/v2/pods/" + m_config.podId + "/action";
        options.body = "{\"action\":\"" + action + "\"}";
        options.headers = {{"Authorization", "Bearer " + token}, {"Content-Type", "application/json"}, {"Accept", "application/json"}, {"Accept-Encoding", "identity"}};
        options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(m_config.attemptSeconds);
        std::string body;
        std::string failed;
        bool stopped = false;
        status = 0;
        const bool read = HttpGet::run(
            options, [&status](int code, const HttpHeaders &) { status = code; return true; },
            [&body](const char *data, size_t size) {
                if (body.size() < 512)
                    body.append(data, std::min<size_t>(size, 512 - body.size()));
                return true;
            },
            failed, stopped);
        if (!read) {
            why = failed;
            return false;
        }
        why = "HTTP " + std::to_string(status) + (status >= 300 ? ": " + body : std::string());
        return true;
    }

private:
    // RunPod's ids are lower case letters and digits (6 to 32).
    static bool validPodId(const std::string &id) {
        if (id.size() < 6 || id.size() > 32)
            return false;
        for (const char c : id)
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
                return false;
        return true;
    }

    // "https://api.runpod.io" (the only real one), or "http://127.0.0.1:PORT" / "http://localhost:PORT" (tests).
    static bool parseBase(const std::string &base, std::string &scheme, std::string &host, int &port) {
        if (base == "https://api.runpod.io") {
            scheme = "https";
            host = "api.runpod.io";
            port = 443;
            return true;
        }
        for (const char *prefix : {"http://127.0.0.1:", "http://localhost:"}) {
            const std::string head = prefix;
            if (base.compare(0, head.size(), head) != 0)
                continue;
            const std::string digits = base.substr(head.size());
            if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos)
                return false;
            port = std::atoi(digits.c_str());
            if (port <= 0 || port > 65535)
                return false;
            scheme = "http";
            host = head.substr(7, head.size() - 8);
            return true;
        }
        return false;
    }

    static std::string key(const std::string &path) {
        std::ifstream in(path);
        std::string line;
        if (!in || !std::getline(in, line))
            return {};
        const size_t first = line.find_first_not_of(" \t\r");
        const size_t last = line.find_last_not_of(" \t\r");
        return first == std::string::npos ? std::string() : line.substr(first, last - first + 1);
    }

    IdleConfig m_config;
    Busy m_busy;
    Clock m_clock;
    Sleep m_sleep;
    enum class State { Watching, Asking, Ending, GaveUp };
    mutable std::mutex m_mutex;
    State m_state = State::Watching;
    std::string m_failed;
    bool m_endIgnored = false; // an accepted end once did not take effect: m_failed stays set across later accepts
    uint64_t m_touches = 0;
    uint64_t m_failedBatches = 0;
    std::string m_acceptedAction;
    std::chrono::steady_clock::time_point m_endingSince;
    std::chrono::steady_clock::time_point m_last;
};

} // namespace fugue_helper
