// Depth Estimate (spec 14.1): a picture as a depth picture, near light and far dark. The helper's image.depth (Depth Anything V2 through ONNX
// Runtime, helper/src/depth.h) does the work wherever a helper runs it: this machine's, an ssh host's, a RunPod pod's. This is the Depth pack's
// node as a built-in (same inputs, output and model download), so nothing is installed or trusted for it; the pack keeps working beside it.
// Same shape as Remove Background: one helper stage, the picture sent as a PNG, the depth picture read back from the file the stage wrote.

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

const QString kCapability = QStringLiteral("image.depth");

class DepthKernel : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = kCapability;
        return requirement;
    }

    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        // A wired number can be anything: checked as a double (the helper takes a whole number, as the pack's int()).
        const double resolution = context.input(QStringLiteral("resolution")).number();
        if (!std::isfinite(resolution) || resolution < 224 || resolution > 2048)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("resolution"),
                                  QStringLiteral("A resolution of %1 is outside 224 to 2048.").arg(resolution));
        const QString device = context.input(QStringLiteral("device")).text();
        if (!device.isEmpty() && device != QLatin1String("auto") && device != QLatin1String("cpu") && device != QLatin1String("cuda"))
            return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("device"),
                                  QStringLiteral("Device \"%1\" is not auto, cpu or cuda.").arg(device));
        const Result<QJsonValue> model = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No Depth Anything model is picked."),
                                                   QStringLiteral("Pick one in the node (the catalog lists the download)."));
        if (!model)
            return model.errors();
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", QJsonObject{{"model_path", model.value()}}},
                                     {"resolution", int(resolution)},
                                     {"device", device.isEmpty() ? QStringLiteral("auto") : device}};
        request.inputs.insert(QStringLiteral("image"), QJsonObject{{"path", picture.value()}});
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &, const JobResult &result) override {
        const QString path = result.outputs.value(QStringLiteral("depth")).toObject().value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without a depth picture."));
        const Result<MediaHandle> handle = MediaHandle::probe(MediaType::Image, path, *context.hashes);
        if (!handle)
            return handle.errors();
        Values out;
        out.insert(QStringLiteral("depth"), Value(handle.value()));
        return out;
    }
};

} // namespace

void addDepthKernels(Kernels &kernels) { kernels.add("fugue/depth", std::make_shared<DepthKernel>()); }

} // namespace fugue::nodes
