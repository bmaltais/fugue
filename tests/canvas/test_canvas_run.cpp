// Runs from the canvas (#19, spec 9.8, 10.3, 12.4, 12.7).
//
// Seam: the real window (Main.qml, offscreen) with CanvasRuns and RunService as main() makes
// them, keys pressed on the window, and what the nodes show read from the canvas model's
// roles (NodeList). The run thread's providers are one FakeProvider, driven from the test;
// every folder (runs, queue, lock, cache, thumbnails) is in the test's temporary folder.

#include <QBuffer>
#include <QClipboard>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QMimeData>
#include <QProcess>
#include <QTemporaryDir>
#include <QImage>
#include <QJsonDocument>
#include <QQmlComponent>
#include <QTimer>
#include <QUndoStack>
#include <QtTest>

#include <atomic>

#include "../test_paths.h"
#include "../window_grab.h"
#include "canvas/widget_edit.h"
#include "canvas_app.h"
#include "../disk_pack.h"
#include "../test_home_guard.h"
#include "engine/settings.h"
#include "engine/points_file.h"
#include "engine/fake_provider.h"
#include "engine/freeze.h"
#include "engine/media.h"
#include "engine/node_kernel.h"
#include "engine/pack_loader.h"
#include "engine/sandbox.h"
#include "engine/trust_store.h"
#include "engine/queue.h"
#include "engine/result_cache.h"
#include "engine/rw_lock.h"
#include "engine/embed.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/paths.h"
#include "engine/run_folder.h"
#include "run/canvas_runs.h"
#include "run/run_bar.h"
#include "../readme_shot.h"
#include "run/run_queue.h"
#include "run/run_service.h"
#include "../test_shard.h"

using namespace canvas_test;
using pack_fixture::writeSayPack;
using pack_fixture::writeToolsPack;
using fugue::CanvasRuns;
using fugue::FakeProvider;
using fugue::RunService;
using fugue::RunSetup;

namespace {

// Words into a Generate Image and a Preview of it; the same again inside a group.
const QByteArray kGraph = R"({
  "fugue": 1,
  "groups": {
    "local/gen": {
      "version": "1.0.0", "name": "Gen",
      "inputs": [{"name": "prompt", "targets": ["inner.prompt"]}],
      "outputs": [{"name": "image", "from": "inner.image"}],
      "nodes": {"inner": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"seed": 1}}}
    }
  },
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0",
            "inputs": {"prompt": {"from": "words.text"}, "seed": 5}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}},
    "grp": {"type": "local/gen", "version": "1.0.0", "inputs": {"prompt": {"from": "words.text"}}},
    "show2": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "grp.image"}}}
  }},
  "layout": {"nodes": {
    "words": {"pos": [0, 0]}, "gen": {"pos": [300, 0]}, "show": {"pos": [600, 0]},
    "grp": {"pos": [300, 700]}, "show2": {"pos": [600, 700]}
  }}
})";

// An Expression whose Number goes to a Preview, and one that nothing reads.
const QByteArray kFormula = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "calc": {"type": "fugue/expression", "version": "1.0.0", "inputs": {"formula": "a + b"}},
    "loose": {"type": "fugue/expression", "version": "1.0.0", "inputs": {"formula": "1 +"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "calc.number"}}}
  }},
  "layout": {"nodes": {"calc": {"pos": [0, 0]}, "show": {"pos": [300, 0]}, "loose": {"pos": [0, 300]}}}
})";

// A Generate Image, a Resize of it and a Preview of that: the middle one only repeats the picture before it.
const QByteArray kChain = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "words.text"}, "seed": 5}},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}, "width": 160, "height": 120}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "gen": {"pos": [300, 0]}, "rz": {"pos": [600, 0]}, "show": {"pos": [900, 0]}}}
})";

// Run from here (#701): a Generate Image, two Resizes of its picture, each shown by a Preview.
const QByteArray kBranches = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "words.text"}, "seed": 5}},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}, "width": 160, "height": 120}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}},
    "rz2": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}, "width": 80, "height": 60}},
    "show2": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz2.image"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "gen": {"pos": [300, 0]}, "rz": {"pos": [600, 0]}, "show": {"pos": [900, 0]},
                       "rz2": {"pos": [600, 300]}, "show2": {"pos": [900, 300]}}}
})";

// Run from here through groups that run twice: two instances of one group (`groups`, its definition) each into a Resize and a
// Preview, the first also into a Save Image (embedding the workflow and the run) in `folder`.
QByteArray twoInstances(const QString &folder, const QString &groups, const QString &layout = {}) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "g7": {"type": "local/gen", "version": "1.0.0", "inputs": {}},
    "g8": {"type": "local/gen", "version": "1.0.0", "inputs": {}},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "g7.image"}, "width": 160, "height": 120}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}},
    "save7": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "rz.image"}, "name": "held", "folder": "%1"}},
    "rz2": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "g8.image"}, "width": 80, "height": 60}},
    "show2": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz2.image"}}}
  }},
  "groups": {"local/gen": %2},
  "layout": {"nodes": {"g7": {"pos": [0, 0]}, "g8": {"pos": [0, 300]}, "rz": {"pos": [300, 0]}, "show": {"pos": [600, 0]},
                       "rz2": {"pos": [300, 300]}, "show2": {"pos": [600, 300]}}%3}
})").arg(folder, groups, layout).toUtf8();
}

// A Generate Image whose seed is Randomize, in the group.
const QString kRandomGroup = R"({"version": "1.0.0", "name": "Gen", "inputs": [], "outputs": [{"name": "image", "from": "gen.image"}],
    "nodes": {"gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat", "seed": {"auto": "random"}}}}})";
// The same with an Increment seed (10).
const QString kIncrementGroup = R"({"version": "1.0.0", "name": "Gen", "inputs": [], "outputs": [{"name": "image", "from": "gen.image"}],
    "nodes": {"gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat", "seed": 10}}}})";
const QString kIncrementLayout = R"(, "groups": {"local/gen": {"nodes": {"gen": {"increment": ["seed"]}}}})";
// Two levels: the seed is Randomize on an instance of an inner group, which exposes it to the Generate Image (`g7/inner/k`).
const QString kNestedGroup = R"({"version": "1.0.0", "name": "Gen", "inputs": [], "outputs": [{"name": "image", "from": "inner.image"}],
    "nodes": {"inner": {"type": "local/inner", "version": "1.0.0", "inputs": {"seed": {"auto": "random"}}}}},
  "local/inner": {"version": "1.0.0", "name": "Inner", "inputs": [{"name": "seed", "targets": ["k.seed"]}],
    "outputs": [{"name": "image", "from": "k.image"}],
    "nodes": {"k": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat"}}}})";

QByteArray png(int width, int height) {
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::darkCyan);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

// A node that makes a list of pictures (the files the test wrote), the way a mapped node's output is one (#785).
class ManyPictures : public fugue::NodeKernel {
public:
    // `count`, when given, is how many of the pictures it makes (a test changes it between runs).
    explicit ManyPictures(QList<QJsonObject> pictures, std::shared_ptr<std::atomic<int>> count = {})
        : m_pictures(std::move(pictures)), m_count(std::move(count)) {}
    fugue::Result<fugue::Values> run(const fugue::NodeContext &) override {
        QList<fugue::Value> items;
        const int wanted = m_count ? m_count->load() : int(m_pictures.size());
        for (const QJsonObject &picture : m_pictures.mid(0, wanted))
            items.append(fugue::Value(fugue::MediaHandle::fromJson(picture).value()));
        return fugue::Values{{"items", fugue::Value::list(items)}};
    }

private:
    QList<QJsonObject> m_pictures;
    std::shared_ptr<std::atomic<int>> m_count;
};

void addManyPicturesType(fugue::Registry &registry) {
    const fugue::Errors errors = registry.addManifest(QJsonDocument::fromJson(
        R"({"manifest": 1, "id": "fugue/many-pictures", "version": "1.0.0", "name": "Many pictures", "runtime": {"kind": "builtin"},
            "deterministic": false, "inputs": [], "outputs": [{"name": "items", "type": "image", "list": true}]})").object());
    Q_ASSERT(errors.isEmpty());
}

// Four pictures of different sizes in `dir`, as handles.
QList<QJsonObject> fourPictures(const QString &dir, int count = 4) {
    QList<QJsonObject> pictures;
    for (int i = 0; i < count; ++i) {
        QImage image(40 + 10 * i, 30, QImage::Format_RGB32);
        image.fill(QColor::fromHsv(i * 360 / count, 200, 220));
        const QString path = QStringLiteral("%1/picture-%2.png").arg(dir).arg(i);
        image.save(path, "PNG");
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            qFatal("cannot read %s", qPrintable(path));
        const QString hash = QStringLiteral("sha256:") + QString::fromLatin1(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex());
        pictures.append({{"type", "image"}, {"path", path}, {"hash", hash}, {"width", image.width()}, {"height", image.height()}, {"format", "png"}});
    }
    return pictures;
}

fugue::Description imageDescription() {
    fugue::OfferedModel model;
    model.handle = QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux"}};
    model.status = fugue::ModelStatus::Ready;
    fugue::CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    offer.models.append(model);
    fugue::Description description;
    description.engine = QStringLiteral("fake");
    description.capabilities.append(offer);
    return description;
}

// While set, a SlowProvider's describe() never answers: a paired host that takes its whole
// transfer timeout. Set and read on the test's thread and the run thread.
std::atomic<bool> g_describeHangs{false};
// How many times a SlowProvider has been asked to describe itself: a test waits on it to know which check is under way.
std::atomic<int> g_describes{0};

// A provider whose description takes a while, as a real one over HTTP does: checkGraph waits
// for it on an event loop of its own.
class SlowProvider : public FakeProvider {
public:
    using FakeProvider::FakeProvider;
    void describe(fugue::Reply<fugue::Description> reply) override {
        g_describes.fetch_add(1);
        if (g_describeHangs.load()) {
            m_unanswered.append(std::move(reply));
            return;
        }
        QTimer::singleShot(300, this, [this, reply = std::move(reply)]() mutable { FakeProvider::describe(std::move(reply)); });
    }
    // A cancel is answered from the event loop, as over HTTP, never inside the call.
    void cancel(const QString &job, fugue::Reply<QString> reply) override {
        QTimer::singleShot(0, this, [this, job, reply = std::move(reply)]() mutable { FakeProvider::cancel(job, std::move(reply)); });
    }

private:
    QList<fugue::Reply<fugue::Description>> m_unanswered;
};

// Until it goes, describe() hangs.
struct DescribeHangs {
    DescribeHangs() { g_describeHangs.store(true); }
    ~DescribeHangs() { g_describeHangs.store(false); }
};

// The window with its runs. The fake provider is made on the run thread, where providers
// live, and stays the same one for every run.
// A result with a blob of its own in the window's result store (`root`/results), and a limit of one byte for the window's next
// run (the settings file of this test's home, removed with the guard), so the run's end has something to evict.
struct TinyResultLimit {
    QString file = fugue::configDir() + "/settings.json";
    TinyResultLimit() {
        QDir().mkpath(fugue::configDir());
        QFile settings(file);
        if (!settings.open(QIODevice::WriteOnly))
            qFatal("cannot write %s", qPrintable(file));
        settings.write(R"({"cache_results_gb": 0.000000001})");
    }
    ~TinyResultLimit() { QFile::remove(file); }
    static QString seed(const QString &root) {
        const QByteArray bytes(64, 's');
        QDir().mkpath(root + "/seed");
        QFile blob(root + "/seed/latent.bin");
        if (!blob.open(QIODevice::WriteOnly))
            qFatal("cannot write the seed result");
        blob.write(bytes);
        blob.close();
        fugue::FileHashes hashes(root + "/seed-hashes.json");
        fugue::ResultCache cache(root + "/results");
        const QString key = fugue::sha256(bytes);
        const auto stored = cache.store(key, "fugue/fake",
                                        {{"latent", QJsonObject{{"data", "fugue/latent"}, {"path", root + "/seed/latent.bin"}, {"hash", key}}}},
                                        root + "/seed", fugue::UsedBy{"/w/seed.fugue", "s"}, hashes);
        if (!stored.ok())
            qFatal("cannot store the seed result");
        return key;
    }
};

struct RunApp {
    App app;
    std::shared_ptr<FakeProvider> fake;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;
    std::unique_ptr<fugue::RunBar> bar;
    std::unique_ptr<fugue::RunQueue> queue;

    // `address` makes the one provider instance an http service at that address ("Cloud"), off this machine when it is public (#404).
    // `extraTypes` and `extraKernels` add the test's own node types after the built-ins, to the window's registry and the run thread's.
    explicit RunApp(const QByteArray &graph, bool slow = false, const fugue::Description &offers = imageDescription(),
                    const Look &look = {}, const QString &address = {}, std::function<void(fugue::Registry &)> extraTypes = {},
                    std::function<void(fugue::Kernels &)> extraKernels = {})
        : app(load(graph), {}, look) {
        RunSetup setup;
        if (extraTypes)
            extraTypes(app.registry);
        // As main() fills it: the built-ins, then the test's own (XDG) packs folder.
        setup.addNodeTypes = [extraTypes](fugue::Registry &registry) {
            fugue::nodes::addBuiltinNodeTypes(registry);
            fugue::loadInstalledPacks(registry);
            if (extraTypes)
                extraTypes(registry);
        };
        setup.addKernels = [extraKernels](fugue::Kernels &kernels) {
            fugue::nodes::addBuiltinKernels(kernels);
            if (extraKernels)
                extraKernels(kernels);
        };
        auto *self = this;
        setup.registerProviders = [self, slow, offers, address](fugue::Registry &registry) {
            if (!self->fake)
                self->fake = slow ? std::make_shared<SlowProvider>(offers)
                                  : std::make_shared<FakeProvider>(offers);
            fugue::ProviderInstance instance;
            instance.name = address.isEmpty() ? QStringLiteral("This machine") : QStringLiteral("Cloud");
            instance.type = address.isEmpty() ? QStringLiteral("fake") : QStringLiteral("http");
            instance.address = address;
            return registry.setProviders({fugue::ProviderEntry{instance, self->fake}});
        };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.consentPath = root + "/remote-consent.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        app.runs = runs.get();
        // The run toolbar and the Queue area, as main() makes them, with the test's own folders.
        bar = std::make_unique<fugue::RunBar>(runs.get(), root + "/run-bar.json", &app.chrome);
        queue = std::make_unique<fugue::RunQueue>(fugue::RunQueuePaths{root + "/runs", root + "/queue", root + "/engine.lock"},
                                                  service.get());
        queue->setOpenUrl([self](const QUrl &url) { self->openedFolders << url; });
        app.runBar = bar.get();
        app.runQueue = queue.get();
    }
    QList<QUrl> openedFolders;
    ~RunApp() { close(); }
    // The window goes before the runs it shows, as in main(), which makes its engine last.
    // The test's folder stays until the RunApp goes.
    void close() {
        if (!service)
            return;
        qDeleteAll(app.engine.rootObjects());
        queue.reset();
        bar.reset();
        runs.reset();
        service.reset(); // stops the run thread before the fake goes
    }

    // One run to its end, the one image job it sends answered with a picture.
    bool runOnce() {
        QSignalSpy finished(runs.get(), &CanvasRuns::finished);
        const int before = int(jobs().size());
        app.commands.run("run.start");
        const bool made = QTest::qWaitFor([&] { return finished.size() == 1 || jobs().size() > before; });
        if (jobs().size() > before)
            onFake([&](FakeProvider &f) { f.finish(f.jobs().at(before), {{"image.png", png(320, 240)}}); });
        return made && QTest::qWaitFor([&] { return finished.size() == 1; });
    }

    QVariant role(const QString &node, int role) const {
        const NodeList *nodes = app.model.nodes();
        for (int row = 0; row < nodes->rowCount(); ++row)
            if (nodes->data(nodes->index(row), NodeList::NodeId).toString() == node)
                return nodes->data(nodes->index(row), role);
        return {};
    }
    QString state(const QString &node) const { return role(node, NodeList::RunState).toString(); }

    // The fake's jobs, read on the run thread where it lives.
    QStringList jobs() {
        QStringList list;
        service->onRunThread([&] { list = fake ? fake->jobs() : QStringList(); });
        return list;
    }
    void onFake(const std::function<void(FakeProvider &)> &call) {
        service->onRunThread([&] { call(*fake); });
    }
};

// Leaves a check of the window waiting on a describe() that never answers. A check asked
// and answered first (it replaces the one the open and the edit pause asked) is over, so
// this one is the one that hangs. With a run waiting for its turn a check is never applied
// (a run since it was asked knows better), so there the pause and the describe (300 ms each)
// are waited out.
void hangACheck(RunApp &r, bool runWaiting = false) {
    if (runWaiting) {
        QTest::qWait(700);
    } else {
        QSignalSpy applied(r.runs.get(), &fugue::CanvasRuns::checkApplied);
        r.runs->checkNow();
        QVERIFY(applied.wait(5000));
    }
    const DescribeHangs hangs;
    r.runs->checkNow();
    QTest::qWait(200); // the check is waiting on describe
}

} // namespace

const QByteArray kLoadImage = R"({
  "fugue": 1,
  "graph": {"nodes": {"src": {"type": "fugue/load-image", "version": "1.0.0"}}},
  "layout": {"nodes": {"src": {"pos": [100, 100]}}, "view": {"center": [300, 300], "zoom": 1}}
})";

// Generate Image into a Preview and a Save Image (into the test's folder), and a number shown.
QByteArray sinksGraph(const QString &folder) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "words.text"}, "seed": 5}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0",
             "inputs": {"image": {"from": "gen.image"}, "name": "cat", "folder": "%1", "embed": "none"}},
    "size": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 768}},
    "show-size": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "size.value"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "gen": {"pos": [300, 0]}, "show": {"pos": [600, 0]},
                       "save": {"pos": [600, 300]}, "size": {"pos": [0, 300]}, "show-size": {"pos": [300, 300]}},
             "view": {"center": [400, 300], "zoom": 0.6}}
})").arg(folder).toUtf8();
}

// A Load Video and a Load Audio into Save Video, Save Audio and a Preview of the clip; the files are
// made with ffmpeg (no media is committed) and the saves go into the test's folder.
QByteArray mediaGraph(const QString &clip, const QString &song, const QString &folder) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "clip": {"type": "fugue/load-video", "version": "1.0.0", "inputs": {"file": "%1"}},
    "song": {"type": "fugue/load-audio", "version": "1.0.0", "inputs": {"file": "%2"}},
    "save-clip": {"type": "fugue/save-video", "version": "1.0.0",
                  "inputs": {"video": {"from": "clip.video"}, "name": "fox", "format": "webm", "folder": "%3", "embed": "none"}},
    "save-song": {"type": "fugue/save-audio", "version": "1.0.0",
                  "inputs": {"audio": {"from": "song.audio"}, "name": "tune", "format": "flac", "folder": "%3", "embed": "none"}},
    "show-clip": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "clip.video"}}}
  }},
  "layout": {"nodes": {"clip": {"pos": [0, 0]}, "song": {"pos": [0, 400]}, "save-clip": {"pos": [300, 0]},
                       "save-song": {"pos": [300, 400]}, "show-clip": {"pos": [600, 0]}},
             "view": {"center": [400, 300], "zoom": 0.6}}
})").arg(clip, song, folder).toUtf8();
}

