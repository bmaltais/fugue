#pragma once

// The window's run objects for the canvas actions' tests (test_canvas_actions, test_canvas_actions_window): RunService
// with a FakeProvider on the run thread (image.generate), CanvasRuns and CanvasActions, every folder in the test's own,
// and two actions of the test's own beside the bundled ones: Test fill (Canvas Region, Generate Image, Canvas Write: a
// fill the fake serves) and Broken (its block names a node the graph lacks).

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QtTest>

#include <memory>

#include "../test_paths.h"
#include "canvas_app.h"
#include "canvas/canvas_actions.h"
#include "engine/fake_provider.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

namespace actions_test {

using namespace canvas_test;
using namespace fugue;
using namespace fugue::mask;


// A fill the fake provider can serve: Canvas Region, Generate Image from the region (image.generate), Canvas Write.
inline const QByteArray kTestFill = R"({
  "fugue": 1,
  "action": {"format": 1, "name": "Test fill", "glyph": "sparkles", "selection": "required", "region": "region",
             "inputs": [{"role": "prompt", "targets": ["gen.prompt"]}, {"role": "seed", "targets": ["gen.seed"]}]},
  "graph": {"nodes": {
    "region": {"type": "fugue/canvas-region", "version": "1.2.0",
               "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 16, "height": 16, "padding": 8, "scale": 1,
                          "max_megapixels": 1, "feather": 0, "multiple": 16}},
    "gen": {"type": "fugue/generate-image", "version": "1.1.0",
            "inputs": {"prompt": "old", "image": {"from": "region.image"}, "strength": 1, "seed": 0}},
    "write": {"type": "fugue/canvas-write", "version": "1.3.0",
              "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "gen.image"}, "stitch": {"from": "region.stitch"},
                         "blend": 0, "name": "Fill"}}
  }}
})";

// Test fill with Advanced inputs (slice 4): a Strength slider (default 0.9), a Style choice that stands for a Guidance
// number (Light 2, Default 5, Restyle 9), and a plain Steps input.
inline const QByteArray kTestAdvanced = QByteArray(kTestFill)
    .replace("Test fill", "Test advanced")
    .replace(R"({"role": "seed", "targets": ["gen.seed"]}])",
             R"({"role": "seed", "targets": ["gen.seed"]},
                {"role": "strength", "targets": ["gen.strength"], "default": 0.9, "min": 0.1, "max": 1, "section": "Advanced"},
                {"name": "style", "label": "Style", "targets": ["gen.guidance"], "choices": ["Light", "Default", "Restyle"],
                 "choice_values": [2, 5, 9], "default": "Default", "section": "Advanced"},
                {"name": "steps", "label": "Steps", "targets": ["gen.steps"], "section": "Advanced"}])");

// An action on the current layer (slice 6; a stand-in for Remove background with no pack): a layer role, an optional selection,
// the red channel of the layer as the mask, Canvas Write onto that layer.
inline const QByteArray kCutAction = R"({
  "fugue": 1,
  "action": {"format": 1, "name": "Cut", "glyph": "layers", "selection": "optional", "region": "region",
             "inputs": [{"role": "layer", "targets": ["region.layer", "write.onto"]}]},
  "graph": {"nodes": {
    "region": {"type": "fugue/canvas-region", "version": "1.4.0",
               "inputs": {"canvas": "", "revision": "head", "layer": "", "padding": 0, "scale": 1, "max_megapixels": 0, "multiple": 1}},
    "find": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}, "channel": "red"}},
    "write": {"type": "fugue/canvas-write", "version": "1.6.0",
              "inputs": {"canvas": {"from": "region.canvas"}, "stitch": {"from": "region.stitch"}, "layer_mask": {"from": "find.mask"}, "onto": "", "blend": 0}}
  }}
})";

// A select action (#238; no pack): the red channel of the picture becomes the selection.
inline const QByteArray kSelectAction = R"({
  "fugue": 1,
  "action": {"format": 1, "name": "Select red", "selection": "none", "region": "region", "inputs": [{"role": "seed", "targets": ["roll.value"]}]},
  "graph": {"nodes": {
    "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
    "region": {"type": "fugue/canvas-region", "version": "1.4.0",
               "inputs": {"canvas": "", "revision": "head", "padding": 0, "scale": 1, "max_megapixels": 0, "multiple": 1}},
    "find": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}, "channel": "red"}},
    "select": {"type": "fugue/canvas-select", "version": "1.0.0",
               "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "find.mask"}, "stitch": {"from": "region.stitch"}}}
  }}
})";

