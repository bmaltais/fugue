#include "nodes/straighten_pixels.h"

#include "engine/straighten.h"

#include <algorithm>
#include <cmath>

namespace fugue::nodes {

Pixels straightened(const Pixels &in, double angle, bool keepAll) {
    if (in.width < 1 || in.height < 1 || straighten::wrapped(angle) == 0.0)
        return in;
    const QSize source(in.width, in.height);
    const QSize size = keepAll ? straighten::expandedSize(source, angle) : straighten::keptSize(source, angle);
    const bool hasAlpha = in.channels == 4;
    const int color = hasAlpha ? 3 : in.channels;
    // Cut: the rectangle lies inside the picture, so a tap past an edge (rounding) takes the edge. Kept whole: a tap past an edge is
    // empty, so the corners come out transparent and the border fades over a pixel.
    const int outChannels = keepAll && !hasAlpha ? in.channels + 1 : in.channels;
    Pixels out(size.width(), size.height(), outChannels);
    const straighten::Turn turn = straighten::turnOf(angle);
    for (int y = 0; y < size.height(); ++y)
        for (int x = 0; x < size.width(); ++x) {
            const QPointF at = straighten::sourcePoint(source, size, turn, x, y);
            const double fx = at.x() - 0.5;
            const double fy = at.y() - 0.5;
            const int x0 = int(std::floor(fx));
            const int y0 = int(std::floor(fy));
            const double tx = fx - x0;
            const double ty = fy - y0;
            double sum[3] = {0, 0, 0};
            double weight = 0;
            for (int j = 0; j < 2; ++j)
                for (int i = 0; i < 2; ++i) {
                    const double w = (i ? tx : 1 - tx) * (j ? ty : 1 - ty);
                    int px = x0 + i;
                    int py = y0 + j;
                    if (keepAll) {
                        if (px < 0 || py < 0 || px >= in.width || py >= in.height)
                            continue;
                    } else {
                        px = std::clamp(px, 0, in.width - 1);
                        py = std::clamp(py, 0, in.height - 1);
                    }
                    const double a = hasAlpha ? in.at(px, py, 3) : 1.0;
                    for (int ch = 0; ch < color; ++ch)
                        sum[ch] += w * a * in.at(px, py, ch);
                    weight += w * a;
                }
            // Premultiplied taps, so what is transparent leaks no colour into its neighbours.
            for (int ch = 0; ch < color; ++ch)
                out.at(x, y, ch) = weight > 1e-9 ? float(sum[ch] / weight) : 0.0f;
            // The alpha is the weight the taps carry: the picture's own, or 1 over what the taps cover.
            if (outChannels == 4)
                out.at(x, y, 3) = float(std::clamp(weight, 0.0, 1.0));
        }
    return out;
}

} // namespace fugue::nodes