bool makeMedia(const QStringList &args) {
    QProcess ffmpeg;
    ffmpeg.start("ffmpeg", QStringList{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"} + args);
    return ffmpeg.waitForFinished(60000) && ffmpeg.exitCode() == 0;
}

// `graph` with a panel at `pos` showing the results of `nodes`.
QByteArray withResultPanel(const QByteArray &graph, const QStringList &nodes, QPointF pos) {
    QJsonObject document = QJsonDocument::fromJson(graph).object();
    const QJsonObject all = document.value("graph").toObject().value("nodes").toObject();
    QJsonArray items;
    for (const QString &node : nodes)
        items.append(QJsonObject{{"node", node}, {"type", all.value(node).toObject().value("type")}});
    QJsonObject layout = document.value("layout").toObject();
    layout.insert("panels", QJsonArray{QJsonObject{{"id", "p1"}, {"title", "Results"}, {"pos", QJsonArray{pos.x(), pos.y()}},
                                                   {"sections", QJsonArray{QJsonObject{{"items", items}}}}}});
    document.insert("layout", layout);
    return QJsonDocument(document).toJson();
}

class TestCanvasRun : public QObject {
    Q_OBJECT

    QTemporaryDir pictures;

private slots:
    void initTestCase() {
        // Pasted images go to <pictures>/Fugue/inputs (paths.h inputsDir).
        qputenv("XDG_PICTURES_DIR", pictures.path().toUtf8());
    }

    // Load Image shows its file before any run (spec 12.7): a paste puts the picture on the
    // node, undo takes it away again.
    void pastingIntoLoadImageShowsItsPictureAndUndoTakesItAway() {
        RunApp r(kLoadImage);
        QVERIFY(r.app.open());
        QCOMPARE(r.role("src", NodeList::Thumbnail).toString(), QString());
        r.app.model.select({"src"});
        QImage picture(64, 32, QImage::Format_RGB32);
        picture.fill(Qt::red);
        auto *data = new QMimeData;
        data->setImageData(picture);
        QGuiApplication::clipboard()->setMimeData(data);
        const qreal height = r.role("src", NodeList::Height).toReal();
        r.app.key(Qt::Key_V, Qt::ControlModifier);
        QTRY_VERIFY(r.role("src", NodeList::Thumbnail).toString().startsWith("file://"));
        QCOMPARE(r.role("src", NodeList::ThumbnailInfo).toString(), QStringLiteral("64 \u00d7 32"));
        QVERIFY(r.role("src", NodeList::Height).toReal() > height); // the node grew to hold it
        QQuickItem *card = item(r.app.window->contentItem(), "node-src");
        QVERIFY(card);
        QTRY_VERIFY(item(card, "thumbnail") && item(card, "thumbnail")->property("active").toBool());

        r.app.key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(r.role("src", NodeList::Thumbnail).toString(), QString());
        QTRY_COMPARE(r.role("src", NodeList::Height).toReal(), height);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A control panel (4.5.2) shows a Load Image's file though its card was never in view: the preview is made for a node
    // that was asked for, and the panel asks. Again after the node is deleted and brought back.
    void aPanelShowsThePictureOfALoadImageOffScreen() {
        QImage picture(64, 32, QImage::Format_RGB32);
        picture.fill(Qt::red);
        const QString file = pictures.filePath("far.png");
        QVERIFY(picture.save(file));
        const QByteArray graph = QStringLiteral(R"({"fugue": 1,
  "graph": {"nodes": {"far": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}}}},
  "layout": {"nodes": {"far": {"pos": [9000, 9000]}}, "view": {"center": [300, 300], "zoom": 1}}})").arg(file).toUtf8();
        RunApp r(withResultPanel(graph, {"far"}, {200, 100}));
        QVERIFY(r.app.open());
        const auto shown = [&] {
            QQuickItem *entry = item(r.app.window->contentItem(), "controlPanelItem-far-result");
            return entry ? item(entry, "controlPanelThumbnail") : nullptr;
        };
        QTRY_VERIFY(shown() && shown()->property("source").toUrl().isLocalFile());
        QCOMPARE(shown()->property("info").toString(), QStringLiteral("64 × 32"));
        r.app.model.select({"far"});
        r.app.model.deleteSelection();
        QTRY_VERIFY(!shown());
        r.app.model.undo();
        QTRY_VERIFY(shown() && shown()->property("source").toUrl().isLocalFile());
        // Another tab with a node of the same id: the panel asks again, for that tab's file.
        const QString other = pictures.filePath("other.png");
        QVERIFY(picture.copy(0, 0, 48, 32).save(other));
        r.app.workflows.openText(QString::fromUtf8(withResultPanel(graph, {"far"}, {200, 100}).replace(file.toUtf8(), other.toUtf8())));
        QTRY_VERIFY(shown() && shown()->property("info").toString() == QStringLiteral("48 \u00d7 32"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // And what a run makes, as the cards of the Previews do: a picture, which a double click opens large, and a number.
    void aPanelShowsWhatARunMade() {
        RunApp r(withResultPanel(sinksGraph(pictures.filePath("saved")), {"show", "show-size"}, {900, 0}));
        QVERIFY(r.app.open());
        r.app.window->resize(1600, 900);
        QVERIFY(r.runOnce());
        QQuickItem *content = r.app.window->contentItem();
        QQuickItem *show = item(content, "controlPanelItem-show-result");
        QQuickItem *size = item(content, "controlPanelItem-show-size-result");
        QVERIFY(show && size);
        QTRY_VERIFY(item(show, "controlPanelThumbnail"));
        QCOMPARE(item(show, "controlPanelThumbnail")->property("source").toString(), r.role("show", NodeList::Thumbnail).toString());
        QTRY_VERIFY(item(size, "controlPanelThumbnail"));
        QCOMPARE(item(size, "controlPanelThumbnail")->property("text").toString(), QStringLiteral("768"));
        QQuickItem *box = item(show, "controlPanelResultBox");
        r.app.model.reveal("save");
        QTest::qWait(100);
        QMetaObject::invokeMethod(r.app.canvas, "showPanel",
                                  Q_ARG(QVariant, QVariant::fromValue(item(content, "controlPanel-p1"))));
        QTest::qWait(100);
        QTest::mouseDClick(r.app.window, Qt::LeftButton, {}, box->mapToScene(QPointF(box->width() / 2, box->height() / 2)).toPoint());
        QTRY_VERIFY(r.app.window->findChild<QObject *>("imageDialog")
                    && r.app.window->findChild<QObject *>("imageDialog")->property("opened").toBool());
        QCOMPARE(r.app.window->findChild<QObject *>("imageDialog")->property("nodeId").toString(), QStringLiteral("show"));
        r.app.key(Qt::Key_Escape);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Node pictures (#263): Smart shows no picture on a node that only changes the one before it, and its thumbnail is
    // not made; the node's own Show picture brings it back (stored in the layout) and Hide picture takes one away; the
    // View > Picture commands set the mode.
    void aTransformShowsNoPictureUnderSmartAndAnOverrideOrTheModeBringsItBack() {
        RunApp r(kChain);
        QVERIFY(r.app.open());
        QSignalSpy events(r.service.get(), &RunService::event);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        const auto run = [&](int count) {
            r.app.key(Qt::Key_Return, Qt::ControlModifier);
            QTRY_COMPARE(finished.size(), count);
            QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        };
        const auto thumbnailsOf = [&](const QString &node) {
            QJsonObject found;
            for (const QList<QVariant> &args : events) {
                const QJsonObject e = args.at(1).toJsonObject();
                if (e.value("node").toString() == node && e.value("event").toString().startsWith("node.done"))
                    found = e.value("thumbnails").toObject();
            }
            return found;
        };
        const auto height = [&](const QString &node) { return r.role(node, NodeList::Height).toReal(); };
        const auto layoutPicture = [&](const QString &node) {
            return r.app.model.document().layout.value("nodes").toObject().value(node).toObject().value("picture").toString();
        };

        QTRY_VERIFY(r.app.commands.trigger("view.picture-smart"));
        QCOMPARE(r.app.model.pictureMode(), fugue::PictureMode::Smart);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(320, 240)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(r.role("gen", NodeList::Thumbnail).toString().startsWith("file://"));
        QVERIFY(r.role("show", NodeList::Thumbnail).toString().startsWith("file://"));
        QCOMPARE(r.role("rz", NodeList::Thumbnail).toString(), QString());
        QVERIFY(!thumbnailsOf("gen").isEmpty());
        QVERIFY(thumbnailsOf("rz").isEmpty()); // not made at all
        const qreal bare = height("rz");

        // Show picture: stored in the layout; the picture comes with the next run (a cached one is quick).
        r.app.model.select({"rz"});
        QVERIFY(r.app.commands.isEnabled("node.picture-show"));
        QVERIFY(!r.app.commands.isEnabled("node.picture-hide"));
        QVERIFY(!r.app.commands.isEnabled("node.picture-default"));
        QVERIFY(r.app.commands.trigger("node.picture-show"));
        QCOMPARE(layoutPicture("rz"), QString("show"));
        QVERIFY(!r.app.commands.isEnabled("node.picture-show"));
        QVERIFY(r.app.commands.isEnabled("node.picture-default"));
        run(2);
        QVERIFY(r.role("rz", NodeList::Thumbnail).toString().startsWith("file://"));
        QVERIFY(height("rz") > bare);

        // Hide picture on Generate Image: its picture goes at once, the node is shorter.
        const qreal tall = height("gen");
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.trigger("node.picture-hide"));
        QCOMPARE(layoutPicture("gen"), QString("hide"));
        QTRY_COMPARE(r.role("gen", NodeList::Thumbnail).toString(), QString());
        QVERIFY(height("gen") < tall);
        QVERIFY(r.app.commands.trigger("node.picture-default"));
        QVERIFY(layoutPicture("gen").isEmpty());
        QTRY_VERIFY(r.role("gen", NodeList::Thumbnail).toString().startsWith("file://")); // what it showed, back

        // Default again: Smart hides the transform's picture.
        r.app.model.select({"rz"});
        QVERIFY(r.app.commands.trigger("node.picture-default"));
        QTRY_COMPARE(r.role("rz", NodeList::Thumbnail).toString(), QString());
        QCOMPARE(height("rz"), bare);
        r.app.key(Qt::Key_Z, Qt::ControlModifier); // undo: one step
        QCOMPARE(layoutPicture("rz"), QString("show"));
        QTRY_VERIFY(r.role("rz", NodeList::Thumbnail).toString().startsWith("file://"));
        r.app.key(Qt::Key_Z, Qt::ControlModifier); // the step before: Generate Image's Default picture
        QCOMPARE(layoutPicture("gen"), QString("hide"));
        QTRY_COMPARE(r.role("gen", NodeList::Thumbnail).toString(), QString());
        r.app.key(Qt::Key_Y, Qt::ControlModifier);
        QTRY_VERIFY(r.role("gen", NodeList::Thumbnail).toString().startsWith("file://"));
        r.app.model.select({"rz"});
        QVERIFY(r.app.commands.trigger("node.picture-default"));
        QTRY_COMPARE(r.role("rz", NodeList::Thumbnail).toString(), QString());

        // View > Picture > All: the mode is the setting, and a run makes the pictures.
        QVERIFY(r.app.commands.trigger("view.picture-all"));
        QCOMPARE(r.app.model.pictureMode(), fugue::PictureMode::All);
        QCOMPARE(r.app.settings.pictureMode(), QString("all"));
        QVERIFY(r.app.commands.entry("view.picture-all").value("checked").toBool());
        QVERIFY(!r.app.commands.entry("view.picture-smart").value("checked").toBool());
        run(3);
        QVERIFY(r.role("rz", NodeList::Thumbnail).toString().startsWith("file://"));
        // Sinks and inputs only: a generator loses its picture too; the Preview keeps it.
        QVERIFY(r.app.commands.trigger("view.picture-sinks"));
        QTRY_COMPARE(r.role("gen", NodeList::Thumbnail).toString(), QString());
        QTRY_COMPARE(r.role("rz", NodeList::Thumbnail).toString(), QString());
        QVERIFY(r.role("show", NodeList::Thumbnail).toString().startsWith("file://"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A group that shows a picture keeps its "N nodes" footer under it, not over it.
    void aGroupsPictureLeavesRoomForItsFooter() {
        RunApp r(R"({
          "fugue": 1,
          "groups": {"local/pic": {
            "version": "1.0.0", "name": "Picture",
            "inputs": [{"name": "picture", "targets": ["load.file"]}],
            "outputs": [{"name": "image", "from": "size.image"}],
            "nodes": {"load": {"type": "fugue/load-image", "version": "1.0.0"},
                      "size": {"type": "fugue/resize-megapixels", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}}}}},
          "graph": {"nodes": {"grp": {"type": "local/pic", "version": "1.0.0"}}},
          "layout": {"nodes": {"grp": {"pos": [100, 100]}}, "view": {"center": [300, 300], "zoom": 1}}
        })");
        QVERIFY(r.app.open());
        const qreal bare = r.role("grp", NodeList::Height).toReal();
        // After a run the group shows its image output's picture (here set directly, as the look boards do).
        QImage picture(64, 32, QImage::Format_RGB32);
        picture.fill(Qt::red);
        QVERIFY(picture.save(QDir(QDir::tempPath()).filePath("fugue-footer-test.png")));
        r.app.model.setRunState("grp", {{"state", "cached"}, {"thumbnail", QUrl::fromLocalFile(QDir(QDir::tempPath()).filePath("fugue-footer-test.png")).toString()},
                                        {"thumbnailAspect", 0.5}, {"thumbnailInfo", "64 \u00d7 32"}});
        QTRY_VERIFY(r.role("grp", NodeList::Thumbnail).toString().startsWith("file://"));
        const QRectF slot = r.role("grp", NodeList::ThumbnailRect).toRectF();
        const qreal height = r.role("grp", NodeList::Height).toReal();
        QVERIFY(height > bare);
        // The footer row (drawn at the bottom) is wholly below the picture.
        QVERIFY2(slot.bottom() + r.app.model.rowHeight() <= height, qPrintable(QString("slot bottom %1, row %2, height %3").arg(slot.bottom()).arg(r.app.model.rowHeight()).arg(height)));
        // With the node footer (#758) under it, the group's row is drawn in the row the model reserved, between the picture and the band.
        for (const bool footer : {false, true}) {
            QVariantMap state{{"state", "cached"}, {"thumbnail", QUrl::fromLocalFile(QDir(QDir::tempPath()).filePath("fugue-footer-test.png")).toString()},
                              {"thumbnailAspect", 0.5}, {"thumbnailInfo", "64 \u00d7 32"}};
            if (footer)
                state.insert("footer", QStringList{"Cached", "6.2 s"});
            r.app.model.setRunState("grp", state);
            const qreal tall = r.role("grp", NodeList::Height).toReal();
            QCOMPARE(tall, height + (footer ? 3 * r.app.model.unit() : 0));
            QQuickItem *row = nullptr;
            QTRY_VERIFY((row = item(item(r.app.window->contentItem(), "node-grp"), "groupRow")) && row->height() > 0);
            QTRY_COMPARE(row->y() + row->height(), tall - (footer ? r.app.model.footerHeight() : r.app.model.padBottom()));
            QVERIFY(row->y() >= r.role("grp", NodeList::ThumbnailRect).toRectF().bottom() - 0.5);
        }
    }

    // A group that exposes a Load Image's file on its face shows that picture before any run, as a Load Image does,
    // in every picture mode; Hide picture takes it away and Show picture brings it back. After a run it shows the
    // image its group makes, and not when hidden.
    void aGroupExposingALoadImagesFileShowsThePicture() {
        RunApp r(R"({
          "fugue": 1,
          "groups": {"local/pic": {
            "version": "1.0.0", "name": "Picture",
            "inputs": [{"name": "picture", "targets": ["load.file"]}],
            "outputs": [{"name": "image", "from": "size.image"}],
            "nodes": {"load": {"type": "fugue/load-image", "version": "1.0.0"},
                      "size": {"type": "fugue/resize-megapixels", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}}}}},
          "graph": {"nodes": {"grp": {"type": "local/pic", "version": "1.0.0"},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "grp.image"}}}}},
          "layout": {"nodes": {"grp": {"pos": [100, 100]}, "show": {"pos": [500, 100]}}, "view": {"center": [300, 300], "zoom": 1}}
        })");
        QVERIFY(r.app.open());
        const QString file = r.app.dir.filePath("face.png");
        QImage picture(64, 32, QImage::Format_RGB32);
        picture.fill(Qt::red);
        QVERIFY(picture.save(file));
        QVERIFY(r.app.model.widgets()->setText("grp", "picture", file).isEmpty());
        const auto shown = [&] { return r.role("grp", NodeList::Thumbnail).toString().startsWith("file://"); };
        for (const char *mode : {"view.picture-smart", "view.picture-sinks", "view.picture-all"}) {
            QVERIFY(r.app.commands.trigger(mode));
            QTRY_VERIFY2(shown(), mode);
        }
        QVERIFY(r.app.commands.trigger("view.picture-smart"));
        r.app.model.select({"grp"});
        QVERIFY(r.app.commands.trigger("node.picture-hide"));
        QTRY_VERIFY(!shown());
        QVERIFY(r.app.commands.trigger("node.picture-show"));
        QTRY_VERIFY(shown());

        // A run: the picture is now what the group makes (the resized image), not the file's.
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QTRY_COMPARE(r.role("grp", NodeList::ThumbnailInfo).toString(), QStringLiteral("1456 \u00d7 720"));
        QVERIFY(r.app.commands.trigger("node.picture-hide"));
        QTRY_VERIFY(!shown());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The live-frame overlays showing (visible) under an item.
    static int overlays(QQuickItem *from) {
        int n = from->objectName() == "liveFrame" && from->isVisible() ? 1 : 0;
        for (QQuickItem *child : from->childItems())
            n += overlays(child);
        return n;
    }

    // A Sampler makes a latent, not a picture, yet its step previews (node.preview) show on its card while
    // it runs, at the top level and inside a group, and the group's own card shows its inside's preview.
    void aSamplersStepPreviewShowsOnItsCardAlsoInsideAGroup() {
        RunApp r(R"({
          "fugue": 1,
          "groups": {"local/s": {"version": "1.0.0", "name": "S", "inputs": [], "outputs": [],
            "nodes": {"inner": {"type": "fugue/sampler", "version": "1.2.0"}}}},
          "graph": {"nodes": {"top": {"type": "fugue/sampler", "version": "1.2.0"},
                              "grp": {"type": "local/s", "version": "1.0.0"}}},
          "layout": {"nodes": {"top": {"pos": [0, 0]}, "grp": {"pos": [400, 0]}}, "view": {"center": [300, 300], "zoom": 1}}
        })");
        QVERIFY(r.app.open());
        const QString file = r.app.dir.filePath("step.png");
        QVERIFY(QImage(64, 32, QImage::Format_RGB32).save(file));
        const QString run = r.runs->start();
        QVERIFY(!run.isEmpty());
        const auto preview = [&](const QString &node) {
            const QJsonObject thumbnail{{"url", QUrl::fromLocalFile(file).toString()}, {"width", 64}, {"height", 32}, {"source", file}};
            emit r.service->event(run, {{"event", "node.running"}, {"node", node}});
            emit r.service->event(run, {{"event", "node.preview"}, {"node", node}, {"thumbnails", QJsonObject{{"preview", thumbnail}}}});
        };
        const auto shown = [&](const QString &node) { return r.role(node, NodeList::Thumbnail).toString().startsWith("file://"); };
        preview("top");
        QTRY_VERIFY(shown("top"));
        QCOMPARE(overlays(r.app.window->contentItem()), 0); // the card has the slot: no overlay
        preview("grp/inner");
        QTRY_VERIFY(shown("grp"));
        QVERIFY(r.app.model.groups()->enterGroup("grp"));
        QTRY_VERIFY(shown("inner"));
        QQuickItem *card = item(r.app.window->contentItem(), "node-inner");
        QVERIFY(card);
        QTRY_VERIFY(item(card, "thumbnail") && item(card, "thumbnail")->property("active").toBool());
    }

    // The live frame shows even where the picture mode hides the node's picture (a Sampler in Sinks
    // mode, or inside a group) as an overlay beside the card, never in it (the card's size does not
    // change), and fades out when the node ends; the node's own Hide picture wins.
    void aLiveFrameShowsInSinksModeUntilTheNodeEnds() {
        RunApp r(R"({
          "fugue": 1,
          "groups": {"local/s": {"version": "1.0.0", "name": "S", "inputs": [], "outputs": [],
            "nodes": {"inner": {"type": "fugue/sampler", "version": "1.2.0"}}}},
          "graph": {"nodes": {"top": {"type": "fugue/sampler", "version": "1.2.0"},
                              "hid": {"type": "fugue/sampler", "version": "1.2.0"},
                              "grp": {"type": "local/s", "version": "1.0.0"}}},
          "layout": {"nodes": {"top": {"pos": [0, 0]}, "hid": {"pos": [0, 300], "picture": "hide"}, "grp": {"pos": [400, 0]}}, "view": {"center": [300, 300], "zoom": 1}}
        })");
        QVERIFY(r.app.open());
        QVERIFY(r.app.commands.trigger("view.picture-sinks"));
        const QString file = r.app.dir.filePath("step.png");
        QVERIFY(QImage(64, 32, QImage::Format_RGB32).save(file));
        const QString run = r.runs->start();
        QVERIFY(!run.isEmpty());
        // The events are the test's, checked at once: the real run fails soon (no model) and would end them.
        const auto shown = [&](const QString &node) { return r.role(node, NodeList::Thumbnail).toString().startsWith("file://"); };
        const auto event = [&](const char *kind, const QString &node, bool frame) {
            QJsonObject e{{"event", kind}, {"node", node}};
            if (frame)
                e.insert("thumbnails", QJsonObject{{"preview", QJsonObject{{"url", QUrl::fromLocalFile(file).toString()},
                                                                           {"width", 64}, {"height", 32}, {"source", file}}}});
            emit r.service->event(run, e);
        };
        for (const QString node : {"top", "hid", "grp/inner"})
            event("node.running", node, false);
        const qreal bare = r.role("top", NodeList::Height).toReal(); // running: its footer is there (#758)
        for (const QString node : {"top", "hid", "grp/inner"})
            event("node.preview", node, true);
        QCOMPARE(overlays(r.app.window->contentItem()), 2); // top and grp, not hid
        QVERIFY(!shown("top"));
        QVERIFY(!shown("grp"));
        QCOMPARE(r.role("top", NodeList::Height).toReal(), bare);
        for (const QString node : {"top", "hid", "grp/inner"})
            event("node.done", node, false);
        QTRY_COMPARE(overlays(r.app.window->contentItem()), 0);
        QCOMPARE(r.role("top", NodeList::Height).toReal(), bare);
    }

    // The answer a text node writes shows in the same overlay (#837), also on the card of the group it is in: its end, as plain text, with
    // the card's layout as it was; "Thinking…" while there is none; gone when the node ends. FUGUE_SHOT_DIR=<dir>: pictures.
    void aTextNodesAnswerShowsUnderItsCardWhileItIsWritten() {
        RunApp r(R"({
          "fugue": 1,
          "groups": {"local/s": {"version": "1.0.0", "name": "Write", "inputs": [], "outputs": [],
            "nodes": {"inner": {"type": "fugue/text-generate", "version": "1.0.0", "inputs": {"prompt": "fox"}}}}},
          "graph": {"nodes": {"gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat", "seed": 5}},
                              "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}},
                              "top": {"type": "fugue/text-generate", "version": "1.0.0", "inputs": {"prompt": "fox"}},
                              "hid": {"type": "fugue/text-generate", "version": "1.0.0", "inputs": {"prompt": "fox"}},
                              "grp": {"type": "local/s", "version": "1.0.0"}}},
          "layout": {"nodes": {"top": {"pos": [0, 0]}, "hid": {"pos": [400, 0], "picture": "hide"}, "grp": {"pos": [800, 0]}, "gen": {"pos": [0, 500]}, "show": {"pos": [400, 500]}}, "view": {"center": [420, 300], "zoom": 0.85}}
        })", false, imageDescription(), qEnvironmentVariableIsSet("FUGUE_SHOT_THEME") ? Look{qEnvironmentVariable("FUGUE_SHOT_THEME"), 12} : Look{});
        QVERIFY(r.app.open());
        const QString run = r.runs->start();
        QVERIFY(!run.isEmpty());
        QTRY_COMPARE(r.jobs().size(), 1); // the run goes on (its one job waits for the test); the text nodes' events are the test's
        const auto event = [&](const char *kind, const QString &node, QJsonObject more = {}) {
            more.insert("event", kind);
            more.insert("node", node);
            emit r.service->event(run, more);
        };
        for (const QString node : {"top", "hid", "grp/inner"})
            event("node.running", node);
        const qreal bare = r.role("top", NodeList::Height).toReal();
        event("node.text", "top", {{"text", "<b>Once</b> upon "}});
        event("node.text", "hid", {{"text", "hidden"}});
        event("node.text", "grp/inner", {{"text", ""}, {"stage", "thinking"}});
        QTRY_COMPARE(overlays(r.app.window->contentItem()), 2); // top and grp, not hid
        QCOMPARE(r.role("top", NodeList::LiveText).toString(), QStringLiteral("<b>Once</b> upon "));
        QCOMPARE(r.role("grp", NodeList::LiveStage).toString(), QStringLiteral("thinking"));
        QCOMPARE(r.role("hid", NodeList::LiveText).toString(), QString());
        QCOMPARE(r.role("top", NodeList::Height).toReal(), bare);
        QPointer<QQuickItem> words = item(r.app.window->contentItem(), "liveWords");
        QVERIFY(words);
        QCOMPARE(words->property("textFormat").toInt(), 0); // Text.PlainText: a model's markup is its words
        // Words that are taken back go from the screen at once, with nothing to say in their place yet.
        event("node.text", "top", {{"text", ""}, {"reset", true}});
        QTRY_COMPARE(r.role("top", NodeList::LiveText).toString(), QString());
        QVERIFY(!words || words->property("text").toString().isEmpty()); // (it may have faded out by now)
        for (int i = 0; i < 200; ++i)
            event("node.text", "top", {{"text", "a time there was a fox. "}});
        QTRY_VERIFY(r.role("top", NodeList::LiveText).toString().endsWith("fox. "));
        QVERIFY(r.role("top", NodeList::LiveText).toString().size() <= 1200); // what is laid out ten times a second stays small
        if (const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR"); !out.isEmpty()) {
            QTest::qWait(300);
            QVERIFY(r.app.window->grabWindow().save(out + "/canvas-live-text" + qEnvironmentVariable("FUGUE_SHOT_TAG") + ".png"));
        }
        for (const QString node : {"top", "hid", "grp/inner"})
            event("node.done", node);
        QTRY_COMPARE(overlays(r.app.window->contentItem()), 0);
        QCOMPARE(r.role("top", NodeList::LiveText).toString(), QString());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The service makes a thumbnail for a live frame of a node whose picture is hidden (the key of the live
    // preview in Sinks mode), and none for its result.
    void aHiddenPicturesLiveFrameGetsAThumbnailButItsResultDoesNot() {
        RunApp r(kChain);
        QVERIFY(r.app.open());
        QVERIFY(r.app.commands.trigger("view.picture-sinks"));
        QSignalSpy events(r.service.get(), &RunService::event);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.preview(f.jobs().at(0), png(64, 32)); });
        const auto thumbnails = [&](const char *kind) {
            for (const QList<QVariant> &args : events) {
                const QJsonObject e = args.at(1).toJsonObject();
                if (e.value("node").toString() == "gen" && e.value("event").toString() == kind)
                    return e.value("thumbnails").toObject();
            }
            return QJsonObject{{"none", true}};
        };
        QTRY_VERIFY(!thumbnails("node.preview").contains("none"));
        QVERIFY(!thumbnails("node.preview").value("preview").toObject().isEmpty());
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(320, 240)}}); });
        QTRY_VERIFY(!thumbnails("node.done").contains("none"));
        QVERIFY(thumbnails("node.done").isEmpty());
    }

    // A node nothing can serve says so before any run, and how to fix it (8.5); a run that
    // reaches it fails with the same words.
    void aNodeNoProviderCanServeShowsWhatIsMissing() {
        RunApp r(kGraph, false, fugue::Description{});
        QVERIFY(r.app.open());
        QTRY_VERIFY(r.role("gen", NodeList::Notice).toString().contains("Nothing can serve image.generate right now."));
        QVERIFY(r.role("gen", NodeList::Notice).toString().contains("add a provider"));
        QVERIFY(r.role("words", NodeList::Notice).toString().isEmpty());
        QQuickItem *card = item(r.app.window->contentItem(), "node-gen");
        QVERIFY(card);
        QTRY_VERIFY(item(card, "noticeChip") && item(card, "noticeChip")->isVisible());

        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.state("gen"), QString("error"));
        QVERIFY(r.role("gen", NodeList::Error).toString().contains("add a provider"));
        QVERIFY(!item(card, "noticeChip")->isVisible()); // the error chip says it now
        QCOMPARE(r.role("gen", NodeList::Notice).toString(), QString());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A click on a node's error chip (4.7) opens the run pill's error list and brings the node
    // to the middle of the view, selected, as a click on its row in the list does.
    void aClickOnAnErrorChipListsTheErrorsAndShowsTheNode() {
        RunApp r(kGraph, false, fugue::Description{});
        QVERIFY(r.app.open());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.state("gen"), QString("error"));
        r.app.model.select({"words"});
        QQuickItem *card = item(r.app.window->contentItem(), "node-gen");
        QVERIFY(card);
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = item(card, "errorChip")) && chip->isVisible());
        QQuickItem *list = item(r.app.window->contentItem(), "runErrors");
        QVERIFY(!list || !list->isVisible());
        const QPointF before = r.app.pan();

        QTest::mouseClick(r.app.window, Qt::LeftButton, {},
                          chip->mapToScene(QPointF(chip->width() / 2, chip->height() / 2)).toPoint());
        QTRY_VERIFY((list = item(r.app.window->contentItem(), "runErrors")) && list->isVisible());
        QCOMPARE(r.app.model.selectedIds(), QStringList{"gen"});
        QVERIFY(r.app.pan() != before);
        // The node's header is in the middle of the canvas now.
        const QPointF header = r.app.model.position("gen") + QPointF(30 * r.app.model.unit(), 10 * r.app.model.unit());
        const QPoint middle = r.app.at(r.app.canvas->width() / 2, r.app.canvas->height() / 2);
        QVERIFY2((r.app.screen(header.x(), header.y()) - middle).manhattanLength() <= 2,
                 qPrintable(QStringLiteral("%1,%2").arg(r.app.screen(header.x(), header.y()).x()).arg(middle.x())));
        QCOMPARE(r.app.model.undoStack()->count(), 0); // showing is not an edit
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The chip hangs below its card, over whatever lies there: under a card drawn on top of it it takes nothing (no tap, no tip, no
    // child), over a card drawn below it it still does (#922).
    void anErrorChipIsMetOnlyWhereNoCardLiesOverIt() {
        RunApp r(kGraph, false, fugue::Description{});
        QVERIFY(r.app.open());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.state("gen"), QString("error"));
        QQuickItem *card = item(r.app.window->contentItem(), "node-gen");
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = item(card, "errorChip")) && chip->isVisible());
        QVERIFY(chip->clip()); // so its mask reaches its children
        const QPointF inChip(chip->width() / 2, chip->height() / 2);
        const QPoint at = chip->mapToScene(inChip).toPoint();
        const QPointF world = QPointF(at - r.app.screen(0, 0)) / r.app.zoom();
        QVERIFY(chip->contains(inChip));
        QQuickItem *list = nullptr;
        const auto listShown = [&] { return (list = item(r.app.window->contentItem(), "runErrors")) && list->isVisible(); };

        const auto bring = [&](const QString &id) { // the card `id` over the chip's centre, on top
            QQuickItem *other = item(r.app.window->contentItem(), "node-" + id.toUtf8());
            const QPointF now = QPointF(other->mapToScene(QPointF(other->width() / 2, other->height() / 2)) - QPointF(r.app.screen(0, 0))) / r.app.zoom();
            r.app.model.beginMove(id);
            r.app.model.moveBy(world.x() - now.x(), world.y() - now.y());
            r.app.model.endMove();
            QTRY_COMPARE(r.app.model.nodeAt(world.x(), world.y()), id);
        };
        bring("words");
        QVERIFY(!chip->contains(inChip));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, at);
        QTest::qWait(30);
        QVERIFY(!listShown());
        // The chip's card brought to the front again: the chip is live over the other one.
        QVERIFY(!r.app.model.drawnAbove("gen", "words"));
        r.app.model.select({"gen"});
        QTRY_VERIFY(r.app.model.drawnAbove("gen", "words"));
        QCOMPARE(r.app.model.nodeAt(world.x(), world.y()), QStringLiteral("words")); // the chip is outside its card: this one is under it
        QTRY_VERIFY(chip->contains(inChip));
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, at);
        QTRY_VERIFY(listShown());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The run's state of `node` in run `run` of this window, from its run folder.
    static QJsonObject ranNode(const RunApp &r, const QString &run, const QString &node, QString *status = nullptr) {
        const fugue::Result<fugue::RunFolder> folder = fugue::RunFolder::open(r.app.dir.path() + "/runs", run);
        if (!folder.ok())
            return {};
        if (status)
            *status = folder->state().value("status").toString();
        return folder->state().value("nodes").toObject().value(node).toObject();
    }

    // A saved workflow keeps its images in `inputs` beside it under relative paths (Appendix A),
    // so its folder can move or be shared: reopened from where it went, it runs on the same
    // images with the same keys, shows them before the run, and is not changed by opening.
    void aSavedWorkflowsFolderMovesWithItsImages() {
        const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {"src": {"type": "fugue/load-image", "version": "1.0.0"},
                      "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "src.image"}}}}},
  "layout": {"nodes": {"src": {"pos": [100, 100]}, "show": {"pos": [400, 100]}}, "view": {"center": [300, 300], "zoom": 1}}
})";
        QTemporaryDir place;
        QVERIFY(QDir().mkpath(place.filePath("first")));
        QString key;
        QString name;
        {
            RunApp r(graph);
            QVERIFY(r.app.open());
            r.app.model.select({"src"});
            auto *data = new QMimeData;
            data->setData("image/png", png(20, 10));
            QGuiApplication::clipboard()->setMimeData(data);
            r.app.key(Qt::Key_V, Qt::ControlModifier);
            QVERIFY(r.app.workflows.saveAs(place.filePath("first/flow.fugue")));
            const QString file = r.app.model.document().graph.nodes.value("src").inputs.value("file").literal().toString();
            QVERIFY2(file.startsWith("inputs/") && !file.contains(place.path()), qPrintable(file));
            name = file.mid(7);
            QVERIFY(QFileInfo(place.filePath("first/inputs/" + name)).isFile());

            QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
            r.app.key(Qt::Key_Return, Qt::ControlModifier);
            QTRY_COMPARE(finished.size(), 1);
            QString status;
            key = ranNode(r, finished.first().at(0).toString(), "src", &status).value("key").toString();
            QCOMPARE(status, QString("ok"));
            QVERIFY(!key.isEmpty());
        }
        QFile saved(place.filePath("first/flow.fugue"));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QByteArray bytes = saved.readAll();
        saved.close();
        QVERIFY(QDir(place.path()).rename("first", "moved"));

        RunApp r(kLoadImage); // a node of the same id in the tab it opens beside
        QVERIFY(r.app.open());
        QVERIFY(r.app.workflows.openPath(place.filePath("moved/flow.fugue")));
        QCOMPARE(r.app.model.document().graph.nodes.value("src").inputs.value("file").literal().toString(), "inputs/" + name);
        QVERIFY(!r.app.workflows.unsaved());
        // Its picture shows before any run, from the moved folder.
        QTRY_VERIFY(r.role("src", NodeList::Thumbnail).toString().startsWith("file://"));
        QCOMPARE(r.role("src", NodeList::ThumbnailInfo).toString(), QStringLiteral("20 × 10"));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QString status;
        QCOMPARE(ranNode(r, finished.first().at(0).toString(), "src", &status).value("key").toString(), key);
        QCOMPARE(status, QString("ok"));
        QVERIFY(r.app.runs->errors().isEmpty());
        // Saving it where it is now writes the same bytes: nothing was made absolute.
        QVERIFY(r.app.workflows.save());
        QFile again(place.filePath("moved/flow.fugue"));
        QVERIFY(again.open(QIODevice::ReadOnly));
        QCOMPARE(again.readAll(), bytes);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // An unsaved workflow has no folder: a relative file is an error before a run, and the run
    // says why.
    void aRelativeFileInAnUnsavedWorkflowSaysWhy() {
        RunApp r(kLoadImage);
        QVERIFY(r.app.open());
        r.app.workflows.newWorkflow();
        QVERIFY(r.app.workflows.openText(QString::fromUtf8(R"({"fugue": 1, "graph": {"nodes": {
            "src": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "inputs/a.png"}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "src.image"}}}}}})")));
        QTRY_COMPARE(r.state("src"), QStringLiteral("error"));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("src"), QStringLiteral("error"));
        QVERIFY2(r.role("src", NodeList::Error).toString().contains("not saved"), qPrintable(r.role("src", NodeList::Error).toString()));
    }

    // A file that is not there shows a quiet placeholder, not an error.
    void aMissingFileShowsAPlaceholder() {
        RunApp r(kLoadImage);
        QVERIFY(r.app.open());
        QVERIFY(r.app.model.widgets()->setText("src", "file", r.app.dir.filePath("gone.png")).isEmpty());
        QTRY_COMPARE(r.role("src", NodeList::ThumbnailText).toString(), QStringLiteral("File not found"));
        QVERIFY(r.role("src", NodeList::ThumbnailDim).toBool());
        QVERIFY(r.app.warnings.isEmpty());
    }

    // Save Video, Save Audio and a Preview of a video show a player in the slot (#116): the label
    // before a run, the result's file and kind after, a bar with the play button, the time and, for
    // a video, the button that opens the large view, which plays the same file.
    void saveVideoSaveAudioAndPreviewShowAPlayerOnTheirFace() {
        QTemporaryDir out;
        const QString clip = out.filePath("in.webm"), song = out.filePath("in.wav");
        QVERIFY(makeMedia({"-f", "lavfi", "-i", "testsrc=size=96x64:rate=12:duration=2", "-c:v", "libvpx", clip}));
        QVERIFY(makeMedia({"-f", "lavfi", "-i", "sine=frequency=440:sample_rate=22050:duration=2", song}));
        RunApp r(mediaGraph(clip, song, out.filePath("saved")));
        QVERIFY(r.app.open());
        QCOMPARE(r.role("save-clip", NodeList::ThumbnailText).toString(), QStringLiteral("No result yet"));
        QVERIFY(r.role("save-clip", NodeList::Media).toMap().isEmpty());

        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));

        const QVariantMap saved = r.role("save-clip", NodeList::Media).toMap();
        QCOMPARE(saved.value("type").toString(), QStringLiteral("video"));
        QCOMPARE(saved.value("file").toString(), QStringLiteral("fox.webm"));
        QCOMPARE(QUrl(saved.value("url").toString()).toLocalFile(), out.filePath("saved/fox.webm"));
        QCOMPARE(r.role("save-clip", NodeList::ThumbnailText).toString(), QStringLiteral("Video \u00b7 0:02"));
        const QVariantMap sound = r.role("save-song", NodeList::Media).toMap();
        QCOMPARE(sound.value("type").toString(), QStringLiteral("audio"));
        QCOMPARE(sound.value("file").toString(), QStringLiteral("tune.flac"));
        // A Preview of the clip plays the clip itself, and names no file.
        const QVariantMap shown = r.role("show-clip", NodeList::Media).toMap();
        QCOMPARE(QUrl(shown.value("url").toString()).toLocalFile(), clip);
        QVERIFY(shown.value("file").toString().isEmpty());
        // A sound's slot is a bar, not a picture.
        const QRectF slot = r.role("save-song", NodeList::ThumbnailRect).toRectF();
        QVERIFY(slot.width() > 0 && slot.height() < 0.3 * slot.width());

        QQuickItem *card = item(r.app.window->contentItem(), "node-save-clip");
        QVERIFY(card);
        QQuickItem *player = nullptr;
        QTRY_VERIFY((player = item(card, "mediaPlayer")));
        QCOMPARE(player->property("kind").toString(), QStringLiteral("video"));
        QTRY_VERIFY(player->property("duration").toReal() > 1500);
        // The play button starts it and pauses it; Space does the same once the player has the focus.
        QVERIFY(!player->property("playing").toBool());
        click(r, item(player, "mediaPlay"));
        QTRY_VERIFY(player->property("playing").toBool());
        click(r, item(player, "mediaPlay"));
        QTRY_VERIFY(!player->property("playing").toBool());
        player->forceActiveFocus();
        r.app.key(Qt::Key_Space);
        QTRY_VERIFY(player->property("playing").toBool());
        r.app.key(Qt::Key_Space);
        QTRY_VERIFY(!player->property("playing").toBool());
        QCOMPARE(item(player, "mediaTime")->property("text").toString(), QStringLiteral("0:00 / 0:02"));
        // Volume: Down and Up change it by a tenth, setting it above zero unmutes.
        QCOMPARE(player->property("volume").toReal(), 1.0);
        r.app.key(Qt::Key_Down);
        QTRY_COMPARE(player->property("volume").toReal(), 0.9);
        player->setProperty("muted", true);
        r.app.key(Qt::Key_Up);
        QTRY_COMPARE(player->property("volume").toReal(), 1.0);
        QVERIFY(!player->property("muted").toBool());
        // Another card over the mute button takes the wheel there: the volume it changes is not this player's (#929).
        {
            QQuickItem *mute = item(player, "mediaMute");
            const QPoint at = mute->mapToScene(QPointF(mute->width() / 2, mute->height() / 2)).toPoint();
            const QPointF world = QPointF(at - r.app.screen(0, 0)) / r.app.zoom();
            QQuickItem *over = item(r.app.window->contentItem(), "node-save-song");
            const QPointF by = world - over->mapToScene(QPointF(0, 0)).toPoint() / r.app.zoom() + QPointF(r.app.screen(0, 0)) / r.app.zoom()
                               - QPointF(over->width() / 2, over->height() / 2);
            r.app.model.beginMove("save-song");
            r.app.model.moveBy(by.x(), by.y());
            r.app.model.endMove();
            QTRY_COMPARE(r.app.model.nodeAt(world.x(), world.y()), QStringLiteral("save-song"));
            QWheelEvent wheel(QPointF(at), QPointF(r.app.window->mapToGlobal(at)), {}, QPoint(0, -120), Qt::NoButton, Qt::NoModifier,
                              Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(r.app.window, &wheel);
            QTest::qWait(30);
            QCOMPARE(player->property("volume").toReal(), 1.0);
            r.app.model.undoStack()->undo();
            QTRY_VERIFY(r.app.model.nodeAt(world.x(), world.y()) != QStringLiteral("save-song"));
            QCoreApplication::sendEvent(r.app.window, &wheel);
            QTRY_COMPARE(player->property("volume").toReal(), 0.95);
        }
        // Over the card's title the player takes nothing (a mask replaces an item's own bounds): a press there is the canvas's, so it
        // never reaches a widget of a card under it. The mute button does take it.
        {
            const auto sceneOf = [&](QQuickItem *it, QPointF in) { return it->mapToScene(in); };
            QVERIFY(!r.app.model.takesPointer(card, sceneOf(card, QPointF(card->width() / 2, 4))));
            QQuickItem *mute = item(player, "mediaMute");
            QVERIFY(r.app.model.takesPointer(card, sceneOf(mute, QPointF(mute->width() / 2, mute->height() / 2))));
        }
        QVERIFY(item(player, "mediaExpand")->isVisible());
        QQuickItem *songPlayer = item(item(r.app.window->contentItem(), "node-save-song"), "mediaPlayer");
        QVERIFY(songPlayer);
        QCOMPARE(songPlayer->property("kind").toString(), QStringLiteral("audio"));
        QVERIFY(!item(songPlayer, "mediaExpand")->isVisible());

        // The expand button opens the large view on the same file, with no zoom buttons; closing stops it.
        click(r, item(player, "mediaExpand"));
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = named(r, "mediaViewer")));
        QTRY_COMPARE(QUrl(dialog->property("source").toString()).toLocalFile(), out.filePath("saved/fox.webm"));
        QTRY_VERIFY(dialog->property("playing").toBool()); // it starts at once
        QVERIFY(!named(r, "mediaZoom-fit")->isVisible());
        QVERIFY(named(r, "mediaClose")->isVisible());
        click(r, named(r, "mediaClose"));
        QTRY_VERIFY(dialog->property("source").toString().isEmpty());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Preview and Save Image show a dimmed "No result yet" before a run, then the image (Save:
    // with the file it wrote); a Preview of a number shows the number.
    void previewAndSaveImageShowTheirResultInTheSlot() {
        QTemporaryDir out;
        RunApp r(sinksGraph(out.path()));
        QVERIFY(r.app.open());
        QCOMPARE(r.role("show", NodeList::ThumbnailText).toString(), QStringLiteral("No result yet"));
        QVERIFY(r.role("show", NodeList::ThumbnailDim).toBool());
        QCOMPARE(r.role("save", NodeList::ThumbnailText).toString(), QStringLiteral("No result yet"));

        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        QVERIFY(!r.role("show", NodeList::Thumbnail).toString().isEmpty()); // the slot stays during the run
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(320, 240)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        QVERIFY(r.role("show", NodeList::Thumbnail).toString().startsWith("file://"));
        QCOMPARE(r.role("show", NodeList::ThumbnailInfo).toString(), QStringLiteral("320 \u00d7 240")); // never a cache name
        QCOMPARE(r.role("show", NodeList::ThumbnailText).toString(), QString());
        QVERIFY(!r.role("show", NodeList::ThumbnailDim).toBool());
        QVERIFY(r.role("save", NodeList::Thumbnail).toString().startsWith("file://"));
        const QString info = r.role("save", NodeList::ThumbnailInfo).toString();
        QCOMPARE(info, QStringLiteral("320 \u00d7 240"));
        QVERIFY(r.role("save", NodeList::ThumbnailFile).toString().startsWith("cat"));
        QVERIFY(r.role("show", NodeList::ThumbnailFile).toString().isEmpty());
        QCOMPARE(r.role("show-size", NodeList::ThumbnailText).toString(), QStringLiteral("768"));
        QVERIFY(r.app.warnings.isEmpty());
    }


    // #715: a Preview fed a text shows its excerpt, and a double-click's text window has the whole text of that run (a Preview has no
    // output to take it from).
    void aPreviewOfATextHasItsWholeTextForTheTextWindow() {
        RunApp r(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a cat\nin the snow"}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "words.text"}}}
  }},
  "layout": {"nodes": {"words": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}, "view": {"center": [300, 100], "zoom": 1}}
})");
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!r.role("show", NodeList::ThumbnailText).toString().isEmpty());
        const QVariantMap result = r.app.model.resultText("show");
        QVERIFY(result.value("has").toBool());
        QCOMPARE(result.value("text").toString(), QString("a cat\nin the snow"));
        QCOMPARE(result.value("label").toString(), r.app.model.inputPort("show", "value").value("label").toString());
    }

    // 8.2, #404: a node routed to a service off this machine says so on its face; a run that would send data there asks first
    // (nothing is sent meanwhile); the question opens on No, so Enter and Escape cancel the run and Tab then Enter is Yes, which is kept for the next run.
    void aServiceOffThisMachineIsMarkedAndAsksBeforeAnythingIsSent() {
        RunApp r(kGraph, false, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.role("gen", NodeList::RunsOn).toString(), QStringLiteral("Cloud (api.example.com)"));
        QCOMPARE(r.role("words", NodeList::RunsOn).toString(), QString());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        QObject *ask = r.app.window->findChild<QObject *>("remoteConsentAsk");
        QVERIFY(ask);

        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        QTRY_VERIFY(ask->property("opened").toBool());
        const QVariantMap service = r.runs->remoteQuestion().value("services").toList().first().toMap();
        QCOMPARE(service.value("instance").toString(), QStringLiteral("Cloud"));
        QVERIFY(service.value("text").toString().contains("prompts"));
        QVERIFY(r.jobs().isEmpty());
        // The question opens on No: a stray Enter cancels the run and sends nothing.
        QTRY_VERIFY(ask->property("opened").toBool());
        r.app.key(Qt::Key_Return);
        QTRY_VERIFY(r.runs->remoteQuestion().isEmpty());
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY(r.jobs().isEmpty());

        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(ask->property("opened").toBool());
        r.app.key(Qt::Key_Escape); // No, by keys alone
        QTRY_VERIFY(r.runs->remoteQuestion().isEmpty());
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY(r.jobs().isEmpty());

        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(ask->property("opened").toBool());
        r.app.key(Qt::Key_Tab); // Yes takes Enter only once the focus is on it
        r.app.key(Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 1);
        QVERIFY(QFile::exists(r.app.dir.path() + "/remote-consent.json"));
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        r.app.key(Qt::Key_Return, Qt::ControlModifier); // remembered: no question this time
        QTRY_VERIFY(r.runs->busy());
        QVERIFY(r.runs->remoteQuestion().isEmpty());
        r.runs->cancel();
    }

    // #405: a node a person placed on a target that cannot run it refuses the run before it queues, naming the node and the target; nothing
    // is written for it and nothing is sent.
    void aPlacedNodeItsTargetCannotRunRefusesTheRunBeforeItQueues() {
        RunApp r(kGraph, false, fugue::Description{}, {}, "https://api.example.com/v1"); // "Cloud" offers nothing
        QVERIFY(r.app.open());
        QStringList queued;
        QJsonObject done;
        connect(r.service.get(), &RunService::event, this, [&](const QString &, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queued << QStringLiteral("queued");
            else if (event.value("event").toString() == QLatin1String("run.done"))
                done = event;
        });
        fugue::RunRequest request;
        request.document = r.app.model.document();
        request.document.graph.nodes["gen"].provider = QStringLiteral("Cloud");
        r.service->start(request);
        QTRY_VERIFY(!done.isEmpty());
        QCOMPARE(done.value("status").toString(), QStringLiteral("failed"));
        const QJsonObject error = done.value("errors").toArray().first().toObject();
        QCOMPARE(error.value("node").toString(), QStringLiteral("gen"));
        QVERIFY2(error.value("message").toString().contains("Cloud"), qPrintable(error.value("message").toString()));
        QVERIFY(queued.isEmpty());
        QVERIFY(r.jobs().isEmpty());
        QVERIFY(r.service->askedRuns() == 0);
    }

    // A batch (several starts at once) asks once and keeps its order; No cancels all of it.
    void aBatchAsksOnceAndKeepsItsOrder() {
        RunApp r(kGraph, false, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        QStringList queued, cancelled;
        QSignalSpy asked(r.service.get(), &RunService::remoteConsentNeeded);
        connect(r.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queued << run;
            else if (event.value("event").toString() == QLatin1String("run.done") && event.value("status").toString() == QLatin1String("cancelled"))
                cancelled << run;
        });
        fugue::RunRequest request;
        request.document = r.app.model.document();
        const auto startThree = [&] {
            QStringList ids;
            for (int i = 0; i < 3; ++i)
                ids << r.service->start(request);
            return ids;
        };

        QStringList ids = startThree();
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        QTest::qWait(300); // the other two reach the question the first one asked (they have no event to wait on)
        QCOMPARE(asked.size(), 1);
        QVERIFY(queued.isEmpty());
        r.runs->answerRemote(false);
        // A no cancels all three; the order their run.done events arrive in is not promised (the order kept is the queue's, below).
        QTRY_COMPARE(cancelled.size(), ids.size());
        QStringList cancelledSorted = cancelled, idsSorted = ids;
        cancelledSorted.sort();
        idsSorted.sort();
        QCOMPARE(cancelledSorted, idsSorted);
        QVERIFY(queued.isEmpty());

        cancelled.clear();
        asked.clear();
        ids = startThree();
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        QTest::qWait(300);
        QCOMPARE(asked.size(), 1);
        r.runs->answerRemote(true);
        QTRY_COMPARE(queued, ids); // all three, in the order they were started
        QCOMPARE(asked.size(), 1);
        for (const QString &id : ids)
            r.service->cancel(id);
        QTRY_COMPARE(cancelled.size(), 3);
    }

    // This computer's Run AI nodes on is read when Run is pressed (#941): changed while the question is open, the yes still starts the run
    // as it was asked.
    void aSettingChangedWhileTheQuestionIsOpenMovesNoRun() {
        QTemporaryDir config;
        const QByteArray before = qgetenv("XDG_CONFIG_HOME");
        const auto restore = qScopeGuard([before] { qputenv("XDG_CONFIG_HOME", before); });
        qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
        QVERIFY(fugue::changeSetting(fugue::settingsPath(), "run_on", "local").isEmpty());
        RunApp r(kGraph, false, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QSignalSpy asked(r.service.get(), &RunService::remoteConsentNeeded);
        fugue::RunRequest request;
        request.document = r.app.model.document();
        const QString id = r.service->start(request);
        QTRY_COMPARE(asked.size(), 1);
        QVERIFY(fugue::changeSetting(fugue::settingsPath(), "run_on", "auto").isEmpty());
        r.service->answerRemote(id, true, asked.first().at(2).toInt());
        const QString compiled = r.app.dir.path() + "/runs/" + id + "/compiled.json";
        QTRY_VERIFY(QFile::exists(compiled));
        QFile file(compiled);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray bytes = file.readAll();
        QVERIFY2(bytes.contains("\"run_on\": \"local\""), bytes.constData());
        r.service->cancel(id);
    }

    // The window closes while the check that precedes the question is under way: nothing is queued or written, and nothing crashes.
    void closingTheWindowDuringTheOffMachineCheckQueuesNothing() {
        RunApp r(kGraph, true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        fugue::RunRequest request;
        request.document = r.app.model.document();
        r.service->start(request); // its check waits 300 ms on the slow provider's describe
        r.close();                 // shutdown arrives inside that check
        QVERIFY(QDir(r.app.dir.path() + "/runs").entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        QVERIFY(QDir(r.app.dir.path() + "/queue").entryList(QDir::Files | QDir::NoDotAndDotDot).isEmpty());
    }

    // #505: a run that joins an open question may send kinds of data the first run's words do not list: the question says the union
    // while it is open.
    void aJoinedRunsDataIsListedInTheOpenQuestion() {
        // Two runs of one service: the first has no prompt to send (blank), the second has one.
        const auto graph = [](const QString &prompt) {
            return QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
                "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "%1", "seed": 5}},
                "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}}}}})")
                .arg(prompt).toUtf8();
        };
        RunApp r(graph({}), true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        fugue::RunRequest quiet, written;
        quiet.document = load(graph({}));
        written.document = load(graph("a cat"));
        r.service->start(quiet);
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        const auto text = [&] { return r.runs->remoteQuestion().value("services").toList().first().toMap().value("text").toString(); };
        QCOMPARE(text(), QStringLiteral("its inputs"));
        r.service->start(written); // the same service, so it joins the question the first one asked
        QTRY_COMPARE(text(), QStringLiteral("prompts"));
        r.runs->answerRemote(false);
        QTRY_VERIFY(r.runs->remoteQuestion().isEmpty());
    }

    // #505 review: a yes given to the question as it was shown does not cover a run that joined after it (and added data): the run
    // thread starts nothing, keeps nothing and asks again, listing the union. The stale yes is sent as the window sends it, with the
    // revision it was shown with.
    void aYesForAnOlderQuestionStartsNothingAndAsksAgain() {
        const auto graph = [](const QString &prompt) {
            return QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
                "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "%1", "seed": 5}},
                "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}}}}})")
                .arg(prompt).toUtf8();
        };
        RunApp r(graph({}), true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        QStringList queued;
        QList<int> revisions;
        QString lead;
        connect(r.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queued << run;
        });
        connect(r.service.get(), &RunService::remoteConsentNeeded, this, [&](const QString &run, const QJsonArray &, int revision) {
            lead = run;
            revisions << revision;
        });
        fugue::RunRequest quiet, written;
        quiet.document = load(graph({}));
        written.document = load(graph("a cat"));
        r.service->start(quiet);
        QTRY_COMPARE(revisions.size(), 1);
        r.service->start(written);
        QTRY_COMPARE(r.service->askedRuns(), 2); // it joined, and the question says prompts now
        QTRY_COMPARE(revisions.size(), 2);
        QVERIFY(revisions.last() > revisions.first());
        r.service->answerRemote(lead, true, revisions.first()); // the yes given to the first wording
        QCOMPARE(r.service->askedRuns(), 2);                    // (a call on the run thread: the answer has been handled)
        QTRY_COMPARE(revisions.size(), 3);                      // and it asked again, with the question as it is
        QCOMPARE(revisions.last(), revisions.at(1));
        QVERIFY(queued.isEmpty());
        QVERIFY(!QFile::exists(r.app.dir.path() + "/remote-consent.json"));
        QCOMPARE(r.runs->remoteQuestion().value("services").toList().first().toMap().value("text").toString(), QStringLiteral("prompts"));
        r.service->answerRemote(lead, false, revisions.first()); // a no is honoured whatever it was shown
        QTRY_VERIFY(r.service->askedRuns() == 0);
    }

    // #505 review: a cancel for a run still parked behind an earlier run's check is not lost: it ends cancelled and never starts.
    void aCancelForAParkedRunWhileAnEarlierOnesCheckSpinsIsKept() {
        RunApp r(kGraph, true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        QStringList queued, cancelled;
        connect(r.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queued << run;
            else if (event.value("event").toString() == QLatin1String("run.done") && event.value("status").toString() == QLatin1String("cancelled"))
                cancelled << run;
        });
        fugue::RunRequest request;
        request.document = r.app.model.document();
        const int before = g_describes.load();
        QStringList ids;
        for (int i = 0; i < 3; ++i)
            ids << r.service->start(request);
        // A check is under way again once two describes have begun: the first run's check, cut short by the second start, then its
        // re-check. The third is cancelled while it waits parked behind that check.
        QTRY_VERIFY(g_describes.load() >= before + 2);
        r.service->cancel(ids.at(2));
        QTRY_VERIFY(cancelled.contains(ids.at(2)));
        QTRY_COMPARE_WITH_TIMEOUT(r.service->askedRuns(), 2, 10000); // the second joined the question the first asked
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        r.runs->answerRemote(true);
        QTRY_COMPARE(queued, ids.mid(0, 2));
        QCOMPARE(r.service->askedRuns(), 0); // blocks on the run thread: everything it had queued has been handled
        QVERIFY(!queued.contains(ids.at(2)));
        for (const QString &id : ids.mid(0, 2))
            r.service->cancel(id);
    }

    // #505 review: a copy of a question that left the run thread before the window's answer reached it (the run thread busy, a double
    // click) never comes back on screen as a question whose Yes and No do nothing; a newer revision (a refused yes, asked again) does.
    void aLateCopyOfAnAnsweredQuestionIsNotAskedAgain() {
        RunApp r(kGraph, true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        const QJsonArray services{QJsonObject{{"instance", "cloud"}, {"text", "pictures"}}};
        emit r.service->remoteConsentNeeded("run-x", services, 1);
        QCOMPARE(r.runs->remoteQuestion().value("run").toString(), QString("run-x"));
        r.runs->answerRemote(true); // the run thread knows no run-x: the answer goes nowhere, as one already settled there
        QVERIFY(r.runs->remoteQuestion().isEmpty());
        emit r.service->remoteConsentNeeded("run-x", services, 1); // a late copy of what was answered
        QVERIFY(r.runs->remoteQuestion().isEmpty());
        emit r.service->remoteConsentNeeded("run-x", services, 2); // asked again with more: shown
        QCOMPARE(r.runs->remoteQuestion().value("run").toString(), QString("run-x"));
        r.runs->answerRemote(false);
        emit r.service->event("run-x", QJsonObject{{"event", "run.done"}, {"status", "cancelled"}});
        emit r.service->remoteConsentNeeded("run-x", services, 1); // after run.done nothing is remembered for it
        QCOMPARE(r.runs->remoteQuestion().value("run").toString(), QString("run-x"));
    }

    // #505: the runs of one question start in the order they were clicked, even when a run's check was cut short by one that came
    // after it and the others joined the question first.
    void theRunsOfOneQuestionStartInTheOrderTheyWereClicked() {
        RunApp r(kGraph, true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        QStringList queued;
        connect(r.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queued << run;
        });
        fugue::RunRequest request;
        request.document = r.app.model.document();
        QStringList ids;
        for (int i = 0; i < 4; ++i) {
            ids << r.service->start(request);
            QTest::qWait(i == 0 ? 50 : 20); // each arrives while the one before is being checked
        }
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(r.service->askedRuns(), 4, 10000); // every run has joined the one question
        r.runs->answerRemote(true);
        QTRY_COMPARE(queued, ids);
        for (const QString &id : ids)
            r.service->cancel(id);
    }

    // #505: a cancel that arrives while that very run is being checked is not dropped: the run ends as cancelled and asks nothing.
    void aCancelDuringTheRunsOwnOffMachineCheckEndsIt() {
        RunApp r(kGraph, true, imageDescription(), {}, "https://api.example.com/v1");
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.runs->runsOn(), QStringLiteral("Cloud (api.example.com)"));
        QStringList queued, cancelled;
        QSignalSpy asked(r.service.get(), &RunService::remoteConsentNeeded);
        connect(r.service.get(), &RunService::event, this, [&](const QString &run, const QJsonObject &event) {
            if (event.value("event").toString() == QLatin1String("run.queued"))
                queued << run;
            else if (event.value("event").toString() == QLatin1String("run.done") && event.value("status").toString() == QLatin1String("cancelled"))
                cancelled << run;
        });
        fugue::RunRequest request;
        request.document = r.app.model.document();
        const QString id = r.service->start(request);
        QTest::qWait(50); // its check waits on the slow provider's describe
        r.service->cancel(id);
        QTRY_COMPARE_WITH_TIMEOUT(cancelled, QStringList{id}, 5000);
        QTest::qWait(400);
        QVERIFY(asked.isEmpty() && queued.isEmpty() && r.jobs().isEmpty());
        QCOMPARE(cancelled.size(), 1);
        // The service goes on: the next run asks as before.
        r.service->start(request);
        QTRY_VERIFY(!r.runs->remoteQuestion().isEmpty());
        r.runs->answerRemote(false);
    }

    // Ctrl+Enter runs the shown workflow: progress shows on the running node, a finished
    // node shows cached with its time, values and thumbnail, a failure inside a group shows
    // on the group's node with the inner node's path id, and its downstream is skipped.
    void ctrlEnterRunsWithLiveProgressValuesAndAnErrorThroughAGroup() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(r.runs->busy());
        QVERIFY(r.app.commands.contextActive("run"));

        QTRY_COMPARE(r.jobs().size(), 1); // one local GPU job at a time: gen first
        const QString first = r.jobs().first();
        QTRY_COMPARE(r.state("gen"), QStringLiteral("running"));
        r.onFake([&](FakeProvider &f) { f.progress(first, 0.5, "sampling"); });
        QTRY_COMPARE(r.role("gen", NodeList::Progress).toReal(), 0.5);
        QTRY_COMPARE(r.runs->progress(), 0.5);
        QCOMPARE(r.runs->runningNodes(), QStringList{"gen"});
        QCOMPARE(r.runs->runningWires().size(), 1); // words -> gen
        // The run pill says so, and a dot travels the wire into the running node.
        QQuickItem *pillText = item(r.app.window->contentItem(), "runPillText");
        QVERIFY(pillText);
        QTRY_VERIFY(pillText->property("text").toString().contains("50% · 0:")); // and the run's clock (#792)
        QQuickItem *dots = item(r.app.window->contentItem(), "runningDots");
        QVERIFY(dots);
        QCOMPARE(dots->property("count").toInt(), 1);
        // The dot travels: its place changes between two looks and stays on the wire's box.
        {
            const auto dotAt = [&] {
                QQuickItem *delegate = nullptr;
                QMetaObject::invokeMethod(dots, "itemAt", Q_RETURN_ARG(QQuickItem *, delegate), Q_ARG(int, 0));
                QQuickItem *ball = delegate && !delegate->childItems().isEmpty() ? delegate->childItems().last() : nullptr;
                return ball ? ball->mapToScene(QPointF(0, 0)) : QPointF();
            };
            QPointF first;
            QTRY_VERIFY((first = dotAt()) != QPointF());
            QTRY_VERIFY2(dotAt() != first, "the running dot does not move along its wire");
            // It follows the wire when a node moves under the run (a thumbnail also grows nodes): its path is the
            // wire's live one, not the one it started on.
            QQuickItem *delegate = nullptr;
            QMetaObject::invokeMethod(dots, "itemAt", Q_RETURN_ARG(QQuickItem *, delegate), Q_ARG(int, 0));
            QVERIFY(delegate);
            const int row = r.runs->runningWires().first().toMap().value("row").toInt();
            const auto livePath = [&] { return r.app.model.links()->data(r.app.model.links()->index(row), LinkList::Path).toString(); };
            QCOMPARE(delegate->property("wirePath").toString(), livePath());
            const QString before = livePath();
            r.app.model.beginMove(QStringLiteral("words"));
            r.app.model.moveBy(180, 120);
            QTRY_VERIFY(livePath() != before);
            QTRY_COMPARE(delegate->property("wirePath").toString(), livePath());
            r.app.model.moveBy(0, 0); // back where it was: no edit is left to stale the run
            r.app.model.endMove();
        }

        r.onFake([&](FakeProvider &f) { f.finish(first, {{"image.png", png(640, 480)}}); });
        QTRY_COMPARE(r.state("gen"), QStringLiteral("cached"));
        QVERIFY(r.role("gen", NodeList::Seconds).toReal() >= 0);
        QVERIFY(r.role("gen", NodeList::Thumbnail).toString().startsWith("file://"));
        QCOMPARE(r.role("gen", NodeList::ThumbnailInfo).toString(), QStringLiteral("640 × 480"));
        QCOMPARE(r.app.model.previewSize("gen"), QSizeF(640, 480));
        // The thumbnail is a small copy, not the result itself.
        QImage thumbnail(QUrl(r.role("gen", NodeList::Thumbnail).toString()).toLocalFile());
        QVERIFY(!thumbnail.isNull());
        QVERIFY(thumbnail.width() <= 512);
        QTRY_COMPARE(r.state("show"), QStringLiteral("cached"));
        QVERIFY(!r.role("show", NodeList::Thumbnail).toString().isEmpty());
        // The seed it used is the last value on its port.
        bool seedShown = false;
        for (const QVariant &port : r.role("gen", NodeList::Outputs).toList())
            seedShown |= port.toMap().value("name") == "seed" && port.toMap().value("value") == "5";
        QVERIFY(seedShown);

        QTRY_COMPARE(r.jobs().size(), 2); // then the group's inner node
        r.onFake([&](FakeProvider &f) { f.fail(f.jobs().at(1), fugue::makeError("node_failed", "The model fell over.")); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("failed"));
        QCOMPARE(r.state("grp"), QStringLiteral("error"));
        QVERIFY(r.role("grp", NodeList::Error).toString().startsWith("grp/inner: "));
        // What depends on it was skipped: the run's record says so (the canvas shows that only
        // until the check after the run makes it stale, 10.3, which a busy machine may reach
        // before this line).
        const fugue::Result<fugue::RunFolder> folder =
            fugue::RunFolder::open(r.app.dir.path() + "/runs", finished.first().at(0).toString());
        QVERIFY(folder.ok());
        QCOMPARE(folder->state().value("nodes").toObject().value("show2").toObject().value("state").toString(),
                 QStringLiteral("skipped"));
        // The check after the run keeps the error: the seed advanced at the start is no edit
        // of the user's, and the run is newer than it.
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        QCOMPARE(r.state("grp"), QStringLiteral("error"));
        const QVariantList errors = r.runs->errors();
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().toMap().value("node").toString(), QStringLiteral("grp/inner"));
        QCOMPARE(errors.first().toMap().value("shown").toString(), QStringLiteral("grp"));
        QVERIFY(!r.runs->busy());
        QVERIFY(!r.app.commands.contextActive("run"));
        QTRY_COMPARE(dots->property("count").toInt(), 0);
        // After the run the pill counts its errors; a click lists them by path id.
        pillText = item(r.app.window->contentItem(), "runPillText");
        QTRY_VERIFY2(pillText->property("text").toString().startsWith("Failed after 0:")
                         && pillText->property("text").toString().endsWith(" · 1 error"), qPrintable(pillText->property("text").toString()));
        QQuickItem *box = item(r.app.window->contentItem(), "runPillBox");
        QTest::mouseClick(r.app.window, Qt::LeftButton, {},
                          box->mapToScene(QPointF(box->width() / 2, box->height() / 2)).toPoint());
        QQuickItem *list = item(r.app.window->contentItem(), "runErrors");
        QTRY_VERIFY(list && list->isVisible());
        QVERIFY(r.app.warnings.isEmpty());
    }

    // #601: the size of a picture is known as soon as the file is picked, from its header, and flows on through the nodes
    // that change it, with no run; an edit moves it, and a size out of range is the node's error.
    void aPicturesSizeShowsOnItsNodesBeforeARun() {
        static const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "src": {"type": "fugue/load-image", "version": "1.0.0"},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "src.image"}, "width": 32, "height": 0}},
    "up": {"type": "fugue/upscale-image", "version": "1.0.0", "inputs": {"image": {"from": "rz.image"}, "scale": 2}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "up.image"}}}
  }},
  "layout": {"nodes": {"src": {"pos": [0, 0]}, "rz": {"pos": [300, 0]}, "up": {"pos": [600, 0]}, "show": {"pos": [900, 0]}}}
})";
        QTemporaryDir files;
        QFile picture(files.filePath("a.png"));
        QVERIFY(picture.open(QIODevice::WriteOnly));
        picture.write(png(64, 48));
        picture.close();
        RunApp r(graph);
        QVERIFY(r.app.open());
        // The size is a part of the node's footer (#758), where the picture's chip does not say it.
        const auto size = [&r](const char *id) {
            for (const QString &part : r.role(id, NodeList::Footer).toStringList())
                if (part.contains(QChar(0x00d7)))
                    return part;
            return QString();
        };
        QVERIFY(size("rz").isEmpty()); // no file yet: nothing is guessed
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        QVERIFY(r.app.model.widgets()->setText("src", "file", picture.fileName()).isEmpty());
        QTRY_COMPARE(size("rz"), QStringLiteral("32 \u00d7 24"));
        QCOMPARE(size("up"), QStringLiteral("64 \u00d7 48"));
        QCOMPARE(r.state("up"), QStringLiteral("stale"));
        // An edit moves it, at the next check.
        checked.clear();
        QVERIFY(r.app.model.widgets()->setValue("rz", "width", 40).isEmpty());
        QTRY_COMPARE(size("up"), QStringLiteral("80 \u00d7 60"));
        QVERIFY(r.jobs().isEmpty()); // no run
        QVERIFY(r.app.warnings.isEmpty());

        // A size out of range is the node's error, with no run, and no size is shown for it.
        checked.clear();
        QVERIFY(r.app.model.widgets()->setValue("rz", "width", 16000).isEmpty()); // 16000 x 12000, doubled by "up"
        QTRY_VERIFY(checked.size() >= 1);
        QTRY_COMPARE(r.state("up"), QStringLiteral("error"));
        QVERIFY2(r.role("up", NodeList::Error).toString().contains("16384"), qPrintable(r.role("up", NodeList::Error).toString()));
        QVERIFY(size("up").isEmpty());
        QVERIFY(r.jobs().isEmpty());
        QVERIFY(r.app.model.widgets()->setValue("rz", "width", 40).isEmpty());
        QTRY_COMPARE(size("up"), QStringLiteral("80 \u00d7 60"));

        // After a run, an edit makes the node stale: its chip still says the last result's size, and the caption the new one.
        QVERIFY(r.app.commands.trigger("view.picture-all")); // every node shows its picture, so its chip
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        QTRY_COMPARE(r.role("up", NodeList::ThumbnailInfo).toString(), QStringLiteral("80 \u00d7 60"));
        QVERIFY(size("up").isEmpty()); // measured: nothing to add
        QVERIFY(r.app.model.widgets()->setValue("rz", "width", 64).isEmpty());
        QTRY_COMPARE(size("up"), QStringLiteral("128 \u00d7 96"));
        QCOMPARE(r.role("up", NodeList::ThumbnailInfo).toString(), QStringLiteral("80 \u00d7 60"));
        // Where the node shows no picture (so no chip), the stale node says the size its next run makes, not the last one's (#671).
        QVERIFY(r.app.commands.trigger("view.picture-sinks"));
        QTRY_COMPARE(r.role("up", NodeList::ThumbnailInfo).toString(), QString());
        QCOMPARE(size("up"), QStringLiteral("128 \u00d7 96"));
        // A cached node is not predicted at all: the check reports the size it really has (#671), which is the chip's.
        QCOMPARE(size("src"), QString());
    }

    // #600: a kernel's own check() error (Expression's formula that does not parse) shows on its node
    // after a committed edit, without a run, and goes when the value is fixed.
    void aKernelsCheckErrorShowsOnItsNodeWithoutARun() {
        RunApp r(kFormula);
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        QVERIFY(r.app.model.widgets()->setText("calc", "formula", "a +").isEmpty());
        QTRY_VERIFY(checked.size() >= 1);
        QTRY_COMPARE(r.state("calc"), QStringLiteral("error"));
        QVERIFY(r.role("calc", NodeList::Error).toString().contains("Column"));
        const QVariantList errors = r.runs->errors();
        QCOMPARE(errors.size(), 2); // calc, and loose which nothing reads
        for (const QVariant &error : errors) {
            QCOMPARE(error.toMap().value("input").toString(), QStringLiteral("formula"));
            QCOMPARE(error.toMap().value("code").toString(), QStringLiteral("formula_invalid"));
        }
        QVERIFY(r.role("calc", NodeList::Error).toString().startsWith("Column 4"));
        QCOMPARE(r.state("loose"), QStringLiteral("error"));
        QVERIFY(r.jobs().isEmpty()); // no run, no provider call
        // Fixed: the error goes at the next check.
        checked.clear();
        QVERIFY(r.app.model.widgets()->setText("calc", "formula", "a + 1").isEmpty());
        QTRY_VERIFY(checked.size() >= 1);
        QVERIFY(r.state("calc") != QStringLiteral("error"));
        QVERIFY(r.role("calc", NodeList::Error).toString().isEmpty());
        QCOMPARE(r.runs->errors().size(), 1);
    }

    // #600: a node whose check() error was shown, then a run that fails with another error (the file was put there
    // outside the app, and is no image): a later check, which finds nothing wrong with the file's name, keeps the run's error.
    void aRunsErrorIsNotErasedByALaterCheck() {
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const QString file = folder.filePath("x.png");
        RunApp r(QByteArray(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": %1}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "load.image"}}}
          }},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
        })").replace("%1", '"' + file.toUtf8() + '"'));
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        QTRY_COMPARE(r.state("load"), QStringLiteral("error"));
        const QString found = r.role("load", NodeList::Error).toString();
        QVERIFY(found.contains("x.png"));
        QFile out(file);
        QVERIFY(out.open(QIODevice::WriteOnly));
        out.write("this is not an image");
        out.close();
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_VERIFY(finished.size() >= 1);
        QTRY_COMPARE(r.state("load"), QStringLiteral("error"));
        const QString ran = r.role("load", NodeList::Error).toString();
        QVERIFY(ran != found);
        checked.clear();
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        QCOMPARE(r.state("load"), QStringLiteral("error"));
        QCOMPARE(r.role("load", NodeList::Error).toString(), ran);
    }

    // #607: a run that failed on a node and a later check that finds the same node wrong in another way are one error in the
    // list and the pill: the run's.
    void aRunsErrorAndAChecksOnOneNodeAreListedOnce() {
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const QString file = folder.filePath("x.png");
        RunApp r(QByteArray(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": %1}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "load.image"}}}
          }},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
        })").replace("%1", '"' + file.toUtf8() + '"'));
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QFile out(file);
        QVERIFY(out.open(QIODevice::WriteOnly));
        out.write("this is not an image");
        out.close();
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_VERIFY(finished.size() >= 1);
        QTRY_COMPARE(r.state("load"), QStringLiteral("error"));
        const QString ranCode = r.runs->errors().value(0).toMap().value("code").toString();
        QVERIFY(QFile::remove(file)); // now the check finds the file gone, a different code than the run's
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        const QVariantList errors = r.runs->errors();
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().toMap().value("code").toString(), ranCode);
    }

    // #600 review: a check's finding (the file is not there) does not outlive a run that starts after the file is put there:
    // the run's start clears the saved findings, so the pill does not list the missing file after a run that succeeded.
    void aRunClearsTheLastChecksFindings() {
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const QString file = folder.filePath("x.png");
        RunApp r(QByteArray(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": %1}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "load.image"}}}
          }},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
        })").replace("%1", '"' + file.toUtf8() + '"'));
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        QTRY_COMPARE(r.state("load"), QStringLiteral("error"));
        QCOMPARE(r.runs->errors().size(), 1);
        QImage image(4, 4, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QCOMPARE(r.runs->errors().size(), 0); // at once, before the run is over
        QTRY_VERIFY(finished.size() >= 1);
        QCOMPARE(r.runs->errors().size(), 0);
    }

    // A run clears the check's findings at its start; after it a check lists what it did not reach (a run to a node), and the
    // run's own error stays.
    void aCheckFollowsARunAndListsWhatItDidNotReach() {
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        RunApp r(QByteArray(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "l1": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1/one.png"}},
            "p1": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "l1.image"}}},
            "l2": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1/two.png"}},
            "p2": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "l2.image"}}}
          }},
          "layout": {"nodes": {"l1": {"pos": [0, 0]}, "p1": {"pos": [300, 0]}, "l2": {"pos": [0, 200]}, "p2": {"pos": [300, 200]}}}
        })").replace("%1", folder.path().toUtf8()));
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        QTRY_COMPARE(r.state("l1"), QStringLiteral("error"));
        QCOMPARE(r.state("l2"), QStringLiteral("error"));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.model.select({"p1"});
        QVERIFY(!r.runs->runToSelected().isEmpty());
        QTRY_VERIFY(finished.size() >= 1);
        // Never reached by the run, and found again by the check that follows it, with no edit.
        QTRY_COMPARE(r.state("l2"), QStringLiteral("error"));
        QTRY_COMPARE(r.runs->errors().size(), 2);
    }

    // #600: the pill lists what shows on a node. A dry-run failure of the check itself (a relative file in a workflow
    // that is not saved has no folder to start from) is not a kernel's finding, and never joined the list.
    void aDryRunFailureIsNotCountedAsAKernelFinding() {
        RunApp r(QByteArray(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "x.png"}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "load.image"}}}
          }},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
        })"));
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_VERIFY(checked.size() >= 1);
        QVERIFY(r.runs->errors().isEmpty());
    }

    // An edit's check that a newer check replaces before it is answered (only the latest is
    // answered) still counts as the edit's: the last run's error goes.
    void anEditsCheckReplacedByANewerOneStillClearsTheLastRunsErrors() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.fail(f.jobs().at(0), fugue::makeError("node_failed", "The model fell over.")); });
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(r.state("gen"), QStringLiteral("error"));

        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        QVERIFY(r.app.model.widgets()->setText("words", "text", "a dog").isEmpty());
        r.runs->checkNow(); // the edit's
        r.runs->checkNow(); // replaces it before the run thread answers it
        QTRY_VERIFY(checked.size() >= 1);
        QCOMPARE(r.state("gen"), QStringLiteral("stale"));
    }

    // 10.3 between runs: what is in the cache is cached, what would run is stale; an edit
    // upstream makes its downstream stale again.
    void nodesShowTheirCacheStateBetweenRuns() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_COMPARE(checked.size(), 1);
        QCOMPARE(r.state("words"), QStringLiteral("stale"));
        QCOMPARE(r.state("gen"), QStringLiteral("stale"));

        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));

        r.runs->checkNow();
        QTRY_COMPARE(checked.size(), 2);
        QCOMPARE(r.state("words"), QStringLiteral("cached"));
        QCOMPARE(r.state("gen"), QStringLiteral("cached"));
        QCOMPARE(r.state("grp"), QStringLiteral("cached"));
        // The footer says the state in a word (#758), the one the header's mark says as a glyph.
        QCOMPARE(r.role("gen", NodeList::Footer).toStringList().value(0), QStringLiteral("Cached"));

        // A new text: everything that reads it would run.
        QVERIFY(r.app.model.widgets()->setText("words", "text", "a dog").isEmpty());
        QTRY_COMPARE(checked.size(), 3); // after the edit pause
        QCOMPARE(r.state("words"), QStringLiteral("stale"));
        QCOMPARE(r.state("gen"), QStringLiteral("stale"));
        QCOMPARE(r.role("gen", NodeList::Footer).toStringList().value(0), QStringLiteral("Will run"));
        QVERIFY(!r.role("gen", NodeList::Thumbnail).toString().isEmpty()); // the last image stays
    }

    // #604: after a run, a changed widget marks exactly its node and what reads it (the cache keys decide), the text encode's side
    // stays cached; undoing the change clears the marks again. The marks are the header's stale glyph (canvas-look 9): no new item.
    void anEditMarksOnlyItsNodeAndDownstreamAndUndoClearsThem() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        r.runs->checkNow();
        QTRY_COMPARE(checked.size(), 1);
        const QStringList all{"words", "gen", "show", "grp", "show2"};
        for (const QString &node : all)
            QCOMPARE(r.state(node), QStringLiteral("cached"));

        r.app.model.widgets()->setValue("gen", "seed", 6);
        QTRY_COMPARE(checked.size(), 2); // after the edit pause: the existing check, nothing new
        QCOMPARE(r.state("words"), QStringLiteral("cached"));
        QCOMPARE(r.state("gen"), QStringLiteral("stale"));
        QCOMPARE(r.state("show"), QStringLiteral("stale"));
        QCOMPARE(r.state("grp"), QStringLiteral("cached"));
        QCOMPARE(r.state("show2"), QStringLiteral("cached"));

        r.app.model.undoStack()->undo();
        QTRY_COMPARE(checked.size(), 3);
        for (const QString &node : all)
            QCOMPARE(r.state(node), QStringLiteral("cached"));
    }

    // The header's state mark spins while a node runs; the check that follows stands upright (the owner saw each finished
    // node's check tilted at the angle its spinner stopped at).
    void theStateMarkStandsUprightAfterItsSpinnerStops() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        QQuickItem *mark = named(r, "node-gen")->findChild<QQuickItem *>("nodeStateGlyph");
        QVERIFY(mark);
        QTRY_COMPARE(mark->property("name").toString(), QStringLiteral("loader-circle"));
        QTest::qWait(250); // the spinner turns part of a circle
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QTRY_COMPARE(mark->property("name").toString(), QStringLiteral("check"));
        QCOMPARE(mark->rotation(), 0.0);
    }

    // Escape while a run is going cancels it (12.4): the provider's job is cancelled, the
    // node that was running would run again.
    void escapeCancelsTheRun() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        QTRY_COMPARE(r.state("gen"), QStringLiteral("running"));
        r.app.key(Qt::Key_Escape);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("cancelled"));
        QCOMPARE(r.state("gen"), QStringLiteral("stale"));
        QVERIFY(!r.app.commands.contextActive("run"));
    }

    // Shift+Enter runs up to the selected node only, adding no Preview; the seed set to
    // increment is the one shown for this run and one more for the next.
    void runToHereRunsOnlyWhatTheSelectedNodeNeedsAndSeedsAdvance() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        r.app.model.widgets()->setSeedMode("gen", "seed", "increment");
        r.app.model.select({"gen"});
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ShiftModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        QJsonObject params;
        r.onFake([&](FakeProvider &f) { params = f.submitted(f.jobs().at(0)).params; });
        QCOMPARE(params.value("seed").toInt(), 5);
        QCOMPARE(r.app.model.widgets()->value("gen", "seed").toInt(), 6);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.jobs().size(), 1); // the group never ran
        // Not part of this run: Preview has no result, and a check says it would run. (The
        // check after the seed edit's pause may land before or after the run ends, so its
        // state is read after a check of its own.)
        QVERIFY(r.state("show") != QLatin1String("cached") && r.state("show") != QLatin1String("running"));
        r.runs->checkNow();
        QTRY_COMPARE(r.state("show"), QStringLiteral("stale"));
    }

    // A 3D View with no cloud yet (spec 14.6): its slot offers Make 3D, which is the node menu's Run to here on this node, and
    // is off while no picture is linked to Photo.
    void aThreeDViewWithNoCloudOffersMake3dWhichRunsToIt() {
        RunApp r(R"({"fugue": 1, "graph": {"nodes": {
            "load": {"type": "fugue/load-image", "version": "1.1.0"},
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "view.view"}}}}},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "view": {"pos": [320, 0]}, "show": {"pos": [720, 0]}},
                     "view": {"center": [480, 260], "zoom": 1}}})");
        QVERIFY(r.app.open());
        QQuickItem *button = nullptr;
        QTRY_VERIFY((button = item(r.app.window->contentItem(), "make3dButton")) && button->isVisible());
        QVERIFY(button->isEnabled());
        QStringList target;
        r.app.commands.setHandler("run.to-here", [&] { target = r.app.model.selectedIds(); });
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        QTRY_COMPARE(target, QStringList{"view"});
        // No picture at Photo: nothing to make the cloud from.
        r.app.model.select({"load"});
        QVERIFY(r.app.commands.trigger("edit.delete"));
        QTRY_VERIFY((button = item(r.app.window->contentItem(), "make3dButton")) && !button->isEnabled());
    }

    // Video Frame's face (VideoFrameView.qml): before any run it shows the clip of the Load Video that feeds it, counted as the kernel
    // counts it; a pick writes the frame's exact fraction (not the 0.05 step) as one undo step, and a run takes that frame. The clip's
    // four frames are red, green, blue and white, so the picture names the frame.
    void aVideoFrameFacePicksTheFrameARunTakes() {
        const QString clip = pictures.filePath("rgbw.mp4");
        QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
        for (const char *colour : {"red", "lime", "blue", "white"})
            args << "-f" << "lavfi" << "-i" << QStringLiteral("color=c=%1:s=32x32:r=1:d=1").arg(QLatin1String(colour));
        args << "-filter_complex" << "[0][1][2][3]concat=n=4,settb=1/24,setpts=N,fps=24[v]"
             << "-map" << "[v]" << "-c:v" << "libx264" << "-pix_fmt" << "yuv444p" << "-qp" << "0" << clip;
        QProcess ffmpeg;
        ffmpeg.start(QStringLiteral("ffmpeg"), args);
        QVERIFY(ffmpeg.waitForFinished(30000) && ffmpeg.exitCode() == 0);
        const QByteArray graph = QStringLiteral(R"({"fugue": 1,
  "graph": {"nodes": {"load": {"type": "fugue/load-video", "version": "1.0.0", "inputs": {"file": "%1"}},
                      "vf": {"type": "fugue/video-frame", "version": "1.0.0", "inputs": {"video": {"from": "load.video"}}}}},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "vf": {"pos": [400, 0]}}, "view": {"center": [500, 300], "zoom": 1}}})").arg(clip).toUtf8();
        RunApp r(graph);
        QVERIFY(r.app.open());
        QTRY_COMPARE(r.role("vf", NodeList::FrameVideo).toMap().value("frames").toInt(), 4);
        QCOMPARE(r.role("vf", NodeList::FrameVideo).toMap().value("fps").toDouble(), 24.0);
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = item(r.app.window->contentItem(), "frameViewer")));
        QCOMPARE(face->property("picked").toInt(), 3); // the default position, 1: the last frame
        QVERIFY(QMetaObject::invokeMethod(face, "pick", Q_ARG(QVariant, 1)));
        QCOMPARE(r.app.model.undoStack()->count(), 1);
        QCOMPARE(r.app.model.widgets()->value("vf", "position").toDouble(), 1.0 / 3.0);
        QTRY_COMPARE(item(face, "frameReadout")->property("text").toString(), QStringLiteral("Frame 2 of 4 (0.04 s)"));
        // Picking the frame it already has writes nothing.
        QVERIFY(QMetaObject::invokeMethod(face, "pick", Q_ARG(QVariant, 1)));
        QCOMPARE(r.app.model.undoStack()->count(), 1);
        // A stop the face did not ask for picks nothing: playing, the node panned out of view (its file let go) keeps the frame picked.
        QVERIFY(QMetaObject::invokeMethod(face, "toggle"));
        QTRY_VERIFY(face->property("playing").toBool());
        QVERIFY(face->setProperty("inView", false));
        QTRY_VERIFY(!face->property("playing").toBool());
        QCOMPARE(r.app.model.undoStack()->count(), 1);
        QCOMPARE(r.app.model.widgets()->value("vf", "position").toDouble(), 1.0 / 3.0);
        QCOMPARE(face->property("shown").toInt(), 1);
        QVERIFY(face->setProperty("inView", true));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.model.select({"vf"});
        QVERIFY(!r.runs->runToSelected().isEmpty());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QTRY_VERIFY(!r.role("vf", NodeList::Thumbnail).toString().isEmpty());
        const QImage taken(QUrl(r.role("vf", NodeList::Thumbnail).toString()).toLocalFile());
        const QColor middle = taken.pixelColor(taken.width() / 2, taken.height() / 2);
        QVERIFY2(middle.green() > 200 && middle.red() < 60 && middle.blue() < 60, qPrintable(middle.name()));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A Video Frame whose `position` is linked is not its face's to write: a step writes nothing and leaves the frame shown as it was,
    // the buttons are off and the readout says where the position comes from.
    void aVideoFrameFaceWithALinkedPositionStepsNothing() {
        const QString clip = pictures.filePath("linked.mp4");
        QProcess ffmpeg;
        ffmpeg.start(QStringLiteral("ffmpeg"), {"-nostdin", "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i", "color=c=red:s=32x32:r=24:d=0.25",
                                                "-c:v", "libx264", "-pix_fmt", "yuv420p", clip});
        QVERIFY(ffmpeg.waitForFinished(30000) && ffmpeg.exitCode() == 0);
        const QByteArray graph = QStringLiteral(R"({"fugue": 1,
  "graph": {"nodes": {"load": {"type": "fugue/load-video", "version": "1.0.0", "inputs": {"file": "%1"}},
                      "at": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 0}},
                      "vf": {"type": "fugue/video-frame", "version": "1.0.0", "inputs": {"video": {"from": "load.video"}, "position": {"from": "at.value"}}}}},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "at": {"pos": [0, 400]}, "vf": {"pos": [400, 0]}}, "view": {"center": [500, 300], "zoom": 1}}})").arg(clip).toUtf8();
        RunApp r(graph);
        QVERIFY(r.app.open());
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = item(r.app.window->contentItem(), "frameViewer")) && face->property("count").toInt() == 6);
        QVERIFY(!face->property("editable").toBool());
        const int shown = face->property("shown").toInt();
        QVERIFY(QMetaObject::invokeMethod(face, "step", Q_ARG(QVariant, -1)));
        QVERIFY(QMetaObject::invokeMethod(face, "pick", Q_ARG(QVariant, 0)));
        QCOMPARE(face->property("shown").toInt(), shown);
        QCOMPARE(r.app.model.undoStack()->count(), 0);
        QCOMPARE(r.app.model.document().graph.nodes.value("vf").inputs.value("position").kind(), fugue::InputValue::Kind::Link);
        QVERIFY(!item(face, "framePrevious")->isEnabled());
        QVERIFY(!item(face, "frameSlider")->isEnabled());
        QCOMPARE(item(face, "frameReadout")->property("text").toString(), QStringLiteral("Position comes from a link"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Run from here (#701): the nodes before the selected one are held as the shown result had them, so they are cache hits; the
    // selected node and the sinks after it run, a sink beside them does not, and the canvas's own seed is left as it was.
    void runFromHereHoldsARandomSeedUpstreamAndRunsOnlyWhatFollows() {
        RunApp r(kBranches);
        QVERIFY(r.app.open());
        r.app.model.widgets()->setSeedMode("gen", "seed", "random");
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QTRY_COMPARE(r.state("show2"), QStringLiteral("cached"));
        // Both Resizes change; only the one at the selection, and what follows it, is run.
        r.app.model.widgets()->setValue("rz", "width", 100);
        r.app.model.widgets()->setValue("rz2", "width", 90);
        r.app.model.select({"rz"});
        QVERIFY(!r.runs->runFromSelected().isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.jobs().size(), 1); // gen was a cache hit: its random seed was held, not drawn again
        QCOMPARE(r.app.model.widgets()->seedMode("gen", "seed"), QStringLiteral("random")); // the canvas document is as it was
        QTRY_COMPARE(r.state("rz"), QStringLiteral("cached"));
        QTRY_COMPARE(r.state("show"), QStringLiteral("cached"));
        r.runs->checkNow();
        QTRY_COMPARE(r.state("rz2"), QStringLiteral("stale")); // not downstream: it did not run
        QCOMPARE(r.state("show2"), QStringLiteral("stale"));
    }

    // A seed held per instance by a compile override is still recorded as the one its node used, in run.json `auto` and in the
    // run section the Save Image embeds (spec 11.7), whatever the shared definition says.
    void heldSeedsOfAGroupThatRunsTwiceAreRecorded_data() {
        QTest::addColumn<QString>("groups");
        QTest::addColumn<QString>("layout");
        QTest::addColumn<QString>("leaf");
        QTest::addColumn<double>("expected"); // 0: the seed the first run drew
        QTest::newRow("randomize") << kRandomGroup << QString() << "g7/gen" << 0.0;
        QTest::newRow("increment") << kIncrementGroup << kIncrementLayout << "g7/gen" << 10.0;
        QTest::newRow("exposed on a nested instance") << kNestedGroup << QString() << "g7/inner/k" << 0.0;
    }
    void heldSeedsOfAGroupThatRunsTwiceAreRecorded() {
        QFETCH(QString, groups);
        QFETCH(QString, layout);
        QFETCH(QString, leaf);
        QFETCH(double, expected);
        QTemporaryDir out;
        RunApp r(twoInstances(out.path(), groups, layout));
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        const QString first = r.runs->start();
        QVERIFY(!first.isEmpty());
        int answered = 0; // the generations take their turns (an Increment seed's two are one job)
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            const QStringList jobs = r.jobs();
            for (; answered < jobs.size(); ++answered)
                r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(answered), {{"image.png", png(64, 64)}}); });
            return finished.size() == 1;
        })(), 10000);
        const int jobs = r.jobs().size();
        const auto seedOf = [&](const QString &run, const QString &path) {
            const auto folder = fugue::RunFolder::open(r.app.dir.path() + "/runs", run);
            return folder ? folder->state().value("auto").toObject().value(path).toObject().value("seed") : QJsonValue();
        };
        if (expected == 0.0) {
            expected = seedOf(first, leaf).toDouble(-1);
            QVERIFY(expected >= 0);
        }
        // Run from here on the Resize after the first instance: its seed is held (no new job), and recorded as the one it used.
        r.app.model.widgets()->setValue("rz", "width", 100);
        r.app.model.select({"rz"});
        const QString second = r.runs->runFromSelected();
        QVERIFY(!second.isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.jobs().size(), jobs); // the held node was a cache hit; the other instance did not run
        QCOMPARE(seedOf(second, leaf).toDouble(-1), expected);
        QVERIFY(seedOf(second, QString(leaf).replace("g7", "g8")).isUndefined());
        const fugue::Result<QJsonObject> embedded = fugue::readEmbeddedWorkflow(out.path() + "/held-2.png"); // the second run's picture
        QVERIFY(embedded.ok());
        QCOMPARE(embedded->value("run").toObject().value("nodes").toObject().value(leaf).toObject().value("auto").toObject()
                     .value("seed").toDouble(-1),
                 expected);
    }

    // A definition's Increment seed, held on one instance by an override: a plain run inside g7 uses 10 in both instances and the
    // definition moves on to 11; after leaving the group, Run from here on g7's Resize holds g7 at the 10 it used. The picture
    // says 10 (run section) though the workflow it embeds holds 11 for the definition.
    void aHeldIncrementSeedIsRecordedAtTheValueTheInstanceUsedNotTheDefinitions() {
        QTemporaryDir out;
        RunApp r(twoInstances(out.path(), kIncrementGroup, kIncrementLayout));
        QVERIFY(r.app.open());
        const auto definitionSeed = [&r] {
            return r.app.model.document().group("local/gen")->nodes.value("gen").inputs.value("seed").toJson();
        };
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(r.app.model.groups()->enterGroup("g7"));
        const QString first = r.runs->start();
        QVERIFY(!first.isEmpty());
        int answered = 0;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            const QStringList jobs = r.jobs();
            for (; answered < jobs.size(); ++answered)
                r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(answered), {{"image.png", png(64, 64)}}); });
            return finished.size() == 1;
        })(), 10000);
        const int jobs = r.jobs().size();
        QCOMPARE(definitionSeed(), QJsonValue(11.0)); // used 10, the next is 11
        QVERIFY(r.app.model.groups()->leaveGroup());
        r.app.model.widgets()->setValue("rz", "width", 100);
        r.app.model.select({"rz"});
        const QString second = r.runs->runFromSelected();
        QVERIFY(!second.isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.jobs().size(), jobs); // g7/gen held at 10: a cache hit
        const auto folder = fugue::RunFolder::open(r.app.dir.path() + "/runs", second);
        QVERIFY(folder.ok());
        QCOMPARE(folder->state().value("auto").toObject().value("g7/gen").toObject().value("seed").toDouble(-1), 10.0);
        const fugue::Result<QJsonObject> embedded = fugue::readEmbeddedWorkflow(out.path() + "/held-2.png");
        QVERIFY(embedded.ok());
        QCOMPARE(embedded->value("run").toObject().value("nodes").toObject().value("g7/gen").toObject().value("auto").toObject()
                     .value("seed").toDouble(-1),
                 10.0);
        QCOMPARE(embedded->value("groups").toObject().value("local/gen").toObject().value("nodes").toObject().value("gen").toObject()
                     .value("inputs").toObject().value("seed"),
                 QJsonValue(11.0));
        QCOMPARE(definitionSeed(), QJsonValue(11.0)); // the canvas's definition is as it was
    }

    // The increment seeds that were held are not advanced by the run; the ones after the node are.
    void runFromHereLeavesAHeldIncrementSeedWhereItWas() {
        RunApp r(kBranches);
        QVERIFY(r.app.open());
        r.app.model.widgets()->setSeedMode("gen", "seed", "increment");
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(!r.runs->start().isEmpty());
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        QTRY_COMPARE(r.state("show"), QStringLiteral("cached"));
        QCOMPARE(r.app.model.widgets()->value("gen", "seed").toInt(), 6); // used 5, shows the next
        r.app.model.widgets()->setValue("rz", "width", 100);
        r.app.model.select({"rz"});
        QVERIFY(!r.runs->runFromSelected().isEmpty());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(r.jobs().size(), 1); // seed 5 again: gen is a cache hit
        QCOMPARE(r.app.model.widgets()->value("gen", "seed").toInt(), 6); // not advanced
        // Run to here on the same node still takes the seed shown.
        QVERIFY(!r.runs->runToSelected().isEmpty());
        QTRY_COMPARE(r.jobs().size(), 2);
        QCOMPARE(r.app.model.widgets()->value("gen", "seed").toInt(), 7);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // A run of the window waits in the queue the CLI's workers share, behind theirs.
    void aWindowRunWaitsItsTurnInTheSharedQueue() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        const fugue::Queue queue(r.app.dir.path() + "/queue");
        // A CLI run is active: its worker holds the engine lock.
        QVERIFY(queue.enqueue("cli-run", "/w/a.fugue", false));
        QVERIFY(queue.activate("cli-run"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());

        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(queue.entries().size(), 2);
        QTest::qWait(200);
        QVERIFY(r.jobs().isEmpty()); // still waiting
        QVERIFY(r.state("gen") != QLatin1String("running"));
        QVERIFY(r.runs->busy() && !r.runs->running());

        QVERIFY(queue.remove(QStringLiteral("cli-run")));
        worker.release();
        QTRY_COMPARE(r.jobs().size(), 1);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // A clear or a cleaning going on holds the result store alone (the store's lock, which a run on another lane has no engine lock to
    // be kept out by): the run waits, with the engine lock let go between its tries, and starts when the clear has ended.
    void aWindowRunWaitsForAClearGoingOnAndThenStarts() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        fugue::RwLock clearing(fugue::RwLock::storePathFor(r.app.dir.path() + "/results"));
        QVERIFY(clearing.tryExclusive());

        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!fugue::Queue(r.app.dir.path() + "/queue").entries().isEmpty());
        QTest::qWait(300); // a few of the window's polls
        QVERIFY(r.jobs().isEmpty());
        QVERIFY(r.runs->busy() && !r.runs->running());
        QTRY_VERIFY(fugue::Lock(r.app.dir.path() + "/engine.lock").tryAcquire()); // another process is not kept out of its turn

        clearing.release();
        QTRY_COMPARE(r.jobs().size(), 1);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // 10.5: a run's end lets go of the result store and evicts to its limit, so the store is not kept for ever and the last run
    // keeps it within its limit (rw_lock.h). Deleting the call that does it at a run's end leaves the seeded result in place and
    // the shared hold held (the next clear or eviction would be refused for as long as the window lives).
    void aWindowRunLetsGoOfTheStoreAndEvictsAtItsEnd() {
        const TinyResultLimit limit;
        RunApp r(kChain);
        QVERIFY(r.app.open());
        const QString seeded = TinyResultLimit::seed(r.app.dir.path());
        fugue::ResultCache results(r.app.dir.path() + "/results");
        QVERIFY(results.contains(seeded));
        QVERIFY(r.runOnce());
        QTRY_VERIFY(!results.contains(seeded));
        fugue::RwLock clearing(fugue::RwLock::storePathFor(r.app.dir.path() + "/results"));
        QTRY_VERIFY(clearing.tryExclusive()); // the window holds nothing of the store between runs
    }

    // The same when the window closes under a run that goes: it ends the run and evicts as a run's end does.
    void aWindowThatClosesUnderARunEvictsAsItsEndDoes() {
        const TinyResultLimit limit;
        RunApp r(kChain, true);
        QVERIFY(r.app.open());
        const QString seeded = TinyResultLimit::seed(r.app.dir.path());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(r.runs->running());
        QVERIFY(fugue::ResultCache(r.app.dir.path() + "/results").contains(seeded)); // a run goes: nothing was evicted yet
        r.close();
        QVERIFY(!fugue::ResultCache(r.app.dir.path() + "/results").contains(seeded));
    }

    // A run started while a check waits on a slow provider waits for the check, then runs.
    void aRunStartedDuringACheckRunsAfterIt() {
        RunApp r(kGraph, true);
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.runs->checkNow();
        QTest::qWait(50); // the check is waiting on describe
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(r.jobs().size(), 1, 10000);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE_WITH_TIMEOUT(r.jobs().size(), 2, 10000);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
    }

    // A run asked for while a check waits on a provider that does not answer starts at once:
    // the check gives way, and is made again later.
    void aRunAskedForDuringAHangingCheckDoesNotWaitForIt() {
        RunApp r(kGraph, true);
        QVERIFY(r.app.open());
        hangACheck(r);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(r.jobs().size(), 1, 5000);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // A window run whose turn comes during a check that hangs starts at once, so the CLI runs
    // queued behind it do not wait either.
    void aWindowRunsTurnDuringAHangingCheckDoesNotWaitForIt() {
        RunApp r(kGraph, true);
        QVERIFY(r.app.open());
        const fugue::Queue queue(r.app.dir.path() + "/queue");
        QVERIFY(queue.enqueue("cli-run", "/w/a.fugue", false));
        QVERIFY(queue.activate("cli-run"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(queue.entries().size(), 2);
        hangACheck(r, true);
        QVERIFY(queue.remove(QStringLiteral("cli-run")));
        worker.release();
        QTRY_COMPARE_WITH_TIMEOUT(r.jobs().size(), 1, 5000);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // A window run whose entry goes just as its turn comes (a `fugue runs cancel` between the
    // window reading the queue and activating its entry) leaves the engine lock free: here
    // the entry cannot be activated at all.
    void aTurnThatCannotBeTakenLeavesTheEngineLockFree() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        const QString queueDir = r.app.dir.path() + "/queue";
        const fugue::Queue queue(queueDir);
        QVERIFY(queue.enqueue("cli-run", "/w/a.fugue", false));
        QVERIFY(queue.activate("cli-run"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(queue.entries().size(), 2);
        QVERIFY(queue.remove(QStringLiteral("cli-run")));
        // No entry in the folder can be renamed (activated) from now on.
        const QFileDevice::Permissions was = QFile::permissions(queueDir);
        QVERIFY(QFile::setPermissions(queueDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        worker.release();
        QTest::qWait(200); // the window has tried its turn a few times
        bool free = false;
        for (int i = 0; i < 20 && !free; ++i) {
            free = worker.tryAcquire();
            if (!free)
                QTest::qWait(20);
        }
        worker.release();
        QVERIFY(QFile::setPermissions(queueDir, was));
        QVERIFY(free);
        QVERIFY(r.jobs().isEmpty());
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // `fugue runs cancel` of a waiting window run takes its entry, then ends its folder. A
    // window that looks in between ends it as cancelled, never with the status it had.
    void aWaitingRunCancelledFromOutsideEndsCancelled() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        const fugue::Queue queue(r.app.dir.path() + "/queue");
        QVERIFY(queue.enqueue("cli-run", "/w/a.fugue", false));
        QVERIFY(queue.activate("cli-run"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(queue.entries().size(), 2);
        const QString run = r.runs->runs().value(0);
        QVERIFY(queue.remove(run)); // and the canceller has not ended the folder yet
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("cancelled"));
        const fugue::Result<fugue::RunFolder> folder = fugue::RunFolder::open(r.app.dir.path() + "/runs", run);
        QVERIFY(folder.ok());
        QCOMPARE(fugue::runStatusName(folder->status()), QStringLiteral("cancelled"));
        QVERIFY(queue.remove(QStringLiteral("cli-run")));
    }

    // Closing the window while a check waits on a provider neither hangs nor crashes.
    void closingDuringACheckIsClean() {
        auto r = std::make_unique<RunApp>(kGraph, true);
        QVERIFY(r->app.open());
        r->runs->checkNow();
        QTest::qWait(50);
        r.reset();
    }

    // Closing the window while a node runs cancels the run, which ends as cancelled: its
    // folder says so (run.done, `ended`), the queue is empty (`fugue runs` lists nothing) and
    // the file-hash memo is saved.
    void closingDuringARunIsClean() {
        auto r = std::make_unique<RunApp>(kGraph, true);
        QVERIFY(r->app.open());
        r->app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r->state("gen"), QStringLiteral("running"));
        const QString run = r->runs->runs().value(0);
        QVERIFY(!run.isEmpty());
        const QString root = r->app.dir.path();
        r->close();

        const fugue::Result<fugue::RunFolder> folder = fugue::RunFolder::open(root + "/runs", run);
        QVERIFY(folder.ok());
        QCOMPARE(fugue::runStatusName(folder->status()), QStringLiteral("cancelled"));
        QVERIFY(folder->state().contains("ended"));
        QCOMPARE(folder->state().value("status").toString(), QStringLiteral("cancelled"));
        const QList<QJsonObject> events = folder->events();
        QVERIFY(std::any_of(events.cbegin(), events.cend(),
                            [](const QJsonObject &e) { return e.value("event") == QLatin1String("run.done"); }));
        QVERIFY(fugue::Queue(root + "/queue").entries().isEmpty());
        QVERIFY(QFileInfo::exists(root + "/hashes.json"));
        r.reset();
    }

    // Escape cancels a run only when nothing else wants it: open node search takes it first.
    void escapeClosesSearchBeforeItCancelsTheRun() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.state("gen"), QStringLiteral("running"));
        QObject *popup = r.app.engine.rootObjects().first()->findChild<QObject *>("nodeSearch");
        QVERIFY(popup);
        QTest::mouseMove(r.app.window, r.app.screen(100, 500));
        r.app.key(Qt::Key_Tab);
        QTRY_VERIFY(popup->property("opened").toBool());
        r.app.key(Qt::Key_Escape);
        // Closed, its 90 ms fade (docs/canvas-look.md 15) done: keys during the fade are still
        // the popup's, and a busy machine stretched a fixed 100 ms wait past it.
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(r.runs->running());
        QCOMPARE(r.state("gen"), QStringLiteral("running"));
        r.app.key(Qt::Key_Escape); // now it is the run's
        QTRY_VERIFY(!r.runs->busy());
    }

    // The links picked by a click do not keep Escape from cancelling the run: one press does both.
    void oneEscapeCancelsTheRunWithALinkSelected() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.state("gen"), QStringLiteral("running"));
        QTest::mouseMove(r.app.window, r.app.screen(100, 500));
        r.app.model.selectLinks({r.app.model.linkRowInto("show", "value")});
        QCOMPARE(r.app.model.linkSelectionRows().size(), 1);
        r.app.key(Qt::Key_Escape);
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY(r.app.model.linkSelectionRows().isEmpty());
    }

    // A frozen node (10.4) shows frozen, between runs and after one.
    void aFrozenNodeShowsFrozen() {
        QFile file((fugueSourceDir() + QStringLiteral("/examples/demo.fugue")));
        QVERIFY(file.open(QIODevice::ReadOnly));
        RunApp r(file.readAll());
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        const QString run = finished.first().at(0).toString();
        const fugue::Result<fugue::RunFolder> folder = fugue::RunFolder::open(r.app.dir.path() + "/runs", run);
        QVERIFY(folder.ok());
        const QString key = folder->state().value("nodes").toObject().value("subject").toObject().value("key").toString();
        QVERIFY(!key.isEmpty());

        fugue::Document document = r.app.model.document();
        document.graph.nodes["subject"].frozen = key;
        r.app.model.setDocument(document);
        // The check of the new document says so. (A check due from before may land first with
        // the old states, so wait for the state, not for any check.)
        QTRY_COMPARE(r.state("subject"), QStringLiteral("frozen"));
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(r.state("subject"), QStringLiteral("frozen"));
        QCOMPARE(r.state("prompt"), QStringLiteral("cached"));
    }

    // Freeze (10.4, #845): the command keeps the result a node shows, even a randomized one that no check can name, as one undo
    // step; a run then serves it and does not make the picture again. Letting go is for a save: nothing unsaved releases it.
    void freezeKeepsTheShownResultAsOneStep() {
        RunApp r(QByteArray(kChain).replace("\"seed\": 5", "\"seed\": {\"auto\": \"random\"}"));
        QVERIFY(r.runOnce());
        const fugue::ResultCache cache(r.app.dir.path() + "/results");
        const auto label = [&] { return r.app.commands.entry("node.freeze").value("label").toString(); };
        const auto frozen = [&](const QString &id = "gen") { return r.app.model.document().graph.nodes.value(id).frozen; };

        r.app.model.select({"gen"});
        QCOMPARE(label(), QStringLiteral("Freeze"));
        QVERIFY(r.app.commands.run("node.freeze"));
        const QString key = frozen();
        QVERIFY(cache.isFrozen(key));
        QCOMPARE(label(), QStringLiteral("Unfreeze"));
        QCOMPARE(r.app.model.undoText(), QStringLiteral("Freeze"));

        const int made = int(r.jobs().size());
        QVERIFY(r.runOnce());
        QCOMPARE(r.state("gen"), QStringLiteral("frozen"));
        QCOMPARE(r.jobs().size(), made);

        // Undo, redo, Unfreeze, delete: the document changes, and the result stays held until a save.
        r.app.model.undo();
        QVERIFY(frozen().isEmpty());
        QVERIFY(cache.isFrozen(key));
        r.app.model.redo();
        QCOMPARE(frozen(), key);
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(frozen().isEmpty());
        QVERIFY(cache.isFrozen(key));
        QVERIFY(r.app.workflows.saveAs(r.app.dir.filePath("flow.fugue")));
        QVERIFY(!cache.isFrozen(key)); // saved without it: the untitled document let go, and the file never held it

        // Undo past the save gives the document the key again: the file holds it.
        r.app.model.undo();
        QCOMPARE(frozen(), key);
        QVERIFY(cache.isFrozen(key));
    }

    // A step undone after a tab switch is the tab's own: it takes nothing from the other tab that holds the key.
    void undoingAFreezeAfterATabSwitchLeavesTheOtherTabsHold() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        const fugue::ResultCache cache(r.app.dir.path() + "/results");
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        const QString key = r.app.model.document().graph.nodes.value("gen").frozen;
        r.app.workflows.duplicateTab(0);
        QCOMPARE(cache.holders(key).size(), 2);
        r.app.workflows.setCurrent(0);
        r.app.model.undo();
        QVERIFY(r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
        QCOMPARE(cache.holders(key).size(), 2);
        QCOMPARE(r.app.workflows.openFrozenKeys(), QSet<QString>{key}); // the other tab's
        QVERIFY(r.app.workflows.saveAs(r.app.dir.filePath("flow.fugue")));
        QCOMPARE(cache.holders(key).size(), 1);
        QVERIFY(r.app.workflows.renameTab(0, "other")); // a file that holds nothing has nothing to move
        QCOMPARE(cache.holders(key).size(), 1);
    }

    // The result a History entry shows is what Freeze keeps, not the newest run's.
    void freezeKeepsTheResultHistoryShows() {
        RunApp r(QByteArray(kChain).replace("\"seed\": 5", "\"seed\": {\"auto\": \"random\"}"));
        const QString file = r.app.dir.filePath("flow.fugue");
        QVERIFY(r.app.workflows.saveAs(file));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        QVERIFY(r.runOnce());
        QVERIFY(r.runOnce());
        const QString first = finished.first().at(0).toString();
        const auto keyIn = [&](const QString &run) {
            return fugue::RunFolder::open(r.app.dir.path() + "/runs", run)->state().value("nodes").toObject().value("gen").toObject().value("key").toString();
        };
        QVERIFY(keyIn(first) != keyIn(finished.last().at(0).toString()));
        // An older Fugue's events have no key: run.json has.
        const QString key = keyIn(first);
        QFile log(r.app.dir.path() + "/runs/" + first + "/events.jsonl");
        QVERIFY(log.open(QIODevice::ReadWrite));
        const QByteArray without = log.readAll().replace(key.toUtf8(), "").replace("\"key\":\"\",", "").replace(",\"key\":\"\"", "");
        QVERIFY(without.size() < log.size());
        log.resize(0);
        log.seek(0);
        log.write(without);
        log.close();
        QSignalSpy events(r.service.get(), &RunService::event);
        QVERIFY(r.runs->showResults(first, file));
        QTRY_VERIFY(!events.isEmpty() && events.last().at(1).toJsonObject().value("event").toString() == QLatin1String("run.done"));
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        QCOMPARE(r.app.model.document().graph.nodes.value("gen").frozen, key);
    }

    // Before the first run here, the check's key names the result the cache has; an edit makes that the key of another document,
    // until the next check.
    void theChecksKeyIsNotUsedAfterAnEdit() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        QSignalSpy checked(r.runs.get(), &CanvasRuns::checkApplied);
        QVERIFY(r.app.workflows.openText(QString::fromUtf8(kChain)));
        QTRY_VERIFY(!checked.isEmpty());
        r.app.model.select({"gen"});
        r.app.model.widgets()->setText("gen", "seed", "6");
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
        QVERIFY2(r.app.workflows.notice().contains("Run it first"), qPrintable(r.app.workflows.notice()));
        checked.clear();
        r.app.model.undo();
        QTRY_VERIFY(!checked.isEmpty());
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(!r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
    }

    // A frozen result that is gone: the node is frozen again, to the result it shows now, in one step.
    void aNodeWhoseFrozenResultIsGoneIsFrozenAgain() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        r.app.model.select({"gen"});
        r.app.model.setFrozenKeys({{"gen", "sha256:" + QString(64, 'a')}}, "Freeze");
        QCOMPARE(r.app.commands.entry("node.freeze").value("label").toString(), QStringLiteral("Freeze"));
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(fugue::ResultCache(r.app.dir.path() + "/results").isFrozen(r.app.model.document().graph.nodes.value("gen").frozen));
    }

    // No edit, undo, tab shown or run event reads the drive the document is on (it may stall); a run reads it once, on its own thread.
    void holdingAResultReadsTheDocumentsDriveOnlyAtOpenAndSave() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        QVERIFY(r.app.workflows.saveAs(r.app.dir.filePath("flow.fugue")));
        std::atomic<int> here{0}, elsewhere{0};
        QThread *window = QThread::currentThread();
        fugue::setMountLookup([&, window](const QString &) {
            ++(QThread::currentThread() == window ? here : elsewhere);
            return QString("/");
        });
        const auto back = qScopeGuard([] { fugue::setMountLookup({}); });
        r.app.model.select({"words", "gen", "rz"});
        QVERIFY(r.app.commands.run("node.freeze"));
        const QSet<QString> keys = fugue::frozenKeys(r.app.model.document());
        QCOMPARE(keys.size(), 3);
        QVERIFY(fugue::ResultCache(r.app.dir.path() + "/results").isFrozen(*keys.begin()));
        r.app.model.undo();
        r.app.model.redo();
        r.app.workflows.newWorkflow();
        r.app.workflows.setCurrent(0);
        QVERIFY(r.runOnce());
        QCOMPARE(r.state("gen"), QStringLiteral("frozen"));
        QCOMPARE(here.load(), 0);
        QVERIFY2(elsewhere.load() <= 1, qPrintable(QString::number(elsewhere.load())));
    }

    // Save As over a file another tab has open: that tab's document still names its key, and the file's holder keeps it.
    void savingOverAnotherTabsFileKeepsWhatThatTabHolds() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        const fugue::ResultCache cache(r.app.dir.path() + "/results");
        const QString file = r.app.dir.filePath("flow.fugue");
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        const QString key = r.app.model.document().graph.nodes.value("gen").frozen;
        QVERIFY(r.app.workflows.saveAs(file));
        r.app.workflows.newWorkflow();
        QVERIFY(r.app.workflows.saveAs(file));
        QVERIFY(cache.isFrozen(key));
    }

    // Saved, and the file could not take hold: the untitled document does not let go.
    void anUntitledDocumentKeepsWhatItsFileCouldNotTake() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        const fugue::ResultCache cache(r.app.dir.path() + "/results");
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        const QString key = r.app.model.document().graph.nodes.value("gen").frozen;
        QVERIFY(QFile::remove(r.app.dir.path() + "/results/keys/" + key.mid(7) + ".json"));
        QVERIFY(r.app.workflows.saveAs(r.app.dir.filePath("flow.fugue")));
        QVERIFY(cache.isFrozen(key));
    }

    // A copy that lands inside a group is every copy's too.
    void aPasteIntoAGroupIsNotFrozen() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        r.app.model.select({"rz"});
        r.app.model.groups()->makeGroup(false);
        const QString instance = r.app.model.selectedIds().value(0);
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        const QString copied = r.app.model.copySelection();
        QVERIFY(r.app.model.groups()->enterGroup(instance));
        r.app.model.groups()->dismiss();
        const QStringList pasted = r.app.model.paste(copied);
        QCOMPARE(pasted.size(), 1);
        QVERIFY(r.app.model.scopeDocument().graph.nodes.value(pasted.first()).frozen.isEmpty());
        QVERIFY2(r.app.model.groups()->notice().contains("unfrozen"), qPrintable(r.app.model.groups()->notice()));
    }

    // Inside a group one frozen result would be every copy's: Make group unfreezes in the same step and says so.
    void makeGroupUnfreezesAndSaysSo() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        r.app.model.groups()->makeGroup(false);
        QVERIFY(fugue::frozenKeys(r.app.model.document()).isEmpty());
        QVERIFY2(r.app.model.groups()->notice().contains("unfrozen"), qPrintable(r.app.model.groups()->notice()));
        r.app.model.undo();
        QVERIFY(!r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
    }

    // Freeze then Save is enough: the file holds the result, though no run ever named it. Two files that hold it, one of which never
    // ran, each hold it alone (Save As, then Unfreeze in the original).
    void aSavedFileHoldsItsFrozenResultWithoutAnotherRun() {
        RunApp r(kChain);
        QVERIFY(r.runOnce());
        const QString root = r.app.dir.path() + "/results";
        const auto offered = [&] {
            const QList<fugue::FrozenResult> all = fugue::frozenResults(fugue::ResultCache(root), {}, {});
            return all.size() == 1 && all.first().releasable();
        };
        const auto frozen = [&] { return fugue::ResultCache(root).frozen().size() == 1; };
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        const QString first = r.app.dir.filePath("first.fugue"), second = r.app.dir.filePath("second.fugue");
        QVERIFY(r.app.workflows.saveAs(first));
        QVERIFY(frozen());
        QVERIFY(!offered());

        QVERIFY(r.app.workflows.saveAs(second));
        r.app.workflows.newWorkflow();
        r.app.workflows.closeTab(0);
        QVERIFY(r.app.workflows.openPath(first));
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
        QVERIFY(r.app.workflows.save());
        QVERIFY2(frozen(), "the second file still holds it");
        QVERIFY(!offered());

        QVERIFY(r.app.workflows.openPath(second));
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(r.app.workflows.save());
        QVERIFY(!frozen());
    }

    // A node that cannot be frozen is said in words, where the canvas says such things; the others are frozen.
    void freezeSaysWhatItCouldNotFreeze() {
        RunApp r(kChain);
        r.app.model.select({"gen"});
        QVERIFY(r.app.commands.run("node.freeze")); // it has not run: no result to keep
        QVERIFY(r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
        QVERIFY2(r.app.workflows.notice().contains("Run it first"), qPrintable(r.app.workflows.notice()));

        QVERIFY(r.runOnce());
        r.app.workflows.dismissNotice();
        r.app.model.select({"gen", "show"}); // a Preview makes nothing to keep
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(!r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
        QVERIFY(r.app.model.document().graph.nodes.value("show").frozen.isEmpty());
        QVERIFY2(r.app.workflows.notice().contains("could not be frozen") && r.app.workflows.notice().contains("nothing to keep"),
                 qPrintable(r.app.workflows.notice()));
        QCOMPARE(r.app.model.undoText(), QStringLiteral("Freeze")); // the one that could be frozen is one step
        // All that can be frozen are: the same selection unfreezes.
        QCOMPARE(r.app.commands.entry("node.freeze").value("label").toString(), QStringLiteral("Unfreeze"));
        QVERIFY(r.app.commands.run("node.freeze"));
        QVERIFY(r.app.model.document().graph.nodes.value("gen").frozen.isEmpty());
    }

    // Run first (Ctrl+Shift+Enter) goes ahead of the waiting runs, the CLI's included.
    void runFirstGoesAheadOfTheWaitingRuns() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        const fugue::Queue queue(r.app.dir.path() + "/queue");
        QVERIFY(queue.enqueue("cli-active", "/w/a.fugue", false));
        QVERIFY(queue.activate("cli-active"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());
        QVERIFY(queue.enqueue("cli-waiting", "/w/b.fugue", false));

        r.app.key(Qt::Key_Return, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(queue.entries().size(), 3);
        const QList<fugue::QueueEntry> entries = queue.entries();
        QCOMPARE(entries.at(0).run, QStringLiteral("cli-active"));
        QCOMPARE(entries.at(1).run, r.runs->runs().value(0));
        QCOMPARE(entries.at(2).run, QStringLiteral("cli-waiting"));
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // #264: a node of a pack that is not installed, plain or inside a group instance, says in words
    // which pack it needs (the display name the workflow records), with the full text in the chip's
    // tooltip detail, and its Install… button asks for the pack as the banner's does.
    void aNodeOfAMissingPackSaysWhichPackAndOffersToInstall() {
        const QString packs = fugue::packsDir();
        FUGUE_REQUIRE_TEST_HOME(packs);
        QDir(packs).removeRecursively();
        RunApp r(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "plain": {"type": "io.example.tools/say", "version": "1.0.0"},
    "wrap": {"type": "local/wrap", "version": "1.0.0"}
  }},
  "groups": {"local/wrap": {"name": "Wrap", "version": "1.0.0",
    "inputs": [{"name": "threshold", "label": "Threshold", "section": "Advanced", "targets": ["find.threshold"]}],
    "outputs": [],
    "nodes": {"find": {"type": "io.example.tools/say", "version": "1.0.0"}}}},
  "requires": {"packs": {"io.example.tools": {"version": "1.0.0", "source": "example.com:tools.git", "name": "Say Words"}}},
  "layout": {"nodes": {"plain": {"pos": [0, 0]}, "wrap": {"pos": [300, 0]}}}
})");
        QVERIFY(r.app.open());
        r.app.workflows.dismissPendingTrust(); // the question about the packs is not under test
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.runs->start();
        QTRY_COMPARE(finished.size(), 1);
        const QStringList both{"plain", "wrap"};
        for (const QString &node : both) {
            QTRY_COMPARE(r.role(node, NodeList::Error).toString(), QStringLiteral("Needs the Say Words pack"));
            const QVariantMap pack = r.role(node, NodeList::ErrorPack).toMap();
            QCOMPARE(pack.value("id").toString(), QStringLiteral("io.example.tools"));
            QVERIFY(pack.value("installable").toBool());
            QVERIFY2(r.role(node, NodeList::ErrorDetail).toString().contains("is not installed"),
                     qPrintable(r.role(node, NodeList::ErrorDetail).toString()));
        }
        // The group's own detail names the inner node, as the technical text did.
        QVERIFY(r.role("wrap", NodeList::ErrorDetail).toString().contains("wrap/find"));

        QSignalSpy install(&r.app.workflows, &fugue::Workflows::packInstallRequested);
        QQuickItem *card = item(r.app.window->contentItem(), "node-wrap");
        QVERIFY(card);
        QQuickItem *button = nullptr;
        QTRY_VERIFY((button = item(card, "installPackChip")) && button->isVisible());
        QTest::mouseClick(r.app.window, Qt::LeftButton, {},
                          button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        QCOMPARE(install.size(), 1);
        QCOMPARE(install.first().at(0).toString(), QStringLiteral("example.com:tools.git"));
        QCOMPARE(install.first().at(1).toString(), QString());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // #70: a pack installed between two runs is what the next run runs, with no restart, and so
    // is its update (a new version, trusted again): the run thread reloads between runs.
    void aReloadBetweenTwoRunsRunsTheNewTypes() {
        if (!fugue::sandbox::available())
            QSKIP("a pack's program runs in the sandbox, and bubblewrap or user namespaces are not available here");
        const QString packs = fugue::packsDir();
        FUGUE_REQUIRE_TEST_HOME(packs);
        QDir(packs).removeRecursively();
        // ctest keeps a test's home between runs: a yes an earlier run left was sealed with the digest of that run's pack and
        // Fugue, and trust() before the pack is loaded keeps it, so the run after the reload would be refused as untrusted.
        QVERIFY(fugue::TrustStore().forget("io.example.tools").isEmpty());
        RunApp r(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "say": {"type": "io.example.tools/say", "version": "1.0.0"},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "say.text"}}}
  }},
  "layout": {"nodes": {"say": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
})");
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.runs->start();
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.at(0).at(1).toString(), QStringLiteral("failed")); // not installed

        fugue::TrustStore trust;
        QVERIFY(writeSayPack(packs, "first"));
        QVERIFY(trust.trust("io.example.tools", "1.0.0").isEmpty());
        r.app.reloader->reload();
        QVERIFY(!r.role("say", NodeList::Missing).toBool());
        r.runs->start();
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY2(finished.at(1).at(1).toString() == QStringLiteral("ok"), qPrintable(QJsonDocument::fromVariant(r.runs->errors()).toJson()));
        QCOMPARE(r.role("show", NodeList::ThumbnailText).toString(), QStringLiteral("first"));

        // The update: new files at a new version. The workflow still records 1.0.0, a minor
        // step behind, which loads and runs (3.6).
        QVERIFY(writeSayPack(packs, "second", "1.1.0"));
        QVERIFY(trust.trust("io.example.tools", "1.1.0").isEmpty());
        r.app.reloader->reload();
        r.runs->start();
        QTRY_COMPARE(finished.size(), 3);
        QCOMPARE(finished.at(2).at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.role("show", NodeList::ThumbnailText).toString(), QStringLiteral("second"));

        // Updated while a run waits its turn: the run was compiled and trusted for 1.1.0, so it
        // fails rather than run 1.2.0's files, which nobody trusted (3.6, 6.7).
        const fugue::Queue queue(r.app.dir.path() + "/queue");
        QVERIFY(queue.enqueue("cli-run", "/w/a.fugue", false));
        QVERIFY(queue.activate("cli-run"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());
        r.runs->start();
        QTRY_COMPARE(queue.entries().size(), 2);
        QVERIFY(writeSayPack(packs, "third", "1.2.0"));
        r.app.reloader->reload();
        QVERIFY(queue.remove(QStringLiteral("cli-run")));
        worker.release();
        QTRY_COMPARE(finished.size(), 4);
        QCOMPARE(finished.at(3).at(1).toString(), QStringLiteral("failed"));
        QTRY_VERIFY(!r.runs->errors().isEmpty());
        QCOMPARE(r.runs->errors().first().toMap().value("code").toString(), QStringLiteral("node_version_mismatch"));
        QCOMPARE(r.role("show", NodeList::ThumbnailText).toString(), QStringLiteral("second"));
        QVERIFY(QFile::exists(packs + "/io.example.tools/say/run.sh"));
        r.close();
        QDir(packs).removeRecursively();
    }

    // #65: a command node's `preview` line (7.2) is its picture while it runs, at full strength;
    // its result has no picture, so the preview stays. When it runs again, that picture is the
    // last run's and is drawn at half strength until the new run's preview comes.
    void aCommandNodesPreviewShowsOnTheNodeWhileItRuns() {
        if (!fugue::sandbox::available())
            QSKIP("a pack's program runs in the sandbox, and bubblewrap or user namespaces are not available here");
        const QString packs = fugue::packsDir();
        FUGUE_REQUIRE_TEST_HOME(packs);
        QDir(packs).removeRecursively();
        // Each run waits for the file `preview` in the node's folder, shows step.png, then waits for `result`: the
        // test decides when each step happens, and removes both files between the runs. (The folder is read-only to
        // the program, so it cannot count its runs there: a script that did ran its second run straight through on
        // the first run's files, and the test saw a finished node under load, #939.)
        const QByteArray script = QByteArray(R"(cat > /dev/null
wait_for() { for i in $(seq 1 400); do [ -e "$FUGUE_NODE_DIR/$1" ] && return; sleep 0.05; done; }
wait_for preview
echo iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg== | base64 -d > step.png
echo '{"op": "preview", "image": {"path": "step.png"}}'
wait_for result
echo '{"outputs": {"text": "painted"}}'
)");
        QVERIFY(writeToolsPack(packs, "paint", script, "1.0.0", {{"deterministic", false}}));
        fugue::TrustStore trust;
        QVERIFY(trust.forget("io.example.tools").isEmpty()); // an earlier run's yes, sealed with another digest (the home is kept)
        // Sealed with this folder's digest: trust() alone takes the digest of the pack the loader last parsed under this id and
        // version, in this process the say pack of aReloadBetweenTwoRunsRunsTheNewTypes when both run in one process (unsharded), and
        // this pack then failed as untrusted (#796).
        QVERIFY(trust.trust("io.example.tools", "1.0.0", fugue::packSecretsDigestOfFolder(packs + "/io.example.tools")).isEmpty());
        RunApp r(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "paint": {"type": "io.example.tools/paint", "version": "1.0.0"},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "paint.text"}}}
  }},
  "layout": {"nodes": {"paint": {"pos": [0, 0]}, "show": {"pos": [300, 0]}}}
})");
        QVERIFY(r.app.open());
        const QString dir = packs + "/io.example.tools/paint/";
        auto touch = [&](const QString &name) { QVERIFY(pack_fixture::writeFile(dir + name, "")); };
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);

        r.runs->start();
        QTRY_COMPARE(r.state("paint"), QStringLiteral("running"));
        QVERIFY(r.role("paint", NodeList::Thumbnail).toString().isEmpty());
        touch("preview");
        QTRY_VERIFY(!r.role("paint", NodeList::Thumbnail).toString().isEmpty());
        const QString first = r.role("paint", NodeList::Thumbnail).toString();
        QVERIFY(!QImage(QUrl(first).toLocalFile()).isNull());
        QCOMPARE(r.state("paint"), QStringLiteral("running"));
        QVERIFY(!r.role("paint", NodeList::ThumbnailDim).toBool());
        touch("result");
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.at(0).at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(r.role("paint", NodeList::Thumbnail).toString(), first);
        QVERIFY(!r.role("paint", NodeList::ThumbnailDim).toBool());

        QVERIFY(QFile::remove(dir + "preview") && QFile::remove(dir + "result"));
        r.runs->start();
        QTRY_COMPARE(r.state("paint"), QStringLiteral("running"));
        QCOMPARE(r.role("paint", NodeList::Thumbnail).toString(), first);
        QVERIFY(r.role("paint", NodeList::ThumbnailDim).toBool());
        touch("preview");
        QTRY_VERIFY(r.role("paint", NodeList::Thumbnail).toString() != first);
        QVERIFY(!r.role("paint", NodeList::ThumbnailDim).toBool());
        touch("result");
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(r.app.warnings.isEmpty());
        r.close();
        QDir(packs).removeRecursively();
    }

    // The demo workflow that ships (examples/demo.fugue) runs from the window: CPU nodes only.
    void theDemoRuns() {
        QFile file((fugueSourceDir() + QStringLiteral("/examples/demo.fugue")));
        QVERIFY(file.open(QIODevice::ReadOnly));
        RunApp r(file.readAll());
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        for (const char *node : {"subject", "style", "prompt", "size", "show-prompt", "show-size"})
            QCOMPARE(r.state(node), QStringLiteral("cached"));
        bool shown = false;
        for (const QVariant &port : r.role("size", NodeList::Outputs).toList())
            shown |= port.toMap().value("value") == "768";
        QVERIFY(shown);
        QVERIFY(r.app.warnings.isEmpty());
    }

    // ---- The run toolbar and the Queue area (#60) ----

    static void click(const RunApp &r, QQuickItem *target) {
        QVERIFY(target);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {},
                          target->mapToScene(QPointF(target->width() / 2, target->height() / 2)).toPoint());
    }
    // An item by name in the window, the overlay where menus draw included.
    static QQuickItem *named(const RunApp &r, const QString &name) {
        QQuickItem *root = r.app.window->contentItem();
        while (root->parentItem())
            root = root->parentItem();
        return item(root, name);
    }

    // Run and Cancel on the toolbar start and end the window's run as the keys do; the toolbar
    // floats at the top edge, centered, and its Run is the one highlighted button.
    void theToolbarStartsARunAndCancelsIt() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QQuickItem *toolbar = qvariant_cast<QQuickItem *>(named(r, "runToolbar")->property("surface"));
        QVERIFY(toolbar);
        QCOMPARE(toolbar->y(), 4 * r.app.theme.look()->property("unit").toReal());
        QVERIFY(qAbs(toolbar->x() + toolbar->width() / 2 - toolbar->parentItem()->width() / 2) <= 1);
        QVERIFY(!named(r, "runCancelButton")->isEnabled());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        click(r, named(r, "runButton"));
        QTRY_COMPARE(r.jobs().size(), 1);
        QTRY_VERIFY(named(r, "runCancelButton")->isEnabled());
        r.app.commands.setHandler("run.cancel", [] {}); // the command may be another surface's (the App's); the toolbar's is the graph's
        click(r, named(r, "runCancelButton"));
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("cancelled"));
        QTRY_VERIFY(!named(r, "runCancelButton")->isEnabled());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The split menu is the Run menu's rows: Run first and Run to here start the run as their keys do.
    void theSplitMenuHoldsTheRunCommands() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        r.app.model.select({"gen"});
        click(r, named(r, "runMenuButton"));
        QQuickItem *menu = nullptr;
        QTRY_VERIFY((menu = named(r, "menuItem-run.to-here")) && menu->isVisible());
        QVERIFY(named(r, "menuItem-run.start"));
        QVERIFY(named(r, "menuItem-run.start-first"));
        QVERIFY(named(r, "menuItem-run.cancel"));
        QVERIFY(menu->isEnabled());
        click(r, menu);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
    }

    // The batch count makes that many runs of one Run, in order, each with the seed shown then.
    void theBatchCountMakesSeveralRunsInOrder() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        click(r, named(r, "runBatchMore"));
        click(r, named(r, "runBatchMore"));
        QCOMPARE(r.runs->batch(), 3);
        QCOMPARE(named(r, "runBatchCount")->property("text").toString(), QString::fromUtf8("\u00d73"));
        click(r, named(r, "runButton"));
        QCOMPARE(r.runs->count(), 3);
        QCOMPARE(r.runs->runs().size(), 3);
        QTRY_COMPARE(r.jobs().size(), 1);
        // The count is kept for the next time the window opens.
        QFile saved(r.app.dir.path() + "/run-bar.json");
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(saved.readAll()).object().value("batch").toInt(), 3);
        // Cancel until nothing is left: each cancel stops one run, and the next starts when the machine gets to it.
        QTRY_VERIFY((r.runs->cancel(), !r.runs->busy()));

        // Up to the one node, each run has its own seed, in the order they were asked for.
        r.app.model.widgets()->setSeedMode("gen", "seed", "increment");
        r.app.model.select({"gen"});
        const int base = r.app.model.widgets()->value("gen", "seed").toInt();
        const int before = r.jobs().size();
        r.app.key(Qt::Key_Return, Qt::ShiftModifier);
        QCOMPARE(r.runs->count(), 3);
        for (int i = 0; i < 3; ++i) {
            QTRY_COMPARE(r.jobs().size(), before + i + 1);
            QJsonObject params;
            r.onFake([&](FakeProvider &f) { params = f.submitted(f.jobs().at(before + i)).params; });
            QCOMPARE(params.value("seed").toInt(), base + i);
            r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(before + i), {{"image.png", png(64, 64)}}); });
        }
        QTRY_VERIFY(!r.runs->busy());
        r.runs->setBatch(1);
        QCOMPARE(r.runs->batch(), 1);
        click(r, named(r, "runBatchLess"));
        QCOMPARE(r.runs->batch(), 1); // not below one
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The toolbar moves anywhere in the window, across as well as up and down, and the place is kept
    // in the state file as fractions of its room; the keys move it from the grip, Shift in bigger
    // steps; the View menu's command hides it and shows it again (#120).
    void theToolbarMovesFreelyAndRemembersItsPlace() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QQuickItem *grip = named(r, "runToolbarGrip");
        QVERIFY(grip);
        QQuickItem *toolbar = qvariant_cast<QQuickItem *>(named(r, "runToolbar")->property("surface"));
        QVERIFY(toolbar);
        QQuickItem *area = toolbar->parentItem();
        const qreal unit = r.app.theme.look()->property("unit").toReal();
        QCOMPARE(r.bar->place(), QPointF(0.5, 0));
        const QPoint from = grip->mapToScene(QPointF(grip->width() / 2, grip->height() / 2)).toPoint();
        QTest::mousePress(r.app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 10; ++i)
            QTest::mouseMove(r.app.window, from + QPoint(-30 * i, 20 * i));
        QTest::mouseRelease(r.app.window, Qt::LeftButton, {}, from + QPoint(-300, 200));
        // Left and down of where it was, both axes remembered (the drag may be pulled to an edge).
        QTRY_VERIFY2(r.bar->place().x() < 0.5 && r.bar->place().y() > 0, qPrintable(QStringLiteral("%1,%2").arg(r.bar->place().x()).arg(r.bar->place().y())));
        QVERIFY(toolbar->x() < (area->width() - toolbar->width()) / 2);
        QVERIFY(toolbar->y() > 4 * unit);
        QFile saved(r.app.dir.path() + "/run-bar.json");
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QJsonObject kept = QJsonDocument::fromJson(saved.readAll()).object();
        QVERIFY(!kept.contains("dock"));
        QCOMPARE(kept.value("place").toObject().value("x").toDouble(), r.bar->place().x());

        // Dragged far outside, it stays inside the window, 4u from the edge.
        const QPoint grip2 = grip->mapToScene(QPointF(grip->width() / 2, grip->height() / 2)).toPoint();
        QTest::mousePress(r.app.window, Qt::LeftButton, {}, grip2);
        for (int i = 1; i <= 10; ++i)
            QTest::mouseMove(r.app.window, grip2 + QPoint(-200 * i, 0));
        QTest::mouseRelease(r.app.window, Qt::LeftButton, {}, grip2 + QPoint(-2000, 0));
        QTRY_COMPARE(r.bar->place().x(), 0.0);
        QCOMPARE(toolbar->x(), 4 * unit);

        // The keys from the grip: Right moves it by 2u, Shift by 10u; Down likewise.
        grip->forceActiveFocus();
        const qreal x0 = toolbar->x(), y0 = toolbar->y();
        r.app.key(Qt::Key_Right);
        QTRY_COMPARE(toolbar->x(), x0 + 2 * unit);
        r.app.key(Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE(toolbar->x(), x0 + 12 * unit);
        r.app.key(Qt::Key_Down);
        QTRY_COMPARE(toolbar->y(), y0 + 2 * unit);
        r.app.key(Qt::Key_Up, Qt::ShiftModifier);
        QTRY_COMPARE(toolbar->y(), qMax(4 * unit, y0 - 8 * unit));
        // Far enough to the right and it stops at the edge.
        for (int i = 0; i < 200 && toolbar->x() + toolbar->width() + 4 * unit < area->width(); ++i)
            r.app.key(Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE(r.bar->place().x(), 1.0);
        QCOMPARE(toolbar->x() + toolbar->width(), area->width() - 4 * unit);

        // A smaller window keeps the bar inside, at the same relative place.
        const QSize before = r.app.window->size();
        r.app.window->resize(before.width() * 3 / 4, before.height() * 3 / 4);
        // The area is the canvas: the window less the tab strip on its left (#159).
        QTRY_COMPARE(area->width(), qreal(before.width() * 3 / 4) - area->mapToScene(QPointF(0, 0)).x());
        QTRY_COMPARE(toolbar->x() + toolbar->width(), area->width() - 4 * unit);
        QVERIFY(toolbar->y() + toolbar->height() <= area->height());
        r.app.window->resize(before);

        QVERIFY(r.app.commands.trigger("view.toggle-run-toolbar"));
        QTRY_VERIFY(!named(r, "runToolbar"));
        QVERIFY(r.app.commands.trigger("view.toggle-run-toolbar"));
        QTRY_VERIFY(named(r, "runToolbar"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Not a check: with FUGUE_SHOT_DIR set, saves a finished text-to-image workflow with its pictures
    // on the nodes as <dir>/results.png and results-light.png (#94). The provider is the fake one, and
    // the picture it hands back is the one the z-image-turbo template ships as its preview (made with
    // Fugue from this very prompt, no one's own).
    // Not a check: the frames of the README header (docs/recording-screenshots.md, scripts/make-header.sh).
    // Skips unless FUGUE_HEADER_DIR names a folder. The text-to-image template's canvas with its nodes
    // taken away one by one (frame-0..6, the last one is the whole graph), then the finished run with the
    // fake provider handing back the template's own preview picture (frame-result).
    void savesHeaderFrames() {
        const QString dir = qEnvironmentVariable("FUGUE_HEADER_DIR");
        if (dir.isEmpty())
            QSKIP("set FUGUE_HEADER_DIR to save the README header frames");
        const QString base = QFINDTESTDATA("../../templates/text-to-image");
        QFile file(base + "/workflow.fugue");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto crop = [](RunApp &r) {
            const QImage shot = test_support::grab(r.app.window).convertToFormat(QImage::Format_ARGB32);
            const QRect area = QRectF(r.app.canvas->mapToScene(QPointF(0, 0)), QSizeF(r.app.canvas->width(), r.app.canvas->height())).toRect();
            return shot.copy(area.intersected(shot.rect()));
        };
        const auto prepare = [](RunApp &r) {
            r.app.window->resize(1700, 760);
            r.app.workflows.dismissPendingTrust();
            r.app.workflows.dismissNotice();
            QTest::qWait(300);
            r.app.model.select({});
            r.app.model.requestFit();
            QTest::qWait(800);
        };
        {
            RunApp r(file.readAll(), false, imageDescription(), Look{{}, 8});
            QVERIFY(r.app.open());
            prepare(r);
            // Building order is the reverse of this list.
            const QStringList order{"save", "preview", "generate", "size", "prompt", "style", "subject"};
            int frame = order.size();
            QVERIFY(crop(r).save(QString("%1/frame-%2.png").arg(dir).arg(frame)));
            for (const QString &id : order) {
                --frame;
                r.app.model.select({id});
                r.app.model.deleteSelection();
                QTest::qWait(250);
                if (frame > 0)
                    QVERIFY(crop(r).save(QString("%1/frame-%2.png").arg(dir).arg(frame)));
            }
        }
        QFile again(base + "/workflow.fugue");
        QVERIFY(again.open(QIODevice::ReadOnly));
        QByteArray bytes;
        {
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            QVERIFY(QImage(base + "/preview.webp").save(&buffer, "PNG"));
        }
        RunApp r(again.readAll(), false, imageDescription(), Look{{}, 8});
        QVERIFY(r.app.open());
        prepare(r);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", bytes}}); });
        QTRY_COMPARE(finished.size(), 1);
        QTest::qWait(300);
        r.app.model.select({});
        QTest::qWait(1200);
        QVERIFY(crop(r).save(dir + "/frame-result.png"));
    }

    void savesFinishedWorkflowsWhenAsked_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("file");
        QTest::newRow("dark") << QString() << "results.png";
        QTest::newRow("light") << "catppuccin-latte" << "results-light.png";
    }
    void savesFinishedWorkflowsWhenAsked() {
        const QString dir = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the README screenshot");
        QFETCH(QString, theme);
        QFETCH(QString, file);
        const auto picture = [](const QString &template_) {
            const QImage image(QFINDTESTDATA("../../templates/" + template_ + "/preview.webp"));
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, "PNG");
            return bytes;
        };
        const QByteArray fox = picture("z-image-turbo");
        QVERIFY(!fox.isEmpty());
        RunApp r(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "fox-prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox in fresh snow, morning light, photo"}},
    "fox": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "fox-prompt.text"}, "seed": 7}},
    "fox-show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "fox.image"}}}
  }},
  "layout": {"nodes": {"fox-prompt": {"pos": [0, 0]}, "fox": {"pos": [320, 0]}, "fox-show": {"pos": [640, 0]}}}
})", false, imageDescription(), Look{theme, 8});
        QVERIFY(r.app.open());
        r.app.window->resize(1600, 1000);
        r.app.workflows.dismissPendingTrust();
        r.app.workflows.dismissNotice();
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", fox}}); });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        QTest::qWait(300);
        r.app.model.select({});
        r.app.model.requestFit();
        QTest::qWait(1200); // the thumbnails load
        // The run's total ("Done in 0:00") floats at the top right and would stretch the trimmed picture to it.
        if (QQuickItem *pill = item(r.app.window->contentItem(), "runPillBox"))
            pill->setVisible(false);
        QTest::qWait(100);
        QVERIFY(readme_shot::graphOnly(r.app.window, r.app.canvas).save(dir + "/" + file));
    }

    // The toolbar's queue button and Alt+Q toggle the one Queue area (#648): it takes the bottom of the Graph's area, the button shows
    // it is on, and either closes it again. Its rows are the queue's.
    void theQueueButtonAndAltQToggleTheQueueArea() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QVERIFY(!named(r, "queueArea"));
        QVERIFY(!named(r, "runQueueButton")->property("current").toBool());
        click(r, named(r, "runQueueButton"));
        QQuickItem *area = nullptr;
        QTRY_VERIFY((area = named(r, "queueArea")) && area->isVisible());
        QCOMPARE(r.app.workspace.viewOf(2), QString("queue"));
        QTRY_VERIFY(named(r, "runQueueButton")->property("current").toBool());
        QTRY_VERIFY(r.queue->watching());
        QQuickItem *graph = r.app.canvas;
        QVERIFY(area->mapToScene(QPointF(0, 0)).y() >= graph->mapToScene(QPointF(0, graph->height())).y());
        r.app.key(Qt::Key_Q, Qt::AltModifier);
        QTRY_VERIFY(!named(r, "queueArea"));
        QTRY_VERIFY(!r.queue->watching());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The Queue area lists this window's runs and a CLI run in one queue; "move to front" reorders the
    // waiting ones, "cancel" takes a run out whoever started it.
    void theQueueAreaListsCliRunsAndReordersAndCancels() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        const QString runs = r.app.dir.path() + "/runs";
        const fugue::Queue queue(r.app.dir.path() + "/queue");
        // A CLI run is going: its worker holds the engine lock. Another waits behind it.
        const auto cliRun = [&](const QString &id) {
            const fugue::Result<fugue::RunFolder> folder = fugue::RunFolder::create(runs, id);
            QVERIFY(folder.ok());
            QVERIFY(folder->queued("/w/cli.fugue"));
            QVERIFY(queue.enqueue(id, "/w/cli.fugue", false));
        };
        cliRun("cli-going");
        QVERIFY(queue.activate("cli-going"));
        fugue::Lock worker(r.app.dir.path() + "/engine.lock");
        QVERIFY(worker.tryAcquire());
        cliRun("cli-waiting");

        click(r, named(r, "runButton"));
        click(r, named(r, "runButton"));
        QTRY_COMPARE(queue.entries().size(), 4);
        QCOMPARE(r.runs->runs().size(), 2);
        const QString first = r.runs->runs().at(0), second = r.runs->runs().at(1);

        QVERIFY(!named(r, "queueArea"));
        r.app.key(Qt::Key_Q, Qt::AltModifier);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = named(r, "queueArea")) && panel->isVisible());
        QTRY_VERIFY(named(r, "queueEntry-cli-going"));
        QVERIFY(named(r, "queueEntry-cli-waiting"));
        QVERIFY(named(r, "queueEntry-" + first));
        QVERIFY(named(r, "queueEntry-" + second));
        QCOMPARE(named(r, "queueEntry-cli-going")->findChild<QQuickItem *>("queueDetail")->property("text").toString(),
                 QStringLiteral("Starting · from the command line"));
        QVERIFY(named(r, "queueFront-" + first)->isVisible() && !named(r, "queueFront-cli-going")->isVisible());
        QCOMPARE(r.queue->count(), 4);

        // Move the last run to the front of the waiting ones.
        QVERIFY(!named(r, "queueFront-cli-waiting")->isEnabled()); // already first of the waiting ones
        QVERIFY(named(r, "queueFront-" + second)->isEnabled());
        click(r, named(r, "queueFront-" + second));
        QTRY_COMPARE(queue.entries().at(1).run, second);
        QCOMPARE(queue.entries().at(0).run, QStringLiteral("cli-going"));
        // Cancel the CLI run that waits: its entry goes and its folder ends cancelled.
        click(r, named(r, "queueCancel-cli-waiting"));
        QTRY_VERIFY(!queue.find("cli-waiting"));
        QCOMPARE(fugue::RunFolder::open(runs, "cli-waiting")->status(), fugue::RunStatus::Cancelled);
        QTRY_VERIFY(!named(r, "queueEntry-cli-waiting"));
        // And the window's own first run.
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        // The list lays its rows out when the window next polishes (a frame): a click before that lands where the row was
        // (the panel was still 28 px taller, the row 96 px higher), on nothing. One frame first.
        r.app.window->grabWindow();
        click(r, named(r, "queueCancel-" + first));
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toString(), first);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("cancelled"));

        // The area closes with the toolbar's button, and the queue stops reading the run's events.
        QVERIFY(r.queue->watching());
        click(r, named(r, "runQueueButton"));
        QTRY_VERIFY(!named(r, "queueArea"));
        QVERIFY(!r.queue->watching());

        QVERIFY(queue.remove(QStringLiteral("cli-going")));
        worker.release();
        QTRY_COMPARE(r.jobs().size(), 1);
        r.runs->cancel();
        QTRY_VERIFY(!r.runs->busy());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A finished run is in the history; a click on it shows its results on the nodes of the saved
    // workflow it came from, and its folder button opens the run folder. A run of another file
    // shows nothing and says so.
    void theHistoryShowsAFinishedRunsResultsAndOpensItsFolder() {
        RunApp r(kGraph);
        QVERIFY(r.app.open());
        QTemporaryDir place;
        QVERIFY(r.app.workflows.saveAs(place.filePath("flow.fugue")));
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        click(r, named(r, "runButton"));
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(r.jobs().size(), 2); // the group's
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", png(64, 64)}}); });
        QTRY_COMPARE(finished.size(), 1);
        const QString run = finished.first().at(0).toString();
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("ok"));
        // A later edit makes the nodes stale; showing the run puts its results back.
        r.app.model.widgets()->setValue("words", "text", "a dog");
        r.runs->checkNow();
        QTRY_COMPARE(r.state("gen"), QStringLiteral("stale"));

        click(r, named(r, "runQueueButton"));
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = named(r, "historyEntry-" + run)) && row->isVisible());
        QVERIFY(row->findChild<QQuickItem *>("historyDetail")->property("text").toString().startsWith("Done"));
        // The rows may still be settling as the panel opens: press until the press lands.
        for (int i = 0; i < 20 && r.openedFolders.isEmpty(); ++i) {
            click(r, named(r, "historyFolder-" + run));
            QTest::qWait(50);
        }
        QCOMPARE(r.openedFolders.mid(0, 1), QList<QUrl>{QUrl::fromLocalFile(r.app.dir.path() + "/runs/" + run)});
        click(r, named(r, "historyResults-" + run));
        QTRY_VERIFY(!r.role("show", NodeList::Thumbnail).toString().isEmpty());
        QCOMPARE(r.state("gen"), QStringLiteral("cached")); // what it made, as when the run ended

        // The row names the run by what it made and the same press opens the media browser on that
        // run alone, in the workflows panel, whatever workflow is open.
        QQuickItem *lead = named(r, "historyLead-" + run);
        QVERIFY(lead && lead->isVisible());
        QVERIFY(lead->property("item").toMap().value("kind").toString() == "image");
        QTRY_VERIFY(named(r, "workflowsResults")); // opened by the click above
        QVERIFY(r.app.workflows.openText(QString::fromUtf8(kGraph)));
        click(r, named(r, "historyResults-" + run));
        QTRY_VERIFY(named(r, "workflowsResultsAllRuns")->isVisible());
        QVERIFY(named(r, "workflowsResultsAllRuns")->isVisible());
        const QVariantList shown = named(r, "workflowsResults")->property("items").toList();
        QVERIFY(!shown.isEmpty());
        for (const QVariant &item : shown)
            QCOMPARE(item.toMap().value("run").toString(), run);
        click(r, named(r, "workflowsResultsAllRuns"));
        QTRY_VERIFY(!named(r, "workflowsResultsAllRuns")->isVisible());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // #403: a run's recorded cost is in its History row, worded as the run recorded it: "about" where a price is not confirmed, "at least" where the
    // bill may be more, "cost unknown" where nothing was worked out, and nothing for a run with none. The window only reads run.json, so the
    // runs are written as the scheduler leaves them (test_run_cost proves it records them). Pictures: FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<theme>]
    // [FUGUE_SHOT_TAG=<tag>] [FUGUE_SHOT_RTL=1] save the Queue area with a run of each kind.
    void theHistoryRowSaysWhatARunCost() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        const QString themeName = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG");
        RunApp r(kGraph, false, imageDescription(), out.isEmpty() ? Look{} : Look{themeName, 12});
        QVERIFY(r.app.open());
        const QJsonObject costs[] = {
            {{"usd", 0.0423}, {"estimated", true}, {"approximate", false}, {"at_least", false}, {"unknown", false}},
            {{"usd", 0.05}, {"estimated", true}, {"approximate", true}, {"at_least", false}, {"unknown", false}},
            {{"usd", 0.134}, {"estimated", true}, {"approximate", false}, {"at_least", true}, {"unknown", false}},
            {{"usd", 0.0}, {"estimated", true}, {"approximate", false}, {"at_least", true}, {"unknown", true}},
            {},
        };
        const char *words[] = {"$0.0423", "about $0.05", "at least $0.134", "cost unknown", ""};
        QStringList runs;
        for (int i = 0; i < 5; ++i) {
            const QString id = QStringLiteral("20261201-12000%1-000-cost").arg(i);
            const fugue::RunFolder folder = fugue::RunFolder::create(r.app.dir.path() + "/runs", id).value();
            QVERIFY(folder.queued(QStringLiteral("/w/portrait.fugue")));
            const QDateTime ended = QDateTime::currentDateTimeUtc().addSecs(-60 * (5 - i));
            QJsonObject state = folder.state();
            state.insert("started", ended.addSecs(-12 - 7 * i).toString(Qt::ISODateWithMs));
            if (!costs[i].isEmpty())
                state.insert("cost", costs[i]);
            QVERIFY(folder.writeState(state));
            folder.finish(fugue::RunStatus::Ok, {}, ended);
            runs << id;
        }
        if (!out.isEmpty())
            r.app.window->resize(960, 1060); // room for the five rows
        click(r, named(r, "runQueueButton"));
        for (int i = 0; i < 5; ++i) {
            QQuickItem *row = nullptr;
            QTRY_VERIFY((row = named(r, "historyEntry-" + runs.at(i))) && row->isVisible());
            const QString detail = row->findChild<QQuickItem *>("historyDetail")->property("text").toString();
            QVERIFY2(detail.startsWith("Done"), qPrintable(detail));
            if (*words[i])
                QVERIFY2(detail.contains(QString::fromLatin1(words[i])), qPrintable(detail));
            else
                QVERIFY2(!detail.contains('$') && !detail.contains("cost"), qPrintable(detail)); // a run with no recorded cost says nothing of it
        }
        if (!out.isEmpty()) {
            QDir().mkpath(out);
            QVERIFY(test_support::grab(r.app.window).save(out + "/history-cost-" + themeName + (tag.isEmpty() ? QString() : "-" + tag) + ".png"));
        }
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A list result (#785, spec 12.7): a node whose output is a list shows a strip of its items and the one selected in its slot; a mapped
    // node (Resize over the list) fills its strip as its items end, and a Preview of the list shows the strip too. The selected item is the
    // card's own (graph.item-previous and graph.item-next, [ and ]): it is kept in the layout, never in the workflow.
    void aListResultShowsAStripAndTheCardShowsTheItemSelected() {
        QTemporaryDir files;
        const QList<QJsonObject> pictures = fourPictures(files.path());
        const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "many": {"type": "fugue/many-pictures", "version": "1.0.0"},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "many.items"}, "width": 32, "height": 24}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"many": {"pos": [0, 0]}, "rz": {"pos": [300, 0], "picture": "show"}, "show": {"pos": [600, 0]}}}
})";
        RunApp r(graph, false, imageDescription(), {}, {}, addManyPicturesType, [pictures](fugue::Kernels &kernels) {
            kernels.add("fugue/many-pictures", std::make_shared<ManyPictures>(pictures));
        });
        QVERIFY(r.app.open());
        QSignalSpy events(r.service.get(), &RunService::event);
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.last().at(1).toString(), QStringLiteral("ok"));

        // Every item of the mapped Resize told itself (cached ones first, then each that ran), in order.
        QList<int> told;
        for (const QList<QVariant> &args : events) {
            const QJsonObject e = args.at(1).toJsonObject();
            if (e.value("event").toString() == "node.item" && e.value("node").toString() == "rz") {
                told << e.value("item").toInt();
                QCOMPARE(e.value("items").toInt(), 4);
                QVERIFY(!e.value("thumbnails").toObject().value("image").toObject().value("url").toString().isEmpty());
            }
        }
        QCOMPARE(told, (QList<int>{0, 1, 2, 3}));
        // The end of the node carries one thumbnail for each item of the list, by output.
        QJsonObject done;
        for (const QList<QVariant> &args : events)
            if (args.at(1).toJsonObject().value("event").toString() == "node.done" && args.at(1).toJsonObject().value("node").toString() == "rz")
                done = args.at(1).toJsonObject();
        QCOMPARE(done.value("itemThumbnails").toObject().value("image").toArray().size(), 4);

        for (const QString node : {"many", "rz", "show"}) {
            const QVariantList items = r.role(node, NodeList::Items).toList();
            QCOMPARE(items.size(), 4);
            for (const QVariant &item : items)
                QVERIFY(item.toMap().value("state").toString() == "done" || item.toMap().value("state").toString() == "cached");
            QVERIFY(r.role(node, NodeList::StripRect).toRectF().width() > 0);
            QVERIFY(!r.role(node, NodeList::Thumbnail).toString().isEmpty());
            QCOMPARE(r.role(node, NodeList::Item).toInt(), 0);
        }
        // The strip sits under the picture, inside the card.
        const QRectF picture = r.role("rz", NodeList::ThumbnailRect).toRectF(), strip = r.role("rz", NodeList::StripRect).toRectF();
        QVERIFY(strip.top() >= picture.bottom());
        QVERIFY(strip.bottom() <= r.role("rz", NodeList::Height).toReal());
        QCOMPARE(strip.height(), qreal(qRound(6 * r.app.model.unit())));

        // [ and ] by default; stepping shows another item's picture, stops at the ends, and is kept in the layout.
        QCOMPARE(r.app.commands.keys("graph.item-next"), QStringList{"]"});
        QCOMPARE(r.app.commands.keys("graph.item-previous"), QStringList{"["});
        r.app.model.select({"rz"});
        const QString first = r.role("rz", NodeList::Thumbnail).toString();
        const QString file0 = r.runs->imageFile("rz");
        QVERIFY(!file0.isEmpty());
        QVERIFY(r.app.commands.trigger("graph.item-next"));
        QCOMPARE(r.role("rz", NodeList::Item).toInt(), 1);
        QVERIFY(r.role("rz", NodeList::Thumbnail).toString() != first);
        QVERIFY(r.app.commands.trigger("graph.item-next"));
        QVERIFY(r.app.commands.trigger("graph.item-next"));
        QCOMPARE(r.role("rz", NodeList::Item).toInt(), 3);
        QVERIFY(!r.app.model.canStepItem(1));
        QVERIFY(r.app.model.canStepItem(-1));
        // The choice is the card's, in the session only: never in the document or its layout, so a step does not mark it unsaved.
        QVERIFY(!r.app.model.document().layout.value("nodes").toObject().value("rz").toObject().contains("item"));
        // The large view, Open and Copy act on the item shown (imageFile): item 3's file, then item 0's, the one before any step.
        const QString shownFile = r.runs->imageFile("rz");
        QVERIFY(shownFile.endsWith(".png"));
        QVERIFY(shownFile != file0);
        r.app.model.setItem("rz", 0);
        QCOMPARE(r.runs->imageFile("rz"), file0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The slot, the chip, the ring and the actions name one item (#785): after a tab switch and back, a rerun with another Count and a
    // group entered and left, whatever the card was given. `saved` names the Save Image of the graph below.
    void theSlotTheChipAndTheActionsAgreeOnTheItemShown() {
        QTemporaryDir files, out;
        const QList<QJsonObject> pictures = fourPictures(files.path(), 8);
        auto count = std::make_shared<std::atomic<int>>(4);
        const QByteArray graph = QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "many": {"type": "fugue/many-pictures", "version": "1.0.0"},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "many.items"}, "width": 32, "height": 24}},
    "saved": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "rz.image"}, "name": "agree", "folder": "%1", "embed": "none"}}
  }},
  "layout": {"nodes": {"many": {"pos": [0, 0]}, "rz": {"pos": [300, 0], "picture": "show"}, "saved": {"pos": [600, 0]}}}
})").arg(out.path()).toUtf8();
        RunApp r(graph, false, imageDescription(), {}, {}, addManyPicturesType, [pictures, count](fugue::Kernels &kernels) {
            kernels.add("fugue/many-pictures", std::make_shared<ManyPictures>(pictures, count));
        });
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        int runs = 0;
        const auto run = [&] {
            r.app.key(Qt::Key_Return, Qt::ControlModifier);
            ++runs;
            QTRY_COMPARE(finished.size(), runs);
        };
        // One item, named three ways: the slot's picture is the item's thumbnail, and Save Image's chip is the file the actions open.
        const auto agree = [&](const QString &node, int expected) {
            const QVariantList items = r.role(node, NodeList::Items).toList();
            QVERIFY(items.size() >= 2);
            QCOMPARE(r.role(node, NodeList::Item).toInt(), expected);
            QCOMPARE(r.role(node, NodeList::Thumbnail).toString(), items.at(expected).toMap().value("thumbnail").toString());
            if (node == "saved") {
                const QString chip = r.role(node, NodeList::ThumbnailFile).toString();
                QVERIFY(!chip.isEmpty());
                QCOMPARE(QFileInfo(r.runs->imageFile(node)).fileName(), chip);
            } else {
                QVERIFY(!r.runs->imageFile(node).isEmpty());
            }
        };
        run();
        agree("rz", 0);
        agree("saved", 0);
        QCOMPARE(r.role("saved", NodeList::ThumbnailFile).toString(), QStringLiteral("agree.png")); // the chip names the item's file
        r.app.model.setItem("saved", 2);
        agree("saved", 2);
        QCOMPARE(r.role("saved", NodeList::ThumbnailFile).toString(), QStringLiteral("agree-3.png"));
        // Another tab and back: the cards are shown again from the runs, and every part still names the one item.
        r.app.workflows.newWorkflow();
        r.app.workflows.setCurrent(0);
        QTRY_COMPARE(r.role("saved", NodeList::Items).toList().size(), 4);
        agree("saved", r.role("saved", NodeList::Item).toInt());
        r.app.model.setItem("saved", 3);
        agree("saved", 3);
        // A rerun with Count 4, then 2, then 8 starts at the first item each time, and a choice past the end is held to it.
        for (const int n : {2, 8, 4}) {
            count->store(n);
            r.app.model.setItem("saved", n - 1 > 3 ? 3 : n - 1);
            run();
            QTRY_COMPARE(r.role("saved", NodeList::Items).toList().size(), n);
            agree("saved", 0);
            agree("rz", 0);
            r.app.model.setItem("saved", n - 1);
            agree("saved", n - 1);
        }
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A list result on the card of a group and on the node inside it: entering the group and leaving it shows each card's own item, and
    // the slot, the chip's picture and the actions agree on it.
    void aGroupAndItsInnerNodeShowTheirListsAndAgreeOnTheItem() {
        QTemporaryDir files;
        const QList<QJsonObject> pictures = fourPictures(files.path());
        const QByteArray graph = R"({
  "fugue": 1,
  "groups": {"local/lst": {"version": "1.0.0", "name": "Lst", "inputs": [], "outputs": [{"name": "image", "from": "rz.image"}],
    "nodes": {"many": {"type": "fugue/many-pictures", "version": "1.0.0"},
              "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "many.items"}, "width": 32, "height": 24}}}}},
  "graph": {"nodes": {
    "g": {"type": "local/lst", "version": "1.0.0", "inputs": {}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g.image"}}}
  }},
  "layout": {"nodes": {"g": {"pos": [0, 0], "picture": "show"}, "show": {"pos": [300, 0]}},
             "groups": {"local/lst": {"nodes": {"many": {"pos": [0, 0]}, "rz": {"pos": [300, 0], "picture": "show"}}}}}
})";
        RunApp r(graph, false, imageDescription(), {}, {}, addManyPicturesType, [pictures](fugue::Kernels &kernels) {
            kernels.add("fugue/many-pictures", std::make_shared<ManyPictures>(pictures));
        });
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        const auto agree = [&](const QString &node, int expected) {
            const QVariantList items = r.role(node, NodeList::Items).toList();
            QCOMPARE(items.size(), 4);
            QCOMPARE(r.role(node, NodeList::Item).toInt(), expected);
            QCOMPARE(r.role(node, NodeList::Thumbnail).toString(), items.at(expected).toMap().value("thumbnail").toString());
            QVERIFY(!r.runs->imageFile(node).isEmpty());
        };
        agree("g", 0);
        r.app.model.setItem("g", 2);
        agree("g", 2);
        QVERIFY(r.app.model.groups()->enterGroup("g"));
        QTRY_COMPARE(r.role("rz", NodeList::Items).toList().size(), 4);
        agree("rz", 0);
        r.app.model.setItem("rz", 3);
        agree("rz", 3);
        QVERIFY(r.app.model.groups()->leaveGroup());
        QTRY_COMPARE(r.role("g", NodeList::Items).toList().size(), 4);
        agree("g", 2); // its own choice, not the inner node's
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A card made after its list arrived has its strip: an undone delete makes the card again, and the run's items are still there.
    void aCardMadeAfterItsListArrivedHasItsStrip() {
        QTemporaryDir files;
        const QList<QJsonObject> pictures = fourPictures(files.path());
        const QByteArray graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "many": {"type": "fugue/many-pictures", "version": "1.0.0"},
    "rz": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "many.items"}, "width": 32, "height": 24}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "rz.image"}}}
  }},
  "layout": {"nodes": {"many": {"pos": [0, 0]}, "rz": {"pos": [300, 0], "picture": "show"}, "show": {"pos": [600, 0]}}}
})";
        RunApp r(graph, false, imageDescription(), {}, {}, addManyPicturesType, [pictures](fugue::Kernels &kernels) {
            kernels.add("fugue/many-pictures", std::make_shared<ManyPictures>(pictures));
        });
        QVERIFY(r.app.open());
        QSignalSpy finished(r.runs.get(), &CanvasRuns::finished);
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(finished.size(), 1);
        QTRY_VERIFY(item(r.app.window->contentItem(), "node-show") && item(item(r.app.window->contentItem(), "node-show"), "itemStrip"));
        // The card of the Preview is made again with the strip, without the list changing: delete and undo.
        r.app.model.select({"show"});
        r.app.model.deleteSelection();
        QTRY_VERIFY(!item(r.app.window->contentItem(), "node-show"));
        QVERIFY(r.app.commands.trigger("edit.undo"));
        QTRY_VERIFY(item(r.app.window->contentItem(), "node-show"));
        QTRY_VERIFY(item(item(r.app.window->contentItem(), "node-show"), "itemStrip"));
    }

    // A mapped node at work (#785, spec 9.4): its progress says the item it is on, the strip marks it, the pill reads "item 2 of 4", and
    // each item that ends fills its cell (scripted events on a real run that waits on the fake provider).
    void aMappedNodeAtWorkMarksItsItemAndTheRunBarCountsItems() {
        RunApp r(kChain);
        QVERIFY(r.app.open());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1); // gen waits on the fake provider: the run is registered and going
        // The run's own events for gen (node.running and its first progress) come from the run thread: wait until they have landed,
        // so a late one cannot reset the item the scripted events below set (seen on a slower aarch64 runner).
        QTRY_COMPARE(r.state("gen"), QStringLiteral("running"));
        const QString run = r.runs->runs().first();
        const auto feed = [&](const QJsonObject &event) { emit r.service->event(run, event); };
        const auto states = [&] {
            QStringList list;
            for (const QVariant &item : r.role("gen", NodeList::Items).toList())
                list << item.toMap().value("state").toString();
            return list;
        };
        // The node's bar covers every item: with four to run, item 1 at half is 3/8 of the node (the scheduler's numbers).
        feed({{"event", "node.progress"}, {"node", "gen"}, {"value", 0.375}, {"item", 1}, {"items", 4}});
        QCOMPARE(r.runs->activeItem(), 1);
        QCOMPARE(r.runs->activeItems(), 4);
        QCOMPARE(r.runs->progress(), 0.375);
        QCOMPARE(states(), (QStringList{"pending", "running", "pending", "pending"}));
        QCOMPARE(r.role("gen", NodeList::Progress).toReal(), 0.375);
        // An item that ended: its thumbnail comes with it; one served from the cache is "cached".
        QTemporaryDir files;
        const QList<QJsonObject> pictures = fourPictures(files.path());
        const auto thumbnailOf = [&](int i) {
            return QJsonObject{{"url", QUrl::fromLocalFile(pictures.at(i).value("path").toString()).toString()}, {"width", pictures.at(i).value("width")},
                               {"height", 30}, {"source", pictures.at(i).value("path")}, {"type", "image"}};
        };
        feed({{"event", "node.item"}, {"node", "gen"}, {"item", 0}, {"items", 4}, {"cached", true}, {"outputs", QJsonObject{{"image", pictures.at(0)}}},
              {"thumbnails", QJsonObject{{"image", thumbnailOf(0)}}}});
        feed({{"event", "node.item"}, {"node", "gen"}, {"item", 1}, {"items", 4}, {"cached", false}, {"outputs", QJsonObject{{"image", pictures.at(1)}}},
              {"thumbnails", QJsonObject{{"image", thumbnailOf(1)}}}});
        QCOMPARE(states(), (QStringList{"cached", "done", "pending", "pending"}));
        QCOMPARE(r.role("gen", NodeList::Item).toInt(), 0);
        QVERIFY(r.role("gen", NodeList::Thumbnail).toString().contains("picture-0"));
        r.app.model.setItem("gen", 1);
        QVERIFY(r.role("gen", NodeList::Thumbnail).toString().contains("picture-1"));
        // Item 2 is the one running: its cell is the running one, and the slot of a selected item not made yet keeps the picture before.
        feed({{"event", "node.progress"}, {"node", "gen"}, {"value", 0.625}, {"item", 2}, {"items", 4}});
        QCOMPARE(states(), (QStringList{"cached", "done", "running", "pending"}));
        QCOMPARE(r.runs->activeItem(), 2);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }
    // A node whose job waits for its host's ONNX CUDA add-on (#997, node.progress of stage "addon"): its footer and the toolbar say it waits,
    // with no percent and no time left; the pill shows the install's line without a percent. Its own progress after the wait clears all of it.
    void aNodeWaitingForTheAddonSaysSoInsteadOfATime() {
        RunApp r(kChain);
        QVERIFY(r.app.open());
        r.app.key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(r.jobs().size(), 1);
        QTRY_COMPARE(r.state("gen"), QStringLiteral("running"));
        const QString run = r.runs->runs().first();
        const auto feed = [&](const QJsonObject &event) { emit r.service->event(run, event); };
        feed({{"event", "node.progress"}, {"node", "gen"}, {"value", 0.0}, {"stage", "addon"}, {"message", "Installing add-on... 293 / 1,100 MB"}});
        QCOMPARE(r.runs->runTime().value("text").toString(), QStringLiteral("waiting for the add-on"));
        QCOMPARE(r.runs->progress(), -1.0);
        QCOMPARE(r.runs->activeMessage(), QStringLiteral("Installing add-on... 293 / 1,100 MB"));
        QTRY_COMPARE(r.role("gen", NodeList::Footer).toStringList().value(0), QStringLiteral("Waiting for the add-on"));
        QCOMPARE(r.role("gen", NodeList::Progress).toReal(), -1.0);
        // The pill's long line never runs under the run toolbar, and is never cut where it could fit: at 1280 px the add-on's download line
        // does not fit right of the toolbar's box, so the pill goes under it, whole.
        r.app.window->resize(1280, 800);
        feed({{"event", "node.progress"}, {"node", "gen"}, {"value", 0.0}, {"stage", "addon"},
              {"message", "Installing add-on... Download ONNX CUDA add-on  293 / 1,100 MB  6.2 MB/s  about 2 min left, long enough"}});
        QQuickItem *pill = item(r.app.window->contentItem(), "runPillBox");
        QQuickItem *bar = item(r.app.window->contentItem(), "runToolbar");
        QVERIFY(pill && bar);
        QQuickItem *box = qvariant_cast<QQuickItem *>(bar->property("surface"));
        QVERIFY(box);
        QQuickItem *pillText = item(r.app.window->contentItem(), "runPillText");
        QVERIFY(pillText);
        QTRY_VERIFY(pillText->property("text").toString().contains("long enough"));
        QVERIFY(pill->isVisible());
        const QRectF pillAt = pill->mapRectToScene(QRectF(0, 0, pill->width(), pill->height()));
        const QRectF barAt = box->mapRectToScene(QRectF(0, 0, box->width(), box->height()));
        QVERIFY2(!pillAt.intersects(barAt), qPrintable(QString("pill %1,%2 %3x%4 bar %5,%6 %7x%8").arg(pillAt.x()).arg(pillAt.y()).arg(pillAt.width()).arg(pillAt.height())
                                                       .arg(barAt.x()).arg(barAt.y()).arg(barAt.width()).arg(barAt.height())));
        QTRY_VERIFY(!pillText->property("truncated").toBool());
        QVERIFY(pill->mapRectToScene(QRectF(0, 0, pill->width(), pill->height())).top() >= barAt.bottom());
        // A short line would fit beside the toolbar, but the pill stays under it for the rest of the run: it does not jump as its line changes.
        feed({{"event", "node.progress"}, {"node", "gen"}, {"value", 0.0}, {"stage", "addon"}, {"message", "Installing add-on..."}});
        QTRY_VERIFY(!pillText->property("text").toString().contains(QStringLiteral("long enough")));
        QVERIFY(pill->mapRectToScene(QRectF(0, 0, pill->width(), pill->height())).top() >= barAt.bottom());
        // While the add-on's question is open the run waits for the person: the pill and the toolbar say so, not "Running" and "almost done".
        emit r.service->addonQuestionNeeded(run, QStringLiteral("Install the ONNX CUDA add-on?"), 0);
        QTRY_COMPARE(pillText->property("text").toString(), QStringLiteral("Waiting for your answer"));
        QCOMPARE(r.runs->runTime().value("text").toString(), QStringLiteral("waiting for your answer"));
        r.runs->answerAddon(false);
        QTRY_VERIFY(pillText->property("text").toString() != QStringLiteral("Waiting for your answer"));
        feed({{"event", "node.progress"}, {"node", "gen"}, {"value", 0.25}, {"stage", "running"}, {"message", ""}});
        QVERIFY(r.runs->runTime().value("text").toString() != QStringLiteral("waiting for the add-on"));
        QCOMPARE(r.runs->progress(), 0.25);
        QTRY_COMPARE(r.role("gen", NodeList::Footer).toStringList().value(0), QStringLiteral("Running"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }
    // A 3D view's face (spec 14.6): the cloud it made belongs to the photo it was made from. The camera numbers do not matter;
    // another photo (a new link, another file, an upstream that will run) hides it, and the same photo again shows it.
    void aNewPhotoHidesTheCloudAndTheOldPhotoBringsItBack() {
        QTemporaryDir files;
        const auto picture = [&](const QString &name) {
            QImage image(32, 16, QImage::Format_RGB32);
            image.fill(Qt::darkCyan);
            const QString path = files.filePath(name);
            image.save(path, "PNG");
            return path;
        };
        const QString a = picture("a.png"), b = picture("b.png"), c = picture("c.png");
        RunApp r(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
            "b": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%2"}},
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"image": {"from": "a.image"}}}
          }}, "layout": {"nodes": {"a": {"pos": [0, 0]}, "b": {"pos": [0, 300]}, "view": {"pos": [400, 0]}}, "view": {"center": [300, 200], "zoom": 1}}})")
                     .arg(a, b).toUtf8());
        QVERIFY(r.app.open());
        const QString run = r.runs->start();
        QVERIFY(!run.isEmpty());
        const auto event = [&](const char *kind, const QString &node, const QJsonObject &outputs = {}) {
            emit r.service->event(run, QJsonObject{{"event", kind}, {"node", node}, {"outputs", outputs}});
        };
        const auto viewing = [&] { return r.role("view", NodeList::Viewport).toMap().contains("points"); };
        QVERIFY(!viewing());
        event("node.done", "a");
        event("node.done", "view", {{"points", QJsonObject{{"data", "fugue/points"}, {"path", files.filePath("points.ply")}}}});
        QVERIFY(viewing());

        // The real ViewportView on a real card takes the pointer only in its own area: over the card's title a wheel or press is the
        // canvas's (its mask once replaced the bounds, so the whole card counted).
        QQuickItem *card = item(r.app.window->contentItem(), "node-view");
        QQuickItem *viewport = nullptr;
        QVERIFY(card);
        QQmlComponent component(&r.app.engine, QUrl("qrc:/canvas/ViewportView.qml"));
        std::unique_ptr<QObject> made(component.createWithInitialProperties({{"card", QVariant::fromValue(card)}, {"look", QVariant::fromValue(r.app.theme.look())}}));
        viewport = qobject_cast<QQuickItem *>(made.get());
        QVERIFY2(viewport, qPrintable(component.errorString()));
        viewport->setParentItem(card);
        viewport->setPosition(QPointF(6, 60));
        viewport->setSize(QSizeF(100, 60));
        QVERIFY(viewport->contains(QPointF(5, 5)));
        QVERIFY(!viewport->contains(viewport->mapFromScene(card->mapToScene(QPointF(card->width() / 2, 4)))));
        QVERIFY(!r.app.model.takesPointer(card, card->mapToScene(QPointF(card->width() / 2, 4))));
        QVERIFY(!r.app.model.wheelTargetAt(card, card->mapToScene(QPointF(card->width() / 2, 4))));
        // (a) The camera is not the photo.
        QVERIFY(r.app.model.setViewCamera("view", {{"azimuth", 25.0}}));
        QVERIFY(viewing());
        // (b) Another node feeds the photo; undo puts the old one back (c).
        QVERIFY(r.app.model.connectPorts("b", "image", "view", "image"));
        QVERIFY(!viewing());
        r.app.model.undo();
        QVERIFY(viewing());
        // (c) Linking the first node again after the other one.
        QVERIFY(r.app.model.connectPorts("b", "image", "view", "image"));
        QVERIFY(!viewing());
        QVERIFY(r.app.model.connectPorts("a", "image", "view", "image"));
        QVERIFY(viewing());
        // No photo: no cloud to show, and the cloud is not lost.
        QVERIFY(r.app.model.disconnectInput("view", "image"));
        QVERIFY(!viewing());
        r.app.model.undo();
        QVERIFY(viewing());
        // Another file in the node that feeds it.
        r.app.model.widgets()->setText("a", "file", c);
        QVERIFY(!viewing());
        r.app.model.undo();
        QVERIFY(viewing());
        // (d) The node that feeds the photo will run: its picture may change.
        event("node.running", "a");
        QVERIFY(!viewing());
        event("node.done", "a");
        QVERIFY(viewing());
        // A run of the view makes the cloud of the photo it reads now.
        QVERIFY(r.app.model.connectPorts("b", "image", "view", "image"));
        QVERIFY(!viewing());
        event("node.done", "view", {{"points", QJsonObject{{"data", "fugue/points"}, {"path", files.filePath("points2.ply")}}}});
        QVERIFY(viewing());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A new photo is not seen through the old one's camera (owner, 2026-12-01, spec 14.6): the cloud of another photo brings the
    // photo's own view, on the node and in its viewport, as one undo step; a stale node (its photo changed) has no photo yet.
    void theCloudOfANewPhotoResetsTheViewport() {
        QTemporaryDir files;
        QImage image(32, 16, QImage::Format_RGB32);
        image.fill(Qt::darkCyan);
        fugue::points::Cloud wall;
        wall.source = {200, 100, 180, 180, 99.5, 49.5, 4};
        wall.xyz = {0.5f, -0.25f, 4.0f};
        wall.rgb = {255, 128, 1};
        QVERIFY(fugue::points::write(files.filePath("points.ply").toStdString(), wall, nullptr));
        const QString photo = files.filePath("photo.png");
        QVERIFY(image.save(photo, "PNG"));
        RunApp r(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
            "view": {"type": "fugue/view-3d", "version": "1.0.0", "inputs": {"image": {"from": "a.image"},
                "model": {"resource": "fugue/vggt-model", "name": "vggt_fp16.onnx", "hash": "sha256:11cd925f23b9796a863e02dbfb17f5fc037a89430ad94f5a6fc19d6512b1c599"},
                "azimuth": 13.6, "elevation": 40.5, "target_x": 0.2}},
            "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat"}},
            "num": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 300}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}}
          }}, "layout": {"nodes": {"a": {"pos": [0, 0]}, "view": {"pos": [400, 0]}, "gen": {"pos": [0, 400]}, "show": {"pos": [300, 400]}}, "view": {"center": [300, 200], "zoom": 1}}})").arg(photo).toUtf8());
        QVERIFY(r.app.open());
        // A run to `show` only (view's model is not here): gen waits on the fake provider, so the run goes on and the others' events are this test's.
        r.app.model.select({"show"});
        QVERIFY(r.app.commands.trigger("run.to-here"));
        QTRY_COMPARE(r.jobs().size(), 1);
        const QString run = r.runs->runs().first();
        emit r.service->event(run, QJsonObject{{"event", "node.done"}, {"node", "a"}});
        const auto made = [&](const QString &seen, const QSize &size = {320, 160}) {
            emit r.service->event(run, QJsonObject{{"event", "node.done"}, {"node", "view"}, {"outputs", QJsonObject{{"points",
                QJsonObject{{"data", "fugue/points"}, {"path", files.filePath("points.ply")}, {"meta", QJsonObject{{"photo", seen}}}}}}},
                {"thumbnails", QJsonObject{{"view", QJsonObject{{"url", QUrl::fromLocalFile(photo).toString()}, {"width", size.width()}, {"height", size.height()}, {"source", photo}, {"type", "image"}}}}}});
        };
        const auto azimuth = [&] { return r.app.model.viewCamera("view").value("camera").toMap().value("azimuth").toDouble(); };
        made("aaa");
        QCoreApplication::processEvents();
        QCOMPARE(azimuth(), 13.6);
        QQuickItem *cloud = nullptr;
        QTRY_VERIFY((cloud = item(r.app.window->contentItem(), "pointCloud")));
        QTRY_COMPARE(cloud->property("camera").toMap().value("azimuth").toDouble(), 13.6);
        made("bbb");
        QTRY_COMPARE(azimuth(), 0.0);
        QCOMPARE(r.app.model.undoText(), QStringLiteral("Reset view"));
        QTRY_COMPARE(cloud->property("camera").toMap().value("azimuth").toDouble(), 0.0);
        QTRY_COMPARE(cloud->property("camera").toMap().value("target_x").toDouble(), 0.0);
        // Another shape is the viewport's frame at once, before a run, and leaves the camera where it is.
        QTRY_COMPARE(cloud->property("status").toString(), QStringLiteral("ready"));
        QCOMPARE(cloud->width(), 2 * cloud->height());
        QCOMPARE(r.app.model.widgets()->setValue("view", "aspect", "1:1"), QString());
        QTRY_COMPARE(cloud->width(), cloud->height());
        QCOMPARE(r.app.model.undoText(), QStringLiteral("Edit Aspect"));
        // A linked side is known from the last view: the frame follows when a run makes one of another size.
        QCOMPARE(r.app.model.widgets()->setValue("view", "aspect", "custom"), QString());
        QVERIFY(r.app.model.connectPorts("num", "value", "view", "width"));
        QTRY_COMPARE(cloud->width(), 2 * cloud->height());
        made("bbb", {160, 320});
        QTRY_COMPARE(cloud->height(), 2 * cloud->width());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The face of Object to 3D (14.7): the viewport takes the file and the fitted pose of the splat output.
    void aSplatOutputGivesTheViewportItsFileAndPose() {
        QTemporaryDir files;
        QImage image(32, 16, QImage::Format_RGB32);
        image.fill(Qt::darkCyan);
        const QString photo = files.filePath("photo.png");
        QVERIFY(image.save(photo, "PNG"));
        RunApp r(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
            "view": {"type": "fugue/object-3d", "version": "1.0.0", "inputs": {"image": {"from": "a.image"},
                "model": {"resource": "fugue/triposplat-model", "name": "triposplat_flow.onnx", "hash": "sha256:492865704ff6dedd6bade476dd670790dd42c8b5ff7af91028abd41fd55247d9"}}},
            "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a cat"}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "gen.image"}}}
          }}, "layout": {"nodes": {"a": {"pos": [0, 0]}, "view": {"pos": [400, 0]}, "gen": {"pos": [0, 400]}, "show": {"pos": [300, 400]}}, "view": {"center": [300, 200], "zoom": 1}}})").arg(photo).toUtf8());
        QVERIFY(r.app.open());
        QVERIFY(r.app.model.isViewport("view"));
        QVERIFY(r.app.model.isSplatView("view"));
        r.app.model.select({"show"});
        QVERIFY(r.app.commands.trigger("run.to-here"));
        QTRY_COMPARE(r.jobs().size(), 1);
        const QString run = r.runs->runs().first();
        emit r.service->event(run, QJsonObject{{"event", "node.done"}, {"node", "a"}});
        const QJsonObject pose{{"yaw", 90}, {"pitch", 19}, {"distance", 4}};
        const QJsonObject splatOut{{"data", "fugue/splat"}, {"path", files.filePath("splat.ply")},
                                   {"meta", QJsonObject{{"photo", "aaa"}, {"pose", pose}}}};
        const QJsonObject picture{{"url", QUrl::fromLocalFile(photo).toString()}, {"width", 32}, {"height", 16},
                                  {"source", photo}, {"type", "image"}};
        emit r.service->event(run, QJsonObject{{"event", "node.done"}, {"node", "view"},
                                               {"outputs", QJsonObject{{"splat", splatOut}}},
                                               {"thumbnails", QJsonObject{{"view", picture}}}});
        QQuickItem *viewport = nullptr;
        QTRY_VERIFY((viewport = item(r.app.window->contentItem(), "viewport")));
        const QVariantMap splat = viewport->property("splat").toMap();
        QCOMPARE(splat.value("file").toString(), files.filePath("splat.ply"));
        QCOMPARE(splat.value("pitch").toDouble(), 19.0);
        QCOMPARE(viewport->property("points").toString(), QString());
    }

    // An old run shown again (a click in the Queue, History) is not a new photo: the camera, the crop and the saved file stay.
    void showingAnOldRunResetsNoCameraAndNoCrop() {
        QTemporaryDir files;
        const auto picture = [&](const char *name, const QColor &color) {
            QImage image(32, 16, QImage::Format_RGB32);
            image.fill(color);
            const QString path = files.filePath(name);
            image.save(path, "PNG");
            return path;
        };
        const QString old = picture("old.png", Qt::red);
        RunApp r(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "%1"}},
            "shown": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "a.image"}}},
            "crop": {"type": "fugue/crop", "version": "1.1.0", "inputs": {"image": {"from": "a.image"}, "x": 2, "y": 2, "width": 5, "height": 5, "source": "now"}},
            "view": {"type": "fugue/view-3d", "version": "1.2.0", "inputs": {"azimuth": 35, "source": "now"}}
          }}, "layout": {"nodes": {"a": {"pos": [0, 0]}, "shown": {"pos": [0, 300]}, "crop": {"pos": [300, 300]}, "view": {"pos": [600, 0]}}}})").arg(old).toUtf8());
        QVERIFY(r.app.open());
        const QString file = r.app.dir.filePath("flow.fugue");
        QVERIFY(r.app.workflows.saveAs(file));
        // A run of the window's photo, as another Fugue wrote it.
        fugue::RunFolder folder = fugue::RunFolder::create(r.app.dir.path() + "/runs").value();
        const auto image = fugue::MediaHandle::probe(fugue::MediaType::Image, old, *std::make_unique<fugue::FileHashes>(files.filePath("hashes.json"))).value().toJson();
        folder.appendEvent(QJsonObject{{"event", "node.done"}, {"node", "a"}, {"outputs", QJsonObject{{"image", image}}}});
        folder.appendEvent(QJsonObject{{"event", "node.done"}, {"node", "view"}, {"outputs", QJsonObject{{"points",
            QJsonObject{{"data", "fugue/points"}, {"path", files.filePath("p.ply")}, {"meta", QJsonObject{{"photo", "then"}}}}}}}});
        folder.appendEvent(QJsonObject{{"event", "run.done"}, {"status", "ok"}});
        const QByteArray before = QJsonDocument(r.app.model.document().toJson()).toJson();
        QSignalSpy events(r.service.get(), &RunService::event);
        QVERIFY(r.runs->showResults(folder.id(), file));
        QTRY_VERIFY(!events.isEmpty() && events.last().at(1).toJsonObject().value("event").toString() == QLatin1String("run.done"));
        QCoreApplication::processEvents();
        QCOMPARE(QJsonDocument(r.app.model.document().toJson()).toJson(), before);
        QVERIFY(!r.app.model.canUndo());
        QVERIFY(!r.app.workflows.tabs().first().toMap().value("unsaved").toBool());
    }
};

FUGUE_TEST_MAIN(TestCanvasRun, QGuiApplication)
#include "test_canvas_run.moc"
