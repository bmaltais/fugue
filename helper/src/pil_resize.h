// Pillow's resize of 8-bit pictures (src/libImaging/Resample.c), ported with its fixed-point arithmetic so the bytes are
// Pillow's: image.reconstruct (VGGT, bicubic), image.object3d (TripoSplat, Lanczos) and image.removebg (BiRefNet, bilinear on
// 8-bit pictures and on one plane of floats) were checked against it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace fugue_helper {

namespace pil_detail {

constexpr int kPrecisionBits = 32 - 8 - 2;

struct Filter {
    double (*weight)(double);
    double support;
};

inline double bicubicWeight(double x) {
    const double a = -0.5;
    if (x < 0.0)
        x = -x;
    if (x < 1.0)
        return ((a + 2.0) * x - (a + 3.0)) * x * x + 1;
    if (x < 2.0)
        return (((x - 5) * x + 8) * x - 4) * a;
    return 0.0;
}

inline double sinc(double x) {
    if (x == 0.0)
        return 1.0;
    x *= 3.14159265358979323846;
    return std::sin(x) / x;
}

inline double lanczosWeight(double x) { return -3.0 <= x && x < 3.0 ? sinc(x) * sinc(x / 3) : 0.0; }

inline double bilinearWeight(double x) {
    if (x < 0.0)
        x = -x;
    return x < 1.0 ? 1.0 - x : 0.0;
}

constexpr Filter kBilinear{bilinearWeight, 1.0};
constexpr Filter kBicubic{bicubicWeight, 2.0};
constexpr Filter kLanczos{lanczosWeight, 3.0};

// precompute_coeffs and normalize_coeffs_8bpc: for each output pixel its first input pixel, how many it reads,
// and the fixed-point weights (ksize per output pixel).
struct Coeffs {
    int ksize = 0;
    std::vector<int> bounds; // xmin, count per output pixel
    std::vector<int32_t> k;
    std::vector<double> kd; // the same weights as doubles (normalize_coeffs is skipped for the float types), ksize per output pixel
};

inline Coeffs coeffs(int inSize, int outSize, const Filter &filter) {
    Coeffs c;
    double filterscale = double(float(inSize) - 0.0f) / outSize;
    const double scale = filterscale;
    if (filterscale < 1.0)
        filterscale = 1.0;
    const double support = filter.support * filterscale;
    c.ksize = int(std::ceil(support)) * 2 + 1;
    c.bounds.resize(size_t(outSize) * 2);
    c.k.assign(size_t(outSize) * c.ksize, 0);
    c.kd.assign(size_t(outSize) * c.ksize, 0.0);
    std::vector<double> pre(size_t(c.ksize));
    for (int xx = 0; xx < outSize; ++xx) {
        const double center = 0.0 + (xx + 0.5) * scale;
        double ww = 0.0;
        const double ss = 1.0 / filterscale;
        int xmin = int(center - support + 0.5);
        if (xmin < 0)
            xmin = 0;
        int xmax = int(center + support + 0.5);
        if (xmax > inSize)
            xmax = inSize;
        xmax -= xmin;
        std::fill(pre.begin(), pre.end(), 0.0);
        for (int x = 0; x < xmax; ++x) {
            const double w = filter.weight((x + xmin - center + 0.5) * ss);
            pre[size_t(x)] = w;
            ww += w;
        }
        for (int x = 0; x < xmax; ++x)
            if (ww != 0.0)
                pre[size_t(x)] /= ww;
        for (int x = 0; x < c.ksize; ++x) {
            const double v = pre[size_t(x)];
            c.kd[size_t(xx) * c.ksize + x] = v;
            c.k[size_t(xx) * c.ksize + x] = v < 0 ? int32_t(-0.5 + v * (1 << kPrecisionBits)) : int32_t(0.5 + v * (1 << kPrecisionBits));
        }
        c.bounds[size_t(xx) * 2] = xmin;
        c.bounds[size_t(xx) * 2 + 1] = xmax;
    }
    return c;
}

inline uint8_t clip8(int32_t in) {
    const int32_t v = in >> kPrecisionBits; // arithmetic: a negative sum floors, then clamps to 0
    return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
}

// Which pass Pillow 13 (Resample.c, ImagingResampleInner) runs first: the horizontal one, unless the height shrinks by more than twice the
// pixels the width does (then the vertical one, which makes the horizontal pass faster). Each pass rounds to its type, so the order shows in the
// bytes. Pillow 12 and before always ran the horizontal pass first; the first-party packs (Find by Text, Segment, Remove Background) lock Pillow 13.0.0.
inline bool horizontalFirst(int width, int height, int outWidth, int outHeight) {
    return !((height - outHeight) > 0 && (height - outHeight) > (width - outWidth) * 2);
}

// `pixels` is width x height x Channels, row-major. Each pass runs only when its side changes, each rounding to 8 bits, as Pillow's
// ImagingResampleInner does (the horizontal one first, see horizontalFirst).
template <int Channels>
std::vector<uint8_t> resample(const uint8_t *pixels, int width, int height, int outWidth, int outHeight, const Filter &filter) {
    std::vector<uint8_t> current(pixels, pixels + std::size_t(width) * height * Channels);
    int w = width, h = height;
    const auto horizontal = [&] {
        if (outWidth == w)
            return;
        const Coeffs c = coeffs(w, outWidth, filter);
        std::vector<uint8_t> out(std::size_t(outWidth) * h * Channels);
        for (int y = 0; y < h; ++y) {
            const uint8_t *row = current.data() + std::size_t(y) * w * Channels;
            for (int xx = 0; xx < outWidth; ++xx) {
                const int xmin = c.bounds[std::size_t(xx) * 2], count = c.bounds[std::size_t(xx) * 2 + 1];
                const int32_t *k = &c.k[std::size_t(xx) * c.ksize];
                int32_t s[Channels];
                std::fill(s, s + Channels, 1 << (kPrecisionBits - 1));
                for (int x = 0; x < count; ++x)
                    for (int ch = 0; ch < Channels; ++ch)
                        s[ch] += int32_t(row[std::size_t(x + xmin) * Channels + ch]) * k[x];
                for (int ch = 0; ch < Channels; ++ch)
                    out[(std::size_t(y) * outWidth + xx) * Channels + ch] = clip8(s[ch]);
            }
        }
        current.swap(out);
        w = outWidth;
    };
    const auto vertical = [&] {
        if (outHeight == h)
            return;
        const Coeffs c = coeffs(h, outHeight, filter);
        std::vector<uint8_t> out(std::size_t(w) * outHeight * Channels);
        for (int yy = 0; yy < outHeight; ++yy) {
            const int ymin = c.bounds[std::size_t(yy) * 2], count = c.bounds[std::size_t(yy) * 2 + 1];
            const int32_t *k = &c.k[std::size_t(yy) * c.ksize];
            for (int x = 0; x < w; ++x) {
                int32_t s[Channels];
                std::fill(s, s + Channels, 1 << (kPrecisionBits - 1));
                for (int y = 0; y < count; ++y)
                    for (int ch = 0; ch < Channels; ++ch)
                        s[ch] += int32_t(current[(std::size_t(y + ymin) * w + x) * Channels + ch]) * k[y];
                for (int ch = 0; ch < Channels; ++ch)
                    out[(std::size_t(yy) * w + x) * Channels + ch] = clip8(s[ch]);
            }
        }
        current.swap(out);
        h = outHeight;
    };
    if (horizontalFirst(width, height, outWidth, outHeight)) {
        horizontal();
        vertical();
    } else {
        vertical();
        horizontal();
    }
    return current;
}

// The same for one plane of float32 (Pillow's mode "F", ImagingResampleHorizontal_32bpc): the weights are the doubles, each
// sum is a double, and each pass stores float32, so the intermediate rounds as Pillow's does.
inline std::vector<float> resampleFloat(const float *plane, int width, int height, int outWidth, int outHeight, const Filter &filter) {
    std::vector<float> current(plane, plane + std::size_t(width) * height);
    int w = width, h = height;
    const auto horizontal = [&] {
        if (outWidth == w)
            return;
        const Coeffs c = coeffs(w, outWidth, filter);
        std::vector<float> out(std::size_t(outWidth) * h);
        for (int y = 0; y < h; ++y) {
            const float *row = current.data() + std::size_t(y) * w;
            for (int xx = 0; xx < outWidth; ++xx) {
                const int xmin = c.bounds[std::size_t(xx) * 2], count = c.bounds[std::size_t(xx) * 2 + 1];
                const double *k = &c.kd[std::size_t(xx) * c.ksize];
                double s = 0.0;
                for (int x = 0; x < count; ++x)
                    s += double(row[x + xmin]) * k[x];
                out[std::size_t(y) * outWidth + xx] = float(s);
            }
        }
        current.swap(out);
        w = outWidth;
    };
    const auto vertical = [&] {
        if (outHeight == h)
            return;
        const Coeffs c = coeffs(h, outHeight, filter);
        std::vector<float> out(std::size_t(w) * outHeight);
        for (int yy = 0; yy < outHeight; ++yy) {
            const int ymin = c.bounds[std::size_t(yy) * 2], count = c.bounds[std::size_t(yy) * 2 + 1];
            const double *k = &c.kd[std::size_t(yy) * c.ksize];
            for (int x = 0; x < w; ++x) {
                double s = 0.0;
                for (int y = 0; y < count; ++y)
                    s += double(current[std::size_t(y + ymin) * w + x]) * k[y];
                out[std::size_t(yy) * w + x] = float(s);
            }
        }
        current.swap(out);
        h = outHeight;
    };
    if (horizontalFirst(width, height, outWidth, outHeight)) {
        horizontal();
        vertical();
    } else {
        vertical();
        horizontal();
    }
    return current;
}

} // namespace pil_detail

