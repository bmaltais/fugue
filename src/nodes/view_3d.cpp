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
#include <QJsonArray>

#include <vips/vips8>

#include <algorithm>
#include <cmath>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/model_library.h"
#include "engine/paths.h"
#include "engine/picture_identity.h"
#include "engine/points_file.h"
#include "engine/view_render.h"
#include "engine/vips.h"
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

// `from` copied to `to` whole or not at all (a .part file renamed over it).
bool copyWhole(const QString &from, const QString &to) {
    const QString part = to + QStringLiteral(".part");
    QFile::remove(part);
    if (!QFile::copy(from, part))
        return false;
    QFile::remove(to);
    return QFile::rename(part, to);
}

// The cloud just made kept for the next camera; the oldest beyond kKeptClouds go (a cloud is a few MB).
void keep(const QString &cloud, const QString &kept) {
    if (kept.isEmpty() || !QDir().mkpath(cloudsDir()) || !copyWhole(cloud, kept))
        return;
    const QFileInfoList all = QDir(cloudsDir()).entryInfoList({QStringLiteral("*.ply")}, QDir::Files, QDir::Time);
    for (qsizetype i = kKeptClouds; i < all.size(); ++i)
        QFile::remove(all.at(i).filePath());
}

// The photo as a file the helper reads (stb_image): a PNG as it is, anything else written as an 8-bit PNG.
Result<QString> pictureFile(const NodeContext &context) {
    const Value image = context.input(QStringLiteral("image"));
    if (!image.isMedia())
        return makeInputError(QStringLiteral("missing_input"), QStringLiteral("image"), QStringLiteral("No photo is given."));
    const QString path = image.media().path();
    if (!path.isEmpty() && QFileInfo(path).suffix().compare(QLatin1String("png"), Qt::CaseInsensitive) == 0)
        return path;
    const Result<Pixels> pixels = pixelsOf(image, QStringLiteral("image"));
    if (!pixels)
        return pixels.errors();
    if (!initVips())
        return vipsUnavailable();
    const QString out = QDir(context.workDir).filePath(QStringLiteral("photo.png"));
    try {
        const vips::VImage picture = vips::VImage::new_from_memory(const_cast<float *>(pixels->data.data()), pixels->data.size() * sizeof(float),
                                                                    pixels->width, pixels->height, pixels->channels, VIPS_FORMAT_FLOAT);
        (picture * 255.0).linear(1.0, 0.5).floor().cast(VIPS_FORMAT_UCHAR).write_to_file(QFile::encodeName(out).constData());
    } catch (const vips::VError &error) {
        return vipsError(error, QStringLiteral("media_unreadable"));
    }
    return out;
}

// The weights a catalog model reads from beside it (its companion), when they are not there: model_missing on `model`.
std::optional<Error> companionMissing(const QJsonObject &model, const QString &modelPath) {
    const QJsonObject companion = catalogCompanion(model);
    const QString name = companion.value(QStringLiteral("name")).toString();
    if (name.isEmpty() || QFileInfo::exists(QFileInfo(modelPath).dir().filePath(name)))
        return std::nullopt;
    return makeInputError(QStringLiteral("model_missing"), QStringLiteral("model"),
                          QStringLiteral("%1 reads its weights from %2 beside it, and they are not in %3.")
                              .arg(QFileInfo(modelPath).fileName(), name, QFileInfo(modelPath).absolutePath()),
                          QStringLiteral("Click Get ready at the top of the workflow to download them (%1 GB).")
                              .arg(companion.value(QStringLiteral("size")).toDouble() / 1e9, 0, 'f', 1));
}

view3d::Camera cameraOf(const NodeContext &context) {
    const auto number = [&](const char *name, double neutral) {
        const Value value = context.input(QLatin1String(name));
        const double n = value.isEmpty() ? neutral : value.number();
        return std::isfinite(n) ? n : neutral;
    };
    view3d::Camera camera;
    camera.azimuth = number("azimuth", 0);
    camera.elevation = number("elevation", 0);
    camera.roll = number("roll", 0);
    camera.distance = number("distance", 1);
    camera.targetX = number("target_x", 0);
    camera.targetY = number("target_y", 0);
    camera.targetZ = number("target_z", 0);
    camera.lens = number("lens", 1);
    // A wired number can be anything: held inside the widest limits the maths takes (the manifest's are narrower).
    return view3d::clamped(camera, view3d::Limits{});
}

