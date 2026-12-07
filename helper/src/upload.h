#pragma once

// The blob store of fugue-helper --serve-http (#735): files kept by their sha256, so a job's input names one as
// {"blob": "<sha256>", "format"} instead of carrying it inline as base64 (RunPod's proxy takes about 100 MB a request; a split run's
// conditioning is often more). Blobs come two ways:
//
// 1. The chunked upload, for a file made on Fugue's machine:
//      POST /fugue/v1/upload_begin  {"sha256", "size", "kind"?: "input"}  -> {"id", "state": "receiving" | "done", "received", "size", "chunk_most"}
//      POST /fugue/v1/upload_chunk?id=<id>&offset=<n>   the raw bytes (application/octet-stream), at most chunk_most  -> {"id", "received", "size"}
//      POST /fugue/v1/upload_status {"id"}  -> {"id", "state", "received", "size"}
//      POST /fugue/v1/upload_end    {"id"}  -> {"id", "state": "done", "blob", "size"}
//      POST /fugue/v1/upload_cancel {"id"}  -> {"id", "state": "cancelled"}
// 2. A job's output kept on the host (adopt: a submit with "keep_outputs"), for a result whose next stage runs here too: the result
//    names the blob and Fugue does not download it.
//
//      POST /fugue/v1/blob_keep {"blobs": [sha256, ...], "minutes"?: 30}  -> {"have": [...], "missing": [...]}: which are here, and a lease
//      GET  /fugue/v1/blob/<sha256>  -> the bytes (streamed), for Fugue to take a kept output after all
//
// - "done" from upload_begin: the helper has that content already (a blob of that hash and size), so nothing is sent.
// - The bytes go to `<dir>/.parts/<sha256>.part`, in order: a chunk's offset must be the bytes received so far (else upload_offset, and
//   upload_status says where to go on). The part is hashed as it grows; upload_end renames it to `<dir>/<sha256>` only when the size and
//   the sha256 are the ones begun with (else it is removed: upload_hash_mismatch). A partial upload is never a blob.
// - Resume: the id is the sha256, so a client that lost its connection, or a helper that restarted, takes up where the part ends
//   (upload_begin again answers the bytes received). An upload that no request has touched for `idleSlot` (2 minutes) gives its slot
//   to a new one when all `openMost` are taken; its part stays, and a later upload_begin resumes it.
// - Quota: the blobs and parts together stay under `maxBytes` and leave `reserve` free on the disk. Room is made at upload_begin and
//   adopt, for the whole size, by removing first the parts no upload under way owns (oldest first), then the blobs used longest ago that
//   no queued or running job holds (acquire/release) and no lease keeps (a kept output is leased for 30 minutes, blob_keep renews).
//   Only files this store named (64 hex digits, and parts) are ever removed.
// - A part that no request has touched for a day is removed (an hour for one found when the helper starts).
// - `kind` is "input" (a job's input), or "model": a model for the fetch cache, which model_upload.h takes (#756); a helper with no `--cache`
//   refuses it.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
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
    std::chrono::seconds idleSlot{120};            // an upload untouched this long gives its slot to a new one (its part stays)
    std::chrono::minutes keptLease{30};            // how long a kept output is safe from eviction, unless blob_keep renews it
    std::chrono::minutes uploadLease{15};          // how long an uploaded blob is safe, for the submit that names it to come
    std::chrono::minutes leaseMost{24 * 60};       // the longest lease blob_keep gives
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

// Hashes the first `size` bytes of a file into `hash`; `done` counts the bytes hashed so far and `cancel` stops it. False when the file is
// shorter, unreadable or cancelled.
inline bool hashFilePrefix(const fs::path &path, uint64_t size, Sha256 &hash, std::atomic<uint64_t> *done = nullptr, const std::atomic<bool> *cancel = nullptr) {
    std::ifstream in(path, std::ios::binary);
    std::vector<char> buffer(4u << 20);
    uint64_t left = size;
    while (left > 0 && in) {
        if (cancel && cancel->load())
            return false;
        in.read(buffer.data(), static_cast<std::streamsize>(std::min<uint64_t>(left, buffer.size())));
        const auto got = static_cast<uint64_t>(in.gcount());
        hash.update(reinterpret_cast<const unsigned char *>(buffer.data()), got);
        left -= got;
        if (done)
            *done += got;
    }
    return left == 0;
}

