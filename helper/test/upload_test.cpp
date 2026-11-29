// The chunked upload (helper/src/upload.h) behind the helper's own door (http_gate.h), on a loopback server: no engine, no network
// beyond loopback. The store is a temporary folder; quotas are a few KB.
// Run: cmake --build build-helper-<backend> --target fugue-helper-upload-test && ctest --test-dir build-helper-<backend>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <unistd.h>

#include "httplib.h"

#include "http_gate.h"
#include "runpod_idle.h"
#include "sha256.h"
#include "upload.h"

using namespace fugue_helper;
namespace fs = std::filesystem;
using std::chrono::minutes;
using std::chrono::steady_clock;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

const std::string kKey = "upload-test-key-0123456789abcdef";

std::string shaOf(const std::string &bytes) {
    Sha256 hash;
    hash.update(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
    return hash.hex();
}

std::string bytesOf(size_t size, char seed) {
    std::string out(size, '\0');
    for (size_t i = 0; i < size; ++i)
        out[i] = static_cast<char>(seed + i * 7 + i / 251);
    return out;
}

std::string readAll(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The helper's server with its door and the upload routes, on a free loopback port.
struct Helper {
    BlobStore store;
    httplib::Server server;
    std::thread thread;
    int port = 0;

    Helper(BlobConfig config, IdleStop *idle = nullptr) : store(std::move(config)) {
        server.set_pre_routing_handler(keyedGate(kKey, idle, store.chunkMost()));
        installUploadRoutes(server, store);
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~Helper() {
        server.stop();
        thread.join();
    }

    // A plain http client (no TLS one is made) with the key, when there is one.
    void keyed(httplib::ClientImpl &client, const std::string &key) const {
        if (!key.empty())
            client.set_bearer_token_auth(key);
    }
    // A JSON operation: {status, body}.
    std::pair<int, json> post(const std::string &op, const json &body, const std::string &key = kKey) const {
        httplib::ClientImpl c("127.0.0.1", port);
        keyed(c, key);
        const auto res = c.Post("/fugue/v1/" + op, body.dump(), "application/json");
        if (!res)
            return {0, json()};
        return {res->status, json::parse(res->body, nullptr, false)};
    }
    std::pair<int, json> chunk(const std::string &id, uint64_t offset, const std::string &bytes) const {
        httplib::ClientImpl c("127.0.0.1", port);
        keyed(c, kKey);
        const auto res = c.Post("/fugue/v1/upload_chunk?id=" + id + "&offset=" + std::to_string(offset), bytes, "application/octet-stream");
        if (!res)
            return {0, json()};
        return {res->status, json::parse(res->body, nullptr, false)};
    }
    // begin, every chunk of `size` bytes, end: the end's answer.
    std::pair<int, json> send(const std::string &bytes, size_t chunkSize, const std::string &sha = {}) const {
        const auto begun = post("upload_begin", {{"sha256", sha.empty() ? shaOf(bytes) : sha}, {"size", bytes.size()}});
        if (begun.first != 200)
            return begun;
        const std::string id = begun.second.value("id", "");
        if (begun.second.value("state", "") == "done")
            return begun;
        for (size_t at = begun.second.value("received", size_t(0)); at < bytes.size(); at += chunkSize)
            if (const auto sent = chunk(id, at, bytes.substr(at, chunkSize)); sent.first != 200)
                return sent;
        return post("upload_end", {{"id", id}});
    }
};

std::string code(const json &body) { return body.is_object() && body.contains("error") ? body["error"].value("code", "") : std::string(); }

struct TempDir {
    fs::path path;
    TempDir() {
        std::string pattern = (fs::temp_directory_path() / "fugue-upload-test-XXXXXX").string();
        path = ::mkdtemp(pattern.data());
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

BlobConfig config(const fs::path &dir, uint64_t quota = 1u << 20) {
    BlobConfig made;
    made.dir = dir;
    made.maxBytes = quota;
    made.reserveBytes = 0;
    made.chunkMost = 4096;
    return made;
}

} // namespace

int main() {
    {
        TempDir dir;
        Helper helper(config(dir.path));
        const std::string bytes = bytesOf(10000, 'a');
        const std::string sha = shaOf(bytes);
        const auto begun = helper.post("upload_begin", {{"sha256", "sha256:" + sha}, {"size", bytes.size()}});
        expect(begun.first == 200 && begun.second.value("id", "") == sha && begun.second.value("state", "") == "receiving" &&
                   begun.second.value("received", 1) == 0 && begun.second.value("chunk_most", 0) == 4096,
               "upload_begin answers the id, nothing received and the largest chunk");
        expect(helper.chunk(sha, 0, bytes.substr(0, 4096)).second.value("received", 0) == 4096, "a chunk is taken");
        expect(helper.post("upload_end", {{"id", sha}}).second.value("error", json()).value("code", "") == "upload_incomplete",
               "an end before every byte is here is refused");
        expect(helper.store.acquire(sha).empty(), "a partial upload is never a blob");
        helper.chunk(sha, 4096, bytes.substr(4096, 4096));
        helper.chunk(sha, 8192, bytes.substr(8192));
        const auto ended = helper.post("upload_end", {{"id", sha}});
        expect(ended.first == 200 && ended.second.value("blob", "") == sha && ended.second.value("size", 0) == 10000, "upload_end with the right hash makes the blob");
        const std::string path = helper.store.acquire(sha);
        expect(!path.empty() && readAll(path) == bytes, "the blob is the bytes sent, found by its sha256");
        helper.store.release(sha);
        const auto again = helper.post("upload_begin", {{"sha256", sha}, {"size", bytes.size()}});
        expect(again.second.value("state", "") == "done" && again.second.value("received", 0) == 10000, "the same content again: \"already have it\", nothing to send");
        expect(helper.post("upload_status", {{"id", sha}}).second.value("state", "") == "done", "upload_status of a blob is done");
        expect(helper.post("upload_end", {{"id", sha}}).second.value("blob", "") == sha, "an end whose answer was lost answers the same");
        expect(code(helper.post("upload_begin", {{"sha256", sha}, {"size", 5}, {"kind", "model"}}).second) == "input_invalid",
               "a model upload (#756) is refused by this helper");
        expect(helper.post("upload_status", {{"id", "nope"}}).first == 404, "an unknown upload is 404");
    }
    {
        TempDir dir;
        Helper helper(config(dir.path));
        const std::string bytes = bytesOf(6000, 'b');
        const std::string wrong(64, 'e');
        const auto ended = helper.send(bytes, 4096, wrong);
        expect(ended.first == 400 && code(ended.second) == "upload_hash_mismatch", "bytes that hash to another sha256 are rejected");
        expect(helper.store.acquire(wrong).empty() && !fs::exists(dir.path / ".parts" / (wrong + ".part")), "no blob is made and the part is removed");
        expect(helper.post("upload_status", {{"id", wrong}}).first == 404, "the upload is over");
    }
    {
        TempDir dir;
        const std::string bytes = bytesOf(12000, 'c');
        const std::string sha = shaOf(bytes);
        {
            Helper helper(config(dir.path));
            helper.post("upload_begin", {{"sha256", sha}, {"size", bytes.size()}});
            helper.chunk(sha, 0, bytes.substr(0, 4096));
            // The second chunk is lost on the way; the client sends the third.
            const auto skipped = helper.chunk(sha, 8192, bytes.substr(8192));
            expect(skipped.first == 409 && code(skipped.second) == "upload_offset", "a chunk after a dropped one is refused (409)");
            const auto status = helper.post("upload_status", {{"id", sha}});
            expect(status.second.value("received", 0) == 4096 && status.second.value("state", "") == "receiving", "upload_status says where to go on");
            helper.chunk(sha, 4096, bytes.substr(4096, 4096));
            expect(helper.chunk(sha, 4096, bytes.substr(4096, 4096)).first == 409, "a chunk sent twice is not written twice");
        }
        // The helper restarted with two chunks of the part on disk: begin takes up where it ends.
        Helper helper(config(dir.path));
        const auto begun = helper.post("upload_begin", {{"sha256", sha}, {"size", bytes.size()}});
        expect(begun.second.value("received", 0) == 8192, "after a restart upload_begin answers the bytes of the part");
        helper.chunk(sha, 8192, bytes.substr(8192));
        const auto ended = helper.post("upload_end", {{"id", sha}});
        expect(ended.second.value("blob", "") == sha && readAll(helper.store.acquire(sha)) == bytes, "the resumed upload ends whole and right");
    }
    {
        TempDir dir;
        Helper helper(config(dir.path, 10000));
        const std::string a = bytesOf(4000, 'd'), b = bytesOf(4000, 'e'), c = bytesOf(4000, 'f');
        expect(helper.send(a, 4096).first == 200 && helper.send(b, 4096).first == 200, "two blobs fit the quota");
        const std::string held = helper.store.acquire(shaOf(a)); // a job holds the older one
        expect(helper.send(c, 4096).first == 200, "a third makes room");
        expect(!helper.store.acquire(shaOf(a)).empty() && helper.store.acquire(shaOf(b)).empty(),
               "the blob a job holds is kept, the one used longest ago that no job holds goes");
        expect(code(helper.post("upload_begin", {{"sha256", std::string(64, '1')}, {"size", 20000}}).second) == "upload_quota", "a file over the quota is refused");
        helper.store.acquire(shaOf(c));
        expect(code(helper.post("upload_begin", {{"sha256", std::string(64, '2')}, {"size", 4000}}).second) == "upload_quota",
               "no room when every blob is held");
        expect(helper.store.info().value("used_bytes", 0) == 8000, "the store counts its bytes");
    }
    {
        TempDir dir;
        Helper helper(config(dir.path));
        const json begin{{"sha256", std::string(64, '3')}, {"size", 10}};
        expect(helper.post("upload_begin", begin, "").first == 401, "no key: 401");
        expect(helper.post("upload_begin", begin, kKey + "x").first == 401, "a wrong key: 401");
        httplib::ClientImpl keyless("127.0.0.1", helper.port);
        const auto res = keyless.Post("/fugue/v1/upload_chunk?id=" + std::string(64, '3') + "&offset=0", "xyz", "application/octet-stream");
        expect(res && res->status == 401, "a chunk without the key: 401");
        expect(helper.post("upload_status", {{"id", std::string(64, '3')}}).first == 404, "nothing was begun by them");
        helper.post("upload_begin", begin);
        expect(helper.chunk(std::string(64, '3'), 0, std::string(5000, 'x')).first == 413, "a chunk over the largest size is refused before it is read");
        expect(helper.post("upload_cancel", {{"id", std::string(64, '3')}}).second.value("state", "") == "cancelled" &&
                   helper.post("upload_status", {{"id", std::string(64, '3')}}).first == 404,
               "upload_cancel ends an upload");
    }
    {
        TempDir dir;
        IdleConfig idleConfig;
        idleConfig.idleMinutes = 15;
        idleConfig.podId = "podabc123";
        idleConfig.apiBase = "http://127.0.0.1:9"; // never called: the pod is never idle here
        steady_clock::time_point now = steady_clock::now();
        IdleStop idle(idleConfig, [] { return false; }, [&now] { return now; });
        Helper helper(config(dir.path), &idle);
        const std::string bytes = bytesOf(9000, 'g');
        const std::string sha = shaOf(bytes);
        helper.post("upload_begin", {{"sha256", sha}, {"size", bytes.size()}});
        bool waited = true;
        for (size_t at = 0; at < bytes.size(); at += 4096) { // a slow upload: 14 minutes between its chunks
            now += minutes(14);
            helper.chunk(sha, at, bytes.substr(at, 4096));
            now += minutes(14);
            waited = waited && idle.step() == IdleStop::Outcome::Waiting;
        }
        expect(waited && !idle.refusing(), "each upload chunk restarts the idle clock: a pod never ends under an upload");
        expect(countsAsActivity("upload_begin") && countsAsActivity("upload_chunk") && countsAsActivity("upload_status") && countsAsActivity("upload_end"),
               "the upload operations are activity");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
