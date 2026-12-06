// image.segment (SAM 2.1, spec 8.1): what needs neither ONNX Runtime nor the archive library, so it is tested on its own
// (helper/test/sam_test.cpp): the prompts from the node's text, the decoder's point tensors, the choice among the decoder's masks
// (the pack's weights / fill_unsure / look), the mask from the logits, the check of the encoder's and the decoder's graphs, and the
// cache of the last pictures' embeddings.
//
// It follows the Segment by Points or Box pack's Python (templates/*/packs/io.github.bmaltais.fugue-segment/segment/segment.py) to the
// float where it works on floats. The picture goes in as for BiRefNet (birefnet.h's birefnetInput: transparent part white, Pillow's
// bilinear resize to the encoder's size, ImageNet's mean and deviation). The model is the pair of graphs of a SAM 2.1 bundle: the
// encoder makes embeddings of the picture once, the small decoder turns them and the prompts (coordinates in the 1024 x 1024 space,
// labels 1 include, 0 exclude, 2 and 3 the box's corners, put first) into [1, n, h, w] logit maps and their n predicted IoUs.
// The pure parts, as birefnet.h's: no Ort types here; sam_zip.h unpacks the bundle, main.cpp runs the sessions.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "birefnet.h" // birefnetInput, birefnetSize and the size limits: the same input as BiRefNet's
#include "onnx_file.h"
#include "pil_resize.h"

namespace fugue_helper {

constexpr int kSamModelSide = 1024; // the side of the space the prompts are given in
constexpr double kSamChecked = 0.05, kSamLoaded = 0.2, kSamEncoded = 0.8, kSamDecoded = 0.95; // the bar's steps; it never goes back
constexpr std::size_t kSamCacheEntries = 2;                                                   // pictures whose embeddings are kept
constexpr std::size_t kSamCacheBytes = std::size_t(128) << 20;                                // the embeddings kept, in all (a base+ picture's are about 16 MB)

// ---- the prompts ----

struct SamPrompts {
    std::vector<std::array<double, 2>> include, exclude;
    std::vector<std::array<double, 4>> boxes; // each as (left, top, right, bottom)
};

// One object's prompts: the points, and the box when it has one.
struct SamObject {
    std::vector<std::array<double, 2>> include, exclude;
    bool hasBox = false;
    std::array<double, 4> box{};
};

namespace sam_detail {

inline bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r' || c == '\n'; }

inline std::string strip(const std::string &text) {
    std::size_t a = 0, b = text.size();
    while (a < b && isSpace(text[a]))
        ++a;
    while (b > a && isSpace(text[b - 1]))
        --b;
    return text.substr(a, b - a);
}

// The lines of `text` as Python's str.splitlines() (the ASCII separators).
inline std::vector<std::string> lines(const std::string &text) {
    std::vector<std::string> out;
    std::string current;
    bool any = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n' || c == '\r' || c == '\v' || c == '\f' || c == '\x1c' || c == '\x1d' || c == '\x1e') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
            out.push_back(current);
            current.clear();
            any = false;
        } else {
            current += c;
            any = true;
        }
    }
    if (any)
        out.push_back(current);
    return out;
}

// The pack's NUMBER at `i` (`[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?`): its length, 0 when none starts there.
inline std::size_t numberAt(const std::string &s, std::size_t i) {
    const auto digit = [&](std::size_t p) { return p < s.size() && s[p] >= '0' && s[p] <= '9'; };
    std::size_t p = i;
    if (p < s.size() && (s[p] == '-' || s[p] == '+'))
        ++p;
    if (digit(p)) {
        while (digit(p))
            ++p;
        if (p < s.size() && s[p] == '.') {
            ++p;
            while (digit(p))
                ++p;
        }
    } else if (p < s.size() && s[p] == '.' && digit(p + 1)) {
        ++p;
        while (digit(p))
            ++p;
    } else {
        return 0;
    }
    if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
        std::size_t q = p + 1;
        if (q < s.size() && (s[q] == '-' || s[q] == '+'))
            ++q;
        if (digit(q)) {
            while (digit(q))
                ++q;
            p = q;
        }
    }
    return p - i;
}

