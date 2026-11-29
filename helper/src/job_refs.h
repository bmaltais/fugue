#pragma once

// Linked jobs (spec 8.7, #735 step 3): a stage job whose input is the output of another job of this helper, named
// {"job": <id>, "output": "conditioning"|"latent"} in place of the file. The helper runs jobs in the order they came, so the producer has
// ended when the consumer starts; the consumer reads the producer's file from the producer's work dir then (resolveRef), and the producer's
// work dir is kept while a consumer waits (JobRefs::held). Fugue submits the consumer before the producer has ended, which is the point:
// no round trip of Fugue's sits between the two stages, and no stage file travels.
//
// This file is the bookkeeping and the rules, with no engine and no thread of its own (the Server calls it under its mutex), so
// helper/test/job_refs_test.cpp checks them without a model.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"

namespace fugue_helper {

struct JobRef {
    std::string input;  // the input that names it: conditioning, latent or init_latent
    std::string job;    // the producer's id
    std::string output; // the output of the producer that is read: conditioning or latent
};

// An input value that names a job's output: an object with a "job".
inline bool isJobRef(const nlohmann::json &value) { return value.is_object() && value.contains("job"); }

// The inputs of a capability that are stage files a job may name: what the capability reads, never what it writes (a sample writes `latent`,
// an encode writes `conditioning`: naming a producer's file there would make the job write into it, a hard link into the blob store when the
// producer's output was kept).
inline bool refInputOf(const std::string &capability, const std::string &input) {
    if (capability == "latent.sample")
        return input == "conditioning" || input == "init_latent";
    if (capability == "latent.decode")
        return input == "latent";
    return false;
}

// The ref `value` makes of input `input` of a job of `capability`, or why it cannot be one (the text of an input_invalid). Only the stage files
// a capability reads are named: a picture or a mask is not a stage file, and a list of inputs is not one file.
inline std::string parseJobRef(const std::string &capability, const std::string &input, const nlohmann::json &value, JobRef &ref) {
    static const std::set<std::string> outputs{"conditioning", "latent"};
    if (!refInputOf(capability, input))
        return "input \"" + input + "\" of " + capability + " cannot name another job's output";
    if (!value.contains("output") || !value["job"].is_string() || !value["output"].is_string() || value["job"].get<std::string>().empty())
        return "input \"" + input + "\": a job's output is {\"job\": id, \"output\": name}";
    ref.input = input;
    ref.job = value["job"].get<std::string>();
    ref.output = value["output"].get<std::string>();
    if (!outputs.count(ref.output))
        return "input \"" + input + "\": \"" + ref.output + "\" is not an output a job leaves (conditioning or latent)";
    return {};
}

// A producer as the rules see it: its state, its error when it failed, and the file of each output it made (name to path).
struct Producer {
    std::string state; // queued, running, done, error or cancelled
    nlohmann::json error;
    std::map<std::string, std::string> files;
};

struct RefFailure {
    std::string code; // upstream_failed, upstream_cancelled or job_missing
    std::string message;
};

// What a consumer that starts now reads for `ref`: the producer's file in `path`, or why it cannot. `producer` is null for an id the
// helper does not have (never submitted, or purged).
inline std::optional<RefFailure> resolveRef(const JobRef &ref, const Producer *producer, std::string &path) {
    if (!producer)
        return RefFailure{"job_missing", "input \"" + ref.input + "\" names job " + ref.job + ", which this helper does not have"};
    if (producer->state == "cancelled")
        return RefFailure{"upstream_cancelled", "job " + ref.job + " was cancelled, so this job, which reads its " + ref.output + ", did not run"};
    if (producer->state == "error") {
        std::string why = producer->error.is_object() && producer->error.value("message", std::string()).size() ? ": " + producer->error["message"].get<std::string>() : std::string();
        return RefFailure{"upstream_failed", "job " + ref.job + " failed, so this job, which reads its " + ref.output + ", did not run" + why};
    }
    if (producer->state != "done")
        return RefFailure{"upstream_failed", "job " + ref.job + " is " + producer->state + ", not done, when this job starts (jobs run in the order they came)"};
    const auto file = producer->files.find(ref.output);
    if (file == producer->files.end() || file->second.empty())
        return RefFailure{"upstream_failed", "job " + ref.job + " made no " + ref.output};
    path = file->second;
    return std::nullopt;
}

// Which jobs wait on which: a consumer holds each producer it names until it ends.
class JobRefs {
public:
    void add(const std::string &consumer, const std::vector<JobRef> &refs) {
        if (refs.empty())
            return;
        m_refs[consumer] = refs;
        for (const JobRef &ref : refs)
            m_consumers[ref.job].insert(consumer);
    }
    std::vector<JobRef> refsOf(const std::string &consumer) const {
        const auto found = m_refs.find(consumer);
        return found == m_refs.end() ? std::vector<JobRef>() : found->second;
    }
    // The consumer has ended (ran, failed, was cancelled or erased): it no longer holds its producers. Safe to call twice.
    void release(const std::string &consumer) {
        const auto found = m_refs.find(consumer);
        if (found == m_refs.end())
            return;
        for (const JobRef &ref : found->second) {
            const auto producer = m_consumers.find(ref.job);
            if (producer == m_consumers.end())
                continue;
            producer->second.erase(consumer);
            if (producer->second.empty())
                m_consumers.erase(producer);
        }
        m_refs.erase(found);
    }
    // The consumers still holding `producer`: its work dir must stay while there are any.
    size_t held(const std::string &producer) const {
        const auto found = m_consumers.find(producer);
        return found == m_consumers.end() ? 0 : found->second.size();
    }
    std::vector<std::string> consumersOf(const std::string &producer) const {
        const auto found = m_consumers.find(producer);
        return found == m_consumers.end() ? std::vector<std::string>() : std::vector<std::string>(found->second.begin(), found->second.end());
    }

    // The jobs that cannot run once `producer` has failed or been cancelled: its consumers that are still `queued(id)`, and in turn theirs,
    // in the order they were reached. A consumer that already runs has read its input.
    template <typename Queued> std::vector<std::string> doomed(const std::string &producer, const Queued &queued) const {
        std::vector<std::string> out;
        std::set<std::string> seen;
        std::vector<std::string> pending{producer};
        while (!pending.empty()) {
            const std::string next = pending.back();
            pending.pop_back();
            for (const std::string &consumer : consumersOf(next))
                if (queued(consumer) && seen.insert(consumer).second) {
                    out.push_back(consumer);
                    pending.push_back(consumer);
                }
        }
        return out;
    }

private:
    std::map<std::string, std::vector<JobRef>> m_refs;
    std::map<std::string, std::set<std::string>> m_consumers;
};

} // namespace fugue_helper
