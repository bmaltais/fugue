// 3D View (spec 14.6): a photo seen from another camera. The helper's image.reconstruct (VGGT through ONNX Runtime,
// spec 8.1) makes the photo a point cloud with its camera; the node draws the cloud from the camera its numbers say,
// on the processor with engine/view_render.h, the same drawing the viewport on its face does on the GPU, and puts out
// the view, its blank areas as a mask, and the cloud (`fugue/points`, the file the viewport reads).
//
// The cloud of a photo is kept by the photo's and the model's hashes (under cacheDir()/points), so a new camera, which
// is a new cache key for the node, draws again with no job: request() then asks for nothing (an empty capability) and
// outputs() follows at once.

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <cmath>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/model_library.h"
#include "engine/paths.h"
#include "engine/points_file.h"
#include "engine/view_render.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/upscale_model.h"

namespace fugue::nodes {

namespace {

const QString kCapability = QStringLiteral("image.reconstruct");
// What the clouds kept are made by: a change to the helper's cloud changes it, and the old ones are not used.
const QString kCloudVersion = QStringLiteral("vggt-points-1");
constexpr int kKeptClouds = 32;
// The render's size is view3d::frameSize's; the mask's growth and the smooth fill's reach in
// pixels of an 832 x 480 view, scaled with the view's size (the numbers of the 3D View pack this node replaces).
constexpr double kReferencePixels = 832.0 * 480.0;
constexpr double kCrack = 5; // a blank area narrower than this is a crack, filled from around it, not a blank to fill
constexpr double kGrow = 4;
constexpr double kSigma = 32;

QString cloudsDir() { return cacheDir() + QStringLiteral("/points"); }

// The kept cloud of this photo and model, or empty when either has no content hash (nothing is kept then).
QString keptCloud(const NodeContext &context) {
    const Value image = context.input(QStringLiteral("image"));
    const QString imageHash = image.isMedia() ? image.media().hash() : QString();
    const QString modelHash = context.input(QStringLiteral("model")).json().toObject().value(QStringLiteral("hash")).toString();
    if (imageHash.isEmpty() || modelHash.isEmpty())
        return {};
    const QByteArray key = QCryptographicHash::hash((kCloudVersion + QLatin1Char('\n') + imageHash + QLatin1Char('\n') + modelHash).toUtf8(),
                                                    QCryptographicHash::Sha256)
                               .toHex();
    return cloudsDir() + QLatin1Char('/') + QString::fromLatin1(key) + QStringLiteral(".ply");
}

// The cloud just made kept for the next camera; the oldest beyond kKeptClouds go (a cloud is a few MB).
void keep(const QString &cloud, const QString &kept) {
    if (kept.isEmpty() || !QDir().mkpath(cloudsDir()) || !copyWhole(cloud, kept))
        return;
    const QFileInfoList all = QDir(cloudsDir()).entryInfoList({QStringLiteral("*.ply")}, QDir::Files, QDir::Time);
    for (qsizetype i = kKeptClouds; i < all.size(); ++i)
        QFile::remove(all.at(i).filePath());
}

class View3dKernel : public ProviderKernel {
public:
    Values effectiveInputs(const NodeContext &context, Errors *warnings) const override {
        return photoViewInputs(context, QStringLiteral("fugue/view-3d"), warnings);
    }

    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = kCapability;
        return requirement;
    }

    PictureSizes outputSizes(const NodeContext &context) const override { return viewSizes(context); }

