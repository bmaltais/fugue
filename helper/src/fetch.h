#pragma once

// `POST /fugue/v1/fetch` of fugue-helper --serve-http (spec 8.7, #735 step 2): the helper downloads a model it was named by
// source into its --cache folder, so a paired host that lacks a model gets it from the datacenter instead of through the
// person's own line.
//
// The helper is a server a client talks to, so the client does not choose where it goes:
// - Only https. A source is one of an allow-list: `https://huggingface.co/<owner>/<repo>/resolve/<40 hex>/<path>` (a commit,
//   never a moving branch), or a host of --fetch-hosts. A redirect goes only to those hosts and Hugging Face's own CDN hosts,
//   never to http (the --fetch-test-base option of the tests allows one loopback origin and nothing else).
// - The name is a relative path under the cache, never "..", never a link out of it; the declared size is the file's size and
//   the declared sha256 its content: bytes are hashed as they arrive and the file is renamed into place only when both match.
// - It never sends the helper's key anywhere, and sends no credential of its own (a gated Hugging Face model is not reachable).
// - One download runs at a time, a few wait; a `.part` is resumed with a Range request; the cache has an optional size quota,
//   and the files fetched longest ago (not while a job runs) go first to make room.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "httplib.h"
#include "json.hpp"
#include "sha256.h"

