#pragma once

// The two plain media files the helper reads and writes without a codec (it links none): a video as YUV4MPEG2 (4:2:0, full
// range) and a sound as WAV. No engine, so helper/test/media_file_test.cpp checks them alone.
//
// A clip's pixels are the engine's U8 [3, W, H, T] frames: interleaved RGB, row after row, frame after frame. A sound's samples
// are its F32 [channels, samples]: interleaved, one frame of every channel after another, as a WAV holds them.
//
// Every function returns "" when it worked, else what went wrong (the caller picks the error code).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fugue_helper {

// The size, rate and frame count of a YUV4MPEG2 file (4:2:0), from its header and its length.
struct Y4mInfo {
    int width = 0, height = 0, fps = 0, frames = 0;
};

inline std::string y4mInfo(const std::string &path, Y4mInfo &clip) {
    std::ifstream in(path, std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line) || line.rfind("YUV4MPEG2", 0) != 0)
        return path + " is not a YUV4MPEG2 video";
    clip = {};
    int num = 0, den = 1;
    bool is420 = true;
    std::istringstream fields(line);
    std::string field;
    fields >> field;
    while (fields >> field) {
        if (field[0] == 'W')
            clip.width = std::atoi(field.c_str() + 1);
        else if (field[0] == 'H')
            clip.height = std::atoi(field.c_str() + 1);
        else if (field[0] == 'F')
            std::sscanf(field.c_str() + 1, "%d:%d", &num, &den);
        else if (field[0] == 'C')
            is420 = field.compare(1, 3, "420") == 0;
    }
    if (!is420 || clip.width <= 0 || clip.height <= 0)
        return "a video must be YUV4MPEG2 4:2:0 with a size: " + path;
    clip.fps = std::max(1, den > 0 ? static_cast<int>(std::lround(double(num) / den)) : 16);
    std::error_code ignored;
    const auto total = static_cast<long long>(std::filesystem::file_size(path, ignored));
    const long long chroma = static_cast<long long>((clip.width + 1) / 2) * ((clip.height + 1) / 2);
    const long long frame = 6 + static_cast<long long>(clip.width) * clip.height + 2 * chroma; // "FRAME\n" and the planes
    clip.frames = static_cast<int>((total - static_cast<long long>(line.size()) - 1) / frame);
    if (clip.frames <= 0)
        return "the video has no frames: " + path;
    return {};
}

// `count` frames of interleaved RGB as YUV4MPEG2 (4:2:0, full range BT.601, chroma averaged over each 2x2 block).
inline std::string writeY4m(const std::string &path, const unsigned char *pixels, int64_t w, int64_t h, int64_t count, int fps) {
    if (!pixels || w <= 0 || h <= 0 || count <= 0)
        return "an empty video cannot be written to " + path;
    std::unique_ptr<FILE, int (*)(FILE *)> out(std::fopen(path.c_str(), "wb"), std::fclose);
    if (!out)
        return "cannot write " + path;
    std::fprintf(out.get(), "YUV4MPEG2 W%lld H%lld F%d:1 Ip A1:1 C420jpeg\n", static_cast<long long>(w), static_cast<long long>(h), fps > 0 ? fps : 16);
    const int64_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    std::vector<unsigned char> y(static_cast<size_t>(w * h)), u(static_cast<size_t>(cw * ch)), v(static_cast<size_t>(cw * ch));
    bool ok = true;
    for (int64_t f = 0; f < count && ok; ++f) {
        const unsigned char *frame = pixels + static_cast<size_t>(f * w * h * 3);
        for (int64_t j = 0; j < ch; ++j)
            for (int64_t i = 0; i < cw; ++i) {
                int su = 0, sv = 0, n = 0;
                for (int64_t dj = 0; dj < 2; ++dj)
                    for (int64_t di = 0; di < 2; ++di) {
                        const int64_t jj = std::min(h - 1, 2 * j + dj), ii = std::min(w - 1, 2 * i + di);
                        const unsigned char *p = frame + (jj * w + ii) * 3;
                        const float r = p[0], g = p[1], b = p[2];
                        y[static_cast<size_t>(jj * w + ii)] = static_cast<unsigned char>(std::lround(0.299f * r + 0.587f * g + 0.114f * b));
                        su += static_cast<int>(std::lround(128 - 0.168736f * r - 0.331264f * g + 0.5f * b));
                        sv += static_cast<int>(std::lround(128 + 0.5f * r - 0.418688f * g - 0.081312f * b));
                        ++n;
                    }
                u[static_cast<size_t>(j * cw + i)] = static_cast<unsigned char>(std::clamp((su + n / 2) / n, 0, 255));
                v[static_cast<size_t>(j * cw + i)] = static_cast<unsigned char>(std::clamp((sv + n / 2) / n, 0, 255));
            }
        ok = std::fputs("FRAME\n", out.get()) >= 0 && std::fwrite(y.data(), 1, y.size(), out.get()) == y.size() &&
             std::fwrite(u.data(), 1, u.size(), out.get()) == u.size() && std::fwrite(v.data(), 1, v.size(), out.get()) == v.size();
    }
    ok = (std::fclose(out.release()) == 0) && ok;
    return ok ? std::string() : "cannot write " + path;
}