// Rows of `count` numbers each (separated by spaces, commas or semicolons); blank lines and lines starting with # are skipped.
inline bool rows(const std::string &text, std::size_t count, const std::string &what, std::vector<std::vector<double>> &out, std::string &why) {
    int number = 0;
    for (const std::string &raw : lines(text)) {
        ++number;
        const std::string line = strip(raw);
        if (line.empty() || line[0] == '#')
            continue;
        std::vector<double> values;
        bool junk = false;
        for (std::size_t i = 0; i < line.size();) {
            const char c = line[i];
            if (c == ' ' || c == '\t' || c == ',' || c == ';') {
                ++i;
                continue;
            }
            const std::size_t n = numberAt(line, i);
            if (n == 0) {
                junk = true;
                break;
            }
            values.push_back(std::strtod(line.substr(i, n).c_str(), nullptr));
            i += n;
        }
        if (junk) {
            why = what + ", line " + std::to_string(number) + ": \"" + line + "\" is not numbers.";
            return false;
        }
        if (values.size() != count) {
            why = what + ", line " + std::to_string(number) + ": expected " + std::to_string(count) + " numbers, got " + std::to_string(values.size()) + ".";
            return false;
        }
        out.push_back(std::move(values));
    }
    return true;
}

inline std::string g(double v) {
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "%g", v);
    return buffer;
}

inline bool inside(double x, double y, int width, int height, const std::string &what, std::string &why) {
    if (0 <= x && x <= width && 0 <= y && y <= height)
        return true;
    why = what + " (" + g(x) + ", " + g(y) + ") is outside the picture, which is " + std::to_string(width) + " x " + std::to_string(height) +
          " pixels (x goes right, y goes down from the top left).";
    return false;
}

} // namespace sam_detail

// The prompts from the node's three texts, in the picture's pixels; empty when fine, else why not (the pack's parse_prompts).
inline std::string samParsePrompts(const std::string &positive, const std::string &negative, const std::string &box, int width, int height,
                                   SamPrompts &out) {
    using namespace sam_detail;
    std::vector<std::vector<double>> include, exclude, boxes;
    std::string why;
    if (!rows(positive, 2, "Include points", include, why) || !rows(negative, 2, "Exclude points", exclude, why) ||
        !rows(box, 4, "Box", boxes, why))
        return why;
    out = {};
    for (const auto &p : include) {
        if (!inside(p[0], p[1], width, height, "A point", why))
            return why;
        out.include.push_back({p[0], p[1]});
    }
    for (const auto &p : exclude) {
        if (!inside(p[0], p[1], width, height, "A point", why))
            return why;
        out.exclude.push_back({p[0], p[1]});
    }
    for (const auto &b : boxes) {
        if (!inside(b[0], b[1], width, height, "The box corner", why) || !inside(b[2], b[3], width, height, "The box corner", why))
            return why;
        const std::array<double, 4> rectangle{std::min(b[0], b[2]), std::min(b[1], b[3]), std::max(b[0], b[2]), std::max(b[1], b[3])};
        if (rectangle[0] == rectangle[2] || rectangle[1] == rectangle[3])
            return "The box has no area: its two corners share an x or a y.";
        out.boxes.push_back(rectangle);
    }
    if (out.boxes.size() > 1 && (!out.include.empty() || !out.exclude.empty()))
        return "Points go with one box: with several boxes (one object each, as Find by Text gives) leave Include points and Exclude points empty.";
    if (out.boxes.empty() && out.include.empty())
        return "Nothing to segment. Give at least one Include point, or a Box.";
    return {};
}

