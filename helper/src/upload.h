#pragma once

// The chunked upload of fugue-helper --serve-http (#735): a client sends a large file in parts, the helper checks its sha256 and keeps it
// in a blob store by that hash, and a job's input names it as {"blob": "<sha256>", "format"} instead of carrying it inline as base64
// (RunPod's proxy takes about 100 MB a request; a split run's conditioning is often more).
//
//   POST /fugue/v1/upload_begin  {"sha256", "size", "kind"?: "input"}  -> {"id", "state": "receiving" | "done", "received", "size", "chunk_most"}
//   POST /fugue/v1/upload_chunk?id=<id>&offset=<n>   the raw bytes (application/octet-stream), at most chunk_most  -> {"id", "received", "size"}
//   POST /fugue/v1/upload_status {"id"}  -> {"id", "state", "received", "size"}
//   POST /fugue/v1/upload_end    {"id"}  -> {"id", "state": "done", "blob", "size"}
//   POST /fugue/v1/upload_cancel {"id"}  -> {"id", "state": "cancelled"}
//
// - "done" from upload_begin: the helper has that content already (a blob of that hash and size), so nothing is sent.
// - The bytes go to `<dir>/.parts/<sha256>.part`, in order: a chunk's offset must be the bytes received so far (else upload_offset, and
//   upload_status says where to go on). The part is hashed as it grows; upload_end renames it to `<dir>/<sha256>` only when the size and
//   the sha256 are the ones begun with (else it is removed: upload_hash_mismatch). A partial upload is never a blob.
// - Resume: the id is the sha256, so a client that lost its connection, or a helper that restarted, takes up where the part ends
//   (upload_begin again answers the bytes received).
// - Quota: the blobs and parts together stay under `maxBytes` and leave `reserve` free on the disk. Room is made at upload_begin, for the
//   whole size, by removing the blobs used longest ago that no queued or running job holds (acquire/release). Only files this store
//   named (64 hex digits, and parts) are ever removed.
// - A part that no request has touched for a day is removed (an hour for one found when the helper starts).
// - `kind` is "input" (a job's input). "model" is kept for a model upload into the fetch cache (#756) and refused until then.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "http_gate.h"
#include "json.hpp"
#include "sha256.h"

namespace fugue_helper {

namespace fs = std::filesystem;
using nlohmann::json;

struct BlobConfig {
    fs::path dir;                                  // empty: uploads are off
    uint64_t maxBytes = 20ull * 1000 * 1000 * 1000; // the store's quota (blobs and parts); 0: only the disk
    int64_t reserveBytes = -1;                     // disk never used; -1: the smaller of 4 GB and 5% of the disk
    uint64_t chunkMost = 32ull << 20;              // the largest chunk taken (RunPod's proxy takes about 100 MB a request)
    size_t openMost = 4;                           // uploads under way at once
    std::chrono::seconds stale{24 * 3600};         // a part untouched this long is removed
};

// "sha256:<hex>" or "<hex>", 64 hex digits, as lower case; empty when it is not one.
inline std::string blobDigest(const std::string &text) {
    std::string hex = text.compare(0, 7, "sha256:") == 0 ? text.substr(7) : text;
    if (hex.size() != 64)
        return {};
    for (char &c : hex) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return {};
    }
    return hex;
}

class BlobStore {
public:
    explicit BlobStore(BlobConfig config) : m_config(std::move(config)) {
        if (m_config.dir.empty())
            return;
        std::error_code ec;
        m_config.dir = fs::absolute(m_config.dir).lexically_normal();
        fs::create_directories(m_config.dir / ".parts", ec);
        m_ok = !ec && fs::is_directory(m_config.dir / ".parts", ec);
        if (!m_ok)
            return;
        for (fs::directory_iterator it(m_config.dir, ec), end; !ec && it != end; it.increment(ec))
            if (ours(it->path()))
                m_used += fileSize(it->path());
        sweep(std::chrono::hours(1));
        for (fs::directory_iterator it(m_config.dir / ".parts", ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".part")
                m_used += fileSize(it->path());
    }

    bool enabled() const { return m_ok; }
    const fs::path &dir() const { return m_config.dir; }
    uint64_t chunkMost() const { return m_config.chunkMost; }

    // For describe and the tests: the store's numbers.
    json info() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return {{"used_bytes", m_used}, {"free_bytes", freeBytes()}, {"quota_bytes", m_config.maxBytes ? json(m_config.maxBytes) : json()},
                {"chunk_most", m_config.chunkMost}};
    }

