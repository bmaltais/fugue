// Straighten Splat (spec 14.7): a Gaussian splat (`fugue/splat`) turned upright when it leans. TripoSplat's figure of a photo
// shot from low leans back; engine/splat_straighten.h measures the lean (the opacity-weighted principal axis of the centres, in
// the y-z plane of the upright frame) and turns every Gaussian about the horizontal axis. The photo's pose pitch is lowered by
// the same angle, so the photo's own view is the one it was, and the turn is recorded in the splat's meta.

#include <QDir>
#include <QFile>
#include <QJsonObject>

#include <cmath>
#include <string>

#include "engine/node_kernel.h"
#include "engine/splat_file.h"
#include "engine/splat_pose.h"
#include "engine/splat_straighten.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

class StraightenSplatKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Value input = context.input(QStringLiteral("splat"));
        const QJsonObject splat = input.json().toObject();
        const QString path = splat.value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            return makeInputError(QStringLiteral("missing_input"), QStringLiteral("splat"), QStringLiteral("No splat is given."));
        const QJsonObject meta = splat.value(QStringLiteral("meta")).toObject();
        QJsonObject pose = meta.value(QStringLiteral("pose")).toObject();
        if (pose.isEmpty())
            return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("splat"),
                                  QStringLiteral("The splat carries no camera to straighten it by."),
                                  QStringLiteral("Use the splat output of Object to 3D."));
        const Value asked = context.input(QStringLiteral("lean"));
        if (!asked.isEmpty() && !std::isfinite(asked.number()))
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("lean"), QStringLiteral("The lean must be a number."));
        if (!asked.isEmpty() && asked.number() == 0)
            return Values{{QStringLiteral("splat"), input}}; // off

        std::string problem;
        const std::string file = QFile::encodeName(path).toStdString();
        const splats::Cloud saved = splats::read(file, &problem);
        if (!problem.empty())
            return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("splat"), QString::fromStdString(problem));

        double lean = asked.isEmpty() ? 0 : asked.number();
        if (asked.isEmpty()) {
            const double tilt = splats::tiltDegrees(saved, pose.value(QStringLiteral("yaw")).toDouble());
            if (std::abs(tilt) <= splats::kLeanThreshold)
                return Values{{QStringLiteral("splat"), input}}; // a natural posture is passed on as it is
            lean = tilt;
        }
        if (context.cancelled && context.cancelled())
            return makeError(QStringLiteral("cancelled"), QStringLiteral("Straighten Splat was cancelled."));

        const QString out = QDir(context.workDir).filePath(QStringLiteral("splat.ply"));
        if (!splats::write(QFile::encodeName(out).toStdString(), splats::leanBy(saved, pose.value(QStringLiteral("yaw")).toDouble(), lean),
                           &problem, splats::headerComments(file)))
            return makeError(QStringLiteral("node_failed"), QString::fromStdString(problem));

        // The photo seen from its own camera is the same picture: the camera's pitch gives up what the splat was turned by.
        pose.insert(QStringLiteral("pitch"), pose.value(QStringLiteral("pitch")).toDouble() - lean);
        QJsonObject straightened = meta.value(QStringLiteral("straighten")).toObject();
        straightened.insert(QStringLiteral("lean"), straightened.value(QStringLiteral("lean")).toDouble() + lean);
        QJsonObject made = meta;
        made.insert(QStringLiteral("pose"), pose);
        made.insert(QStringLiteral("straighten"), straightened);
        return Values{{QStringLiteral("splat"), Value(QJsonObject{{"data", QStringLiteral("fugue/splat")}, {"path", out}, {"meta", made}})}};
    }
};

} // namespace

void addStraightenSplatKernels(Kernels &kernels) { kernels.add("fugue/straighten-splat", std::make_shared<StraightenSplatKernel>()); }

} // namespace fugue::nodes
