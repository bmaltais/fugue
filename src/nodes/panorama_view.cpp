// 360 View (spec 14.2): perspective views out of an equirectangular picture, each at its own yaw, pitch, roll, focal length and
// aspect ratio, as a list of pictures. The projection is nodes/panorama_projection.h's, the camera's maths engine/panorama_view.h's.

#include <algorithm>
#include <cmath>
#include <vector>

#include "engine/vips.h"
#include "nodes/kernels.h"
#include "nodes/panorama_projection.h"
#include "nodes/pixel_io.h"
#include "nodes/picture_sizes.h"

namespace fugue::nodes {

namespace {

using panorama::View;

Error warning(Error error) {
    error.severity = Error::Severity::Warning;
    return error;
}

// A 360 picture is twice as wide as it is tall: within 1 % of its width (and always within 2 pixels), so a few pixels of rounding are
// not another shape (spec 14.2 says the same).
bool equirectangular(QSize size) { return std::abs(size.width() - 2 * size.height()) <= std::max(2, size.height() / 50); }

Error notEquirectangular(QSize size) {
    return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("picture"),
                          QStringLiteral("A 360 picture is twice as wide as it is tall (2:1); this one is %1 x %2.").arg(size.width()).arg(size.height()),
                          QStringLiteral("Link an equirectangular panorama, or crop or pad this picture to 2:1."));
}

// The views the node holds, or the error that says what is wrong with them.
Result<QList<View>> viewsOf(const NodeContext &context) {
    QString problem;
    const QList<View> views = panorama::viewsFromText(context.input(QStringLiteral("views")).text(), &problem);
    if (views.isEmpty())
        return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("views"), problem);
    return views;
}

// The long side every view is made at, or the error that says it is out of range.
Result<int> sizeOf(const NodeContext &context) {
    const int size = toInt(context.input(QStringLiteral("size")));
    if (size < panorama::kMinSide || size > panorama::kMaxSide)
        return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("size"),
                              QStringLiteral("A size of %1 is outside %2 to %3.").arg(size).arg(panorama::kMinSide).arg(panorama::kMaxSide));
    return size;
}

// A linked input whose value is not there yet (the node upstream has not run): not a wrong one, so a check says nothing of it.
bool notKnownYet(const NodeContext &context, const char *input) {
    return context.linkedInputs.contains(QLatin1String(input)) && context.input(QLatin1String(input)).isEmpty();
}

// A finished view as the node hands it on, right away: 16 bits a channel (a PNG of it is the same 16-bit one a float picture would make),
// half the bytes of the float view, and the float view is freed before the next is made.
Result<Value> outputOf(Pixels view) {
    for (float &v : view.data)
        v = std::clamp(v, 0.0f, 1.0f);
    const int width = view.width, height = view.height;
    try {
        std::vector<uint16_t> whole(view.data.size());
        for (size_t i = 0; i < whole.size(); ++i)
            whole[i] = uint16_t(std::lround(view.data[i] * 65535.0f));
        view = Pixels();
        const vips::VImage image =
            vips::VImage::new_from_memory_copy(whole.data(), whole.size() * sizeof(uint16_t), width, height, 3, VIPS_FORMAT_USHORT);
        const Result<MediaHandle> handle = MediaHandle::fromImage(image);
        if (!handle.ok())
            return Result<Value>(handle.errors());
        return Value(handle.value());
    } catch (const vips::VError &error) {
        return vipsError(error);
    }
}

class PanoramaViewKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<QList<View>> views = viewsOf(context);
        if (!views)
            return views.errors();
        const Result<int> size = sizeOf(context);
        if (!size)
            return size.errors();
        const Result<PanoramaSource> picture = PanoramaSource::of(context.input(QStringLiteral("picture")), QStringLiteral("picture"));
        if (!picture)
            return picture.errors();
        const QSize pictureSize(picture->width(), picture->height());
        if (!equirectangular(pictureSize))
            return notEquirectangular(pictureSize);
        const auto cancelled = [&] { return context.cancelled && context.cancelled(); };
        QList<Value> items;
        for (qsizetype i = 0; i < views->size(); ++i) {
            if (cancelled())
                return makeError(QStringLiteral("cancelled"), QStringLiteral("Cancelled."));
            if (context.progress)
                context.progress(double(i) / views->size(), QStringLiteral("view"), QStringLiteral("View %1 of %2").arg(i + 1).arg(views->size()));
            const View &view = views->at(i);
            const auto frame = panorama::frameSize(view.aspect, size.value());
            Pixels made = panoramaView(picture.value(), view.camera, (*frame)[0], (*frame)[1], cancelled);
            if (cancelled())
                return makeError(QStringLiteral("cancelled"), QStringLiteral("Cancelled."));
            Result<Value> kept = outputOf(std::move(made));
            if (!kept)
                return kept.errors();
            items.append(kept.value());
        }
        return Values{{QStringLiteral("views"), Value::list(items)}};
    }

    // Before a run: a picture that is not 2:1, the views that do not parse, and the views that ask more detail than the picture holds
    // (they still run). A linked input whose value is not known yet is not checked.
    Errors check(const NodeContext &context) const override {
        Errors found;
        QList<View> views;
        int size = 0;
        if (!notKnownYet(context, "views")) {
            const Result<QList<View>> parsed = viewsOf(context);
            if (!parsed)
                found.append(parsed.errors());
            else
                views = parsed.value();
        }
        if (!notKnownYet(context, "size")) {
            const Result<int> side = sizeOf(context);
            if (!side)
                found.append(side.errors());
            else
                size = side.value();
        }
        if (!found.isEmpty())
            return found;
        const QSize pictureSize = context.inputSizes.value(QStringLiteral("picture"));
        if (!pictureSize.isValid())
            return found;
        if (!equirectangular(pictureSize))
            return {notEquirectangular(pictureSize)};
        if (views.isEmpty() || size == 0)
            return found;
        // One warning for all the views that are soft, with the most they ask for (at the middle of the view, as the picture is read).
        QStringList soft;
        double most = 0;
        for (qsizetype i = 0; i < views.size(); ++i) {
            const double asks = viewPixelsPerDegree(size, views.at(i).camera.focal);
            if (asks > panoramaPixelsPerDegree(pictureSize.width()) * 1.05) {
                soft.append(QString::number(i + 1));
                most = std::max(most, asks);
            }
        }
        if (!soft.isEmpty()) {
            const QString which = soft.size() == 1 ? QStringLiteral("View %1 asks").arg(soft.first())
                                                   : QStringLiteral("Views %1 and %2 ask").arg(soft.mid(0, soft.size() - 1).join(QStringLiteral(", ")), soft.last());
            found.append(warning(makeInputError(
                QStringLiteral("view_soft"), QStringLiteral("views"),
                QStringLiteral("%1 for %2 pixels a degree and the picture holds %3: they will look soft.")
                    .arg(which).arg(most, 0, 'f', 1).arg(panoramaPixelsPerDegree(pictureSize.width()), 0, 'f', 1),
                QStringLiteral("Use a larger picture, a smaller size or a wider lens."))));
        }
        return found;
    }

    // The first view's size stands for the list's.
    PictureSizes outputSizes(const NodeContext &context) const override {
        const Result<QList<View>> views = viewsOf(context);
        const Result<int> size = sizeOf(context);
        if (!views || !size)
            return {};
        const auto frame = panorama::frameSize(views->first().aspect, size.value());
        return {{QStringLiteral("views"), QSize((*frame)[0], (*frame)[1])}};
    }

    // Which chip is picked on the face changes nothing a run makes.
    QStringList unkeyedInputs(const NodeContext &) const override { return {QStringLiteral("selected")}; }
};

} // namespace

void addPanoramaViewKernels(Kernels &kernels) { kernels.add("fugue/panorama-view", std::make_shared<PanoramaViewKernel>()); }

} // namespace fugue::nodes
