#include "engine/picture_fit.h"

#include <algorithm>
#include <cmath>

#include <QJsonArray>

#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

// Image Size: "<w>:<h>" and megapixels in, Width and Height out.
class ImageSizeKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const QStringList sides = context.input(QStringLiteral("aspect")).text().split(QLatin1Char(':'));
        const double across = sides.value(0).toDouble(), down = sides.value(1).toDouble();
        if (sides.size() != 2 || across <= 0 || down <= 0) {
            Error error = makeInputError(QStringLiteral("value_not_in_choices"), QStringLiteral("aspect"),
                                         QStringLiteral("The aspect must be two numbers such as 16:9."));
            if (const InputSpec *aspect = context.type ? context.type->input(QStringLiteral("aspect")) : nullptr;
                aspect && aspect->choices)
                error.valid = QJsonArray::fromStringList(*aspect->choices); // 13.3: the options in full
            return error;
        }
        const QSize size = sizeForMegapixels(across / down, context.input(QStringLiteral("megapixels")).number(),
                                             std::max(1, int(context.input(QStringLiteral("multiple")).number())));
        return Values{{QStringLiteral("width"), Value(size.width())}, {QStringLiteral("height"), Value(size.height())}};
    }
};

// Get Image Size: the width and height of a picture, from its handle (what the file says, an EXIF turn applied); nothing is decoded.
class GetImageSizeKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Value image = context.input(QStringLiteral("image"));
        if (!image.isMedia())
            return Result<Values>(makeInputError(QStringLiteral("missing_input"), QStringLiteral("image"), QStringLiteral("Input image has no image.")));
        const MediaHandle media = image.media();
        return Values{{QStringLiteral("width"), Value(double(media.width()))}, {QStringLiteral("height"), Value(double(media.height()))}};
    }
};

} // namespace

void addImageSizeKernels(Kernels &kernels) {
    kernels.add("fugue/image-size", std::make_shared<ImageSizeKernel>());
    kernels.add("fugue/get-image-size", std::make_shared<GetImageSizeKernel>());
}

} // namespace fugue::nodes
