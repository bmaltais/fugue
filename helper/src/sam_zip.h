// The SAM 2.1 bundle (a .zip with `*.encoder.onnx` and `*.decoder.onnx`, as the Hugging Face repository
// vietanhdev/segment-anything-2.1-onnx-models has them) unpacked once into a folder of its own, so ONNX Runtime loads the two graphs
// from files (the pack read them in memory). The archive is not trusted:
//   - only the two graphs are read, and each is written to a fixed name (encoder.onnx, decoder.onnx), never to the name the archive gives,
//     so no entry can land outside the folder; an entry that matches but is named with "..", a leading "/" or a "\" refuses the bundle;
//   - an entry's size is capped (the pack's 2 GiB; a SAM 2.1 graph is 100 to 300 MB), by what the archive declares and again while
//     writing (the decompressor stops at the declared size; the write stops at the cap), and so is the number of entries read;
//   - the folder is named by the bundle's SHA-256 (so a bundle fetched again, or at another path, finds its folder), each graph is
//     written under a part name of its own process and renamed into place (two helpers unpacking one bundle cannot cut each other's
//     file), a graph whose size is not the archive's is unpacked again, there must be room for both graphs on the disk, and the folders
//     unused for a week, and all but the two newest, are removed (the unpacked graphs are not counted in the fetch cache's quota).
// The reader is miniz (MIT) through the kuba zip wrapper, both vendored by the engine (thirdparty/zip.c, miniz.h): the helper links it
// already. The test (helper/test/sam_test.cpp) builds archives with the same library.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "sha256.h"
#include "zip.h"

