#include "engine/picture_fit.h"

#include <algorithm>
#include <cmath>

namespace fugue {

QSize sizeForMegapixels(double aspect, double megapixels, int multiple) {
    const double area = megapixels * kMegapixel;
    const int w = std::max(1, int(std::lround(std::sqrt(area * aspect) / multiple))) * multiple;
    const int h = std::max(1, int(std::lround(area / w / multiple))) * multiple;
    return {w, h};
}

QSize fitMegapixel(int width, int height) { return sizeForMegapixels(double(width) / height, 1.0, kSizeMultiple); }

int alongside(double length, double aspect) { return std::max(1, int(std::lround(length * aspect / kSizeMultiple))) * kSizeMultiple; }

bool mayGoAsItIs(const QSize &picture) {
    const double area = double(picture.width()) * picture.height();
    return picture.width() % kSizeMultiple == 0 && picture.height() % kSizeMultiple == 0 && area <= 1.6 * kMegapixel &&
           area >= 0.4 * kMegapixel;
}

std::optional<QSize> ownSentSize(const QSize &picture, std::optional<bool> asItIs) {
    if (asItIs ? *asItIs : false)
        return picture;
    const QSize fitted = fitMegapixel(picture.width(), picture.height());
    if (asItIs || !mayGoAsItIs(picture) || fitted == picture)
        return fitted;
    return std::nullopt;
}

std::optional<QSize> startImageSize(std::optional<int> width, std::optional<int> height, const QSize &picture, const std::optional<QSize> &own) {
    const double aspect = double(picture.width()) / picture.height();
    if (width && height)
        return QSize(*width, *height);
    if (width)
        return QSize(*width, alongside(*width, 1 / aspect));
    if (height)
        return QSize(alongside(*height, aspect), *height);
    return own;
}

} // namespace fugue