namespace fugue_helper {

namespace fs = std::filesystem;
using nlohmann::json;

// The parts of an https URL the allow-list looks at.
struct SourceUrl {
    std::string scheme, host, path; // path from the first "/", without query
    int port = 0;                   // 0: the scheme's own
};

inline std::string lowerCase(std::string text) {
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// scheme://host[:port]/path, no user info, no query or fragment (a source needs none); false for anything else.
inline bool parseSourceUrl(const std::string &text, SourceUrl &out) {
    const size_t schemeEnd = text.find("://");
    if (schemeEnd == std::string::npos || text.find_first_of(" \t\r\n\\?#") != std::string::npos)
        return false;
    out.scheme = lowerCase(text.substr(0, schemeEnd));
    const size_t pathStart = text.find('/', schemeEnd + 3);
    if (pathStart == std::string::npos)
        return false;
    std::string authority = text.substr(schemeEnd + 3, pathStart - schemeEnd - 3);
    out.path = text.substr(pathStart);
    if (authority.empty() || authority.find('@') != std::string::npos || authority.front() == '[')
        return false;
    out.port = 0;
    if (const size_t colon = authority.find(':'); colon != std::string::npos) {
        const std::string digits = authority.substr(colon + 1);
        if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos)
            return false;
        out.port = std::stoi(digits);
        authority.erase(colon);
    }
    out.host = lowerCase(authority);
    const std::string lower = lowerCase(out.path);
    // An encoded slash, dot or backslash could hide a "..": none is accepted in a source.
    for (const char *bad : {"%2f", "%2e", "%5c", "%00"})
        if (lower.find(bad) != std::string::npos)
            return false;
    size_t start = 1;
    while (start <= out.path.size()) {
        const size_t end = out.path.find('/', start);
        const std::string segment = out.path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (segment == "..")
            return false;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return !out.host.empty();
}

struct FetchConfig {
    fs::path cache;                          // empty: fetching is off
    uint64_t maxBytes = 0;                   // quota of the cache's files; 0: none (the disk's free space is the limit)
    std::vector<std::string> extraHosts;     // --fetch-hosts: sources and redirects may go to these too
    std::string testBase;                    // --fetch-test-base: "http://127.0.0.1:PORT", the one plain-http origin (tests)
    int connectSeconds = 15;
    int readSeconds = 60;
    int retries = 3;                         // a break is resumed this many times
    int retryDelayMs = 2000;
    size_t queueMost = 8;
};

class Fetcher {
public:
    using Learned = std::function<void(const std::string &path, const std::string &sha)>;
    using HaveHash = std::function<bool(const std::string &sha)>;
    using Busy = std::function<bool()>;

    // `have`: a file of this content is under one of the helper's roots already. `learned`: a file was put in place. `busy`: a job
    // is running or queued (its files are in use: nothing is evicted then).
    Fetcher(FetchConfig config, HaveHash have = {}, Learned learned = {}, Busy busy = {})
        : m_config(std::move(config)), m_have(std::move(have)), m_learned(std::move(learned)), m_busy(std::move(busy)) {
        if (!m_config.cache.empty()) {
            std::error_code ec;
            m_config.cache = fs::absolute(m_config.cache).lexically_normal();
            fs::create_directories(m_config.cache, ec);
            m_canonCache = fs::weakly_canonical(m_config.cache, ec);
        }
    }

    ~Fetcher() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        if (m_worker.joinable())
            m_worker.join();
    }

    static constexpr bool tlsBuilt() {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        return true;
#else
        return false;
#endif
    }

    bool enabled() const { return !m_config.cache.empty() && (tlsBuilt() || !m_config.testBase.empty()); }
    const fs::path &cache() const { return m_config.cache; }

    // What `models` and `fetch_status` tell the client about the cache.
    json info() const {
        json out{{"enabled", enabled()}};
        if (!enabled())
            return out;
        out["tls"] = tlsBuilt();
        out["free_bytes"] = freeBytes();
        out["used_bytes"] = usedBytes();
        out["quota_bytes"] = m_config.maxBytes ? json(m_config.maxBytes) : json();
        out["hosts"] = allowedHosts();
        return out;
    }

    // Queues a download. Answers {"name","state"}: "done" at once when the file is in place, else "queued"; or an error.
    json submit(const json &body) {
        if (!enabled())
            return error("fetch_disabled", m_config.cache.empty() ? "this helper has no --cache folder, so it fetches nothing"
                                                                   : "this helper was built without TLS, so it fetches nothing");
        if (!body.contains("name") || !body["name"].is_string() || !body.contains("source") || !body["source"].is_string() ||
            !body.contains("size") || !body["size"].is_number_unsigned() || !body.contains("sha256") || !body["sha256"].is_string())
            return error("input_invalid", "fetch needs a name, a source, a size and a sha256");
        const std::string name = body["name"].get<std::string>();
        const std::string source = body["source"].get<std::string>();
        const uint64_t size = body["size"].get<uint64_t>();
        std::string sha = lowerCase(body["sha256"].get<std::string>());
        if (sha.compare(0, 7, "sha256:") == 0)
            sha.erase(0, 7);
        if (sha.size() != 64 || sha.find_first_not_of("0123456789abcdef") != std::string::npos)
            return error("input_invalid", "the sha256 is not 64 hex digits");
        if (const std::string why = checkName(name); !why.empty())
            return error("input_invalid", why);
        if (size == 0)
            return error("input_invalid", "the size must be the file's size in bytes");
        if (const std::string why = checkSource(source); !why.empty())
            return error("fetch_refused", why);
        if (m_config.maxBytes && size > m_config.maxBytes)
            return error("fetch_quota", "the file is " + std::to_string(size) + " bytes and the cache's quota is " + std::to_string(m_config.maxBytes));

        std::lock_guard<std::mutex> lock(m_mutex);
        const auto known = m_fetches.find(name);
        if (known != m_fetches.end() && (known->second->state == "queued" || known->second->state == "running"))
            return known->second->toJson(); // joins the one in flight
        if (m_have && m_have(sha)) {
            Fetch done;
            done.name = name;
            done.state = "done";
            done.size = done.received = size;
            m_fetches[name] = std::make_shared<Fetch>(done);
            return m_fetches[name]->toJson();
        }
        size_t waiting = 0;
        for (const auto &[key, each] : m_fetches)
            waiting += each->state == "queued" || each->state == "running" ? 1 : 0;
        if (waiting >= m_config.queueMost)
            return error("fetch_busy", "the helper has " + std::to_string(waiting) + " downloads waiting; try again later");
        auto fetch = std::make_shared<Fetch>();
        fetch->name = name;
        fetch->source = source;
        fetch->sha = sha;
        fetch->size = size;
        fetch->path = m_config.cache / name;
        m_fetches[name] = fetch;
        m_queue.push_back(fetch);
        trim();
        if (!m_worker.joinable())
            m_worker = std::thread([this] { run(); });
        m_wake.notify_one();
        return fetch->toJson();
    }

    // One download by "name", or (no name) the cache and every download this run knows.
    json status(const json &body) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (body.contains("name") && body["name"].is_string()) {
            const auto found = m_fetches.find(body["name"].get<std::string>());
            if (found == m_fetches.end())
                return error("input_invalid", "no download of that name");
            return found->second->toJson();
        }
        json list = json::array();
        for (const auto &[key, each] : m_fetches)
            list.push_back(each->toJson());
        return {{"cache", info()}, {"fetches", list}};
    }