namespace fugue_helper {

constexpr uint64_t kSamMaxPart = uint64_t(2) << 30; // a graph larger than this is not a SAM 2.1 export
constexpr long kSamMaxEntries = 10000;              // an archive of more entries than this is not a model bundle

struct SamUnpacked {
    std::string encoder, decoder; // the graphs' paths; empty when not unpacked
    std::string code;             // then why in a word: model_unsupported (the bundle is not one), disk_full (no room for it)
};

namespace sam_zip_detail {

inline bool endsWith(const std::string &text, const std::string &end) {
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

// A name that stays inside a folder: no "..", no leading "/", no "\", no NUL.
inline bool safeName(const std::string &name) {
    if (name.empty() || name[0] == '/' || name.find('\\') != std::string::npos || name.find('\0') != std::string::npos)
        return false;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t end = name.find('/', start);
        const std::string part = name.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (part == "..")
            return false;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return true;
}

struct Sink {
    std::FILE *file = nullptr;
    uint64_t written = 0, limit = 0;
    bool over = false;
};

inline size_t write(void *arg, uint64_t offset, const void *data, size_t size) {
    Sink &sink = *static_cast<Sink *>(arg);
    if (offset != sink.written || size > sink.limit - sink.written) {
        sink.over = true;
        return 0; // more than the archive declared, or than the cap: the extraction stops
    }
    if (std::fwrite(data, 1, size, sink.file) != size)
        return 0;
    sink.written += size;
    return size;
}

// A name for a part file no other process or call uses.
inline std::string partName(const std::string &role) {
    static std::atomic<unsigned> counter{0};
    return role + ".onnx.part." + std::to_string(::getpid()) + "." + std::to_string(counter++);
}

inline uint64_t fnv(const std::string &text) {
    uint64_t key = 0xcbf29ce484222325ull;
    for (const char c : text)
        key = (key ^ static_cast<unsigned char>(c)) * 0x100000001b3ull;
    return key;
}

inline std::string hexOfFile(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    Sha256 hash;
    std::vector<unsigned char> chunk(1u << 20);
    while (in) {
        in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        hash.update(chunk.data(), static_cast<std::size_t>(in.gcount()));
    }
    return in.eof() ? hash.hex() : std::string();
}

} // namespace sam_zip_detail

// The file that remembers which folder (by SHA-256) a bundle's path, size and time had: the bundle is not hashed again for each job.
inline std::filesystem::path samKeyFile(const std::filesystem::path &root, const std::filesystem::path &bundle) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string identity = fs::absolute(bundle, ec).string() + "|" + std::to_string(fs::file_size(bundle, ec)) + "|" +
                                 std::to_string(static_cast<int64_t>(fs::last_write_time(bundle, ec).time_since_epoch().count()));
    char name[40];
    std::snprintf(name, sizeof name, ".key-%016llx", static_cast<unsigned long long>(sam_zip_detail::fnv(identity)));
    return root / name;
}

// The folder under `root` for a bundle of this SHA-256.
inline std::filesystem::path samFolder(const std::filesystem::path &root, const std::string &sha256) {
    return root / ("sam-" + sha256.substr(0, 32));
}

// The bundle's two graphs, unpacked under `root` (once: a second call finds them whole), or empty with `why` and `code`. `maxPart` is the
// size cap of one graph and `reserve` the disk space to leave besides the graphs (the tests change them). `sha256` is the bundle's, when
// the caller knows it (else it is computed once for each path, size and time).
inline SamUnpacked samUnpack(const std::filesystem::path &bundle, const std::filesystem::path &root, std::string &why, uint64_t maxPart = kSamMaxPart,
                             int keepDays = 7, uint64_t reserve = uint64_t(256) << 20, const std::string &sha256 = {}) {
    namespace fs = std::filesystem;
    using namespace sam_zip_detail;
    std::error_code ec;
    why.clear();
    SamUnpacked result;
    result.code = "model_unsupported";
    const std::string file = bundle.filename().string();

    struct Closer {
        zip_t *zip;
        ~Closer() {
            if (zip)
                zip_close(zip);
        }
    };
    zip_t *opened = zip_open(bundle.c_str(), 0, 'r');
    if (!opened) {
        why = file + " is not a zip file: a SAM 2.1 model is a bundle with *.encoder.onnx and *.decoder.onnx inside.";
        return result;
    }
    Closer closer{opened};
    const ssize_t entries = zip_entries_total(opened);
    if (entries < 0 || entries > kSamMaxEntries) {
        why = file + " is not a SAM 2.1 model bundle: it holds " + std::to_string(entries) + " entries.";
        return result;
    }

    // The plan: the two entries, judged before anything is written.
    struct Part {
        ssize_t index = -1;
        uint64_t size = 0;
        std::string name;
    } encoderPart, decoderPart;
    for (ssize_t i = 0; i < entries; ++i) {
        if (zip_entry_openbyindex(opened, size_t(i)) < 0) {
            why = file + ": cannot read entry " + std::to_string(i) + " of the bundle.";
            return result;
        }
        const std::string name = zip_entry_name(opened) ? zip_entry_name(opened) : "";
        const bool isDir = zip_entry_isdir(opened) != 0;
        const bool isEncoder = !isDir && endsWith(name, ".encoder.onnx"), isDecoder = !isDir && endsWith(name, ".decoder.onnx");
        const uint64_t size = zip_entry_size(opened);
        zip_entry_close(opened);
        if (!isEncoder && !isDecoder)
            continue;
        Part &part = isEncoder ? encoderPart : decoderPart;
        const std::string role = isEncoder ? "encoder" : "decoder";
        if (!safeName(name))
            why = file + ": " + name + " is named outside its folder.";
        else if (part.index >= 0)
            why = file + " has more than one *." + role + ".onnx inside.";
        else if (size > maxPart)
            why = file + ": " + name + " is too large to be a SAM 2.1 model.";
        if (!why.empty())
            return result;
        part = {i, size, name};
    }
    if (encoderPart.index < 0 || decoderPart.index < 0) {
        why = file + " has no *.encoder.onnx and *.decoder.onnx inside.";
        return result;
    }

    // Its folder, by the bundle's SHA-256.
    fs::create_directories(root, ec);
    const fs::path keyFile = samKeyFile(root, bundle);
    std::string sha = sha256;
    if (sha.empty()) {
        std::ifstream in(keyFile);
        std::getline(in, sha);
        if (sha.size() != 64)
            sha.clear();
    }
    if (sha.empty()) {
        sha = hexOfFile(bundle);
        if (sha.size() != 64) {
            why = "cannot read " + bundle.string();
            return result;
        }
        std::ofstream(keyFile, std::ios::trunc) << sha << "\n";
    }
    const fs::path dir = samFolder(root, sha);
    const fs::path encoder = dir / "encoder.onnx", decoder = dir / "decoder.onnx";
    const auto whole = [&](const fs::path &graph, const Part &part) {
        return fs::is_regular_file(graph, ec) && fs::file_size(graph, ec) == part.size;
    };
    const auto touch = [&] { fs::last_write_time(dir, fs::file_time_type::clock::now(), ec); };
    if (whole(encoder, encoderPart) && whole(decoder, decoderPart)) {
        touch();
        return {encoder.string(), decoder.string(), {}};
    }

    // Room for both graphs (and a reserve) on the disk, before a byte is written.
    fs::create_directories(dir, ec);
    if (ec) {
        why = "cannot make " + dir.string() + ": " + ec.message();
        return result;
    }
    const uint64_t need = encoderPart.size + decoderPart.size;
    const fs::space_info space = fs::space(dir, ec);
    if (!ec && space.available < need + reserve) {
        why = "no room to unpack " + file + ": its graphs take " + std::to_string(need) + " bytes and " + std::to_string(space.available) +
              " are free in " + root.string();
        result.code = "disk_full";
        return result;
    }

    std::vector<fs::path> mine; // the parts of this call: the only files it removes
    const auto fail = [&](const std::string &reason) {
        for (const fs::path &part : mine)
            fs::remove(part, ec);
        why = reason;
    };
    for (const auto &[role, part] : {std::pair<std::string, const Part &>{"encoder", encoderPart}, {"decoder", decoderPart}}) {
        const fs::path target = dir / (role + ".onnx");
        if (whole(target, part))
            continue;
        if (zip_entry_openbyindex(opened, size_t(part.index)) < 0) {
            fail(file + ": cannot read " + part.name + ".");
            return result;
        }
        const fs::path temp = dir / partName(role);
        mine.push_back(temp);
        Sink sink;
        sink.file = std::fopen(temp.c_str(), "wb");
        sink.limit = part.size;
        if (!sink.file) {
            zip_entry_close(opened);
            fail("cannot write " + temp.string());
            return result;
        }
        const int extracted = zip_entry_extract(opened, write, &sink);
        const bool flushed = std::fflush(sink.file) == 0 && ::fsync(::fileno(sink.file)) == 0;
        const bool closed = std::fclose(sink.file) == 0;
        zip_entry_close(opened);
        if (extracted != 0 || sink.over || sink.written != part.size || !flushed || !closed) {
            fail(file + ": " + part.name + " cannot be unpacked (it is damaged, larger than it says, or the disk is full).");
            return result;
        }
        fs::rename(temp, target, ec);
        if (ec) {
            fail("cannot write " + target.string() + ": " + ec.message());
            return result;
        }
    }
    touch();
    // Folders not used for a week, and all but the two newest, go (the others are another bundle's, or not ours).
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(24 * keepDays);
    std::vector<std::pair<fs::file_time_type, fs::path>> others;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        if (it->path() != dir && it->path().filename().string().rfind("sam-", 0) == 0 && it->is_directory(ec))
            others.emplace_back(fs::last_write_time(it->path(), ec), it->path());
    std::sort(others.begin(), others.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    for (std::size_t i = 0; i < others.size(); ++i)
        if (others[i].first < old || i >= 1)
            fs::remove_all(others[i].second, ec);
    return {encoder.string(), decoder.string(), {}};
}

// Removes a bundle's unpacked folder (a graph in it did not pass its checks): the next job unpacks it again.
inline void samForget(const std::string &graph) {
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(graph).parent_path(), ec);
}

} // namespace fugue_helper