    json begin(const json &body) {
        const std::string sha = blobDigest(body.value("sha256", ""));
        if (sha.empty())
            return error("input_invalid", "\"sha256\" must be 64 hex digits");
        if (!body.contains("size") || !body["size"].is_number_unsigned() || body["size"].get<uint64_t>() == 0)
            return error("input_invalid", "\"size\" must be a whole number of bytes above 0");
        const uint64_t size = body["size"].get<uint64_t>();
        const std::string kind = body.value("kind", "input");
        if (kind == "model")
            return error("input_invalid", "this helper takes uploads of job inputs only (\"kind\": \"input\"), not models");
        if (kind != "input")
            return error("input_invalid", "\"kind\" is \"input\"");
        if (m_config.maxBytes && size > m_config.maxBytes)
            return error("upload_quota", "the file is " + std::to_string(size) + " bytes and the upload store's quota is " + std::to_string(m_config.maxBytes));
        std::lock_guard<std::mutex> lock(m_mutex);
        sweep(m_config.stale);
        std::error_code ec;
        if (fileSize(blobPath(sha)) == size) {
            touch(blobPath(sha));
            return {{"id", sha}, {"state", "done"}, {"received", size}, {"size", size}, {"chunk_most", m_config.chunkMost}};
        }
        if (const auto found = m_uploads.find(sha); found != m_uploads.end()) {
            if (found->second->size != size)
                return error("input_invalid", "an upload of " + sha + " with another size (" + std::to_string(found->second->size) + ") is under way");
            found->second->touched = std::chrono::steady_clock::now();
            return {{"id", sha}, {"state", "receiving"}, {"received", found->second->received.load()}, {"size", size}, {"chunk_most", m_config.chunkMost}};
        }
        if (m_uploads.size() >= m_config.openMost)
            return error("upload_busy", std::to_string(m_uploads.size()) + " uploads are under way; finish or cancel one first");
        auto upload = std::make_shared<Upload>();
        upload->sha = sha;
        upload->size = size;
        upload->touched = std::chrono::steady_clock::now();
        // A part of an earlier process (the helper restarted): its bytes are hashed again, so the upload goes on from its end.
        const fs::path part = partPath(sha);
        uint64_t have = fileSize(part);
        if (have > size) {
            removeFile(part);
            have = 0;
        }
        if (have > 0 && !hashInto(part, have, upload->hash)) {
            removeFile(part);
            have = 0;
        }
        upload->received = have;
        if (!makeRoom(size - have)) {
            return error("upload_quota", "no room for " + std::to_string(size - have) + " more bytes in the upload store (" + std::to_string(freeBytes()) +
                                             " free; the blobs that jobs use are kept)");
        }
        m_reserved += size - have;
        m_uploads[sha] = upload;
        return {{"id", sha}, {"state", "receiving"}, {"received", have}, {"size", size}, {"chunk_most", m_config.chunkMost}};
    }

