// The chunked upload (helper/src/upload.h) behind the helper's own door (http_gate.h), on a loopback server: no engine, no network
// beyond loopback. The store is a temporary folder; quotas are a few KB.
// Run: cmake --build build-helper-<backend> --target fugue-helper-upload-test && ctest --test-dir build-helper-<backend>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <unistd.h>

#include "httplib.h"

#include "http_gate.h"
#include "model_upload.h"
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
// A plain http client (no TLS one is made) with the key, when there is one.
void keyed(httplib::ClientImpl &client, const std::string &key) {
    if (!key.empty())
        client.set_bearer_token_auth(key);
}

struct Helper {
    BlobStore store;
    httplib::Server server;
    std::thread thread;
    int port = 0;

    Helper(BlobConfig config, IdleStop *idle = nullptr, BlobStore::Clock clock = [] { return steady_clock::now(); },
           std::function<void(const std::string &)> arrived = nullptr)
        : store(std::move(config), std::move(clock)) {
        server.set_pre_routing_handler(keyedGate(kKey, idle, store.chunkMost(), nullptr, std::move(arrived)));
        installUploadRoutes(server, store);
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~Helper() {
        server.stop();
        thread.join();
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
    // upload_begin, asked again while the helper reads a kept part again ("hashing"): the answer that is not that one.
    std::pair<int, json> beginReady(const json &body) const {
        std::pair<int, json> answer;
        for (int asked = 0; asked < 1000; ++asked) {
            answer = post("upload_begin", body);
            if (answer.second.value("state", "") != "hashing")
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return answer;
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
        const auto begun = beginReady({{"sha256", sha.empty() ? shaOf(bytes) : sha}, {"size", bytes.size()}});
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
    made.uploadLease = std::chrono::minutes(0); // the quota tests evict uploaded blobs at once; the lease has its own test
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
        expect(code(helper.post("upload_begin", {{"sha256", sha}, {"size", 5}, {"kind", "model"}}).second) == "fetch_disabled",
               "a model upload (#756) is refused by a helper with no cache");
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
        const auto reading = helper.post("upload_begin", {{"sha256", sha}, {"size", bytes.size()}});
        expect(reading.first == 200 && reading.second.value("state", "") == "hashing" && reading.second.value("received", 1) == 0,
               "a kept part is read again in the background: begin says \"hashing\" and takes no slot yet");
        const auto begun = helper.beginReady({{"sha256", sha}, {"size", bytes.size()}});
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
        expect(operationOf("/fugue/v1/preview/7") == "preview" && operationOf("/fugue/v1/result/7/0") == "result" && operationOf("/fugue/v1/status") == "status" &&
                   countsAsActivity("preview"),
               "a sampling frame fetch is named by its path and is job activity");
    }
    {
        TempDir dir;
        Helper helper(config(dir.path));
        const std::string bytes = bytesOf(5000, 'h');
        const std::string sha = shaOf(bytes);
        helper.post("upload_begin", {{"sha256", sha}, {"size", 5000}});
        helper.chunk(sha, 0, bytes.substr(0, 4096));
        expect(code(helper.chunk(sha, 4096, bytes.substr(4096) + "extra").second) == "upload_size", "a chunk past the size begun with is refused");
        expect(code(helper.post("upload_begin", {{"sha256", sha}, {"size", 6000}}).second) == "input_invalid", "begin again with another size is refused");
        expect(helper.chunk("../../etc/passwd", 0, "x").first == 404 && helper.post("upload_status", {{"id", "../x"}}).first == 404 &&
                   helper.post("upload_status", {{"id", 5}}).first == 400 && helper.post("upload_end", {{"id", json::array()}}).first == 400 &&
                   helper.post("upload_cancel", {{"id", nullptr}}).first == 400,
               "a hostile or mistyped id is 404 or 400, never a 500");
        expect(helper.post("upload_begin", {{"sha256", 7}, {"size", 5}}).first == 400 && helper.post("upload_begin", {{"sha256", sha}, {"size", "5"}}).first == 400 &&
                   helper.post("upload_begin", {{"sha256", sha}, {"size", 5}, {"kind", 3}}).first == 400,
               "a begin with fields of the wrong type is 400");
        expect(code(helper.chunk(sha, 0, "x").second) == "upload_offset" && helper.chunk(sha, 0, "x").first == 409, "the offset is checked");
        {
            httplib::ClientImpl c("127.0.0.1", helper.port);
            keyed(c, kKey);
            const auto res = c.Post("/fugue/v1/upload_chunk?id=" + sha + "&offset=4096x", "abc", "application/octet-stream");
            expect(res && res->status == 400, "a non-numeric offset is 400");
            const auto chunked = c.Post(
                "/fugue/v1/upload_chunk?id=" + sha + "&offset=4096",
                [](size_t, httplib::DataSink &sink) {
                    sink.write("abc", 3);
                    sink.done();
                    return true;
                },
                "application/octet-stream");
            // The server refuses before reading the body and closes: a client that is still sending may see the 411 or a reset, and both are a refusal.
            expect((chunked && chunked->status == 411) || !chunked, "a chunk without a Content-Length is refused (411, or a reset) before its body is read");
            expect(helper.post("upload_status", {{"id", sha}}).second.value("received", 0) == 4096, "... and none of its bytes were taken");
        }
        expect(helper.store.acquire("../" + sha.substr(3)).empty() && helper.store.acquire("../../x").empty() && blobDigest("..%2f" + sha).empty(),
               "a job's {\"blob\"} that is not a sha256 names no file");
        helper.post("upload_cancel", {{"id", sha}});
        expect(helper.chunk(sha, 4096, bytes.substr(4096)).first == 404, "a chunk after cancel is 404");
    }
    {
        TempDir dir;
        steady_clock::time_point now = steady_clock::now();
        BlobConfig two = config(dir.path);
        two.openMost = 2;
        two.idleSlot = std::chrono::minutes(5);
        Helper helper(two, nullptr, [&now] { return now; });
        const std::string a = bytesOf(6000, 'i'), b = bytesOf(6000, 'j'), c = bytesOf(6000, 'k');
        for (const std::string *each : {&a, &b}) {
            helper.post("upload_begin", {{"sha256", shaOf(*each)}, {"size", 6000}});
            helper.chunk(shaOf(*each), 0, each->substr(0, 4096));
            now += minutes(1); // a is idle longer than b
        }
        expect(code(helper.post("upload_begin", {{"sha256", shaOf(c)}, {"size", 6000}}).second) == "upload_busy" &&
                   helper.post("upload_begin", {{"sha256", shaOf(c)}, {"size", 6000}}).first == 429,
               "with every slot taken by uploads that go, a new one is busy (429)");
        now += minutes(6); // the two are abandoned (a cancelled run never sends upload_cancel)
        expect(helper.post("upload_begin", {{"sha256", shaOf(c)}, {"size", 6000}}).second.value("state", "") == "receiving",
               "an upload idle for minutes gives its slot to a new one");
        expect(helper.chunk(shaOf(a), 4096, a.substr(4096)).first == 404, "the one that lost its slot is no longer under way");
        const auto resumed = helper.beginReady({{"sha256", shaOf(a)}, {"size", 6000}});
        expect(resumed.second.value("received", 0) == 4096, "... and a begin of it again resumes its part");
        helper.chunk(shaOf(a), 4096, a.substr(4096));
        expect(helper.post("upload_end", {{"id", shaOf(a)}}).second.value("blob", "") == shaOf(a), "the resumed upload ends whole");
        expect(helper.store.info().value("used_bytes", 0) == 6000 + 4096, "the bytes count: the blob, and the part of b, which lost its slot to a");
    }
    {
        TempDir dir;
        steady_clock::time_point now = steady_clock::now();
        BlobConfig stale = config(dir.path);
        stale.stale = std::chrono::seconds(60);
        Helper helper(stale, nullptr, [&now] { return now; });
        const std::string a = bytesOf(6000, 'l');
        helper.post("upload_begin", {{"sha256", shaOf(a)}, {"size", 6000}});
        helper.chunk(shaOf(a), 0, a.substr(0, 4096));
        now += minutes(2);
        helper.post("upload_begin", {{"sha256", std::string(64, '4')}, {"size", 10}}); // any begin sweeps
        expect(helper.post("upload_status", {{"id", shaOf(a)}}).first == 404 && !fs::exists(dir.path / ".parts" / (shaOf(a) + ".part")),
               "an upload untouched for longer than the stale time is removed, with its part");
    }
    {
        TempDir dir;
        fs::create_directories(dir.path / ".parts");
        const fs::path old = dir.path / ".parts" / (std::string(64, '5') + ".part");
        std::ofstream(old, std::ios::binary) << std::string(3000, 'x');
        fs::last_write_time(old, fs::file_time_type::clock::now() - std::chrono::hours(2));
        const fs::path fresh = dir.path / ".parts" / (std::string(64, '6') + ".part");
        std::ofstream(fresh, std::ios::binary) << std::string(2000, 'y');
        Helper helper(config(dir.path, 5000));
        expect(!fs::exists(old) && helper.store.info().value("used_bytes", 0) == 2000, "after a restart a stale part is removed and not counted");
        const std::string bytes = bytesOf(4000, 'm');
        expect(helper.send(bytes, 4096).first == 200 && !fs::exists(fresh), "a part no upload owns is removed to make room, before any blob");
    }
    {
        TempDir dir, work;
        steady_clock::time_point now = steady_clock::now();
        Helper helper(config(dir.path, 10000), nullptr, [&now] { return now; });
        const std::string bytes = bytesOf(4000, 'n');
        const fs::path output = work.path / "latent.bin";
        std::ofstream(output, std::ios::binary) << bytes;
        const std::string sha = helper.store.adopt(output);
        expect(sha == shaOf(bytes) && readAll(helper.store.blobFile(sha)) == bytes, "a kept output becomes a blob of its content");
        expect(helper.store.adopt(output) == sha && helper.store.info().value("used_bytes", 0) == 4000, "kept twice, it is one blob");
        const auto kept = helper.post("blob_keep", {{"blobs", {sha, std::string(64, '7')}}, {"minutes", 60}});
        expect(kept.second["have"] == json::array({sha}) && kept.second["missing"] == json::array({std::string(64, '7')}), "blob_keep says which are here");
        expect(helper.post("blob_keep", {{"blobs", {"../x"}}}).first == 400 && helper.post("blob_keep", {{"blobs", "x"}}).first == 400, "blob_keep takes sha256 only");
        httplib::ClientImpl c("127.0.0.1", helper.port);
        keyed(c, kKey);
        const auto got = c.Get("/fugue/v1/blob/" + sha);
        expect(got && got->status == 200 && got->body == bytes, "GET blob/<sha> streams the bytes");
        expect(c.Get("/fugue/v1/blob/" + std::string(64, '7'))->status == 404, "an unknown blob is 404");
        httplib::ClientImpl keyless("127.0.0.1", helper.port);
        expect(keyless.Get("/fugue/v1/blob/" + sha)->status == 401, "a blob without the key: 401");
        // The quota is 10000: two more uploads of 4000 need the kept output's room, which its lease keeps.
        helper.send(bytesOf(4000, 'o'), 4096);
        helper.store.acquire(shaOf(bytesOf(4000, 'o'))); // a job holds it: only the kept output could make room
        expect(code(helper.send(bytesOf(4000, 'p'), 4096).second) == "upload_quota", "a leased output is not evicted");
        now += minutes(61);
        expect(helper.send(bytesOf(4000, 'p'), 4096).first == 200 && helper.store.blobFile(sha).empty(), "after its lease it is evicted like any blob");
    }
    {
        TempDir dir;
        steady_clock::time_point now = steady_clock::now();
        BlobConfig leased = config(dir.path, 10000);
        leased.uploadLease = minutes(15);
        Helper helper(leased, nullptr, [&now] { return now; });
        const std::string a = bytesOf(6000, 'q');
        helper.send(a, 4096);
        expect(code(helper.send(bytesOf(6000, 'r'), 4096).second) == "upload_quota", "an uploaded blob is kept until the submit that names it comes");
        now += minutes(16);
        expect(helper.send(bytesOf(6000, 'r'), 4096).first == 200 && helper.store.blobFile(shaOf(a)).empty(), "... for a short lease, not for ever");
    }
    {
        TempDir dir;
        fs::create_directories(dir.path / ".parts");
        const fs::path left = dir.path / ".parts" / "adopt-1-1.tmp"; // a helper that died mid-adopt
        std::ofstream(left, std::ios::binary) << std::string(3000, 'z');
        Helper helper(config(dir.path, 5000));
        expect(helper.store.info().value("used_bytes", 0) == 3000, "an adopt's leftover is counted");
        expect(helper.send(bytesOf(4000, 's'), 4096).first == 200 && !fs::exists(left), "... and removed to make room, as an orphan part");
    }
    {
        // A model upload (#756): the same begin, chunks and end with "kind": "model" and a name; the file lands in the cache and is listed.
        TempDir dir;
        std::map<std::string, std::string> learned; // path to sha256
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 10000;
        Fetcher fetcher(fetchConfig, [&](const std::string &name, const std::string &sha) { return learned.count((fetchConfig.cache / name).string()) && learned[(fetchConfig.cache / name).string()] == sha; },
                        [&learned](const std::string &path, const std::string &sha) { learned[path] = sha; });
        ModelUploads models(fetcher, 4096, 1);
        BlobStore store(config(dir.path / "blobs"));
        httplib::Server server;
        server.set_pre_routing_handler(keyedGate(kKey, nullptr, store.chunkMost()));
        installUploadRoutes(server, store, &models);
        const int port = server.bind_to_any_port("127.0.0.1");
        std::thread serving([&] { server.listen_after_bind(); });
        server.wait_until_ready();
        const auto post = [&](const std::string &op, const json &body) {
            httplib::ClientImpl c("127.0.0.1", port);
            keyed(c, kKey);
            const auto res = c.Post("/fugue/v1/" + op, body.dump(), "application/json");
            return res ? json::parse(res->body, nullptr, false) : json();
        };
        const auto chunk = [&](const std::string &id, uint64_t offset, const std::string &bytes) {
            httplib::ClientImpl c("127.0.0.1", port);
            keyed(c, kKey);
            const auto res = c.Post("/fugue/v1/upload_chunk?id=" + id + "&offset=" + std::to_string(offset), bytes, "application/octet-stream");
            return res ? json::parse(res->body, nullptr, false) : json();
        };
        const std::string bytes = bytesOf(6000, 'm'), sha = shaOf(bytes);
        const json begin{{"sha256", sha}, {"size", bytes.size()}, {"kind", "model"}, {"name", "loras/mine.safetensors"}};
        expect(code(post("upload_begin", {{"sha256", sha}, {"size", 6000}, {"kind", "model"}, {"name", "../x.safetensors"}})) == "input_invalid", "a model name leaving the cache is refused");
        expect(code(post("upload_begin", {{"sha256", sha}, {"size", 6000}, {"kind", "model"}, {"name", "loras/x.ckpt"}})) == "input_invalid", "a pickle format is refused");
        expect(code(post("upload_begin", {{"sha256", sha}, {"size", 60000}, {"kind", "model"}, {"name", "loras/big.safetensors"}})) == "upload_quota", "a file over the cache's quota is refused");
        const json begun = post("upload_begin", begin);
        const std::string id = begun.value("id", "");
        expect(id == "model-" + sha && begun.value("state", "") == "receiving", "begin gives the model's id");
        expect(!chunk(id, 0, bytes.substr(0, 4096)).contains("error") && code(chunk(id, 0, bytes.substr(0, 10))) == "upload_offset", "chunks go in order");
        // The connection is lost: begin again says where to go on.
        const json again = post("upload_begin", begin);
        expect(again.value("received", 0) == 4096, "begin again says the bytes received");
        expect(code(post("upload_end", {{"id", id}})) == "upload_incomplete", "end before every byte is refused");
        expect(!fs::exists(dir.path / "cache/loras/mine.safetensors"), "the model is not in place before the end");
        chunk(id, 4096, bytes.substr(4096));
        const json done = post("upload_end", {{"id", id}});
        expect(done.value("state", "") == "done" && readAll((dir.path / "cache/loras/mine.safetensors").string()) == bytes, "end puts the file in the cache at its name");
        expect(learned.count((dir.path / "cache/loras/mine.safetensors").string()) == 1, "the helper's index is told");
        expect(!fs::exists(fetcher.uploadPart(sha)), "no part is left");
        expect(post("upload_begin", begin).value("state", "") == "done", "begin of what is there says done");
        expect(code(post("upload_begin", {{"sha256", shaOf("other")}, {"size", 5}, {"kind", "model"}, {"name", "loras/mine.safetensors"}})) == "fetch_exists", "another file at that name is not replaced");
        const std::string bad = bytesOf(100, 'b');
        post("upload_begin", {{"sha256", shaOf("not it")}, {"size", bad.size()}, {"kind", "model"}, {"name", "loras/bad.safetensors"}});
        chunk("model-" + shaOf("not it"), 0, bad);
        expect(code(post("upload_end", {{"id", "model-" + shaOf("not it")}})) == "upload_hash_mismatch" && !fs::exists(dir.path / "cache/loras/bad.safetensors"), "wrong content is removed, never placed");
        post("upload_begin", {{"sha256", shaOf("x1")}, {"size", 100}, {"kind", "model"}, {"name", "loras/x1.safetensors"}});
        expect(code(post("upload_begin", {{"sha256", shaOf("x2")}, {"size", 100}, {"kind", "model"}, {"name", "loras/x2.safetensors"}})) == "upload_busy", "the open uploads are limited");
        expect(post("upload_cancel", {{"id", "model-" + shaOf("x1")}}).value("state", "") == "cancelled", "cancel stops it");
        expect(post("upload_begin", {{"sha256", shaOf("x2")}, {"size", 100}, {"kind", "model"}, {"name", "loras/x2.safetensors"}}).value("state", "") == "receiving", "... and frees its slot");
        server.stop();
        serving.join();
    }
    {
        // The room an open upload still owes is reserved: two begun together cannot both be promised the same free bytes (#756); an end
        // whose answer was lost answers done again, for the name it was asked with only; a cancel drops a part that no open upload owns; an
        // upload that goes quiet gives its room back, and asks for it again with its next chunk.
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 10000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 4, std::chrono::seconds(1));
        const auto begin = [&](const std::string &sha, size_t size, const std::string &name) {
            return models.begin({{"sha256", sha}, {"size", size}, {"kind", "model"}, {"name", name}});
        };
        const auto chunk = [&](const std::string &sha, uint64_t at, const std::string &bytes) { return models.chunk("model-" + shaOf(sha), std::to_string(at), bytes); };
        const std::string a = bytesOf(6000, 'a'), b = bytesOf(6000, 'b');
        expect(begin(shaOf(a), 6000, "loras/a.safetensors").value("state", "") == "receiving", "the first upload is promised its room");
        expect(code(begin(shaOf(b), 6000, "loras/b.safetensors")) == "upload_quota", "the second is not promised the same bytes");
        chunk(a, 0, a.substr(0, 4096));
        chunk(a, 4096, a.substr(4096));
        expect(models.end({{"id", "model-" + shaOf(a)}, {"name", "loras/a.safetensors"}}).value("state", "") == "done", "the first ends");
        expect(models.end({{"id", "model-" + shaOf(a)}, {"name", "loras/a.safetensors"}}).value("state", "") == "done", "an end asked again answers done");
        expect(code(models.end({{"id", "model-" + shaOf(a)}, {"name", "loras/other.safetensors"}})) == "input_invalid" && code(models.end({{"id", "model-" + shaOf(a)}})) == "input_invalid",
               "... only at the name it was asked with");
        expect(begin(shaOf(b), 4000, "loras/b.safetensors").value("state", "") == "receiving", "what the first owed is given back");
        expect(models.cancel({{"id", "model-" + shaOf(b)}}).value("state", "") == "cancelled", "cancel");
        // A part left by an upload nobody has open (a restart, a lost slot): a cancel drops it.
        std::ofstream(fetcher.uploadPart(shaOf(b)), std::ios::binary) << std::string(100, 'x');
        expect(models.cancel({{"id", "model-" + shaOf(b)}}).value("state", "") == "cancelled" && !fs::exists(fetcher.uploadPart(shaOf(b))), "a cancel drops a part no open upload owns");
        // A size under the quota that cannot fit even with every removable file gone (a: 6000 is cached, 3500 is owed to an open upload) evicts nothing.
        const std::string c = bytesOf(3500, 'c'), big = bytesOf(9500, 'g');
        expect(begin(shaOf(c), 3500, "loras/c.safetensors").value("state", "") == "receiving", "an upload owes 3500");
        expect(code(begin(shaOf(big), 9500, "loras/big.safetensors")) == "upload_quota" && fs::exists(fetchConfig.cache / "loras/a.safetensors"), "a size that cannot fit evicts nothing");
        models.cancel({{"id", "model-" + shaOf(c)}});
    }
    {
        // An upload that went quiet (a dropped tunnel, a client that gave up) does not keep its room for ever: after idleSlot another begin may
        // take it; the quiet one's next chunk asks again, is refused while the room is gone, and its part stays for a later resume.
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 10000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 4, std::chrono::milliseconds(1000));
        // The idle slot runs on a clock the test moves, so a loaded machine cannot let it lapse early and no sleep is waited.
        std::atomic<int64_t> movedMs{0};
        const auto start = std::chrono::steady_clock::now();
        models.useClock([&] { return start + std::chrono::milliseconds(movedMs.load()); });
        const std::string x = bytesOf(8000, 'x'), y = bytesOf(5000, 'y');
        const auto begin = [&](const std::string &bytes, const std::string &name) {
            return models.begin({{"sha256", shaOf(bytes)}, {"size", bytes.size()}, {"kind", "model"}, {"name", name}});
        };
        expect(begin(x, "loras/x.safetensors").value("state", "") == "receiving", "x begins");
        expect(!models.chunk("model-" + shaOf(x), "0", x.substr(0, 4096)).contains("error"), "x sends one chunk and goes quiet");
        expect(code(begin(y, "loras/y.safetensors")) == "upload_quota", "while x is not idle its room is kept");
        expect(fetcher.info().value("free_bytes", uint64_t(0)) == 2000, "the room told counts what the quiet upload owes, until it is swept");
        movedMs += 1200; // past the idle slot
        fetcher.refreshRoom(); // what `models` and `fetch_status` do before they tell the room
        expect(fetcher.info().value("free_bytes", uint64_t(0)) == 5904, "the room told no longer counts a quiet upload's room");
        expect(begin(y, "loras/y.safetensors").value("state", "") == "receiving", "a begin that fits only after the release succeeds");
        expect(code(models.chunk("model-" + shaOf(x), "4096", x.substr(4096, 4096))) == "upload_quota" && fs::file_size(fetcher.uploadPart(shaOf(x))) == 4096,
               "x asks again, is refused, and its part stays");
        models.cancel({{"id", "model-" + shaOf(y)}});
        expect(!models.chunk("model-" + shaOf(x), "4096", x.substr(4096, 4096)).contains("error"), "with the room back, x goes on from where it was");
    }
    {
        // A model part kept from before (#826): begin reads it again in the background and says "hashing" until done; it takes no slot meanwhile.
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 100000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 1);
        const std::string bytes = bytesOf(9000, 'r'), sha = shaOf(bytes);
        const json begin{{"sha256", sha}, {"size", bytes.size()}, {"kind", "model"}, {"name", "loras/r.safetensors"}};
        std::ofstream(fetcher.uploadPart(sha), std::ios::binary) << bytes.substr(0, 4096);
        const json first = models.begin(begin);
        expect(first.value("state", "") == "hashing" && first.value("received", 1) == 0, "begin of a kept part answers hashing, with nothing received");
        json ready = first;
        for (int asked = 0; asked < 1000 && ready.value("state", "") == "hashing"; ++asked) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            ready = models.begin(begin);
        }
        expect(ready.value("state", "") == "receiving" && ready.value("received", 0) == 4096, "asked again, it answers the bytes of the part");
        const std::string id = "model-" + sha;
        models.chunk(id, "4096", bytes.substr(4096, 4096));
        models.chunk(id, "8192", bytes.substr(8192));
        expect(models.end({{"id", id}, {"name", "loras/r.safetensors"}}).value("state", "") == "done" &&
                   readAll((fetchConfig.cache / "loras/r.safetensors").string()) == bytes,
               "the hash taken in the background is the part's: the upload ends whole");
    }
    {
        // A chunk that is still arriving keeps its upload's slot (#826): the gate touches the upload before the body is read.
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 100000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 1, std::chrono::milliseconds(300));
        const std::string a = bytesOf(100, 'a'), b = bytesOf(100, 'b');
        const auto begin = [&](const std::string &bytes) {
            return models.begin({{"sha256", shaOf(bytes)}, {"size", bytes.size()}, {"kind", "model"}, {"name", "loras/" + shaOf(bytes).substr(0, 6) + ".safetensors"}});
        };
        expect(begin(a).value("state", "") == "receiving", "a begins");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        models.arriving("model-" + shaOf(a)); // its chunk's headers came; the body is slow
        expect(code(begin(b)) == "upload_busy", "an upload whose chunk is arriving keeps its slot");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        expect(begin(b).value("state", "") == "receiving", "... and loses it once it has been quiet for the idle time");

        // The gate tells the id of a chunk before its body: the client's body waits until the gate has been told.
        BlobStore store(config(dir.path / "blobs"));
        httplib::Server server;
        std::atomic<bool> told{false};
        std::string toldId;
        std::mutex toldMutex;
        server.set_pre_routing_handler(keyedGate(kKey, nullptr, store.chunkMost(), nullptr, [&](const std::string &id) {
            std::lock_guard<std::mutex> lock(toldMutex);
            toldId = id;
            told = true;
        }));
        installUploadRoutes(server, store);
        const int port = server.bind_to_any_port("127.0.0.1");
        std::thread serving([&] { server.listen_after_bind(); });
        server.wait_until_ready();
        httplib::ClientImpl client("127.0.0.1", port);
        keyed(client, kKey);
        bool toldBeforeBody = false;
        const std::string body(100, 'z');
        client.Post("/fugue/v1/upload_chunk?id=" + std::string(64, 'c') + "&offset=0", httplib::Headers(), body.size(),
                    [&](size_t offset, size_t length, httplib::DataSink &sink) {
                        if (offset == 0) {
                            for (int waited = 0; waited < 200 && !told; ++waited)
                                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                            toldBeforeBody = told;
                        }
                        return sink.write(body.data() + offset, length);
                    },
                    "application/octet-stream");
        {
            std::lock_guard<std::mutex> lock(toldMutex);
            expect(toldBeforeBody && toldId == std::string(64, 'c'), "the gate is told the chunk's upload before its body is sent");
        }
        server.stop();
        serving.join();
    }
    {
        // The reason of a failed end is kept (#826): an end that comes after it says why, not "no upload".
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 100000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 2);
        const std::string bad = bytesOf(100, 'b');
        const std::string id = "model-" + shaOf("not it");
        models.begin({{"sha256", shaOf("not it")}, {"size", bad.size()}, {"kind", "model"}, {"name", "loras/bad.safetensors"}});
        models.chunk(id, "0", bad);
        expect(code(models.end({{"id", id}})) == "upload_hash_mismatch", "the first end fails on the hash");
        expect(code(models.end({{"id", id}})) == "upload_hash_mismatch", "an end after it gets the same reason");
        models.begin({{"sha256", shaOf("not it")}, {"size", bad.size()}, {"kind", "model"}, {"name", "loras/bad.safetensors"}});
        models.cancel({{"id", id}});
        expect(code(models.end({{"id", id}})) == "input_invalid", "a new begin clears it");
    }
    {
        // Eviction counts what it can remove (#826): a file whose bytes are not the manifest's is no room. The cache with it counted would
        // evict the good file first and still fall short.
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 10000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 2);
        const std::string good = bytesOf(4000, 'g'), spoiled = bytesOf(4000, 's');
        for (const auto &[bytes, name] : {std::pair{good, std::string("loras/good.safetensors")}, std::pair{spoiled, std::string("loras/spoiled.safetensors")}}) {
            const std::string id = "model-" + shaOf(bytes);
            models.begin({{"sha256", shaOf(bytes)}, {"size", bytes.size()}, {"kind", "model"}, {"name", name}});
            for (size_t at = 0; at < bytes.size(); at += 4096)
                models.chunk(id, std::to_string(at), bytes.substr(at, 4096));
            models.end({{"id", id}, {"name", name}});
        }
        std::ofstream(fetchConfig.cache / "loras/spoiled.safetensors", std::ios::binary | std::ios::trunc) << std::string(4000, 'X'); // another content, the same size
        const std::string big = bytesOf(9000, 'B');
        expect(code(models.begin({{"sha256", shaOf(big)}, {"size", big.size()}, {"kind", "model"}, {"name", "loras/big.safetensors"}})) == "upload_quota", "a need only the spoiled file could meet is refused");
        expect(fs::exists(fetchConfig.cache / "loras/good.safetensors") && fs::exists(fetchConfig.cache / "loras/spoiled.safetensors"), "... and nothing was removed for it");
        const std::string small = bytesOf(3000, 'S');
        expect(models.begin({{"sha256", shaOf(small)}, {"size", small.size()}, {"kind", "model"}, {"name", "loras/small.safetensors"}}).value("state", "") == "receiving" &&
                   !fs::exists(fetchConfig.cache / "loras/good.safetensors") && fs::exists(fetchConfig.cache / "loras/spoiled.safetensors"),
               "a need the good file meets removes it, and the spoiled one is left where it is");
    }
    {
        // Two begins that find the same finished read: exactly one gets the hash, the other finds nothing and does not touch it (#826).
        TempDir dir;
        const std::string bytes = bytesOf(5000, 'q');
        std::ofstream(dir.path / "part", std::ios::binary) << bytes;
        PartHasher hasher;
        int bothGot = 0, noneGot = 0, wrongHash = 0;
        for (int round = 0; round < 100; ++round) {
            const std::string key = "k" + std::to_string(round);
            uint64_t hashed = 0;
            PartHasher::State state = hasher.poll(key, dir.path / "part", bytes.size(), hashed);
            for (int asked = 0; asked < 2000 && state == PartHasher::State::Hashing; ++asked) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                state = hasher.poll(key, dir.path / "part", bytes.size(), hashed);
            }
            std::atomic<int> got{0};
            std::atomic<int> bad{0};
            const auto grab = [&] {
                Sha256 hash;
                if (hasher.take(key, bytes.size(), hash)) {
                    ++got;
                    if (hash.hex() != shaOf(bytes))
                        ++bad;
                }
            };
            std::thread one(grab), two(grab);
            one.join();
            two.join();
            bothGot += got == 2;
            noneGot += got == 0;
            wrongHash += bad.load();
        }
        expect(bothGot == 0 && noneGot == 0 && wrongHash == 0, "of two takes of one finished read exactly one gets the hash, whole");
        uint64_t hashed = 0;
        expect(hasher.poll("gone", dir.path / "nothing", 10, hashed) == PartHasher::State::Hashing, "a read of a missing file starts");
        PartHasher::State state = PartHasher::State::Hashing;
        for (int asked = 0; asked < 2000 && state == PartHasher::State::Hashing; ++asked) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            state = hasher.poll("gone", dir.path / "nothing", 10, hashed);
        }
        expect(state == PartHasher::State::Failed && !hasher.has("gone"), "a read that failed is said once and its entry is gone");
    }
    if (::geteuid() != 0) {
        // A file that cannot be read is skipped for the call, not asked for again (#826): the newer file gives the room.
        TempDir dir;
        FetchConfig fetchConfig;
        fetchConfig.cache = dir.path / "cache";
        fetchConfig.reserveBytes = 0;
        fetchConfig.maxBytes = 10000;
        Fetcher fetcher(fetchConfig);
        ModelUploads models(fetcher, 4096, 2);
        const std::string old = bytesOf(3000, 'o'), fresh = bytesOf(4000, 'f');
        for (const auto &[bytes, name] : {std::pair{old, std::string("loras/old.safetensors")}, std::pair{fresh, std::string("loras/fresh.safetensors")}}) {
            const std::string id = "model-" + shaOf(bytes);
            models.begin({{"sha256", shaOf(bytes)}, {"size", bytes.size()}, {"kind", "model"}, {"name", name}});
            for (size_t at = 0; at < bytes.size(); at += 4096)
                models.chunk(id, std::to_string(at), bytes.substr(at, 4096));
            models.end({{"id", id}, {"name", name}});
        }
        const struct timespec oldest[2] = {{1000, 0}, {1000, 0}}, newer[2] = {{2000, 0}, {2000, 0}};
        ::utimensat(AT_FDCWD, (fetchConfig.cache / "loras/old.safetensors").c_str(), oldest, 0);
        ::utimensat(AT_FDCWD, (fetchConfig.cache / "loras/fresh.safetensors").c_str(), newer, 0);
        fs::permissions(fetchConfig.cache / "loras/old.safetensors", fs::perms::none);
        const std::string need = bytesOf(6000, 'n');
        expect(models.begin({{"sha256", shaOf(need)}, {"size", need.size()}, {"kind", "model"}, {"name", "loras/need.safetensors"}}).value("state", "") == "receiving" &&
                   !fs::exists(fetchConfig.cache / "loras/fresh.safetensors") && fs::exists(fetchConfig.cache / "loras/old.safetensors"),
               "an unreadable oldest file is skipped and the newer one gives the room");
        fs::permissions(fetchConfig.cache / "loras/old.safetensors", fs::perms::owner_all);
    }
    if (::geteuid() != 0) {
        // A kept input part that cannot be read goes, and begin answers receiving from 0 (not "hashing" for ever).
        TempDir dir;
        const std::string bytes = bytesOf(8000, 'u');
        const std::string sha = shaOf(bytes);
        {
            Helper helper(config(dir.path));
            helper.post("upload_begin", {{"sha256", sha}, {"size", bytes.size()}});
            helper.chunk(sha, 0, bytes.substr(0, 4096));
        }
        fs::permissions(dir.path / ".parts" / (sha + ".part"), fs::perms::none);
        Helper helper(config(dir.path));
        const auto begun = helper.beginReady({{"sha256", sha}, {"size", bytes.size()}});
        expect(begun.second.value("state", "") == "receiving" && begun.second.value("received", 1) == 0, "an unreadable kept part is dropped: begin answers receiving from 0");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
