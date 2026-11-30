#pragma once

// A model sent by Fugue, for a model that has no known source to fetch (#756): the same operations as the input upload (upload.h), with
// `"kind": "model"` and a `name`:
//
//   POST /fugue/v1/upload_begin {"sha256", "size", "kind": "model", "name": "<folder>/<file>"}  -> {"id": "model-<sha256>", "state": "receiving" | "done", "received", "size", "chunk_most"}
//   upload_chunk?id=model-<sha256>&offset=<n>, upload_status, upload_end, upload_cancel: as for inputs, with that id.
//
// What differs from an input: the bytes go to the --cache folder (`<cache>/.parts/up-<sha256>.part`, on the volume of a RunPod pod, so
// the file is moved, not copied), the name follows the fetch rules (a model folder first, a model extension, no `..`), the room comes from
// the cache's quota (the files the cache fetched longest ago go first, while no job runs), and `upload_end` renames the part to
// `<cache>/<name>` only when the size and the sha256 are the ones begun with, then lists it like a fetched file (manifest, evictable).
// A file already at that name is never replaced (fetch_exists); a file of that content already there makes `begin` answer "done".
// Resume works as for inputs: begin again, and the answer says the bytes received. Every request is activity for the pod's idle stop.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "fetch.h"
#include "http_gate.h"
#include "upload.h"
#include "json.hpp"
#include "sha256.h"

namespace fugue_helper {

class ModelUploads : public ModelUploadApi {
public:
    static constexpr const char *kPrefix = "model-";

    explicit ModelUploads(Fetcher &fetcher, uint64_t chunkMost = 32ull << 20, size_t openMost = 2, std::chrono::milliseconds idleSlot = std::chrono::seconds(120))
        : m_fetcher(fetcher), m_chunkMost(chunkMost), m_openMost(openMost), m_idleSlot(idleSlot) {
        // Before room is made for anything: an upload no request has touched for idleSlot gives its promised room back (its part stays).
        m_fetcher.setRoomHook([this] { releaseIdle(); });
    }
    ~ModelUploads() { m_fetcher.setRoomHook({}); }

    bool enabled() const { return m_fetcher.uploadsEnabled(); }
    bool owns(const std::string &id) const override { return id.compare(0, 6, kPrefix) == 0; }