    json chunk(const std::string &id, const std::string &offsetText, const std::string &bytes) {
        if (offsetText.empty() || offsetText.size() > 19 || offsetText.find_first_not_of("0123456789") != std::string::npos)
            return error("input_invalid", "\"offset\" must be a whole number of bytes");
        const uint64_t offset = std::stoull(offsetText);
        if (bytes.empty())
            return error("input_invalid", "a chunk has bytes");
        if (bytes.size() > m_config.chunkMost)
            return error("upload_too_large", "a chunk is at most " + std::to_string(m_config.chunkMost) + " bytes");
        std::shared_ptr<Upload> upload = find(id);
        if (!upload)
            return noUpload(id);
        std::lock_guard<std::mutex> one(upload->mutex); // one chunk of an upload at a time
        if (upload->gone)
            return noUpload(id);
        const uint64_t received = upload->received;
        if (offset != received)
            return error("upload_offset", "the chunk starts at " + std::to_string(offset) + " but " + std::to_string(received) + " bytes are here; go on from there");
        if (received + bytes.size() > upload->size)
            return error("upload_size", "the chunk goes past the " + std::to_string(upload->size) + " bytes begun with");
        const fs::path part = partPath(upload->sha);
        {
            std::ofstream out(part, std::ios::binary | std::ios::app);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.flush();
            if (!out) {
                out.close();
                std::error_code ec;
                fs::resize_file(part, received, ec); // the bytes received stay what was written whole
                return error("upload_failed", "cannot write the part " + part.string());
            }
        }
        upload->hash.update(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
        upload->received = received + bytes.size();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_used += bytes.size();
        m_reserved -= std::min<uint64_t>(m_reserved, bytes.size());
        upload->touched = std::chrono::steady_clock::now();
        return {{"id", id}, {"received", upload->received.load()}, {"size", upload->size}};
    }

    json status(const json &body) {
        const std::string id = body.value("id", "");
        std::lock_guard<std::mutex> lock(m_mutex);
        if (const auto found = m_uploads.find(id); found != m_uploads.end())
            return {{"id", id}, {"state", "receiving"}, {"received", found->second->received.load()}, {"size", found->second->size}};
        const std::string sha = blobDigest(id);
        if (!sha.empty()) {
            const uint64_t size = fileSize(blobPath(sha));
            if (size > 0)
                return {{"id", id}, {"state", "done"}, {"received", size}, {"size", size}};
        }
        return noUpload(id);
    }

    json end(const json &body) {
        const std::string id = body.value("id", "");
        std::shared_ptr<Upload> upload = find(id);
        if (!upload) {
            std::lock_guard<std::mutex> lock(m_mutex);
            const std::string sha = blobDigest(id);
            if (!sha.empty() && fileSize(blobPath(sha)) > 0) // ended already (its reply was lost)
                return {{"id", id}, {"state", "done"}, {"blob", sha}, {"size", fileSize(blobPath(sha))}};
            return noUpload(id);
        }
        std::lock_guard<std::mutex> one(upload->mutex);
        if (upload->gone)
            return noUpload(id);
        if (upload->received != upload->size)
            return error("upload_incomplete", std::to_string(upload->received) + " of " + std::to_string(upload->size) + " bytes are here");
        const fs::path part = partPath(upload->sha);
        const std::string got = upload->hash.hex();
        std::lock_guard<std::mutex> lock(m_mutex);
        drop(upload);
        if (got != upload->sha || fileSize(part) != upload->size) {
            removeFile(part);
            return error("upload_hash_mismatch", "the bytes sent hash to " + got + ", not " + upload->sha + "; the upload is removed, send it again");
        }
        std::error_code ec;
        fs::rename(part, blobPath(upload->sha), ec);
        if (ec) {
            removeFile(part);
            return error("upload_failed", "cannot put the blob in place: " + ec.message());
        }
        touch(blobPath(upload->sha));
        return {{"id", id}, {"state", "done"}, {"blob", upload->sha}, {"size", upload->size}};
    }

    json cancel(const json &body) {
        const std::string id = body.value("id", "");
        std::shared_ptr<Upload> upload = find(id);
        if (!upload)
            return noUpload(id);
        std::lock_guard<std::mutex> one(upload->mutex);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!upload->gone) {
            drop(upload);
            removeFile(partPath(upload->sha));
        }
        return {{"id", id}, {"state", "cancelled"}};
    }

