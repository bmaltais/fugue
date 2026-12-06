#pragma once

// `POST /fugue/v1/fetch` of fugue-helper --serve-http (spec 8.7, #735 step 2): the helper downloads a model it was named by
// source into its --cache folder, so a paired host that lacks a model gets it from the datacenter instead of through the
// person's own line.
//
// The helper is a server a client talks to, so the client does not choose where it goes:
// - Only https. A source is one of an allow-list: `https://huggingface.co/<owner>/<repo>/resolve/<40 hex>/<path>` (a commit,
//   never a moving branch), a GitHub release asset (`https://github.com/<owner>/<repo>/releases/download/<tag>/<asset>`, a named
//   tag (not a guarantee: the sha256 is, required), never "latest"), or a host of --fetch-hosts. A redirect goes only to those hosts, Hugging Face's own CDN hosts and GitHub's asset hosts
//   (release-assets.githubusercontent.com, objects.githubusercontent.com), never to http (the --fetch-test-base option of the tests allows one loopback origin and nothing else).
// - The name is a relative path under the cache, never "..", never a link out of it; the declared size is the file's size and
//   the declared sha256 its content: bytes are hashed as they arrive and the file is renamed into place only when both match.
// - It never sends the helper's key anywhere, and sends no credential of its own (a gated Hugging Face model is not reachable).
// - One download runs at a time, a few wait; a part (`.parts/<sha256>.part`) is resumed with a Range request; the cache has an optional size quota,
//   and the files this fetcher fetched (its manifest) longest ago, and only while no job runs, go first to make room.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>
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

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "http_get.h"
#include "json.hpp"
#include "onnx_stage.h"
#include "sha256.h"

namespace fugue_helper {

namespace fs = std::filesystem;
using nlohmann::json;

// The parts of an https URL the allow-list looks at.
struct SourceUrl {
    std::string scheme, host, path; // path from the first "/", without query
    std::string query;              // a redirect's signed query (without "?"); a source has none
    int port = 0;                   // 0: the scheme's own
    // What a request line carries: the path, and the query of a redirect.
    std::string target() const { return query.empty() ? path : path + "?" + query; }
};

// Text from the network made safe to print or return as JSON: bytes outside printable ASCII become \xNN, and it is cut to `most` bytes.
inline std::string printable(const std::string &text, size_t most = 120) {
    std::string out;
    static const char digits[] = "0123456789abcdef";
    for (const unsigned char c : text.substr(0, most)) {
        if (c >= 0x20 && c < 0x7f && c != '\\')
            out += static_cast<char>(c);
        else {
            out += "\\x";
            out += digits[c >> 4];
            out += digits[c & 15];
        }
    }
    return out + (text.size() > most ? "..." : "");
}

inline std::string lowerCase(std::string text) {
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// scheme://host[:port]/path, no user info, no fragment; a query only with `allowQuery` (a redirect's: Hugging Face's CDN links carry a
// signed one; a source Fugue names has none); false for anything else. The checks for an encoded dot, slash or backslash are on the path alone.
inline bool parseSourceUrl(const std::string &whole, SourceUrl &out, bool allowQuery = false) {
    out = SourceUrl();
    std::string text = whole;
    if (const size_t mark = text.find('?'); mark != std::string::npos) {
        if (!allowQuery)
            return false;
        out.query = text.substr(mark + 1);
        text.erase(mark);
        if (out.query.empty() || out.query.size() > 4096 || out.query.find_first_of(" \t\r\n\\#\"<>") != std::string::npos ||
            std::any_of(out.query.begin(), out.query.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f; }))
            return false;
    }
    if (std::any_of(whole.begin(), whole.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f; }))
        return false; // no C0 or DEL anywhere: NUL, ESC, CR and LF never reach a log, a header or a request line
    const size_t schemeEnd = text.find("://");
    if (schemeEnd == std::string::npos || text.find_first_of(" \\#") != std::string::npos)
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
    int64_t reserveBytes = -1;               // disk space never used by the cache; -1: the smaller of 20 GB and 10% of the disk
    int graceSeconds = 120;                  // the deadline's fixed part
    uint64_t minRate = 131072;               // bytes a second a download must average over its whole time (plus 2 minutes' grace); 0: no deadline
    bool pinAddresses = true;                // resolve a source's host first and refuse a private, loopback or link-local address
};

// Whether an address is one a public source would never have: loopback, private, link-local, carrier-grade NAT (a tailnet), multicast, unspecified.
inline bool privateAddress(const sockaddr *address) {
    if (address->sa_family == AF_INET) {
        const uint32_t ip = ntohl(reinterpret_cast<const sockaddr_in *>(address)->sin_addr.s_addr);
        const auto in = [ip](uint32_t net, int bits) { return (ip >> (32 - bits)) == (net >> (32 - bits)); };
        return in(0x00000000, 8) || in(0x0a000000, 8) || in(0x64400000, 10) || in(0x7f000000, 8) || in(0xa9fe0000, 16) || in(0xac100000, 12) ||
               in(0xc0000000, 24) || in(0xc0a80000, 16) || in(0xc6120000, 15) || ip >= 0xe0000000;
    }
    if (address->sa_family == AF_INET6) {
        const unsigned char *b = reinterpret_cast<const sockaddr_in6 *>(address)->sin6_addr.s6_addr;
        // The IPv4 address inside an embedding is checked as IPv4.
        const auto inner = [](const unsigned char *four) {
            sockaddr_in a4 {};
            a4.sin_family = AF_INET;
            std::memcpy(&a4.sin_addr, four, 4);
            return privateAddress(reinterpret_cast<const sockaddr *>(&a4));
        };
        const auto zero = [b](int from, int to) {
            for (int i = from; i < to; ++i)
                if (b[i] != 0)
                    return false;
            return true;
        };
        if (zero(0, 12))
            return true; // ::/96: :: and ::1 and the deprecated IPv4-compatible addresses
        if ((b[0] & 0xfe) == 0xfc || b[0] == 0xff || (b[0] == 0xfe && ((b[1] & 0xc0) == 0x80 || (b[1] & 0xc0) == 0xc0)))
            return true; // fc00::/7, multicast, fe80::/10, fec0::/10
        if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b) {
            if (zero(4, 12))
                return inner(b + 12); // 64:ff9b::/96 (NAT64)
            if (b[4] == 0x00 && b[5] == 0x01)
                return true; // 64:ff9b:1::/48 (local-use NAT64)
        }
        if (b[0] == 0x20 && b[1] == 0x02)
            return inner(b + 2); // 2002::/16 (6to4)
        if (zero(0, 10) && b[10] == 0xff && b[11] == 0xff)
            return inner(b + 12); // ::ffff:a.b.c.d
        return false;
    }
    return true;
}

