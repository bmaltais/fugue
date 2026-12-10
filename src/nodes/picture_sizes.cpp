#include "nodes/picture_sizes.h"

#include <algorithm>
#include <cmath>

#include "nodes/pixel_io.h"

namespace fugue::nodes::picturesize {

namespace {

// A computed side as a whole number that cannot overflow: far past kMaxSide it only has to stay past it.
int side(double value) { return std::isfinite(value) ? int(std::min(value, 1e9)) : kMaxSide + 1; }

} // namespace

int scaled(int length, int to, int from) { return std::max(1, int(std::nearbyint(double(length) * to / from))); }

QSize resize(QSize in, int width, int height, const QString &fit) {
    if (width == 0 && height == 0)
        return in;
    if (width == 0)
        width = scaled(in.width(), height, in.height());
    else if (height == 0)
        height = scaled(in.height(), width, in.width());
    if (fit == QLatin1String("contain")) {
        // Fit inside the box: the side that limits takes the box's size exactly.
        if (double(width) / in.width() <= double(height) / in.height())
            height = std::min(height, scaled(in.height(), width, in.width()));
        else
            width = std::min(width, scaled(in.width(), height, in.height()));
    }
    return {width, height}; // stretch, and cover (which trims the overflow)
}

QSize snapped(QSize size, double maxMegapixels, int multiple) {
    multiple = std::max(1, multiple);
    // The sides in units of the multiple; 1e-9 keeps a side that is exactly on a multiple (4096 of 6000 x 6000 at 16 MP) from
    // falling one below it by rounding error.
    double w = double(size.width()) / multiple, h = double(size.height()) / multiple;
    const double area = double(size.width()) * size.height();
    const double cap = maxMegapixels * 1024 * 1024;
    if (cap > 0 && area > cap) {
        const double scale = std::sqrt(cap / area);
        w *= scale;
        h *= scale;
    }
    const auto floored = [multiple](double units) { return std::max(1.0, std::floor(units + 1e-9)) * multiple; };
    return {side(floored(w)), side(floored(h))};
}

QSize megapixels(QSize in, double megapixels, int multiple) {
    multiple = std::max(1, multiple);
    const double scale = std::sqrt(megapixels * 1024 * 1024 / (double(in.width()) * in.height()));
    const double width = std::nearbyint(in.width() * scale / multiple) * multiple;
    const double height = std::nearbyint(in.height() * scale / multiple) * multiple;
    return {width < 1 ? multiple : side(width), height < 1 ? multiple : side(height)};
}

QSize upscale(QSize in, double scale) {
    if (!std::isfinite(scale))
        return {kMaxSide + 1, kMaxSide + 1};
    return {side(std::max(1.0, std::nearbyint(in.width() * scale))), side(std::max(1.0, std::nearbyint(in.height() * scale)))};
}

QSize crop(QSize in, int x, int y, int width, int height) {
    x = std::clamp(x, 0, in.width() - 1);
    y = std::clamp(y, 0, in.height() - 1);
    return {std::min(std::max(width, 1), in.width() - x), std::min(std::max(height, 1), in.height() - y)};
}

std::optional<QRect> parseCrop(const QString &text) {
    const QStringList parts = text.split(QLatin1Char(','));
    if (parts.size() != 4)
        return std::nullopt;
    int numbers[4];
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        numbers[i] = parts.at(i).trimmed().toInt(&ok);
        if (!ok || numbers[i] < (i < 2 ? 0 : 1))
            return std::nullopt;
    }
    return QRect(numbers[0], numbers[1], numbers[2], numbers[3]);
}

QString cropText(const QRect &rect) {
    return QStringLiteral("%1,%2,%3,%4").arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height());
}

QRect cropped(QSize size, const QRect &rect) {
    const int x = std::clamp(rect.x(), 0, size.width() - 1);
    const int y = std::clamp(rect.y(), 0, size.height() - 1);
    return QRect(QPoint(x, y), crop(size, x, y, rect.width(), rect.height()));
}

QSize pad(QSize in, int left, int top, int right, int bottom, int targetWidth, int targetHeight) {
    if (targetWidth > 0 && targetHeight > 0)
        return {targetWidth, targetHeight};
    return {in.width() + left + right, in.height() + top + bottom};
}

bool tooBig(QSize size) { return size.width() > kMaxSide || size.height() > kMaxSide; }

Error tooBigError(const QString &input, const QString &what, QSize size) {
    return makeInputError(QStringLiteral("value_out_of_range"), input,
                          QStringLiteral("%1 makes a picture of %2 x %3, past %4 on a side.")
                              .arg(what).arg(size.width()).arg(size.height()).arg(kMaxSide));
}

Error megapixelsTooBigError(double megapixels, QSize size) {
    return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("megapixels"),
                          QStringLiteral("%1 megapixels makes a picture of %2 x %3, above %4 on a side.")
                              .arg(megapixels).arg(size.width()).arg(size.height()).arg(kMaxSide));
}

Error megapixelsCheckError(QSize size) {
    return tooBigError(QStringLiteral("megapixels"), QStringLiteral("This many megapixels"), size);
}

std::optional<int> wholeInput(const NodeContext &context, const char *name) {
    const Value value = context.input(QString::fromLatin1(name));
    return value.isEmpty() ? std::nullopt : std::optional<int>(toInt(value));
}

std::optional<double> numberInput(const NodeContext &context, const char *name) {
    const Value value = context.input(QString::fromLatin1(name));
    return value.isEmpty() ? std::nullopt : std::optional<double>(value.number());
}

PictureSizes imageSizes(const std::optional<QSize> &size) {
    return size && !tooBig(*size) ? PictureSizes{{QStringLiteral("image"), *size}} : PictureSizes();
}

PictureSizes passedSizes(const std::optional<QSize> &size) {
    return size ? PictureSizes{{QStringLiteral("image"), *size}} : PictureSizes();
}

PictureSizes SameSizeKernel::outputSizes(const NodeContext &context) const {
    const auto size = context.inputSizes.constFind(QStringLiteral("image"));
    return size == context.inputSizes.constEnd() ? PictureSizes() : passedSizes(size.value());
}

} // namespace fugue::nodes::picturesize