    // A job's input by blob: the file's path, held (never evicted) until release; empty when there is no such blob.
    std::string acquire(const std::string &digest) {
        const std::string sha = blobDigest(digest);
        if (sha.empty() || !m_ok)
            return {};
        std::lock_guard<std::mutex> lock(m_mutex);
        const fs::path path = blobPath(sha);
        if (fileSize(path) == 0)
            return {};
        ++m_held[sha];
        touch(path);
        return path.string();
    }
    void release(const std::string &digest) {
        const std::string sha = blobDigest(digest);
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_held.find(sha);
        if (found != m_held.end() && --found->second <= 0)
            m_held.erase(found);
    }

private:
    struct Upload {
        std::mutex mutex; // one chunk, or the end, at a time
        std::string sha;
        uint64_t size = 0;
        std::atomic<uint64_t> received{0};
        Sha256 hash;
        std::chrono::steady_clock::time_point touched;
        bool gone = false; // ended, cancelled or swept: a request that waited for the mutex finds it over
    };

    static json error(const std::string &code, const std::string &message) { return {{"error", {{"code", code}, {"message", message}}}}; }
    static json noUpload(const std::string &id) { return error("input_invalid", "no upload \"" + id.substr(0, 80) + "\""); }

    fs::path blobPath(const std::string &sha) const { return m_config.dir / sha; }
    fs::path partPath(const std::string &sha) const { return m_config.dir / ".parts" / (sha + ".part"); }
    // A blob this store named: 64 lower-case hex digits, a regular file.
    static bool ours(const fs::path &path) {
        const std::string name = path.filename().string();
        std::error_code ec;
        return blobDigest(name) == name && fs::is_regular_file(fs::symlink_status(path, ec));
    }
    static uint64_t fileSize(const fs::path &path) {
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(path, ec)))
            return 0;
        const uint64_t size = fs::file_size(path, ec);
        return ec ? 0 : size;
    }
    // Used now: the newest in the eviction order.
    static void touch(const fs::path &path) {
        std::error_code ec;
        fs::last_write_time(path, fs::file_time_type::clock::now(), ec);
    }

    std::shared_ptr<Upload> find(const std::string &id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_uploads.find(id);
        return found == m_uploads.end() ? nullptr : found->second;
    }

    // Under m_mutex: the upload is over; its unreceived bytes are no longer kept free for it.
    void drop(const std::shared_ptr<Upload> &upload) {
        upload->gone = true;
        m_reserved -= std::min<uint64_t>(m_reserved, upload->size - upload->received);
        m_uploads.erase(upload->sha);
    }

    // Under m_mutex: removes a file of the store and takes its bytes off the count.
    void removeFile(const fs::path &path) {
        const uint64_t size = fileSize(path);
        std::error_code ec;
        if (fs::remove(path, ec))
            m_used -= std::min<uint64_t>(m_used, size);
    }

    static bool hashInto(const fs::path &path, uint64_t size, Sha256 &hash) {
        std::ifstream in(path, std::ios::binary);
        std::vector<char> buffer(4u << 20);
        uint64_t left = size;
        while (left > 0 && in) {
            in.read(buffer.data(), static_cast<std::streamsize>(std::min<uint64_t>(left, buffer.size())));
            const auto got = static_cast<uint64_t>(in.gcount());
            hash.update(reinterpret_cast<const unsigned char *>(buffer.data()), got);
            left -= got;
        }
        return left == 0;
    }

    // Under m_mutex: uploads no request has touched for `age`, and parts of none, are removed.
    void sweep(std::chrono::seconds age) {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = m_uploads.begin(); it != m_uploads.end();) {
            std::shared_ptr<Upload> upload = it->second;
            ++it;
            if (now - upload->touched > age) {
                std::unique_lock<std::mutex> one(upload->mutex, std::try_to_lock);
                if (!one.owns_lock())
                    continue; // a chunk is being written: it is not stale
                drop(upload);
                removeFile(partPath(upload->sha));
            }
        }
        std::error_code ec;
        for (fs::directory_iterator it(m_config.dir / ".parts", ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path path = it->path();
            const std::string sha = blobDigest(path.stem().string());
            std::error_code e2;
            const auto when = fs::last_write_time(path, e2);
            if (path.extension() == ".part" && !sha.empty() && !m_uploads.count(sha) && !e2 && fs::file_time_type::clock::now() - when > age)
                removeFile(path);
        }
    }

    // Under m_mutex: the disk kept free, however big the quota is.
    uint64_t reserve() const {
        if (m_config.reserveBytes >= 0)
            return static_cast<uint64_t>(m_config.reserveBytes);
        struct statvfs st {};
        if (::statvfs(m_config.dir.c_str(), &st) != 0)
            return 0;
        return std::min<uint64_t>(4ull << 30, static_cast<uint64_t>(st.f_blocks) * st.f_frsize / 20);
    }

    // Under m_mutex: what a new upload may still take, after the bytes the uploads under way are owed.
    uint64_t freeBytes() const {
        struct statvfs st {};
        const uint64_t avail = ::statvfs(m_config.dir.c_str(), &st) == 0 ? static_cast<uint64_t>(st.f_bavail) * st.f_frsize : 0;
        const uint64_t keep = reserve() + m_reserved;
        const uint64_t disk = avail > keep ? avail - keep : 0;
        if (!m_config.maxBytes)
            return disk;
        const uint64_t taken = m_used + m_reserved;
        return std::min(disk, m_config.maxBytes > taken ? m_config.maxBytes - taken : 0);
    }

    // Under m_mutex: makes `need` bytes fit by removing the blobs used longest ago that no job holds. False when it cannot.
    bool makeRoom(uint64_t need) {
        if (freeBytes() >= need)
            return true;
        std::vector<std::pair<fs::file_time_type, fs::path>> blobs;
        std::error_code ec;
        for (fs::directory_iterator it(m_config.dir, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path path = it->path();
            std::error_code e2;
            if (ours(path) && !m_held.count(path.filename().string()))
                blobs.emplace_back(fs::last_write_time(path, e2), path);
        }
        std::sort(blobs.begin(), blobs.end());
        for (const auto &[when, path] : blobs) {
            if (freeBytes() >= need)
                break;
            std::fprintf(stderr, "fugue-helper: uploads: removing %s to make room\n", path.filename().string().c_str());
            removeFile(path);
        }
        return freeBytes() >= need;
    }

    BlobConfig m_config;
    bool m_ok = false;
    std::mutex m_mutex;
    std::map<std::string, std::shared_ptr<Upload>> m_uploads; // by id, the sha256
    std::map<std::string, int> m_held;                         // blobs the jobs hold, by sha256
    uint64_t m_used = 0;                                        // bytes of blobs and parts on disk
    uint64_t m_reserved = 0;                                    // bytes the uploads under way have still to send
};

