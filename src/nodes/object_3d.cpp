// Object to 3D (spec 14.7): one cut-out of an object made a 3D Gaussian splat, seen from another camera. The helper's
// image.object3d (TripoSplat through ONNX Runtime on CUDA, spec 8.1) makes the splat with the camera the model
// predicted; this kernel lays that camera over the photo (engine/splat_pose.h), draws the splat from the camera the
// node's numbers say with engine/splat_render.h, as the viewport on its face does on the GPU, and puts out the view,
// the object's mask and the splat (`fugue/splat`).
//
// The splat of a photo and its fitted pose are kept by what made them (under cacheDir()/splats), so a new camera, which
// is a new cache key for the node, draws again with no job and no search: request() then asks for nothing.

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <cmath>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/model_library.h"
#include "engine/paths.h"
#include "engine/splat_pose.h"
#include "engine/splat_render.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/upscale_model.h"

namespace fugue::nodes {

namespace {

const QString kCapability = QStringLiteral("image.object3d");
// What the splats kept are made by: a change to the helper's splat or to the pose search changes it.
const QString kSplatVersion = QStringLiteral("triposplat-1");
constexpr int kKeptSplats = 16; // 18 MB each at 262,144 Gaussians

// The catalog's other graphs of the model, by the job's context key (the flow graph is the node's `model`).
struct Part {
    const char *key;
    const char *file;
};
constexpr Part kParts[] = {{"dinov3_path", "triposplat_dinov3.onnx"},
                           {"vae_path", "triposplat_vae.onnx"},
                           {"octree_path", "triposplat_octree.onnx"},
                           {"gs_path", "triposplat_gs.onnx"}};

QString splatsDir() { return cacheDir() + QStringLiteral("/splats"); }

// Where this photo's splat is kept, without its suffix, or empty when the photo or the model has no content hash.
QString keptSplat(const NodeContext &context) {
    const Value image = context.input(QStringLiteral("image"));
    const QString imageHash = image.isMedia() ? image.media().hash() : QString();
    const QString modelHash = context.input(QStringLiteral("model")).json().toObject().value(QStringLiteral("hash")).toString();
    if (imageHash.isEmpty() || modelHash.isEmpty())
        return {};
    QStringList made{kSplatVersion, imageHash, modelHash, QString::number(context.input(QStringLiteral("seed")).number(), 'f', 0),
                     QString::number(toInt(context.input(QStringLiteral("steps")))),
                     QString::number(toInt(context.input(QStringLiteral("gaussians"))))};
    // The model is more than its flow graph: another encoder or decoder makes another splat.
    for (const QJsonObject &companion : catalogCompanions(context.input(QStringLiteral("model")).json().toObject()))
        made << companion.value(QStringLiteral("hash")).toString();
    const QByteArray key = QCryptographicHash::hash(made.join(QLatin1Char('\n')).toUtf8(), QCryptographicHash::Sha256).toHex();
    return splatsDir() + QLatin1Char('/') + QString::fromLatin1(key);
}

// The splat just made kept for the next camera; the oldest beyond kKeptSplats go. Its pose is kept beside it only once
// found (keepPose): a splat without one is searched again, with no job.
void keepSplat(const QString &splat, const QString &kept) {
    if (kept.isEmpty() || !QDir().mkpath(splatsDir()))
        return;
    QFile::remove(kept + QStringLiteral(".json"));
    if (!copyWhole(splat, kept + QStringLiteral(".ply")))
        return;
    const QFileInfoList all = QDir(splatsDir()).entryInfoList({QStringLiteral("*.ply")}, QDir::Files, QDir::Time);
    for (qsizetype i = kKeptSplats; i < all.size(); ++i) {
        QFile::remove(all.at(i).filePath());
        QFile::remove(all.at(i).path() + QLatin1Char('/') + all.at(i).completeBaseName() + QStringLiteral(".json"));
    }
}

void keepPose(const QJsonObject &pose, const QString &kept) {
    QFile file(kept + QStringLiteral(".json"));
    if (!kept.isEmpty() && QFileInfo::exists(kept + QStringLiteral(".ply")) && file.open(QIODevice::WriteOnly))
        file.write(QJsonDocument(pose).toJson(QJsonDocument::Compact));
}

QJsonObject keptPose(const QString &kept) {
    QFile file(kept + QStringLiteral(".json"));
    if (kept.isEmpty() || !file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

// The camera in the splat file's header (spec 14.7), or nothing in a file that has none.
std::optional<splats::PredictedCamera> predictedCamera(const QString &path) {
    const QByteArray head = "fugue splat ";
    for (const std::string &line : splats::headerComments(QFile::encodeName(path).toStdString())) {
        const QByteArray text = QByteArray::fromStdString(line);
        if (!text.startsWith(head))
            continue;
        const QJsonObject all = QJsonDocument::fromJson(text.mid(head.size())).object();
        const QJsonObject camera = all.value(QStringLiteral("camera")).toObject();
        const QJsonArray crop = all.value(QStringLiteral("crop")).toArray();
        splats::PredictedCamera out;
        out.yaw = camera.value(QStringLiteral("yaw")).toDouble();
        out.pitch = camera.value(QStringLiteral("pitch")).toDouble();
        out.distance = camera.value(QStringLiteral("distance")).toDouble();
        out.fov = camera.value(QStringLiteral("fov")).toDouble();
        if (!(out.distance > 0) || !(out.fov > 0 && out.fov < 180) || crop.size() != 4)
            return std::nullopt;
        for (int i = 0; i < 4; ++i)
            out.crop[std::size_t(i)] = crop.at(i).toDouble();
        return out;
    }
    return std::nullopt;
}

// The fitted pose as the output's meta and the viewport take it (canvas/splat_data.h's SplatSpec).
QJsonObject poseJson(const splats::PhotoPose &pose, int width, int height) {
    return {{"yaw", pose.yaw},   {"pitch", pose.pitch}, {"distance", pose.distance}, {"width", width},
            {"height", height},  {"fx", pose.fx},       {"fy", pose.fx},             {"cx", pose.cx},
            {"cy", pose.cy},     {"iou", pose.iou}};
}

splats::PhotoPose poseFrom(const QJsonObject &json) {
    splats::PhotoPose pose;
    pose.yaw = json.value(QStringLiteral("yaw")).toDouble();
    pose.pitch = json.value(QStringLiteral("pitch")).toDouble();
    pose.distance = json.value(QStringLiteral("distance")).toDouble();
    pose.fx = json.value(QStringLiteral("fx")).toDouble();
    pose.cx = json.value(QStringLiteral("cx")).toDouble();
    pose.cy = json.value(QStringLiteral("cy")).toDouble();
    pose.iou = json.value(QStringLiteral("iou")).toDouble();
    return pose;
}

Error noCutOut() {
    return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("image"),
                          QStringLiteral("The picture has no transparency: Object to 3D takes a cut-out of one object."),
                          QStringLiteral("Put Remove Background (or a mask that is joined as alpha) before Photo."));
}

// The photo as the pose search takes it.
splats::Matte matteOf(const Pixels &pixels) {
    splats::Matte matte;
    matte.width = pixels.width;
    matte.height = pixels.height;
    const std::size_t n = std::size_t(pixels.width) * pixels.height;
    matte.rgb.resize(n * 3);
    matte.alpha.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t c = 0; c < 3; ++c)
            matte.rgb[i * 3 + c] = pixels.data[i * 4 + c];
        matte.alpha[i] = pixels.data[i * 4 + 3];
    }
    return matte;
}

// The model's `parts` beside the node's flow graph: each a path on this machine, or for a paired host the handle it
// resolves in its own folders.
Result<QJsonObject> modelContext(const NodeContext &context, const Selection &selection) {
    const Result<QJsonValue> flow = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No TripoSplat model is picked."),
                                              QStringLiteral("Pick TripoSplat in the node (the catalog has it)."));
    if (!flow)
        return flow.errors();
    const QJsonObject handle = context.input(QStringLiteral("model")).json().toObject();
    const QList<QJsonObject> companions = catalogCompanions(handle);
    if (companions.isEmpty())
        return makeInputError(QStringLiteral("model_unsupported"), QStringLiteral("model"),
                              QStringLiteral("The picked file is not the catalog's TripoSplat model, whose other files are known."),
                              QStringLiteral("Pick TripoSplat (ONNX) from the catalog in the node."));
    if (selection.sharesFilesystem) // a paired host's helper says what it lacks itself
        if (const std::optional<Error> missing = companionMissing(context, handle, flow.value().toString()))
            return *missing;
    const ModelLibrary library = ModelLibrary::current(context.registry);
    QJsonObject out{{"flow_path", flow.value()}};
    for (const Part &part : kParts) {
        const auto found = std::find_if(companions.cbegin(), companions.cend(), [&](const QJsonObject &companion) {
            return companion.value(QStringLiteral("name")).toString() == QLatin1String(part.file);
        });
        if (found == companions.cend())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The catalog names no %1 for this model.").arg(QLatin1String(part.file)));
        if (!selection.sharesFilesystem) {
            out.insert(QLatin1String(part.key),
                       QJsonObject{{"name", QLatin1String(part.file)},
                                   {"sha256", found->value(QStringLiteral("hash")).toString()},
                                   {"size", found->value(QStringLiteral("size")).toDouble()}});
            continue;
        }
        const Result<QString> path = library.resolve(*found, *context.hashes);
        if (!path)
            return path.error();
        out.insert(QLatin1String(part.key), path.value());
    }
    return out;
}