    // Stops a queued or running download; its `.part` is kept for a later resume.
    json cancel(const json &body) {
        if (!body.contains("name") || !body["name"].is_string())
            return error("input_invalid", "cancel needs a name");
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_fetches.find(body["name"].get<std::string>());
        if (found == m_fetches.end())
            return error("input_invalid", "no download of that name");
        Fetch &fetch = *found->second;
        if (fetch.state == "queued") {
            fetch.state = "cancelled";
            m_queue.erase(std::remove(m_queue.begin(), m_queue.end(), found->second), m_queue.end());
        } else if (fetch.state == "running") {
            fetch.cancel = true;
        }
        return fetch.toJson();
    }

    // Marks a cache file as used now (atime only: the mtime is what a remembered hash is keyed on), so it is the last to be evicted.
    void touch(const std::string &path) const {
        std::error_code ec;
        if (m_config.cache.empty() || !fs::is_regular_file(path, ec))
            return;
        struct timespec times[2] = {{0, UTIME_NOW}, {0, UTIME_OMIT}};
        ::utimensat(AT_FDCWD, path.c_str(), times, 0);
    }

    // The sources a client may name, for the client to show ("huggingface.co" and the --fetch-hosts).
    json allowedHosts() const {
        json hosts = json::array({"huggingface.co"});
        for (const std::string &host : m_config.extraHosts)
            hosts.push_back(host);
        return hosts;
    }

    // ---- the checks, public for the tests ----

    // "" when `name` is a relative path of a model file under the cache, else why not. A link under the cache that leads out of it is out.
    std::string checkName(const std::string &name) const {
        if (name.empty() || name.size() > 400 || name.front() == '/' || name.find('\\') != std::string::npos || name.find('\0') != std::string::npos)
            return "the name \"" + name + "\" is not a relative path";
        const fs::path path(name);
        size_t parts = 0;
        for (const fs::path &part : path) {
            const std::string text = part.string();
            if (text.empty() || text == "." || text == ".." || text.front() == '.')
                return "the name \"" + name + "\" has an empty, hidden or \"..\" part";
            ++parts;
        }
        if (parts < 2)
            return "the name \"" + name + "\" must name the model's folder first (\"diffusion_models/file.gguf\")";
        static const char *const known[] = {".safetensors", ".gguf", ".ckpt", ".pt", ".pt2", ".pth", ".bin", ".sft", ".pkl", ".json"};
        const std::string ext = lowerCase(path.extension().string());
        if (std::find_if(std::begin(known), std::end(known), [&ext](const char *each) { return ext == each; }) == std::end(known))
            return "the name \"" + name + "\" is not a model file";
        if (!m_config.cache.empty()) {
            std::error_code ec;
            const fs::path canonical = fs::weakly_canonical(m_config.cache / path, ec);
            const fs::path rel = canonical.lexically_relative(m_canonCache);
            if (ec || rel.empty() || *rel.begin() == ".." || rel == ".")
                return "the name \"" + name + "\" leaves the cache folder";
        }
        return {};
    }

    // "" when the source may be fetched from, else why not.
    std::string checkSource(const std::string &source) const {
        SourceUrl url;
        if (!parseSourceUrl(source, url))
            return "the source is not a plain https address";
        if (!m_config.testBase.empty()) {
            if (const std::string why = checkTestOrigin(url); !why.empty())
                return why;
            return source.compare(0, m_config.testBase.size(), m_config.testBase) == 0 ? std::string() : "the source is not the test server's";
        }
        if (url.scheme != "https")
            return "only https sources are fetched, not " + url.scheme;
        if (url.port != 0 && url.port != 443)
            return "the source names a port; only the standard https port is used";
        if (url.host == "huggingface.co")
            return hubPathOk(url.path) ? std::string() : "a huggingface.co source must be /<owner>/<repo>/resolve/<40-hex commit>/<file>";
        if (isExtraHost(url.host))
            return {};
        return "the host " + url.host + " is not allowed (huggingface.co" + extraList() + ")";
    }