    // The model's weights beside it, when the model picked is a known file here (nothing is hashed).
    Errors check(const NodeContext &context) const override {
        if (!context.hashes || !context.inputs.contains(QStringLiteral("model")))
            return {};
        std::optional<ModelLibrary> own;
        const ModelLibrary &library = context.library ? *context.library : own.emplace(ModelLibrary::current(context.registry));
        const QJsonObject model = context.input(QStringLiteral("model")).json().toObject();
        const Result<QString> found = library.resolve(model, *context.hashes, ModelLibrary::Hashing::RememberedOnly);
        if (!found)
            return {};
        const std::optional<Error> missing = companionMissing(context, model, found.value());
        return missing ? Errors{*missing} : Errors{};
    }

    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        const QString points = QDir(context.workDir).filePath(QStringLiteral("points.ply"));
        // The photo's cloud is kept: no job, outputs() draws the new camera.
        const QString kept = keptCloud(context);
        if (!kept.isEmpty() && QFileInfo::exists(kept)) {
            std::string problem;
            points::readHeader(QFile::encodeName(kept).toStdString(), &problem);
            if (problem.empty() && copyWhole(kept, points)) {
                if (QFile file(kept); file.open(QIODevice::ReadWrite)) // used now: kept longest
                    file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
                return JobRequest{};
            }
            QFile::remove(kept);
        }
        const QJsonObject handle = context.input(QStringLiteral("model")).json().toObject();
        const Result<QJsonValue> model = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No VGGT model is picked."),
                                                   QStringLiteral("Pick VGGT 1B in the node (the catalog has it)."));
        if (!model)
            return model.errors();
        if (selection.sharesFilesystem) // a paired host's helper says what it lacks itself
            if (const std::optional<Error> missing = companionMissing(context, handle, model.value().toString()))
                return *missing;
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", QJsonObject{{"model_path", model.value()}}}};
        request.inputs.insert(QStringLiteral("image"), QJsonObject{{"path", picture.value()}});
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &, const JobResult &result) override {
        QString points = QDir(context.workDir).filePath(QStringLiteral("points.ply")); // a kept cloud is copied here
        if (const QJsonValue made = result.outputs.value(QStringLiteral("points")); !made.isUndefined()) {
            const QString path = made.toObject().value(QStringLiteral("path")).toString();
            if (path.isEmpty())
                return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without a point cloud."));
            if (QFileInfo(path) != QFileInfo(points) && !copyWhole(path, points))
                return makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot copy the point cloud to %1.").arg(points));
            keep(points, keptCloud(context));
        }
        std::string problem;
        points::Cloud cloud = points::read(QFile::encodeName(points).toStdString(), &problem);
        if (!problem.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(problem));

        const view3d::FrameShape shape = shapeOf(context);
        const std::optional<view3d::FrameSize> frameSize = view3d::frameSize(cloud.source.width, cloud.source.height, shape);
        if (!frameSize)
            return aspectError(context);
        const int width = frameSize->width, height = frameSize->height;
        cloud.source = view3d::framed(cloud.source, shape);
        const double size = std::sqrt(double(width) * height / kReferencePixels);
        view3d::Frame frame = view3d::render(cloud, cameraOf(context), width, height);
        view3d::fillCracks(frame, std::max(1, int(std::lround(kCrack * size / 2))));
        const std::vector<std::uint8_t> blank = frame.blank;
        if (context.input(QStringLiteral("blank_areas")).text() == QLatin1String("smooth"))
            view3d::smoothBlanks(frame, kSigma * size);
        const std::vector<std::uint8_t> mask = view3d::grown(blank, width, height, int(std::lround(kGrow * size)));

        Pixels view(width, height, 3), hidden(width, height, 1);
        std::copy(frame.rgb.begin(), frame.rgb.end(), view.data.begin());
        std::transform(mask.begin(), mask.end(), hidden.data.begin(), [](std::uint8_t m) { return m ? 1.0f : 0.0f; });
        Result<Values> viewOut = namedOutput(std::move(view), "view");
        if (!viewOut)
            return viewOut;
        Result<Values> maskOut = namedOutput(std::move(hidden), "mask");
        if (!maskOut)
            return maskOut;
        Values values = viewOut.value();
        values.insert(QStringLiteral("mask"), maskOut->value(QStringLiteral("mask")));
        values.insert(QStringLiteral("points"), Value(QJsonObject{{"data", QStringLiteral("fugue/points")}, {"path", points}, {"meta", QJsonObject{{"photo", photoIdentity(context)}}}}));
        return values;
    }
};

} // namespace

void addView3dKernels(Kernels &kernels) { kernels.add("fugue/view-3d", std::make_shared<View3dKernel>()); }

} // namespace fugue::nodes
