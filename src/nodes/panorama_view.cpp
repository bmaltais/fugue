// 360 View (spec 14.2): perspective views out of an equirectangular picture, each at its own yaw, pitch, roll, focal length and
// aspect ratio, as a list of pictures. The projection is nodes/panorama_projection.h's, the camera's maths engine/panorama_view.h's.

#include <cmath>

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

// A 360 picture is twice as wide as it is tall: a few pixels of rounding are not another shape.
bool equirectangular(QSize size) { return std::abs(size.width() - 2 * size.height()) <= std::max(2, size.height() / 50); }

Error notEquirectangular(QSize size) {
    return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("picture"),
                          QStringLiteral("A 360 picture is twice as wide as it is tall (2:1); this one is %1 x %2.").arg(size.width()).arg(size.height()),
                          QStringLiteral("Link an equirectangular panorama, or crop or pad this picture to 2:1."));
}

// The views the node holds and the long side every one is made at, or the error that says what is wrong with them.
struct Request {
    QList<View> views;
    int size = 0;
};

Result<Request> requestOf(const NodeContext &context) {
    QString problem;
    Request request;
    request.views = panorama::viewsFromText(context.input(QStringLiteral("views")).text(), &problem);
    if (request.views.isEmpty())
        return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("views"), problem);
    request.size = toInt(context.input(QStringLiteral("size")));
    if (request.size < panorama::kMinSide || request.size > panorama::kMaxSide)
        return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("size"),
                              QStringLiteral("A size of %1 is outside %2 to %3.").arg(request.size).arg(panorama::kMinSide).arg(panorama::kMaxSide));
    return request;
}

class PanoramaViewKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<Request> request = requestOf(context);
        if (!request)
            return request.errors();
        const Result<Pixels> picture = pixelsOf(context.input(QStringLiteral("picture")), QStringLiteral("picture"));
        if (!picture)
            return picture.errors();
        const QSize pictureSize(picture->width, picture->height);
        if (!equirectangular(pictureSize))
            return notEquirectangular(pictureSize);
        QList<Value> items;
        for (qsizetype i = 0; i < request->views.size(); ++i) {
            if (context.cancelled && context.cancelled())
                return makeError(QStringLiteral("cancelled"), QStringLiteral("Cancelled."));
            if (context.progress)
                context.progress(double(i) / request->views.size(), QStringLiteral("view"), QStringLiteral("View %1 of %2").arg(i + 1).arg(request->views.size()));
            const View &view = request->views.at(i);
            const auto frame = panorama::frameSize(view.aspect, request->size);
            Result<Values> made = namedOutput(panoramaView(picture.value(), view.camera, (*frame)[0], (*frame)[1]), "views");
            if (!made)
                return made.errors();
            items.append(made->value(QStringLiteral("views")));
        }
        return Values{{QStringLiteral("views"), Value::list(items)}};
    }

    // Before a run: a picture that is not 2:1, the views that do not parse, and the views that ask more detail than the picture holds
    // (they still run).
    Errors check(const NodeContext &context) const override {
        Errors found;
        const Result<Request> request = requestOf(context);
        if (!request) {
            for (const Error &error : request.errors())
                found.append(error);
            return found;
        }
        const QSize size = context.inputSizes.value(QStringLiteral("picture"));
        if (!size.isValid())
            return found;
        if (!equirectangular(size))
            return {notEquirectangular(size)};
        for (qsizetype i = 0; i < request->views.size(); ++i) {
            const View &view = request->views.at(i);
            const double soft = upsampling(request->size, view.camera.focal, size.width());
            if (soft > 1.05)
                found.append(warning(makeInputError(
                    QStringLiteral("view_soft"), QStringLiteral("views"),
                    QStringLiteral("View %1 asks for %2 pixels a degree and the picture holds %3: it will look soft.")
                        .arg(i + 1).arg(request->size / panorama::fieldOfView(view.camera.focal), 0, 'f', 1).arg(size.width() / 360.0, 0, 'f', 1),
                    QStringLiteral("Use a larger picture, a smaller size or a wider lens."))));
        }
        return found;
    }

    // The first view's size stands for the list's.
    PictureSizes outputSizes(const NodeContext &context) const override {
        const Result<Request> request = requestOf(context);
        if (!request)
            return {};
        const auto frame = panorama::frameSize(request->views.first().aspect, request->size);
        return {{QStringLiteral("views"), QSize((*frame)[0], (*frame)[1])}};
    }

    // Which chip is picked on the face changes nothing a run makes.
    QStringList unkeyedInputs(const NodeContext &) const override { return {QStringLiteral("selected")}; }
};

} // namespace

void addPanoramaViewKernels(Kernels &kernels) { kernels.add("fugue/panorama-view", std::make_shared<PanoramaViewKernel>()); }

} // namespace fugue::nodes
