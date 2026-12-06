// Remove Object (LaMa Fill, spec 14.1): the masked part of a picture filled from what surrounds it. The helper's image.removeobject (LaMa
// through ONNX Runtime, helper/src/lama.h) does the work wherever a helper runs it: this machine's, an ssh host's, a RunPod pod's. This is
// the Remove Object pack's LaMa Fill node as a built-in (same inputs, output and model download), so nothing is installed or trusted for it;
// the pack keeps working beside it. Same shape as Remove Background: one helper stage, the picture and the mask sent as PNG files, the
// filled picture read back from the file the stage wrote.

#include <QDir>
#include <QFileInfo>
#include <QJsonObject>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/upscale_model.h"

namespace fugue::nodes {

namespace {

const QString kCapability = QStringLiteral("image.removeobject");

class RemoveObjectKernel : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = kCapability;
        return requirement;
    }

    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        const QString device = context.input(QStringLiteral("device")).text();
        if (!device.isEmpty() && device != QLatin1String("auto") && device != QLatin1String("cpu") && device != QLatin1String("cuda"))
            return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("device"),
                                  QStringLiteral("Device \"%1\" is not auto, cpu or cuda.").arg(device));
        const Result<QJsonValue> model = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No LaMa model is picked."),
                                                   QStringLiteral("Pick one in the node (the catalog lists the download)."));
        if (!model)
            return model.errors();
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        const Result<QString> mask = pictureFile(context, QStringLiteral("mask"), QStringLiteral("mask.png"));
        if (!mask)
            return mask.errors();
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", QJsonObject{{"model_path", model.value()}}}, {"device", device.isEmpty() ? QStringLiteral("auto") : device}};
        request.inputs.insert(QStringLiteral("image"), QJsonObject{{"path", picture.value()}});
        request.inputs.insert(QStringLiteral("mask"), QJsonObject{{"path", mask.value()}});
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &, const JobResult &result) override {
        const QString path = result.outputs.value(QStringLiteral("image")).toObject().value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without a picture."));
        const Result<MediaHandle> handle = MediaHandle::probe(MediaType::Image, path, *context.hashes);
        if (!handle)
            return handle.errors();
        Values out;
        out.insert(QStringLiteral("image"), Value(handle.value()));
        return out;
    }
};

} // namespace

void addRemoveObjectKernels(Kernels &kernels) { kernels.add("fugue/remove-object", std::make_shared<RemoveObjectKernel>()); }

} // namespace fugue::nodes
