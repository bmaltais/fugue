// BERT's uncased WordPiece tokenizer, as the Find by Text pack's Python does it (examples/packs/io.github.bmaltais.fugue-segment/find-by-text,
// `WordPiece`): lowercase, NFD without the combining marks, split at whitespace, punctuation and CJK characters, then the longest vocabulary
// match from the left of each word (`##` for the rest), the whole word [UNK] when a piece is missing or the word has more than 100 characters.
// No ONNX Runtime and no libraries: tested alone (helper/test/dino_test.cpp) against that Python's ids.
//
// What is not the pack's: Unicode's tables are generated for the characters that matter to the bert-base-uncased vocabulary
// (wordpiece_tables.h, src/data/gen_wordpiece_tables.py), so a character that is in no vocabulary entry and becomes nothing in it makes [UNK]
// here too, but is not normalised; and the final sigma (Python's lower() writes a word-final capital sigma as a final sigma) is the ordinary one.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "wordpiece_tables.h"

namespace fugue_helper {

namespace wordpiece_detail {

inline bool inRanges(const wordpiece_tables::WordRange *ranges, std::size_t count, uint32_t c) {
    const wordpiece_tables::WordRange *end = ranges + count;
    const wordpiece_tables::WordRange *found =
        std::upper_bound(ranges, end, c, [](uint32_t value, const wordpiece_tables::WordRange &r) { return value < r.first; });
    return found != ranges && c <= (found - 1)->last;
}

template <std::size_t N> inline bool inRanges(const wordpiece_tables::WordRange (&ranges)[N], uint32_t c) { return inRanges(ranges, N, c); }

inline bool isSpace(uint32_t c) { return inRanges(wordpiece_tables::kSpace, c); }
inline bool isControl(uint32_t c) { return inRanges(wordpiece_tables::kControl, c); }
inline bool isPunctuation(uint32_t c) {
    if (c < 128)
        return !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')); // ASCII that is not a letter or digit
    return inRanges(wordpiece_tables::kPunctuation, c);
}
inline bool isCjk(uint32_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x20000 && c <= 0x2A6DF) || (c >= 0xF900 && c <= 0xFAFF);
}

// UTF-8 to code points (the text is valid UTF-8: the op checks; a bad byte is U+FFFD).
inline std::u32string decode(std::string_view text) {
    std::u32string out;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char b = static_cast<unsigned char>(text[i]);
        const int extra = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : -1;
        if (extra < 0 || i + std::size_t(extra) >= text.size() + (extra == 0 ? 1 : 0)) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        uint32_t c = extra == 0 ? b : extra == 1 ? (b & 0x1F) : extra == 2 ? (b & 0x0F) : (b & 0x07);
        for (int k = 1; k <= extra; ++k)
            c = (c << 6) | (static_cast<unsigned char>(text[i + std::size_t(k)]) & 0x3F);
        out.push_back(c);
        i += std::size_t(extra) + 1;
    }
    return out;
}

