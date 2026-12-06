// An ONNX graph and its external weights in one folder. ONNX Runtime reads a graph's weights from the graph's own folder, so a graph in one
// --models root and its weights in another (or in the fetch cache) fails at load. stageOnnx makes a folder of its own under the cache with
// both (hard links, else copies: a symlink that leaves the folder is refused by newer ONNX Runtimes), and the job loads the graph from there.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "onnx_file.h"

namespace fugue_helper {

inline std::string lowerAscii(const std::string &text) {
    std::string lower;
    lower.reserve(text.size());
    for (const char c : text)
        lower += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return lower;
}

inline bool endsWithAny(const std::string &lower, std::initializer_list<const char *> ends) {
    for (const char *end : ends) {
        const size_t length = std::char_traits<char>::length(end);
        if (lower.size() > length && lower.compare(lower.size() - length, length, end) == 0)
            return true;
    }
    return false;
}

// Whether `name` is an ONNX graph or one of its external weights files (.onnx, .onnx.data, .onnx_data), in any letter case.
inline bool isOnnxFileName(const std::string &name) { return endsWithAny(lowerAscii(name), {".onnx", ".onnx.data", ".onnx_data"}); }

// Whether `name` is a graph (ends in .onnx, in any letter case).
inline bool isOnnxGraphName(const std::string &name) { return endsWithAny(lowerAscii(name), {".onnx"}); }

// The weights files `graph` names that are not beside it: the `location` of each, as the graph writes it.
inline std::vector<std::string> weightsMissingBeside(const std::filesystem::path &graphFile, const OnnxGraph &graph) {
    std::vector<std::string> missing;
    std::error_code ec;
    for (const std::string &location : graph.externalFiles)
        if (safeExternalLocation(location) && !std::filesystem::is_regular_file(graphFile.parent_path() / location, ec))
            missing.push_back(location);
    return missing;
}

// A folder under `stageRoot` holding `graphFile` and each of `weights` ({location, file}) under the name the graph gives it; its graph, or
// empty with `why`. Made once: the same graph and files (by path, size and time) find their folder again. A folder not used for `keepDays`
// is removed. Not safe to call at once for one key from two threads: the caller serialises it (Models::withWeights).
inline std::string stageOnnx(const std::filesystem::path &stageRoot, const std::filesystem::path &graphFile,
                             const std::vector<std::pair<std::string, std::filesystem::path>> &weights, std::string &why, int keepDays = 7) {
    namespace fs = std::filesystem;
    std::error_code ec;
    uint64_t key = 0xcbf29ce484222325ull;
    const auto mix = [&key](const std::string &text) {
        for (const char c : text)
            key = (key ^ static_cast<unsigned char>(c)) * 0x100000001b3ull;
        key = (key ^ 0xff) * 0x100000001b3ull;
    };
    const auto describe = [&](const fs::path &file) {
        mix(file.string());
        mix(std::to_string(fs::file_size(file, ec)));
        mix(std::to_string(static_cast<int64_t>(fs::last_write_time(file, ec).time_since_epoch().count())));
    };
    describe(graphFile);
    for (const auto &[location, file] : weights) {
        mix(location);
        describe(file);
    }
    char name[32];
    std::snprintf(name, sizeof name, "%016llx", static_cast<unsigned long long>(key));
    const fs::path dir = stageRoot / name;
    const fs::path staged = dir / graphFile.filename();

    const auto put = [&](const fs::path &from, const fs::path &to) {
        if (fs::is_regular_file(to, ec) && fs::file_size(to, ec) == fs::file_size(from, ec))
            return true; // staged before
        fs::create_directories(to.parent_path(), ec);
        fs::remove(to, ec);
        fs::create_hard_link(from, to, ec);
        if (!ec)
            return true;
        ec.clear();
        const fs::path part = to.string() + ".part"; // a copy is made whole before it takes its name
        fs::copy_file(from, part, fs::copy_options::overwrite_existing, ec);
        if (!ec)
            fs::rename(part, to, ec);
        if (ec) {
            const std::string cause = ec.message();
            fs::remove(part, ec);
            why = "cannot place " + to.filename().string() + " beside the graph in " + dir.string() + ": " + cause;
            return false;
        }
        return true;
    };
    if (!put(graphFile, staged))
        return {};
    for (const auto &[location, file] : weights)
        if (!put(file, dir / location))
            return {};
    fs::last_write_time(dir, fs::file_time_type::clock::now(), ec); // used now: the last to go

    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(24 * keepDays);
    for (fs::directory_iterator it(stageRoot, ec), end; !ec && it != end; it.increment(ec))
        if (it->path() != dir && it->is_directory(ec) && fs::last_write_time(it->path(), ec) < old)
            fs::remove_all(it->path(), ec);
    return staged.string();
}

} // namespace fugue_helper
