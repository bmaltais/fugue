#include "nodes/camera_view.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>

#include <vips/vips8>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/model_library.h"
#include "engine/picture_identity.h"
#include "engine/vips.h"
#include "nodes/pixel_io.h"

namespace fugue::nodes {

namespace {

Error noPose() {
    return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("splat"),
                          QStringLiteral("The splat carries no camera to draw it from."),
                          QStringLiteral("Use the splat output of Object to 3D."));
}

// What an input is when it is not given: the photo's own view, the whole window. The one table of neutral numbers.
double neutralNumber(const QString &name) { return name == QLatin1String("w") || name == QLatin1String("h") ? 1 : neutralCamera(name); }

// A number the context holds, else its neutral value; a number that is not finite is the neutral one too.
double numberOf(const NodeContext &context, const QString &name) {
    const Value value = context.input(name);
    return value.isEmpty() ? neutralNumber(name) : value.number();
}

// The window as the inputs say it; nothing when it has no area or is not a number.
std::optional<view3d::Window> windowOf(const NodeContext &context) {
    view3d::Window window;
    window.x = numberOf(context, QStringLiteral("x"));
    window.y = numberOf(context, QStringLiteral("y"));
    window.width = numberOf(context, QStringLiteral("w"));
    window.height = numberOf(context, QStringLiteral("h"));
    if (!std::isfinite(window.x) || !std::isfinite(window.y) || !(window.width > 0 && window.width < 1e6)
        || !(window.height > 0 && window.height < 1e6))
        return std::nullopt;
    return window;
}

constexpr double kSameViewSlack = 1e-6; // a number written and read back as text is the same one

} // namespace

// The numbers of a camera value besides the camera's own (`cameraInputs()`, `neutralCamera()`): the window's, as fractions of the view.
const QStringList &windowInputs() {
    static const QStringList names{QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("w"), QStringLiteral("h")};
    return names;
}

QStringList cameraNumberNames() { return cameraInputs() + windowInputs(); }

view3d::Limits cameraLimits(const NodeContext &context) {
    return view3d::limitsFrom([&](const std::string &name) -> std::optional<std::pair<double, double>> {
        const InputSpec *spec = context.type ? context.type->input(QString::fromStdString(name)) : nullptr;
        return spec && spec->min && spec->max ? std::optional<std::pair<double, double>>(std::pair(*spec->min, *spec->max)) : std::nullopt;
    });
}

namespace {

// The camera the numbers `held` gives make (a number that is none or not finite is its neutral one), as they are written, not yet held in any limits.
view3d::Camera cameraOfNumbers(const std::function<std::optional<double>(const QString &)> &held) {
    const auto number = [&](const char *name) {
        const std::optional<double> n = held(QLatin1String(name));
        return n && std::isfinite(*n) ? *n : neutralNumber(QLatin1String(name));
    };
    view3d::Camera camera;
    camera.azimuth = number("azimuth");
    camera.elevation = number("elevation");
    camera.roll = number("roll");
    camera.distance = number("distance");
    camera.targetX = number("target_x");
    camera.targetY = number("target_y");
    camera.targetZ = number("target_z");
    camera.lens = number("lens");
    return camera;
}

} // namespace

QJsonObject viewNumbers(const std::function<std::optional<double>(const QString &)> &held, const view3d::Limits &limits) {
    const view3d::Camera camera = view3d::clamped(cameraOfNumbers(held), limits);
    QJsonObject numbers = {{"azimuth", camera.azimuth},   {"elevation", camera.elevation}, {"roll", camera.roll},          {"distance", camera.distance},
                           {"target_x", camera.targetX}, {"target_y", camera.targetY},     {"target_z", camera.targetZ}, {"lens", camera.lens}};
    for (const QString &name : windowInputs()) {
        const std::optional<double> number = held(name);
        numbers.insert(name, number && std::isfinite(*number) ? *number : neutralNumber(name));
    }
    return numbers;
}

QJsonObject viewNumbers(const NodeContext &context) {
    return viewNumbers([&](const QString &name) { return std::optional<double>(numberOf(context, name)); }, cameraLimits(context));
}

QStringList viewDifference(const QJsonObject &was, const QJsonObject &now) {
    QStringList differing;
    for (const QString &name : cameraNumberNames())
        if (std::abs(was.value(name).toDouble(neutralNumber(name)) - now.value(name).toDouble(neutralNumber(name))) > kSameViewSlack)
            differing << name;
    return differing;
}

