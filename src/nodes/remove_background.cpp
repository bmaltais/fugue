// Remove Background Mask (spec 14.1): the subject of a picture as a mask. The helper's image.removebg (BiRefNet through ONNX
// Runtime, helper/src/birefnet.h) does the work wherever a helper runs it: this machine's, an ssh host's, a RunPod pod's. This is
// the Remove Background pack's node as a built-in, so nothing is installed or trusted for it; the pack keeps working beside it.
//
// The pattern of a node that is one helper stage with a picture in and a picture out (the next ones, Segment and Depth, follow it):
// requirement() names the capability, request() names the model (modelFile: a path here, a handle for a host) and sends the picture
// as a PNG, outputs() reads the file the stage wrote.

#include <QDir>
#include <QFileInfo>
#include <QJsonObject>

#include <cmath>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/upscale_model.h"

namespace fugue::nodes {

namespace {

const QString kCapability = QStringLiteral("image.removebg");

class RemoveBackgroundKernel : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = kCapability;
        return requirement;
    }

    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        // A wired number can be anything: checked as a double.
        const double threshold = context.input(QStringLiteral("threshold")).number();
        if (!std::isfinite(threshold) || threshold < 0 || threshold > 1)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("threshold"),
                                  QStringLiteral("A threshold of %1 is outside 0 to 1.").arg(threshold));
        const QString device = context.input(QStringLiteral("device")).text();
        if (!device.isEmpty() && device != QLatin1String("auto") && device != QLatin1String("cpu") && device != QLatin1String("cuda"))
            return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("device"),
                                  QStringLiteral("Device \"%1\" is not auto, cpu or cuda.").arg(device));
        const Result<QJsonValue> model = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No BiRefNet model is picked."),
                                                   QStringLiteral("Pick one in the node (the catalog lists the downloads)."));
        if (!model)
            return model.errors();
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", QJsonObject{{"model_path", model.value()}}},
                                     {"invert", context.input(QStringLiteral("invert")).json().toBool()},
                                     {"threshold", threshold},
                                     {"device", device.isEmpty() ? QStringLiteral("auto") : device}};
        request.inputs.insert(QStringLiteral("image"), QJsonObject{{"path", picture.value()}});
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &, const JobResult &result) override {
        const QString path = result.outputs.value(QStringLiteral("mask")).toObject().value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without a mask."));
        const Result<MediaHandle> handle = MediaHandle::probe(MediaType::Image, path, *context.hashes);
        if (!handle)
            return handle.errors();
        Result<Pixels> mask = maskOf(Value(handle.value()), QStringLiteral("mask"));
        if (!mask)
            return mask.errors();
        return namedOutput(std::move(mask.value()), "mask");
    }
};

} // namespace

void addRemoveBackgroundKernels(Kernels &kernels) { kernels.add("fugue/remove-background", std::make_shared<RemoveBackgroundKernel>()); }

} // namespace fugue::nodes