// Pillow's bilinear resize of RGB (`Image.resize(size, Image.BILINEAR)`): `rgb` is width x height x 3.
inline std::vector<uint8_t> resizeBilinear(const uint8_t *rgb, int width, int height, int outWidth, int outHeight) {
    return pil_detail::resample<3>(rgb, width, height, outWidth, outHeight, pil_detail::kBilinear);
}

// Pillow's bilinear resize of one 8-bit plane (mode "L"): `plane` is width x height.
inline std::vector<uint8_t> resizeBilinearGray(const uint8_t *plane, int width, int height, int outWidth, int outHeight) {
    return pil_detail::resample<1>(plane, width, height, outWidth, outHeight, pil_detail::kBilinear);
}

// Pillow's bilinear resize of one plane of float32 (`Image.fromarray(a, "F").resize(size, Image.BILINEAR)`).
inline std::vector<float> resizeBilinearPlane(const float *plane, int width, int height, int outWidth, int outHeight) {
    return pil_detail::resampleFloat(plane, width, height, outWidth, outHeight, pil_detail::kBilinear);
}

// Pillow's bicubic resize of RGB: `rgb` is width x height x 3; the result is outWidth x outHeight x 3.
inline std::vector<uint8_t> resizeBicubic(const uint8_t *rgb, int width, int height, int outWidth, int outHeight) {
    return pil_detail::resample<3>(rgb, width, height, outWidth, outHeight, pil_detail::kBicubic);
}