// The hash of a part kept from an earlier upload, taken in the background: a begin that has to read many GB again would pass the
// RunPod proxy's limit of about 100 s a request. A begin asks `poll`, which starts the read (the first ask never answers at once) and says
// "hashing" until it has ended; `take` then hands the hash over, once, to exactly one caller. The client asks again after a short wait.
// A finished result nobody asks for within kKept is dropped, and its thread joined.
class PartHasher {
public:
    enum class State { Hashing, Ready, Failed };

    PartHasher() = default;
    PartHasher(const PartHasher &) = delete;
    PartHasher &operator=(const PartHasher &) = delete;
    ~PartHasher() {
        std::vector<Entry> all;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto &[key, entry] : m_entries)
                all.push_back(std::move(entry));
            m_entries.clear();
        }
        for (Entry &entry : all)
            end(entry);
    }

    // The first `size` bytes of `path`, under `key`: starts the read when none is under way for that size (one for another size is dropped).
    // Hashing: still being read (`hashed` bytes so far). Ready: it was read whole, `take` it. Failed: the file was not whole or not readable
    // (said once; the entry is gone).
    State poll(const std::string &key, const fs::path &path, uint64_t size, uint64_t &hashed) {
        std::vector<Entry> gone;
        State state = State::Hashing;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            reap(gone);
            auto found = m_entries.find(key);
            if (found != m_entries.end() && (found->second.job->size != size || found->second.job->outcome == Outcome::Cancelled)) {
                gone.push_back(std::move(found->second));
                m_entries.erase(found);
                found = m_entries.end();
            }
            if (found == m_entries.end()) {
                Entry entry;
                entry.job = std::make_shared<Job>();
                entry.job->size = size;
                entry.thread = std::thread([job = entry.job, path] {
                    const bool ok = hashFilePrefix(path, job->size, job->hash, &job->done, &job->cancel);
                    job->outcome = job->cancel ? Outcome::Cancelled : ok ? Outcome::Ok : Outcome::Failed;
                });
                entry.used = std::chrono::steady_clock::now();
                m_entries.emplace(key, std::move(entry));
                hashed = 0;
            } else {
                found->second.used = std::chrono::steady_clock::now();
                const Outcome outcome = found->second.job->outcome;
                hashed = std::min<uint64_t>(found->second.job->done.load(), size);
                if (outcome == Outcome::Ok) {
                    state = State::Ready;
                } else if (outcome == Outcome::Failed) {
                    state = State::Failed;
                    gone.push_back(std::move(found->second));
                    m_entries.erase(found);
                }
            }
        }
        for (Entry &entry : gone)
            end(entry);
        return state;
    }
    // The hash of a read that is Ready, for one caller: the entry is removed in the same step, so a second `take` finds nothing (false).
    bool take(const std::string &key, uint64_t size, Sha256 &hash) {
        Entry entry;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto found = m_entries.find(key);
            if (found == m_entries.end() || found->second.job->size != size || found->second.job->outcome != Outcome::Ok)
                return false;
            entry = std::move(found->second);
            m_entries.erase(found);
        }
        hash = std::move(entry.job->hash);
        end(entry);
        return true;
    }
    // A hash taken and not used (the begin that took it was refused): kept for the next begin of the same part.
    void put(const std::string &key, uint64_t size, Sha256 &&hash) {
        Entry entry;
        entry.job = std::make_shared<Job>();
        entry.job->size = size;
        entry.job->done = size;
        entry.job->hash = std::move(hash);
        entry.job->outcome = Outcome::Ok;
        entry.used = std::chrono::steady_clock::now();
        std::vector<Entry> gone;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            reap(gone);
            auto old = m_entries.find(key);
            if (old != m_entries.end()) {
                gone.push_back(std::move(old->second));
                m_entries.erase(old);
            }
            m_entries.emplace(key, std::move(entry));
        }
        for (Entry &each : gone)
            end(each);
    }
    // A read is under way or kept for `key`.
    bool has(const std::string &key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_entries.count(key) > 0;
    }
    // The read for `key` is not wanted (its upload began, ended or was cancelled, or its part was removed).
    void forget(const std::string &key) {
        Entry entry;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto found = m_entries.find(key);
            if (found == m_entries.end())
                return;
            entry = std::move(found->second);
            m_entries.erase(found);
        }
        end(entry);
    }