inline void appendUtf8(std::string &out, uint32_t c) {
    if (c < 0x80) {
        out.push_back(char(c));
    } else if (c < 0x800) {
        out.push_back(char(0xC0 | (c >> 6)));
        out.push_back(char(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        out.push_back(char(0xE0 | (c >> 12)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(char(0x80 | (c & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (c >> 18)));
        out.push_back(char(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(char(0x80 | (c & 0x3F)));
    }
}

// lower(), NFD, and the combining marks taken out, of one character.
inline void normalise(uint32_t c, std::u32string &out) {
    if (c < 0x80) {
        out.push_back(c >= 'A' && c <= 'Z' ? c + 32 : c);
        return;
    }
    if (c >= 0xAC00 && c <= 0xD7A3) { // a Hangul syllable: its jamo (Unicode 3.12), none of them a mark
        const uint32_t s = c - 0xAC00;
        out.push_back(0x1100 + s / 588);
        out.push_back(0x1161 + (s % 588) / 28);
        if (s % 28)
            out.push_back(0x11A7 + s % 28);
        return;
    }
    if (inRanges(wordpiece_tables::kDropped, c))
        return;
    const auto *begin = std::begin(wordpiece_tables::kMapped);
    const auto *end = std::end(wordpiece_tables::kMapped);
    const auto *found = std::lower_bound(begin, end, c, [](const wordpiece_tables::Mapped &m, uint32_t value) { return m.from < value; });
    if (found != end && found->from == c) {
        for (uint32_t to : found->to)
            if (to)
                out.push_back(to);
        return;
    }
    out.push_back(c);
}

} // namespace wordpiece_detail

class WordPiece {
public:
    // `vocabulary`: one token a line, a token's id its line's number from 0 (a later line of the same token wins, as a Python dict does).
    explicit WordPiece(std::string_view vocabulary) {
        int id = 0;
        for (std::size_t start = 0; start <= vocabulary.size();) {
            std::size_t end = vocabulary.find('\n', start);
            if (end == std::string_view::npos) {
                if (start == vocabulary.size())
                    break; // no line after the last newline
                end = vocabulary.size();
            }
            std::size_t stop = end;
            if (stop > start && vocabulary[stop - 1] == '\r')
                --stop;
            m_vocab[std::string(vocabulary.substr(start, stop - start))] = id++;
            start = end + 1;
        }
        const auto unk = m_vocab.find("[UNK]");
        m_unk = unk == m_vocab.end() ? -1 : unk->second;
    }

    bool ok() const { return m_unk >= 0 && m_vocab.count("[CLS]") && m_vocab.count("[SEP]") && m_vocab.count("."); }
    std::size_t size() const { return m_vocab.size(); }
    // The id of a token, or -1.
    int id(const std::string &token) const {
        const auto found = m_vocab.find(token);
        return found == m_vocab.end() ? -1 : found->second;
    }

    // The words of a text: lowercased, no accents, split at punctuation and CJK characters (each its own word) and at whitespace.
    static std::vector<std::u32string> words(std::string_view text) {
        std::u32string normal;
        for (const uint32_t c : wordpiece_detail::decode(text))
            wordpiece_detail::normalise(c, normal);
        std::vector<std::u32string> out;
        std::u32string current;
        for (const uint32_t c : normal) {
            const bool space = wordpiece_detail::isSpace(c);
            if (space || wordpiece_detail::isControl(c) || c == 0) {
                if (!current.empty() && space) {
                    out.push_back(current);
                    current.clear();
                }
            } else if (wordpiece_detail::isPunctuation(c) || wordpiece_detail::isCjk(c)) {
                if (!current.empty()) {
                    out.push_back(current);
                    current.clear();
                }
                out.push_back(std::u32string(1, c));
            } else {
                current.push_back(c);
            }
        }
        if (!current.empty())
            out.push_back(current);
        return out;
    }

    // The ids of one word: the longest piece from the left each time; [UNK] alone when it is over 100 characters or a piece is missing.
    std::vector<int> piece(const std::u32string &word) const {
        if (word.size() > 100)
            return {m_unk};
        std::vector<int> ids;
        std::size_t start = 0;
        while (start < word.size()) {
            std::size_t end = word.size();
            int found = -1;
            while (end > start) {
                std::string part = start ? "##" : "";
                for (std::size_t i = start; i < end; ++i)
                    wordpiece_detail::appendUtf8(part, word[i]);
                const auto at = m_vocab.find(part);
                if (at != m_vocab.end()) {
                    found = at->second;
                    break;
                }
                --end;
            }
            if (found < 0)
                return {m_unk};
            ids.push_back(found);
            start = end;
        }
        return ids;
    }

    std::vector<int> encode(std::string_view text) const {
        std::vector<int> ids;
        for (const std::u32string &word : words(text))
            for (const int id : piece(word))
                ids.push_back(id);
        return ids;
    }

private:
    std::unordered_map<std::string, int> m_vocab;
    int m_unk = -1;
};

} // namespace fugue_helper