// Pillow's `Image.resize(..., LANCZOS)` of an RGBA picture (straight alpha): the same size is a copy; otherwise the
// colours are premultiplied (convert "RGBa"), all four channels resampled, and divided out again.
inline std::vector<uint8_t> resizeLanczosRgba(const uint8_t *rgba, int width, int height, int outWidth, int outHeight) {
    const std::size_t n = std::size_t(width) * height;
    if (width == outWidth && height == outHeight)
        return std::vector<uint8_t>(rgba, rgba + n * 4);
    std::vector<uint8_t> pre(rgba, rgba + n * 4);
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned a = pre[i * 4 + 3];
        for (int ch = 0; ch < 3; ++ch) {
            const unsigned t = pre[i * 4 + ch] * a + 128;
            pre[i * 4 + ch] = uint8_t(((t >> 8) + t) >> 8);
        }
    }
    std::vector<uint8_t> out = pil_detail::resample<4>(pre.data(), width, height, outWidth, outHeight, pil_detail::kLanczos);
    for (std::size_t i = 0; i < out.size(); i += 4) {
        const unsigned a = out[i + 3];
        if (a == 0 || a == 255)
            continue;
        for (int ch = 0; ch < 3; ++ch)
            out[i + ch] = uint8_t(std::min(255u, 255u * out[i + ch] / a));
    }
    return out;
}

} // namespace fugue_helper