private:
    static constexpr std::chrono::minutes kKept{5};
    enum class Outcome { Running, Ok, Failed, Cancelled };
    struct Job {
        uint64_t size = 0;
        std::atomic<uint64_t> done{0};
        std::atomic<bool> cancel{false};
        std::atomic<Outcome> outcome{Outcome::Running};
        Sha256 hash; // written by the thread before `outcome` is set
    };
    struct Entry {
        std::shared_ptr<Job> job;
        std::thread thread;
        std::chrono::steady_clock::time_point used;
    };
    // Under m_mutex: the finished entries nobody has asked for lately are moved to `gone`, to be joined after the lock is let go.
    void reap(std::vector<Entry> &gone) {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = m_entries.begin(); it != m_entries.end();) {
            if (it->second.job->outcome != Outcome::Running && now - it->second.used > kKept) {
                gone.push_back(std::move(it->second));
                it = m_entries.erase(it);
            } else {
                ++it;
            }
        }
    }
    static void end(Entry &entry) {
        if (!entry.job)
            return;
        entry.job->cancel = true;
        if (entry.thread.joinable())
            entry.thread.join();
    }

    std::mutex m_mutex;
    std::map<std::string, Entry> m_entries;
};

// The model uploads (model_upload.h), which the same routes serve for `"kind": "model"` and the ids that start with "model-".
class ModelUploadApi {
public:
    virtual ~ModelUploadApi() = default;
    virtual bool owns(const std::string &id) const = 0;
    // A chunk for `id` has reached the door and its body is not read yet: the upload is not idle.
    virtual void arriving(const std::string &id) = 0;
    virtual json begin(const json &body) = 0;
    virtual json chunk(const std::string &id, const std::string &offset, const std::string &bytes) = 0;
    virtual json status(const json &body) = 0;
    virtual json end(const json &body) = 0;
    virtual json cancel(const json &body) = 0;
};

class BlobStore {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit BlobStore(BlobConfig config, Clock clock = [] { return std::chrono::steady_clock::now(); })
        : m_config(std::move(config)), m_clock(std::move(clock)) {
        if (m_config.dir.empty())
            return;
        std::error_code ec;
        m_config.dir = fs::absolute(m_config.dir).lexically_normal();
        fs::create_directories(m_config.dir / ".parts", ec);
        m_ok = !ec && fs::is_directory(m_config.dir / ".parts", ec);
        if (!m_ok)
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        sweep(std::chrono::hours(1)); // before counting: what it removes is not counted
        for (fs::directory_iterator it(m_config.dir, ec), end; !ec && it != end; it.increment(ec))
            if (ours(it->path()))
                m_used += fileSize(it->path());
        for (fs::directory_iterator it(m_config.dir / ".parts", ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".part" || it->path().extension() == ".tmp")
                m_used += fileSize(it->path());
    }

    bool enabled() const { return m_ok; }
    const fs::path &dir() const { return m_config.dir; }
    uint64_t chunkMost() const { return m_config.chunkMost; }

    // An upload is under way: one a request touched within idleSlot (one left longer has given up its claim to a slot, so it holds
    // nothing up either).
    bool receiving() {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = m_clock();
        for (const auto &[sha, upload] : m_uploads)
            if (now - upload->touched < m_config.idleSlot)
                return true;
        return false;
    }

    // For describe and the tests: the store's numbers.
    json info() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return {{"used_bytes", m_used}, {"free_bytes", freeBytes()}, {"quota_bytes", m_config.maxBytes ? json(m_config.maxBytes) : json()},
                {"chunk_most", m_config.chunkMost}};
    }

