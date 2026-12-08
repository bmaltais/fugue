// `fugue canvas act` and `fugue canvas actions` (#231 slice 10, docs/canvas-actions-design.md). Seam: the `fugue` subprocess with an
// empty HOME (so the canvas store and the model folders are the test's own, and no model is here). The actions that run are
// stand-ins: a workflow with Canvas Region, Invert (no model) and Canvas Write, so the whole path of the bar's Generate runs for
// real on the CPU (the binding, Region and Write, Count, Expand's growth), as the bundled action files do with a model. The binding
// itself is tests/engine/test_canvas_action.cpp's and the bar's tests/canvas/test_canvas_actions.cpp.

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/mask_paint.h"
#include "../test_shard.h"

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QJsonObject error() const { return json().value("errors").toArray().at(0).toObject(); }
    QString errorCode() const { return error().value("code").toString(); }
};

// A stand-in for Generative fill: Region of the selection, Invert, Write. The prompt and the seed go to nodes nothing reads.
const char *kFill = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in fill", "selection": "required", "region": "region",
            "inputs": [{"role": "prompt", "targets": ["said.text"], "optional": true},
                       {"role": "seed", "targets": ["roll.value"]},
                       {"name": "steps", "targets": ["count.value"], "label": "Steps", "section": "Advanced"}]},
 "graph": {"nodes": {
   "said": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": ""}},
   "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
   "count": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 4}},
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 16, "height": 16, "padding": 8, "scale": 1, "multiple": 1}},
   "flip": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "flip.image"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Fill"}}}}})";

// The stand-in fill with a switch (spec 1.2 of the canvas actions design, format 3): the invert is a stage, and off the picture is written as it came.
const char *kSwitchFill = R"({"fugue": 1,
 "action": {"format": 3, "name": "Stand-in fill with a switch", "selection": "required", "region": "region",
            "inputs": [{"name": "flip_it", "label": "Invert", "section": "Invert", "bypass": ["flip"], "off": "the picture goes on as it came"}]},
 "graph": {"nodes": {
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 16, "height": 16, "padding": 0, "scale": 1, "multiple": 1}},
   "flip": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "flip.image"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Fill"}}}}})";

// A picture from a file (the PhotoCraft panel's reference, slice 5 C), a switch, a strength role and a plain file input as the panel sends
// them. The layer is the file's picture, inverted while the switch is on.
const char *kReferenceFill = R"({"fugue": 1,
 "action": {"format": 3, "name": "Stand-in fill with a reference", "selection": "required", "region": "region",
            "inputs": [{"role": "strength", "targets": ["ref.megapixels"], "min": 0.05, "max": 1},
                       {"name": "use_reference", "label": "Reference", "bypass": ["flip"], "default": false},
                       {"name": "reference", "targets": ["ref.file"], "label": "Picture"}]},
 "graph": {"nodes": {
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 16, "height": 16, "padding": 0, "scale": 1, "multiple": 1}},
   "ref": {"type": "fugue/load-image", "version": "1.3.0", "inputs": {"file": ""}},
   "flip": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "ref.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "flip.image"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Fill"}}}}})";

// The same with a stage that holds a model this machine does not have: the upscale is a stage, and off nothing asks for its model.
const char *kSwitchModel = R"({"fugue": 1,
 "action": {"format": 3, "name": "Stand-in upscale with a switch", "selection": "required", "region": "region",
            "inputs": [{"name": "model_it", "label": "Upscale", "section": "Upscale", "bypass": ["um", "up"]}]},
 "graph": {"nodes": {
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 16, "height": 16, "padding": 0, "scale": 1, "multiple": 1}},
   "um": {"type": "fugue/load-upscale-model", "version": "1.0.0", "inputs": {"model": {"resource": "fugue/upscale-model", "hash": "sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc", "name": "not-here.pth"}}},
   "up": {"type": "fugue/upscale-with-model", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}, "model": {"from": "um.model"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "up.image"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Fill"}}}}})";

// Create (#847), a new canvas from words: no Region (it reads nothing of the canvas), a picture of the chosen side, a Canvas New. The words go to a
// node nothing reads, as the fill's do. A seed role, so a Count makes one canvas for each.
const char *kCreate = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in create", "selection": "none",
            "inputs": [{"role": "prompt", "targets": ["said.text"]}, {"role": "seed", "targets": ["roll.value"]},
                       {"name": "side", "targets": ["solid.width", "solid.height"], "label": "Side", "default": 24, "section": "Advanced"}]},
 "graph": {"nodes": {
   "said": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": ""}},
   "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
   "solid": {"type": "fugue/solid-mask", "version": "1.0.1", "inputs": {"value": 0.5, "width": 24, "height": 24}},
   "new": {"type": "fugue/canvas-new", "version": "1.0.0", "inputs": {"image": {"from": "solid.mask"}, "name": "Create"}}}}})";

// Create layer: a new picture in the selection's box, else the whole picture. It never reads the picture under the selection (Region's image),
// so the Region keeps its own padding and scale: the router's room is for a redraw that continues what is there.
const char *kCreateLayer = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in create layer", "selection": "optional", "region": "region",
            "inputs": [{"role": "prompt", "targets": ["said.text"]}, {"role": "seed", "targets": ["roll.value"]}]},
 "graph": {"nodes": {
   "said": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": ""}},
   "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 0, "height": 0, "padding": 0, "scale": 1, "multiple": 1}},
   "solid": {"type": "fugue/solid-mask", "version": "1.0.1", "inputs": {"value": 0.5, "width": {"from": "region.width"}, "height": {"from": "region.height"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "solid.mask"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Create"}}}}})";

// Harmonize's shape: `optional` too, but it redraws the picture under the selection, so the router gives it room round the selection.
const char *kRedrawOptional = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in harmonize", "selection": "optional", "region": "region",
            "inputs": [{"role": "prompt", "targets": ["said.text"]}, {"role": "seed", "targets": ["roll.value"]}]},
 "graph": {"nodes": {
   "said": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": ""}},
   "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 0, "height": 0, "padding": 0, "scale": 1, "multiple": 1}},
   "flip": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "flip.image"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Harmonized"}}}}})";

// The same on the canvas bounds, as Expand: the canvas grows first, then the strip is written.
const char *kGrow = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in expand", "selection": "bounds", "region": "region", "inputs": []},
 "graph": {"nodes": {
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 16, "height": 16, "padding": 8, "scale": 1, "multiple": 1}},
   "flip": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "flip.image"}, "stitch": {"from": "region.stitch"}, "blend": 0, "name": "Grown"}}}}})";

// An action on a layer, as Remove background: the layer's mask comes from the layer's own picture.
const char *kLayer = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in mask", "selection": "optional", "region": "region",
            "inputs": [{"role": "layer", "targets": ["region.layer", "write.onto"]}]},
 "graph": {"nodes": {
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "layer": "", "x": 0, "y": 0, "width": 0, "height": 0, "padding": 0, "scale": 1, "multiple": 1}},
   "find": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.6.0", "inputs": {"canvas": {"from": "region.canvas"}, "stitch": {"from": "region.stitch"}, "layer_mask": {"from": "find.mask"}, "onto": "", "blend": 0}}}}})";

// An action that redraws one layer's own pixels (Canvas Write 1.7.0 onto_pixels): the layer role targets the Region's layer and the Write's.
const char *kPixels = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in repaint", "selection": "optional", "region": "region",
            "inputs": [{"role": "seed", "targets": ["roll.value"]}, {"role": "layer", "targets": ["region.layer", "write.onto_pixels"]}]},
 "graph": {"nodes": {
   "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "layer": "", "x": 0, "y": 0, "width": 0, "height": 0, "padding": 0, "scale": 1, "multiple": 1}},
   "flip": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}}},
   "write": {"type": "fugue/canvas-write", "version": "1.7.0", "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "flip.image"}, "stitch": {"from": "region.stitch"}, "onto_pixels": "", "blend": 0}}}}})";

// A select action (#238), as Select by words with no pack: the picture's red channel is what the words find. `find` takes the words.
const char *kSelect = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in select", "selection": "optional", "region": "region",
            "inputs": [{"role": "prompt", "targets": ["find.text"]}, {"role": "seed", "targets": ["roll.value"]}]},
 "graph": {"nodes": {
   "find": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": ""}},
   "roll": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 0, "height": 0, "padding": 0, "scale": 1, "multiple": 1}},
   "mask": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}, "channel": "red"}},
   "select": {"type": "fugue/canvas-select", "version": "1.0.0", "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "mask.mask"}, "stitch": {"from": "region.stitch"}}}}}})";

// A select action that takes a click or a drag (#238 slice 4, format 2), as Select object with no pack: the picture's red channel is the object. Three
// Previews show what Points in Region gave, so the run's events say what the action was given. The file's own "1 1", "2 2" and "9 9 20 20" must never stay.
const char *kClick = R"({"fugue": 1,
 "action": {"format": 2, "name": "Stand-in object", "selection": "none", "region": "region",
            "inputs": [{"role": "include_points", "targets": ["points.include"]}, {"role": "include_box", "targets": ["points.box"]}]},
 "graph": {"nodes": {
   "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 0, "height": 0, "padding": 0, "scale": 1, "multiple": 1}},
   "points": {"type": "fugue/region-points", "version": "1.0.0", "inputs": {"include": "1 1", "exclude": "2 2", "box": "9 9 20 20", "stitch": {"from": "region.stitch"}}},
   "look": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "points.include"}}},
   "unlook": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "points.exclude"}}},
   "unbox": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "points.box"}}},
   "mask": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}, "channel": "red"}},
   "select": {"type": "fugue/canvas-select", "version": "1.0.0", "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "mask.mask"}, "stitch": {"from": "region.stitch"}}}}}})";

} // namespace

