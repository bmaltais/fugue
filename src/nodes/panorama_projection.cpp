#include "nodes/panorama_projection.h"

#include <glib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <future>
#include <system_error>
#include <thread>
#include <vector>

#include "engine/vips.h"

namespace fugue::nodes {

using panorama::kPi;

PanoramaSource::PanoramaSource(const Pixels &pixels)
    : m_data(pixels.data.data()), m_format(Format::Float), m_width(pixels.width), m_height(pixels.height), m_bands(pixels.channels) {}

Result<PanoramaSource> PanoramaSource::of(const Value &picture, const QString &input) {
    if (!picture.isMedia())
        return makeInputError(QStringLiteral("missing_input"), input, QStringLiteral("Input %1 has no image.").arg(input));
    const Result<vips::VImage> loaded = picture.media().image();
    if (!loaded.ok())
        return Result<PanoramaSource>(loaded.errors());
    PanoramaSource source;
    try {
        initVips();
        const vips::VImage &image = loaded.value();
        source.m_width = image.width();
        source.m_height = image.height();
        source.m_bands = image.bands();
        switch (image.format()) {
        case VIPS_FORMAT_UCHAR:
            source.m_format = Format::Byte;
            break;
        case VIPS_FORMAT_USHORT:
            source.m_format = Format::Short;
            break;
        case VIPS_FORMAT_FLOAT:
            source.m_format = Format::Float;
            break;
        default: { // another storage (signed, double, ...): the pixel nodes' own float reading
            const Result<Pixels> pixels = pixelsFromImage(image, input);
            if (!pixels.ok())
                return Result<PanoramaSource>(pixels.errors());
            const auto owned = std::make_shared<const Pixels>(pixels.value());
            PanoramaSource floats(*owned);
            floats.m_owner = owned;
            return floats;
        }
        }
        size_t size = 0;
        void *memory = const_cast<vips::VImage &>(image).write_to_memory(&size);
        source.m_owner = std::shared_ptr<const void>(memory, [](const void *p) { g_free(const_cast<void *>(p)); });
        source.m_data = memory;
    } catch (const vips::VError &error) {
        Error unreadable = vipsError(error, QStringLiteral("media_unreadable"));
        unreadable.input = input;
        return unreadable;
    }
    return source;
}

namespace {

// Catmull-Rom weights of the four taps around a position `t` (0..1) between the middle two.
std::array<float, 4> weights(float t) {
    const float t2 = t * t, t3 = t2 * t;
    return {0.5f * (-t3 + 2 * t2 - t), 0.5f * (3 * t3 - 5 * t2 + 2), 0.5f * (-3 * t3 + 4 * t2 + t), 0.5f * (t3 - t2)};
}

// A sample of the picture as 0..1: bytes and shorts over their full scale, floats as they are.
template <class T> struct Scale { static constexpr float value = 1.0f; };
template <> struct Scale<uint8_t> { static constexpr float value = 1.0f / 255.0f; };
template <> struct Scale<uint16_t> { static constexpr float value = 1.0f / 65535.0f; };

// Reads the panorama's samples of type T.
template <class T> class Reader {
public:
    Reader(const void *data, int width, int height) : m_data(static_cast<const T *>(data)), m_width(width), m_height(height) {}

    // The picture's red, green and blue at (longitude, latitude), radians, 0..1: the Catmull-Rom weights worked out once for the three.
    void sample(double longitude, double latitude, int bands, float out[3]) const {
        const double u = (longitude / (2 * kPi) + 0.5) * m_width - 0.5, v = (0.5 - latitude / kPi) * m_height - 0.5;
        const double fu = std::floor(u), fv = std::floor(v);
        const auto wx = weights(float(u - fu)), wy = weights(float(v - fv));
        const long x0 = long(fu) - 1, y0 = long(fv) - 1;
        float sum[3] = {0, 0, 0};
        const auto add = [&](float weight, long x, long y) {
            x %= m_width;
            if (x < 0)
                x += m_width;
            const T *p = m_data + (size_t(y) * m_width + size_t(x)) * bands;
            // Gray (one band, or gray and alpha) is its own red, green and blue.
            sum[0] += weight * float(p[0]);
            sum[1] += weight * float(p[bands >= 3 ? 1 : 0]);
            sum[2] += weight * float(p[bands >= 3 ? 2 : 0]);
        };
        for (int j = 0; j < 4; ++j) {
            long y = y0 + j;
            bool pole = false; // a row past a pole is the one beside it, on the far side of the globe
            if (y < 0) {
                y = -y - 1;
                pole = true;
            } else if (y >= m_height) {
                y = 2L * m_height - 1 - y;
                pole = true;
            }
            y = std::clamp(y, 0L, long(m_height) - 1);
            for (int i = 0; i < 4; ++i) {
                const float weight = wx[i] * wy[j];
                const long x = x0 + i;
                if (!pole) {
                    add(weight, x, y);
                } else if (m_width % 2 == 0) {
                    add(weight, x + m_width / 2, y);
                } else { // an odd width has no column exactly opposite: the middle of the two beside it is
                    add(weight / 2, x + m_width / 2, y);
                    add(weight / 2, x + m_width / 2 + 1, y);
                }
            }
        }
        for (int c = 0; c < 3; ++c)
            out[c] = std::clamp(sum[c] * Scale<T>::value, 0.0f, 1.0f);
    }

private:
    const T *m_data;
    int m_width, m_height;
};

// Calls row(y) for every y below `rows`, over all cores, until `cancelled` says stop. A worker that cannot be started is left out:
// the futures join on the way out of any exception, and the calling thread works too.
void forEachRow(int rows, const std::function<bool()> &cancelled, const std::function<void(int)> &row) {
    std::atomic<int> next{0};
    const auto work = [&] {
        for (int y = next.fetch_add(1); y < rows; y = next.fetch_add(1)) {
            if (cancelled && cancelled()) {
                next = rows;
                return;
            }
            row(y);
        }
    };
    const int helpers = std::clamp(int(std::thread::hardware_concurrency()), 1, rows) - 1;
    std::vector<std::future<void>> running;
    for (int t = 0; t < helpers; ++t) {
        try {
            running.push_back(std::async(std::launch::async, work));
        } catch (const std::system_error &) {
            break;
        }
    }
    work();
    for (std::future<void> &worker : running)
        worker.get();
}

template <class T>
Pixels render(const Reader<T> &reader, int sourceWidth, int sourceHeight, int bands, const panorama::Camera &camera, int width, int height,
              const std::function<bool()> &cancelled) {
    Pixels out(width, height, 3);
    const panorama::Mat3 turn = panorama::rotation(camera);
    const auto angles = [&](double px, double py) {
        const auto ray = panorama::rayOf(camera.focal, width, height, px, py);
        return panorama::longitudeLatitude(panorama::direction(turn, ray[0], ray[1]));
    };
    const double perRadianAcross = sourceWidth / (2 * kPi), perRadianDown = sourceHeight / kPi;
    const auto turned = [](double a, double b) { // the angle between two longitudes
        double d = std::fabs(a - b);
        return d > kPi ? 2 * kPi - d : d;
    };
    const int most = maxSamplesPerSide(width, height);

    forEachRow(height, cancelled, [&](int y) {
        for (int x = 0; x < width; ++x) {
            // The pixel's footprint in the source's pixels: how far a step of one view pixel goes.
            const auto here = angles(x, y), right = angles(x + 1, y), below = angles(x, y + 1);
            const double across = std::max(turned(here[0], right[0]), turned(here[0], below[0])) * perRadianAcross;
            const double down = std::max(std::fabs(here[1] - right[1]), std::fabs(here[1] - below[1])) * perRadianDown;
            const int n = std::clamp(int(std::ceil(std::max(across, down) - 0.25)), 1, most);
            float sum[3] = {0, 0, 0};
            for (int j = 0; j < n; ++j)
                for (int i = 0; i < n; ++i) {
                    const auto at = n == 1 ? here : angles(x + (i + 0.5) / n - 0.5, y + (j + 0.5) / n - 0.5);
                    float rgb[3];
                    reader.sample(at[0], at[1], bands, rgb);
                    for (int c = 0; c < 3; ++c)
                        sum[c] += rgb[c];
                }
            for (int c = 0; c < 3; ++c)
                out.at(x, y, c) = sum[c] / float(n * n);
        }
    });
    return out;
}

} // namespace

// The one place that opens a source's samples by their type: `use` is given the reader of its type.
struct PanoramaSampler {
    template <class Use> static auto open(const PanoramaSource &s, Use &&use) {
        switch (s.m_format) {
        case PanoramaSource::Format::Byte:
            return use(Reader<uint8_t>(s.m_data, s.m_width, s.m_height));
        case PanoramaSource::Format::Short:
            return use(Reader<uint16_t>(s.m_data, s.m_width, s.m_height));
        case PanoramaSource::Format::Float:
            break;
        }
        return use(Reader<float>(s.m_data, s.m_width, s.m_height));
    }
};

// Where the whole view would pass the budget, fewer than kMaxSamples (never below one).
int maxSamplesPerSide(int width, int height) { return std::clamp(int(std::sqrt(kSampleBudget / (double(width) * height))), 1, kMaxSamples); }

double viewPixelsPerDegree(int viewLongSide, double focal) { return viewLongSide * focal / panorama::kSensorLongSide * kPi / 180.0; }

double panoramaPixelsPerDegree(int panoramaWidth) { return panoramaWidth / 360.0; }

Pixels panoramaView(const PanoramaSource &source, const panorama::Camera &camera, int width, int height, const std::function<bool()> &cancelled) {
    if (source.width() < 2 || source.height() < 2 || width < 1 || height < 1)
        return Pixels(std::max(width, 0), std::max(height, 0), 3);
    return PanoramaSampler::open(source, [&](const auto &reader) { return render(reader, source.width(), source.height(), source.bands(), camera, width, height, cancelled); });
}

std::array<float, 3> panoramaSample(const PanoramaSource &source, double longitude, double latitude) {
    std::array<float, 3> rgb{};
    PanoramaSampler::open(source, [&](const auto &reader) {
        reader.sample(longitude, latitude, source.bands(), rgb.data());
        return 0;
    });
    return rgb;
}

} // namespace fugue::nodes
