// The SAM 2.1 bundle (a .zip with `*.encoder.onnx` and `*.decoder.onnx`, as the Hugging Face repository
// vietanhdev/segment-anything-2.1-onnx-models has them) unpacked once into a folder of its own, so ONNX Runtime loads the two graphs
// from files (the pack read them in memory). The archive is not trusted:
//   - only the two graphs are read, and each is written to a fixed name (encoder.onnx, decoder.onnx), never to the name the archive gives,
//     so no entry can land outside the folder; an entry that matches but is named with "..", a leading "/" or a "\" refuses the bundle;
//   - an entry's size is capped (the pack's 2 GiB; a SAM 2.1 graph is 100 to 300 MB), by what the archive declares and again while
//     writing (the decompressor stops at the declared size; the write stops at the cap), and so is the number of entries read;
//   - the folder is named by the bundle's path, size and time, made whole by renames, and the folders unused for a week are removed.
// The reader is miniz (MIT) through the kuba zip wrapper, both vendored by the engine (thirdparty/zip.c, miniz.h): the helper links it
// already. The test (helper/test/sam_test.cpp) builds archives with the same library.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "zip.h"

namespace fugue_helper {

constexpr uint64_t kSamMaxPart = uint64_t(2) << 30; // a graph larger than this is not a SAM 2.1 export
constexpr long kSamMaxEntries = 10000;              // an archive of more entries than this is not a model bundle

struct SamUnpacked {
    std::string encoder, decoder; // the graphs' paths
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

} // namespace sam_zip_detail

// The folder under `root` for a bundle: its path, size and time make the name, so the same file finds its folder again.
inline std::filesystem::path samFolder(const std::filesystem::path &root, const std::filesystem::path &bundle) {
    namespace fs = std::filesystem;
    std::error_code ec;
    uint64_t key = 0xcbf29ce484222325ull;
    const auto mix = [&key](const std::string &text) {
        for (const char c : text)
            key = (key ^ static_cast<unsigned char>(c)) * 0x100000001b3ull;
        key = (key ^ 0xff) * 0x100000001b3ull;
    };
    mix(fs::absolute(bundle, ec).string());
    mix(std::to_string(fs::file_size(bundle, ec)));
    mix(std::to_string(static_cast<int64_t>(fs::last_write_time(bundle, ec).time_since_epoch().count())));
    char name[32];
    std::snprintf(name, sizeof name, "sam-%016llx", static_cast<unsigned long long>(key));
    return root / name;
}

// The bundle's two graphs, unpacked under `root` (once: a second call finds them), or empty and `why`. `maxPart` is the size cap of one
// graph (the tests lower it).
inline SamUnpacked samUnpack(const std::filesystem::path &bundle, const std::filesystem::path &root, std::string &why, uint64_t maxPart = kSamMaxPart,
                             int keepDays = 7) {
    namespace fs = std::filesystem;
    using namespace sam_zip_detail;
    std::error_code ec;
    const std::string file = bundle.filename().string();
    const fs::path dir = samFolder(root, bundle);
    const fs::path encoder = dir / "encoder.onnx", decoder = dir / "decoder.onnx";
    const auto touch = [&] { fs::last_write_time(dir, fs::file_time_type::clock::now(), ec); };
    if (fs::is_regular_file(encoder, ec) && fs::is_regular_file(decoder, ec)) {
        touch();
        return {encoder.string(), decoder.string()};
    }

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
        return {};
    }
    Closer closer{opened};
    const ssize_t entries = zip_entries_total(opened);
    if (entries < 0 || entries > kSamMaxEntries) {
        why = file + " is not a SAM 2.1 model bundle: it holds " + std::to_string(entries) + " entries.";
        return {};
    }
    fs::create_directories(dir, ec);
    if (ec) {
        why = "cannot make " + dir.string() + ": " + ec.message();
        return {};
    }
    bool gotEncoder = false, gotDecoder = false;
    const auto fail = [&](const std::string &reason) {
        fs::remove(dir / "encoder.onnx.part", ec);
        fs::remove(dir / "decoder.onnx.part", ec);
        why = reason;
    };
    for (ssize_t i = 0; i < entries; ++i) {
        if (zip_entry_openbyindex(opened, size_t(i)) < 0) {
            fail(file + ": cannot read entry " + std::to_string(i) + " of the bundle.");
            return {};
        }
        const std::string name = zip_entry_name(opened) ? zip_entry_name(opened) : "";
        const bool isDir = zip_entry_isdir(opened) != 0;
        const bool isEncoder = !isDir && endsWith(name, ".encoder.onnx"), isDecoder = !isDir && endsWith(name, ".decoder.onnx");
        if (!isEncoder && !isDecoder) {
            zip_entry_close(opened);
            continue;
        }
        const std::string role = isEncoder ? "encoder" : "decoder";
        bool &got = isEncoder ? gotEncoder : gotDecoder;
        const uint64_t size = zip_entry_size(opened);
        std::string refuse;
        if (!safeName(name))
            refuse = file + ": " + name + " is named outside its folder.";
        else if (got)
            refuse = file + " has more than one *." + role + ".onnx inside.";
        else if (size > maxPart)
            refuse = file + ": " + name + " is too large to be a SAM 2.1 model.";
        if (!refuse.empty()) {
            zip_entry_close(opened);
            fail(refuse);
            return {};
        }
        const fs::path part = dir / (role + ".onnx.part");
        Sink sink;
        sink.file = std::fopen(part.c_str(), "wb");
        sink.limit = size;
        if (!sink.file) {
            zip_entry_close(opened);
            fail("cannot write " + part.string());
            return {};
        }
        const int extracted = zip_entry_extract(opened, write, &sink);
        const bool closed = std::fclose(sink.file) == 0;
        zip_entry_close(opened);
        if (extracted != 0 || sink.over || sink.written != size || !closed) {
            fail(file + ": " + name + " cannot be unpacked (it is damaged or larger than it says).");
            return {};
        }
        fs::rename(part, dir / (role + ".onnx"), ec);
        if (ec) {
            fail("cannot write " + (dir / (role + ".onnx")).string() + ": " + ec.message());
            return {};
        }
        got = true;
    }
    if (!gotEncoder || !gotDecoder) {
        fail(file + " has no *.encoder.onnx and *.decoder.onnx inside.");
        fs::remove(encoder, ec);
        fs::remove(decoder, ec);
        return {};
    }
    touch();
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(24 * keepDays);
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        if (it->path() != dir && it->path().filename().string().rfind("sam-", 0) == 0 && it->is_directory(ec) &&
            fs::last_write_time(it->path(), ec) < old)
            fs::remove_all(it->path(), ec);
    return {encoder.string(), decoder.string()};
}

} // namespace fugue_helper