class TestCliCanvasAct : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

    QString path(const QString &name) const { return m_dir.filePath(name); }

    Outcome fugue(const QStringList &args) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "TMPDIR", "FUGUE_HOME",
                                     "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_RUNTIME_DIR", "QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QString::fromLatin1(variable));
        env.insert("HOME", path("home"));
        env.insert("FUGUE_HELPER", "");
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(path("work"));
        process.start(fugueBinary(), args);
        Outcome outcome;
        if (!process.waitForFinished(120000)) {
            process.kill();
            process.waitForFinished();
            return outcome;
        }
        outcome.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

    QString write(const QString &name, const QByteArray &bytes) const {
        QFile file(path("work/" + name));
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
            qFatal("cannot write %s", qPrintable(name));
        return file.fileName();
    }

    // A white canvas of this size; its id.
    QString canvas(int size = 64) const {
        const Outcome made = fugue({"canvas", "new", "--size", QString("%1x%1").arg(size), "--background", "white", "--json"});
        return made.data().value("canvas").toString();
    }

    // What Points in Region gave in run `run`: {include, exclude, box}, from its events.
    QJsonObject pointsOf(const QString &run) const {
        const Outcome events = fugue({"runs", "events", run, "--follow", "--json"});
        for (const QByteArray &line : events.out.split('\n')) {
            const QJsonObject event = QJsonDocument::fromJson(line).object();
            if (event.value("event").toString() == "node.done" && event.value("node").toString() == "points")
                return event.value("outputs").toObject();
        }
        return {};
    }

    // The test template `pack-action` (tests/canvas/pack-action) in the person's templates: an action whose node comes from the
    // Remove Background pack it carries, not installed here. The repository's templates carry no pack since fugue-workflows#104.
    void addPackTemplate() const {
        const QString from = fugueSourceDir() + QStringLiteral("/tests/canvas/pack-action");
        QDirIterator it(from, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString file = it.next();
            const QString to = path("home/Documents/Fugue/templates/pack-action/" + QDir(from).relativeFilePath(file));
            QVERIFY(QDir().mkpath(QFileInfo(to).path()));
            QVERIFY(QFile::copy(file, to));
        }
    }

    QJsonArray layers(const QString &id) const { return fugue({"canvas", "show", id, "--json"}).data().value("layers").toArray(); }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QVERIFY(QDir().mkpath(path("home")));
        QVERIFY(QDir().mkpath(path("work")));
    }
    void cleanup() {
        QDir(path("home")).removeRecursively();
        QDir(path("work")).removeRecursively();
    }

    // "Use my file" (spec 2.5): the action's missing model has the same weights in another file, so the action runs with it and says so; what
    // the flags and the setting do is `fugue run`'s. A fine-tune is not the same model.
    void aMissingModelIsTheFileOnDiskOfTheSameWeights() {
        const QByteArray header = R"({"x.weight":{"dtype":"F16","shape":[1],"data_offsets":[0,2]}})";
        const QString models = path("home/.local/share/fugue/models/");
        const auto put = [&](const QString &name) {
            QDir().mkpath(QFileInfo(models + name).absolutePath());
            QFile file(models + name);
            if (!file.open(QIODevice::WriteOnly) || file.write(QByteArray(1, char(header.size())) + QByteArray(7, '\0') + header + QByteArray(2, '\0')) < 0)
                qFatal("cannot write a model");
        };
        QByteArray fill(kFill);
        fill.replace("\"graph\": {\"nodes\": {", R"("graph": {"nodes": {
   "models": {"type": "fugue/load-models", "version": "1.0.0", "inputs": {
     "diffusion_model": {"resource": "fugue/diffusion-model", "name": "flux-2-klein-4b-fp8.safetensors",
       "hash": "sha256:1111111111111111111111111111111111111111111111111111111111111111"},
     "text_encoder": {"resource": "fugue/text-encoder", "name": "qwen3/Qwen3-4B-Q8_0.gguf",
       "hash": "sha256:2222222222222222222222222222222222222222222222222222222222222222"},
     "vae": {"resource": "fugue/vae", "name": "flux2-vae.safetensors", "hash": "sha256:3333333333333333333333333333333333333333333333333333333333333333"}}},)");
        const QString action = write("fill.fugue", fill), id = canvas();
        const QStringList act{"canvas", "act", id, action, "--rect", "16,16,32,32", "--seed", "1", "--json"};
        put("diffusion_models/flux-2-klein-4b-fp8.safetensors"); // the workflow's own names: here
        put("vae/flux2-vae.safetensors");
        put("text_encoders/Huihui-Qwen3-4B-abliterated-v2.f16.safetensors");
        QCOMPARE(fugue(act).errorCode(), QString("model_missing"));

        put("text_encoders/qwen_3_4b.safetensors");
        const Outcome run = fugue(act + QStringList{"--wait"});
        QVERIFY2(run.exitCode == 0, run.out + run.err);
        QVERIFY2(run.err.contains("qwen3/Qwen3-4B-Q8_0.gguf -> " + (models + "text_encoders/qwen_3_4b.safetensors").toUtf8()), run.err);
        QCOMPARE(run.data().value("on_disk").toArray().size(), 2); // the Klein file of the workflow's own name, once read, is another source of it
        QMap<QString, QJsonObject> used;
        for (const QJsonValue &row : run.data().value("on_disk").toArray())
            used.insert(row.toObject().value("model").toString(), row.toObject());
        QCOMPARE(used["qwen3/Qwen3-4B-Q8_0.gguf"].value("file").toString(), models + "text_encoders/qwen_3_4b.safetensors");
        QVERIFY(used["flux-2-klein-4b-fp8.safetensors"].value("other_source").toBool());
        QDirIterator runs(path("home"), {"workflow.json"}, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        QVERIFY(runs.hasNext());
        QFile workflow(runs.next());
        QVERIFY(workflow.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(workflow.readAll()).object().value("graph").toObject().value("nodes").toObject().value("models").toObject()
                     .value("inputs").toObject().value("text_encoder").toObject().value("name").toString(), QString("qwen_3_4b.safetensors"));

        // Refused for something else: no file is read (no hash of it is remembered), whatever is refused.
        put("text_encoders/more/qwen_3_4b.safetensors");
        QFile::remove(models + "text_encoders/qwen_3_4b.safetensors");
        const QString store = path("home/.local/state/fugue/hashes.json");
        const auto wasRead = [&] {
            QFile file(store);
            return file.open(QIODevice::ReadOnly) && file.readAll().contains("more/qwen_3_4b");
        };
        QCOMPARE(fugue(act + QStringList{"--set", "nowhere.x=1"}).errorCode(), QString("act_refused"));
        QVERIFY(!wasRead());
        QCOMPARE(fugue({"canvas", "batch", action, "none", "out"}).exitCode, 1); // no such folder
        QVERIFY(!wasRead());
        QDir().mkpath(path("work/in"));
        QFile::remove(models + "diffusion_models/flux-2-klein-4b-fp8.safetensors"); // another model is missing: a batch that fails reads nothing
        {
            fugue::mask::MaskPaint white(32, 32);
            QFile picture(path("work/in/a.png"));
            QVERIFY(picture.open(QIODevice::WriteOnly));
            picture.write(white.toPng().value());
        }
        fugue({"canvas", "batch", action, "in", "out-none"});
        QVERIFY(!wasRead());
        put("diffusion_models/flux-2-klein-4b-fp8.safetensors");

        const Outcome none = fugue(act + QStringList{"--no-use-on-disk"});
        QCOMPARE(none.errorCode(), QString("model_missing"));
        QVERIFY2(none.error().value("hint").toString().contains("--use-on-disk"), none.out);
        QCOMPARE(fugue(act + QStringList{"--use-on-disk", "--no-use-on-disk"}).errorCode(), QString("usage"));
        QDir().mkpath(path("home/.config/fugue"));
        QFile settings(path("home/.config/fugue/settings.json"));
        QVERIFY(settings.open(QIODevice::WriteOnly));
        settings.write("{\"use_on_disk\": \"ask\"}");
        settings.close();
        QCOMPARE(fugue(act).errorCode(), QString("model_missing"));
        QCOMPARE(fugue(act + QStringList{"--use-on-disk"}).exitCode, 0);

        // A folder of pictures too (the flag is the same one).
        const Outcome batch = fugue({"canvas", "batch", action, "in", "out", "--use-on-disk"});
        QVERIFY2(batch.exitCode == 0 && batch.err.contains("qwen_3_4b.safetensors"), batch.out + batch.err);
    }

    // A model only a side of a Switch that is not taken holds stops nothing, as `fugue run`: one list says what is missing and what is swapped.
    void aModelOfASideNotTakenIsNotMissing() {
        QByteArray fill(kFill);
        fill.replace("\"image\": {\"from\": \"flip.image\"}", "\"image\": {\"from\": \"pick.value\"}");
        fill.replace("\"graph\": {\"nodes\": {", R"("graph": {"nodes": {
   "up": {"type": "fugue/upscale-with-model", "version": "1.0.0", "inputs": {"image": {"from": "region.image"}, "tile": 512,
     "model": {"resource": "fugue/upscale-model", "name": "RealESRGAN_x4plus.safetensors", "hash": "sha256:4444444444444444444444444444444444444444444444444444444444444444"}}},
   "pick": {"type": "fugue/switch", "version": "1.0.0", "inputs": {"condition": false, "on_true": {"from": "up.image"}, "on_false": {"from": "flip.image"}}},)");
        const Outcome run = fugue({"canvas", "act", canvas(), write("fill.fugue", fill), "--rect", "16,16,32,32", "--seed", "1", "--wait", "--json"});
        QVERIFY2(run.exitCode == 0, run.out + run.err);
    }

    // The bundled actions: Klein 4B and Qwen3 4B from other files leave the VAE alone to fetch.
    void theListCountsWhatNoFileStandsInFor() {
        const QByteArray header = R"({"x.weight":{"dtype":"F16","shape":[1],"data_offsets":[0,2]}})";
        for (const char *name : {"diffusion_models/flux-2-klein-4b.safetensors", "text_encoders/qwen_3_4b.safetensors"}) {
            const QString file = path("home/.local/share/fugue/models/") + name;
            QDir().mkpath(QFileInfo(file).absolutePath());
            QFile out(file);
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write(QByteArray(1, char(header.size())) + QByteArray(7, '\0') + header + QByteArray(2, '\0'));
        }
        for (const QJsonValue &row : fugue({"canvas", "actions", "--json"}).data().value("actions").toArray())
            if (row.toObject().value("id").toString() == QLatin1String("generative-fill")) {
                QCOMPARE(row.toObject().value("needs").toObject().value("models_missing").toInt(), 1);
                QCOMPARE(row.toObject().value("needs").toObject().value("models_on_disk").toInt(), 2);
            }
    }

    // The actions of the task bar, with what each needs: a person with nothing downloaded sees what to fetch first.
    void theActionsAreListedWithWhatTheyNeed() {
        addPackTemplate();
        const Outcome list = fugue({"canvas", "actions", "--json"});
        QVERIFY2(list.exitCode == 0, list.out + list.err);
        QMap<QString, QJsonObject> by;
        for (const QJsonValue &row : list.data().value("actions").toArray())
            by.insert(row.toObject().value("id").toString(), row.toObject());
        for (const char *id : {"generative-fill", "refine", "remove", "expand", "harmonize", "remove-background-action", "upscale", "upscale-no-model"})
            QVERIFY2(by.contains(id), id);
        QCOMPARE(by["generative-fill"].value("selection").toString(), QString("required"));
        QVERIFY(!by["generative-fill"].value("needs_prompt").toBool()); // no words: it fills from the surroundings (its fallback, #847)
        QCOMPARE(by["expand"].value("selection").toString(), QString("bounds"));
        QCOMPARE(by["upscale"].value("selection").toString(), QString("none"));
        QVERIFY(by["generative-fill"].value("needs").toObject().value("models_missing").toInt() > 0);
        QCOMPARE(by["upscale-no-model"].value("needs").toObject().value("models").toInt(), 0);
        QVERIFY(by["remove-background-action"].value("has_layer").toBool());
        QVERIFY(by["remove-background-action"].value("needs").toObject().value("pack").toString().isEmpty()); // a built-in node (#104)
        QVERIFY(!by["pack-action"].value("needs").toObject().value("pack").toString().isEmpty());
        QVERIFY(by["refine"].value("inputs").toArray().size() >= 3);
        // `act --list` is the same listing, and the plain text names each action.
        QCOMPARE(fugue({"canvas", "act", "--list", "--json"}).data(), list.data());
        QVERIFY(fugue({"canvas", "actions"}).out.contains("generative-fill  Generative fill"));
    }

    void anActionRunsAndMakesALayer() {
        const QString id = canvas();
        const QString fill = write("fill.fugue", kFill);
        const Outcome ran = fugue({"canvas", "act", id, fill, "--rect", "8,8,32,32", "--prompt", "a hat", "--seed", "7", "--set", "steps=9", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QCOMPARE(ran.data().value("status").toString(), QString("ok"));
        QCOMPARE(ran.data().value("layers").toArray().size(), 1);
        QVERIFY(ran.data().value("layers").toArray().at(0).toObject().value("name").toString().startsWith("Fill"));
        QCOMPARE(ran.data().value("runs").toArray().at(0).toObject().value("seed").toInt(), 7);
        QVERIFY(ran.data().value("head").toString() != ran.data().value("previous").toString());
        QCOMPARE(layers(id).size(), 2);
        QVERIFY2(ran.err.contains("write done"), ran.err); // progress is on stderr
        QVERIFY(fugue({"canvas", "act", id, fill, "--rect", "40,40,16,16", "--wait"}).out.contains("New layer(s)")); // the plain text says what came of it
    }

    // A switch (design 1.2) is set by --set like any input, with on or off (true or false): off, the stage is out of the run's copy and the layer is
    // the white canvas as it came; on (and left out), it is inverted. A word that is neither is refused before anything runs.
    void aSwitchIsSetByOnAndOff() {
        const auto center = [&](const QString &id) -> int {
            const QString picture = path(QString("work/%1.png").arg(id));
            if (fugue({"canvas", "export", id, picture, "--json"}).exitCode != 0)
                return -1;
            QFile file(picture);
            if (!file.open(QIODevice::ReadOnly))
                return -1;
            const fugue::Result<fugue::mask::MaskPaint> image = fugue::mask::MaskPaint::fromPicture(file.readAll());
            return image ? image->rgbaAt(8, 8).r : -1;
        };
        const QString file = write("switch-fill.fugue", kSwitchFill);
        const auto run = [&](const QStringList &extra) {
            const QString id = canvas(32);
            const Outcome ran = fugue(QStringList{"canvas", "act", id, file, "--rect", "0,0,16,16", "--wait", "--json"} + extra);
            return ran.exitCode == 0 ? center(id) : -1;
        };
        QCOMPARE(run({}), 0);                          // left out: on, inverted (white to black)
        QCOMPARE(run({"--set", "flip_it=on"}), 0);
        QCOMPARE(run({"--set", "flip_it=off"}), 255);  // the picture as it came
        QCOMPARE(run({"--set", "flip_it=false"}), 255);
        QCOMPARE(run({"--set", "flip_it=true"}), 0);
        const Outcome wrong = fugue({"canvas", "act", canvas(32), file, "--rect", "0,0,16,16", "--set", "flip_it=maybe", "--json"});
        QCOMPARE(wrong.errorCode(), QString("usage"));
    }

    // The panel's strings (slice 5 C): `--set use_reference=true --set strength=0.8 --set reference=<path>`, the path with `=` and a space in it.
    void aReferencePictureIsSetAsThePanelSendsIt() {
        QDir().mkpath(path("home"));
        const QString picture = path("home/a=b c.png");
        QVERIFY(fugue({"canvas", "export", canvas(16), picture, "--json"}).exitCode == 0); // a white picture
        const QString file = write("reference-fill.fugue", kReferenceFill);
        const QString id = canvas(32);
        const Outcome ran = fugue({"canvas", "act", id, file, "--rect", "0,0,16,16", "--set", "use_reference=true", "--set", "strength=0.8",
                                   "--set", "reference=" + picture, "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        const QString shot = path("work/reference.png");
        QVERIFY(fugue({"canvas", "export", id, shot, "--json"}).exitCode == 0);
        QFile exported(shot);
        QVERIFY(exported.open(QIODevice::ReadOnly));
        const fugue::Result<fugue::mask::MaskPaint> image = fugue::mask::MaskPaint::fromPicture(exported.readAll());
        QVERIFY(image);
        QCOMPARE(int(image->rgbaAt(8, 8).r), 0); // the white file inverted, over the white canvas
    }

    // A stage that is off needs none of its models: `--set model_it=off` runs on a machine that lacks the stage's model, which on (the default) is refused
    // with model_missing before anything is changed.
    void aSwitchedOffStageNeedsNoModel() {
        const QString file = write("switch-model.fugue", kSwitchModel);
        const QString id = canvas(32);
        const Outcome on = fugue({"canvas", "act", id, file, "--rect", "0,0,16,16", "--wait", "--json"});
        QCOMPARE(on.errorCode(), QString("model_missing"));
        const Outcome off = fugue({"canvas", "act", id, file, "--rect", "0,0,16,16", "--set", "model_it=off", "--wait", "--json"});
        QVERIFY2(off.exitCode == 0, off.out + off.err);
    }

    // The same run without --wait queues and returns at once; the layer arrives when the worker is done.
    void withoutWaitItQueues() {
        const QString id = canvas();
        const Outcome queued = fugue({"canvas", "act", id, write("fill.fugue", kFill), "--rect", "0,0,32,32", "--json"});
        QVERIFY2(queued.exitCode == 0, queued.out + queued.err);
        QCOMPARE(queued.data().value("status").toString(), QString("queued"));
        QVERIFY(!queued.data().value("runs").toArray().at(0).toObject().value("run").toString().isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(layers(id).size(), 2, 20000);
    }

    // A selection from a mask picture (white is selected), as the lasso's, kept by content in the store.
    void aSelectionComesFromAMaskPicture() {
        const QString id = canvas();
        const QString fill = write("fill.fugue", kFill);
        fugue::mask::MaskPaint mask(64, 64);
        mask.fillRect(10, 12, 20, 18);
        write("mask.png", mask.toPng().value());
        const Outcome ran = fugue({"canvas", "act", id, fill, "--selection", path("work/mask.png"), "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QCOMPARE(ran.data().value("layers").toArray().size(), 1);
        fugue::mask::MaskPaint blank(64, 64);
        write("blank.png", blank.toPng().value());
        QCOMPARE(fugue({"canvas", "act", id, fill, "--selection", path("work/blank.png"), "--json"}).errorCode(), QString("mask_empty"));
        fugue::mask::MaskPaint small(8, 8);
        small.fill();
        write("small.png", small.toPng().value());
        QCOMPARE(fugue({"canvas", "act", id, fill, "--selection", path("work/small.png"), "--json"}).errorCode(), QString("usage"));
    }

    // Count N: N layers, the first visible and the rest hidden, one seed each (s, s+1, ...).
    void countMakesHiddenVariations() {
        const QString id = canvas();
        const Outcome ran = fugue({"canvas", "act", id, write("fill.fugue", kFill), "--rect", "4,4,40,40", "--count", "3", "--seed", "20", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        const QJsonArray added = ran.data().value("layers").toArray();
        QCOMPARE(added.size(), 3);
        QVERIFY(added.at(0).toObject().value("name").toString().endsWith("(1 of 3)"));
        QVERIFY(added.at(0).toObject().value("visible").toBool());
        QVERIFY(!added.at(1).toObject().value("visible").toBool());
        QVERIFY(!added.at(2).toObject().value("visible").toBool());
        const QJsonArray runs = ran.data().value("runs").toArray();
        QCOMPARE(runs.at(2).toObject().value("seed").toInt(), 22);
        QCOMPARE(layers(id).size(), 4);
    }

    // Expand: the canvas grows by one revision first (the undo step), then the strip is written onto the grown canvas.
    void expandGrowsTheCanvasThenWrites() {
        const QString id = canvas();
        const QString grow = write("grow.fugue", kGrow);
        QCOMPARE(fugue({"canvas", "act", id, grow, "--json"}).errorCode(), QString("act_refused")); // no side
        const Outcome ran = fugue({"canvas", "act", id, grow, "--expand", "right", "--percent", "25", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QCOMPARE(ran.data().value("expanded").toObject().value("width").toInt(), 80);
        QCOMPARE(ran.data().value("expanded").toObject().value("height").toInt(), 64);
        const Outcome shown = fugue({"canvas", "show", id, "--json"});
        QCOMPARE(shown.data().value("width").toInt(), 80);
        const QJsonArray log = fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray();
        QVERIFY(log.size() >= 3);
        bool grew = false;
        for (const QJsonValue &revision : log)
            grew = grew || revision.toObject().value("producer").toString().startsWith("action:");
        QVERIFY(grew);
        QVERIFY(ran.data().value("layers").toArray().size() >= 1);
        QCOMPARE(fugue({"canvas", "act", id, grow, "--expand", "left", "--pixels", "32", "--wait", "--json"}).data().value("expanded").toObject().value("width").toInt(), 112);
    }

    // An Expand that fails after the canvas grew takes the strip back (#310): the head returns to the revision before the growth, and the
    // error says so. (A cancel is the same code; the bar's test covers it, a signal to the process is not worth a flaky test here.)
    void aFailedExpandTakesTheGrowthBack() {
        const QString id = canvas();
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        // A Write onto a layer that is not there fails after the growth.
        QByteArray broken = kGrow;
        broken.replace("\"blend\": 0,", "\"blend\": 0, \"onto\": \"Nowhere\",");
        const Outcome ran = fugue({"canvas", "act", id, write("broken.fugue", broken), "--expand", "right", "--percent", "25", "--wait", "--json"});
        QCOMPARE(ran.exitCode, 1);
        QVERIFY2(ran.error().value("message").toString().contains("The canvas is back to its size"), ran.out + ran.err);
        const Outcome shown = fugue({"canvas", "show", id, "--json"});
        QCOMPARE(shown.data().value("width").toInt(), 64);
        QCOMPARE(shown.data().value("revision").toString(), before);
        // The growth revision is still in the history: Redo has it.
        QCOMPARE(fugue({"canvas", "redo", id, "--json"}).exitCode, 0);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("width").toInt(), 80);
    }

    // Expand to a shape (#847): the canvas is 64 x 64, 16:9 wants 114 wide, so 50 more, 32 on each side (in 16s, the same on both).
    void expandToARatioGrowsTheShorterAxisInOneRound() {
        const QString id = canvas();
        const QString grow = write("grow.fugue", kGrow);
        const Outcome ran = fugue({"canvas", "act", id, grow, "--ratio", "16:9", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        const QJsonObject expanded = ran.data().value("expanded").toObject();
        QCOMPARE(expanded.value("width").toInt(), 128);
        QCOMPARE(expanded.value("height").toInt(), 64);
        QCOMPARE(expanded.value("rounds").toInt(), 1);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("width").toInt(), 128);
        // Portrait turns it round: 9:16 of 64 wide is 114 tall.
        const QString other = canvas();
        const Outcome tall = fugue({"canvas", "act", other, grow, "--ratio", "16:9", "--orientation", "portrait", "--wait", "--json"});
        QVERIFY2(tall.exitCode == 0, tall.out + tall.err);
        QCOMPARE(tall.data().value("expanded").toObject().value("width").toInt(), 64);
        QCOMPARE(tall.data().value("expanded").toObject().value("height").toInt(), 128);
    }

    // Several sides at once redraw a ring: the Region's selection is the new border and 32 px of the old picture beside it, so the middle of
    // the old picture is not drawn again. (A picture under 100 px has no middle left.)
    void expandOnSeveralSidesRedrawsOnlyTheRing() {
        const QString id = canvas(256);
        const Outcome ran = fugue({"canvas", "act", id, write("grow.fugue", kGrow), "--margins", "16,16,16,16", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QCOMPARE(ran.data().value("expanded").toObject().value("width").toInt(), 288);
        QCOMPARE(ran.data().value("expanded").toObject().value("height").toInt(), 288);
        QVERIFY(ran.data().value("layers").toArray().size() >= 1);
        // The stand-in inverts what it is given: the white canvas comes back black where it was drawn.
        const QString picture = path("ring.png");
        QVERIFY2(fugue({"canvas", "export", id, picture, "--json"}).exitCode == 0, "export");
        QFile file(picture);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const fugue::Result<fugue::mask::MaskPaint> image = fugue::mask::MaskPaint::fromPicture(file.readAll());
        QVERIFY(image);
        QCOMPARE(image->width(), 288);
        QCOMPARE(image->height(), 288);
        // Every pixel: the new border and the 32 px of the old picture beside it (16 + 32 = 48 from each edge, corners too) were drawn,
        // and the old picture inside that is as it was, to the pixel.
        int wrong = 0;
        for (int y = 0; y < 288; ++y)
            for (int x = 0; x < 288; ++x) {
                const bool middle = x >= 48 && x < 240 && y >= 48 && y < 240;
                const auto pixel = image->rgbaAt(x, y);
                const int want = middle ? 255 : 0;
                wrong += pixel.r != want || pixel.g != want || pixel.b != want ? 1 : 0;
            }
        QCOMPARE(wrong, 0);
    }

    // A growth bigger than half the picture in one side is rounds, planned one after the other, so it needs --wait; it is one growth in the
    // history of rounds (a resize and a Write each) and one answer.
    void aGrowthInRoundsNeedsWaitAndComesBackAsOne() {
        const QString id = canvas();
        const QString grow = write("grow.fugue", kGrow);
        const Outcome queued = fugue({"canvas", "act", id, grow, "--margins", "0,0,128,0", "--json"});
        QCOMPARE(queued.errorCode(), QString("usage"));
        QVERIFY2(queued.error().value("message").toString().contains("--wait"), queued.out);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("width").toInt(), 64); // nothing was grown
        const Outcome ran = fugue({"canvas", "act", id, grow, "--margins", "0,0,128,0", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        const QJsonObject expanded = ran.data().value("expanded").toObject();
        QCOMPARE(expanded.value("rounds").toInt(), 3);
        QCOMPARE(expanded.value("width").toInt(), 192);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("width").toInt(), 192);
        int growths = 0;
        for (const QJsonValue &revision : fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray())
            growths += revision.toObject().value("producer").toString().startsWith("action:") ? 1 : 0;
        QCOMPARE(growths, 3);
        QCOMPARE(ran.data().value("runs").toArray().size(), 3);
    }

    // A growth in rounds that fails in its first round is taken back as any Expand is.
    void aFailedFirstRoundOfAGrowthInRoundsTakesTheGrowthBack() {
        const QString id = canvas();
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        QByteArray broken = kGrow;
        broken.replace("\"blend\": 0,", "\"blend\": 0, \"onto\": \"Nowhere\",");
        const Outcome ran = fugue({"canvas", "act", id, write("broken.fugue", broken), "--margins", "0,0,128,0", "--wait", "--json"});
        QCOMPARE(ran.exitCode, 1);
        QVERIFY2(ran.error().value("message").toString().contains("The canvas is back to its size"), ran.out + ran.err);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("revision").toString(), before);
    }

    void expandsWaysToSayHowFarAreChecked() {
        const QString id = canvas();
        const QString grow = write("grow.fugue", kGrow);
        for (const QStringList &args : QList<QStringList>{{"--ratio", "7:5"}, {"--ratio", "16:9", "--expand", "left"}, {"--ratio", "16:9", "--margins", "1,1,1,1"},
                                                           {"--margins", "1,2,3"}, {"--margins", "-4,0,0,0"}, {"--margins", "a,0,0,0"}, {"--orientation", "portrait"},
                                                           {"--ratio", "16:9", "--orientation", "diagonal"}, {"--ratio", "16:9", "--percent", "25"}, {"--margins", "1,1,1,1", "--pixels", "4"}}) {
            const Outcome out = fugue(QStringList{"canvas", "act", id, grow} + args + QStringList{"--json"});
            QVERIFY2(out.errorCode() == "usage", qPrintable(args.join(' ') + ": " + out.out));
        }
        QCOMPARE(fugue({"canvas", "act", id, grow, "--margins", "0,0,0,0", "--wait", "--json"}).errorCode(), QString("act_refused")); // nothing to grow
        QCOMPARE(fugue({"canvas", "act", id, write("fill.fugue", kFill), "--ratio", "16:9", "--rect", "0,0,8,8", "--json"}).errorCode(), QString("usage")); // not an action that grows
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("width").toInt(), 64);
    }

    // A run that fails lands nothing of its own (#337), as on the task bar: its first Write comes from the cache after the undo, a
    // second Write that reads it then fails, and the cached revision stays off the head.
    void aFailedRunDoesNotPlaceItsCachedWrite() {
        const QString id = canvas();
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        QByteArray failing = kFill;
        failing.replace("\"name\": \"Fill\"}}}}}", "\"name\": \"Fill\"}},\n"
                        "   \"late\": {\"type\": \"fugue/canvas-write\", \"version\": \"1.6.0\", \"inputs\": {\"canvas\": {\"from\": \"region.canvas\"}, \"image\": {\"from\": \"flip.image\"},"
                        " \"stitch\": {\"from\": \"region.stitch\"}, \"blend\": 0, \"onto\": \"Nowhere\", \"name\": {\"from\": \"write.head\"}}}}}}");
        QVERIFY(failing.contains("\"late\""));
        const QString file = write("failing.fugue", failing);
        const QStringList args{"canvas", "act", id, file, "--rect", "8,8,32,32", "--seed", "7", "--wait", "--json"};
        const Outcome first = fugue(args);
        QCOMPARE(first.exitCode, 1); // the first Write landed, the second failed
        QVERIFY2(fugue({"canvas", "show", id, "--json"}).data().value("revision").toString() != before, first.out + first.err);
        QCOMPARE(fugue({"canvas", "undo", id, "--json"}).exitCode, 0);
        const Outcome again = fugue(args);
        QCOMPARE(again.exitCode, 1);
        QVERIFY2(again.err.contains("write (cached)"), again.err);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("revision").toString(), before);
    }

    // A layer-role action works on the layer named by --layer (a name or a position), and says so when none is given.
    void aLayerActionTakesALayer() {
        const QString id = canvas();
        const QString mask = write("mask.fugue", kLayer);
        const Outcome none = fugue({"canvas", "act", id, mask, "--json"});
        QCOMPARE(none.errorCode(), QString("act_refused"));
        QVERIFY(none.error().value("message").toString().contains("Select a layer"));
        QCOMPARE(fugue({"canvas", "act", id, mask, "--layer", "Nope", "--json"}).errorCode(), QString("usage"));
        const Outcome ran = fugue({"canvas", "act", id, mask, "--layer", "0", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QVERIFY(ran.data().value("head").toString() != ran.data().value("previous").toString());
        QVERIFY(layers(id).at(0).toObject().contains("mask"));
    }

    // Write onto a layer's pixels: no layer is added, the head moves by one revision.
    void aRepaintWritesTheLayersOwnPixels() {
        const QString id = canvas();
        const int count = layers(id).size();
        const Outcome ran = fugue({"canvas", "act", id, write("pixels.fugue", kPixels), "--layer", "0", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QVERIFY(ran.data().value("head").toString() != ran.data().value("previous").toString());
        QCOMPARE(layers(id).size(), count);
    }

    // Variations of a repaint would race for the same layer: refused in words, before anything runs.
    void aRepaintRefusesCountAboveOne() {
        const Outcome ran = fugue({"canvas", "act", canvas(), write("pixels2.fugue", kPixels), "--layer", "0", "--count", "2", "--wait", "--json"});
        QCOMPARE(ran.errorCode(), QString("act_refused"));
    }

    // Upscale makes a new canvas and says which; the one it ran on is as it was.
    void upscaleMakesANewCanvas() {
        const QString id = canvas(32);
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        const Outcome ran = fugue({"canvas", "act", id, "upscale-no-model", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        const QJsonArray made = ran.data().value("canvases").toArray();
        QCOMPARE(made.size(), 1);
        QCOMPARE(fugue({"canvas", "show", made.at(0).toString(), "--json"}).data().value("width").toInt(), 64);
        QCOMPARE(layers(made.at(0).toString()).at(0).toObject().value("name").toString(), QString("Upscaled")); // not "Layer 1" (#311)
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("revision").toString(), before);
        QCOMPARE(ran.data().value("layers").toArray().size(), 0);
        QVERIFY(QString::fromUtf8(ran.err).contains("new"));
    }

    // Create (#847): an action with no Region makes a new canvas for each run, and the canvas it ran on is as it was. Its words and its Count
    // are the action's as for any other.
    void createWithNoRegionMakesNewCanvasesAndLeavesTheOneItRanOn() {
        const QString id = canvas(32);
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        const QString action = write("create.fugue", kCreate);
        const Outcome one = fugue({"canvas", "act", id, action, "--prompt", "a barn", "--set", "side=40", "--wait", "--json"});
        QVERIFY2(one.exitCode == 0, one.out + one.err);
        const QJsonArray made = one.data().value("canvases").toArray();
        QCOMPARE(made.size(), 1);
        QCOMPARE(fugue({"canvas", "show", made.at(0).toString(), "--json"}).data().value("width").toInt(), 40);
        QCOMPARE(layers(made.at(0).toString()).at(0).toObject().value("name").toString(), QString("Create"));
        const Outcome two = fugue({"canvas", "act", id, action, "--prompt", "a barn", "--count", "2", "--wait", "--json"});
        QVERIFY2(two.exitCode == 0, two.out + two.err);
        QCOMPARE(two.data().value("canvases").toArray().size(), 2);
        QCOMPARE(two.data().value("runs").toArray().size(), 2);
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("revision").toString(), before);
        QCOMPARE(two.data().value("layers").toArray().size(), 0);
        // A selection is left out, as for Upscale: it is not read.
        const Outcome selected = fugue({"canvas", "act", id, action, "--prompt", "a barn", "--rect", "4,4,8,8", "--wait", "--json"});
        QVERIFY2(selected.exitCode == 0, selected.out + selected.err);
        QCOMPARE(fugue({"canvas", "show", selected.data().value("canvases").toArray().at(0).toString(), "--json"}).data().value("width").toInt(), 24);
    }

    // Create layer (#847): an action that does not read the picture under the selection works in the selection's box with the Region's own
    // padding (not the router's room round it) and on the whole picture without one; a Count lands one layer for each, the others hidden.
    // An `optional` action that redraws the picture (Harmonize) still gets the router's room.
    void anOptionalPictureActionWorksInTheSelectionsBoxOrTheWholePicture() {
        const auto region = [&](const QStringList &more, const char *workflow = kCreateLayer) {
            const Outcome ran = fugue(QStringList{"canvas", "act", canvas(), write("layer.fugue", workflow), "--prompt", "a barn", "--wait", "--json"} + more);
            if (ran.exitCode != 0)
                return QJsonObject{{"failed", QString::fromUtf8(ran.out + ran.err)}};
            const QString run = ran.data().value("runs").toArray().at(0).toObject().value("run").toString();
            const Outcome events = fugue({"runs", "events", run, "--follow", "--json"});
            for (const QByteArray &line : events.out.split('\n')) {
                const QJsonObject event = QJsonDocument::fromJson(line).object();
                if (event.value("event").toString() == "node.done" && event.value("node").toString() == "region")
                    return event.value("outputs").toObject();
            }
            return QJsonObject{{"failed", QString("no region")}};
        };
        // The box itself: its Write does not blend, so the Region keeps no room for it (#882). The router's own padding (64) would have taken all of the canvas.
        QCOMPARE(region({"--rect", "20,20,16,12"}).value("width").toInt(), 16);
        QCOMPARE(region({"--rect", "20,20,16,12"}).value("height").toInt(), 12);
        // A --set of the Write's Blend moves the room with it; a --set of the room itself wins (#882).
        QCOMPARE(region({"--rect", "20,20,16,12", "--set", "write.blend=8"}).value("width").toInt(), 32);
        QCOMPARE(region({"--rect", "20,20,16,12", "--set", "write.blend=8", "--set", "region.blend_room=2"}).value("width").toInt(), 20);
        QCOMPARE(region({}).value("width").toInt(), 64); // no selection: the whole picture
        QCOMPARE(region({"--rect", "20,20,16,12"}, kRedrawOptional).value("width").toInt(), 256); // the router's room (all of the canvas) and its scale (4)
        fugue::mask::MaskPaint square(64, 64);
        square.fillRect(8, 8, 20, 10);
        write("square.png", square.toPng().value());
        QCOMPARE(region({"--selection", path("work/square.png")}).value("width").toInt(), 20); // a painted selection is its bounds
        const Outcome counted = fugue({"canvas", "act", canvas(), path("work/layer.fugue"), "--prompt", "a barn", "--rect", "20,20,16,12", "--count", "2", "--wait", "--json"});
        QVERIFY2(counted.exitCode == 0, counted.out + counted.err);
        const QJsonArray landed = counted.data().value("layers").toArray();
        QCOMPARE(landed.size(), 2);
        QVERIFY(landed.at(0).toObject().value("visible").toBool() && !landed.at(1).toObject().value("visible").toBool());
    }

    // A model is picked by its file name, as the bar's picker does (#309): the file is found in the model folders and hashed
    // (remembered). Not found is a plain usage error that lists nothing it made up; a full resource handle still works as given.
    void aModelIsSetByItsFileName() {
        const QString id = canvas(32);
        QVERIFY(QDir().mkpath(path("home/.local/share/fugue/models/upscale_models/sub")));
        QFile file(path("home/.local/share/fugue/models/upscale_models/sub/stand-in.safetensors"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("not a real model");
        file.close();
        const Outcome absent = fugue({"canvas", "act", id, "upscale", "--set", "model=nonesuch.safetensors", "--json"});
        QCOMPARE(absent.errorCode(), QString("usage"));
        QVERIFY2(absent.error().value("message").toString().contains("nonesuch.safetensors"), absent.out);
        QVERIFY(absent.error().value("valid").toArray().contains("sub/stand-in.safetensors"));
        // The name (as the library lists it, or the bare file name) finds the file: the run goes on and fails on the fake file, not on the name.
        for (const char *name : {"sub/stand-in.safetensors", "stand-in.safetensors"}) {
            const Outcome ran = fugue({"canvas", "act", id, "upscale", "--set", QString("model=%1").arg(name), "--wait", "--json"});
            QVERIFY2(ran.errorCode() != "usage" && ran.errorCode() != "model_missing" && ran.errorCode() != "type_mismatch", ran.out + ran.err);
        }
        // A full handle is taken as it is: a name no file has is model_missing, not a usage or type error.
        const QString zeros(64, QLatin1Char('0'));
        const QString handle = QString(R"({"resource":"fugue/upscale-model","name":"gone.safetensors","hash":"sha256:%1"})").arg(zeros);
        QCOMPARE(fugue({"canvas", "act", id, "upscale", "--set", "model=" + handle, "--json"}).errorCode(), QString("model_missing"));
    }

    // A select action (#238): --wait prints the hash of the selection it stored, the canvas is as it was, and --selection takes the hash.
    void aSelectActionSaysItsSelection() {
        const QString id = canvas();
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        const QString select = write("select.fugue", kSelect);
        const Outcome ran = fugue({"canvas", "act", id, select, "--prompt", "mug", "--wait", "--json"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        const QString hash = ran.data().value("selection").toString();
        QVERIFY2(hash.startsWith("sha256:") && hash.size() == 71, ran.out);
        QCOMPARE(ran.data().value("layers").toArray().size(), 0);
        QCOMPARE(ran.data().value("head").toString(), before);
        QCOMPARE(fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray().size(), 1);
        const Outcome plain = fugue({"canvas", "act", id, select, "--prompt", "mug", "--wait"});
        QVERIFY2(plain.out.contains(hash.toUtf8()) && !plain.out.contains("head is now"), plain.out); // the same picture, the same selection
        // The fill takes the stored selection by its hash; one the store does not hold is said so.
        const Outcome filled = fugue({"canvas", "act", id, write("fill.fugue", kFill), "--selection", hash, "--prompt", "a hat", "--wait", "--json"});
        QVERIFY2(filled.exitCode == 0, filled.out + filled.err);
        QCOMPARE(filled.data().value("layers").toArray().size(), 1);
        QVERIFY(!filled.data().contains("selection"));
        QCOMPARE(fugue({"canvas", "act", id, path("work/fill.fugue"), "--selection", "sha256:" + QString(64, '0'), "--json"}).errorCode(), QString("canvas_not_found"));
        // The whole picture without a prompt is nothing a fill can do, and it is not called empty.
        const Outcome whole = fugue({"canvas", "act", id, path("work/fill.fugue"), "--selection", hash, "--json"});
        QCOMPARE(whole.errorCode(), QString("act_refused"));
        QVERIFY(whole.error().value("message").toString().contains("almost the whole picture"));
        // A part of the canvas only: the rectangle is the box, at the workflow's own padding.
        const Outcome part = fugue({"canvas", "act", canvas(), select, "--prompt", "mug", "--rect", "8,8,16,16", "--wait", "--json"});
        QVERIFY2(part.exitCode == 0, part.out + part.err);
        QVERIFY(part.data().value("selection").toString() != hash);
        fugue::mask::MaskPaint square(64, 64);
        square.fillRect(8, 8, 16, 16);
        write("square.png", square.toPng().value());
        const Outcome same = fugue({"canvas", "act", canvas(), select, "--prompt", "mug", "--selection", path("work/square.png"), "--wait", "--json"});
        QCOMPARE(same.data().value("selection").toString(), part.data().value("selection").toString());
        // --selection-out: the same selection as a picture, for a program that takes it elsewhere (white is selected).
        const QString out = path("work/out.png");
        const Outcome written = fugue({"canvas", "act", canvas(), select, "--prompt", "mug", "--selection", path("work/square.png"), "--selection-out", out, "--wait", "--json"});
        QVERIFY2(written.exitCode == 0, written.out + written.err);
        QCOMPARE(written.data().value("selection").toString(), part.data().value("selection").toString());
        QCOMPARE(written.data().value("selection_file").toString(), out);
        QFile file(out);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto got = fugue::mask::MaskPaint::fromPng(file.readAll());
        QVERIFY(got);
        QCOMPARE(got->width(), 64);
        QCOMPARE(got->height(), 64);
        QCOMPARE(got->pixels(), square.pixels());
    }

    void aSelectionFileIsForASelectActionThatWaits() {
        const QString id = canvas();
        const QString select = write("select.fugue", kSelect);
        const QString out = path("work/refused.png");
        const Outcome later = fugue({"canvas", "act", id, select, "--prompt", "mug", "--selection-out", out, "--json"});
        QCOMPARE(later.errorCode(), QString("usage"));
        QVERIFY2(later.error().value("message").toString().contains("add --wait"), later.out);
        QCOMPARE(fugue({"canvas", "act", id, select, "--prompt", "mug", "--selection-out", path("work/refused.jpg"), "--wait", "--json"}).errorCode(), QString("usage"));
        const Outcome fill = fugue({"canvas", "act", id, write("fill.fugue", kFill), "--selection-out", out, "--prompt", "a hat", "--rect", "8,8,16,16", "--wait", "--json"});
        QCOMPARE(fill.errorCode(), QString("usage"));
        QVERIFY2(fill.error().value("message").toString().contains("makes a picture, not a selection"), fill.out);
        QVERIFY(!QFileInfo::exists(out));
        // A file already there is refused before anything runs, and never replaced (as `canvas export`).
        const QString taken = write("taken.png", "keep me");
        const Outcome there = fugue({"canvas", "act", id, select, "--prompt", "mug", "--selection-out", taken, "--wait", "--json"});
        QCOMPARE(there.errorCode(), QString("permission_denied"));
        QVERIFY2(there.error().value("message").toString().contains("is there already"), there.out);
        QFile kept(taken);
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("keep me"));
        // A select action that finds nothing writes no file.
        QByteArray nothing = kSelect;
        nothing.replace("\"channel\": \"red\"}},", "\"channel\": \"red\"}},\n   \"flip\": {\"type\": \"fugue/invert-mask\", \"version\": \"1.0.0\", \"inputs\": {\"mask\": {\"from\": \"mask.mask\"}}},")
            .replace("{\"from\": \"mask.mask\"}, \"stitch\"", "{\"from\": \"flip.mask\"}, \"stitch\"");
        const Outcome none = fugue({"canvas", "act", id, write("nothing.fugue", nothing), "--prompt", "a red mug", "--selection-out", out, "--wait", "--json"});
        QCOMPARE(none.errorCode(), QString("selection_nothing"));
        QVERIFY(!QFileInfo::exists(out));
    }

    void aSelectActionThatFindsNothingOrCannotRunSaysWhy() {
        const QString id = canvas();
        QByteArray nothing = kSelect; // the alpha of an opaque picture, inverted: nothing is found
        nothing.replace("\"channel\": \"red\"}},", "\"channel\": \"red\"}},\n   \"flip\": {\"type\": \"fugue/invert-mask\", \"version\": \"1.0.0\", \"inputs\": {\"mask\": {\"from\": \"mask.mask\"}}},")
            .replace("{\"from\": \"mask.mask\"}, \"stitch\"", "{\"from\": \"flip.mask\"}, \"stitch\"");
        QVERIFY(nothing.contains("flip.mask"));
        const Outcome none = fugue({"canvas", "act", id, write("nothing.fugue", nothing), "--prompt", "a red mug", "--wait", "--json"});
        QCOMPARE(none.exitCode, 1);
        QCOMPARE(none.errorCode(), QString("selection_nothing"));
        QVERIFY2(none.error().value("message").toString().startsWith("Nothing matched “a red mug”. Try fewer words."), none.out);
        // In an area (a rectangle, or a selection), it says so, and that the whole picture is another try.
        const Outcome inArea = fugue({"canvas", "act", id, path("work/nothing.fugue"), "--prompt", "a red mug", "--rect", "8,8,16,16", "--wait", "--json"});
        QCOMPARE(inArea.errorCode(), QString("selection_nothing"));
        QVERIFY2(inArea.error().value("message").toString().startsWith("Nothing matched “a red mug” in the area. Try fewer words, or look in the whole picture."), inArea.out);
        // An action that needs a selection cannot look in the whole picture, so it is not told to.
        const Outcome needsOne = fugue({"canvas", "act", id, write("needs.fugue", QByteArray(nothing).replace("\"optional\"", "\"required\"")), "--prompt", "a red mug", "--rect", "8,8,16,16", "--wait", "--json"});
        QVERIFY2(needsOne.error().value("message").toString().startsWith("Nothing matched “a red mug”. Try fewer words."), needsOne.out);
        const QString select = write("select.fugue", kSelect);
        const Outcome twice = fugue({"canvas", "act", id, select, "--prompt", "mug", "--count", "2", "--json"});
        QCOMPARE(twice.errorCode(), QString("act_refused"));
        QVERIFY2(twice.error().value("message").toString().contains("makes a selection, one at a time"), twice.out);
        const Outcome wordless = fugue({"canvas", "act", id, select, "--json"});
        QCOMPARE(wordless.errorCode(), QString("act_refused"));
        QVERIFY(wordless.error().value("message").toString().startsWith("Type what to select"));
        // A batch makes pictures.
        write("in.txt", "x");
        const Outcome batch = fugue({"canvas", "batch", select, path("work"), path("out"), "--prompt", "mug", "--json"});
        QCOMPARE(batch.errorCode(), QString("action_invalid"));
        // A group that contains itself ends as an error, not a hang.
        QByteArray self = kSelect;
        self.replace("\"graph\": {\"nodes\": {", "\"groups\": {\"local/self\": {\"version\": \"1.0.0\", \"name\": \"Self\", \"inputs\": [], \"outputs\": [],"
                     " \"nodes\": {\"again\": {\"type\": \"local/self\", \"version\": \"1.0.0\", \"inputs\": {}}}}},\n \"graph\": {\"nodes\": {"
                     "\"loop\": {\"type\": \"local/self\", \"version\": \"1.0.0\", \"inputs\": {}},");
        const Outcome looped = fugue({"canvas", "act", id, write("self.fugue", self), "--prompt", "mug", "--wait", "--json"});
        QCOMPARE(looped.errorCode(), QString("group_recursion"));
    }

    // A click (#238 slice 4): --point reaches the action's Points in Region, in the bound copy of that run and nowhere else.
    void aClickIsGivenToTheActionsPointsNodeAndNothingOfTheFileStays() {
        const QString id = canvas();
        const QString click = write("click.fugue", kClick);
        const auto given = [&](const QStringList &args) {
            const Outcome ran = fugue(QStringList{"canvas", "act", id, click} + args + QStringList{"--wait", "--json"});
            return ran.exitCode == 0 ? pointsOf(ran.data().value("runs").toArray().at(0).toObject().value("run").toString()) : QJsonObject{{"failed", QString::fromUtf8(ran.out + ran.err)}};
        };
        const QJsonObject points = given({"--point", "10,20", "--point", "30,40"});
        QCOMPARE(points.value("include").toString(), QString("10 20\n30 40"));
        QCOMPARE(points.value("exclude").toString(), QString()); // the file's own "2 2" is not kept, nor its box
        QCOMPARE(points.value("box").toString(), QString());
        QFile file(click);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll().contains("\"include\": \"1 1\"")); // the file is as it was
        // Without --wait the run is queued with them, as for any action.
        QCOMPARE(fugue({"canvas", "act", id, click, "--point", "3,4", "--json"}).data().value("status").toString(), QString("queued"));
    }

    void aClickThatIsMissingOutsideOrMalformedIsRefusedBeforeAnyRun() {
        const QString id = canvas(); // 64 x 64
        const QString before = fugue({"canvas", "show", id, "--json"}).data().value("revision").toString();
        const QString click = write("click.fugue", kClick);
        const auto said = [&](const QStringList &args) { return fugue(QStringList{"canvas", "act", id, click} + args + QStringList{"--json"}); };
        const Outcome none = said({});
        QCOMPARE(none.errorCode(), QString("act_refused"));
        QCOMPARE(none.error().value("message").toString(), QString("Click an object on the picture first."));
        QCOMPARE(none.error().value("hint").toString(), QString("Give --point x,y, or --box x1,y1,x2,y2."));
        const Outcome outside = said({"--point", "64,0"});
        QCOMPARE(outside.errorCode(), QString("act_refused"));
        QCOMPARE(outside.error().value("message").toString(), QString("The point 64,0 is outside the canvas (64 x 64)."));
        QCOMPARE(said({"--point", "5,5", "--point", "5,5"}).errorCode(), QString("act_refused"));
        for (const QString &bad : {QString("5"), QString("5,"), QString("5 5"), QString("a,b"), QString("1,2,3"), QString("1.5,2")}) {
            const Outcome out = said({"--point", bad});
            QVERIFY2(out.errorCode() == "usage" && out.error().value("message").toString().startsWith("--point is x,y in canvas pixels"), qPrintable(bad + ": " + out.out));
        }
        QCOMPARE(said({"--point", "5,5", "--exclude", "1,1"}).errorCode(), QString("usage")); // there is no such option
        // An action with no click role reads no click.
        const Outcome words = fugue({"canvas", "act", id, write("select.fugue", kSelect), "--prompt", "mug", "--point", "5,5", "--json"});
        QCOMPARE(words.errorCode(), QString("act_refused"));
        QVERIFY2(words.error().value("message").toString().contains("takes no points"), words.out);
        // The points node is the run's, every port of it: neither --set nor an input of the block puts anything in it.
        for (const QString &set : {QString("points.include=1 1"), QString("points.exclude=1 1"), QString("points.box=1 1 5 5")}) {
            const Outcome out = said({"--point", "5,5", "--set", set});
            QVERIFY2(out.errorCode() == "act_refused" && out.error().value("message").toString().contains("cannot be set"), qPrintable(set + ": " + out.out));
        }
        // Every port of it, the stitch too, and the way out it names is the click's own.
        const Outcome stitch = said({"--point", "5,5", "--set", "points.stitch=1"});
        QVERIFY2(stitch.errorCode() == "act_refused" && stitch.error().value("message").toString().contains("cannot be set"), stitch.out);
        QVERIFY2(stitch.error().value("hint").toString().contains("--point") && stitch.error().value("hint").toString().contains("--box") && !stitch.error().value("hint").toString().contains("--rect"),
                 qPrintable(stitch.error().value("hint").toString()));
        QCOMPARE(said({"--point", "5,5", "--set", "include_points=1 1"}).errorCode(), QString("usage"));
        QCOMPARE(fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray().size(), 1); // nothing ran
        QCOMPARE(fugue({"canvas", "show", id, "--json"}).data().value("revision").toString(), before);
    }

    // A drag (#238): --box is a rectangle's edges, corners in any order, cut to the canvas; points beside it stay; the file's own box does not.
    void aDragIsGivenAsABoxAndTheFilesOwnBoxDoesNotStay() {
        const QString id = canvas(); // 64 x 64
        const QString click = write("click.fugue", kClick);
        const auto run = [&](const QStringList &args) {
            const Outcome ran = fugue(QStringList{"canvas", "act", id, click} + args + QStringList{"--wait", "--json"});
            return ran.exitCode == 0 ? pointsOf(ran.data().value("runs").toArray().at(0).toObject().value("run").toString()) : QJsonObject{{"failed", QString::fromUtf8(ran.out + ran.err)}};
        };
        const QJsonObject swapped = run({"--box", "40,30,10,5"});
        QCOMPARE(swapped.value("box").toString(), QString("10 5 40 30"));
        QCOMPARE(swapped.value("include").toString(), QString()); // a box needs no point, and the file's "1 1" is not kept
        QCOMPARE(swapped.value("exclude").toString(), QString());
        QCOMPARE(run({"--box", "-10,-10,30,100"}).value("box").toString(), QString("0 0 30 64"));
        const QJsonObject mixed = run({"--box", "10,5,40,30", "--point", "20,20"});
        QCOMPARE(mixed.value("box").toString(), QString("10 5 40 30"));
        QCOMPARE(mixed.value("include").toString(), QString("20 20"));
    }

    void aBoxThatIsNotOneIsRefusedBeforeAnyRun() {
        const QString id = canvas(); // 64 x 64
        const QString click = write("click.fugue", kClick);
        const auto message = [&](const QStringList &args, const QString &code, const QString &file = {}) {
            const Outcome out = fugue(QStringList{"canvas", "act", id, file.isEmpty() ? click : file} + args + QStringList{"--json"});
            return out.errorCode() == code ? out.error().value("message").toString() : "WRONG CODE " + out.errorCode() + ": " + out.out;
        };
        QCOMPARE(message({"--box", "64,0,90,10"}, "act_refused"), QString("The box 64,0,90,10 is outside the canvas (64 x 64)."));
        QCOMPARE(message({"--box", "10,10,10,40"}, "act_refused"), QString("The box has no area: its two corners share an x or a y."));
        QCOMPARE(message({"--box", "0,10,64,10"}, "act_refused"), QString("The box has no area: its two corners share an x or a y."));
        QCOMPARE(message({"--box", "-30,0,0,10"}, "act_refused"), QString("The box -30,0,0,10 is outside the canvas (64 x 64)."));
        QCOMPARE(message({"--box", "1,2,3,4", "--box", "5,6,7,8"}, "usage"), QString("Give --box once: an action takes one box around one object."));
        for (const QString &bad : {QString("1,2,3"), QString("1,2,3,x"), QString("1 2 3 4"), QString("1,2,3,4,5"), QString("1.5,2,3,4")})
            QVERIFY2(message({"--box", bad}, "usage").startsWith("--box is x1,y1,x2,y2 in canvas pixels"), qPrintable(bad));
        QVERIFY2(message({"--prompt", "mug", "--box", "1,2,30,40"}, "act_refused", write("select.fugue", kSelect)).contains("takes no points"), "words");
        QCOMPARE(fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray().size(), 1); // nothing ran
    }

    void aClickThatFindsNothingSaysSoWithoutWords() {
        const QString id = canvas();
        QByteArray nothing = kClick; // the red channel, inverted: nothing is found
        nothing.replace("\"channel\": \"red\"}},", "\"channel\": \"red\"}},\n   \"flip\": {\"type\": \"fugue/invert-mask\", \"version\": \"1.0.0\", \"inputs\": {\"mask\": {\"from\": \"mask.mask\"}}},")
            .replace("{\"from\": \"mask.mask\"}, \"stitch\"", "{\"from\": \"flip.mask\"}, \"stitch\"");
        QVERIFY(nothing.contains("flip.mask"));
        const Outcome none = fugue({"canvas", "act", id, write("nothing.fugue", nothing), "--point", "20,20", "--wait", "--json"});
        QCOMPARE(none.exitCode, 1);
        QCOMPARE(none.errorCode(), QString("selection_nothing"));
        QVERIFY2(none.error().value("message").toString().startsWith("Nothing found there. Click nearer the middle of the object."), none.out);
        // A drag that finds nothing says nothing of a click.
        const Outcome dragged = fugue({"canvas", "act", id, write("nothing-box.fugue", nothing), "--box", "10,10,40,40", "--wait", "--json"});
        QCOMPARE(dragged.errorCode(), QString("selection_nothing"));
        QVERIFY2(dragged.error().value("message").toString().startsWith("Nothing found in that box. Drag it closer around the object."), dragged.out);
    }

    void theListSaysWhichActionsTakeAClick() {
        QVERIFY(QDir().mkpath(path("home/Documents/Fugue/templates/stand-in-click")));
        for (const auto &[name, text] : {std::pair<const char *, QByteArray>{"template.json", R"({"title":"Stand-in object"})"}, {"workflow.fugue", kClick}}) {
            QFile file(path(QString("home/Documents/Fugue/templates/stand-in-click/") + name));
            QVERIFY(file.open(QIODevice::WriteOnly) && file.write(text) == text.size());
        }
        const Outcome list = fugue({"canvas", "actions", "--json"});
        QVERIFY2(list.exitCode == 0, list.out + list.err);
        int takes = 0;
        for (const QJsonValue &row : list.data().value("actions").toArray()) {
            const QJsonObject action = row.toObject();
            const QString id = action.value("id").toString();
            const bool standIn = id == "stand-in-click", click = standIn || id == "select-object"; // the one bundled action that takes a click
            QVERIFY2(action.contains("needs_points") && action.value("needs_points").toBool() == click, qPrintable(id));
            takes += standIn;
            if (standIn) // the click's roles are --point and --box, not rows of the inputs
                QVERIFY2(action.value("inputs").toArray().isEmpty(), qPrintable(QJsonDocument(action).toJson()));
        }
        QCOMPARE(takes, 1);
        QVERIFY2(fugue({"canvas", "actions"}).out.contains("selection: none, --point or --box, makes a selection"), "the plain text says so");
    }

    // --set reaches no canvas, revision, selection or rectangle of the Region, nor the Write's canvas: another canvas is never written.
    void setCannotPointTheActionAtAnotherCanvas() {
        const QString id = canvas(), other = canvas();
        const QString fill = write("fill.fugue", kFill);
        for (const QString &set : {"region.canvas=" + other, QString("region.revision=head"), QString("region.selection=x"), QString("region.x=3"), QString("region.width=3"),
                                   QString(R"(write.canvas={"from":"region.canvas"})")}) {
            const Outcome out = fugue({"canvas", "act", id, fill, "--rect", "0,0,16,16", "--prompt", "x", "--set", set, "--wait", "--json"});
            QVERIFY2(out.errorCode() == "act_refused" && out.error().value("message").toString().contains("cannot be set"), qPrintable(set + ": " + out.out));
        }
        QByteArray aimed = kFill;
        aimed.replace("{\"role\": \"prompt\", \"targets\": [\"said.text\"], \"optional\": true}",
                      "{\"name\": \"style\", \"targets\": [\"region.canvas\"], \"default\": \"" + other.toUtf8() + "\"}");
        QVERIFY(aimed.contains("style"));
        QCOMPARE(fugue({"canvas", "act", id, write("aimed.fugue", aimed), "--rect", "0,0,16,16", "--wait", "--json"}).errorCode(), QString("action_invalid"));
        QCOMPARE(fugue({"canvas", "log", other, "--json"}).data().value("revisions").toArray().size(), 1);
        QCOMPARE(fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray().size(), 1);
    }

    // What cannot run says why, in words, with a coded error and a failing exit status.
    void whatCannotRunSaysWhy() {
        const QString id = canvas();
        const Outcome models = fugue({"canvas", "act", id, "generative-fill", "--rect", "0,0,32,32", "--prompt", "x", "--json"});
        QCOMPARE(models.exitCode, 1);
        QCOMPARE(models.errorCode(), QString("model_missing"));
        QVERIFY(models.error().value("message").toString().contains(".gguf"));
        QVERIFY(models.error().value("hint").toString().contains("fugue model get generative-fill"));
        addPackTemplate();
        const Outcome pack = fugue({"canvas", "act", id, "pack-action", "--layer", "0", "--json"});
        QCOMPARE(pack.exitCode, 1);
        QCOMPARE(pack.errorCode(), QString("pack_missing"));
        QVERIFY(pack.error().value("message").toString().contains("Remove Background pack"));
        const Outcome plain = fugue({"canvas", "act", id, "generative-fill", "--rect", "0,0,32,32", "--prompt", "x"});
        QVERIFY(plain.err.contains("not on this computer"));
        QCOMPARE(fugue({"canvas", "layer", "list", id, "--json"}).data().value("layers").toArray().size(), 1); // nothing changed
        QCOMPARE(fugue({"canvas", "log", id, "--json"}).data().value("revisions").toArray().size(), 1);
        // The words of the bar for what the person left out.
        const QString fill = write("fill.fugue", kFill);
        const Outcome nothing = fugue({"canvas", "act", id, fill, "--json"});
        QCOMPARE(nothing.errorCode(), QString("act_refused"));
        QVERIFY(nothing.error().value("message").toString().contains("Select an area first"));
        QCOMPARE(fugue({"canvas", "act", "canvas-nope", fill, "--rect", "0,0,8,8", "--json"}).errorCode(), QString("canvas_not_found"));
    }

    void anUnknownActionListsTheKnownOnes() {
        const Outcome out = fugue({"canvas", "act", canvas(), "nonesuch", "--json"});
        QCOMPARE(out.exitCode, 1);
        QCOMPARE(out.errorCode(), QString("file_not_found"));
        const QJsonArray valid = out.error().value("valid").toArray();
        QVERIFY2(valid.contains("generative-fill") && valid.contains("upscale"), out.out);
        QVERIFY(fugue({"canvas", "act", canvas(), "nonesuch"}).err.contains("generative-fill"));
    }

    void badArgumentsAreUsageErrors() {
        const QString id = canvas();
        const QString fill = write("fill.fugue", kFill);
        const QString grow = write("grow.fugue", kGrow);
        for (const QStringList &args : QList<QStringList>{{"--rect", "1,2,3"}, {"--rect", "1,2,0,5"}, {"--count", "9"}, {"--seed", "-1"}, {"--set", "steps"},
                                                           {"--set", "nonesuch=1"}, {"--set", "seed=1"}, {"--expand", "left"}, {"--rect", "0,0,8,8", "--selection", "x.png"}}) {
            const Outcome out = fugue(QStringList{"canvas", "act", id, fill} + args + QStringList{"--json"});
            QVERIFY2(out.errorCode() == "usage", qPrintable(args.join(' ') + ": " + out.out));
        }
        QCOMPARE(fugue({"canvas", "act", id, grow, "--expand", "right", "--percent", "40", "--json"}).errorCode(), QString("usage"));
        QCOMPARE(fugue({"canvas", "act", id, grow, "--expand", "right", "--percent", "25", "--pixels", "16", "--json"}).errorCode(), QString("usage"));
        QCOMPARE(fugue({"canvas", "act", id, "--json"}).errorCode(), QString("usage")); // an action is missing
        QCOMPARE(fugue({"canvas", "act", id, grow, "--expand", "up", "--json"}).errorCode(), QString("act_refused"));
        QCOMPARE(fugue({"canvas", "act", id, write("nosd.fugue", kGrow), "--count", "2", "--expand", "left", "--json"}).errorCode(), QString("usage")); // no seed
    }
};

FUGUE_TEST_MAIN(TestCliCanvasAct, QCoreApplication)
#include "test_cli_canvas_act.moc"
