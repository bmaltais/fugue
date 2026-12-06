// Select Subject / Segment by Points or Box (spec 14.1): the object a person points at, as a mask. The helper's image.segment (SAM 2.1
// through ONNX Runtime, helper/src/sam.h) does the work wherever a helper runs it: this machine's, an ssh host's, a RunPod pod's. This is
// the Segment pack's node as a built-in (same inputs, same model downloads), so nothing is installed or trusted for it; the pack keeps
// working beside it. The helper keeps the picture's embeddings for the last two pictures: a change of points runs the decoder alone.
//
// Same shape as Remove Background: requirement() names the capability, request() names the model (modelFile: a path here, a handle
// for a host) and sends the picture as a PNG, outputs() reads the mask file the stage wrote.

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

const QString kCapability = QStringLiteral("image.segment");

class SegmentKernel : public ProviderKernel {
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
        const Result<QJsonValue> model = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No SAM 2.1 model is picked."),
                                                   QStringLiteral("Pick one in the node (the catalog lists the downloads)."));
        if (!model)
            return model.errors();
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        // The points and the box are text, parsed (and refused in words) by the helper, which knows the picture's size.
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", QJsonObject{{"model_path", model.value()}}},
                                     {"positive", context.input(QStringLiteral("positive")).text()},
                                     {"negative", context.input(QStringLiteral("negative")).text()},
                                     {"box", context.input(QStringLiteral("box")).text()},
                                     {"invert", context.input(QStringLiteral("invert")).json().toBool()},
                                     {"soft", context.input(QStringLiteral("soft")).json().toBool()},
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

void addSegmentKernels(Kernels &kernels) { kernels.add("fugue/segment", std::make_shared<SegmentKernel>()); }

} // namespace fugue::nodes