// A YUV4MPEG2 clip as interleaved RGB (the inverse of writeY4m: the same full range BT.601 matrix, chroma repeated over its 2x2 block).
struct Y4mVideo {
    Y4mInfo info;
    std::vector<unsigned char> rgb; // frames x height x width x 3
};

inline std::string readY4m(const std::string &path, Y4mVideo &video) {
    if (const std::string why = y4mInfo(path, video.info); !why.empty())
        return why;
    const int64_t w = video.info.width, h = video.info.height, count = video.info.frames;
    std::unique_ptr<FILE, int (*)(FILE *)> in(std::fopen(path.c_str(), "rb"), std::fclose);
    char line[512];
    if (!in || !std::fgets(line, sizeof line, in.get()))
        return "cannot read " + path;
    const int64_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    std::vector<unsigned char> y(static_cast<size_t>(w * h)), u(static_cast<size_t>(cw * ch)), v(static_cast<size_t>(cw * ch));
    video.rgb.assign(static_cast<size_t>(count * w * h * 3), 0);
    for (int64_t f = 0; f < count; ++f) {
        if (!std::fgets(line, sizeof line, in.get()) || std::strncmp(line, "FRAME", 5) != 0 || std::fread(y.data(), 1, y.size(), in.get()) != y.size() ||
            std::fread(u.data(), 1, u.size(), in.get()) != u.size() || std::fread(v.data(), 1, v.size(), in.get()) != v.size())
            return "the video " + path + " ends inside frame " + std::to_string(f);
        unsigned char *frame = video.rgb.data() + static_cast<size_t>(f * w * h * 3);
        for (int64_t j = 0; j < h; ++j)
            for (int64_t i = 0; i < w; ++i) {
                const float Y = y[static_cast<size_t>(j * w + i)];
                const float U = u[static_cast<size_t>((j / 2) * cw + i / 2)] - 128.f;
                const float V = v[static_cast<size_t>((j / 2) * cw + i / 2)] - 128.f;
                unsigned char *p = frame + (j * w + i) * 3;
                p[0] = static_cast<unsigned char>(std::clamp(std::lround(Y + 1.402f * V), 0l, 255l));
                p[1] = static_cast<unsigned char>(std::clamp(std::lround(Y - 0.344136f * U - 0.714136f * V), 0l, 255l));
                p[2] = static_cast<unsigned char>(std::clamp(std::lround(Y + 1.772f * U), 0l, 255l));
            }
    }
    return {};
}

// A WAV file: 16-bit PCM or 32-bit float, any channels and rate. The samples are interleaved floats.
struct Wav {
    uint32_t rate = 0;
    int channels = 0;
    std::vector<float> samples; // frames x channels
    size_t frames() const { return channels > 0 ? samples.size() / static_cast<size_t>(channels) : 0; }
};

