// The helper's plain media files (helper/src/media_file.h): a YUV4MPEG2 clip written and read back, and a WAV written and read back.
// No engine, no model. Run: cmake --build build-helper-<backend> --target fugue-helper-media-file-test && ctest --test-dir build-helper-<backend>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

#include "media_file.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

std::string bytesOf(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A smooth clip: chroma that changes slowly over the 2x2 blocks, so the 4:2:0 round trip is within a few levels.
std::vector<unsigned char> gradient(int w, int h, int frames) {
    std::vector<unsigned char> rgb(static_cast<size_t>(w) * h * frames * 3);
    for (int f = 0; f < frames; ++f)
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i) {
                unsigned char *p = &rgb[(static_cast<size_t>(f) * h * w + static_cast<size_t>(j) * w + i) * 3];
                p[0] = static_cast<unsigned char>(40 + 4 * i + f);
                p[1] = static_cast<unsigned char>(60 + 3 * j);
                p[2] = static_cast<unsigned char>(100 + 2 * (i + j));
            }
    return rgb;
}

} // namespace

int main() {
    const auto dir = std::filesystem::temp_directory_path() / ("fugue-media-file-test-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);

    // A clip: its header, its length, and the pixels within the 4:2:0 rounding; writing what was read gives the same bytes again.
    const int w = 18, h = 10, frames = 3, fps = 24;
    const auto rgb = gradient(w, h, frames);
    const std::string first = (dir / "first.y4m").string(), second = (dir / "second.y4m").string();
    expect(writeY4m(first, rgb.data(), w, h, frames, fps).empty(), "a clip is written");
    Y4mInfo info;
    expect(y4mInfo(first, info).empty() && info.width == w && info.height == h && info.fps == fps && info.frames == frames, "its header and length are read");
    Y4mVideo clip;
    expect(readY4m(first, clip).empty() && clip.rgb.size() == rgb.size(), "its pixels are read");
    int worst = 0;
    for (size_t i = 0; i < rgb.size() && i < clip.rgb.size(); ++i)
        worst = std::max(worst, std::abs(int(rgb[i]) - int(clip.rgb[i])));
    expect(worst <= 6, "they match the pixels written within the 4:2:0 rounding (worst " + std::to_string(worst) + ")");
    expect(writeY4m(second, clip.rgb.data(), w, h, frames, fps).empty() && bytesOf(first) == bytesOf(second), "writing what was read gives the same file");
    expect(!writeY4m(second, nullptr, w, h, frames, fps).empty() && !writeY4m(second, rgb.data(), w, h, 0, fps).empty(), "an empty clip is refused");
    {
        std::ofstream(dir / "not.y4m") << "hello";
        Y4mVideo bad;
        expect(!readY4m((dir / "not.y4m").string(), bad).empty() && !readY4m((dir / "missing.y4m").string(), bad).empty(), "a file that is no clip is refused");
        std::string cut = bytesOf(first);
        cut.resize(cut.size() - 20); // the last frame ends early
        std::ofstream(dir / "cut.y4m", std::ios::binary) << cut;
        expect(!readY4m((dir / "cut.y4m").string(), bad).empty() || bad.info.frames == frames - 1, "a clip cut short is a shorter clip or an error");
    }

    // A sound: two channels, written as 32-bit float and read back exactly.
    std::vector<float> sound;
    for (int i = 0; i < 100; ++i) {
        sound.push_back(std::sin(i * 0.1f));
        sound.push_back(-0.5f * std::cos(i * 0.07f));
    }
    const std::string wavPath = (dir / "sound.wav").string(), again = (dir / "again.wav").string();
    expect(writeWav(wavPath, sound.data(), 2, 100, 48000).empty(), "a sound is written");
    Wav wav;
    expect(readWav(wavPath, wav).empty() && wav.rate == 48000 && wav.channels == 2 && wav.frames() == 100 && wav.samples == sound, "it reads back exactly");
    expect(writeWav(again, wav.samples.data(), wav.channels, wav.frames(), wav.rate).empty() && bytesOf(wavPath) == bytesOf(again), "writing what was read gives the same file");
    expect(bytesOf(wavPath).size() == 44 + 100 * 2 * 4, "the file is a 44-byte header and the samples");

    // A 16-bit PCM file (what ffmpeg writes by default) reads as floats; other formats are refused.
    {
        std::string pcm = "RIFF";
        wav_detail::put32(pcm, 36 + 8);
        pcm += "WAVEfmt ";
        wav_detail::put32(pcm, 16);
        wav_detail::put16(pcm, 1);
        wav_detail::put16(pcm, 1);
        wav_detail::put32(pcm, 16000);
        wav_detail::put32(pcm, 32000);
        wav_detail::put16(pcm, 2);
        wav_detail::put16(pcm, 16);
        pcm += "data";
        wav_detail::put32(pcm, 8);
        for (const int16_t v : {0, 16384, -16384, -32768})
            wav_detail::put16(pcm, static_cast<uint16_t>(v));
        std::ofstream(dir / "pcm.wav", std::ios::binary) << pcm;
        Wav small;
        expect(readWav((dir / "pcm.wav").string(), small).empty() && small.rate == 16000 && small.channels == 1 && small.samples == std::vector<float>({0.f, 0.5f, -0.5f, -1.f}),
               "16-bit PCM reads as floats");
        pcm[34] = 8; // 8 bits a sample
        std::ofstream(dir / "pcm8.wav", std::ios::binary) << pcm;
        expect(!readWav((dir / "pcm8.wav").string(), small).empty() && !readWav((dir / "not.y4m").string(), small).empty(), "another sample format and a file that is no WAV are refused");
    }
    expect(!writeWav(again, nullptr, 2, 100, 48000).empty() && !writeWav(again, sound.data(), 0, 100, 48000).empty(), "no sound is refused");

    std::filesystem::remove_all(dir);
    return failures ? 1 : 0;
}