    // "" when a redirect may go to `url` (the Location, made absolute), else why not.
    std::string checkRedirect(const SourceUrl &url) const {
        if (!m_config.testBase.empty())
            return checkTestOrigin(url);
        if (url.scheme != "https")
            return "a redirect to " + url.scheme + " is refused";
        if (url.port != 0 && url.port != 443)
            return "a redirect to a port is refused";
        if (isHubHost(url.host) || isExtraHost(url.host))
            return {};
        return "a redirect to " + url.host + " is refused";
    }

    static bool hubPathOk(const std::string &path) {
        std::vector<std::string> parts;
        size_t start = 1;
        while (start <= path.size()) {
            const size_t end = path.find('/', start);
            parts.push_back(path.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
        if (parts.size() < 5 || parts[2] != "resolve" || parts[0].empty() || parts[1].empty())
            return false;
        const std::string &commit = parts[3];
        if (commit.size() != 40 || commit.find_first_not_of("0123456789abcdef") != std::string::npos)
            return false;
        return std::none_of(parts.begin() + 4, parts.end(), [](const std::string &part) { return part.empty(); });
    }

    // Hugging Face's own hosts: the site and the CDNs its downloads are redirected to (checked against the live site, 2026-11).
    static bool isHubHost(const std::string &host) {
        static const char *const exact[] = {"huggingface.co", "cdn-lfs.huggingface.co", "cdn-lfs.hf.co", "cdn-lfs-us-1.hf.co", "cdn-lfs-eu-1.hf.co",
                                            "cas-bridge.xethub.hf.co", "transfer.xethub.hf.co"};
        if (std::find_if(std::begin(exact), std::end(exact), [&host](const char *each) { return host == each; }) != std::end(exact))
            return true;
        const std::string tail = ".cdn.hf.co"; // us.aws.cdn.hf.co, eu.aws.cdn.hf.co
        return host.size() > tail.size() && host.compare(host.size() - tail.size(), tail.size(), tail) == 0 &&
               host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == std::string::npos;
    }

private:
    struct Fetch {
        std::string name, source, sha, state = "queued", error, errorCode, phase;
        uint64_t size = 0;
        std::atomic<uint64_t> received{0};
        fs::path path;
        bool cancel = false;
        Fetch() = default;
        Fetch(const Fetch &other)
            : name(other.name), source(other.source), sha(other.sha), state(other.state), error(other.error), errorCode(other.errorCode), phase(other.phase),
              size(other.size), received(other.received.load()), path(other.path), cancel(other.cancel) {}
        json toJson() const {
            json out{{"name", name}, {"state", state}, {"received", received.load()}, {"size", size}};
            if (!phase.empty() && state == "running")
                out["phase"] = phase;
            if (state == "failed")
                out["error"] = {{"code", errorCode}, {"message", error}};
            return out;
        }
    };

    static json error(const std::string &code, const std::string &message) { return {{"error", {{"code", code}, {"message", message}}}}; }

    bool isExtraHost(const std::string &host) const {
        return std::find(m_config.extraHosts.begin(), m_config.extraHosts.end(), host) != m_config.extraHosts.end();
    }
    std::string extraList() const {
        std::string text;
        for (const std::string &host : m_config.extraHosts)
            text += ", " + host;
        return text;
    }
    std::string checkTestOrigin(const SourceUrl &url) const {
        SourceUrl base;
        if (!parseSourceUrl(m_config.testBase + "/", base))
            return "the test base is not a URL";
        return url.scheme == base.scheme && url.host == base.host && url.port == base.port && (url.host == "127.0.0.1" || url.host == "localhost")
                   ? std::string()
                   : "only the test server is allowed";
    }

    // Under m_mutex: only the newest 32 finished downloads are remembered.
    void trim() {
        std::vector<std::string> finished;
        for (const auto &[key, each] : m_fetches)
            if (each->state != "queued" && each->state != "running")
                finished.push_back(key);
        for (size_t i = 0; i + 32 < finished.size(); ++i)
            m_fetches.erase(finished[i]);
    }

    uint64_t freeBytes() const {
        struct statvfs st {};
        uint64_t disk = ::statvfs(m_config.cache.c_str(), &st) == 0 ? static_cast<uint64_t>(st.f_bavail) * st.f_frsize : 0;
        if (!m_config.maxBytes)
            return disk;
        const uint64_t used = usedBytes();
        return std::min(disk, m_config.maxBytes > used ? m_config.maxBytes - used : 0);
    }

    // The bytes of the cache's files, `.part` included.
    uint64_t usedBytes() const {
        uint64_t total = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(m_config.cache, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2) && !it->is_symlink(e2))
                total += it->file_size(e2);
        }
        return total;
    }