    json begin(const json &body) override {
        if (!enabled())
            return error("fetch_disabled", "this helper has no --cache folder, so it takes no models");
        const std::string sha = digestOf(body.value("sha256", std::string()));
        if (sha.empty())
            return error("input_invalid", "\"sha256\" must be 64 hex digits");
        if (!body.contains("size") || !body["size"].is_number_unsigned() || body["size"].get<uint64_t>() == 0)
            return error("input_invalid", "\"size\" must be a whole number of bytes above 0");
        if (!body.contains("name") || !body["name"].is_string())
            return error("input_invalid", "a model upload needs a \"name\" (\"<folder>/<file>\")");
        const uint64_t size = body["size"].get<uint64_t>();
        const std::string name = body["name"].get<std::string>();
        const std::string id = kPrefix + sha;

        std::shared_ptr<Upload> upload;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (const auto found = m_uploads.find(id); found != m_uploads.end()) {
                if (found->second->size != size || found->second->name != name)
                    return error("input_invalid", "an upload of " + sha + " with another size or name is under way");
                found->second->touched = std::chrono::steady_clock::now();
                return answer(id, "receiving", found->second->received, size);
            }
        }
        uint64_t have = fileBytes(m_fetcher.uploadPart(sha));
        if (have > size) {
            m_fetcher.dropUploadPart(sha);
            have = 0;
        }
        bool done = false;
        uint64_t owed = 0; // the room reserved for what is still to come; every way out of here gives it back or hands it to the upload
        if (const json refused = m_fetcher.checkUpload(name, sha, size, have, done, owed); !refused.is_null())
            return refused;
        if (done)
            return answer(id, "done", size, size);
        upload = std::make_shared<Upload>();
        upload->owed = owed;
        upload->sha = sha;
        upload->name = name;
        upload->size = size;
        std::lock_guard<std::mutex> one(upload->mutex); // a request for this upload waits for the part to be read again
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (const auto found = m_uploads.find(id); found != m_uploads.end()) {
                m_fetcher.releaseOwed(upload->owed);
                return answer(id, "receiving", found->second->received, size); // another begin of the same content came first
            }
            if (m_uploads.size() >= m_openMost && !freeSlot()) {
                m_fetcher.releaseOwed(upload->owed);
                return error("upload_busy", std::to_string(m_uploads.size()) + " uploads are under way; finish or cancel one first");
            }
            upload->touched = std::chrono::steady_clock::now();
            m_uploads[id] = upload;
        }
        // A part of an earlier upload: its bytes are hashed again so the upload goes on from its end.
        if (have > 0 && !hashPart(sha, have, upload->hash)) {
            upload->hash = Sha256();
            m_fetcher.dropUploadPart(sha);
            m_fetcher.reserveMore(upload->owed, have); // its bytes are owed again
            have = 0;
        }
        upload->received = have;
        return answer(id, "receiving", have, size);
    }

    json chunk(const std::string &id, const std::string &offsetText, const std::string &bytes) override {
        if (offsetText.empty() || offsetText.size() > 19 || offsetText.find_first_not_of("0123456789") != std::string::npos)
            return error("input_invalid", "\"offset\" must be a whole number of bytes");
        const uint64_t offset = std::stoull(offsetText);
        if (bytes.empty())
            return error("input_invalid", "a chunk has bytes");
        if (bytes.size() > m_chunkMost)
            return error("upload_too_large", "a chunk is at most " + std::to_string(m_chunkMost) + " bytes");
        const std::shared_ptr<Upload> upload = find(id);
        if (!upload)
            return noUpload(id);
        std::lock_guard<std::mutex> one(upload->mutex);
        if (upload->gone)
            return noUpload(id);
        touch(upload); // before anything that makes room: this upload is not idle
        struct Working { // releaseIdle never looks at an upload whose chunk is in hand (the mutex is this thread's own)
            std::atomic<bool> &flag;
            explicit Working(std::atomic<bool> &f) : flag(f) { flag = true; }
            ~Working() { flag = false; }
        } working(upload->working);
        const uint64_t received = upload->received;
        if (offset != received)
            return error("upload_offset", "the chunk starts at " + std::to_string(offset) + " but " + std::to_string(received) + " bytes are here; go on from there");
        if (received + bytes.size() > upload->size)
            return error("upload_size", "the chunk goes past the " + std::to_string(upload->size) + " bytes begun with");
        if (upload->released) { // it was quiet and gave its room back: it asks for what is still to send
            if (!m_fetcher.reclaimRoom(upload->name, upload->size - received, upload->owed))
                return error("upload_quota", "the room for this upload was given to others while it was quiet; the part is kept, begin again when there is room");
            upload->released = false;
        }
        const fs::path part = m_fetcher.uploadPart(upload->sha);
        if (!appendTo(part, bytes)) {
            std::error_code ec;
            fs::resize_file(part, received, ec); // the bytes received stay what was written whole
            return error("upload_failed", "cannot write the part " + part.string());
        }
        upload->hash.update(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
        upload->received = received + bytes.size();
        m_fetcher.uploadBytes(bytes.size(), upload->owed);
        touch(upload);
        return answer(id, "receiving", upload->received, upload->size, false);
    }

    json status(const json &body) override {
        const std::string id = body.value("id", std::string());
        if (const std::shared_ptr<Upload> upload = find(id))
            return answer(id, "receiving", upload->received, upload->size, false);
        return noUpload(id);
    }

    json end(const json &body) override {
        const std::string id = body.value("id", std::string());
        const std::string asked = body.contains("name") && body["name"].is_string() ? body["name"].get<std::string>() : std::string();
        const std::shared_ptr<Upload> upload = find(id);
        if (!upload) { // ended already (its answer was lost): done only when the file is in place with that content at the very name asked
            const std::string sha = owns(id) ? digestOf(id.substr(6)) : std::string();
            uint64_t size = 0;
            if (!sha.empty() && !asked.empty() && m_fetcher.placedAt(sha, asked, size))
                return {{"id", id}, {"state", "done"}, {"name", asked}, {"size", size}};
            return noUpload(id);
        }
        std::lock_guard<std::mutex> one(upload->mutex); // a begin or an end that comes while it is being placed waits here
        if (upload->gone) { // placed (or refused) by the end that held the mutex before this one
            uint64_t size = 0;
            if (!asked.empty() && m_fetcher.placedAt(upload->sha, asked, size))
                return {{"id", id}, {"state", "done"}, {"name", asked}, {"size", size}};
            return noUpload(id);
        }
        if (!asked.empty() && asked != upload->name)
            return error("input_invalid", "this upload is of " + upload->name + ", not " + asked);
        if (upload->received != upload->size)
            return error("upload_incomplete", std::to_string(upload->received) + " of " + std::to_string(upload->size) + " bytes are here");
        const std::string got = upload->hash.hex();
        const fs::path part = m_fetcher.uploadPart(upload->sha);
        syncFile(part); // on the disk before it is a model a job may read
        if (got != upload->sha || fileBytes(part) != upload->size) {
            drop(upload);
            m_fetcher.dropUploadPart(upload->sha);
            return error("upload_hash_mismatch", "the bytes sent hash to " + got + ", not " + upload->sha + "; the upload is removed, send it again");
        }
        // The upload stays in the map while the file is placed, under its mutex: nothing else starts a second attempt on it.
        const auto failed = m_fetcher.placeUpload(upload->name, upload->sha, upload->size);
        drop(upload);
        if (!failed.first.empty()) {
            // A name taken or a bad name will not pass: the part goes. Anything else (a full disk, a mount) may: the whole part stays, and
            // begin and end again place it without sending a byte.
            if (failed.first == "fetch_exists" || failed.first == "input_invalid" || failed.first == "fetch_other_filesystem")
                m_fetcher.dropUploadPart(upload->sha);
            return error(failed.first, failed.second);
        }
        return {{"id", id}, {"state", "done"}, {"name", upload->name}, {"size", upload->size}};
    }

    json cancel(const json &body) override {
        const std::string id = body.value("id", std::string());
        const std::shared_ptr<Upload> upload = find(id);
        if (!upload) { // none open (it lost its slot, the helper restarted, or the cancel came first): its part, if any, is not wanted
            const std::string sha = owns(id) ? digestOf(id.substr(6)) : std::string();
            if (sha.empty())
                return noUpload(id);
            m_fetcher.dropUploadPart(sha);
            return {{"id", id}, {"state", "cancelled"}};
        }
        std::lock_guard<std::mutex> one(upload->mutex);
        if (!upload->gone) {
            drop(upload);
            m_fetcher.dropUploadPart(upload->sha);
        }
        return {{"id", id}, {"state", "cancelled"}};
    }

private:
    struct Upload {
        std::mutex mutex; // one chunk, or the end, at a time
        std::string sha, name;
        uint64_t size = 0;
        uint64_t owed = 0; // room reserved in the cache for the bytes still to come
        std::atomic<uint64_t> received{0};
        Sha256 hash;
        std::chrono::steady_clock::time_point touched;
        bool gone = false;
        std::atomic<bool> working{false}; // a chunk is being taken
        bool released = false; // its promised room was given back while it was quiet
    };

    static json error(const std::string &code, const std::string &message) { return {{"error", {{"code", code}, {"message", message}}}}; }
    static json noUpload(const std::string &id) {
        std::string shown;
        for (const char c : id.substr(0, 80))
            shown += std::isalnum(static_cast<unsigned char>(c)) || c == '-' ? c : '?';
        return error("input_invalid", "no upload \"" + shown + "\"");
    }
    json answer(const std::string &id, const char *state, uint64_t received, uint64_t size, bool withChunk = true) const {
        json out{{"id", id}, {"state", state}, {"received", received}, {"size", size}};
        if (withChunk)
            out["chunk_most"] = m_chunkMost;
        return out;
    }
    static std::string digestOf(const std::string &text) { return blobDigest(text); }
    static uint64_t fileBytes(const fs::path &path) {
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(path, ec)))
            return 0;
        const uint64_t size = fs::file_size(path, ec);
        return ec ? 0 : size;
    }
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
    static void syncFile(const fs::path &path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return;
        ::fsync(fd);
        ::close(fd);
    }
    bool hashPart(const std::string &sha, uint64_t size, Sha256 &hash) const {
        std::ifstream in(m_fetcher.uploadPart(sha), std::ios::binary);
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
    void releaseIdle() {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();
        for (const auto &[id, upload] : m_uploads) {
            if (upload->working || now - upload->touched < m_idleSlot)
                continue;
            std::unique_lock<std::mutex> one(upload->mutex, std::try_to_lock);
            if (!one.owns_lock() || upload->released)
                continue; // a chunk is being written, or its room is back already
            m_fetcher.releaseOwed(upload->owed);
            upload->released = true;
        }
    }
    std::shared_ptr<Upload> find(const std::string &id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_uploads.find(id);
        return found == m_uploads.end() ? nullptr : found->second;
    }
    void touch(const std::shared_ptr<Upload> &upload) {
        std::lock_guard<std::mutex> lock(m_mutex);
        upload->touched = std::chrono::steady_clock::now();
    }
    // Under m_mutex: the upload idle longest gives up its slot when it has been idle for idleSlot; its part stays to be resumed.
    bool freeSlot() {
        const auto now = std::chrono::steady_clock::now();
        std::shared_ptr<Upload> oldest;
        for (const auto &[id, upload] : m_uploads)
            if (now - upload->touched >= m_idleSlot && (!oldest || upload->touched < oldest->touched))
                oldest = upload;
        if (!oldest)
            return false;
        std::unique_lock<std::mutex> one(oldest->mutex, std::try_to_lock);
        if (!one.owns_lock())
            return false; // a chunk is being written: it is not idle
        oldest->gone = true;
        m_fetcher.releaseOwed(oldest->owed);
        m_uploads.erase(kPrefix + oldest->sha);
        return true;
    }
    void drop(const std::shared_ptr<Upload> &upload) {
        std::lock_guard<std::mutex> lock(m_mutex);
        upload->gone = true;
        m_fetcher.releaseOwed(upload->owed);
        m_uploads.erase(kPrefix + upload->sha);
    }

    Fetcher &m_fetcher;
    uint64_t m_chunkMost;
    size_t m_openMost;
    std::chrono::milliseconds m_idleSlot;
    std::mutex m_mutex;
    std::map<std::string, std::shared_ptr<Upload>> m_uploads; // by id, "model-<sha256>"
};

} // namespace fugue_helper