namespace wav_detail {
inline uint32_t le32(const unsigned char *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint16_t le16(const unsigned char *p) { return uint16_t(p[0] | p[1] << 8); }
inline void put32(std::string &out, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
inline void put16(std::string &out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>(v >> 8));
}
} // namespace wav_detail

inline std::string readWav(const std::string &path, Wav &wav) {
    std::ifstream in(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto *b = reinterpret_cast<const unsigned char *>(bytes.data());
    if (bytes.size() < 12 || std::memcmp(b, "RIFF", 4) != 0 || std::memcmp(b + 8, "WAVE", 4) != 0)
        return path + " is not a WAV file";
    uint16_t format = 0, bits = 0;
    const unsigned char *data = nullptr;
    size_t dataSize = 0;
    wav = {};
    for (size_t at = 12; at + 8 <= bytes.size();) {
        const size_t size = wav_detail::le32(b + at + 4), body = at + 8;
        if (std::memcmp(b + at, "fmt ", 4) == 0 && size >= 16 && body + size <= bytes.size()) {
            format = wav_detail::le16(b + body);
            wav.channels = wav_detail::le16(b + body + 2);
            wav.rate = wav_detail::le32(b + body + 4);
            bits = wav_detail::le16(b + body + 14);
            if (format == 0xFFFE && size >= 26)
                format = wav_detail::le16(b + body + 24); // WAVE_FORMAT_EXTENSIBLE: the sub-format's first two bytes
        } else if (std::memcmp(b + at, "data", 4) == 0) {
            data = b + body;
            dataSize = std::min(size, bytes.size() - body); // a streamed file may say more than it has (ffmpeg writes 0xFFFFFFFF); one that says 0 has no samples
            break;
        }
        at = body + size + (size & 1);
    }
    if (!data || wav.channels <= 0 || wav.rate == 0)
        return path + " is not a WAV file with sound in it";
    const bool isFloat = format == 3 && bits == 32, isPcm16 = format == 1 && bits == 16;
    if (!isFloat && !isPcm16)
        return "the WAV " + path + " must be 16-bit PCM or 32-bit float";
    const size_t width = bits / 8, count = dataSize / width / static_cast<size_t>(wav.channels) * static_cast<size_t>(wav.channels);
    if (count == 0)
        return "the WAV " + path + " has no samples";
    wav.samples.resize(count);
    for (size_t i = 0; i < count; ++i) {
        if (isFloat)
            std::memcpy(&wav.samples[i], data + i * 4, 4); // little endian, as every host the helper runs on
        else
            wav.samples[i] = static_cast<int16_t>(wav_detail::le16(data + i * 2)) / 32768.f;
    }
    return {};
}

// 32-bit float WAV of interleaved samples.
inline std::string writeWav(const std::string &path, const float *samples, int channels, size_t frames, uint32_t rate) {
    if (!samples || channels <= 0 || frames == 0 || rate == 0)
        return "empty sound cannot be written to " + path;
    const uint32_t bytes = static_cast<uint32_t>(frames * static_cast<size_t>(channels) * 4);
    std::string head = "RIFF";
    wav_detail::put32(head, 36 + bytes);
    head += "WAVEfmt ";
    wav_detail::put32(head, 16);
    wav_detail::put16(head, 3); // IEEE float
    wav_detail::put16(head, static_cast<uint16_t>(channels));
    wav_detail::put32(head, rate);
    wav_detail::put32(head, rate * static_cast<uint32_t>(channels) * 4);
    wav_detail::put16(head, static_cast<uint16_t>(channels * 4));
    wav_detail::put16(head, 32);
    head += "data";
    wav_detail::put32(head, bytes);
    std::ofstream out(path, std::ios::binary);
    out.write(head.data(), static_cast<std::streamsize>(head.size()));
    out.write(reinterpret_cast<const char *>(samples), bytes);
    return out.flush() ? std::string() : "cannot write " + path;
}

} // namespace fugue_helper
