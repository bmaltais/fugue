#include "engine/canvas_resize.h"

#include <algorithm>

namespace fugue::mask {

MaskPaint movedPixels(const MaskPaint &source, int width, int height, int dx, int dy, uint8_t outside) {
    const int channels = source.channels();
    std::vector<uint8_t> pixels(size_t(width) * size_t(height) * size_t(channels), outside);
    const int x0 = std::max(0, dx), x1 = std::min(width, dx + source.width());
    const int y0 = std::max(0, dy), y1 = std::min(height, dy + source.height());
    if (x0 < x1)
        for (int y = y0; y < y1; ++y) {
            const uint8_t *from = source.pixels().data() + (size_t(y - dy) * size_t(source.width()) + size_t(x0 - dx)) * size_t(channels);
            std::copy(from, from + size_t(x1 - x0) * size_t(channels), pixels.data() + (size_t(y) * size_t(width) + size_t(x0)) * size_t(channels));
        }
    return MaskPaint(width, height, pixels, channels);
}

bool growsCanvas(int oldWidth, int oldHeight, const IRect &to) {
    return to.x < 0 || to.y < 0 || to.x + to.width > oldWidth || to.y + to.height > oldHeight;
}

} // namespace fugue::mask