// The upload operations on the helper's server (after keyedGate). The answers are the store's; an error's HTTP status follows its code.
inline void installUploadRoutes(httplib::Server &http, BlobStore &store) {
    const auto send = [](httplib::Response &res, const json &body) {
        int status = 200;
        if (body.contains("error")) {
            const std::string code = body["error"].value("code", "");
            const std::string message = body["error"].value("message", "");
            status = code == "input_invalid" && message.compare(0, 9, "no upload") == 0 ? 404
                     : code == "upload_offset"                                          ? 409
                     : code == "upload_busy"                                            ? 429
                     : code == "upload_too_large"                                       ? 413
                     : code == "upload_failed"                                          ? 500
                                                                                        : 400;
        }
        replyJson(res, body, status);
    };
    const auto keyed = [&http, &store, send](const char *name, json (BlobStore::*call)(const json &)) {
        http.Post(std::string("/fugue/v1/") + name, [&store, send, call](const httplib::Request &req, httplib::Response &res) {
            const json body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.is_object())
                return send(res, gateError("input_invalid", "the body is not a JSON object"));
            send(res, (store.*call)(body));
        });
    };
    keyed("upload_begin", &BlobStore::begin);
    keyed("upload_status", &BlobStore::status);
    keyed("upload_end", &BlobStore::end);
    keyed("upload_cancel", &BlobStore::cancel);
    // The bytes are the body as they are (no base64): a chunk of 32 MB is a 32 MB request.
    http.Post("/fugue/v1/upload_chunk", [&store, send](const httplib::Request &req, httplib::Response &res) {
        send(res, store.chunk(req.get_param_value("id"), req.get_param_value("offset"), req.body));
    });
}

} // namespace fugue_helper