// The addresses `host` resolves to: empty `why` and the numeric addresses in `ips` when all are public, else why not.
inline std::string publicAddressOf(const std::string &host, std::vector<std::string> &ips) {
    addrinfo hints {};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *found = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || !found)
        return "cannot resolve " + host;
    std::string why;
    for (const addrinfo *each = found; each; each = each->ai_next) {
        if (privateAddress(each->ai_addr)) {
            why = host + " resolves to a private, loopback or link-local address";
            break;
        }
        {
            char text[INET6_ADDRSTRLEN] = {};
            const void *raw = each->ai_family == AF_INET ? static_cast<const void *>(&reinterpret_cast<const sockaddr_in *>(each->ai_addr)->sin_addr)
                                                         : static_cast<const void *>(&reinterpret_cast<const sockaddr_in6 *>(each->ai_addr)->sin6_addr);
            if (::inet_ntop(each->ai_family, raw, text, sizeof text) && std::find(ips.begin(), ips.end(), text) == ips.end())
                ips.push_back(text); // every one is tried in turn
        }
    }
    ::freeaddrinfo(found);
    return why;
}

// An --fetch-hosts entry: a lower-case DNS name with at least one dot; no IP literal, no port, no single label ("localhost", "nas").
inline bool plausibleFetchHost(const std::string &host) {
    if (host.size() < 4 || host.size() > 253 || host.find('.') == std::string::npos || host.front() == '.' || host.back() == '.')
        return false;
    if (host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos)
        return false;
    return std::any_of(host.begin(), host.end(), [](char c) { return std::isalpha(static_cast<unsigned char>(c)); }); // 1.2.3.4 is a literal
}

// "" when `cache` neither equals, contains nor lies inside any of `roots` (an eviction there could remove the person's own files), else why.
inline std::string cacheOverlap(const fs::path &cache, const std::vector<fs::path> &roots) {
    std::error_code ec;
    const fs::path c = fs::weakly_canonical(fs::absolute(cache), ec);
    for (const fs::path &root : roots) {
        const fs::path r = fs::weakly_canonical(fs::absolute(root), ec);
        const fs::path down = c.lexically_relative(r), up = r.lexically_relative(c);
        const bool inside = !down.empty() && *down.begin() != "..";
        const bool contains = !up.empty() && *up.begin() != "..";
        if (inside || contains)
            return "the cache " + c.string() + " " + (c == r ? "is" : inside ? "is inside" : "contains") + " the models folder " + r.string() +
                   ": use a folder of its own, since the cache removes its own files to make room";
    }
    return {};
}

class Fetcher {
public:
    using Learned = std::function<void(const std::string &path, const std::string &sha)>;
    using HaveHash = std::function<bool(const std::string &name, const std::string &sha)>;
    using Busy = std::function<bool()>;