// One prompt set per object: each box is an object (the points go with the only box, or with no box).
inline std::vector<SamObject> samObjects(const SamPrompts &prompts) {
    std::vector<SamObject> out;
    if (prompts.boxes.empty()) {
        SamObject object;
        object.include = prompts.include;
        object.exclude = prompts.exclude;
        out.push_back(object);
    }
    for (const auto &box : prompts.boxes) {
        SamObject object;
        object.include = prompts.include;
        object.exclude = prompts.exclude;
        object.hasBox = true;
        object.box = box;
        out.push_back(object);
    }
    return out;
}

// The decoder's point_coords ([1, n, 2], flat) and point_labels ([1, n]): the box corners first, then the points, in the model's space.
inline void samDecoderPrompts(const SamObject &object, int width, int height, std::vector<float> &coords, std::vector<float> &labels) {
    const float scaleX = float(double(kSamModelSide) / width), scaleY = float(double(kSamModelSide) / height);
    coords.clear();
    labels.clear();
    const auto add = [&](double x, double y, float label) {
        coords.push_back(float(x) * scaleX);
        coords.push_back(float(y) * scaleY);
        labels.push_back(label);
    };
    if (object.hasBox) {
        add(object.box[0], object.box[1], 2.0f);
        add(object.box[2], object.box[3], 3.0f);
    }
    for (const auto &p : object.include)
        add(p[0], p[1], 1.0f);
    for (const auto &p : object.exclude)
        add(p[0], p[1], 0.0f);
}

// ---- choosing among the decoder's masks ----

// The decoder's answer for one object: `count` logit maps of `height` x `width`, and their predicted IoUs.
struct SamDecoded {
    int count = 0, height = 0, width = 0;
    std::vector<float> masks; // count x height x width
    std::vector<float> scores;
};

struct SamPlane {
    int height = 0, width = 0;
    std::vector<float> logits;
};

// The index of the first largest value (numpy's argmax).
template <class T> inline std::size_t samArgmax(const std::vector<T> &values) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < values.size(); ++i)
        if (values[i] > values[best])
            best = i;
    return best;
}

// How far each logit map can be the object of a box (0 to 1): 1 when it covers the middle of the box at least as much as the box's
// rim, less when it lies along the rim, as the background around an object does (the pack's weights()). A side of the box on the
// picture's edge has no rim.
inline std::vector<double> samWeights(const SamDecoded &decoded, const std::array<double, 4> &box, int width, int height) {
    const int h = decoded.height, w = decoded.width;
    const double scale[4] = {double(w) / width, double(h) / height, double(w) / width, double(h) / height};
    long c[4];
    for (int i = 0; i < 4; ++i)
        c[i] = std::lrint(box[std::size_t(i)] * scale[i]);
    long x1 = c[0], y1 = c[1];
    const long x2 = c[2], y2 = c[3];
    x1 = std::min(x1, long(w) - 1);
    y1 = std::min(y1, long(h) - 1);
    const long yEnd = std::min(std::max(y2, y1 + 1), long(h)), xEnd = std::min(std::max(x2, x1 + 1), long(w));
    const long ih = yEnd - y1, iw = xEnd - x1; // the part's size, as numpy slices it
    const long thick = std::max(1L, std::lrint(double(std::min(ih, iw)) * 0.04));
    std::vector<char> rim(std::size_t(ih * iw), 0);
    bool anyRim = false;
    for (long y = 0; y < ih; ++y)
        for (long x = 0; x < iw; ++x) {
            const bool on = (y < thick && y1 > 1) || (y >= ih - thick && y2 < h - 1) || (x < thick && x1 > 1) || (x >= iw - thick && x2 < w - 1);
            rim[std::size_t(y * iw + x)] = on;
            anyRim = anyRim || on;
        }
    std::vector<double> weights(std::size_t(decoded.count));
    for (int n = 0; n < decoded.count; ++n) {
        const float *map = decoded.masks.data() + std::size_t(n) * h * w;
        const auto on = [&](long y, long x) { return map[std::size_t(y1 + y) * w + std::size_t(x1 + x)] > 0; };
        long middleCount = 0, middleOn = 0, rimCount = 0, rimOn = 0;
        for (long y = ih / 4; y < ih - ih / 4; ++y)
            for (long x = iw / 4; x < iw - iw / 4; ++x) {
                ++middleCount;
                middleOn += on(y, x);
            }
        if (anyRim)
            for (long y = 0; y < ih; ++y)
                for (long x = 0; x < iw; ++x)
                    if (rim[std::size_t(y * iw + x)]) {
                        ++rimCount;
                        rimOn += on(y, x);
                    }
        const double middle = middleCount ? double(middleOn) / double(middleCount) : 0.0;
        const double along = rimCount ? double(rimOn) / double(rimCount) : 0.0;
        weights[std::size_t(n)] = std::min(1.0, (middle + 0.05) / (along + 0.05));
    }
    return weights;
}

