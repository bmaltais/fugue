// The rules of linked jobs (helper/src/job_refs.h): which inputs name another job's output, what a consumer that starts reads or fails with,
// which jobs wait on which, and which jobs fail with a producer. No engine, no model, no network.
// Run: cmake --build build-helper-<backend> --target fugue-helper-job-refs-test && ctest --test-dir build-helper-<backend>

#include <cstdio>
#include <set>
#include <string>

#include "job_refs.h"

using namespace fugue_helper;
using json = nlohmann::json;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

Producer made(const std::string &state, std::map<std::string, std::string> files = {}, json error = nullptr) {
    Producer producer;
    producer.state = state;
    producer.files = std::move(files);
    producer.error = std::move(error);
    return producer;
}

} // namespace

int main() {
    // An input names a job's output as {"job", "output"}; anything else is not a ref.
    expect(isJobRef(json{{"job", "3"}, {"output", "latent"}}), "an object with a job is a ref");
    expect(!isJobRef(json{{"blob", "ab"}}) && !isJobRef(json{{"data", "x"}}) && !isJobRef(json::array()), "a blob, a file's data and a list are not");

    JobRef ref;
    expect(parseJobRef("latent.sample", "conditioning", json{{"job", "3"}, {"output", "conditioning"}}, ref).empty() && ref.job == "3" && ref.output == "conditioning" &&
               ref.input == "conditioning",
           "a stage file names a stage file");
    expect(parseJobRef("latent.sample", "init_latent", json{{"job", "4"}, {"output", "latent"}}, ref).empty() && ref.input == "init_latent", "init_latent takes a latent");
    expect(!parseJobRef("latent.sample", "image", json{{"job", "3"}, {"output", "latent"}}, ref).empty(), "a picture input cannot name a job's output");
    expect(!parseJobRef("latent.sample", "mask", json{{"job", "3"}, {"output", "latent"}}, ref).empty(), "a mask cannot either");
    // A capability's own output is never an input a job may name: the job would write into the producer's file.
    expect(!parseJobRef("latent.sample", "latent", json{{"job", "3"}, {"output", "latent"}}, ref).empty(), "a sample cannot name its own output file (latent)");
    expect(!parseJobRef("text.encode", "conditioning", json{{"job", "3"}, {"output", "conditioning"}}, ref).empty(), "an encode reads no stage file");
    expect(!parseJobRef("latent.encode", "latent", json{{"job", "3"}, {"output", "latent"}}, ref).empty(), "a VAE encode neither");
    expect(!parseJobRef("latent.decode", "conditioning", json{{"job", "3"}, {"output", "conditioning"}}, ref).empty(), "a decode reads only a latent");
    expect(!parseJobRef("latent.decode", "latent", json{{"job", "3"}, {"output", "image"}}, ref).empty(), "only conditioning and latent are outputs to read");
    expect(!parseJobRef("latent.decode", "latent", json{{"job", "3"}}, ref).empty(), "an output is required");
    expect(!parseJobRef("latent.decode", "latent", json{{"job", ""}, {"output", "latent"}}, ref).empty(), "an empty job is refused");
    expect(!parseJobRef("latent.decode", "latent", json{{"job", 3}, {"output", "latent"}}, ref).empty(), "a job id is text");

    // What a consumer reads when it starts.
    const JobRef read{"conditioning", "1", "conditioning"};
    std::string path;
    {
        const Producer done = made("done", {{"conditioning", "/job-1/conditioning.bin"}});
        expect(!resolveRef(read, &done, path) && path == "/job-1/conditioning.bin", "a finished producer's file is read");
    }
    {
        const Producer failed = made("error", {}, json{{"code", "out_of_memory"}, {"message", "no room"}});
        const auto failure = resolveRef(read, &failed, path);
        expect(failure && failure->code == "upstream_failed" && failure->message.find("no room") != std::string::npos, "a failed producer fails its consumer, with its reason");
    }
    {
        const Producer cancelled = made("cancelled");
        const auto failure = resolveRef(read, &cancelled, path);
        expect(failure && failure->code == "upstream_cancelled", "a cancelled producer cancels its consumer");
    }
    expect(resolveRef(read, nullptr, path) && resolveRef(read, nullptr, path)->code == "job_missing", "a producer the helper does not have is job_missing");
    {
        const Producer running = made("running");
        const auto failure = resolveRef(read, &running, path);
        expect(failure && failure->code == "upstream_failed", "a producer still running when the consumer starts is an error, never a read of a partial file");
    }
    {
        const Producer other = made("done", {{"latent", "/job-1/latent.bin"}});
        const auto failure = resolveRef(read, &other, path);
        expect(failure && failure->code == "upstream_failed", "a producer that made no such output fails the consumer");
    }

    // Who holds whom: a producer is kept while a consumer waits, fan-out holds it for both.
    JobRefs refs;
    refs.add("2", {{"conditioning", "1", "conditioning"}});          // sample reads encode
    refs.add("3", {{"conditioning", "1", "conditioning"}});          // a second sample reads it too
    refs.add("4", {{"latent", "2", "latent"}});                      // decode reads the first sample
    refs.add("5", {{"conditioning", "1", "conditioning"}, {"init_latent", "6", "latent"}}); // two producers
    expect(refs.held("1") == 3 && refs.held("2") == 1 && refs.held("6") == 1 && refs.held("4") == 0, "a producer is held once for each consumer");
    expect(refs.refsOf("5").size() == 2 && refs.refsOf("9").empty(), "a consumer's refs are kept, a job with none has none");
    refs.release("3");
    refs.release("3"); // twice is harmless
    expect(refs.held("1") == 2, "a consumer that ends lets its producer go");

    // A producer that failed takes down its queued consumers and theirs, never one that already runs.
    const std::set<std::string> queued{"2", "4", "5"};
    const auto isQueued = [&](const std::string &id) { return queued.count(id) != 0; };
    const std::vector<std::string> doomed = refs.doomed("1", isQueued);
    expect(doomed.size() == 3 && std::set<std::string>(doomed.begin(), doomed.end()) == std::set<std::string>{"2", "4", "5"},
           "encode failing fails the sample, the decode behind it, and the other reader");
    const std::set<std::string> running{"2"};
    const std::vector<std::string> spared = refs.doomed("1", [&](const std::string &id) { return id != "2" && queued.count(id) && !running.count(id); });
    expect(std::set<std::string>(spared.begin(), spared.end()) == std::set<std::string>{"5"}, "a consumer that already runs is left (and so is what only it feeds)");
    expect(refs.doomed("7", isQueued).empty(), "a job nobody reads takes nobody down");
    refs.release("2");
    refs.release("4");
    refs.release("5");
    expect(refs.held("1") == 0 && refs.held("2") == 0 && refs.held("6") == 0, "everything let go when every consumer ended");

    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