    // Makes `need` more bytes fit the quota and the disk by removing the least recently used cache files, unless a job runs. False if it cannot.
    bool makeRoom(uint64_t need, const fs::path &keep) {
        if (freeBytes() >= need)
            return true;
        if (m_busy && m_busy())
            return false;
        struct Candidate {
            fs::path path;
            int64_t atime;
            uint64_t size;
        };
        std::vector<Candidate> candidates;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(m_config.cache, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2) || it->is_symlink(e2) || it->path() == keep || it->path().extension() == ".part")
                continue;
            struct stat st {};
            if (::stat(it->path().c_str(), &st) != 0)
                continue;
            candidates.push_back({it->path(), static_cast<int64_t>(st.st_atim.tv_sec) * 1000000000 + st.st_atim.tv_nsec, static_cast<uint64_t>(st.st_size)});
        }
        std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) { return a.atime < b.atime; });
        for (const Candidate &each : candidates) {
            if (freeBytes() >= need)
                break;
            std::fprintf(stderr, "fugue-helper: cache: removing %s to make room\n", each.path.c_str());
            fs::remove(each.path, ec);
        }
        return freeBytes() >= need;
    }

    void run() {
        for (;;) {
            std::shared_ptr<Fetch> fetch;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_stop || !m_queue.empty(); });
                if (m_stop)
                    return;
                fetch = m_queue.front();
                m_queue.pop_front();
                fetch->state = "running";
            }
            std::string code, message;
            bool ok = false;
            try {
                ok = download(*fetch, code, message);
            } catch (const std::exception &e) {
                code = "fetch_failed";
                message = e.what();
            }
            std::lock_guard<std::mutex> lock(m_mutex);
            fetch->phase.clear();
            if (ok) {
                fetch->state = "done";
            } else if (code == "cancelled") {
                fetch->state = "cancelled";
            } else {
                fetch->state = "failed";
                fetch->errorCode = code;
                fetch->error = message;
                std::fprintf(stderr, "fugue-helper: fetch %s failed: %s\n", fetch->name.c_str(), message.c_str());
            }
        }
    }

    bool stopped(const Fetch &fetch) {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_stop || fetch.cancel;
    }

    void phase(Fetch &fetch, const char *text) {
        std::lock_guard<std::mutex> lock(m_mutex);
        fetch.phase = text;
    }

    // The sha256 of the first `limit` bytes of a file into `hash`; false if it cannot be read or `stop` says so.
    bool hashInto(const fs::path &path, uint64_t limit, Sha256 &hash, Fetch &fetch) {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return false;
        std::vector<unsigned char> chunk(4u * 1024 * 1024);
        uint64_t left = limit;
        while (left > 0 && in) {
            in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(std::min<uint64_t>(left, chunk.size())));
            const auto got = static_cast<size_t>(in.gcount());
            if (got == 0)
                break;
            hash.update(chunk.data(), got);
            left -= got;
            if (stopped(fetch))
                return false;
        }
        return left == 0;
    }

    bool download(Fetch &fetch, std::string &code, std::string &message) {
        const auto failWith = [&](const std::string &c, const std::string &m) {
            code = c;
            message = m;
            return false;
        };
        std::error_code ec;
        const fs::path target = fetch.path;
        const fs::path part = fs::path(target.string() + ".part");
        fs::create_directories(target.parent_path(), ec);
        if (const std::string why = checkName(fetch.name); !why.empty())
            return failWith("input_invalid", why);

        // A file by that name already: the right one is done, another is never overwritten.
        if (fs::is_regular_file(target, ec)) {
            if (fs::file_size(target, ec) == fetch.size) {
                phase(fetch, "verifying");
                Sha256 hash;
                if (!hashInto(target, fetch.size, hash, fetch))
                    return failWith("cancelled", "stopped");
                if (hash.hex() == fetch.sha) {
                    fetch.received = fetch.size;
                    if (m_learned)
                        m_learned(target.string(), fetch.sha);
                    return true;
                }
            }
            return failWith("fetch_exists", "another file is at " + fetch.name + " already; it is not replaced");
        }

        uint64_t have = fs::is_regular_file(part, ec) && !fs::is_symlink(part, ec) ? fs::file_size(part, ec) : 0;
        if (have > fetch.size) {
            fs::remove(part, ec);
            have = 0;
        }
        if (!makeRoom(fetch.size - have, target))
            return failWith("fetch_quota", "there is no room for " + std::to_string(fetch.size) + " bytes in the cache (" + std::to_string(freeBytes()) + " free)" +
                                               (m_busy && m_busy() ? ", and a job is running so no cached file is removed" : ""));

        Sha256 hash;
        if (have > 0) {
            phase(fetch, "verifying");
            if (!hashInto(part, have, hash, fetch)) {
                if (stopped(fetch))
                    return failWith("cancelled", "stopped");
                fs::remove(part, ec);
                hash = Sha256();
                have = 0;
            }
        }
        phase(fetch, "downloading");
        fetch.received = have;

        int attempts = 0;
        for (;;) {
            std::string why;
            const int result = transfer(fetch, part, have, hash, why);
            if (result == kDone)
                break;
            if (result == kCancelled)
                return failWith("cancelled", "stopped");
            if (result == kFatal)
                return failWith(why.compare(0, 4, "size") == 0 ? "fetch_size_mismatch" : "fetch_failed", why);
            if (result == kRestart) { // the server does not do ranges: from the start
                fs::remove(part, ec);
                hash = Sha256();
                have = 0;
                fetch.received = 0;
            }
            if (++attempts > m_config.retries)
                return failWith("fetch_failed", why.empty() ? "the connection broke" : why);
            std::this_thread::sleep_for(std::chrono::milliseconds(m_config.retryDelayMs));
        }

        phase(fetch, "verifying");
        if (hash.hex() != fetch.sha) {
            fs::remove(part, ec);
            return failWith("fetch_hash_mismatch", "the downloaded file's sha256 is " + hash.hex() + ", not the " + fetch.sha + " asked for; it was discarded");
        }
        if (fs::exists(target, ec))
            return failWith("fetch_exists", "another file is at " + fetch.name + " already; it is not replaced");
        fs::rename(part, target, ec);
        if (ec)
            return failWith("fetch_failed", "cannot move the file into place: " + ec.message());
        if (m_learned)
            m_learned(target.string(), fetch.sha);
        return true;
    }

    enum Outcome { kDone, kRetry, kRestart, kFatal, kCancelled };

    // One pass of the transfer: from `have` bytes to the whole file, through the redirects. `have` and `hash` follow the part.
    int transfer(Fetch &fetch, const fs::path &part, uint64_t &have, Sha256 &hash, std::string &why) {
        std::string current = fetch.source;
        for (int hop = 0; hop <= 5; ++hop) {
            SourceUrl url;
            if (!parseSourceUrl(current, url)) {
                why = "a redirect named an address that cannot be used";
                return kFatal;
            }
            if (hop > 0) {
                if (const std::string refused = checkRedirect(url); !refused.empty()) {
                    why = refused;
                    return kFatal;
                }
            }
            std::string base = url.scheme + "://" + url.host + (url.port ? ":" + std::to_string(url.port) : std::string());
            std::unique_ptr<httplib::Client> client;
            try {
                client = std::make_unique<httplib::Client>(base);
            } catch (const std::exception &e) {
                why = e.what();
                return kFatal;
            }
            client->set_follow_location(false); // every hop is checked here
            client->set_connection_timeout(m_config.connectSeconds, 0);
            client->set_read_timeout(m_config.readSeconds, 0);
            client->set_decompress(false);
            client->enable_server_certificate_verification(true);
            httplib::Headers headers{{"Accept-Encoding", "identity"}, {"User-Agent", "fugue-helper"}};
            if (have > 0)
                headers.emplace("Range", "bytes=" + std::to_string(have) + "-");

            int outcome = kDone;
            bool redirected = false;
            std::string location;
            std::ofstream out;
            bool opened = false;
            const auto handler = [&](const httplib::Response &response) {
                const int status = response.status;
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    redirected = true;
                    location = response.get_header_value("Location");
                    return false;
                }
                if (status == 416 && have > 0) {
                    outcome = have == fetch.size ? kDone : kRestart;
                    why = "the server refused the range";
                    return false;
                }
                if (status == 206) {
                    // Content-Range: bytes START-END/TOTAL
                    const std::string range = response.get_header_value("Content-Range");
                    unsigned long long from = 0, to = 0, total = 0;
                    if (std::sscanf(range.c_str(), "bytes %llu-%llu/%llu", &from, &to, &total) != 3 || from != have || total != fetch.size) {
                        outcome = kFatal;
                        why = "size: the server's range (" + range + ") is not the file of " + std::to_string(fetch.size) + " bytes from " + std::to_string(have);
                        return false;
                    }
                } else if (status == 200) {
                    if (have > 0) { // asked for a range and sent it all: start again
                        outcome = kRestart;
                        why = "the server does not resume";
                        return false;
                    }
                    const std::string length = response.get_header_value("Content-Length");
                    if (!length.empty() && length != std::to_string(fetch.size)) {
                        outcome = kFatal;
                        why = "size: the server sends " + length + " bytes, not the " + std::to_string(fetch.size) + " declared";
                        return false;
                    }
                } else {
                    outcome = status >= 500 || status == 429 ? kRetry : kFatal;
                    why = "the server answered HTTP " + std::to_string(status);
                    return false;
                }
                out.open(part, std::ios::binary | (have > 0 ? std::ios::app : std::ios::trunc));
                opened = out.is_open();
                if (!opened) {
                    outcome = kFatal;
                    why = "cannot write " + part.string();
                    return false;
                }
                return true;
            };
            const auto receiver = [&](const char *data, size_t size) {
                if (stopped(fetch)) {
                    outcome = kCancelled;
                    return false;
                }
                if (have + size > fetch.size) {
                    outcome = kFatal;
                    why = "size: the server sends more than the " + std::to_string(fetch.size) + " bytes declared";
                    return false;
                }
                out.write(data, static_cast<std::streamsize>(size));
                if (!out) {
                    outcome = kFatal;
                    why = "cannot write " + part.string() + " (disk full?)";
                    return false;
                }
                hash.update(reinterpret_cast<const unsigned char *>(data), size);
                have += size;
                fetch.received = have;
                return true;
            };
            const httplib::Result response = client->Get(url.path, headers, handler, receiver);
            if (opened)
                out.close();
            if (redirected) {
                // A relative Location is read against this URL.
                if (location.empty()) {
                    why = "a redirect with no address";
                    return kFatal;
                }
                current = location.front() == '/' ? base + location : location;
                continue;
            }
            if (outcome == kCancelled || outcome == kFatal || outcome == kRestart)
                return outcome;
            if (outcome == kRetry)
                return kRetry;
            if (!response) {
                why = std::string("the connection failed: ") + httplib::to_string(response.error());
                if (stopped(fetch))
                    return kCancelled;
                return kRetry;
            }
            if (have < fetch.size) {
                why = "the connection ended after " + std::to_string(have) + " of " + std::to_string(fetch.size) + " bytes";
                return kRetry;
            }
            return kDone;
        }
        why = "too many redirects";
        return kFatal;
    }

    FetchConfig m_config;
    fs::path m_canonCache;
    HaveHash m_have;
    Learned m_learned;
    Busy m_busy;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::map<std::string, std::shared_ptr<Fetch>> m_fetches;
    std::deque<std::shared_ptr<Fetch>> m_queue;
    bool m_stop = false;
    std::thread m_worker;
};

} // namespace fugue_helper