// The logit map with the holes filled the model is not sure of: background cells with object all around them, a twentieth of the
// object at most, whose mean logit is above -1 (glasses in a face). A gap it is sure of (between two legs) stays (fill_unsure).
inline std::vector<float> samFillUnsure(const std::vector<float> &logits, int height, int width) {
    std::vector<float> out = logits;
    long count = 0, top = height, left = width, bottom = -1, right = -1;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            if (logits[std::size_t(y) * width + x] > 0) {
                ++count;
                top = std::min<long>(top, y);
                bottom = std::max<long>(bottom, y);
                left = std::min<long>(left, x);
                right = std::max<long>(right, x);
            }
    if (!count)
        return out;
    const long ph = bottom - top + 1, pw = right - left + 1;
    std::vector<char> seen(std::size_t(ph * pw));
    for (long y = 0; y < ph; ++y)
        for (long x = 0; x < pw; ++x)
            seen[std::size_t(y * pw + x)] = logits[std::size_t(top + y) * width + std::size_t(left + x)] > 0;
    for (long sy = 0; sy < ph; ++sy)
        for (long sx = 0; sx < pw; ++sx) {
            if (seen[std::size_t(sy * pw + sx)])
                continue; // an object cell, or reached from a hole already
            seen[std::size_t(sy * pw + sx)] = 1;
            std::vector<std::pair<long, long>> hole{{sy, sx}};
            bool enclosed = true;
            for (std::size_t i = 0; i < hole.size(); ++i) { // grows while it is read: the cells reached from the first
                const auto [y, x] = hole[i];
                enclosed = enclosed && 0 < y && y < ph - 1 && 0 < x && x < pw - 1;
                const long near[4][2] = {{y - 1, x}, {y + 1, x}, {y, x - 1}, {y, x + 1}};
                for (const auto &n : near)
                    if (0 <= n[0] && n[0] < ph && 0 <= n[1] && n[1] < pw && !seen[std::size_t(n[0] * pw + n[1])]) {
                        seen[std::size_t(n[0] * pw + n[1])] = 1;
                        hole.emplace_back(n[0], n[1]);
                    }
            }
            if (enclosed && double(hole.size()) <= 0.05 * double(count)) {
                double sum = 0;
                for (const auto &[y, x] : hole)
                    sum += double(logits[std::size_t(top + y) * width + std::size_t(left + x)]);
                if (sum / double(hole.size()) > -1.0)
                    for (const auto &[y, x] : hole)
                        out[std::size_t(top + y) * width + std::size_t(left + x)] = 5.0f;
            }
        }
    return out;
}

