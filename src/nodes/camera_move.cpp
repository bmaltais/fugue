// Camera Move (camera move, #832): see camera_move.h.

#include "nodes/camera_move.h"

#include <QJsonArray>

#include <cmath>

#include "engine/node_kernel.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

constexpr double kTie = 1e-9; // degrees: closer than this to half-way between two stops is a tie

// fal's Qwen-Image-Edit-2511 Multiple-Angles LoRA (Apache-2.0): 8 azimuths x 4 elevations x 3 distances, the terms of its
// model card (huggingface.co/fal/Qwen-Image-Edit-2511-Multiple-Angles-LoRA, read 2026-11-30), as ComfyUI's CameraAngle
// writes them. Its card lists 225, 270 and 315 for the left-hand views: here -135, -90 and -45.
CameraFamily qwenImageEdit2511() {
    CameraFamily family;
    family.id = QStringLiteral("qwen-image-edit-2511");
    family.pattern = QStringLiteral("<sks> {azimuth} {elevation} {distance}");
    family.lora = QStringLiteral("qwen-image-edit-2511-multiple-angles-lora.safetensors");
    family.strength = 0.9; // the card: 0.8 to 1.0, "start with 0.9"
    family.azimuths = {
        {0, QStringLiteral("front view"), QStringLiteral("front")},
        {45, QStringLiteral("front-right quarter view"), QStringLiteral("front-right quarter")},
        {90, QStringLiteral("right side view"), QStringLiteral("right side")},
        {135, QStringLiteral("back-right quarter view"), QStringLiteral("back-right quarter")},
        {180, QStringLiteral("back view"), QStringLiteral("back")},
        {-135, QStringLiteral("back-left quarter view"), QStringLiteral("back-left quarter")},
        {-90, QStringLiteral("left side view"), QStringLiteral("left side")},
        {-45, QStringLiteral("front-left quarter view"), QStringLiteral("front-left quarter")},
    };
    family.elevations = {
        {-30, QStringLiteral("low-angle shot"), QStringLiteral("low angle")},
        {0, QStringLiteral("eye-level shot"), QStringLiteral("eye level")},
        {30, QStringLiteral("elevated shot"), QStringLiteral("elevated")},
        {60, QStringLiteral("high-angle shot"), QStringLiteral("high angle")},
    };
    family.distances = {
        {QStringLiteral("close-up"), QStringLiteral("close-up"), QStringLiteral("close-up")},
        {QStringLiteral("medium"), QStringLiteral("medium shot"), QStringLiteral("medium")},
        {QStringLiteral("wide"), QStringLiteral("wide shot"), QStringLiteral("wide")},
    };
    return family;
}

// The stop nearest `value` by `distance`; a tie goes to the stop with the larger |degrees|.
template <typename Distance>
const CameraStop &nearest(const QList<CameraStop> &stops, double value, Distance distance) {
    const CameraStop *best = &stops.first();
    double bestGap = distance(value, best->degrees);
    for (const CameraStop &stop : stops) {
        const double gap = distance(value, stop.degrees);
        if (gap < bestGap - kTie || (std::abs(gap - bestGap) <= kTie && std::abs(stop.degrees) > std::abs(best->degrees))) {
            best = &stop;
            bestGap = gap;
        }
    }
    return *best;
}

QString degrees(double value) { return QString::number(value, 'g', 6) + QChar(0x00B0); }

class CameraMoveKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const QString familyId = context.input("family").isEmpty() ? cameraFamilies().first().id : context.input("family").text();
        const CameraFamily *family = cameraFamily(familyId);
        if (!family) {
            QStringList ids;
            for (const CameraFamily &known : cameraFamilies())
                ids << known.id;
            Error error = makeInputError(QStringLiteral("value_not_in_choices"), QStringLiteral("family"),
                                         QStringLiteral("Camera Move has no table for \"%1\"; it knows %2.").arg(familyId, ids.join(", ")));
            error.valid = QJsonArray::fromStringList(ids);
            return error;
        }
        const Value &azimuth = context.input("azimuth");
        const Value &elevation = context.input("elevation");
        const Value &distance = context.input("distance");
        const Result<CameraPose> pose = snapCamera(*family, azimuth.isEmpty() ? 0.0 : azimuth.number(),
                                                   elevation.isEmpty() ? 0.0 : elevation.number(),
                                                   distance.isEmpty() ? QStringLiteral("medium") : distance.text());
        if (!pose.ok())
            return Result<Values>(pose.errors());
        return Values{{"prompt", Value(pose->prompt)},
                      {"lora", Value(family->lora)},
                      {"strength", Value(family->strength)},
                      {"note", Value(pose->note)}};
    }
};

} // namespace

const QList<CameraFamily> &cameraFamilies() {
    static const QList<CameraFamily> families{qwenImageEdit2511()};
    return families;
}

const CameraFamily *cameraFamily(const QString &id) {
    for (const CameraFamily &family : cameraFamilies())
        if (family.id == id)
            return &family;
    return nullptr;
}

double wrapAzimuth(double degrees) {
    double a = std::fmod(degrees, 360.0);
    if (a > 180.0)
        a -= 360.0;
    else if (a <= -180.0)
        a += 360.0;
    return a;
}

Result<CameraPose> snapCamera(const CameraFamily &family, double azimuth, double elevation, const QString &distance) {
    if (!std::isfinite(azimuth))
        return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("azimuth"),
                              QStringLiteral("The azimuth must be a number of degrees."));
    if (!std::isfinite(elevation) || elevation < -90.0 || elevation > 90.0)
        return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("elevation"),
                              QStringLiteral("An elevation of %1 is outside -90 to 90 degrees.").arg(elevation));
    CameraPose pose;
    const double a = wrapAzimuth(azimuth);
    pose.azimuth = nearest(family.azimuths, a, [](double v, double s) { return std::abs(wrapAzimuth(v - s)); });
    pose.elevation = nearest(family.elevations, elevation, [](double v, double s) { return std::abs(v - s); });

    bool found = false;
    QStringList ids;
    for (const CameraDistance &d : family.distances) {
        ids << d.id;
        if (d.id == distance) {
            pose.distance = d;
            found = true;
        }
    }
    if (!found) {
        Error error = makeInputError(QStringLiteral("value_not_in_choices"), QStringLiteral("distance"),
                                     QStringLiteral("\"%1\" is not a distance; the choices are %2.").arg(distance, ids.join(", ")));
        error.valid = QJsonArray::fromStringList(ids);
        return error;
    }

    pose.prompt = family.pattern;
    pose.prompt.replace(QStringLiteral("{azimuth}"), pose.azimuth.term)
        .replace(QStringLiteral("{elevation}"), pose.elevation.term)
        .replace(QStringLiteral("{distance}"), pose.distance.term);
    pose.note = QStringList{pose.azimuth.name, pose.elevation.name, pose.distance.name}.join(QStringLiteral(", "));

    // Held back: further from the end stop than half the step to its neighbour (where another stop would have been).
    const QList<CameraStop> &stops = family.elevations;
    if (stops.size() >= 2) {
        const double low = stops.first().degrees, high = stops.last().degrees;
        const double lowHalf = (stops.at(1).degrees - low) / 2, highHalf = (high - stops.at(stops.size() - 2).degrees) / 2;
        if (elevation < low - lowHalf - kTie) {
            pose.elevationHeld = true;
            pose.note += QStringLiteral(" (elevation %1 held at %2, the lowest pose)").arg(degrees(elevation), degrees(low));
        } else if (elevation > high + highHalf + kTie) {
            pose.elevationHeld = true;
            pose.note += QStringLiteral(" (elevation %1 held at %2, the highest pose)").arg(degrees(elevation), degrees(high));
        }
    }
    return pose;
}

void addCameraMoveKernels(Kernels &kernels) { kernels.add("fugue/camera-move", std::make_shared<CameraMoveKernel>()); }

} // namespace fugue::nodes