QString photoIdentity(const NodeContext &context) {
    const Value image = context.input(QStringLiteral("image"));
    return image.isMedia() ? pictureIdentity(image.media().hash()) : QString();
}

// The shape the node's `aspect`, `width` and `height` ask for.
view3d::FrameShape shapeOf(const NodeContext &context) {
    view3d::FrameShape shape;
    if (const QString aspect = context.input(QStringLiteral("aspect")).text(); !aspect.isEmpty())
        shape.aspect = aspect.toStdString();
    shape.width = toInt(context.input(QStringLiteral("width")));
    shape.height = toInt(context.input(QStringLiteral("height")));
    return shape;
}

class View3dKernel : public ProviderKernel {
public:
    // A camera set for another photo (`source`) does not apply: the photo is seen from its own view (spec 14.6; the canvas resets
    // the numbers to match). Nothing changes with a camera number linked, with no `source`, or with a photo of no identity.
    // `source` itself never decides the picture, so it is left out of the key.
    Values effectiveInputs(const NodeContext &context, Errors *warnings) const override {
        Values inputs = context.inputs;
        const QString source = context.input(QStringLiteral("source")).text();
        if (source.isEmpty())
            return inputs;
        inputs.insert(QStringLiteral("source"), Value(QString()));
        const QString photo = photoIdentity(context);
        const QStringList camera = pictureBoundInputs(QStringLiteral("fugue/view-3d"));
        const bool linked = std::any_of(camera.cbegin(), camera.cend(), [&](const QString &name) { return context.linkedInputs.contains(name); });
        if (photo.isEmpty() || photo == source || linked)
            return inputs;
        bool changed = false;
        for (const QString &name : camera) {
            changed = changed || context.input(name).number() != neutralCamera(name);
            inputs.insert(name, Value(neutralCamera(name)));
        }
        if (changed && warnings)
            warnings->append(makeError(QStringLiteral("camera_of_another_photo"),
                                       QStringLiteral("The camera was set for another photo; this photo's own view was drawn."),
                                       QStringLiteral("Move the camera again for this photo.")));
        return inputs;
    }

    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = kCapability;
        return requirement;
    }

    // Both pictures have the frame's size, which the photo's size and the shape decide.
    PictureSizes outputSizes(const NodeContext &context) const override {
        const auto photo = context.inputSizes.constFind(QStringLiteral("image"));
        if (photo == context.inputSizes.constEnd() || context.input(QStringLiteral("aspect")).isEmpty())
            return {};
        const view3d::FrameShape shape = shapeOf(context);
        if (shape.aspect == "custom" && (context.input(QStringLiteral("width")).isEmpty() || context.input(QStringLiteral("height")).isEmpty()))
            return {};
        const std::optional<view3d::FrameSize> size = view3d::frameSize(photo->width(), photo->height(), shape);
        if (!size)
            return {};
        const QSize made(size->width, size->height);
        return {{QStringLiteral("view"), made}, {QStringLiteral("mask"), made}};
    }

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
        const std::optional<Error> missing = companionMissing(model, found.value());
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
            if (const std::optional<Error> missing = companionMissing(handle, model.value().toString()))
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
        if (!frameSize) {
            Error error = makeInputError(QStringLiteral("value_not_in_choices"), QStringLiteral("aspect"),
                                         QStringLiteral("The aspect must be photo, custom or two numbers such as 16:9."));
            if (const InputSpec *aspect = context.type ? context.type->input(QStringLiteral("aspect")) : nullptr; aspect && aspect->choices)
                error.valid = QJsonArray::fromStringList(*aspect->choices);
            return error;
        }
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
