// The fetch operation's program (helper/src/fetch.h) against a server on this machine: no engine, no model, no GPU, no network
// beyond loopback. The helper's client is pointed at it with FetchConfig::testBase (the --fetch-test-base option).
// Run: cmake --build build-helper-<backend> --target fugue-helper-fetch-test && ctest --test-dir build-helper-<backend>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>

#include "httplib.h"

#include "fetch.h"

#include <netinet/in.h>

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

std::string sha256Of(const std::string &bytes) {
    Sha256 hash;
    hash.update(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
    return hash.hex();
}

std::string payload(size_t size, unsigned seed) {
    std::string bytes(size, '\0');
    unsigned x = seed;
    for (char &c : bytes) {
        x = x * 1664525u + 1013904223u;
        c = static_cast<char>(x >> 24);
    }
    return bytes;
}

// Waits for a download to end; its last state.
json settle(Fetcher &fetcher, const std::string &name, int seconds = 20) {
    json state;
    for (int i = 0; i < seconds * 50; ++i) {
        state = fetcher.status({{"name", name}});
        const std::string text = state.value("state", "");
        if (text == "done" || text == "failed" || text == "cancelled" || state.contains("error") == true)
            return state;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return state;
}

std::string code(const json &state) { return state.contains("error") ? state["error"].value("code", "") : std::string(); }

std::string slurp(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A server that answers one connection with exactly `reply` (after reading the request) and closes; its port.
struct RawServer {
    int listener = -1;
    int port = 0;
    std::thread thread;
    explicit RawServer(std::string reply) {
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address);
        ::listen(listener, 1);
        socklen_t length = sizeof address;
        ::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length);
        port = ntohs(address.sin_port);
        thread = std::thread([this, reply = std::move(reply)] {
            const int conn = ::accept(listener, nullptr, nullptr);
            char buffer[4096];
            ::recv(conn, buffer, sizeof buffer, 0);
            size_t sent = 0;
            while (sent < reply.size()) {
                const long n = ::send(conn, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
                if (n <= 0)
                    break;
                sent += static_cast<size_t>(n);
            }
            ::close(conn);
        });
    }
    ~RawServer() {
        thread.join();
        ::close(listener);
    }
};

} // namespace

int main() {
    char tmpl[] = "/tmp/fugue-fetch-test-XXXXXX";
    const fs::path root = mkdtemp(tmpl);
    const fs::path cache = root / "cache";

    const std::string good = payload(300000, 1);
    const std::string goodSha = sha256Of(good);
    const std::string other = payload(300000, 2);

    httplib::Server server;
    std::atomic<int> requests{0};
    std::atomic<unsigned long long> bytesSent{0};
    std::string lastRange;
    std::mutex rangeMutex;
    std::atomic<bool> slow{false};
    std::atomic<bool> stallAnswered{false};
    auto serve = [&](const std::string &path, const std::string &bytes) {
        server.Get(path, [&, bytes](const httplib::Request &req, httplib::Response &res) {
            ++requests;
            {
                std::lock_guard<std::mutex> lock(rangeMutex);
                lastRange = req.get_header_value("Range");
            }
            if (slow) {
                // Dribbles, so a cancel can land.
                res.set_content_provider(bytes.size(), "application/octet-stream", [bytes](size_t offset, size_t length, httplib::DataSink &sink) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    const size_t n = std::min<size_t>(length, 20000);
                    sink.write(bytes.data() + offset, n);
                    return true;
                });
                return;
            }
            res.set_content(bytes, "application/octet-stream"); // httplib answers a Range with 206
            bytesSent += bytes.size();
        });
    };
    serve("/good.gguf", good);
    serve("/other.gguf", other);
    serve("/slow.gguf", good);
    server.Get("/to-evil", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("http://evil.example/good.gguf", 302); });
    server.Get("/to-file", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("file:///etc/passwd", 302); });
    server.Get("/to-https-elsewhere", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("https://example.org/good.gguf", 302); });
    server.Get("/signed", [&](const httplib::Request &, httplib::Response &res) { res.set_redirect("/cdn/file?Signature=a-b_c~d%2Fe%3D&X-Amz-Signature=ab12&response-content-disposition=inline%3B+filename*%3DUTF-8%27%27x.safetensors&Expires=1", 302); });
    server.Get("/cdn/file", [&](const httplib::Request &req, httplib::Response &res) {
        // The target arrives as the redirect wrote it: not sorted, not decoded, not encoded again.
        if (req.target != "/cdn/file?Signature=a-b_c~d%2Fe%3D&X-Amz-Signature=ab12&response-content-disposition=inline%3B+filename*%3DUTF-8%27%27x.safetensors&Expires=1") {
            res.status = 403;
            return;
        }
        res.set_content(good, "application/octet-stream");
    });
    server.Get("/gated", [](const httplib::Request &, httplib::Response &res) { res.status = 403; });
    server.Get("/nolen", [&](const httplib::Request &, httplib::Response &res) {
        res.set_chunked_content_provider("application/octet-stream", [&](size_t offset, httplib::DataSink &sink) {
            if (offset == 0)
                sink.write(good.data(), good.size());
            sink.done();
            return true;
        });
    });
    server.Get("/stall", [&](const httplib::Request &, httplib::Response &res) {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        stallAnswered = true;
        res.set_content(good, "application/octet-stream");
    });
    server.Get("/to-good", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("/good.gguf", 302); });
    server.Get("/loop", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("/loop", 302); });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread serving([&] { server.listen_after_bind(); });
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    FetchConfig config;
    config.cache = cache;
    config.testBase = base;
    config.retryDelayMs = 20;
    config.reserveBytes = 0;
    config.minRate = 0;
    std::set<std::string> learned;
    bool jobRunning = false;
    {
        Fetcher fetcher(
            config, [&learned](const std::string &name, const std::string &sha) { return learned.count("have:" + name + ":" + sha) > 0; },
            [&learned](const std::string &, const std::string &sha) { learned.insert(sha); }, [&jobRunning] { return jobRunning; });
        const auto submit = [&](const std::string &name, const std::string &source, const std::string &sha, uint64_t size) {
            return fetcher.submit({{"name", name}, {"source", source}, {"sha256", sha}, {"size", size}});
        };

        // A good download: hashed while it arrives, renamed into place, no part left, the hash remembered.
        json answer = submit("diffusion_models/good.gguf", base + "/good.gguf", goodSha, good.size());
        expect(!answer.contains("error"), "a good source is queued");
        json state = settle(fetcher, "diffusion_models/good.gguf");
        expect(state.value("state", "") == "done" && state.value("received", uint64_t(0)) == good.size(), "the file arrives whole");
        expect(slurp(cache / "diffusion_models/good.gguf") == good, "the content is the source's");
        expect(!fs::exists(cache / "diffusion_models/good.gguf.part"), "no .part is left");
        expect(learned.count(goodSha) == 1, "the hash is handed to the index");

        // The same file again, by hash elsewhere: done at once, with no request.
        learned.insert("have:vae/copy.safetensors:" + goodSha);
        const int before = requests;
        answer = submit("vae/copy.safetensors", base + "/good.gguf", goodSha, good.size());
        expect(answer.value("state", "") == "done" && requests == before, "a file present at that name with that hash is done at once");
        learned.erase("have:vae/copy.safetensors:" + goodSha);
        // The same content at another name is not "it": the file is fetched at the name asked for.
        learned.insert("have:vae/elsewhere.safetensors:" + goodSha);
        answer = submit("vae/copy2.safetensors", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "vae/copy2.safetensors");
        expect(state.value("state", "") == "done" && requests > before && fs::exists(cache / "vae/copy2.safetensors"), "a file of that content at another name is not taken for it");
        learned.erase("have:vae/elsewhere.safetensors:" + goodSha);
        const int beforeAgain = requests;

        // The file at the name already, the right one: done, with a hash and no request.
        answer = submit("diffusion_models/good.gguf", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "diffusion_models/good.gguf");
        expect(state.value("state", "") == "done" && requests == beforeAgain, "the same file at its name is verified, not downloaded again");

        // The wrong content: refused after the download, the part gone, nothing in place.
        answer = submit("diffusion_models/bad.gguf", base + "/other.gguf", goodSha, other.size());
        state = settle(fetcher, "diffusion_models/bad.gguf");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_hash_mismatch", "a hash mismatch fails");
        expect(!fs::exists(cache / "diffusion_models/bad.gguf") && !fs::exists(cache / "diffusion_models/bad.gguf.part"), "a mismatch leaves no file and no part");

        // A size that is not the file's: caught from the headers (too large a declaration) or while it arrives (too small).
        answer = submit("diffusion_models/size1.gguf", base + "/good.gguf", goodSha, good.size() + 10);
        state = settle(fetcher, "diffusion_models/size1.gguf");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_size_mismatch", "a size larger than the file's fails");
        answer = submit("diffusion_models/size2.gguf", base + "/good.gguf", goodSha, good.size() - 10);
        state = settle(fetcher, "diffusion_models/size2.gguf");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_size_mismatch", "a size smaller than the file's fails");
        expect(!fs::exists(cache / "diffusion_models/size2.gguf"), "a size mismatch puts nothing in place");

        // Redirects: to a host that is not allowed, to file://, to another https host, in a loop; one to the same server is followed.
        for (const char *path : {"/to-evil", "/to-file", "/to-https-elsewhere"}) {
            const std::string name = std::string("loras/redir") + path + ".safetensors";
            answer = submit(name, base + path, goodSha, good.size());
            state = settle(fetcher, name);
            expect(state.value("state", "") == "failed" && !fs::exists(cache / name),
                   std::string("a redirect from ") + path + " is refused");
            if (std::string(path) != "/to-file") // file:// does not parse as a source at all
                expect(code(state) == "fetch_refused", std::string("the origin of the redirect from ") + path + " is what is refused");
        }
        answer = submit("loras/loop.safetensors", base + "/loop", goodSha, good.size());
        state = settle(fetcher, "loras/loop.safetensors");
        expect(state.value("state", "") == "failed", "a redirect loop ends");
        answer = submit("loras/viagood.safetensors", base + "/to-good", goodSha, good.size());
        state = settle(fetcher, "loras/viagood.safetensors");
        expect(state.value("state", "") == "done", "a redirect to an allowed origin is followed");

        // Names that escape, or are not model files.
        for (const char *name : {"../x.gguf", "diffusion_models/../../x.gguf", "/etc/x.gguf", "vae\\x.gguf", "x.gguf", "vae/.hidden.gguf", "vae/readme.txt", "vae/a\x01.gguf", "vae/model.pkl", "vae/model.bin", ""}) {
            answer = submit(name, base + "/good.gguf", goodSha, good.size());
            expect(answer.contains("error") && answer["error"].value("code", "") == "input_invalid", std::string("the name \"") + name + "\" is refused");
        }
        fs::create_directories(root / "outside");
        fs::create_directory_symlink(root / "outside", cache / "escape");
        answer = submit("escape/x.gguf", base + "/good.gguf", goodSha, good.size());
        expect(answer.contains("error"), "a folder link that leaves the cache is refused");
        expect(!fs::exists(root / "outside" / "x.gguf"), "nothing was written through the link");

        // Bad digests and sources.
        answer = submit("vae/x.safetensors", base + "/good.gguf", "abc", good.size());
        expect(answer.contains("error"), "a sha256 that is not 64 hex digits is refused");
        answer = submit("vae/x.safetensors", "http://example.org/x.gguf", goodSha, good.size());
        expect(answer.contains("error") && answer["error"].value("code", "") == "fetch_refused", "a source outside the test server is refused");
        answer = submit("vae/x.safetensors", "file:///etc/passwd", goodSha, good.size());
        expect(answer.contains("error") && answer["error"].value("code", "") == "fetch_refused", "file:// is refused");

        // Resume: half of the file is in the part; only the rest is asked for.
        fs::create_directories(cache / "text_encoders");
        fs::create_directories(cache / ".parts");
        {
            std::ofstream part(cache / ".parts" / (goodSha + ".part"), std::ios::binary);
            part.write(good.data(), static_cast<std::streamsize>(good.size() / 2));
        }
        answer = submit("text_encoders/resume.gguf", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "text_encoders/resume.gguf");
        std::string range;
        {
            std::lock_guard<std::mutex> lock(rangeMutex);
            range = lastRange;
        }
        expect(state.value("state", "") == "done" && slurp(cache / "text_encoders/resume.gguf") == good, "a kept part is resumed to the same file");
        expect(range == "bytes=" + std::to_string(good.size() / 2) + "-", "the resume asks for the rest by Range (" + range + ")");
        // A part that is wrong: the hash fails at the end and the part goes.
        {
            std::ofstream part(cache / ".parts" / (goodSha + ".part"), std::ios::binary);
            part.write(other.data(), 1000);
        }
        answer = submit("text_encoders/badpart.gguf", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "text_encoders/badpart.gguf");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_hash_mismatch" && !fs::exists(cache / ".parts" / (goodSha + ".part")),
               "a part of other bytes is caught by the hash and removed");

        // A cancel stops a slow download and keeps its part.
        slow = true;
        answer = submit("vae/slow.safetensors", base + "/slow.gguf", goodSha, good.size());
        for (int i = 0; i < 200 && fetcher.status({{"name", "vae/slow.safetensors"}}).value("received", uint64_t(0)) == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        fetcher.cancel({{"name", "vae/slow.safetensors"}});
        state = settle(fetcher, "vae/slow.safetensors");
        expect(state.value("state", "") == "cancelled", "a cancel stops the download");
        expect(!fs::exists(cache / "vae/slow.safetensors"), "a cancelled download is not put in place");
        expect(!fs::exists(cache / ".parts" / (goodSha + ".part")), "a cancelled download's part is removed");
        // A whole part needs no transfer.
        {
            std::ofstream part(cache / ".parts" / (goodSha + ".part"), std::ios::binary);
            part.write(good.data(), static_cast<std::streamsize>(good.size()));
        }
        slow = false;
        const int beforeWhole = requests;
        answer = submit("vae/whole.safetensors", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "vae/whole.safetensors");
        expect(state.value("state", "") == "done" && requests == beforeWhole && slurp(cache / "vae/whole.safetensors") == good, "a part that is already whole is renamed with no request");
        // A redirect's signed query is kept on that hop and sent; the source itself may carry none.
        answer = submit("vae/signed.safetensors", base + "/signed?x=1", goodSha, good.size());
        expect(answer.contains("error") && answer["error"].value("code", "") == "fetch_refused", "a source with a query is refused");
        answer = submit("vae/signed.safetensors", base + "/signed", goodSha, good.size());
        state = settle(fetcher, "vae/signed.safetensors");
        expect(state.value("state", "") == "done" && slurp(cache / "vae/signed.safetensors") == good, "a redirect with a signed query is followed with its query");
        // 403 is a gated model.
        answer = submit("vae/gated.safetensors", base + "/gated", goodSha, good.size());
        state = settle(fetcher, "vae/gated.safetensors");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_failed" && state["error"].value("message", "").find("HTTP 403") != std::string::npos,
               "a 403 from a host that is not huggingface.co is no 'gated' claim");
        expect(Fetcher::refusedReason(0, "huggingface.co", 403).compare(0, 6, "gated:") == 0 && Fetcher::refusedReason(1, "us.aws.cdn.hf.co", 403).find("signed link") != std::string::npos &&
                   Fetcher::refusedReason(0, "models.example.org", 401).compare(0, 6, "gated:") != 0,
               "gated only for huggingface.co on the first request; a CDN hop is a signed link refused");
        // A 200 with no Content-Length is refused (no room is made for a length nobody stated).
        answer = submit("vae/nolen.safetensors", base + "/nolen", goodSha, good.size());
        state = settle(fetcher, "vae/nolen.safetensors");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_size_mismatch", "a 200 without a length is refused");
        // The deadline covers the wait for the headers: a server that stalls before answering ends it at the deadline.
        {
            FetchConfig stalled = config;
            stalled.cache = root / "stalled";
            stalled.graceSeconds = 0;
            stalled.minRate = good.size(); // one second
            Fetcher waiting(stalled);
            waiting.submit({{"name", "vae/stall.safetensors"}, {"source", base + "/stall"}, {"sha256", goodSha}, {"size", good.size()}});
            const json stuck = settle(waiting, "vae/stall.safetensors", 10);
            expect(stuck.value("state", "") == "failed" && code(stuck) == "fetch_timeout" && !stallAnswered, "the deadline cuts the wait for the headers");
        }
        // An interim reply (102) before the real one is skipped; a chunk-size line over 1 KB is refused.
        {
            const std::string reply = "HTTP/1.1 102 Processing\r\nX-A: b\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
            RawServer interim(reply);
            HttpGetOptions options;
            options.scheme = "http";
            options.host = "127.0.0.1";
            options.port = interim.port;
            options.target = "/x";
            std::string body, why;
            int seen = 0;
            bool stopped = false;
            const bool ended = HttpGet::run(options, [&](int status, const HttpHeaders &) { seen = status; return true; },
                                            [&](const char *data, size_t n) { body.append(data, n); return true; }, why, stopped);
            expect(ended && seen == 200 && body == "hello", "an interim 102 reply is skipped");
        }
        {
            RawServer longLine("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(3000, 'a'));
            HttpGetOptions options;
            options.scheme = "http";
            options.host = "127.0.0.1";
            options.port = longLine.port;
            options.target = "/x";
            std::string why;
            bool stopped = false;
            const bool ended = HttpGet::run(options, [](int, const HttpHeaders &) { return true; }, [](const char *, size_t) { return true; }, why, stopped);
            expect(!ended && why.find("too long") != std::string::npos, "a chunk-size line over 1 KB is refused");
        }
        // Control characters anywhere in a source, and what is printed.
        answer = submit("vae/esc.safetensors", base + "/good.gguf\x1b[2J", goodSha, good.size());
        expect(answer.contains("error"), "an ESC in the path of a source is refused");
        SourceUrl scratch;
        expect(!parseSourceUrl(std::string("https://huggingface.co/a\0b", 26), scratch) && !parseSourceUrl("https://huggingface.co/a\x7f", scratch) && !parseSourceUrl("https://huggingface.co/a\nb", scratch),
               "NUL, DEL and LF in a URL are refused");
        expect(printable("a\x1b[31mb\xff") == "a\\x1b[31mb\\xff" && printable(std::string(300, 'x'), 10) == "xxxxxxxxxx...", "what goes to a log is escaped and cut");
        // A download slower than the deadline fails, and keeps no part.
        {
            FetchConfig impatient = config;
            impatient.cache = root / "impatient";
            impatient.graceSeconds = 0;
            impatient.minRate = 1000000000ull;
            Fetcher quick(impatient);
            slow = true;
            quick.submit({{"name", "vae/late.safetensors"}, {"source", base + "/slow.gguf"}, {"sha256", goodSha}, {"size", good.size()}});
            const json late = settle(quick, "vae/late.safetensors");
            slow = false;
            expect(late.value("state", "") == "failed" && code(late) == "fetch_timeout", "a download under the minimum rate fails");
        }
        slow = false;
    }

    // The quota: a file over it is refused; room is made by removing the file used longest ago, but never while a job runs.
    {
        FetchConfig small = config;
        small.cache = root / "quota";
        small.maxBytes = good.size() * 3 + 1000;
        fs::create_directories(small.cache / "vae");
        {
            std::ofstream mine(small.cache / "vae/mine.safetensors", std::ios::binary); // the person's, not fetched: never removed
            mine.write(good.data(), static_cast<std::streamsize>(good.size()));
            std::ofstream manifest(small.cache / ".fetched.json");
            manifest << json{{"vae/old.safetensors", {{"sha256", goodSha}, {"size", good.size()}}}, {"vae/newer.safetensors", {{"sha256", goodSha}, {"size", good.size()}}}}.dump();
        }
        {
            std::ofstream old(small.cache / "vae/old.safetensors", std::ios::binary);
            old.write(good.data(), static_cast<std::streamsize>(good.size()));
            std::ofstream newer(small.cache / "vae/newer.safetensors", std::ios::binary);
            newer.write(good.data(), static_cast<std::streamsize>(good.size()));
        }
        struct timespec older[2] = {{1000, 0}, {UTIME_OMIT, 0}};
        ::utimensat(AT_FDCWD, (small.cache / "vae/old.safetensors").c_str(), older, 0);
        Fetcher fetcher(small, {}, {}, [&jobRunning] { return jobRunning; });
        json answer = fetcher.submit({{"name", "vae/huge.safetensors"}, {"source", base + "/good.gguf"}, {"sha256", goodSha}, {"size", good.size() * 4}});
        expect(answer.contains("error") && answer["error"].value("code", "") == "fetch_quota", "a file larger than the quota is refused");
        jobRunning = true;
        answer = fetcher.submit({{"name", "vae/third.safetensors"}, {"source", base + "/good.gguf"}, {"sha256", goodSha}, {"size", good.size()}});
        json state = settle(fetcher, "vae/third.safetensors");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_quota" && fs::exists(small.cache / "vae/old.safetensors"), "a running job keeps the cache as it is");
        jobRunning = false;
        answer = fetcher.submit({{"name", "vae/third.safetensors"}, {"source", base + "/good.gguf"}, {"sha256", goodSha}, {"size", good.size()}});
        state = settle(fetcher, "vae/third.safetensors");
        expect(state.value("state", "") == "done", "with no job, room is made");
        expect(!fs::exists(small.cache / "vae/old.safetensors") && fs::exists(small.cache / "vae/newer.safetensors"), "the file used longest ago went, the newer stayed");
        expect(fs::exists(small.cache / "vae/mine.safetensors"), "a file the fetcher did not fetch is never removed");
        const json info = fetcher.info();
        expect(info.value("quota_bytes", uint64_t(0)) == small.maxBytes && info.value("free_bytes", uint64_t(0)) <= small.maxBytes, "the quota shows in the cache's info");
    }

    // The allow-list with no test base: what a real helper accepts.
    {
        FetchConfig real;
        real.cache = root / "real";
        real.extraHosts = {"models.example.org"};
        Fetcher fetcher(real);
        const std::string commit(40, 'a');
        expect(fetcher.checkSource("https://huggingface.co/o/r/resolve/" + commit + "/dir/f.safetensors").empty(), "a Hugging Face commit URL is allowed");
        expect(!fetcher.checkSource("https://huggingface.co/o/r/resolve/main/f.safetensors").empty(), "a branch name is not a commit");
        expect(!fetcher.checkSource("https://huggingface.co/o/r/blob/" + commit + "/f.safetensors").empty(), "a /blob/ page is not a download");
        expect(!fetcher.checkSource("http://huggingface.co/o/r/resolve/" + commit + "/f.safetensors").empty(), "http is refused");
        expect(!fetcher.checkSource("file:///etc/passwd").empty() && !fetcher.checkSource("ftp://huggingface.co/o/r/resolve/" + commit + "/f").empty(), "file and ftp are refused");
        expect(!fetcher.checkSource("https://huggingface.co.evil.org/o/r/resolve/" + commit + "/f.gguf").empty(), "a look-alike host is refused");
        expect(!fetcher.checkSource("https://user@huggingface.co/o/r/resolve/" + commit + "/f.gguf").empty(), "user info is refused");
        expect(!fetcher.checkSource("https://huggingface.co:8443/o/r/resolve/" + commit + "/f.gguf").empty(), "a port is refused");
        expect(!fetcher.checkSource("https://huggingface.co/o/r/resolve/" + commit + "/../f.gguf").empty(), "a .. in the path is refused");
        expect(!fetcher.checkSource("https://huggingface.co/o/r/resolve/" + commit + "/%2e%2e/f.gguf").empty(), "an encoded .. is refused");
        expect(!fetcher.checkSource("https://example.org/f.gguf").empty(), "another host is refused");
        expect(fetcher.checkSource("https://models.example.org/any/path/f.gguf").empty(), "a --fetch-hosts host is allowed");
        const std::string rel = "https://github.com/ZhengPeng7/BiRefNet/releases/download/v1/BiRefNet-general-epoch_244.onnx";
        expect(fetcher.checkSource(rel).empty(), "a GitHub release asset URL is allowed");
        expect(fetcher.checkSource("https://github.com/o/r/releases/download/v1.2.3-rc.1/a_b.onnx.data").empty(), "a tag and asset with . _ - are allowed");
        for (const char *bad : {"https://github.com/o/r/releases/latest/download/f.onnx", "https://github.com/o/r/releases/download/latest/f.onnx",
                                "https://github.com/o/r/releases/download/LATEST/f.onnx", "https://github.com/o/r/releases/tag/v1", "https://github.com/o/r/raw/main/f.onnx",
                                "https://github.com/o/r/archive/refs/tags/v1.zip", "https://github.com/o/r/releases/download/v1", "https://github.com/o/r/releases/download/v1/",
                                "https://github.com/o/r/releases/download/v1/d/f.onnx", "https://github.com/o/r/releases/download//f.onnx", "https://github.com//r/releases/download/v1/f.onnx",
                                "https://github.com/o/r/releases/download/../f.onnx", "https://github.com/o/r/releases/download/v1/%2e%2e", "https://github.com/o/r/releases/download/v1/f.onnx?x=1",
                                "http://github.com/o/r/releases/download/v1/f.onnx", "https://github.com:444/o/r/releases/download/v1/f.onnx", "https://user@github.com/o/r/releases/download/v1/f.onnx",
                                "https://www.github.com/o/r/releases/download/v1/f.onnx", "https://github.com.evil.org/o/r/releases/download/v1/f.onnx",
                                "https://objects.githubusercontent.com/github-production-release-asset/1/x", "https://raw.githubusercontent.com/o/r/main/f.onnx"})
            expect(!fetcher.checkSource(bad).empty(), std::string("the source ") + bad + " is refused");
        SourceUrl cdn;
        for (const char *redirect : {"https://us.aws.cdn.hf.co/x", "https://cas-bridge.xethub.hf.co/x", "https://cdn-lfs.hf.co/x", "https://huggingface.co/api/resolve-cache/x", "https://models.example.org/x",
                                     "https://release-assets.githubusercontent.com/github-production-release-asset/1/x", "https://objects.githubusercontent.com/github-production-release-asset/1/x",
                                     "https://github.com/o/r/releases/download/v1/f.onnx"}) {
            parseSourceUrl(redirect, cdn);
            expect(fetcher.checkRedirect(cdn).empty(), std::string("a redirect to ") + redirect + " is allowed");
        }
        for (const char *redirect : {"https://github.com/o/r/blob/main/f.onnx", "https://github.com/login", "https://evil.githubusercontent.com/x", "https://githubusercontent.com/x",
                                     "https://raw.githubusercontent.com/o/r/main/f", "https://release-assets.githubusercontent.com.evil.org/x", "http://objects.githubusercontent.com/x",
                                     "https://objects.githubusercontent.com:8443/x", "http://huggingface.co/x", "https://evil.org/x", "https://evilhf.co/x", "https://cdn.hf.co.evil.org/x", "https://huggingface.co:444/x"}) {
            parseSourceUrl(redirect, cdn);
            expect(!fetcher.checkRedirect(cdn).empty(), std::string("a redirect to ") + redirect + " is refused");
        }
    }

    // Startup checks and address rules.
    {
        expect(!cacheOverlap(root / "cache", {root / "cache"}).empty(), "a cache equal to a models folder is refused");
        expect(!cacheOverlap(root / "cache/sub", {root / "cache"}).empty(), "a cache inside a models folder is refused");
        expect(!cacheOverlap(root, {root / "cache"}).empty(), "a cache holding a models folder is refused");
        expect(cacheOverlap(root / "elsewhere", {root / "cache"}).empty(), "a cache of its own is accepted");
        expect(plausibleFetchHost("models.example.org") && !plausibleFetchHost("1.2.3.4") && !plausibleFetchHost("localhost") && !plausibleFetchHost("nas") &&
                   !plausibleFetchHost("host:8080") && !plausibleFetchHost("[::1]") && !plausibleFetchHost("a b.org"),
               "--fetch-hosts takes DNS names with a dot, not IP literals or single labels");
        const auto priv = [](const char *text, int family) {
            sockaddr_storage storage {};
            if (family == AF_INET)
                inet_pton(AF_INET, text, &reinterpret_cast<sockaddr_in *>(&storage)->sin_addr);
            else
                inet_pton(AF_INET6, text, &reinterpret_cast<sockaddr_in6 *>(&storage)->sin6_addr);
            storage.ss_family = static_cast<sa_family_t>(family);
            return privateAddress(reinterpret_cast<sockaddr *>(&storage));
        };
        for (const char *ip : {"127.0.0.1", "10.1.2.3", "192.168.1.1", "172.16.0.1", "169.254.1.1", "100.64.0.1", "0.0.0.0"})
            expect(priv(ip, AF_INET), std::string(ip) + " is private");
        for (const char *ip : {"::1", "fe80::1", "fd00::1", "::ffff:10.0.0.1", "::", "64:ff9b::a00:1", "64:ff9b:1::1", "2002:a00:1::1", "2002:7f00:1::", "fec0::1", "::a00:1"})
            expect(priv(ip, AF_INET6), std::string(ip) + " is private");
        expect(!priv("8.8.8.8", AF_INET) && !priv("2606:4700::1111", AF_INET6) && !priv("64:ff9b::808:808", AF_INET6) && !priv("2002:808:808::1", AF_INET6) && !priv("172.32.0.1", AF_INET), "public addresses are not");
        SourceUrl signedUrl;
        expect(parseSourceUrl("https://cdn.hf.co/a/b?X-Amz-Signature=ab&x=%2F", signedUrl, true) && signedUrl.query == "X-Amz-Signature=ab&x=%2F" && signedUrl.path == "/a/b",
               "a redirect's signed query is kept apart from the path");
        expect(!parseSourceUrl("https://cdn.hf.co/a/%2e%2e/b?x=1", signedUrl, true), "an encoded dot-dot in the path is still refused beside a query");
        expect(!parseSourceUrl("https://cdn.hf.co/a?x=1", signedUrl, false), "a query is refused where none is allowed");
        for (const char *name : {"triposplat/triposplat_flow.onnx", "triposplat/triposplat_flow.onnx.data",
                                 "triposplat-parts/triposplat_dinov3.onnx.data", "vggt/vggt_fp16.onnx_data", "vggt/VGGT.ONNX"})
            expect(Fetcher::fetchableName(name), name);
        expect(!Fetcher::fetchableName("x.data") && !Fetcher::fetchableName("x.onnx.pt") && !Fetcher::fetchableName(".onnx"), "only ONNX's own files");
        expect(Fetcher::fetchableName("sam2/sam2.1_hiera_tiny_20260221.zip") && Fetcher::fetchableName("sam2/A.ZIP") && !Fetcher::fetchableName(".zip"),
               "SAM 2.1's bundle is a .zip (image.segment unpacks it by fixed names)");
        expect(!Fetcher::fetchableName("a.pkl") && !Fetcher::fetchableName("a.ckpt") && !Fetcher::fetchableName("a.pt") && !Fetcher::fetchableName("a.pth") &&
                   !Fetcher::fetchableName("a.bin") && Fetcher::fetchableName("a.safetensors") && Fetcher::fetchableName("a.GGUF"),
               "pickle formats are not fetched");
    }

    { // The certificate store of the static build (tls_trust.h), against a made-up host.
        std::map<std::string, std::string> env;
        std::set<std::string> files, dirs;
        auto pick = [&] {
            return pickTrustStore([&](const char *name) { return env.count(name) ? env[name].c_str() : nullptr; },
                                  [&](const std::string &path) { return files.count(path) > 0; },
                                  [&](const std::string &path) { return dirs.count(path) > 0; });
        };
        expect(!pick().found() && noTrustStoreMessage().find("/etc/pki/tls/certs/ca-bundle.crt") != std::string::npos,
               "no CA bundle: nothing is trusted, and the message names where it looked");
        dirs = {"/etc/ssl/certs"};
        expect(pick().dir == "/etc/ssl/certs" && pick().file.empty(), "only the hashed folder: it is used");
        files = {"/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"};
        expect(pick().file == "/etc/pki/tls/certs/ca-bundle.crt" && pick().dir.empty(), "Fedora's bundle is found, before a folder");
        files.insert("/etc/ssl/certs/ca-certificates.crt");
        expect(pick().file == "/etc/ssl/certs/ca-certificates.crt", "Debian's and Arch's bundle comes first");
        env["SSL_CERT_DIR"] = "/my/certs";
        expect(pick().dir == "/my/certs" && pick().file.empty(), "SSL_CERT_DIR replaces the search");
        env["SSL_CERT_FILE"] = "/my/ca.pem";
        expect(pick().file == "/my/ca.pem" && pick().dir == "/my/certs", "SSL_CERT_FILE and SSL_CERT_DIR are both used");
        env = {{"SSL_CERT_FILE", ""}};
        expect(pick().file == "/etc/ssl/certs/ca-certificates.crt", "an empty SSL_CERT_FILE is not set");
    }

    // placeByLink (#826): the move by a hard link and an unlink never leaves a file with two names, and never replaces one.
    {
        const fs::path from = root / "linkfrom", to = root / "linkto";
        fs::create_directories(from);
        fs::create_directories(to);
        std::ofstream(from / "f.part") << "bytes";
        expect(Fetcher::placeByLink(from / "f.part", to / "f.safetensors") == 0 && !fs::exists(from / "f.part") && fs::exists(to / "f.safetensors"), "a link and an unlink move the file");
        std::ofstream(from / "g.part") << "bytes";
        expect(Fetcher::placeByLink(from / "g.part", to / "f.safetensors") == EEXIST && fs::exists(from / "g.part"), "a name that is taken is not replaced");
        if (::geteuid() != 0) { // root's unlink does not fail on a folder it may not write
            fs::permissions(from, fs::perms::owner_read | fs::perms::owner_exec); // the part's folder cannot be written: its name cannot go
            const int why = Fetcher::placeByLink(from / "g.part", to / "g.safetensors");
            fs::permissions(from, fs::perms::owner_all);
            expect(why == EACCES && fs::exists(from / "g.part") && !fs::exists(to / "g.safetensors"), "an unlink that fails takes the new link away: no file has two names");
        }
    }

    server.stop();
    serving.join();
    std::error_code ec;
    fs::remove_all(root, ec);
    return failures ? 1 : 0;
}