    // `have`: a file of this content is under one of the helper's roots already, at that name (a file at another name is not "it"). `learned`: a file was put in place. `busy`: a job
    // is running or queued (its files are in use: nothing is evicted then).
    Fetcher(FetchConfig config, HaveHash have = {}, Learned learned = {}, Busy busy = {})
        : m_config(std::move(config)), m_have(std::move(have)), m_learned(std::move(learned)), m_busy(std::move(busy)) {
        if (!m_config.cache.empty()) {
            std::error_code ec;
            m_config.cache = fs::absolute(m_config.cache).lexically_normal();
            fs::create_directories(m_config.cache / ".parts", ec);
            m_canonCache = fs::weakly_canonical(m_config.cache, ec);
            loadManifest();
            m_used = walkBytes(); // once; kept up to date as bytes arrive and files go
            sweepParts(true);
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
        json out{{"enabled", enabled()}, {"upload", uploadsEnabled() && m_uploadsServed.load()}}; // upload: a model Fugue sends is taken (model_upload.h)
        if (!enabled())
            return out;
        out["tls"] = tlsBuilt();
        out["free_bytes"] = freeBytes();
        out["used_bytes"] = m_used.load();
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
        if (m_have && m_have(name, sha)) {
            Fetch done;
            done.name = name;
            done.state = "done";
            done.size = done.received = size;
            done.finishedAt = std::chrono::steady_clock::now();
            m_fetches[name] = std::make_shared<Fetch>(done);
            trim();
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
    // A download is queued or running (--idle-exit does not end the helper under it).
    bool working() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &entry : m_fetches)
            if (entry.second->state == "queued" || entry.second->state == "running")
                return true;
        return false;
    }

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
            fetch.finishedAt = std::chrono::steady_clock::now();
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

    // The sources a client may name, for the client to show ("huggingface.co", "github.com" and the --fetch-hosts).
    json allowedHosts() const {
        json hosts = json::array({"huggingface.co", "github.com"});
        for (const std::string &host : m_config.extraHosts)
            hosts.push_back(host);
        return hosts;
    }

    // The file types a host will fetch or take: not the pickle formats (.pkl, .ckpt, .pt, .pt2, .pth, and .bin, which is torch's by default),
    // whose loading can run code. An ONNX graph is trusted (the owner's decision, 2026-12-05), with its external weights file under either
    // name the exports give it (<graph>.onnx.data, <graph>.onnx_data). Fugue offers a host fetch or upload only for these too (host_fetch.cpp).
    static bool fetchableName(const std::string &name) {
        const std::string lower = lowerCase(name);
        if (isOnnxFileName(name))
            return true;
        // A .zip is SAM 2.1's bundle (image.segment unpacks two graphs from it, by fixed names: sam_zip.h); nothing else opens one.
        for (const char *end : {".safetensors", ".gguf", ".sft", ".json", ".zip"}) {
            const size_t length = std::char_traits<char>::length(end);
            if (lower.size() > length && lower.compare(lower.size() - length, length, end) == 0)
                return true;
        }
        return false;
    }

    // ---- model uploads (#756, model_upload.h): a file sent by Fugue lands in the cache like a fetched one ----

    // Uploads need a cache folder, not TLS.
    bool uploadsEnabled() const { return !m_config.cache.empty(); }
    // The part of an upload of this content; a name of its own, so a download of the same content never shares it.
    fs::path uploadPart(const std::string &sha) const { return m_config.cache / ".parts" / ("up-" + sha + ".part"); }
    // Before bytes are taken: null when `name` may be sent (`have`: a file of this content is at that name already, nothing to send),
    // else the error. Room is made for `size - partBytes` more bytes, as a download makes it.
    // The room is reserved in `owed` (release it with releaseOwed when the upload ends or is refused later).
    json checkUpload(const std::string &name, const std::string &sha, uint64_t size, uint64_t partBytes, bool &have, uint64_t &owed) {
        have = false;
        if (!uploadsEnabled())
            return error("fetch_disabled", "this helper has no --cache folder, so it takes no models");
        if (const std::string why = checkName(name); !why.empty())
            return error("input_invalid", why);
        if (m_config.maxBytes && size > m_config.maxBytes)
            return error("upload_quota", "the file is " + std::to_string(size) + " bytes and the cache's quota is " + std::to_string(m_config.maxBytes));
        if (m_have && m_have(name, sha)) {
            have = true;
            return nullptr;
        }
        std::error_code ec;
        const fs::path target = m_config.cache / name;
        if (fs::exists(fs::symlink_status(target, ec)))
            return error("fetch_exists", "another file is at " + name + " already; it is not replaced");
        if (!makeRoomReserved(size > partBytes ? size - partBytes : 0, target, owed))
            return error("upload_quota", "no room for " + std::to_string(size - partBytes) + " more bytes in the cache (" + std::to_string(freeBytes()) + " free" +
                                             (m_busy && m_busy() ? ", and a job is running so no cached file is removed)" : ")"));
        return nullptr;
    }
    // Bytes written: counted as used, and taken off the caller's reservation `owed`.
    void settle(uint64_t &owed, uint64_t written) {
        const uint64_t part = std::min(owed, written);
        owed -= part;
        m_reserved -= std::min<uint64_t>(m_reserved.load(), part);
    }
    // The rest of a reservation, when its download or upload ends.
    void releaseOwed(uint64_t &owed) {
        m_reserved -= std::min<uint64_t>(m_reserved.load(), owed);
        owed = 0;
    }
    // A reservation grown by `more` without a check (a part that could not be trusted and was dropped: its bytes are owed again).
    void reserveMore(uint64_t &owed, uint64_t more) {
        m_reserved += more;
        owed += more;
    }
    // Bytes written to an upload's part, off its reservation `owed`.
    void uploadBytes(uint64_t added, uint64_t &owed) {
        m_used += added;
        settle(owed, added);
    }
    // The helper serves the upload routes (the blob folder is usable): `models` says so only then.
    void setUploadsServed(bool served) { m_uploadsServed = served; }
    void dropUploadPart(const std::string &sha) { removeFile(uploadPart(sha)); }
    // Whether this cache has a file of this content in place at exactly `name` (an upload_end whose answer was lost asks again); its size in `size`.
    bool placedAt(const std::string &sha, const std::string &name, uint64_t &size) {
        std::lock_guard<std::mutex> lock(m_manifestMutex);
        const auto entry = m_manifest.find(name);
        std::error_code ec;
        if (entry == m_manifest.end() || entry->second.first != sha || !fs::is_regular_file(m_config.cache / name, ec) ||
            fs::file_size(m_config.cache / name, ec) != entry->second.second)
            return false;
        size = entry->second.second;
        return true;
    }
    // Called before room is made for a download or an upload, so uploads that have gone quiet give back the room they were promised.
    // The hook runs under its own mutex, so setting it (the owner's destructor clears it) waits for a call in progress, and none is made after.
    void setRoomHook(std::function<void()> hook) {
        std::lock_guard<std::mutex> lock(m_hookMutex);
        m_roomHook = std::move(hook);
    }
    // Which upload parts are owned (by sha256): asked by the sweep of orphan parts, which leaves an owned `up-<sha>.part` alone. Under its own
    // mutex, as the room hook is, so clearing it (the owner's destructor) waits for a call in progress.
    void setPartOwner(std::function<bool(const std::string &)> owner) {
        std::lock_guard<std::mutex> lock(m_ownerMutex);
        m_partOwner = std::move(owner);
    }
    bool partOwned(const std::string &stem) {
        std::lock_guard<std::mutex> lock(m_ownerMutex);
        return m_partOwner && stem.compare(0, 3, "up-") == 0 && m_partOwner(stem.substr(3));
    }
    // Runs the hook: what `models` and `fetch_status` do before they tell the room, so a quiet upload's room is not hidden until the next begin.
    void refreshRoom() {
        std::lock_guard<std::mutex> lock(m_hookMutex);
        if (m_roomHook)
            m_roomHook();
    }
    // An upload that gave its room back asks for what it still has to send (false: no room now; its part stays).
    bool reclaimRoom(const std::string &name, uint64_t need, uint64_t &owed) { return makeRoomReserved(need, m_config.cache / name, owed); }
    // Moves `from` to `to` without ever replacing a file: 0, or an errno (EEXIST: the name is taken; EXDEV: another file system). RENAME_NOREPLACE;
    // else a hard link and an unlink; else, on a file system with neither, a check and a plain rename, with the check and the rename under one lock so
    // this helper's own writers (a fetch and an upload) cannot both pass the check.
    int placeNoReplace(const fs::path &from, const fs::path &to) {
        std::lock_guard<std::mutex> lock(m_placeMutex);
        if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
            return 0;
        int why = errno;
        if (why != EINVAL && why != ENOSYS && why != ENOTSUP)
            return why;
        if (const int linked = placeByLink(from, to); linked != -1)
            return linked;
        std::error_code ec; // no hard links here either
        if (fs::exists(fs::symlink_status(to, ec)))
            return EEXIST;
        return ::rename(from.c_str(), to.c_str()) == 0 ? 0 : errno;
    }
    // `from` moved to `to` by a hard link and an unlink, never replacing: 0; an errno (EXDEV, EEXIST, or the unlink's: then the new link is removed
    // again, so the file never has two names); -1 when this file system takes no hard links (the caller goes on to another way).
    static int placeByLink(const fs::path &from, const fs::path &to) {
        if (::link(from.c_str(), to.c_str()) != 0) {
            const int why = errno;
            return why == EXDEV || why == EEXIST ? why : -1;
        }
        if (::unlink(from.c_str()) != 0) {
            const int why = errno;
            if (why == ENOENT)
                return 0; // `from` is gone already (another name for the file went): `to` is the only name now, and stays
            ::unlink(to.c_str());
            return why;
        }
        return 0;
    }
    // The folder's entry for a file just renamed, on the disk.
    static void syncDirOf(const fs::path &file) {
        if (const int dir = ::open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); dir >= 0) {
            ::fsync(dir);
            ::close(dir);
        }
    }
    // The whole part, size and hash checked by the caller: moved to `name`, remembered like a fetched file (listed, resolved, evicted).
    // {} or the error's code and message.
    std::pair<std::string, std::string> placeUpload(const std::string &name, const std::string &sha, uint64_t size) {
        std::error_code ec;
        const fs::path part = uploadPart(sha), target = m_config.cache / name;
        if (const std::string why = checkName(name); !why.empty())
            return {"input_invalid", why};
        if (fs::exists(fs::symlink_status(target, ec)))
            return {"fetch_exists", "another file is at " + name + " already; it is not replaced"};
        fs::create_directories(target.parent_path(), ec);
        const int why = placeNoReplace(part, target);
        if (why == EEXIST)
            return {"fetch_exists", "another file is at " + name + " already; it is not replaced"};
        if (why == EXDEV) // nothing is copied: a copy would be bytes nobody reserved room for, and a half-copied file under a name
            return {"fetch_other_filesystem", fs::path(name).parent_path().string() + " is on another file system than the cache, so a model cannot be placed there; the part is removed"};
        if (why != 0)
            return {"upload_failed", "cannot move the file into place: " + std::string(std::strerror(why)) + "; the received file is kept, send the end again"};
        syncDirOf(target);
        struct timespec now[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}}; // the newest in the eviction order
        ::utimensat(AT_FDCWD, target.c_str(), now, 0);
        remember(name, sha, size);
        if (m_learned)
            m_learned(target.string(), sha);
        return {};
    }

    // ---- the checks, public for the tests ----

    // "" when `name` is a relative path of a model file under the cache, else why not. A link under the cache that leads out of it is out.
    std::string checkName(const std::string &name) const {
        if (name.empty() || name.size() > 400 || name.front() == '/' || name.find('\\') != std::string::npos ||
            std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f; }))
            return "the name is not a relative path (a control character, a backslash or a leading slash)";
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
        if (!fetchableName(path.filename().string()))
            return "the name \"" + name + "\" is not a file type fetched (.safetensors, .gguf, .sft, .onnx and its .onnx.data or .onnx_data weights, SAM 2.1's .zip bundle, and a tokenizer's .json; pickle formats such as .ckpt, .pt, .pth, .pkl and .bin can run code when loaded)";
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
        if (url.host == "github.com")
            return githubReleasePathOk(url.path) ? std::string() : "a github.com source must be /<owner>/<repo>/releases/download/<tag>/<asset> (a tag, never \"latest\")";
        if (isExtraHost(url.host))
            return {};
        return "the host " + url.host + " is not allowed (huggingface.co, github.com" + extraList() + ")";
    }

    // "" when a redirect may go to `url` (the Location, made absolute), else why not.
    std::string checkRedirect(const SourceUrl &url) const {
        if (!m_config.testBase.empty())
            return checkTestOrigin(url);
        if (url.scheme != "https")
            return "a redirect to " + url.scheme + " is refused";
        if (url.port != 0 && url.port != 443)
            return "a redirect to a port is refused";
        if (url.host == "github.com") // a release download may be redirected within github.com (a renamed repository), never to another page
            return githubReleasePathOk(url.path) ? std::string() : "a redirect to a github.com page that is not a release download is refused";
        if (isHubHost(url.host) || isGithubAssetHost(url.host) || isExtraHost(url.host))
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

    // `/<owner>/<repo>/releases/download/<tag>/<asset>`: exactly these six parts, none empty or ".."; the tag is a fixed release, never the
    // moving "latest" (that address is `/releases/latest/download/`, which has another shape, and a tag named "latest" is refused too).
    static bool githubReleasePathOk(const std::string &path) {
        std::vector<std::string> parts;
        size_t start = 1;
        while (start <= path.size()) {
            const size_t end = path.find('/', start);
            parts.push_back(path.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
        if (path.empty() || path[0] != '/' || parts.size() != 6 || parts[2] != "releases" || parts[3] != "download")
            return false;
        for (const std::string &part : parts)
            if (part.empty() || part == "." || part == ".." || part.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-+~") != std::string::npos)
                return false;
        return lowerCase(parts[4]) != "latest";
    }

    // Where GitHub redirects a release asset to (checked against the live site, 2026-12: release-assets.githubusercontent.com; objects.githubusercontent.com
    // before): exactly these two hosts, no wildcard.
    static bool isGithubAssetHost(const std::string &host) { return host == "release-assets.githubusercontent.com" || host == "objects.githubusercontent.com"; }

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
        uint64_t owed = 0; // reserved room still to be written (only the worker thread uses it)
        std::chrono::steady_clock::time_point finishedAt{};
        fs::path path;
        bool cancel = false;
        Fetch() = default;
        Fetch(const Fetch &other)
            : name(other.name), source(other.source), sha(other.sha), state(other.state), error(other.error), errorCode(other.errorCode), phase(other.phase),
              size(other.size), received(other.received.load()), finishedAt(other.finishedAt), path(other.path), cancel(other.cancel) {}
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

    // Under m_mutex: only the newest 32 finished downloads are remembered, the oldest finished going first.
    void trim() {
        std::vector<std::pair<std::chrono::steady_clock::time_point, std::string>> finished;
        for (const auto &[key, each] : m_fetches)
            if (each->state != "queued" && each->state != "running")
                finished.emplace_back(each->finishedAt, key);
        std::sort(finished.begin(), finished.end());
        for (size_t i = 0; i + 32 < finished.size(); ++i)
            m_fetches.erase(finished[i].second);
    }

    fs::path partPath(const std::string &sha) const { return m_config.cache / ".parts" / (sha + ".part"); }
    fs::path manifestPath() const { return m_config.cache / ".fetched.json"; }

    // The files this fetcher put in place, by name: {sha256, size}. Only these are ever evicted; whatever else sits in the folder is not ours.
    void loadManifest() {
        std::ifstream in(manifestPath());
        const json doc = json::parse(in, nullptr, false);
        if (doc.is_discarded() || !doc.is_object())
            return;
        std::lock_guard<std::mutex> lock(m_manifestMutex);
        for (const auto &[name, entry] : doc.items())
            if (entry.is_object() && entry.contains("sha256") && entry["sha256"].is_string() && entry.contains("size") && entry["size"].is_number_unsigned())
                m_manifest[name] = {entry["sha256"].get<std::string>(), entry["size"].get<uint64_t>()};
    }
    // Under m_manifestMutex.
    void saveManifest() const {
        json doc = json::object();
        for (const auto &[name, entry] : m_manifest)
            doc[name] = {{"sha256", entry.first}, {"size", entry.second}};
        const fs::path temp = manifestPath().string() + ".tmp";
        bool written = false;
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << doc.dump(1) << "\n";
            out.flush();
            out.close();
            written = static_cast<bool>(out); // a full disk must not put a cut file over the manifest
        }
        if (written) {
            const int fd = ::open(temp.c_str(), O_RDONLY | O_CLOEXEC);
            written = fd >= 0 && ::fsync(fd) == 0;
            if (fd >= 0)
                ::close(fd);
        }
        std::error_code ec;
        if (written) {
            fs::rename(temp, manifestPath(), ec);
            if (!ec)
                syncDirOf(manifestPath()); // the new name is on the disk too, not only the bytes
        } else
            fs::remove(temp, ec);
    }
    void remember(const std::string &name, const std::string &sha, uint64_t size) {
        std::lock_guard<std::mutex> lock(m_manifestMutex);
        m_manifest[name] = {sha, size};
        saveManifest();
    }
    void forget(const std::string &name) {
        std::lock_guard<std::mutex> lock(m_manifestMutex);
        if (m_manifest.erase(name))
            saveManifest();
    }
    // Forgets `name` only while the manifest still says it is this content (another fetch may have replaced the entry since).
    void forgetIf(const std::string &name, const std::string &sha, uint64_t size) {
        std::lock_guard<std::mutex> lock(m_manifestMutex);
        const auto entry = m_manifest.find(name);
        if (entry != m_manifest.end() && entry->second.first == sha && entry->second.second == size) {
            m_manifest.erase(entry);
            saveManifest();
        }
    }

    // The bytes of the cache's files, walked once at start; then kept by the receiver and by removeFile.
    uint64_t walkBytes() const {
        uint64_t total = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(m_config.cache, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it.depth() == 0 && it->path().filename() == ".staged") { // the helper's staged ONNX folders hold links to files counted elsewhere
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file(e2) && !it->is_symlink(e2))
                total += it->file_size(e2);
        }
        return total;
    }

    std::string hashOfFile(const fs::path &path) const {
        std::ifstream in(path, std::ios::binary);
        Sha256 hash;
        std::vector<unsigned char> chunk(4u * 1024 * 1024);
        while (in) {
            in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            hash.update(chunk.data(), static_cast<size_t>(in.gcount()));
        }
        return in.eof() ? hash.hex() : std::string();
    }

    // Removes a regular file of the cache and takes its bytes off the count.
    void removeFile(const fs::path &path) {
        std::error_code ec;
        if (fs::is_symlink(path, ec) || !fs::is_regular_file(path, ec))
            return;
        const uint64_t size = fs::file_size(path, ec);
        if (fs::remove(path, ec))
            m_used -= std::min<uint64_t>(m_used.load(), size);
    }

    // Parts of downloads nobody is making (untouched for a day; at start, for an hour), so a cache does not fill with them.
    void sweepParts(bool atStart) {
        std::set<std::string> active;
        if (!atStart) {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto &[key, each] : m_fetches)
                if (each->state == "queued" || each->state == "running")
                    active.insert(each->sha);
        }
        std::error_code ec;
        const auto limit = std::chrono::hours(atStart ? 1 : 24);
        for (fs::directory_iterator it(m_config.cache / ".parts", ec), end; !ec && it != end; it.increment(ec)) {
            const std::string stem = it->path().stem().string();
            std::error_code e2;
            const auto age = fs::file_time_type::clock::now() - it->last_write_time(e2);
            if (it->path().extension() == ".part" && !active.count(stem) && !e2 && age > limit && !partOwned(stem))
                removeFile(it->path());
        }
    }

    // Disk space kept free of the cache, however big the quota is.
    uint64_t reserve() const {
        if (m_config.reserveBytes >= 0)
            return static_cast<uint64_t>(m_config.reserveBytes);
        struct statvfs st {};
        if (::statvfs(m_config.cache.c_str(), &st) != 0)
            return 0;
        return std::min<uint64_t>(20ull << 30, static_cast<uint64_t>(st.f_blocks) * st.f_frsize / 10);
    }

    // What the cache may still take: the quota's room and the disk's, less the reserve.
    uint64_t freeBytes() const {
        struct statvfs st {};
        const uint64_t avail = ::statvfs(m_config.cache.c_str(), &st) == 0 ? static_cast<uint64_t>(st.f_bavail) * st.f_frsize : 0;
        const uint64_t owed = m_reserved.load(); // what the downloads and uploads under way still have to write
        const uint64_t keep = reserve() + owed;
        const uint64_t disk = avail > keep ? avail - keep : 0;
        if (!m_config.maxBytes)
            return disk;
        const uint64_t used = m_used.load() + owed;
        return std::min(disk, m_config.maxBytes > used ? m_config.maxBytes - used : 0);
    }

    // A file of the manifest that eviction may remove: the checks that need no read of its bytes. Counting and removing use this one
    // predicate, so what is counted is what can go (a file whose content is not the manifest's is found by the read, and then dropped
    // from the manifest before anything is removed).
    struct Evictable {
        std::string name;
        fs::path path;
        std::string sha;
        uint64_t size = 0;
        int64_t atime = 0;
        int64_t mtime = 0;
        uint64_t links = 1; // st_nlink: a file also linked from a staged folder frees no bytes when removed
        uint64_t freed() const { return links > 1 ? 0 : size; }
    };
    std::vector<Evictable> evictables(const fs::path &keep) {
        std::vector<Evictable> found;
        std::lock_guard<std::mutex> lock(m_manifestMutex);
        for (const auto &[name, entry] : m_manifest) {
            const fs::path path = m_config.cache / name;
            std::error_code ec;
            if (path == keep || fs::is_symlink(path, ec) || !fs::is_regular_file(path, ec) || fs::file_size(path, ec) != entry.second || !checkName(name).empty())
                continue; // not the file that was fetched any more: not ours to remove
            struct stat st {};
            if (::stat(path.c_str(), &st) != 0)
                continue;
            found.push_back({name, path, entry.first, entry.second, static_cast<int64_t>(st.st_atim.tv_sec) * 1000000000 + st.st_atim.tv_nsec,
                             static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec, static_cast<uint64_t>(st.st_nlink)});
        }
        return found;
    }
    // Bytes the cache's removable files (the manifest's) would free: what making room could at most gain.
    uint64_t evictableBytes(const fs::path &keep) {
        uint64_t total = 0;
        for (const Evictable &each : evictables(keep))
            total += each.freed();
        return total;
    }

    // A file whose content was read and found to be the manifest's: what it was then, so it is removed only while it is still that.
    struct Verified {
        uint64_t size = 0;
        int64_t atime = 0; // the order of removal is the one before the read touched the file
        int64_t mtime = 0;
        std::string sha;
    };
    using VerifiedFiles = std::map<std::string, Verified>;

    // makeRoom, and the room is then reserved for the caller (m_reserved) in the same step, so two downloads or uploads that begin together
    // cannot both be promised the same free bytes. `owed` is the caller's own reservation: released as its bytes arrive (settle) or at its end.
    // Reading a candidate's bytes (minutes for a big model) is done outside the room mutex, which only decides and removes: each pass asks
    // which files to read, reads them, and decides again under the mutex with the files as they are then.
    bool makeRoomReserved(uint64_t need, const fs::path &keep, uint64_t &owed) {
        refreshRoom();
        VerifiedFiles verified;
        std::set<std::string> unreadable; // candidates whose read failed: not asked for again in this call
        for (int pass = 0; pass < 8; ++pass) {
            std::vector<Evictable> toRead;
            {
                std::lock_guard<std::mutex> one(m_roomMutex);
                if (makeRoom(need, keep, verified, unreadable, toRead)) {
                    m_reserved += need;
                    owed += need;
                    return true;
                }
            }
            if (toRead.empty())
                return false;
            for (const Evictable &each : toRead) {
                if (m_busy && m_busy())
                    return false; // a job started meanwhile: its files are in use
                const std::string sha = hashOfFile(each.path);
                if (sha.empty()) {
                    unreadable.insert(each.name);
                    continue; // not read (too many open files, no permission): that is no proof it is another file; it is not removed now, nor forgotten
                }
                struct stat st {};
                if (sha != each.sha || ::stat(each.path.c_str(), &st) != 0 || static_cast<uint64_t>(st.st_size) != each.size ||
                    static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec != each.mtime) {
                    forgetIf(each.name, each.sha, each.size); // not what was fetched: not ours, left where it is
                    continue;
                }
                verified[each.name] = {each.size, each.atime, each.mtime, each.sha};
            }
        }
        return false;
    }

    // Under m_roomMutex. Makes `need` more bytes fit the quota and the disk by removing stale parts, then the files this fetcher fetched that were
    // used longest ago, but only files in `verified` (their content is the manifest's). True when it fits. False when it does not: `toRead` then
    // has the files to read next (empty: nothing more can be done), and nothing was removed for the candidates not yet read.
    // The busy check is made again before each removal; nothing else in the folder is ever touched.
    bool makeRoom(uint64_t need, const fs::path &keep, const VerifiedFiles &verified, const std::set<std::string> &unreadable, std::vector<Evictable> &toRead) {
        toRead.clear();
        if (freeBytes() >= need)
            return true;
        if (m_busy && m_busy())
            return false;
        sweepParts(false);
        if (freeBytes() >= need)
            return true;
        std::vector<Evictable> candidates = evictables(keep);
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const Evictable &each) { return unreadable.count(each.name) > 0; }), candidates.end());
        for (Evictable &each : candidates)
            if (const auto read = verified.find(each.name); read != verified.end())
                each.atime = read->second.atime;
        // A size that cannot fit even with every removable file gone removes nothing: the cache is not emptied for a file that will not come.
        uint64_t gain = 0;
        for (const Evictable &each : candidates)
            gain += each.freed();
        if (freeBytes() + gain < need)
            return false;
        std::sort(candidates.begin(), candidates.end(), [](const Evictable &a, const Evictable &b) { return a.atime < b.atime; });
        // The files to go, oldest first, until the room is enough; the ones not read yet are asked for instead, and nothing goes before all are read.
        std::vector<const Evictable *> going;
        uint64_t projected = freeBytes();
        for (const Evictable &each : candidates) {
            if (projected >= need)
                break;
            const auto read = verified.find(each.name);
            const bool sure = read != verified.end() && read->second.size == each.size && read->second.mtime == each.mtime && read->second.sha == each.sha;
            if (sure)
                going.push_back(&each);
            else
                toRead.push_back(each);
            projected += each.freed();
        }
        if (!toRead.empty() || projected < need)
            return false;
        for (const Evictable *each : going) {
            if (freeBytes() >= need)
                break;
            if (m_busy && m_busy())
                break; // a job started meanwhile: its files are in use
            {
                std::lock_guard<std::mutex> lock(m_manifestMutex);
                const auto entry = m_manifest.find(each->name);
                if (entry == m_manifest.end() || entry->second.first != each->sha || entry->second.second != each->size)
                    continue; // changed since it was read
            }
            struct stat st {};
            if (::stat(each->path.c_str(), &st) != 0 || static_cast<uint64_t>(st.st_size) != each->size ||
                static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec != each->mtime)
                continue;
            std::fprintf(stderr, "fugue-helper: cache: removing %s to make room\n", printable(each->path.string(), 300).c_str());
            removeFile(each->path);
            forget(each->name);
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
            releaseOwed(fetch->owed);
            std::lock_guard<std::mutex> lock(m_mutex);
            fetch->phase.clear();
            fetch->finishedAt = std::chrono::steady_clock::now();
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

public:
    // Why an HTTP 401 or 403 stopped the download. Only the first request, to huggingface.co, says "gated" (a model that needs a token); on a
    // redirect hop it is the signed link that was refused or has expired.
    static std::string refusedReason(int hop, const std::string &host, int status) {
        if (hop > 0)
            return "the signed link was refused or has expired (HTTP " + std::to_string(status) + ")";
        if (host == "huggingface.co")
            return "gated: the source answered HTTP " + std::to_string(status) + ": the model is gated or private and needs a token, which a host does not use";
        return "the source answered HTTP " + std::to_string(status) + " (it wants a credential, which a host does not send)";
    }

private:
    // A "kind: text" reason from the transfer, as a code and a message.
    static void splitReason(const std::string &why, std::string &code, std::string &message) {
        static const std::map<std::string, std::string> codes{{"size", "fetch_size_mismatch"}, {"quota", "fetch_quota"}, {"gated", "fetch_gated"},
                                                              {"timeout", "fetch_timeout"}, {"refused", "fetch_refused"}};
        const size_t colon = why.find(": ");
        const auto found = colon == std::string::npos ? codes.end() : codes.find(why.substr(0, colon));
        code = found == codes.end() ? "fetch_failed" : found->second;
        message = found == codes.end() ? why : why.substr(colon + 2);
    }

    bool download(Fetch &fetch, std::string &code, std::string &message) {
        const auto failWith = [&](const std::string &c, const std::string &m) {
            code = c;
            message = m;
            return false;
        };
        std::error_code ec;
        const fs::path target = fetch.path;
        const fs::path part = partPath(fetch.sha);
        fs::create_directories(target.parent_path(), ec);
        fs::create_directories(part.parent_path(), ec);
        if (const std::string why = checkName(fetch.name); !why.empty())
            return failWith("input_invalid", why);
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = m_config.minRate ? started + std::chrono::seconds(m_config.graceSeconds + fetch.size / m_config.minRate) : std::chrono::steady_clock::time_point{};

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
            removeFile(part);
            have = 0;
        }
        bool keepPart = false; // only a break of the connection keeps the part, for the next try
        const auto fail = [&](const std::string &c, const std::string &m) {
            if (!keepPart)
                removeFile(part);
            return failWith(c, m);
        };

        Sha256 hash;
        if (have > 0) {
            phase(fetch, "verifying");
            if (!hashInto(part, have, hash, fetch)) {
                if (stopped(fetch))
                    return fail("cancelled", "stopped");
                removeFile(part);
                hash = Sha256();
                have = 0;
            }
        }
        phase(fetch, "downloading");
        fetch.received = have;

        int attempts = 0;
        while (have < fetch.size) { // a part that is whole needs no transfer
            std::string why;
            const int result = transfer(fetch, target, part, have, hash, why, deadline);
            if (result == kDone)
                break;
            if (result == kCancelled)
                return fail("cancelled", "stopped");
            if (result == kFatal) {
                std::string c, m;
                splitReason(why, c, m);
                return fail(c, m);
            }
            if (result == kRestart) { // the server does not do ranges: from the start
                removeFile(part);
                hash = Sha256();
                have = 0;
                fetch.received = 0;
            }
            if (++attempts > m_config.retries) {
                keepPart = result != kRestart;
                return fail("fetch_failed", why.empty() ? "the connection broke" : why);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(m_config.retryDelayMs));
        }

        phase(fetch, "verifying");
        const std::string got = hash.hex(); // once
        if (got != fetch.sha)
            return fail("fetch_hash_mismatch", "the downloaded file's sha256 is " + got + ", not the " + fetch.sha + " asked for; it was discarded");
        if (const int why = placeNoReplace(part, target); why == EEXIST)
            return fail("fetch_exists", "another file is at " + fetch.name + " already; it is not replaced");
        else if (why != 0)
            return fail("fetch_failed", "cannot move the file into place: " + std::string(std::strerror(why)));
        syncDirOf(target);
        struct timespec now[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}}; // the newest in the eviction order
        ::utimensat(AT_FDCWD, target.c_str(), now, 0);
        remember(fetch.name, fetch.sha, fetch.size);
        if (m_learned)
            m_learned(target.string(), fetch.sha);
        return true;
    }

    enum Outcome { kDone, kRetry, kRestart, kFatal, kCancelled };

    // One pass of the transfer: from `have` bytes to the whole file, through the redirects. `have` and `hash` follow the part.
    int transfer(Fetch &fetch, const fs::path &target, const fs::path &part, uint64_t &have, Sha256 &hash, std::string &why,
                 std::chrono::steady_clock::time_point deadline) {
        std::string current = fetch.source;
        for (int hop = 0; hop <= 5; ++hop) {
            SourceUrl url;
            if (!parseSourceUrl(current, url, hop > 0)) { // only a redirect may carry a (signed) query
                why = "a redirect named an address that cannot be used";
                return kFatal;
            }
            if (hop > 0) {
                if (const std::string refused = checkRedirect(url); !refused.empty()) {
                    why = "refused: " + refused;
                    return kFatal;
                }
            }
            const std::string base = url.scheme + "://" + url.host + (url.port ? ":" + std::to_string(url.port) : std::string());
            std::fprintf(stderr, "fugue-helper: fetch %s: GET %s%s%s\n", printable(fetch.name).c_str(), printable(base).c_str(), printable(url.path, 60).c_str(), url.query.empty() ? "" : "?...");
            HttpGetOptions request;
            request.scheme = url.scheme;
            request.host = url.host;
            request.port = url.port;
            request.target = url.target(); // byte for byte: a signed link must not be re-encoded
            request.connectSeconds = m_config.connectSeconds;
            request.readSeconds = m_config.readSeconds;
            request.deadline = deadline; // headers, chunk lines and body all count
            if (m_config.testBase.empty() && m_config.pinAddresses) {
                // Resolved here and connected by address (the name stays the Host and the TLS name): a host that now points inside the
                // network is refused, and the address checked is the one connected to.
                if (const std::string bad = publicAddressOf(url.host, request.addresses); !bad.empty()) {
                    why = "refused: " + bad;
                    return kFatal;
                }
            }
            request.headers = {{"Accept-Encoding", "identity"}, {"User-Agent", "fugue-helper"}};
            if (have > 0)
                request.headers["Range"] = "bytes=" + std::to_string(have) + "-";

            int outcome = kDone;
            bool redirected = false;
            std::string location;
            std::ofstream out;
            bool opened = false;
            const auto handler = [&](int status, const HttpHeaders &headers) {
                const auto header = [&headers](const char *name) {
                    const auto found = headers.find(name);
                    return found == headers.end() ? std::string() : found->second;
                };
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    redirected = true;
                    location = header("location");
                    return false;
                }
                if (status == 416 && have > 0) {
                    outcome = have == fetch.size ? kDone : kRestart;
                    why = "the server refused the range";
                    return false;
                }
                if (status == 401 || status == 403) {
                    outcome = kFatal;
                    why = refusedReason(hop, url.host, status);
                    return false;
                }
                if (status == 206) {
                    // Content-Range: bytes START-END/TOTAL
                    const std::string range = header("content-range");
                    unsigned long long from = 0, to = 0, total = 0;
                    if (std::sscanf(range.c_str(), "bytes %llu-%llu/%llu", &from, &to, &total) != 3 || from != have || total != fetch.size) {
                        outcome = kFatal;
                        why = "size: the server's range (" + printable(range) + ") is not the file of " + std::to_string(fetch.size) + " bytes from " + std::to_string(have);
                        return false;
                    }
                } else if (status == 200) {
                    if (have > 0) { // asked for a range and sent it all: start again
                        outcome = kRestart;
                        why = "the server does not resume";
                        return false;
                    }
                    const std::string length = header("content-length");
                    if (length.empty()) { // room is made only for a length the server has stated
                        outcome = kFatal;
                        why = "size: the server did not say how long the file is";
                        return false;
                    }
                    if (length != std::to_string(fetch.size)) {
                        outcome = kFatal;
                        why = "size: the server sends " + printable(length, 40) + " bytes, not the " + std::to_string(fetch.size) + " declared";
                        return false;
                    }
                } else {
                    outcome = status >= 500 || status == 429 ? kRetry : kFatal;
                    why = "the server answered HTTP " + std::to_string(status);
                    return false;
                }
                // The server has confirmed the length: only now is room made (a cached file is never removed for a declared size alone).
                releaseOwed(fetch.owed); // a retry asks again for what is left
                if (!makeRoomReserved(fetch.size - have, target, fetch.owed)) {
                    outcome = kFatal;
                    why = "quota: there is no room for " + std::to_string(fetch.size - have) + 
                          " more bytes in the cache (" + std::to_string(freeBytes()) + " free)" + (m_busy && m_busy() ? ", and a job is running so no cached file is removed" : "");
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
                if (deadline != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() > deadline) {
                    outcome = kFatal;
                    why = "timeout: the download is slower than " + std::to_string(m_config.minRate) + " bytes a second on average";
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
                m_used += size;
                settle(fetch.owed, size);
                fetch.received = have;
                return true;
            };
            std::string failure;
            bool stoppedByUs = false;
            const bool ended = HttpGet::run(request, handler, receiver, failure, stoppedByUs);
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
            if (!ended) {
                if (failure.compare(0, 9, "timeout: ") == 0) { // the deadline of the whole download
                    why = failure;
                    return kFatal;
                }
                why = "the connection failed: " + printable(failure, 200);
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
    std::atomic<uint64_t> m_used{0};
    std::atomic<uint64_t> m_reserved{0}; // bytes the open downloads and uploads still have to write (freeBytes counts them as taken)
    std::mutex m_hookMutex;
    std::mutex m_ownerMutex;
    std::function<bool(const std::string &)> m_partOwner;
    std::function<void()> m_roomHook;
    std::mutex m_placeMutex;             // the check and the rename of a file without RENAME_NOREPLACE are one step
    std::mutex m_roomMutex;              // makeRoom and the reservation that follows are one step
    std::atomic<bool> m_uploadsServed{false}; // the helper serves the upload routes (blob folder usable)
    std::mutex m_manifestMutex;
    std::map<std::string, std::pair<std::string, uint64_t>> m_manifest;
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