// The logit map of one object (Runner.look). With points: the best-scored map. With a box alone: the best of score x weights();
// when even that one covers the box's rim more than its middle, the box is asked again with its centre as a point, and the best of
// both answers is taken (a loose box on a plain background gives the background in all three maps). Its unsure holes are filled.
// `decode` takes a SamObject and gives its SamDecoded.
template <class Decode> inline SamPlane samLook(Decode &&decode, const SamObject &object, int width, int height) {
    SamDecoded decoded = decode(object);
    const auto plane = [](const SamDecoded &d, std::size_t index) {
        SamPlane p;
        p.height = d.height;
        p.width = d.width;
        const std::size_t n = std::size_t(d.height) * d.width;
        p.logits.assign(d.masks.begin() + std::ptrdiff_t(index * n), d.masks.begin() + std::ptrdiff_t((index + 1) * n));
        return p;
    };
    if (!object.hasBox || !object.include.empty() || !object.exclude.empty())
        return plane(decoded, samArgmax(decoded.scores));
    const auto best = [&](const SamDecoded &d, const std::vector<double> &weights, double &weight) {
        std::vector<double> product(d.scores.size());
        for (std::size_t i = 0; i < product.size(); ++i)
            product[i] = double(d.scores[i]) * weights[i];
        const std::size_t index = samArgmax(product);
        weight = weights[index];
        return index;
    };
    std::vector<double> weights = samWeights(decoded, object.box, width, height);
    double weight = 0;
    std::size_t index = best(decoded, weights, weight);
    if (weight < 1) {
        SamObject centred = object;
        centred.include.push_back({(object.box[0] + object.box[2]) / 2, (object.box[1] + object.box[3]) / 2});
        const SamDecoded more = decode(centred);
        decoded.masks.insert(decoded.masks.end(), more.masks.begin(), more.masks.end());
        decoded.scores.insert(decoded.scores.end(), more.scores.begin(), more.scores.end());
        decoded.count += more.count;
        weights = samWeights(decoded, object.box, width, height);
        index = best(decoded, weights, weight);
    }
    SamPlane chosen = plane(decoded, index);
    chosen.logits = samFillUnsure(chosen.logits, chosen.height, chosen.width);
    return chosen;
}

// The cell-wise largest of `b` and `a` (numpy's maximum): the union of two objects' masks.
inline void samUnion(SamPlane &into, const SamPlane &other) {
    if (into.logits.empty()) {
        into = other;
        return;
    }
    for (std::size_t i = 0; i < into.logits.size(); ++i)
        into.logits[i] = std::max(into.logits[i], other.logits[i]);
}

// The mask of `width` x `height` from a logit map: the logits scaled up first (Pillow's bilinear on a float plane) and cut after, so
// the edge is as fine as the picture. 255 where the model says the object is; `soft` gives its confidence instead of black and white.
inline std::vector<uint8_t> samMask(const SamPlane &plane, int width, int height, bool invert, bool soft) {
    const std::vector<float> resized = resizeBilinearPlane(plane.logits.data(), plane.width, plane.height, width, height);
    std::vector<uint8_t> mask(resized.size());
    for (std::size_t i = 0; i < resized.size(); ++i) {
        float value;
        if (soft) {
            const float x = std::min(50.0f, std::max(-50.0f, resized[i]));
            value = 1.0f / (1.0f + std::exp(-x));
        } else {
            value = resized[i] > 0 ? 1.0f : 0.0f;
        }
        if (invert)
            value = 1.0f - value;
        value = std::min(1.0f, std::max(0.0f, value));
        mask[i] = uint8_t(std::nearbyint(value * 255.0f));
    }
    return mask;
}

// ---- the graphs ----

// Why the encoder is not one this op can run (empty: it is): one input of float or float16 images [N, 3, H, W] and one output at least.
inline std::string samEncoderGraphError(const OnnxGraph &graph) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    if (graph.inputs.size() != 1)
        return "not a SAM 2.1 encoder: it takes " + std::to_string(graph.inputs.size()) + " inputs, the encoder takes one (the image)";
    const OnnxValue &input = graph.inputs.front();
    if ((input.elemType != 1 && input.elemType != 10) || input.dims.size() != 4 || !(input.dims[1] == -1 || input.dims[1] == 3) ||
        (input.dims[2] != -1 && input.dims[2] < 32) || (input.dims[3] != -1 && input.dims[3] < 32))
        return "not a SAM 2.1 encoder: its input \"" + input.name + "\" is not float images [N, 3, H, W]";
    if (graph.outputs.empty())
        return "not a SAM 2.1 encoder: it has no output";
    return {};
}

