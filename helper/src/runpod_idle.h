#pragma once

// The helper's own idle stop on a RunPod pod (#735): `--idle-terminate-minutes N --runpod-key-file FILE --runpod-pod-id ID`.
// RunPod bills a pod until it is ended and has no idle stop of its own, and Fugue ends the pod only while a Fugue window is open
// (the RunPod provider). This closes the gap when no window is: after N minutes with nothing to do the helper asks RunPod to
// terminate the pod it runs in (REST v2, `POST https://api.runpod.io/v2/pods/<id>/action` {"action":"terminate"}, the pod's
// own scoped key as the bearer) and exits. Fugue then sees the pod gone (GET 404, or TERMINATED).
//
// Idle means: no job queued or running, no download running, and no request for N minutes that counts as activity: any keyed
// request except describe, models, fetch_status and shutdown (countsAsActivity). Those four are what Fugue polls while it is
// merely connected (the window's check, the picker), so they must not keep a paid pod alive for ever; submit, status, result,
// cancel, fetch and fetch_cancel are a person working. A job or download that runs resets the clock when it ends.
//
// The call goes only to api.runpod.io over https (certificate verified, http_get.h; no redirect is followed), never anywhere
// else: the one test option, --runpod-api-base, takes an http://127.0.0.1:PORT or localhost origin and nothing else. The key
// is read from its file at each attempt and never put in a log or the helper's environment.

#include <atomic>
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
};

class IdleStop {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Busy = std::function<bool()>;
    using Exit = std::function<void()>;
    using Sleep = std::function<void(std::chrono::milliseconds)>;
    enum class Outcome { Waiting, Terminated, Failed };

    IdleStop(IdleConfig config, Busy busy, Clock clock = [] { return std::chrono::steady_clock::now(); }, Exit exit = [] { std::fflush(stderr); std::_Exit(0); },
             Sleep sleep = [](std::chrono::milliseconds time) { std::this_thread::sleep_for(time); })
        : m_config(std::move(config)), m_busy(std::move(busy)), m_clock(std::move(clock)), m_exit(std::move(exit)), m_sleep(std::move(sleep)) {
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
            why = "--runpod-pod-id is not a RunPod pod id (letters, digits, - and _)";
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

    // An activity that counts (countsAsActivity): the idle clock starts again.
    void touch() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_last = m_clock();
    }

    // One look at the clock. When the pod has been idle long enough it is ended: the call is tried with a growing wait between
    // attempts, and the process exits on success (exit()). After the last failure the clock starts over, so it is tried again
    // after another idle period, not in a loop.
    Outcome step() {
        const auto now = m_clock();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_busy()) {
                m_last = now;
                return Outcome::Waiting;
            }
            if (now - m_last < std::chrono::minutes(m_config.idleMinutes))
                return Outcome::Waiting;
        }
        std::fprintf(stderr, "fugue-helper: idle for %d minutes: ending pod %s\n", m_config.idleMinutes, m_config.podId.c_str());
        for (size_t attempt = 0;; ++attempt) {
            std::string why;
            if (terminate(why)) {
                std::fprintf(stderr, "fugue-helper: pod %s ended (%s)\n", m_config.podId.c_str(), logSafe(why).c_str());
                m_exit();
                return Outcome::Terminated;
            }
            std::fprintf(stderr, "fugue-helper: could not end pod %s (attempt %zu): %s\n", m_config.podId.c_str(), attempt + 1, logSafe(why).c_str());
            if (attempt >= m_config.backoff.size())
                break;
            m_sleep(m_config.backoff[attempt]);
        }
        touch();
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

    // One call. `why` says what came back; true when the pod is gone (200, 202, 204, or 404: it is not there any more).
    bool terminate(std::string &why) const {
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
        options.body = "{\"action\":\"terminate\"}";
        options.headers = {{"Authorization", "Bearer " + token}, {"Content-Type", "application/json"}, {"Accept", "application/json"}, {"Accept-Encoding", "identity"}};
        options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(m_config.attemptSeconds);
        int status = 0;
        std::string body;
        std::string failed;
        bool stopped = false;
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
        return status == 200 || status == 202 || status == 204 || status == 404;
    }

private:
    static bool validPodId(const std::string &id) {
        if (id.empty() || id.size() > 64)
            return false;
        for (const char c : id)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'))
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
    Exit m_exit;
    Sleep m_sleep;
    std::mutex m_mutex;
    std::chrono::steady_clock::time_point m_last;
};

} // namespace fugue_helper