// The same by a model the fake serves, so a test holds the run and answers it: the red of what it answers is the selection. `words`: what
// to look for goes in (the action's prompt). `selection`: the block's own (`optional`: Select by words, which looks in the area when there is
// one).
inline QByteArray selectByModel(const QByteArray &name, bool words, const QByteArray &selection = "none") {
    return QByteArray(R"({
  "fugue": 1,
  "action": {"format": 1, "name": "@name", "glyph": "circle-dashed", "selection": "@selection", "region": "region", "inputs": [@inputs]},
  "graph": {"nodes": {
    "region": {"type": "fugue/canvas-region", "version": "1.4.0",
               "inputs": {"canvas": "", "revision": "head", "padding": 0, "scale": 1, "max_megapixels": 0, "multiple": 1}},
    "gen": {"type": "fugue/generate-image", "version": "1.1.0", "inputs": {"prompt": "", "image": {"from": "region.image"}, "seed": 0}},
    "find": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "gen.image"}, "channel": "red"}},
    "select": {"type": "fugue/canvas-select", "version": "1.0.0",
               "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "find.mask"}, "stitch": {"from": "region.stitch"}}}
  }}
})").replace("@name", name).replace("@selection", selection).replace("@inputs", words ? R"({"role": "prompt", "targets": ["gen.prompt"]})" : "")
        .replace(R"("prompt": "",)", words ? R"("prompt": "",)" : R"("prompt": "the subject",)");
}

// Test fill that loads Klein 4B (fp8) and its Qwen3 4B (Q8_0), as Generative fill names them: the fake serves the picture, the models are
// what a run has to have.
inline const QString kKlein = QStringLiteral("sha256:") + QString(64, u'1'), kQwen = QStringLiteral("sha256:") + QString(64, u'2');
inline const QByteArray kModelFill = QByteArray(kTestFill)
    .replace("Test fill", "Model fill")
    .replace(R"("graph": {"nodes": {)",
             QStringLiteral(R"("requires": {"models": [
                {"resource": "fugue/diffusion-model", "hash": "%1", "name": "flux-2-klein-4b-fp8.safetensors", "source": "http:@@127.0.0.1:9/k", "size": 4070624520},
                {"resource": "fugue/text-encoder", "hash": "%2", "name": "qwen3/Qwen3-4B-Q8_0.gguf", "source": "http:@@127.0.0.1:9/q", "size": 4280404704}]},
  "graph": {"nodes": {
    "models": {"type": "fugue/load-models", "version": "1.0.0", "inputs": {
      "diffusion_model": {"resource": "fugue/diffusion-model", "name": "flux-2-klein-4b-fp8.safetensors", "hash": "%1"},
      "text_encoder": {"resource": "fugue/text-encoder", "name": "qwen3/Qwen3-4B-Q8_0.gguf", "hash": "%2"}}},)").arg(kKlein, kQwen).toUtf8())
    .replace("@@", "//"); // moc reads "//" in a raw string as a comment (docs/testing.md)

// A select action that takes a click or a drag (#238 slice 4, format 2): Canvas Region, the real Points in Region and Canvas Select, with the fake in
// the place of Segment. What Points in Region gave is the job's prompt (the click's include point, `x y`) and negative prompt (the drag's box,
// `x1 y1 x2 y2`), and the red of the picture the test answers is the object. `model`: a model the machine lacks, so the action cannot run (model_missing).
inline QByteArray selectObjectByModel(bool model = false) {
    QByteArray json = R"({
  "fugue": 1,
  "action": {"format": 2, "name": "Select object", "glyph": "circle-dashed", "selection": "none", "region": "region",
             "inputs": [{"role": "include_points", "targets": ["points.include"]}, {"role": "include_box", "targets": ["points.box"]}]},
  "graph": {"nodes": {
    "region": {"type": "fugue/canvas-region", "version": "1.4.0",
               "inputs": {"canvas": "", "revision": "head", "layer": "", "padding": 0, "scale": 1, "max_megapixels": 0, "multiple": 1}},
    "points": {"type": "fugue/region-points", "version": "1.0.0", "inputs": {"include": "", "exclude": "", "box": "", "stitch": {"from": "region.stitch"}}},
    "gen": {"type": "fugue/generate-image", "version": "1.1.0",
            "inputs": {@model"prompt": {"from": "points.include"}, "negative_prompt": {"from": "points.box"}, "image": {"from": "region.image"}, "seed": 0}},
    "find": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "gen.image"}, "channel": "red"}},
    "select": {"type": "fugue/canvas-select", "version": "1.0.0",
               "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "find.mask"}, "stitch": {"from": "region.stitch"}}}
  }}
})";
    return json.replace("@model", model ? R"("model": {"resource": "fugue/image-model", "name": "nothere.gguf", "hash": "sha256:0000000000000000000000000000000000000000000000000000000000000001"}, )" : "");
}


// Its block names a node the graph lacks.
inline const QByteArray kBroken = R"({
  "fugue": 1,
  "action": {"name": "Broken", "inputs": [{"role": "prompt", "targets": ["nowhere.prompt"]}]},
  "graph": {"nodes": {
    "region": {"type": "fugue/canvas-region", "version": "1.2.0", "inputs": {"canvas": ""}},
    "write": {"type": "fugue/canvas-write", "version": "1.3.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "region.image"}}}
  }}
})";

