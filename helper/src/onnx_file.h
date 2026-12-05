// The inputs and outputs of an .onnx file, read from its protobuf without loading it, and the check of where its weights
// are: image.reconstruct and image.object3d refuse a wrong file before any model loads.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <istream>
#include <string>
#include <vector>

namespace fugue_helper {

// ---- the .onnx file's inputs and outputs, read from its protobuf without loading it ----

struct OnnxValue {
    std::string name;
    int elemType = 0;          // TensorProto.DataType: 1 float, 10 float16
    std::vector<int64_t> dims; // -1 for a named (dynamic) dimension
};

struct OnnxGraph {
    bool ok = false; // a ModelProto with a graph was read
    std::vector<OnnxValue> inputs, outputs;
    std::vector<std::string> initializers;
    std::vector<std::string> externalFiles; // the `location` of each initializer whose data is in another file, once each
};

namespace onnx_detail {

// A reader of protobuf's wire format over a stream, bounded by an end offset; skipped fields are seeked over, so a
// file of embedded weights is not read.
class Wire {
public:
    Wire(std::istream &in, uint64_t end) : m_in(in), m_end(end) {}
    bool more() { return bool(m_in) && pos() < m_end; }
    uint64_t pos() { return uint64_t(m_in.tellg()); }
    bool varint(uint64_t &value) {
        value = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const int c = m_in.get();
            if (c == EOF || pos() > m_end)
                return false;
            value |= uint64_t(c & 0x7f) << shift;
            if (!(c & 0x80))
                return true;
        }
        return false;
    }
    // The next field's number and wire type; false at the end or on a malformed key.
    bool key(uint32_t &field, uint32_t &type) {
        uint64_t k = 0;
        if (!varint(k))
            return false;
        field = uint32_t(k >> 3);
        type = uint32_t(k & 7);
        return field != 0;
    }
    bool length(uint64_t &n) { return varint(n) && n <= m_end - pos(); }
    bool skip(uint32_t type) {
        uint64_t n = 0;
        switch (type) {
        case 0:
            return varint(n);
        case 1:
            n = 8;
            break;
        case 5:
            n = 4;
            break;
        case 2:
            if (!length(n))
                return false;
            break;
        default:
            return false; // groups (3, 4) are not in ONNX
        }
        if (n > m_end - pos())
            return false;
        m_in.seekg(std::streamoff(n), std::ios::cur);
        return bool(m_in);
    }
    bool text(std::string &s, uint64_t most = 1 << 20) {
        uint64_t n = 0;
        if (!length(n) || n > most)
            return false;
        s.assign(size_t(n), '\0');
        return bool(m_in.read(s.data(), std::streamsize(n)));
    }
    // A nested message: its end offset.
    bool nested(uint64_t &end) {
        uint64_t n = 0;
        if (!length(n))
            return false;
        end = pos() + n;
        return true;
    }
    std::istream &stream() { return m_in; }

private:
    std::istream &m_in;
    uint64_t m_end;
};

// TensorShapeProto.Dimension: dim_value (1) or dim_param (2).
inline bool dimension(std::istream &in, uint64_t end, int64_t &dim) {
    Wire w(in, end);
    dim = -1;
    uint32_t f = 0, t = 0;
    while (w.more()) {
        if (!w.key(f, t))
            return false;
        uint64_t v = 0;
        if (f == 1 && t == 0) {
            if (!w.varint(v))
                return false;
            dim = int64_t(v);
        } else if (!w.skip(t)) {
            return false;
        }
    }
    return true;
}

// ValueInfoProto: name (1), type (2) -> TypeProto.tensor_type (1) -> elem_type (1), shape (2) -> dim (1).
inline bool valueInfo(std::istream &in, uint64_t end, OnnxValue &value) {
    Wire w(in, end);
    uint32_t f = 0, t = 0;
    while (w.more()) {
        if (!w.key(f, t))
            return false;
        uint64_t sub = 0;
        if (f == 1 && t == 2) {
            if (!w.text(value.name))
                return false;
        } else if (f == 2 && t == 2) {
            if (!w.nested(sub))
                return false;
            Wire type(in, sub);
            while (type.more()) {
                uint32_t tf = 0, tt = 0;
                uint64_t tensorEnd = 0;
                if (!type.key(tf, tt))
                    return false;
                if (tf == 1 && tt == 2) {
                    if (!type.nested(tensorEnd))
                        return false;
                    Wire tensor(in, tensorEnd);
                    while (tensor.more()) {
                        uint32_t xf = 0, xt = 0;
                        uint64_t v = 0, shapeEnd = 0;
                        if (!tensor.key(xf, xt))
                            return false;
                        if (xf == 1 && xt == 0) {
                            if (!tensor.varint(v))
                                return false;
                            value.elemType = int(v);
                        } else if (xf == 2 && xt == 2) {
                            if (!tensor.nested(shapeEnd))
                                return false;
                            Wire shape(in, shapeEnd);
                            while (shape.more()) {
                                uint32_t sf = 0, st = 0;
                                uint64_t dimEnd = 0;
                                if (!shape.key(sf, st))
                                    return false;
                                if (sf == 1 && st == 2) {
                                    if (!shape.nested(dimEnd))
                                        return false;
                                    int64_t dim = -1;
                                    if (!dimension(in, dimEnd, dim))
                                        return false;
                                    value.dims.push_back(dim);
                                } else if (!shape.skip(st)) {
                                    return false;
                                }
                            }
                        } else if (!tensor.skip(xt)) {
                            return false;
                        }
                    }
                } else if (!type.skip(tt)) {
                    return false;
                }
            }
        } else if (!w.skip(t)) {
            return false;
        }
    }
    return true;
}

// TensorProto: name (8), external_data (13: key 1, value 2), data_location (14, 1 = EXTERNAL); raw_data (9) is seeked over.
inline bool initializer(std::istream &in, uint64_t end, OnnxGraph &graph) {
    Wire w(in, end);
    uint32_t f = 0, t = 0;
    std::string name, location;
    bool external = false;
    while (w.more()) {
        if (!w.key(f, t))
            return false;
        uint64_t v = 0, sub = 0;
        if (f == 8 && t == 2) {
            if (!w.text(name))
                return false;
        } else if (f == 14 && t == 0) {
            if (!w.varint(v))
                return false;
            external = v == 1;
        } else if (f == 13 && t == 2) {
            if (!w.nested(sub))
                return false;
            Wire entry(in, sub);
            std::string k, value;
            while (entry.more()) {
                uint32_t ef = 0, et = 0;
                if (!entry.key(ef, et))
                    return false;
                if (ef == 1 && et == 2) {
                    if (!entry.text(k))
                        return false;
                } else if (ef == 2 && et == 2) {
                    if (!entry.text(value))
                        return false;
                } else if (!entry.skip(et)) {
                    return false;
                }
            }
            if (k == "location")
                location = value;
        } else if (!w.skip(t)) {
            return false;
        }
    }
    graph.initializers.push_back(name);
    if (external && !location.empty() &&
        std::find(graph.externalFiles.begin(), graph.externalFiles.end(), location) == graph.externalFiles.end())
        graph.externalFiles.push_back(location);
    return true;
}

} // namespace onnx_detail