    json begin(const json &body) {
        const std::optional<std::string> given = text(body, "sha256");
        const std::string sha = given ? blobDigest(*given) : std::string();
        if (sha.empty())
            return error("input_invalid", "\"sha256\" must be 64 hex digits");
        if (!body.contains("size") || !body["size"].is_number_unsigned() || body["size"].get<uint64_t>() == 0)
            return error("input_invalid", "\"size\" must be a whole number of bytes above 0");
        const uint64_t size = body["size"].get<uint64_t>();
        const std::optional<std::string> kind = body.contains("kind") ? text(body, "kind") : std::optional<std::string>("input");
        if (kind && *kind == "model")
            return error("fetch_disabled", "this helper has no --cache folder, so it takes no models");
        if (!kind || *kind != "input")
            return error("input_invalid", "\"kind\" is \"input\"");
        if (m_config.maxBytes && size > m_config.maxBytes)
            return error("upload_quota", "the file is " + std::to_string(size) + " bytes and the upload store's quota is " + std::to_string(m_config.maxBytes));
        const fs::path part = partPath(sha);
        for (int pass = 0;; ++pass) {
            uint64_t have = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                sweep(m_config.stale);
                if (const json answer = existing(sha, size); !answer.is_null())
                    return answer;
                have = fileSize(part);
                if (have > size) {
                    removeFile(part);
                    have = 0;
                }
            }
            // A part of an earlier upload (the helper restarted, or the upload lost its slot): its bytes are hashed again, in the background
            // (a part of many GB takes longer than a request may), so the upload goes on from its end.
            auto upload = std::make_shared<Upload>();
            upload->sha = sha;
            upload->size = size;
            if (have == 0) {
                m_hasher.forget(sha);
            } else {
                uint64_t hashed = 0;
                const PartHasher::State state = m_hasher.poll(sha, part, have, hashed);
                if (state == PartHasher::State::Failed) { // not readable whole: it is not trusted, and goes (else the next pass reads it again)
                    upload->hash = Sha256();
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        removeFile(part);
                    }
                    have = 0;
                } else if (state == PartHasher::State::Hashing || !m_hasher.take(sha, have, upload->hash)) {
                    return {{"id", sha}, {"state", "hashing"}, {"received", 0}, {"hashed", hashed}, {"size", size}};
                }
            }
            std::lock_guard<std::mutex> lock(m_mutex);
            if (const json answer = existing(sha, size); !answer.is_null())
                return answer; // another begin of the same content came first
            if (fileSize(part) != have) {
                if (pass < 2)
                    continue; // the part changed meanwhile: look again
                return error("upload_busy", "the part of " + sha + " is changing; try again");
            }
            if (m_uploads.size() >= m_config.openMost && !freeSlot())
                return error("upload_busy", std::to_string(m_uploads.size()) + " uploads are under way; finish or cancel one first");
            if (have == 0)
                removeFile(part);
            upload->received = have;
            upload->touched = m_clock();
            if (!makeRoom(size - have))
                return error("upload_quota", "no room for " + std::to_string(size - have) + " more bytes in the upload store (" + std::to_string(freeBytes()) +
                                                 " free; the blobs that jobs use are kept)");
            m_reserved += size - have;
            m_uploads[sha] = upload;
            return {{"id", sha}, {"state", "receiving"}, {"received", have}, {"size", size}, {"chunk_most", m_config.chunkMost}};
        }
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
        if (!appendTo(part, bytes)) {
            std::error_code ec;
            fs::resize_file(part, received, ec); // the bytes received stay what was written whole
            return error("upload_failed", "cannot write the part " + part.string());
        }
        upload->hash.update(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
        upload->received = received + bytes.size();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_used += bytes.size();
        if (!upload->gone) // an upload that lost its slot meanwhile owes nothing: its reservation went with it
            m_reserved -= std::min<uint64_t>(m_reserved, bytes.size());
        upload->touched = m_clock();
        return {{"id", id}, {"received", upload->received.load()}, {"size", upload->size}};
    }

    // A chunk for `id` has reached the door, before its body is read (a 32 MB chunk on a slow line takes minutes): the upload is not idle.
    void arriving(const std::string &id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (const auto found = m_uploads.find(id); found != m_uploads.end())
            found->second->touched = m_clock();
    }

    json status(const json &body) {
        const std::optional<std::string> id = text(body, "id");
        if (!id)
            return error("input_invalid", "\"id\" is a string");
        std::lock_guard<std::mutex> lock(m_mutex);
        if (const auto found = m_uploads.find(*id); found != m_uploads.end())
            return {{"id", *id}, {"state", "receiving"}, {"received", found->second->received.load()}, {"size", found->second->size}};
        const std::string sha = blobDigest(*id);
        if (!sha.empty()) {
            const uint64_t size = fileSize(blobPath(sha));
            if (size > 0)
                return {{"id", *id}, {"state", "done"}, {"received", size}, {"size", size}};
        }
        return noUpload(*id);
    }

    json end(const json &body) {
        const std::optional<std::string> id = text(body, "id");
        if (!id)
            return error("input_invalid", "\"id\" is a string");
        std::shared_ptr<Upload> upload = find(*id);
        if (!upload) {
            std::lock_guard<std::mutex> lock(m_mutex);
            const std::string sha = blobDigest(*id);
            if (!sha.empty() && fileSize(blobPath(sha)) > 0) // ended already (its reply was lost)
                return {{"id", *id}, {"state", "done"}, {"blob", sha}, {"size", fileSize(blobPath(sha))}};
            return noUpload(*id);
        }
        std::lock_guard<std::mutex> one(upload->mutex);
        if (upload->gone)
            return noUpload(*id);
        if (upload->received != upload->size)
            return error("upload_incomplete", std::to_string(upload->received) + " of " + std::to_string(upload->size) + " bytes are here");
        const fs::path part = partPath(upload->sha);
        const std::string got = upload->hash.hex();
        const bool synced = syncFile(part); // on the disk before it is a blob a job may read
        std::lock_guard<std::mutex> lock(m_mutex);
        drop(upload);
        if (got != upload->sha || fileSize(part) != upload->size) {
            removeFile(part);
            return error("upload_hash_mismatch", "the bytes sent hash to " + got + ", not " + upload->sha + "; the upload is removed, send it again");
        }
        std::error_code ec;
        if (synced)
            fs::rename(part, blobPath(upload->sha), ec);
        if (!synced || ec) {
            removeFile(part);
            return error("upload_failed", "cannot put the blob in place" + (ec ? ": " + ec.message() : std::string()));
        }
        syncFile(m_config.dir); // the rename itself on the disk
        touch(blobPath(upload->sha));
        // Kept until the submit that names it comes (a slow second file must not push it out): a job holds it from there.
        lease(upload->sha, m_config.uploadLease);
        return {{"id", *id}, {"state", "done"}, {"blob", upload->sha}, {"size", upload->size}};
    }

    json cancel(const json &body) {
        const std::optional<std::string> id = text(body, "id");
        if (!id)
            return error("input_invalid", "\"id\" is a string");
        m_hasher.forget(*id); // a read of its kept part is not wanted either (joined here, outside the store's lock)
        std::shared_ptr<Upload> upload = find(*id);
        if (!upload)
            return noUpload(*id);
        std::lock_guard<std::mutex> one(upload->mutex);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!upload->gone) {
            drop(upload);
            removeFile(partPath(upload->sha));
        }
        return {{"id", *id}, {"state", "cancelled"}};
    }

    // blob_keep: which of the blobs are here, and each of those leased for `minutes` (30 by default), so it is not evicted before the
    // next stage that names it asks for it.
    json keep(const json &body) {
        if (!body.contains("blobs") || !body["blobs"].is_array() || body["blobs"].size() > 256)
            return error("input_invalid", "\"blobs\" is a list of at most 256 sha256");
        int64_t minutes = m_config.keptLease.count();
        if (body.contains("minutes")) {
            if (!body["minutes"].is_number_integer() || body["minutes"].get<int64_t>() < 0)
                return error("input_invalid", "\"minutes\" is a whole number");
            minutes = std::min<int64_t>(body["minutes"].get<int64_t>(), m_config.leaseMost.count());
        }
        json have = json::array(), missing = json::array();
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const json &each : body["blobs"]) {
            const std::string sha = each.is_string() ? blobDigest(each.get<std::string>()) : std::string();
            if (sha.empty())
                return error("input_invalid", "\"blobs\" is a list of sha256");
            if (fileSize(blobPath(sha)) == 0) {
                missing.push_back(sha);
                continue;
            }
            have.push_back(sha);
            lease(sha, std::chrono::minutes(minutes));
        }
        return {{"have", have}, {"missing", missing}};
    }

    // The file of a blob, for GET /fugue/v1/blob/<sha>; empty when there is none.
    std::string blobFile(const std::string &digest) {
        const std::string sha = blobDigest(digest);
        if (sha.empty() || !m_ok)
            return {};
        std::lock_guard<std::mutex> lock(m_mutex);
        const fs::path path = blobPath(sha);
        if (fileSize(path) == 0)
            return {};
        touch(path);
        return path.string();
    }

    // A job's output that its next stage reads on this host too ("keep_outputs"): kept as a blob, leased for keptLease, so the result
    // names the blob and Fugue sends it back by reference instead of downloading it. Linked into the store, or copied (and hashed as it
    // is copied) when the work dir is on another file system. On the job's worker thread, never in a request. The sha256, or empty
    // when it was not kept (no room, unreadable).
    std::string adopt(const fs::path &file) {
        const uint64_t size = fileSize(file);
        if (!m_ok || size == 0 || (m_config.maxBytes && size > m_config.maxBytes))
            return {};
        std::string temp;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!makeRoom(size))
                return {};
            m_reserved += size;
            temp = (m_config.dir / ".parts" / ("adopt-" + std::to_string(::getpid()) + "-" + std::to_string(++m_adopted) + ".tmp")).string();
            m_adopting.insert(fs::path(temp).filename().string()); // not an orphan while it is written
        }
        std::string sha;
        std::error_code ec;
        fs::create_hard_link(file, temp, ec);
        if (!ec) {
            Sha256 hash;
            if (hashInto(temp, size, hash))
                sha = hash.hex();
        } else {
            sha = copyHashing(file, temp, size);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_reserved -= std::min<uint64_t>(m_reserved, size);
        m_adopting.erase(fs::path(temp).filename().string());
        if (!sha.empty() && fileSize(blobPath(sha)) == size) { // that content is here already
            fs::remove(temp, ec);
        } else if (sha.empty() || fileSize(temp) != size || (fs::rename(temp, blobPath(sha), ec), ec)) {
            fs::remove(temp, ec);
            return {};
        } else {
            m_used += size;
            syncFile(m_config.dir);
        }
        touch(blobPath(sha));
        lease(sha, m_config.keptLease);
        return sha;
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
        bool gone = false; // ended, cancelled, swept or out of its slot: a request that waited for the mutex finds it over
    };

    static json error(const std::string &code, const std::string &message) { return {{"error", {{"code", code}, {"message", message}}}}; }
    static json noUpload(const std::string &id) {
        std::string shown;
        for (const char c : id.substr(0, 80))
            shown += std::isalnum(static_cast<unsigned char>(c)) ? c : '?';
        return error("input_invalid", "no upload \"" + shown + "\"");
    }
    // A string field of a request; nullopt when it is missing or of another type.
    static std::optional<std::string> text(const json &body, const char *key) {
        if (!body.contains(key) || !body[key].is_string())
            return std::nullopt;
        return body[key].get<std::string>();
    }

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

    // Appends to a part that is a regular file of the store (never through a link: O_NOFOLLOW).
    static bool appendTo(const fs::path &part, const std::string &bytes) {
        const int fd = ::open(part.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0)
            return false;
        size_t done = 0;
        while (done < bytes.size()) {
            const ssize_t wrote = ::write(fd, bytes.data() + done, bytes.size() - done);
            if (wrote < 0 && errno == EINTR)
                continue;
            if (wrote <= 0)
                break;
            done += static_cast<size_t>(wrote);
        }
        return ::close(fd) == 0 && done == bytes.size();
    }
    static bool syncFile(const fs::path &path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return false;
        const bool ok = ::fsync(fd) == 0;
        return ::close(fd) == 0 && ok;
    }
    // Copies `from` to `to` (a new file), hashing the bytes as they go: the sha256, or empty on a failure.
    static std::string copyHashing(const fs::path &from, const fs::path &to, uint64_t size) {
        std::ifstream in(from, std::ios::binary);
        const int fd = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (!in || fd < 0) {
            if (fd >= 0)
                ::close(fd);
            return {};
        }
        Sha256 hash;
        std::vector<char> buffer(4u << 20);
        uint64_t copied = 0;
        bool ok = true;
        while (ok && in) {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto got = static_cast<size_t>(in.gcount());
            hash.update(reinterpret_cast<const unsigned char *>(buffer.data()), got);
            for (size_t done = 0; ok && done < got;) {
                const ssize_t wrote = ::write(fd, buffer.data() + done, got - done);
                if (wrote < 0 && errno == EINTR)
                    continue;
                ok = wrote > 0;
                done += ok ? static_cast<size_t>(wrote) : 0;
            }
            copied += got;
        }
        ok = ok && ::fsync(fd) == 0;
        ok = ::close(fd) == 0 && ok;
        return ok && copied == size ? hash.hex() : std::string();
    }

    std::shared_ptr<Upload> find(const std::string &id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_uploads.find(id);
        return found == m_uploads.end() ? nullptr : found->second;
    }

    // Under m_mutex: the answer for content that is a blob or an upload under way already; null when it is neither.
    json existing(const std::string &sha, uint64_t size) {
        if (fileSize(blobPath(sha)) == size) {
            touch(blobPath(sha));
            return {{"id", sha}, {"state", "done"}, {"received", size}, {"size", size}, {"chunk_most", m_config.chunkMost}};
        }
        if (const auto found = m_uploads.find(sha); found != m_uploads.end()) {
            if (found->second->size != size)
                return error("input_invalid", "an upload of " + sha + " with another size (" + std::to_string(found->second->size) + ") is under way");
            found->second->touched = m_clock();
            return {{"id", sha}, {"state", "receiving"}, {"received", found->second->received.load()}, {"size", size}, {"chunk_most", m_config.chunkMost}};
        }
        return nullptr;
    }

    // Under m_mutex: the upload idle longest gives up its slot when it has been idle for idleSlot; its part stays to be resumed.
    bool freeSlot() {
        const auto now = m_clock();
        std::shared_ptr<Upload> oldest;
        for (const auto &[sha, upload] : m_uploads)
            if (now - upload->touched >= m_config.idleSlot && (!oldest || upload->touched < oldest->touched))
                oldest = upload;
        if (!oldest)
            return false;
        std::unique_lock<std::mutex> one(oldest->mutex, std::try_to_lock);
        if (!one.owns_lock())
            return false; // a chunk is being written: it is not idle
        drop(oldest);
        return true;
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

    static bool hashInto(const fs::path &path, uint64_t size, Sha256 &hash) { return hashFilePrefix(path, size, hash); }

    // Under m_mutex: a blob is safe from eviction until at least `time` from now.
    void lease(const std::string &sha, std::chrono::minutes time) {
        const auto now = m_clock();
        for (auto it = m_leases.begin(); it != m_leases.end();) // the ended ones go (a lease is short: the map stays small)
            it = it->second <= now ? m_leases.erase(it) : std::next(it);
        const auto until = now + time;
        auto &held = m_leases[sha];
        held = std::max(held, until);
    }
    bool leased(const std::string &sha) {
        const auto found = m_leases.find(sha);
        if (found == m_leases.end())
            return false;
        if (found->second > m_clock())
            return true;
        m_leases.erase(found);
        return false;
    }

    // Under m_mutex: uploads no request has touched for `age`, and parts of none, are removed.
    void sweep(std::chrono::seconds age) {
        const auto now = m_clock();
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
        for (const auto &[when, path] : orphanParts())
            if (fs::file_time_type::clock::now() - when > age)
                removeFile(path);
    }

    // Under m_mutex: the parts no upload under way owns (a lost slot, a restart, a failed adopt), oldest first.
    std::vector<std::pair<fs::file_time_type, fs::path>> orphanParts() const {
        std::vector<std::pair<fs::file_time_type, fs::path>> parts;
        std::error_code ec;
        for (fs::directory_iterator it(m_config.dir / ".parts", ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path path = it->path();
            std::error_code e2;
            const std::string name = path.filename().string();
            const bool part = (path.extension() == ".part" && !blobDigest(path.stem().string()).empty() && !m_uploads.count(path.stem().string())) ||
                              (name.compare(0, 6, "adopt-") == 0 && path.extension() == ".tmp" && !m_adopting.count(name)); // a crash mid-adopt
            const auto when = fs::last_write_time(path, e2);
            if (part && !e2 && fs::is_regular_file(fs::symlink_status(path, e2)))
                parts.emplace_back(when, path);
        }
        std::sort(parts.begin(), parts.end());
        return parts;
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

    // Under m_mutex: makes `need` bytes fit by removing the parts no upload owns (oldest first), then the blobs used longest ago that no
    // job holds and no lease keeps. False when it cannot.
    bool makeRoom(uint64_t need) {
        if (freeBytes() >= need)
            return true;
        for (const auto &[when, path] : orphanParts()) {
            if (freeBytes() >= need)
                return true;
            removeFile(path);
        }
        std::vector<std::pair<fs::file_time_type, fs::path>> blobs;
        std::error_code ec;
        for (fs::directory_iterator it(m_config.dir, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path path = it->path();
            const std::string name = path.filename().string();
            std::error_code e2;
            if (ours(path) && !m_held.count(name) && !leased(name))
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
    Clock m_clock;
    bool m_ok = false;
    std::mutex m_mutex;
    PartHasher m_hasher; // the parts of earlier uploads read again for begin
    std::map<std::string, std::shared_ptr<Upload>> m_uploads; // by id, the sha256
    std::map<std::string, int> m_held;                         // blobs the jobs hold, by sha256
    std::map<std::string, std::chrono::steady_clock::time_point> m_leases; // kept outputs, safe from eviction until then
    uint64_t m_used = 0;                                        // bytes of blobs and parts on disk
    uint64_t m_reserved = 0;                                    // bytes the uploads under way (and adopts) have still to write
    uint64_t m_adopted = 0;                                     // names the adopts' temporary files
    std::set<std::string> m_adopting;                           // the temporary files of the adopts under way
};

// What the gate tells when a chunk arrives (keyedGate's `chunkArrived`): the upload of that id, input or model, is touched.
inline std::function<void(const std::string &)> chunkArrival(BlobStore &store, ModelUploadApi *models = nullptr) {
    return [&store, models](const std::string &id) {
        if (models && models->owns(id))
            models->arriving(id);
        else
            store.arriving(id);
    };
}

// The blob operations on the helper's server (after keyedGate). The answers are the store's; an error's HTTP status follows its code.
// `models`: where the model uploads go (null: refused, as a helper without a cache says).
inline void installUploadRoutes(httplib::Server &http, BlobStore &store, ModelUploadApi *models = nullptr) {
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
    const auto keyed = [&http, &store, models, send](const char *name, json (BlobStore::*call)(const json &), json (ModelUploadApi::*modelCall)(const json &)) {
        http.Post(std::string("/fugue/v1/") + name, [&store, models, send, call, modelCall](const httplib::Request &req, httplib::Response &res) {
            const json body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.is_object())
                return send(res, gateError("input_invalid", "the body is not a JSON object"));
            const bool forModels = models && modelCall &&
                                   ((body.contains("kind") && body["kind"].is_string() && body["kind"].get<std::string>() == "model") ||
                                    (body.contains("id") && body["id"].is_string() && models->owns(body["id"].get<std::string>())));
            send(res, forModels ? (models->*modelCall)(body) : (store.*call)(body));
        });
    };
    keyed("upload_begin", &BlobStore::begin, &ModelUploadApi::begin);
    keyed("upload_status", &BlobStore::status, &ModelUploadApi::status);
    keyed("upload_end", &BlobStore::end, &ModelUploadApi::end);
    keyed("upload_cancel", &BlobStore::cancel, &ModelUploadApi::cancel);
    keyed("blob_keep", &BlobStore::keep, nullptr);
    // The bytes are the body as they are (no base64): a chunk of 32 MB is a 32 MB request.
    http.Post("/fugue/v1/upload_chunk", [&store, models, send](const httplib::Request &req, httplib::Response &res) {
        const std::string id = req.get_param_value("id");
        send(res, models && models->owns(id) ? models->chunk(id, req.get_param_value("offset"), req.body) : store.chunk(id, req.get_param_value("offset"), req.body));
    });
    // A blob's bytes, streamed from its file (a kept output can be larger than a reply held in memory should be).
    http.Get(R"(/fugue/v1/blob/([0-9a-fA-F]{64}))", [&store, send](const httplib::Request &req, httplib::Response &res) {
        const std::string path = store.blobFile(req.matches[1].str());
        auto in = std::make_shared<std::ifstream>(path, std::ios::binary);
        std::error_code ec;
        const uint64_t size = path.empty() ? 0 : fs::file_size(path, ec);
        if (path.empty() || !*in || ec)
            return send(res, gateError("input_invalid", "no upload \"" + req.matches[1].str() + "\" here"));
        res.set_content_provider(size, "application/octet-stream", [in](size_t offset, size_t length, httplib::DataSink &sink) {
            std::vector<char> buffer(std::min<size_t>(length, 1u << 20));
            in->seekg(static_cast<std::streamoff>(offset));
            in->read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto got = static_cast<size_t>(in->gcount());
            return got > 0 && sink.write(buffer.data(), got);
        });
    });
}

} // namespace fugue_helper
