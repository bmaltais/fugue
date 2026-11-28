// The fetch operation's program (helper/src/fetch.h) against a server on this machine: no engine, no model, no GPU, no network
// beyond loopback. The helper's client is pointed at it with FetchConfig::testBase (the --fetch-test-base option).
// Run: cmake --build build-helper-<backend> --target fugue-helper-fetch-test && ctest --test-dir build-helper-<backend>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <thread>

#include "fetch.h"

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
    server.Get("/to-good", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("/good.gguf", 302); });
    server.Get("/loop", [](const httplib::Request &, httplib::Response &res) { res.set_redirect("/loop", 302); });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread serving([&] { server.listen_after_bind(); });
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    FetchConfig config;
    config.cache = cache;
    config.testBase = base;
    config.retryDelayMs = 20;
    std::set<std::string> learned;
    bool jobRunning = false;
    {
        Fetcher fetcher(
            config, [&learned](const std::string &sha) { return learned.count("have:" + sha) > 0; },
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
        learned.insert("have:" + goodSha);
        const int before = requests;
        answer = submit("vae/copy.safetensors", base + "/good.gguf", goodSha, good.size());
        expect(answer.value("state", "") == "done" && requests == before, "a file present by hash is done at once");
        learned.erase("have:" + goodSha);

        // The file at the name already, the right one: done, with a hash and no request.
        answer = submit("diffusion_models/good.gguf", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "diffusion_models/good.gguf");
        expect(state.value("state", "") == "done" && requests == before, "the same file at its name is verified, not downloaded again");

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
        }
        answer = submit("loras/loop.safetensors", base + "/loop", goodSha, good.size());
        state = settle(fetcher, "loras/loop.safetensors");
        expect(state.value("state", "") == "failed", "a redirect loop ends");
        answer = submit("loras/viagood.safetensors", base + "/to-good", goodSha, good.size());
        state = settle(fetcher, "loras/viagood.safetensors");
        expect(state.value("state", "") == "done", "a redirect to an allowed origin is followed");

        // Names that escape, or are not model files.
        for (const char *name : {"../x.gguf", "diffusion_models/../../x.gguf", "/etc/x.gguf", "vae\\x.gguf", "x.gguf", "vae/.hidden.gguf", "vae/readme.txt", ""}) {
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
        {
            std::ofstream part(cache / "text_encoders/resume.gguf.part", std::ios::binary);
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
            std::ofstream part(cache / "text_encoders/badpart.gguf.part", std::ios::binary);
            part.write(other.data(), 1000);
        }
        answer = submit("text_encoders/badpart.gguf", base + "/good.gguf", goodSha, good.size());
        state = settle(fetcher, "text_encoders/badpart.gguf");
        expect(state.value("state", "") == "failed" && code(state) == "fetch_hash_mismatch" && !fs::exists(cache / "text_encoders/badpart.gguf.part"),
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
        slow = false;
    }

    // The quota: a file over it is refused; room is made by removing the file used longest ago, but never while a job runs.
    {
        FetchConfig small = config;
        small.cache = root / "quota";
        small.maxBytes = good.size() * 2 + 1000;
        fs::create_directories(small.cache / "vae");
        {
            std::ofstream old(small.cache / "vae/old.safetensors", std::ios::binary);
            old.write(good.data(), static_cast<std::streamsize>(good.size()));
            std::ofstream newer(small.cache / "vae/newer.safetensors", std::ios::binary);
            newer.write(good.data(), static_cast<std::streamsize>(good.size()));
        }
        struct timespec older[2] = {{1000, 0}, {UTIME_OMIT, 0}};
        ::utimensat(AT_FDCWD, (small.cache / "vae/old.safetensors").c_str(), older, 0);
        Fetcher fetcher(small, {}, {}, [&jobRunning] { return jobRunning; });
        json answer = fetcher.submit({{"name", "vae/huge.safetensors"}, {"source", base + "/good.gguf"}, {"sha256", goodSha}, {"size", good.size() * 3}});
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
        SourceUrl cdn;
        for (const char *redirect : {"https://us.aws.cdn.hf.co/x", "https://cas-bridge.xethub.hf.co/x", "https://cdn-lfs.hf.co/x", "https://huggingface.co/api/resolve-cache/x", "https://models.example.org/x"}) {
            parseSourceUrl(redirect, cdn);
            expect(fetcher.checkRedirect(cdn).empty(), std::string("a redirect to ") + redirect + " is allowed");
        }
        for (const char *redirect : {"http://huggingface.co/x", "https://evil.org/x", "https://evilhf.co/x", "https://cdn.hf.co.evil.org/x", "https://huggingface.co:444/x"}) {
            parseSourceUrl(redirect, cdn);
            expect(!fetcher.checkRedirect(cdn).empty(), std::string("a redirect to ") + redirect + " is refused");
        }
    }

    server.stop();
    serving.join();
    std::error_code ec;
    fs::remove_all(root, ec);
    return failures ? 1 : 0;
}