// ModelProto.graph (7) -> GraphProto: initializer (5), input (11), output (12). `size` is the stream's length.
inline OnnxGraph readOnnxGraph(std::istream &in, uint64_t size) {
    using namespace onnx_detail;
    OnnxGraph graph;
    Wire model(in, size);
    uint32_t f = 0, t = 0;
    while (model.more()) {
        if (!model.key(f, t))
            return {};
        uint64_t graphEnd = 0;
        if (f == 7 && t == 2) {
            if (!model.nested(graphEnd))
                return {};
            Wire g(in, graphEnd);
            while (g.more()) {
                uint32_t gf = 0, gt = 0;
                uint64_t sub = 0;
                if (!g.key(gf, gt))
                    return {};
                if ((gf == 11 || gf == 12) && gt == 2) {
                    if (!g.nested(sub))
                        return {};
                    OnnxValue value;
                    if (!valueInfo(in, sub, value))
                        return {};
                    (gf == 11 ? graph.inputs : graph.outputs).push_back(value);
                } else if (gf == 5 && gt == 2) {
                    if (!g.nested(sub))
                        return {};
                    if (!initializer(in, sub, graph))
                        return {};
                } else if (!g.skip(gt)) {
                    return {};
                }
            }
            graph.ok = true;
        } else if (!model.skip(t)) {
            return {};
        }
    }
    // An older exporter lists the weights among the inputs too: they are not the model's inputs.
    graph.inputs.erase(std::remove_if(graph.inputs.begin(), graph.inputs.end(),
                                      [&](const OnnxValue &v) {
                                          return std::find(graph.initializers.begin(), graph.initializers.end(), v.name) !=
                                                 graph.initializers.end();
                                      }),
                       graph.inputs.end());
    return graph;
}

// An external data location this helper will open: a file name or a relative path inside the model's folder.
inline bool safeExternalLocation(const std::string &location) {
    if (location.empty() || location.front() == '/' || location.find('\\') != std::string::npos || location.find('\0') != std::string::npos)
        return false;
    size_t start = 0;
    while (start <= location.size()) {
        const size_t slash = location.find('/', start);
        const std::string part = location.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty() || part == "..")
            return false;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return true;
}

} // namespace fugue_helper