// Why the decoder does not go with this encoder (empty: it does): it takes point_coords and point_labels (float32), and every other input
// is the mask_input / has_mask_input the pack feeds (float32) or an output of the encoder; it gives masks and scores first.
inline std::string samDecoderGraphError(const OnnxGraph &decoder, const OnnxGraph &encoder) {
    if (!decoder.ok)
        return "not an ONNX model (no graph could be read)";
    bool coords = false, labels = false;
    for (const OnnxValue &input : decoder.inputs) {
        const bool fed = input.name == "point_coords" || input.name == "point_labels" || input.name == "mask_input" || input.name == "has_mask_input";
        if (fed) {
            if (input.elemType != 1)
                return "not a SAM 2.1 decoder: its input \"" + input.name + "\" is not float32";
            coords = coords || input.name == "point_coords";
            labels = labels || input.name == "point_labels";
            continue;
        }
        const bool embedded = std::any_of(encoder.outputs.begin(), encoder.outputs.end(), [&](const OnnxValue &o) { return o.name == input.name; });
        if (!embedded)
            return "not this encoder's decoder: it takes \"" + input.name + "\", which the encoder does not give";
    }
    if (!coords || !labels)
        return "not a SAM 2.1 decoder: it takes no point_coords and point_labels";
    if (decoder.outputs.size() < 2)
        return "not a SAM 2.1 decoder: it gives " + std::to_string(decoder.outputs.size()) + " outputs, masks and scores are two";
    return {};
}

// ---- the embeddings of the last pictures ----

// One tensor of the encoder's output, kept as bytes in the element type the encoder gave (the decoder takes it back as it is).
struct SamTensor {
    std::string name;
    int elemType = 0; // ONNX's TensorProto.DataType: 1 float, 10 float16
    std::vector<int64_t> shape;
    std::vector<uint8_t> bytes;
};

using SamEmbedding = std::vector<SamTensor>;

// The embeddings of the last kSamCacheEntries pictures, by the model's and the picture's identity: a click after another on the same
// picture is the decoder's work alone. Bounded: an embedding over kSamCacheBytes is not kept, and the oldest of two is dropped.
class SamEmbeddingCache {
public:
    static std::size_t sizeOf(const SamEmbedding &embedding) {
        std::size_t total = 0;
        for (const SamTensor &t : embedding)
            total += t.bytes.size();
        return total;
    }

    // The embedding under `key` (it becomes the latest), or nothing.
    std::shared_ptr<const SamEmbedding> find(const std::string &key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
            if (it->first == key) {
                m_entries.splice(m_entries.begin(), m_entries, it);
                return m_entries.front().second;
            }
        return nullptr;
    }

    // Keeps `embedding` under `key` (replacing one of that key) unless it is over the bound (the oldest go first when the kept ones together are); false when not kept.
    bool put(const std::string &key, SamEmbedding embedding) {
        const std::size_t size = sizeOf(embedding);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_entries.remove_if([&](const auto &entry) { return entry.first == key; });
        if (size > kSamCacheBytes)
            return false;
        m_entries.emplace_front(key, std::make_shared<const SamEmbedding>(std::move(embedding)));
        const auto total = [this] {
            std::size_t sum = 0;
            for (const auto &entry : m_entries)
                sum += sizeOf(*entry.second);
            return sum;
        };
        while (m_entries.size() > kSamCacheEntries || total() > kSamCacheBytes)
            m_entries.pop_back(); // the newest alone is within the bound, so it stays
        return true;
    }

    std::size_t size() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_entries.size();
    }

    void clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_entries.clear();
    }

private:
    std::mutex m_mutex;
    std::list<std::pair<std::string, std::shared_ptr<const SamEmbedding>>> m_entries;
};

} // namespace fugue_helper