Result<Value> writeCameraValue(const QString &workDir, const view3d::Camera &camera, const view3d::Window &window) {
    const QJsonObject meta{{"azimuth", camera.azimuth}, {"elevation", camera.elevation}, {"roll", camera.roll},          {"distance", camera.distance},
                           {"target_x", camera.targetX}, {"target_y", camera.targetY},   {"target_z", camera.targetZ}, {"lens", camera.lens},
                           {"x", window.x},              {"y", window.y},                {"w", window.width},           {"h", window.height}};
    const QByteArray bytes = QJsonDocument(meta).toJson(QJsonDocument::Compact);
    const QString path = QDir(workDir).filePath(QStringLiteral("camera.json"));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.flush())
        return makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot write %1.").arg(path));
    return Value(QJsonObject{{"data", kCameraType}, {"path", path}, {"meta", meta}});
}

Result<NodeContext> withCamera(const NodeContext &context) {
    const Value value = context.input(QStringLiteral("camera"));
    if (value.isEmpty())
        return context;
    const QJsonObject handle = value.json().toObject();
    if (handle.value(QStringLiteral("data")).toString() != kCameraType)
        return makeInputError(QStringLiteral("input_invalid"), QStringLiteral("camera"), QStringLiteral("This is not a camera."),
                              QStringLiteral("Wire the camera output of Render Splat to this input."));
    const QJsonObject meta = handle.value(QStringLiteral("meta")).toObject();
    NodeContext used = context;
    for (const QString &name : cameraNumberNames()) {
        const QJsonValue held = meta.value(name);
        used.inputs.insert(name, Value(held.isDouble() ? held.toDouble() : neutralNumber(name)));
    }
    return used;
}

QStringList unkeyedByCamera(const NodeContext &context) {
    // Keyed on the camera's value, as withCamera reads it: a link whose value is empty leaves the node's own numbers in force.
    return context.input(QStringLiteral("camera")).isEmpty() ? QStringList() : cameraNumberNames();
}

bool cameraPending(const NodeContext &context) {
    const QString camera = QStringLiteral("camera");
    return context.linkedInputs.contains(camera) && context.input(camera).isEmpty();
}

Result<SplatPhoto> splatPhoto(const NodeContext &context) {
    const QJsonObject splat = context.input(QStringLiteral("splat")).json().toObject();
    SplatPhoto made;
    made.path = splat.value(QStringLiteral("path")).toString();
    if (made.path.isEmpty())
        return makeInputError(QStringLiteral("missing_input"), QStringLiteral("splat"), QStringLiteral("No splat is given."));
    const QJsonObject poseJson = splat.value(QStringLiteral("meta")).toObject().value(QStringLiteral("pose")).toObject();
    made.pose = photoPoseFrom(poseJson);
    made.photo = made.pose.source(poseJson.value(QStringLiteral("width")).toInt(), poseJson.value(QStringLiteral("height")).toInt());
    if (!made.photo.valid())
        return noPose();
    const std::optional<view3d::Window> window = windowOf(context);
    if (!window)
        return makeInputError(QStringLiteral("value_out_of_range"), context.input(QStringLiteral("camera")).isEmpty() ? QStringLiteral("w") : QStringLiteral("camera"),
                              QStringLiteral("The window must have a width and a height above 0."));
    made.window = *window;
    const std::optional<view3d::FrameSize> frame = view3d::frameSize(made.photo.width, made.photo.height, view3d::FrameShape{});
    if (!frame)
        return noPose();
    made.frame = *frame;
    return made;
}

splats::Frame renderCancellable(const splats::Cloud &cloud, const view3d::Source &source, const view3d::Camera &camera, int width, int height,
                                const std::function<bool()> &cancelled, splats::Options options) {
    std::atomic<bool> stop{false};
    options.cancelled = &stop;
    std::future<splats::Frame> drawing = std::async(std::launch::async, [&] { return splats::render(cloud, source, camera, width, height, options); });
    while (drawing.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready)
        if (cancelled && cancelled())
            stop = true;
    return drawing.get();
}

