// The engine's own reason for a failure (#542). A component that cannot be built fails with the one
// sentence "cannot load component from '<file>'", and a model that does not run with "diffusion model
// compute failed": the reason (a missing tokenizer, sizes that do not match) goes to the engine's log
// as an error line and is lost to the caller. The helper keeps the last error line of the log and
// appends it to such a message.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>

namespace fugue_helper {

// An engine log line as the reason it states: the text without the "--- file:line" suffix the
// engine adds and without the line end. Empty when there is nothing to say.
inline std::string engineLogReason(const std::string &line) {
    std::string text = line;
    const std::string::size_type where = text.rfind(" --- ");
    if (where != std::string::npos)
        text.erase(where);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return text;
}

// The engine reads its `tokenizer` option as a list of slot settings ("main=FILE,clip-l=FILE"), so a path with a
// "=" or a "," in it would be taken apart. Empty when the path is safe to give it.
inline std::string tokenizerPathError(const std::string &path) {
    if (path.find_first_of("=,") == std::string::npos)
        return {};
    return "the tokenizer file " + path + " has a \"=\" or a \",\" in its path, which the engine reads as a setting; move or rename it";
}

// The longest reason appended: a file the engine failed to parse can put some of its content in the error, and the
// message goes to a remote client.
inline constexpr std::string::size_type kEngineReasonMax = 200;

inline std::string cappedReason(std::string reason) {
    if (reason.size() <= kEngineReasonMax)
        return reason;
    std::string::size_type cut = kEngineReasonMax;
    while (cut > 0 && (static_cast<unsigned char>(reason[cut]) & 0xC0) == 0x80) // not inside a UTF-8 character
        --cut;
    return reason.substr(0, cut) + "...";
}

// Whether an engine error says only what failed, not why: a component that could not be loaded, or a
// model or text encoder that did not run (#950: "diffusion model compute failed", the reason logged).
inline bool saysOnlyWhatFailed(const std::string &message) {
    for (const char *needle : {"cannot load component", "compute failed", "prompt encoding failed"})
        if (message.find(needle) != std::string::npos)
            return true;
    return false;
}

// `message` (the engine's last error) with the reason from its log when the message says only what
// failed. A message that already holds the reason is left as it is.
inline std::string withEngineReason(const std::string &message, const std::string &reason) {
    if (reason.empty() || !saysOnlyWhatFailed(message) || message.find(reason) != std::string::npos)
        return message;
    return message + " (the engine said: " + cappedReason(reason) + ")";
}

// Whether an engine log line says device memory ran short (#805): the engine's compute failures are
// reported to the caller as a bare "generation failed" (the DGL's "upscale failed"), and the line that
// names the shortage is only in the log. ggml's own allocation failures read the same way.
inline bool isMemoryShortage(const std::string &line) {
    std::string lower = line;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    for (const char *needle : {"not enough memory", "out of memory", "allocation failed", "failed to allocate", "outofdevicememory"})
        if (lower.find(needle) != std::string::npos)
            return true;
    return false;
}

// A DGL program wraps the engine's message in the positions it was thrown at ("line 15, column 13: line 10,
// column 12: upscale failed"): nothing the person wrote, so they are dropped (the log keeps them).
inline std::string withoutProgramPositions(std::string message) {
    static constexpr char kLine[] = "line ", kColumn[] = ", column ";
    for (std::string::size_type at = message.find(kLine); at != std::string::npos; at = message.find(kLine, at)) {
        std::string::size_type i = at + sizeof(kLine) - 1;
        const std::string::size_type digits = i;
        while (i < message.size() && std::isdigit(static_cast<unsigned char>(message[i])))
            ++i;
        bool position = i > digits && message.compare(i, sizeof(kColumn) - 1, kColumn) == 0;
        if (position) {
            i += sizeof(kColumn) - 1;
            const std::string::size_type column = i;
            while (i < message.size() && std::isdigit(static_cast<unsigned char>(message[i])))
                ++i;
            position = i > column && message.compare(i, 2, ": ") == 0;
            i += 2;
        }
        if (position)
            message.erase(at, i - at);
        else
            at += sizeof(kLine) - 1;
    }
    return message;
}

// The tile an upscale is tried again with after out of memory: half (a quarter of the memory), as a multiple of 16
// when it can be, never under 64; the same size when it cannot get smaller. 0 or less is the engine's own 512.
inline int64_t smallerUpscaleTile(int64_t tile) {
    constexpr int64_t kDefault = 512, kLeast = 64;
    const int64_t now = tile > 0 ? tile : kDefault;
    return std::max<int64_t>(kLeast, std::min(now, std::max<int64_t>(kLeast, (now / 2) / 16 * 16)));
}

} // namespace fugue_helper

namespace fugue_helper {

// The last error line of the engine's log, for the job that is running: reset when a job starts, so a line
// from an earlier job (one that went on to succeed, or failed another way) is never the reason of this one.
class EngineReason {
public:
    void record(const std::string &logLine) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_reason = engineLogReason(logLine);
        if (isMemoryShortage(m_reason))
            m_shortage = m_reason;
    }
    // A warning line: only a memory shortage is kept (the engine warns of it, then fails with a bare message).
    void recordWarning(const std::string &logLine) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (const std::string text = engineLogReason(logLine); isMemoryShortage(text))
            m_shortage = text;
    }
    void reset() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_reason.clear();
        m_shortage.clear();
    }
    // The last line of this job that said memory ran short ("... need 1808 MB device, available 625 MB"), or empty.
    std::string shortage() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_shortage;
    }
    // `message` with the reason when it applies; the reason is spent.
    std::string explain(const std::string &message) {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::string out = withEngineReason(message, m_reason);
        m_reason.clear();
        return out;
    }

private:
    std::mutex m_mutex;
    std::string m_reason;
    std::string m_shortage;
};

} // namespace fugue_helper