class Object3dKernel : public ProviderKernel {
public:
    Values effectiveInputs(const NodeContext &context, Errors *warnings) const override {
        // The camera is drawn as the numbers say, whatever the photo's content: the window resets them in the edit that brings
        // another photo (spec 14.7), so a setting changed upstream does not take them away. `source` is out of the key.
        Q_UNUSED(warnings)
        Values inputs = context.inputs;
        if (inputs.contains(QStringLiteral("source")))
            inputs.insert(QStringLiteral("source"), Value(QString()));
        return inputs;
    }

    // The frame the camera orbits in is part of the result: views drawn turning about the object's vertical are not reused.
    QString keyExtraFor(const NodeContext &) const override { return QStringLiteral("orbit:photo"); }

    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = kCapability;
        return requirement;
    }

    PictureSizes outputSizes(const NodeContext &context) const override { return viewSizes(context); }

    // The model's other files, when the model picked is a known file here (nothing is hashed).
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
        const QString splat = QDir(context.workDir).filePath(QStringLiteral("splat.ply"));
        // The photo's splat is kept: no job, outputs() draws the new camera.
        const QString kept = keptSplat(context);
        if (!kept.isEmpty() && QFileInfo::exists(kept + QStringLiteral(".ply"))) {
            const QString ply = kept + QStringLiteral(".ply");
            if (predictedCamera(ply) && copyWhole(ply, splat)) {
                if (QFile file(ply); file.open(QIODevice::ReadWrite)) // used now: kept longest
                    file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
                return JobRequest{};
            }
            QFile::remove(ply);
        }
        const Value image = context.input(QStringLiteral("image"));
        const Result<Pixels> pixels = pixelsOf(image, QStringLiteral("image"));
        if (!pixels)
            return pixels.errors();
        if (pixels->channels != 4) // said here, before the files are hashed and the models load
            return noCutOut();
        const Result<QJsonObject> models = modelContext(context, selection);
        if (!models)
            return models.errors();
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", models.value()},
                                     {"seed", context.input(QStringLiteral("seed")).number()},
                                     {"steps", toInt(context.input(QStringLiteral("steps")))},
                                     {"gaussians", toInt(context.input(QStringLiteral("gaussians")))}};
        request.inputs.insert(QStringLiteral("image"), QJsonObject{{"path", picture.value()}});
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &, const JobResult &result) override {
        const QString splat = QDir(context.workDir).filePath(QStringLiteral("splat.ply")); // a kept splat is copied here
        const QString kept = keptSplat(context);
        const QJsonValue made = result.outputs.value(QStringLiteral("splat"));
        if (!made.isUndefined()) {
            const QString path = made.toObject().value(QStringLiteral("path")).toString();
            if (path.isEmpty())
                return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without a splat."));
            if (QFileInfo(path) != QFileInfo(splat) && !copyWhole(path, splat))
                return makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot copy the splat to %1.").arg(splat));
        }
        std::string problem;
        const splats::Cloud saved = splats::read(QFile::encodeName(splat).toStdString(), &problem);
        if (!problem.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(problem));
        const Result<Pixels> photo = pixelsOf(context.input(QStringLiteral("image")), QStringLiteral("image"));
        if (!photo)
            return photo.errors();

        if (!made.isUndefined())
            keepSplat(splat, kept); // before the search: a cancel during it does not lose the job
        Errors warnings;
        // A new splat's pose is searched; a kept one's was, unless that search found nothing.
        QJsonObject pose = made.isUndefined() ? keptPose(kept) : QJsonObject();
        if (pose.isEmpty()) {
            const std::optional<splats::PredictedCamera> predicted = predictedCamera(splat);
            if (!predicted)
                return makeError(QStringLiteral("node_failed"), QStringLiteral("The splat names no camera."),
                                 QStringLiteral("Update the helper."));
            if (photo->channels != 4)
                return noCutOut();
            const splats::PhotoPose found = splats::fitPhotoPose(saved, *predicted, matteOf(photo.value()), context.cancelled);
            if (context.cancelled && context.cancelled())
                return makeError(QStringLiteral("cancelled"), QStringLiteral("Object to 3D was cancelled."));
            pose = poseJson(found, photo->width, photo->height);
            if (found.iou > 0)
                keepPose(pose, kept);
            else
                warnings.append(makeError(QStringLiteral("pose_not_found"),
                                          QStringLiteral("The 3D object could not be laid over the photo, so its first view may not match it."),
                                          QStringLiteral("Cut the object out more cleanly, or try another seed.")));
        }
        const splats::PhotoPose fitted = poseFrom(pose);

        const view3d::FrameShape shape = shapeOf(context);
        view3d::Source source = fitted.source(photo->width, photo->height);
        const std::optional<view3d::FrameSize> size = view3d::frameSize(source.width, source.height, shape);
        if (!size)
            return aspectError(context);
        source = view3d::framed(source, shape);
        const int width = size->width, height = size->height;
        // "photo" scales a large photo down; framed() leaves it as it is, and render() scales the pinhole to the size.
        const splats::Frame frame = splats::render(splats::upright(saved, fitted.yaw, fitted.pitch, fitted.distance), source, cameraOf(context), width, height);
        if (!frame.error.empty())
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(frame.error));

        Pixels view(width, height, 3), mask(width, height, 1);
        std::copy(frame.rgb.begin(), frame.rgb.end(), view.data.begin());
        std::copy(frame.alpha.begin(), frame.alpha.end(), mask.data.begin());
        Result<Values> viewOut = namedOutput(std::move(view), "view");
        if (!viewOut)
            return viewOut;
        Result<Values> maskOut = namedOutput(std::move(mask), "mask");
        if (!maskOut)
            return maskOut;
        Values values = viewOut.value();
        values.insert(QStringLiteral("mask"), maskOut->value(QStringLiteral("mask")));
        values.insert(QStringLiteral("splat"),
                      Value(QJsonObject{{"data", QStringLiteral("fugue/splat")},
                                        {"path", splat},
                                        {"meta", QJsonObject{{"photo", photoIdentity(context)}, {"pose", pose}}}}));
        return Result<Values>(values, warnings);
    }
};

} // namespace

void addObject3dKernels(Kernels &kernels) { kernels.add("fugue/object-3d", std::make_shared<Object3dKernel>()); }

} // namespace fugue::nodes
