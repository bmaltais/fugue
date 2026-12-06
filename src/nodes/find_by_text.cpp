// Find by Text (spec 14.1): a box around what words name. The helper's image.find (GroundingDINO tiny through ONNX Runtime,
// helper/src/dino.h) does the work wherever a helper runs it: this machine's, an ssh host's, a RunPod pod's. This is the Segment pack's
// Find by Text node as a built-in (same inputs, outputs and model downloads), so nothing is installed or trusted for it; the pack keeps
// working beside it.
//
// Same shape as Segment: requirement() names the capability, request() names the model (modelFile: a path here, a handle for a host)
// and sends the picture as a PNG, outputs() reads the files the stage wrote. The helper writes the boxes (one `x1 y1 x2 y2` line each,
// whole pixels: Segment's Box input) and the matches with their scores; the preview, the picture with each match drawn on it, is made
// here from those, so it needs no font on a host.

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <array>
#include <cmath>

#include "engine/file_hashes.h"
#include "engine/media.h"
#include "nodes/camera_view.h"
#include "nodes/draw_text.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"
#include "nodes/text_raster.h"
#include "nodes/upscale_model.h"

namespace fugue::nodes {

namespace {

const QString kCapability = QStringLiteral("image.find");

// A file the helper wrote: its path from the result's output `name`.
QString outputPath(const JobResult &result, const char *name) {
    return result.outputs.value(QLatin1String(name)).toObject().value(QStringLiteral("path")).toString();
}

// The picture with each match's box, phrase and score drawn on it, to tune Threshold by eye (the pack's `preview`).
Pixels drawMatches(Pixels canvas, const QJsonArray &matches) {
    static const std::array<std::array<float, 4>, 5> palette{{{230 / 255.f, 60 / 255.f, 60 / 255.f, 1},
                                                              {60 / 255.f, 170 / 255.f, 80 / 255.f, 1},
                                                              {60 / 255.f, 110 / 255.f, 230 / 255.f, 1},
                                                              {230 / 255.f, 170 / 255.f, 30 / 255.f, 1},
                                                              {170 / 255.f, 70 / 255.f, 200 / 255.f, 1}}};
    const int size = std::max(12, int(std::lround(std::max(canvas.width, canvas.height) / 60.0)));
    const int line = std::max(2, size / 4);
    int n = 0;
    for (const QJsonValue &value : matches) {
        const QJsonObject match = value.toObject();
        const QJsonArray box = match.value(QStringLiteral("box")).toArray();
        if (box.size() != 4)
            continue;
        const std::array<float, 4> color = palette[size_t(n++) % palette.size()];
        const int x1 = std::clamp(int(std::lround(box[0].toDouble())), 0, canvas.width - 1);
        const int y1 = std::clamp(int(std::lround(box[1].toDouble())), 0, canvas.height - 1);
        const int x2 = std::clamp(int(std::lround(box[2].toDouble())), 0, canvas.width - 1);
        const int y2 = std::clamp(int(std::lround(box[3].toDouble())), 0, canvas.height - 1);
        for (int y = y1; y <= y2; ++y)
            for (int x = x1; x <= x2; ++x) {
                const bool edge = x < x1 + line || x > x2 - line || y < y1 + line || y > y2 - line;
                if (!edge)
                    continue;
                for (int c = 0; c < 3; ++c)
                    canvas.at(x, y, c) = color[size_t(c)];
            }
        const QString label = QStringLiteral("%1 %2").arg(match.value(QStringLiteral("phrase")).toString()).arg(match.value(QStringLiteral("score")).toDouble(), 0, 'f', 2);
        const Result<Pixels> text = rasterizeText(label, QByteArray(), float(size), 0, TextAlign::Left);
        if (!text || text->width == 0)
            continue;
        DrawTextStyle style;
        style.x = x1;
        style.y = std::max(0, y1 - text->height - 2);
        style.boxColor = color;
        canvas = drawText(canvas, text.value(), style);
    }
    return canvas;
}

class FindByTextKernel : public ProviderKernel {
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
        const double most = context.input(QStringLiteral("max_results")).number();
        if (!std::isfinite(most) || most < 0 || most > 10000)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("max_results"),
                                  QStringLiteral("Most matches of %1 is outside 0 to 10000.").arg(most));
        const QString device = context.input(QStringLiteral("device")).text();
        if (!device.isEmpty() && device != QLatin1String("auto") && device != QLatin1String("cpu") && device != QLatin1String("cuda"))
            return makeInputError(QStringLiteral("value_not_accepted"), QStringLiteral("device"),
                                  QStringLiteral("Device \"%1\" is not auto, cpu or cuda.").arg(device));
        const QString query = context.input(QStringLiteral("query")).text();
        if (query.trimmed().isEmpty())
            return makeInputError(QStringLiteral("prompt_missing"), QStringLiteral("query"),
                                  QStringLiteral("Nothing to find. Say what to look for in Query, for example: red balloon"));
        const Result<QJsonValue> model = modelFile(context, selection, QStringLiteral("model"), QStringLiteral("No GroundingDINO model is picked."),
                                                   QStringLiteral("Pick one in the node (the catalog lists the downloads)."));
        if (!model)
            return model.errors();
        const Result<QString> picture = pictureFile(context);
        if (!picture)
            return picture.errors();
        // The words are split into phrases (and refused in words when nothing is left) by the helper, which has the tokenizer.
        JobRequest request;
        request.capability = kCapability;
        request.params = QJsonObject{{"context", QJsonObject{{"model_path", model.value()}}},
                                     {"query", query},
                                     {"threshold", threshold},
                                     {"max_results", int(most)},
                                     {"device", device.isEmpty() ? QStringLiteral("auto") : device}};
        request.inputs.insert(QStringLiteral("image"), QJsonObject{{"path", picture.value()}});
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &, const JobResult &result) override {
        const QString boxesPath = outputPath(result, "boxes");
        const QString matchesPath = outputPath(result, "matches");
        if (boxesPath.isEmpty() || matchesPath.isEmpty())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper finished without its boxes."));
        QFile boxesFile(boxesPath), matchesFile(matchesPath);
        if (!boxesFile.open(QIODevice::ReadOnly) || !matchesFile.open(QIODevice::ReadOnly))
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper's boxes could not be read."));
        const QString boxes = QString::fromUtf8(boxesFile.readAll());
        const QJsonDocument matches = QJsonDocument::fromJson(matchesFile.readAll());
        if (!matches.isArray())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The helper's matches could not be read."));
        Result<Pixels> picture = pixelsOf(context.input(QStringLiteral("image")), QStringLiteral("image"));
        if (!picture)
            return picture.errors();
        Pixels canvas = std::move(picture.value());
        if (canvas.channels == 4) { // the preview is opaque, as the pack's (a picture converted to RGB)
            Pixels rgb(canvas.width, canvas.height, 3);
            for (int y = 0; y < canvas.height; ++y)
                for (int x = 0; x < canvas.width; ++x)
                    for (int c = 0; c < 3; ++c)
                        rgb.at(x, y, c) = canvas.at(x, y, c) * canvas.at(x, y, 3) + (1.0f - canvas.at(x, y, 3));
            canvas = std::move(rgb);
        }
        Result<Values> preview = namedOutput(drawMatches(std::move(canvas), matches.array()), "preview");
        if (!preview)
            return preview.errors();
        Values out = std::move(preview.value());
        out.insert(QStringLiteral("boxes"), Value(boxes));
        return out;
    }
};

} // namespace

void addFindByTextKernels(Kernels &kernels) { kernels.add("fugue/find-by-text", std::make_shared<FindByTextKernel>()); }

} // namespace fugue::nodes
