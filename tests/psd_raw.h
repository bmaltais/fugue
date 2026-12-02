#pragma once

// Photoshop files made by hand for a test (what only Photoshop and its kin write: groups, adjustment layers, text): a 2 x 2 RGB
// file with the layer records a test names, raw channels. Shared by the PSD reader's and the canvas's tests.

#include <QByteArray>

#include <vector>

namespace psdraw {

inline void put32(QByteArray &o, quint32 v) { o.append(char(v >> 24)).append(char(v >> 16)).append(char(v >> 8)).append(char(v)); }
inline void put16(QByteArray &o, quint32 v) { o.append(char(v >> 8)).append(char(v)); }

// A 2 x 2 RGB file with these hand-made layer records (raw channels). `tags` are additional blocks.
struct RawLayer {
    QByteArray name;
    QByteArray key = "norm";
    int flags = 0;
    int opacity = 255;
    int clipping = 0;
    QByteArray tags; // whole blocks
    bool pixels = true;
    qint32 top = 0, left = 0, bottom = 2, right = 2;
    QByteArray zip;      // when set: every channel is this zlib stream (compression 2)
    bool twice = false;  // the red channel listed twice
};

inline QByteArray rawPsd(const std::vector<RawLayer> &layers, int depth = 8, int version = 1, bool negative = false) {
    QByteArray records, data;
    for (const RawLayer &l : layers) {
        put32(records, quint32(l.top)), put32(records, quint32(l.left)), put32(records, quint32(l.bottom)), put32(records, quint32(l.right));
        const int n = l.pixels ? (l.twice ? 5 : 4) : 0;
        put16(records, n);
        for (int c = 0; c < n; ++c) {
            put16(records, c == 3 ? 0xffff : c == 4 ? 0 : c);
            put32(records, quint32(2 + (l.zip.isEmpty() ? 4 : l.zip.size())));
        }
        records.append("8BIM").append(l.key).append(char(l.opacity)).append(char(l.clipping)).append(char(l.flags)).append('\0');
        QByteArray extra;
        put32(extra, 0); // no mask
        put32(extra, 0); // no blending ranges
        extra.append(char(l.name.size())).append(l.name);
        while (extra.size() % 4 != 0)
            extra.append('\0');
        extra += l.tags;
        put32(records, quint32(extra.size()));
        records += extra;
        for (int c = 0; c < n; ++c) {
            if (!l.zip.isEmpty()) {
                put16(data, 2);
                data += l.zip;
                continue;
            }
            put16(data, 0);
            for (int p = 0; p < 4; ++p)
                data.append(char(c == 0 ? 200 : c == 1 ? 100 : c == 2 ? 50 : 255));
        }
    }
    QByteArray info;
    put16(info, quint32(negative ? -int(layers.size()) : int(layers.size())) & 0xffff);
    info += records + data;
    if (info.size() % 2)
        info.append('\0');
    QByteArray out("8BPS");
    put16(out, quint32(version));
    out.append(6, '\0');
    put16(out, 4);
    put32(out, 2), put32(out, 2);
    put16(out, quint32(depth)), put16(out, 3);
    put32(out, 0), put32(out, 0);
    put32(out, quint32(info.size() + 8));
    put32(out, quint32(info.size()));
    out += info;
    put32(out, 0);
    put16(out, 0);
    out.append(QByteArray(16, '\x20'));
    return out;
}

inline QByteArray block(const char *key, const QByteArray &data) {
    QByteArray b("8BIM");
    b.append(key);
    QByteArray d = data;
    while (d.size() % 4)
        d.append('\0');
    put32(b, quint32(d.size()));
    return b + d;
}

inline QByteArray lsct(int type) {
    QByteArray d;
    put32(d, quint32(type));
    return block("lsct", d);
}

} // namespace psdraw