Values photoViewInputs(const NodeContext &context, const QString &type, Errors *warnings) {
    Values inputs = context.inputs;
    const QString source = context.input(QStringLiteral("source")).text();
    if (source.isEmpty())
        return inputs;
    inputs.insert(QStringLiteral("source"), Value(QString()));
    const QString photo = photoIdentity(context);
    const QStringList camera = pictureBoundInputs(type);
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

QJsonObject photoPoseJson(const splats::PhotoPose &pose, int width, int height) {
    return {{"yaw", pose.yaw},   {"pitch", pose.pitch}, {"distance", pose.distance}, {"width", width},
            {"height", height},  {"fx", pose.fx},       {"fy", pose.fx},             {"cx", pose.cx},
            {"cy", pose.cy},     {"iou", pose.iou}};
}

splats::PhotoPose photoPoseFrom(const QJsonObject &json) {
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

Result<Values> splatViewOutputs(const splats::Frame &frame) {
    Pixels view(frame.width, frame.height, 3), mask(frame.width, frame.height, 1);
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
    return values;
}

view3d::Camera cameraOf(const NodeContext &context) {
    // Held in the node's own limits (the manifest's), the same ones the face holds the camera in (view3d::limitsFrom).
    return view3d::clamped(cameraOfNumbers([&](const QString &name) { return std::optional<double>(numberOf(context, name)); }), cameraLimits(context));
}

view3d::FrameShape shapeOf(const NodeContext &context) {
    view3d::FrameShape shape;
    if (const QString aspect = context.input(QStringLiteral("aspect")).text(); !aspect.isEmpty())
        shape.aspect = aspect.toStdString();
    shape.width = toInt(context.input(QStringLiteral("width")));
    shape.height = toInt(context.input(QStringLiteral("height")));
    return shape;
}

PictureSizes viewSizes(const NodeContext &context) {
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

Error aspectError(const NodeContext &context) {
    Error error = makeInputError(QStringLiteral("value_not_in_choices"), QStringLiteral("aspect"),
                                 QStringLiteral("The aspect must be photo, custom or two numbers such as 16:9."));
    if (const InputSpec *aspect = context.type ? context.type->input(QStringLiteral("aspect")) : nullptr; aspect && aspect->choices)
        error.valid = QJsonArray::fromStringList(*aspect->choices);
    return error;
}

QString photoIdentity(const NodeContext &context) {
    const Value image = context.input(QStringLiteral("image"));
    return image.isMedia() ? pictureIdentity(image.media().hash()) : QString();
}

Result<QString> pictureFile(const NodeContext &context, const QString &input, const QString &fileName) {
    const Value image = context.input(input);
    if (!image.isMedia())
        return makeInputError(QStringLiteral("missing_input"), input,
                              input == QLatin1String("image") ? QStringLiteral("No photo is given.") : QStringLiteral("No %1 is given.").arg(input));
    const QString path = image.media().path();
    if (!path.isEmpty() && QFileInfo(path).suffix().compare(QLatin1String("png"), Qt::CaseInsensitive) == 0)
        return path;
    const Result<Pixels> pixels = pixelsOf(image, input);
    if (!pixels)
        return pixels.errors();
    if (!initVips())
        return vipsUnavailable();
    const QString out = QDir(context.workDir).filePath(fileName);
    try {
        const vips::VImage picture = vips::VImage::new_from_memory(const_cast<float *>(pixels->data.data()), pixels->data.size() * sizeof(float),
                                                                    pixels->width, pixels->height, pixels->channels, VIPS_FORMAT_FLOAT);
        (picture * 255.0).linear(1.0, 0.5).floor().cast(VIPS_FORMAT_UCHAR).write_to_file(QFile::encodeName(out).constData());
    } catch (const vips::VError &error) {
        return vipsError(error, QStringLiteral("media_unreadable"));
    }
    return out;
}

std::optional<Error> companionMissing(const NodeContext &context, const QJsonObject &model, const QString &modelPath) {
    const QList<QJsonObject> companions = catalogCompanions(model);
    if (companions.isEmpty())
        return std::nullopt;
    std::optional<ModelLibrary> own;
    const ModelLibrary &library = context.library ? *context.library : own.emplace(ModelLibrary::current(context.registry));
    const QString type = QStringLiteral("fugue/triposplat-part"); // another graph of a model in several: anywhere in the model folders
    QStringList missing;
    double size = 0;
    for (const QJsonObject &companion : companions) {
        const QString name = companion.value(QStringLiteral("name")).toString();
        if (companion.value(QStringLiteral("resource")).toString() == type && context.hashes
                ? bool(library.resolve(companion, *context.hashes, ModelLibrary::Hashing::RememberedOnly))
                : QFileInfo::exists(QFileInfo(modelPath).dir().filePath(name))) // weights are read from beside their graph
            continue;
        missing << name;
        size += companion.value(QStringLiteral("size")).toDouble();
    }
    if (missing.isEmpty())
        return std::nullopt;
    return makeInputError(QStringLiteral("model_missing"), QStringLiteral("model"),
                          QStringLiteral("%1 also needs %2, not found here.")
                              .arg(QFileInfo(modelPath).fileName(), missing.join(QStringLiteral(", "))),
                          QStringLiteral("Click Get ready at the top of the workflow to download them (%1 GB).").arg(size / 1e9, 0, 'f', 1));
}

bool copyWhole(const QString &from, const QString &to) {
    const QString part = to + QStringLiteral(".part");
    QFile::remove(part);
    if (!QFile::copy(from, part))
        return false;
    QFile::remove(to);
    if (QFile::rename(part, to))
        return true;
    QFile::remove(part);
    return false;
}

} // namespace fugue::nodes