inline QByteArray png(int width, int height, QColor color = Qt::darkCyan) {
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

inline Description imageDescription() {
    OfferedModel model;
    model.handle = QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux"}};
    model.status = ModelStatus::Ready;
    CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    offer.models.append(model);
    Description description;
    description.engine = QStringLiteral("fake");
    description.capabilities.append(offer);
    return description;
}

inline MaskPaint solid(int w, int h, Rgba c) {
    MaskPaint m(w, h, 4);
    m.fill(c);
    return m;
}

inline void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

// A model file with a header the engine can load; what its name says decides which model it is (engine/model_weights.h). `padding` tells two
// files apart.
inline void writeModel(const QString &path, int padding = 0) {
    const QByteArray json = R"({"x.weight":{"dtype":"F16","shape":[1],"data_offsets":[0,2]}})" + QByteArray(padding, ' ');
    QByteArray bytes(8, '\0');
    bytes[0] = char(json.size());
    QDir().mkpath(QFileInfo(path).absolutePath());
    writeFile(path, bytes + json + QByteArray(2, '\0'));
}

// A folder and what is in it, copied (a template of the repository into the test's own library).
inline void copyTree(const QString &from, const QString &to) {
    QDir().mkpath(to);
    for (const QFileInfo &entry : QDir(from).entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (entry.isDir())
            copyTree(entry.filePath(), to + "/" + entry.fileName());
        else
            QFile::copy(entry.filePath(), to + "/" + entry.fileName());
    }
}

// The window's run objects without a window: RunService with the fake, CanvasRuns, CanvasActions.
struct Rig {
    App app;
    std::shared_ptr<FakeProvider> fake;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;
    std::unique_ptr<CanvasActions> actions;
    QString actionsDir, templatesDir;

    explicit Rig(const QByteArray &document = R"({"fugue": 1, "graph": {"nodes": {}}})", const Look &look = {}) : app(load(document), {}, look) {
        RunSetup setup;
        setup.addNodeTypes = [](Registry &registry) { nodes::addBuiltinNodeTypes(registry); };
        setup.addKernels = nodes::addBuiltinKernels;
        auto *self = this;
        setup.registerProviders = [self](Registry &registry) {
            if (!self->fake)
                self->fake = std::make_shared<FakeProvider>(imageDescription());
            ProviderInstance instance;
            instance.name = QStringLiteral("This machine");
            instance.type = QStringLiteral("fake");
            return registry.setProviders({ProviderEntry{instance, self->fake}});
        };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        actionsDir = root + "/actions";
        QDir().mkpath(actionsDir);
        writeFile(actionsDir + "/test-fill.fugue", kTestFill);
        writeFile(actionsDir + "/test-advanced.fugue", kTestAdvanced);
        writeFile(actionsDir + "/broken.fugue", kBroken);
        // The template library is the test's own (empty), never the repository's or the owner's.
        templatesDir = root + "/templates";
        QDir().mkpath(templatesDir);
        app.workflows.setTemplateRoots({{templatesDir, true}});
        actions = std::make_unique<CanvasActions>(service.get(), &app.registry, &app.workflows);
        actions->setRoots({CanvasActions::bundledRoot(), actionsDir});
        actions->setHistoryPath(root + "/state/canvas-prompts.json");
        actions->setSettingsPath(root + "/state/canvas-actions.json");
        app.runs = runs.get();
        app.canvasActions = actions.get();
    }
    ~Rig() {
        qDeleteAll(app.engine.rootObjects()); // the window goes before the runs it shows, as in main()
        actions.reset();
        runs.reset();
        service.reset(); // stops the run thread before the fake goes
    }
    QStringList jobs() {
        QStringList list;
        service->onRunThread([&] { list = fake ? fake->jobs() : QStringList(); });
        return list;
    }
    void onFake(const std::function<void(FakeProvider &)> &call) { service->onRunThread([&] { call(*fake); }); }
    // A template of the test's library: <id>/template.json and <id>/workflow.fugue; then the actions read again.
    void addTemplate(const QString &id, const QByteArray &workflow, const QString &title = QStringLiteral("A template")) {
        QDir().mkpath(templatesDir + "/" + id);
        writeFile(templatesDir + "/" + id + "/template.json", QByteArray(R"({"title": ")") + title.toUtf8() + R"(", "description": "d", "category": "x"})");
        writeFile(templatesDir + "/" + id + "/workflow.fugue", workflow);
        actions->refresh();
    }
    // The repository's template `id` (its pack and sample files with it), then the actions read again.
    void addRepositoryTemplate(const QString &id) {
        copyTree((fugueSourceDir() + QStringLiteral("/templates/")) + id, templatesDir + "/" + id);
        actions->refresh();
    }
    // The test template `pack-action` (tests/canvas/pack-action): an action whose node comes from the Remove Background pack it
    // carries, which is not installed here. The repository's templates carry no pack since fugue-workflows#104.
    void addPackTemplate() {
        copyTree(fugueSourceDir() + QStringLiteral("/tests/canvas/pack-action"), templatesDir + "/pack-action");
        actions->refresh();
    }
    QVariantMap row(const QString &id) const {
        for (const QVariant &v : actions->actions())
            if (v.toMap().value("id") == id)
                return v.toMap();
        return {};
    }
};

inline QVariantMap rect(int x, int y, int w, int h) { return {{"x", x}, {"y", y}, {"width", w}, {"height", h}}; }

} // namespace actions_test
