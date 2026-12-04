// The App view in the real window (#385, Main.qml, offscreen, QTest events only): a workflow with an app block opens as the
// form with the canvas hidden, Run queues the bound copy, a result shows, Open in Graph and Show as app switch the tab, and a
// workflow with no block is the window it was. The store's logic is test_app_view; this is only what QML wiring shows.

#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QMimeData>
#include <QQmlProperty>
#include <QQuickStyle>
#include <QScopeGuard>
#include <QtTest>

#include "../test_paths.h"
#include "../canvas/canvas_app.h"
#include "apps/app_shelf.h"
#include "apps/app_takes.h"
#include "apps/app_window.h"
#include "canvas/mask_layer.h"
#include "engine/run_folder.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"
#include "engine/providers.h"
#include "../test_shard.h"
#include "../window_grab.h"
#include "../idle_frames.h"
#include "../scroll_checks.h"

using namespace canvas_test;
using namespace fugue;

namespace {

const char *appWorkflow = R"({
  "fugue": 1,
  "app": {"format": 1, "title": "Restyle", "defaultView": "app",
          "inputs": [{"role": "prompt", "targets": ["encode.prompt"], "label": "Prompt"},
                     {"name": "title", "targets": ["save.name"], "label": "Name"}],
          "outputs": [{"node": "save", "label": "Picture"}]},
  "graph": {"nodes": {
    "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "old words"}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}
  }}
})";

const char *mediaApp = R"({
  "fugue": 1,
  "app": {"format": 1, "title": "Media", "defaultView": "app",
          "inputs": [{"role": "image", "targets": ["load.file"], "label": "Picture"},
                     {"role": "mask", "targets": ["load.mask"]},
                     {"name": "tapered", "targets": ["grow.tapered_corners"], "label": "Tapered"},
                     {"role": "model", "targets": ["up.model"]},
                     {"role": "seed", "targets": ["sample.seed"]}],
          "outputs": [{"node": "save"}]},
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {}},
    "grow": {"type": "fugue/grow-mask", "version": "1.0.1", "inputs": {"tapered_corners": true}},
    "up": {"type": "fugue/load-upscale-model", "version": "1.0.0", "inputs": {}},
    "sample": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": 3}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}
  }}
})";


// An app that looks like a real one: a picture, a prompt, a ranged number, a seed and an Advanced toggle.
const char *lookApp = R"({
  "fugue": 1,
  "app": {"format": 1, "title": "Restore a photo", "defaultView": "app",
          "description": "Cleans up a worn photograph, makes it bigger and brings the colors back, keeping the faces as they are.",
          "inputs": [{"role": "image", "targets": ["load.file"], "label": "Picture"},
                     {"role": "prompt", "targets": ["encode.prompt"], "label": "What is in the picture"},
                     {"name": "steps", "targets": ["sample.steps"], "label": "Make it this many times bigger", "min": 1, "max": 4},
                     {"role": "seed", "targets": ["sample.seed"], "label": "Seed"},
                     {"name": "tapered", "targets": ["grow.tapered_corners"], "label": "Soft corners", "section": "Advanced"}],
          "outputs": [{"node": "save", "label": "Picture"}]},
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "inputs/sample.png"}},
    "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "an old family portrait"}},
    "grow": {"type": "fugue/grow-mask", "version": "1.0.1", "inputs": {"tapered_corners": true}},
    "sample": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": 3, "steps": 3}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}
  }}
})";

// A stage the form switches (spec 4.9): the Upscale section is headed by a switch, and its other input is the stage's own.
const char *stageApp = R"({
  "fugue": 1,
  "app": {"format": 2, "title": "Scale a picture", "defaultView": "app",
          "inputs": [{"name": "title", "targets": ["save.name"], "label": "Name"},
                     {"name": "scale", "label": "Make it bigger", "section": "Upscale", "bypass": ["up"], "off": "the picture goes on unscaled"},
                     {"name": "size", "targets": ["up.megapixels"], "label": "Size in megapixels", "min": 1, "max": 16, "section": "Upscale"}],
          "outputs": [{"node": "save", "label": "Picture"}]},
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "inputs/sample.png"}},
    "up": {"type": "fugue/resize-megapixels", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}, "megapixels": 4}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"image": {"from": "up.image"}, "name": "out"}}
  }}
})";

// A made-up readiness plan (what the Get ready sheet would list) for the Needs panel: two models, one of them held by node "up" of
// mediaWithModel, and no pack, so Download all starts at once.
const QString upscaleHash = "sha256:" + QString(64, QLatin1Char('c'));
const QString otherHash = "sha256:" + QString(64, QLatin1Char('d'));
ReadinessPlan needsPlan() {
    ReadinessPlan plan;
    ReadinessModel up;
    up.name = "x.pth";
    up.resource = "fugue/upscale-model";
    up.license = "MIT";
    up.host = "huggingface.co";
    up.size = 67'000'000;
    up.entry = QJsonObject{{"resource", up.resource}, {"hash", upscaleHash}, {"name", up.name}};
    ReadinessModel big;
    big.name = "flux-2-klein-9b-Q4_K_M.gguf";
    big.resource = "fugue/diffusion-model";
    big.license = "FLUX Non-Commercial";
    big.host = "huggingface.co";
    big.size = 5'900'000'000;
    big.entry = QJsonObject{{"resource", big.resource}, {"hash", otherHash}, {"name", big.name}};
    plan.models << up << big;
    plan.downloadBytes = up.size + big.size;
    return plan;
}

QByteArray mediaWithModel() {
    QByteArray text(mediaApp);
    text.replace(R"("up": {"type": "fugue/load-upscale-model", "version": "1.0.0", "inputs": {}})",
                 QByteArray(R"("up": {"type": "fugue/load-upscale-model", "version": "1.0.0", "inputs": {"model": {"resource": "fugue/upscale-model", "hash": ")")
                     + upscaleHash.toUtf8() + R"(", "name": "x.pth"}}})");
    return text;
}

QQuickItem *shown(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = shown(child, name))
            return found;
    }
    return nullptr;
}

// The texts shown in an item, in order.
QList<QQuickItem *> textsIn(QQuickItem *from) {
    QList<QQuickItem *> out;
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->property("truncated").isValid() && child->property("text").isValid())
            out << child;
        out << textsIn(child);
    }
    return out;
}

QQuickItem *find(QQuickWindow *window, const QString &name) { return shown(window->contentItem(), name); }

void tap(QQuickWindow *window, QQuickItem *item) {
    QTest::mouseClick(window, Qt::LeftButton, {}, item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
}

bool writeFile(const QString &path, const QByteArray &text) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
}

// The desktop's text size and language as Omarchy sets them: its files, which the theme and the translator watch.
bool setTextSize(App &app, int size) {
    return writeFile(app.dir.filePath("shell.toml"), QStringLiteral("[font]\nbase-size = %1\n").arg(size).toUtf8())
        && QTest::qWaitFor([&] { return app.theme.textSize() == size; });
}
bool pickLanguage(App &app, const char *code, Qt::LayoutDirection direction) {
    return writeFile(app.dir.filePath("language"), QByteArray(code) + '\n')
        && QTest::qWaitFor([&] { return QGuiApplication::layoutDirection() == direction; });
}

// The runs and the view tied to a window as main.cpp ties them; the run is a fake that only records the request (never started).
struct Rig {
    RunSetup setup;
    QList<RunRequest> started;
    RunService service;
    CanvasRuns runs;
    AppView view;
    AppShelf shelf;
    App &owner;

    // The window goes before the stores it reads (declared after the App, they would be destroyed first).
    ~Rig() { owner.closeWindow(); }

    static RunSetup setupIn(const QString &root) {
        RunSetup out;
        out.runsRoot = root + "/runs";
        out.queueDir = root + "/queue";
        out.lockPath = root + "/engine.lock";
        out.cacheRoot = root + "/results";
        out.hashesPath = root + "/hashes.json";
        out.thumbnailDir = root + "/thumbnails";
        out.collectGarbage = false;
        return out;
    }
    explicit Rig(App &app, PairedRequirementOf requirementOf = {}, PairedProbe probe = {})
        : setup(setupIn(app.dir.path())), service(setup), runs(&app.model, &app.workflows, &service, &app.registry),
          view([this](const RunRequest &request) { started << request; return QStringLiteral("r%1").arg(started.size()); },
               [](const QString &) {}, &app.registry),
          shelf([&app] { return app.workflows.templates(); }, [&app](const QString &id) { return app.workflows.openTemplateById(id); }),
          owner(app) {
        app.appShelf = &shelf;
        runs.registerCommands(app.commands);
        app.runs = &runs;
        bindAppView(app.windowView, view, app.workflows, app.model, service, app.commands, runs, std::move(requirementOf), std::move(probe));
        bindLeftBar(app.windowView, &app.sidePanels, shelf, view, app.workflows, nullptr, app.commands);
        app.appView = &view;
    }
};

} // namespace

class TestAppWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // A template of the catalog (#387, tests/apps/templates/): opening it by id shows its graph (2026-12-03); This app is one click away.
    void anAppTemplateOpensOnTheGraphAndTheAppViewIsOneClickAway() {
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        Rig rig(app);
        app.workflows.setTemplateRoots({{(fugueSourceDir() + QStringLiteral("/tests/apps/templates")), false}});
        QVERIFY(app.open());
        QVariantMap card;
        for (const QVariant &entry : app.workflows.templates())
            if (entry.toMap().value("id") == "test-app")
                card = entry.toMap();
        QVERIFY(card.value("app").toBool());
        QCOMPARE(card.value("title").toString(), QStringLiteral("Test app"));

        QVERIFY(app.workflows.openTemplateById("test-app"));
        QTRY_VERIFY(find(app.window, "canvas"));
        QVERIFY(!find(app.window, "appPage"));
        QCOMPARE(app.model.document().graph.nodes.value("encode").inputs.value("prompt").toJson(), QJsonValue("a quiet lake"));

        rig.view.showApp();
        QTRY_VERIFY(find(app.window, "appPage"));
        QCOMPARE(find(app.window, "appTitle")->property("title").toString(), QStringLiteral("Block title")); // the view is the binding's; the card's words are the catalog's
        QVERIFY(find(app.window, "appInput-prompt"));
        qDeleteAll(app.engine.rootObjects());
    }

    // A shipped template's own sample shows in the picture well (the dropdown names it, the well draws it). Opening a template takes
    // the sample into the inputs folder (#376), so the well's file is that copy; it must load.
    void aShippedTemplateShowsItsSampleInThePictureWell() {
        const QString root = (fugueSourceDir() + QStringLiteral("/templates"));
        if (!QFileInfo::exists(root + "/image-upscale/workflow.fugue"))
            QSKIP("the templates submodule is not checked out");
        for (const auto &[id, stem] : {std::pair{"image-upscale", "ramen"}, std::pair{"flux2-klein-9b-da-restore", "reading-nook"}}) {
            App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
            Rig rig(app);
            app.workflows.setTemplateRoots({{root, false}});
            QVERIFY(app.open());
            QVERIFY(app.workflows.openTemplateById(id));
            rig.view.showApp(); // a template opens on its graph
            QTRY_VERIFY(find(app.window, "appPage"));
            QQuickItem *picture = nullptr;
            QTRY_VERIFY((picture = find(app.window, "appImageShown-image")) != nullptr);
            QTRY_COMPARE(picture->property("status").toInt(), 1 /* Image.Ready */);
            QVERIFY2(picture->property("source").toUrl().toLocalFile().contains(QString("/%1-").arg(stem)),
                     qPrintable(picture->property("source").toString()));
            qDeleteAll(app.engine.rootObjects());
        }
    }

    // A picture the workflow's Load Image crops shows whole in the form, the part cut away dimmed, and a photo stored on its side
    // (EXIF orientation 6) stands upright, as the run reads it. FUGUE_SHOT_DIR=<dir>: a picture of the form.
    void theFormsPictureDimsWhatTheCropCutsAndStandsUpright() {
        QTemporaryDir files;
        QImage stored(160, 100, QImage::Format_RGB32); // seen 100 x 160: the stored left half is the top
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 160; ++x)
                stored.setPixel(x, y, x < 80 ? qRgb(220, 0, 0) : qRgb(0, 0, 220));
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        QVERIFY(buffer.open(QIODevice::WriteOnly) && stored.save(&buffer, "JPEG", 95));
        jpeg.insert(2, QByteArray::fromHex("ffe1002245786966" "0000" "4d4d002a00000008" "0001" "011200030000000100060000" "00000000"));
        const QString file = files.filePath("turned.jpg");
        QFile out(file);
        QVERIFY(out.open(QIODevice::WriteOnly) && out.write(jpeg) == jpeg.size());
        out.close();
        const QByteArray graph = QByteArray(lookApp)
                                     .replace(R"("file": "inputs/sample.png")", "\"file\": \"" + file.toUtf8() + "\", \"crop\": \"0,80,100,80\"")
                                     .replace(R"("inputs": [{"role": "image", "targets": ["load.file"], "label": "Picture"},)",
                                              R"("inputs": [{"role": "image", "targets": ["load.file"], "label": "Picture"}, {"name": "cut", "targets": ["load.crop"]},)");
        App app(load(graph.constData()));
        Rig rig(app);
        QVERIFY(app.open());
        QQuickItem *picture = nullptr;
        QTRY_VERIFY((picture = find(app.window, "appImageShown-image")) != nullptr);
        QTRY_COMPARE(picture->property("status").toInt(), 1 /* Image.Ready */);
        QVERIFY(picture->implicitWidth() < picture->implicitHeight());
        QTRY_VERIFY(find(app.window, "appImageCrop-image"));
        const auto light = [&](double fy) { // down the middle of the painted picture
            const double tall = picture->property("paintedHeight").toDouble();
            const QPointF at(picture->width() / 2, (picture->height() - tall) / 2 + tall * fy);
            return qGray(test_support::grab(app.window).pixel(picture->mapToScene(at).toPoint()));
        };
        QTRY_VERIFY(light(0.25) < 55); // red (gray 72), cut away
        QVERIFY(light(0.75) > 20 && light(0.75) < 40); // blue (gray 24), kept as it is
        if (const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR"); !shots.isEmpty()) {
            QTest::qWait(400);
            QVERIFY(test_support::grab(app.window).save(shots + "/app-picture-" + qEnvironmentVariable("FUGUE_SHOT_TAG", "dark") + ".png"));
        }
        // The form's own crop field moves the dim with it, and clearing it takes the dim away.
        rig.view.setValue("cut", "0,0,100,40");
        QTRY_COMPARE(find(app.window, "appImageCrop-image")->property("rect").toRectF(), QRectF(0, 0, 100, 40));
        rig.view.setValue("cut", "");
        QTRY_VERIFY(!find(app.window, "appImageCrop-image"));
        qDeleteAll(app.engine.rootObjects());
    }

    // A click on the picture well only focuses it (Ctrl+V then pastes there); only the Browse button opens the file picker.
    void clickingThePictureWellNeverOpensTheFilePickerButBrowseDoes() {
        App app(load(mediaApp));
        Rig rig(app);
        QVERIFY(app.open());
        QQuickItem *input = find(app.window, "appImageInput-image");
        QVERIFY(input);
        input->setProperty("usePortal", false); // Qt's own dialog, in the window, never the desktop's
        QQuickItem *well = find(app.window, "appInput-image");
        QVERIFY(well);
        tap(app.window, well);
        QTRY_VERIFY(well->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Return);
        QTest::keyClick(app.window, Qt::Key_Space);
        QTest::qWait(100);
        QCOMPARE(input->property("pickerRoute").toString(), QString()); // nothing opened
        tap(app.window, find(app.window, "appImageBrowse-image"));
        QTRY_COMPARE(input->property("pickerRoute").toString(), QStringLiteral("qt"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        qDeleteAll(app.engine.rootObjects());
    }

    // A block that is not well formed, or of a later format, opens as the graph and says why, once, as other load problems are said.
    void anUnusableBlockOpensTheGraphAndSaysWhy() {
        for (const char *block : {"{\"format\": 1, \"inputs\": \"nope\"}", "{\"format\": 99}"}) {
            const QByteArray json = QByteArray(R"({"fugue": 1, "app": @@, "graph": {"nodes": {
                "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "old words"}}}}})")
                                        .replace("@@", block);
            const Result<Document> loaded = Document::load(json);
            QVERIFY2(loaded.ok(), block);
            App app(loaded.value());
            Rig rig(app);
            QVERIFY(app.open());
            QTRY_VERIFY(find(app.window, "canvas"));
            QVERIFY(!find(app.window, "appPage"));
            QVERIFY2(!app.workflows.notice().isEmpty(), block);
            QVERIFY2(app.workflows.notice().contains("opens as a graph"), qPrintable(app.workflows.notice()));
            qDeleteAll(app.engine.rootObjects());
        }
    }

    // The left bar in the App view: Apps opens its window over the page, which stays, and choosing an app opens it as a new tab; Results
    // opens the results library. A new tab with nothing in it, made over an app, is "landing" (Start blank is offered then).
    void theBarOpensTheAppsWindowAndTheResultsAndANewTabOverAnAppLands() {
        App app(load(appWorkflow));
        Rig rig(app);
        app.workflows.setTemplateRoots({{(fugueSourceDir() + QStringLiteral("/tests/apps/templates")), false}});
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "sideTab-results"));
        QVERIFY(!find(app.window, "appRail")); // the page has no rail of its own: the left bar has its Results
        QCOMPARE(app.workflows.count(), 1);

        tap(app.window, find(app.window, "sideTab-results"));
        QTRY_VERIFY(app.window->findChild<QObject *>("appLibrary")->property("visible").toBool());
        if (const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR"); !shots.isEmpty()) { // the results library's picture, light or right to left per the shot variables
            QTest::qWait(400);
            QDir().mkpath(shots);
            QVERIFY(test_support::grab(app.window).save(shots + "/app-library-" + qEnvironmentVariable("FUGUE_SHOT_TAG", "dark") + ".png"));
        }
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!app.window->findChild<QObject *>("appLibrary")->property("visible").toBool());

        tap(app.window, find(app.window, "sideTab-apps"));
        QTRY_VERIFY(find(app.window, "appShelfView")); // a window over the page
        QVERIFY(find(app.window, "appPage")); // which it leaves as it was
        QVERIFY(app.window->findChild<QObject *>("appsDialog"));
        QTRY_VERIFY(!rig.shelf.apps().isEmpty());
        QVERIFY(rig.shelf.choose("test-app"));
        QTRY_COMPARE(app.workflows.count(), 2); // a new tab, the first one kept
        QTRY_VERIFY(!find(app.window, "appShelfView")); // the window goes with the choice
        QTRY_COMPARE(find(app.window, "appTitle")->property("title").toString(), QStringLiteral("Block title"));

        app.workflows.newWorkflow();
        QCOMPARE(app.workflows.count(), 3);
        QVERIFY(app.workflows.currentIsPristine()); // the shelf's "landing", though other tabs are open
        qDeleteAll(app.engine.rootObjects());
    }

    // The inputs panel (owner, 2026-11-25): its border resizes it and the width is kept; the hero's hide button slides it shut to a
    // strip whose button brings it back, and Window > App inputs does the same; a drag far past its least width hides it too.
    void theInputsPanelResizesHidesAndComesBack() {
        App app(load(appWorkflow));
        Rig rig(app);
        QVERIFY(app.open());
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = find(app.window, "appPanel")) != nullptr);
        QQuickItem *handle = find(app.window, "appPanelHandle");
        QVERIFY(handle);
        const qreal before = panel->width();

        handle->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Left, Qt::ShiftModifier); // the border moves toward the stage: the panel grows
        QTRY_VERIFY(panel->width() > before);
        QVERIFY(app.sidePanels.appWidth() > 0);
        QTest::keyClick(app.window, Qt::Key_Return); // the automatic width again
        QTRY_COMPARE(panel->width(), before);
        QCOMPARE(app.sidePanels.appWidth(), 0);

        // A drag keeps the border under the pointer however many moves come before the layout places the panel again (owner's
        // recording, 2026-11-25: the panel shook; each move measured from the old border and was applied twice).
        {
            const QPoint from = handle->mapToScene(QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
            QTest::mousePress(app.window, Qt::LeftButton, {}, from);
            for (int step = 1; step <= 3; ++step)
                QTest::mouseMove(app.window, from - QPoint(10 * step, 0));
            QTest::mouseRelease(app.window, Qt::LeftButton, {}, from - QPoint(30, 0));
            QTRY_COMPARE(qRound(panel->width()), qRound(before + 30));
            QTest::keyClick(app.window, Qt::Key_Return); // the press gave the border the focus: back to the automatic width
            QTRY_COMPARE(panel->width(), before);
        }

        tap(app.window, find(app.window, "appHideInputs"));
        QTRY_VERIFY(find(app.window, "appShowInputs"));
        QVERIFY(!app.chrome.isVisible("app-inputs"));
        QTRY_VERIFY(panel->width() < before / 2);
        QTRY_VERIFY(!find(app.window, "appForm")); // once it has slid shut
        QVERIFY(find(app.window, "appStripRun"));
        QVERIFY(!find(app.window, "appPanelHandle"));

        tap(app.window, find(app.window, "appShowInputs"));
        QTRY_VERIFY(find(app.window, "appForm"));
        QTRY_COMPARE(panel->width(), before);

        QVERIFY(app.commands.trigger("view.toggle-app-inputs"));
        QTRY_VERIFY(find(app.window, "appShowInputs"));
        QVERIFY(app.commands.trigger("view.toggle-app-inputs"));
        QTRY_VERIFY(find(app.window, "appPanelHandle"));

        // A drag of the border to the window's end edge hides the panel.
        handle = find(app.window, "appPanelHandle");
        QTRY_VERIFY(handle->isVisible());
        const QPoint from = handle->mapToScene(QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
        QTest::mousePress(app.window, Qt::LeftButton, {}, from);
        for (int x = from.x(); x < app.window->width() - 2; x += 20)
            QTest::mouseMove(app.window, QPoint(x, from.y()));
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, QPoint(app.window->width() - 2, from.y()));
        QTRY_VERIFY(find(app.window, "appShowInputs"));
        qDeleteAll(app.engine.rootObjects());
    }

    // #715 slice 5: a text field of the form opens the text window from its expand button and from Alt+T. It types into the form's own
    // value (AppView::setValue, which has no undo: each key is a value, as in the field), Ctrl+Enter runs from inside it, a one-line
    // field takes no line break, and Escape keeps the text.
    void aFormFieldOpensTheTextWindowOnItsOwnValue() {
        App app(load(appWorkflow));
        Rig rig(app);
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return find(app.window, name); };
        const auto type = [&](const char *text) {
            for (const char *c = text; *c; ++c)
                QTest::keyClick(app.window, *c);
        };
        QQuickItem *prompt = find(app.window, "appInput-prompt-edit");
        QVERIFY(prompt);
        // The button shows while the pointer is over the field, and opens the window on its value.
        QVERIFY(!find(app.window, "appInput-prompt-expand")); // find() sees shown items only
        QTest::mouseMove(app.window, prompt->mapToScene(QPointF(20, 10)).toPoint());
        QTRY_VERIFY(find(app.window, "appInput-prompt-expand"));
        tap(app.window, find(app.window, "appInput-prompt-expand"));
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("Prompt"));
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("old words"));
        QVERIFY(!dialogItem("textLinkLine")); // a form field is never linked
        // Typing is the form's value, and the form's field follows.
        QTest::keyClick(app.window, Qt::Key_End, Qt::ControlModifier);
        type(" and more");
        QTest::keyClick(app.window, Qt::Key_Return);
        type("second line");
        QCOMPARE(rig.view.valueOf("prompt").toString(), QString("old words and more\nsecond line"));
        QTRY_COMPARE(prompt->property("text").toString(), QString("old words and more\nsecond line"));
        QCOMPARE(dialogItem("textCounts")->property("text").toString(), QString("30 characters · 6 words · 2 lines"));
        // Ctrl+Enter runs the app from inside it and leaves it open.
        QTest::keyClick(app.window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(rig.started.size(), 1);
        QCOMPARE(rig.started.first().document.graph.nodes.value("encode").inputs.value("prompt").toJson(),
                 QJsonValue("old words and more\nsecond line"));
        QVERIFY(dialogItem("textArea"));
        // A value the form changes by itself shows in the window.
        rig.view.setValue("prompt", "reset");
        QTRY_COMPARE(dialogItem("textArea")->property("text").toString(), QString("reset"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialogItem("textArea"));
        QCOMPARE(rig.view.valueOf("prompt").toString(), QString("reset")); // Escape keeps it
        // Alt+T in a field opens it too; the one-line field takes no line break.
        QQuickItem *title = find(app.window, "appInput-title-edit");
        title->forceActiveFocus();
        QTRY_VERIFY(title->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("Name"));
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("out"));
        QTest::keyClick(app.window, Qt::Key_Return);
        type("put");
        QCOMPARE(rig.view.valueOf("title").toString(), QString("output"));
        dialogItem("textArea")->setProperty("text", "pasted\nlines");
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("pasted lines"));
        QCOMPARE(rig.view.valueOf("title").toString(), QString("pasted lines"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialogItem("textArea"));
        qDeleteAll(app.engine.rootObjects());
    }

    // #715 review: the form's text window is the shown tab's: another tab's form (or a rebuilt one) closes it, so a key never types into
    // a field of the wrong form.
    void theFormsTextWindowClosesWhenTheTabChanges() {
        App app(load(appWorkflow));
        Rig rig(app);
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return find(app.window, name); };
        QQuickItem *prompt = find(app.window, "appInput-prompt-edit");
        QVERIFY(prompt);
        QTest::mouseMove(app.window, prompt->mapToScene(QPointF(20, 10)).toPoint());
        QTRY_VERIFY(find(app.window, "appInput-prompt-expand"));
        tap(app.window, find(app.window, "appInput-prompt-expand"));
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        rig.view.show("another-tab", app.model.document(), QString());
        QTRY_VERIFY(!dialogItem("textArea"));
        qDeleteAll(app.engine.rootObjects());
    }

    // A style input of an app is the same searched list as on the node: a pick fills the field of its description.
    void theFormsStyleFieldIsTheSearchedStyleList() {
        App app(load(R"({"fugue": 1,
          "app": {"format": 1, "title": "Styled", "inputs": [{"name": "style", "targets": ["s.style"], "label": "Style"},
                  {"name": "description", "targets": ["s.description"], "label": "Description"}], "outputs": [{"node": "p"}]},
          "graph": {"nodes": {"s": {"type": "fugue/style", "version": "1.0.0", "inputs": {"prompt": "a fox"}},
                              "p": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "s.text"}}}}}})"));
        Rig rig(app);
        QVERIFY(app.open());
        rig.view.showApp();
        QTRY_VERIFY(find(app.window, "appInput-style"));
        QTest::qWait(100);
        tap(app.window, find(app.window, "appInput-style"));
        QTRY_VERIFY(find(app.window, "widgetMenuSearch"));
        for (const char c : std::string("tintype"))
            QTest::keyClick(app.window, c);
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(rig.view.valueOf("description").toString().contains("wet-plate"));
        QCOMPARE(rig.view.valueOf("style").toString(), QString("tintype"));
        QTRY_VERIFY(find(app.window, "appInput-description")->property("text").toString().contains("wet-plate"));
        // Opened again, the list is whole: the last search is not kept.
        tap(app.window, find(app.window, "appInput-style"));
        QTRY_VERIFY(find(app.window, "widgetMenuSearch"));
        QTRY_COMPARE(find(app.window, "widgetMenuSearch")->property("text").toString(), QString());
        if (const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR"); !shots.isEmpty()) {
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(shots + "/style-app-view-dark.png"));
        }
        qDeleteAll(app.engine.rootObjects());
    }

    // FUGUE_SHOT_DIR=<folder> (#715 slice 5): the form at a narrow width with the expand button on a hovered field, and the text window
    // over it. Pictures only.
    void theFormsTextWindowLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        App app(load(appWorkflow));
        Rig rig(app);
        QVERIFY(app.open());
        app.window->resize(560, 720);
        QTest::qWait(200); // laid out at the new size
        QQuickItem *prompt = find(app.window, "appInput-prompt-edit");
        QVERIFY(prompt);
        rig.view.setValue("prompt", "a red fox in the snow at dawn, soft light, detailed fur, shallow depth of field, 35mm photo");
        QTRY_COMPARE(prompt->property("text").toString().left(9), QString("a red fox"));
        QTest::mouseMove(app.window, prompt->mapToScene(QPointF(30, 12)).toPoint());
        QTest::mouseMove(app.window, prompt->mapToScene(QPointF(34, 14)).toPoint());
        QTRY_VERIFY(find(app.window, "appInput-prompt-expand"));
        QTest::qWait(150);
        QVERIFY(test_support::grab(app.window).save(out + "/form-expand-button.png"));
        prompt->forceActiveFocus();
        QTRY_VERIFY(prompt->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(find(app.window, "textArea"));
        QTest::qWait(200);
        QVERIFY(test_support::grab(app.window).save(out + "/form-text-window.png"));
        QTest::keyClick(app.window, Qt::Key_Escape);
        qDeleteAll(app.engine.rootObjects());
    }

    // A text as it is written (#837) fills the stage and ends as the result: plain text, that can be selected. Over a picture that is there
    // it does not show. FUGUE_SHOT_DIR=<dir>: pictures.
    void aTextIsShownAsItIsWrittenAndIsTheResult() {
        App app(load(appWorkflow), {}, qEnvironmentVariableIsSet("FUGUE_SHOT_THEME") ? Look{qEnvironmentVariable("FUGUE_SHOT_THEME"), 12} : Look{});
        Rig rig(app);
        QVERIFY(app.open());
        QVERIFY(app.commands.run("run.start"));
        QTRY_VERIFY(find(app.window, "appCancel"));
        const auto shot = [&](const char *name) {
            if (const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR"); !out.isEmpty()) {
                QTest::qWait(200);
                QVERIFY(test_support::grab(app.window).save(out + "/" + name + qEnvironmentVariable("FUGUE_SHOT_TAG") + ".png"));
            }
        };
        emit rig.service.event("r1", {{"event", "run.started"}});
        emit rig.service.event("r1", {{"event", "node.text"}, {"node", "encode"}, {"text", ""}, {"stage", "thinking"}});
        QTRY_COMPARE(find(app.window, "appProgressText")->property("text").toString(), QStringLiteral("Thinking…"));
        shot("app-thinking");
        const QString words = QStringLiteral("<b>A red fox</b> crosses the snow at dawn. ");
        for (int i = 0; i < 300; ++i)
            emit rig.service.event("r1", {{"event", "node.text"}, {"node", "encode"}, {"text", words}});
        QTRY_VERIFY(find(app.window, "appLiveText"));
        QQuickItem *live = find(app.window, "liveWords");
        QVERIFY(live && live->property("textFormat").toInt() == 0);
        QTRY_VERIFY(live->height() > find(app.window, "appLiveText")->height());
        QCOMPARE(live->y() + live->height(), find(app.window, "appLiveText")->height()); // the end is in sight
        shot("app-live-text");
        emit rig.service.event("r1", {{"event", "node.done"}, {"node", "save"}, {"shown", QJsonObject{{"value", words.repeated(80)}}}});
        emit rig.service.event("r1", {{"event", "run.done"}, {"status", "ok"}});
        QTRY_VERIFY(find(app.window, "appTextWords"));
        QVERIFY(!find(app.window, "appLiveText"));
        QQuickItem *result = find(app.window, "appTextWords");
        QCOMPARE(result->property("text").toString(), words.repeated(80));
        QCOMPARE(result->property("textFormat").toInt(), 0);
        shot("app-text-result");
        QVERIFY(!find(app.window, "appTextCut"));
        // A very long one says that it is cut, and has the whole to copy.
        const QString whole = words.repeated(4000);
        QVERIFY(app.commands.run("run.start"));
        emit rig.service.event("r2", {{"event", "node.done"}, {"node", "save"}, {"shown", QJsonObject{{"value", whole}}}});
        emit rig.service.event("r2", {{"event", "run.done"}, {"status", "ok"}});
        QTRY_VERIFY(find(app.window, "appTextCut"));
        QCOMPARE(find(app.window, "appTextCopyWhole")->property("copyText").toString(), whole);
        QVERIFY(find(app.window, "appTextResult")->y() + find(app.window, "appTextResult")->height() <= find(app.window, "appTextCut")->y());
        shot("app-text-cut");
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        qDeleteAll(app.engine.rootObjects());
    }

    // A list result (#785, spec 12.7) is a grid in the stage in place of the picture: a click picks one, the arrow keys move the pick, the
    // size line names it, and the large view opens on it and steps with the arrows. FUGUE_SHOT_DIR=<dir> also takes a picture.
    void anOutputThatIsAListShowsAGridAndTheLargeViewStepsThroughIt() {
        App app(load(appWorkflow));
        Rig rig(app);
        RunService &service = rig.service;
        QVERIFY(app.open());
        QVERIFY(app.commands.run("run.start"));
        QTRY_VERIFY(find(app.window, "appCancel"));
        QJsonArray pictures, thumbnails;
        for (int i = 0; i < 6; ++i) {
            QImage image(48 + 4 * i, 36, QImage::Format_RGB32);
            image.fill(QColor::fromHsv(i * 60, 200, 220));
            const QString file = app.dir.path() + QStringLiteral("/item%1.png").arg(i);
            QVERIFY(image.save(file));
            pictures.append(QJsonObject{{"type", "image"}, {"path", file}});
            thumbnails.append(QJsonObject{{"url", QUrl::fromLocalFile(file).toString()}, {"source", file}, {"width", image.width()}, {"height", 36}, {"type", "image"}});
        }
        emit service.event("r1", {{"event", "node.done"}, {"node", "save"}, {"outputs", QJsonObject{{"file", pictures}}},
                                  {"itemThumbnails", QJsonObject{{"file", thumbnails}}}});
        emit service.event("r1", {{"event", "run.done"}, {"status", "ok"}});
        QTRY_VERIFY(find(app.window, "appResultGrid"));
        QTRY_VERIFY(find(app.window, "appResultGrid")->isVisible());
        QQuickItem *single = find(app.window, "appResultViewer");
        QVERIFY(!single || !single->isVisible()); // the grid stands in for the one picture
        QTRY_COMPARE(find(app.window, "appResultGrid")->property("count").toInt(), 6);
        QTRY_VERIFY(find(app.window, "appSizeLine")->property("text").toString().startsWith(QStringLiteral("Item 1 of 6")));
        QQuickItem *stage = find(app.window, "appStage");
        QVERIFY(stage);
        tap(app.window, find(app.window, "appResultItem3"));
        QCOMPARE(stage->property("itemIndex").toInt(), 3);
        QTRY_VERIFY(find(app.window, "appSizeLine")->property("text").toString().startsWith(QStringLiteral("Item 4 of 6 · 60 × 36")));
        // A run that changes (an error, another output) hands the stage new result objects: the pick stays, and what Save and Use as input
        // act on is still the picked item.
        const QString third = QUrl::fromLocalFile(app.dir.path() + "/item3.png").toString();
        QCOMPARE(stage->property("pick").toMap().value("full").toString(), third);
        emit rig.view.runChanged();
        QTest::qWait(50);
        QCOMPARE(stage->property("itemIndex").toInt(), 3);
        QCOMPARE(stage->property("pick").toMap().value("full").toString(), third);
        stage->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Right);
        QCOMPARE(stage->property("itemIndex").toInt(), 4);
        QTest::keyClick(app.window, Qt::Key_Left);
        QTest::keyClick(app.window, Qt::Key_Left);
        QCOMPARE(stage->property("itemIndex").toInt(), 2);
        if (const QByteArray dir = qgetenv("FUGUE_SHOT_DIR"); !dir.isEmpty()) {
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString::fromLocal8Bit(dir) + "/app-grid.png"));
        }
        // The large view opens on the pick and Left, Right and the Page keys step through the others, stopping at the ends.
        QMetaObject::invokeMethod(stage, "openLarge");
        QObject *large = app.window->findChild<QObject *>("appResultDialog");
        QVERIFY(large);
        QTRY_VERIFY(large->property("opened").toBool());
        QCOMPARE(large->property("index").toInt(), 2);
        QTest::keyClick(app.window, Qt::Key_PageDown);
        QTRY_COMPARE(large->property("index").toInt(), 3);
        QTest::keyClick(app.window, Qt::Key_Right);
        QTest::keyClick(app.window, Qt::Key_Right);
        QTest::keyClick(app.window, Qt::Key_Right); // the end: it stays
        QTRY_COMPARE(large->property("index").toInt(), 5);
        QTest::keyClick(app.window, Qt::Key_Left);
        QTRY_COMPARE(large->property("index").toInt(), 4);
        QCOMPARE(stage->property("itemIndex").toInt(), 4); // the pick follows the large view
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void anAppOpensAsTheFormRunsAndGoesToTheGraphAndBack() {
        App app(load(appWorkflow));
        Rig rig(app);
        QList<RunRequest> &started = rig.started;
        RunService &service = rig.service;
        QVERIFY(app.open());

        // The form, no canvas.
        QVERIFY(find(app.window, "appPage"));
        QVERIFY(!find(app.window, "canvas"));
        QVERIFY(!find(app.window, "areaHeader-1")); // no graph menus over the form
        QCOMPARE(find(app.window, "appTitle")->property("title").toString(), QStringLiteral("Restyle"));
        QVERIFY(!find(app.window, "appCancel"));
        QVERIFY(find(app.window, "sideTab-graph")); // the way to the graph, in the left bar
        QVERIFY(find(app.window, "sideTab-results")); // the App view's tools; the graph's panels are not offered beside the form
        QVERIFY(!find(app.window, "sideTab-nodes"));

        // Typing in the form is the value a run binds; Run, the key and the button, reaches the app, not the graph.
        QQuickItem *prompt = find(app.window, "appInput-prompt-edit"); // a prompt is several lines
        QVERIFY(prompt);
        QCOMPARE(prompt->property("text").toString(), QStringLiteral("old words"));
        prompt->setProperty("text", "a red fox");
        QVERIFY(app.commands.run("run.start"));
        QCOMPARE(started.size(), 1);
        QCOMPARE(started.first().document.graph.nodes.value("encode").inputs.value("prompt").toJson(), QJsonValue("a red fox"));
        QTRY_VERIFY(find(app.window, "appCancel"));
        QVERIFY(find(app.window, "appCancel")->property("alarmed").toBool()); // red while it can stop the run (owner, 2026-11-25)
        QVERIFY(!find(app.window, "appRun")->property("enabled").toBool());
        const QString picture = app.dir.path() + "/result.png";
        QVERIFY(QImage(8, 8, QImage::Format_RGB32).save(picture));
        emit service.event("r1", {{"event", "node.done"}, {"node", "save"},
                                  {"thumbnails", QJsonObject{{"image", QJsonObject{{"url", QUrl::fromLocalFile(picture).toString()}, {"width", 8}, {"height", 8}}}}}});
        emit service.event("r1", {{"event", "run.done"}, {"status", "ok"}});
        QTRY_VERIFY(!find(app.window, "appCancel"));
        QTRY_VERIFY(find(app.window, "appResultViewer")); // the picture in the stage
        QTRY_COMPARE(find(app.window, "appTakes")->property("count").toInt(), 1); // and its take in the strip
        QTRY_VERIFY(find(app.window, "appSizeLine")->property("text").toString().startsWith(QStringLiteral("8 × 8 · "))); // fitted (the percentage is the stage's size)
        // Compare with B placed inside A (the block's `compare`): B's picture sits at its rect of A's frame, and without one fills it.
        {
            QQuickItem *viewer = find(app.window, "appResultViewer");
            QVERIFY(viewer);
            viewer->setProperty("mode", "slider");
            QQuickItem *layerB = find(app.window, "layerB");
            QVERIFY(layerB && !layerB->childItems().isEmpty());
            QQuickItem *picture = layerB->childItems().first();
            QTRY_COMPARE(picture->width(), 8 * viewer->property("imageScale").toReal()); // unset: A's whole frame
            viewer->setProperty("placeB", QRectF(0, 2, 8, 4));
            const qreal scale = viewer->property("imageScale").toReal();
            QTRY_COMPARE(picture->height(), 4 * scale);
            QCOMPARE(picture->width(), 8 * scale);
            QCOMPARE(picture->y(), viewer->property("imageY").toReal() + 2 * scale);
            QCOMPARE(picture->x(), viewer->property("imageX").toReal());
            // 100% is of the larger picture: B placed at 8 x 4 over a 16 x 8 file is denser than A (2 file pixels per A pixel).
            viewer->setProperty("sizeB", QSizeF(16, 8));
            QCOMPARE(viewer->property("bLarger").toBool(), true);
            QMetaObject::invokeMethod(viewer, "actualSize");
            QCOMPARE(viewer->property("actualB").toBool(), true);
            QCOMPARE(viewer->property("imageScale").toReal(), 2.0);
            viewer->setProperty("sizeB", QSizeF(4, 2)); // sparser than A: A's pixels are the 100%
            QMetaObject::invokeMethod(viewer, "fit");
            QMetaObject::invokeMethod(viewer, "actualSize");
            QCOMPARE(viewer->property("actualB").toBool(), false);
            QCOMPARE(viewer->property("imageScale").toReal(), 1.0);
            QMetaObject::invokeMethod(viewer, "fit");
            viewer->setProperty("sizeB", QSizeF(0, 0));
            viewer->setProperty("placeB", QRectF());
            viewer->setProperty("mode", "single");
        }
        if (const QByteArray dir = qgetenv("FUGUE_SHOT_DIR"); !dir.isEmpty()) { // FUGUE_SHOT_DIR=<dir>: a picture of the view
            QTest::qWait(300);
            test_support::grab(app.window).save(QString::fromLocal8Bit(dir) + "/app-view.png");
        }
        tap(app.window, find(app.window, "appRun"));
        QCOMPARE(started.size(), 2);
        emit service.event("r2", {{"event", "run.done"}, {"status", "cancelled"}});

        // This graph in the left bar: the graph (and the panels' tools with it), and This app is the way back.
        tap(app.window, find(app.window, "sideTab-graph"));
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(find(app.window, "sideTab-nodes"));
        QVERIFY(!find(app.window, "sideTab-results"));
        tap(app.window, find(app.window, "sideTab-app"));
        QTRY_VERIFY(find(app.window, "appPage"));
        QVERIFY(find(app.window, "sideTab-results"));
        QVERIFY(!find(app.window, "sideTab-nodes"));
        // This tab shows the graph; the bar (and Ctrl+Alt+A, the same command) goes back and forth.
        tap(app.window, find(app.window, "sideTab-graph"));
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(!find(app.window, "appPage"));
        app.commands.run("run.start"); // the graph's own run now
        QCOMPARE(started.size(), 2);
        tap(app.window, find(app.window, "sideTab-app"));
        QTRY_VERIFY(find(app.window, "appPage"));
        QVERIFY(!find(app.window, "canvas"));
        tap(app.window, find(app.window, "sideTab-graph"));
        QTRY_VERIFY(find(app.window, "canvas"));
        QVERIFY(app.commands.run("view.toggle-app"));
        QTRY_VERIFY(find(app.window, "appPage"));

        // A workflow with no block is the window it was: no page, and the bar's This app opens "No app yet", never the builder.
        app.workflows.newWorkflow();
        QTRY_VERIFY(find(app.window, "canvas"));
        QTRY_VERIFY(!find(app.window, "appPage"));
        QVERIFY(find(app.window, "sideTab-app"));
        QVERIFY(app.commands.isEnabled("view.toggle-app"));
        qDeleteAll(app.engine.rootObjects());
    }

    void theCopyButtonOfAFailedRunPutsTheMessageAndItsDetailsOnTheClipboard() {
        App app(load(appWorkflow));
        Rig rig(app);
        QVERIFY(app.open());
        QVERIFY(app.commands.run("run.start"));
        const QJsonObject first{{"code", "model_missing"}, {"message", "No model can run this."}, {"hint", "Download one."}};
        const QJsonObject second{{"code", "oom"}, {"message", "Not enough GPU memory (request abc123)."}};
        emit rig.service.event("r1", {{"event", "run.done"}, {"status", "failed"}, {"errors", QJsonArray{first, second}}});
        QTRY_VERIFY(find(app.window, "appErrorCopy"));
        QGuiApplication::clipboard()->clear();
        app.window->grabWindow(); // polish: the click lands on a laid-out window
        tap(app.window, find(app.window, "appErrorCopy"));
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     QStringLiteral("No model can run this. Download one.\nNot enough GPU memory (request abc123)."));
        QTRY_VERIFY(find(app.window, "appErrorCopy")->property("copied").toBool());
        QGuiApplication::clipboard()->clear();
    }

    // Ctrl+Enter is the window's Run, also with the cursor in a prompt or a one-line field (#385 left this unverified), and
    // Tab leaves a prompt instead of typing a tab.
    void runIsReachableFromAFocusedTextFieldAndTabLeavesAPrompt() {
        App app(load(appWorkflow));
        RunSetup setup;
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        RunService service(setup);
        CanvasRuns runs(&app.model, &app.workflows, &service, &app.registry);
        runs.registerCommands(app.commands);
        app.runs = &runs;
        QList<RunRequest> started;
        AppView view([&started](const RunRequest &request) { started << request; return QStringLiteral("r%1").arg(started.size()); },
                     [](const QString &) {}, &app.registry);
        bindAppView(app.windowView, view, app.workflows, app.model, service, app.commands, runs);
        app.appView = &view;
        QVERIFY(app.open());

        QQuickItem *prompt = find(app.window, "appInput-prompt-edit");
        QQuickItem *title = find(app.window, "appInput-title-edit");
        QVERIFY(prompt && title);
        prompt->forceActiveFocus();
        QTRY_VERIFY(prompt->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(started.size(), 1);
        emit service.event("r1", {{"event", "run.done"}, {"status", "ok"}});
        QTRY_VERIFY(!find(app.window, "appCancel"));
        QCOMPARE(prompt->property("text").toString(), QStringLiteral("old words")); // no newline typed

        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(!prompt->hasActiveFocus());
        QCOMPARE(prompt->property("text").toString(), QStringLiteral("old words")); // no tab typed
        title->forceActiveFocus();
        QTRY_VERIFY(title->hasActiveFocus());
        // A one-line text still wraps and grows (#567); a line break pasted into it is a space, Enter types none.
        QQuickItem *titleBox = find(app.window, "appInput-title");
        const qreal oneLine = titleBox->height();
        title->setProperty("text", QString("word ").repeated(80) + "end\nmore");
        QTRY_VERIFY(titleBox->height() > oneLine);
        QVERIFY(!title->property("text").toString().contains('\n'));
        QTest::keyClick(app.window, Qt::Key_Return);
        QVERIFY(!title->property("text").toString().contains('\n'));
        QTest::keyClick(app.window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(started.size(), 2);
        // The paste did not cut the field from its value: a value set later still shows.
        titleBox->setProperty("text", QStringLiteral("set later"));
        QTRY_COMPARE(title->property("text").toString(), QStringLiteral("set later"));
        qDeleteAll(app.engine.rootObjects());
    }

    // #405: the Run on control writes the canvas's document while the view runs its own copy: the window hands each change to the view, so
    // the App view's run goes where the person chose last (no window: the model and the view tied as main() ties them).
    void theAppViewsRunFollowsTheRunOnChoiceMadeInTheCanvas() {
        QJsonObject json = QJsonDocument::fromJson(QByteArray(appWorkflow)).object();
        QJsonObject graph = json.value("graph").toObject();
        graph.insert("run_on", "Pod");
        json.insert("graph", graph);
        App app(load(QJsonDocument(json).toJson()));
        Rig rig(app);
        rig.view.show("t", app.model.document(), {}, {});
        Document chosen = app.model.document();
        chosen.graph.runOn = QStringLiteral("local"); // as RunOnModel::setWorkflow commits it
        app.model.commitWhole(chosen, "Run on");
        QVERIFY(!rig.view.run().isEmpty());
        QCOMPARE(rig.started.last().document.graph.runOn, QStringLiteral("local"));
    }

    // Takes of an earlier session (#389) and Live (#471) in the real window: the strip has the runs of History for this file, their
    // pictures come by replay when the strip draws them, and Live is a switch Space flips. FUGUE_SHOT_DIR=<dir> also takes a picture.
    void earlierTakesComeBackAndLiveIsASwitch() {
        App app(load(lookApp), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        Rig rig(app);
        QVERIFY(app.open());
        QTemporaryDir appFolder, pictures;
        QDir(appFolder.path()).mkpath("inputs");
        QVERIFY(QImage((fugueSourceDir() + QStringLiteral("/templates/flux2-klein-9b-da-restore/inputs/reading-nook.jpg"))).save(appFolder.filePath("inputs/sample.png")));
        QFile workflow(appFolder.filePath("workflow.fugue"));
        QVERIFY(workflow.open(QIODevice::WriteOnly));
        workflow.write(lookApp);
        workflow.close();
        const QString file = appFolder.filePath("workflow.fugue");
        // Three runs of an earlier session, as the run service leaves them: the bound copy with the form, the result, the end.
        const QStringList prompts{"an old family portrait", "a wedding in 1950", "two children at the sea"};
        for (int i = 0; i < prompts.size(); ++i) {
            QImage image(1392, 752, QImage::Format_RGB32);
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    image.setPixelColor(x, y, QColor::fromHsv((60 + 110 * i + x * 90 / image.width() + y * 40 / image.height()) % 360, 120, 90 + 120 * y / image.height()));
            const QString picture = pictures.filePath(QString("take%1.png").arg(i));
            QVERIFY(image.save(picture));
            const Result<RunFolder> folder = RunFolder::create(app.dir.path() + "/runs", QString("20261125-00000%1-000-aaa%1").arg(i + 1));
            QVERIFY(folder.ok());
            QJsonObject bound = QJsonDocument::fromJson(lookApp).object();
            bound.insert(app::takeKey, app::takeRecord(file, {{"prompt", prompts.at(i)}, {"steps", 2 + i % 2}, {"seed", 1000 + 7 * i}},
                                                       {{"seed", "fixed"}}));
            QVERIFY(folder->writeWorkflow(bound).isEmpty());
            QVERIFY(folder->queued(file));
            folder->appendEvent({{"event", "node.done"}, {"node", "save"},
                                 {"shown", QJsonObject{{"image", QJsonObject{{"type", "image"}, {"path", picture}}}}}});
            folder->finish(RunStatus::Ok, {}, QDateTime::currentDateTimeUtc());
        }
        QVERIFY(app.workflows.openPath(file));
        QTRY_VERIFY(find(app.window, "appPage"));
        QTRY_COMPARE(rig.view.takes().size(), 3);
        QTRY_VERIFY([&rig] {
            const QVariantList takes = rig.view.takes();
            return std::all_of(takes.cbegin(), takes.cend(), [](const QVariant &take) { return !take.toMap().value("url").toString().isEmpty(); });
        }());
        QVERIFY(rig.view.shownInputs().contains("two children at the sea")); // the newest
        // Run again: one chooser (Off, On change, Repeat), arrows move it; off at first.
        QCOMPARE(rig.view.liveMode(), QStringLiteral("off"));
        QQuickItem *live = find(app.window, "appLiveMode");
        QVERIFY(live);
        live->forceActiveFocus();
        QTRY_VERIFY(live->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Right);
        QTRY_COMPARE(rig.view.liveMode(), QStringLiteral("live"));
        QTest::keyClick(app.window, Qt::Key_Left);
        QTRY_COMPARE(rig.view.liveMode(), QStringLiteral("off"));
        QTest::keyClick(app.window, Qt::Key_Right);
        QTRY_COMPARE(rig.view.liveMode(), QStringLiteral("live"));
        QCOMPARE(rig.started.size(), 0); // Live alone starts nothing until an input changes (Repeat would start at once)
        // R on a take runs it again with its inputs.
        QQuickItem *strip = find(app.window, "appTakes");
        QVERIFY(strip);
        strip->forceActiveFocus();
        QTRY_VERIFY(strip->hasActiveFocus());
        strip->setProperty("currentIndex", 2);
        QTest::keyClick(app.window, Qt::Key_R);
        QTRY_COMPARE(rig.started.size(), 1);
        QCOMPARE(rig.started.last().document.graph.nodes.value("encode").inputs.value("prompt").toJson(), QJsonValue("an old family portrait"));
        QCOMPARE(rig.started.last().document.graph.nodes.value("sample").inputs.value("seed").toJson(), QJsonValue(1000));
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (!dir.isEmpty()) {
            app.window->resize(1888, 971);
            QTest::qWait(500);
            QDir().mkpath(QString::fromLocal8Bit(dir));
            test_support::grab(app.window).save(QString::fromLocal8Bit(dir) + "/app-takes-live.png");
        }
        qDeleteAll(app.engine.rootObjects());
    }

    // The panel by keys alone (owner rule): focus the first input, Down opens the picture menu and Escape closes it, Tab goes through
    // the panel in reading order to Run, Ctrl+Enter runs from the first input, Enter on the focused Run runs, the takes strip takes
    // the arrows, and the Apps shelf (Ctrl+Shift+A, app.show-all) opens on a card, Enter opens it and Escape closes the dialog.
    void thePanelWorksByKeysAlone() {
        App app(load(lookApp));
        Rig rig(app);
        app.workflows.setTemplateRoots({{(fugueSourceDir() + QStringLiteral("/tests/apps/templates")), false}});
        QVERIFY(app.open());
        QQuickItem *first = find(app.window, "appImageChoose-image");
        QVERIFY(first);
        const QString picture = app.dir.path() + "/result.png";
        QVERIFY(QImage(8, 8, QImage::Format_RGB32).save(picture));
        const auto finish = [&](const char *run) {
            emit rig.service.event(run, {{"event", "run.started"}});
            emit rig.service.event(run, {{"event", "node.done"}, {"node", "save"},
                                         {"thumbnails", QJsonObject{{"image", QJsonObject{{"url", QUrl::fromLocalFile(picture).toString()}, {"source", picture}, {"width", 8}, {"height", 8}}}}}});
            emit rig.service.event(run, {{"event", "run.done"}, {"status", "ok"}});
        };
        first->forceActiveFocus();
        QTRY_VERIFY(first->hasActiveFocus());
        QQuickItem *menu = find(app.window, "appImageInput-image");
        QVERIFY(menu);
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_VERIFY(menu->property("menuOpen").toBool());
        QTest::keyClick(app.window, Qt::Key_Down); // arrows move in the menu
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("menuOpen").toBool());
        QTRY_VERIFY(first->hasActiveFocus());

        // Ctrl+Enter from the first input runs.
        QTest::keyClick(app.window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(rig.started.size(), 1);
        finish("r1");
        QTRY_VERIFY(rig.view.canRun());

        // Tab: reading order, the focus ring on a control of the panel each time, ending on Run.
        const auto named = [&](QQuickItem *item) {
            for (; item; item = item->parentItem())
                if (item->objectName().startsWith("app"))
                    return item->objectName();
            return QString();
        };
        QStringList order;
        for (int i = 0; i < 24 && (order.isEmpty() || !order.last().startsWith("appRun")); ++i) {
            QTest::keyClick(app.window, Qt::Key_Tab);
            QQuickItem *focused = app.window->activeFocusItem();
            order << (named(focused) + "/" + (focused ? focused->metaObject()->className() : "null"));
        }
        QVERIFY2(order.last().startsWith(QStringLiteral("appRun")), qPrintable(order.join(",")));
        const auto at = [&](const char *name) {
            for (int i = 0; i < order.size(); ++i)
                if (order.at(i).startsWith(QString::fromLatin1(name) + "/"))
                    return i;
            return -1;
        };
        QVERIFY2(at("appImageBrowse-image") >= 0 && at("appInput-steps") > at("appImageBrowse-image")
                 && at("appSeedRoll-seed") > at("appInput-steps") && at("appAdvanced") > at("appSeedRoll-seed")
                 && at("appRun") > at("appAdvanced"), qPrintable(order.join(',')));
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space}) // a chord is no press of the focused Run
            for (const Qt::KeyboardModifier chord : {Qt::AltModifier, Qt::MetaModifier})
                QTest::keyClick(app.window, key, chord);
        QCOMPARE(rig.started.size(), 1);
        QTest::keyClick(app.window, Qt::Key_Return); // Enter on the focused Run
        QCOMPARE(rig.started.size(), 2);
        finish("r2");

        // The takes strip: the arrows move, a take shows.
        QQuickItem *takes = nullptr;
        QTRY_VERIFY((takes = find(app.window, "appTakes")));
        takes->forceActiveFocus();
        QTRY_VERIFY(takes->hasActiveFocus());
        QCOMPARE(takes->property("currentIndex").toInt(), 0);
        QTest::keyClick(app.window, Qt::Key_Right);
        QTRY_COMPARE(takes->property("currentIndex").toInt(), 1);
        QTest::keyClick(app.window, Qt::Key_Left);
        QTRY_COMPARE(takes->property("currentIndex").toInt(), 0);

        // All apps: the key opens the window over the page with the focus on the search; Escape closes it; Down goes to the
        // cards and Enter opens the focused card.
        QVERIFY(app.commands.run("app.show-all"));
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QQuickItem *search = nullptr;
        QTRY_VERIFY((search = find(app.window, "appsSearch")) && search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "appShelfView"));
        QVERIFY(find(app.window, "appPage"));
        QVERIFY(app.commands.run("app.show-all"));
        QTRY_VERIFY(find(app.window, "appShelfView"));
        QQuickItem *grid = nullptr;
        QTRY_VERIFY((search = find(app.window, "appsSearch")) && search->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_VERIFY((grid = find(app.window, "appShelfGrid")) && grid->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_COMPARE(app.workflows.count(), 2);
        qDeleteAll(app.engine.rootObjects());
    }

    // #501: where the app runs is asked again when the workflow changes while the tab stays the same (a node pinned to a provider on
    // this machine, in the graph, and back to the App view): "Runs on" and the Needs panel follow the new answer, not the first one.
    void thePairedHostIsAskedAgainWhenAPinChanges() {
        const QString modelHash = "sha256:" + QString(64, QLatin1Char('a'));
        const auto workflow = [&](const QString &pin) {
            return QStringLiteral(R"({"fugue": 1,
              "app": {"format": 1, "title": "Pinned", "defaultView": "app", "inputs": [{"role": "prompt", "targets": ["enc.prompt"]}], "outputs": [{"node": "show"}]},
              "graph": {"nodes": {
                "models": {"type": "fugue/load-models", "version": "1.0.0", "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "hash": "%1", "name": "m.safetensors"},
                  "text_encoder": {"resource": "fugue/text-encoder", "hash": "sha256:%2", "name": "t.safetensors"}, "vae": {"resource": "fugue/vae", "hash": "sha256:%3", "name": "v.safetensors"}}},
                "enc": {"type": "fugue/text-encode", "version": "1.0.0" %4, "inputs": {"model": {"from": "models.model"}, "prompt": "a cat"}},
                "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "enc.conditioning"}}}}}})")
                .arg(modelHash, QString(64, QLatin1Char('b')), QString(64, QLatin1Char('c')),
                     pin.isEmpty() ? QString() : QStringLiteral(", \"provider\": \"%1\"").arg(pin))
                .toUtf8();
        };
        // The owner's providers.json is not read: the test's own home has this one (tests/test_environment.cpp).
        QFile providers(providersPath());
        QVERIFY(QDir().mkpath(QFileInfo(providers).absolutePath()));
        QVERIFY(providers.open(QIODevice::WriteOnly | QIODevice::Truncate));
        providers.write(R"({"providers": [{"name": "desk", "type": "omarchy"}, {"name": "gx10", "type": "fugue-helper", "address": ")" // moc: no // before a quote in a raw string
                        "http:" "//gx10.example.ts.net:8787\"}]}");
        providers.close();
        const auto requirementOf = [](const NodeType &type, const Values &) -> std::optional<Requirement> {
            if (type.id != QLatin1String("fugue/text-encode"))
                return std::nullopt;
            Requirement requirement;
            requirement.capability = QStringLiteral("text.encode");
            return requirement;
        };
        const PairedProbe probe = [](const QList<ProviderInstance> &helpers, std::function<void(const QMap<QString, Description> &)> done) {
            QMap<QString, Description> answered;
            for (const ProviderInstance &helper : helpers) {
                OfferedModel model;
                model.status = ModelStatus::Ready;
                Description description;
                description.sharesFilesystem = false; // a paired host takes its model files in the job
                description.capabilities << CapabilityOffer{QStringLiteral("text.encode"), {model}};
                answered.insert(helper.name, description);
            }
            done(answered);
        };
        App app(load(workflow({})));
        Rig rig(app, requirementOf, probe);
        QVERIFY(app.open());
        QTRY_COMPARE(rig.view.runsOn(), QStringLiteral("gx10"));
        rig.view.openInGraph();
        app.model.setDocument(load(workflow("desk"))); // pinned to the provider on this machine: the host cannot take the node
        rig.view.showApp();
        QTRY_VERIFY(rig.view.runsOn().isEmpty());
        QTRY_VERIFY(find(app.window, "appNeeds"));
        rig.view.needs()->setPlanSource([] { return ReadinessPlan(); }); // the panel is gone before the window is
        rig.view.needs()->setPlan(ReadinessPlan());
        QTRY_VERIFY(!find(app.window, "appNeeds"));
        QFile::remove(providersPath());
        qDeleteAll(app.engine.rootObjects());
    }

    // The Needs panel (#469): while the app lacks something it lists each item with its size and licence above the inputs; by keys alone
    // Tab reaches Download all first, then each row's Download; Enter presses; Show in graph jumps to the node; it clears when ready.
    void theNeedsPanelListsWhatIsMissingAndWorksByKeys() {
        App app(load(mediaWithModel()));
        Rig rig(app);
        NeedsModel *needs = rig.view.needs();
        needs->setPlanSource([] { return ReadinessPlan(); }); // the real source would find the made-up model missing: a fake plan instead
        QObject::disconnect(needs, nullptr, &app.workflows, nullptr); // the window's own answers (the sheet, a download) are not this test's
        QVERIFY(app.open());
        QVERIFY(!find(app.window, "appNeeds")); // ready: no panel
        QSignalSpy sheet(needs, &NeedsModel::getReadyRequested);
        QSignalSpy single(needs, &NeedsModel::downloadRequested);
        needs->setPlan(needsPlan());
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = find(app.window, "appNeeds")));
        QVERIFY(find(app.window, "appNeed-model:x.pth"));
        QVERIFY(find(app.window, "appNeed-model:flux-2-klein-9b-Q4_K_M.gguf"));
        QVERIFY(find(app.window, "appNeedsHeadline")->property("text").toString().contains("2 models"));
        // Tab from the top: the header's Download all comes before every input of the form.
        QStringList order;
        const auto named = [](QQuickItem *item) {
            for (; item; item = item->parentItem())
                if (item->objectName().startsWith("app"))
                    return item->objectName();
            return QString();
        };
        for (int i = 0; i < 12 && !order.contains("appNeedsAll"); ++i) {
            QTest::keyClick(app.window, Qt::Key_Tab);
            order << named(app.window->activeFocusItem());
        }
        QVERIFY2(order.contains("appNeedsAll"), qPrintable(order.join(',')));
        QCOMPARE(app.window->activeFocusItem()->objectName(), QStringLiteral("appNeedsAll"));
        QTest::keyClick(app.window, Qt::Key_Return); // models only: the click is the yes
        QCOMPARE(sheet.size(), 1);
        QCOMPARE(sheet.first().first().toBool(), true);
        // The next stops are the rows' buttons; Enter on a model's Download asks for that one.
        QStringList rows;
        for (int i = 0; i < 6 && single.isEmpty(); ++i) {
            QTest::keyClick(app.window, Qt::Key_Tab);
            const QString at = named(app.window->activeFocusItem());
            rows << at;
            if (at.startsWith("appNeedGet-"))
                QTest::keyClick(app.window, Qt::Key_Return);
        }
        QVERIFY2(single.size() == 1, qPrintable(rows.join(',')));
        // Show in graph: the model's node is selected in the graph, which is shown.
        QQuickItem *show = find(app.window, "appNeedShow-model:x.pth");
        QVERIFY(show);
        QVERIFY(!find(app.window, "appNeedShow-model:flux-2-klein-9b-Q4_K_M.gguf")); // in no node
        tap(app.window, show);
        QTRY_VERIFY(!rig.view.shown());
        QCOMPARE(app.model.selectedIds(), QStringList{"up"});
        // Back in the App view, ready now: the panel is gone.
        rig.view.showApp();
        needs->setPlan(ReadinessPlan());
        QTRY_VERIFY(!find(app.window, "appNeeds"));
        qDeleteAll(app.engine.rootObjects());
    }

    // The Needs panel's Use my file (UI design 2026-11-26): a model with a file of the same weights on disk has Use my file after Download
    // (never the primary), says which file, and reads its own file while it is read; the headline counts only the downloads; with every
    // model covered the header chip is Use my file and uses them all at once (no sheet), with some covered it is Get ready…. With
    // FUGUE_SHOT_DIR it draws the panel in both states.
    void theNeedsPanelOffersUseMyFileAndTheHeaderChipFollows() {
        App app(load(mediaWithModel()));
        Rig rig(app);
        NeedsModel *needs = rig.view.needs();
        needs->setPlanSource([] { return ReadinessPlan(); });
        QObject::disconnect(needs, nullptr, &app.workflows, nullptr);
        QVERIFY(app.open());
        const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR");
        const auto shoot = [&](const QString &name) {
            if (shots.isEmpty())
                return;
            QDir().mkpath(shots);
            app.window->resize(900, 700);
            QTest::qWait(500);
            QVERIFY(test_support::grab(app.window).save(shots + "/" + name + ".png"));
        };
        const QVariantMap mine{{"file", "qwen_3_8b_int8_convrot.safetensors"}, {"same", "same model, INT8"}};
        QSignalSpy used(needs, &NeedsModel::useRequested);
        QSignalSpy sheet(needs, &NeedsModel::getReadyRequested);
        // Mixed: the first has a file of its own, the second has none.
        needs->setUseSource([&](const QString &hash) { return hash == upscaleHash ? mine : QVariantMap(); });
        needs->setPlan(needsPlan());
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = find(app.window, "appNeeds")));
        QQuickItem *header = find(app.window, "appNeedsAll");
        QCOMPARE(header->property("text").toString(), QString("Get ready…"));
        QVERIFY(find(app.window, "appNeedsHeadline")->property("text").toString().contains("You have 1 on disk."));
        QQuickItem *use = find(app.window, "appNeedUse-model:x.pth");
        QVERIFY(use && use->property("toned").toBool() && !use->property("primary").toBool());
        QCOMPARE(use->property("text").toString(), QString("Use my file"));
        QVERIFY(!find(app.window, "appNeedUse-model:flux-2-klein-9b-Q4_K_M.gguf")); // no file of its own: only Download
        QVERIFY(find(app.window, "appNeedGet-model:flux-2-klein-9b-Q4_K_M.gguf"));
        shoot("needs-panel-mixed");
        QTest::qWait(100); // the panel lays out once more after its first rows
        tap(app.window, find(app.window, "appNeedsAll"));
        QCOMPARE(used.size(), 0); // the sheet decides for a mix
        QCOMPARE(sheet.size(), 1);
        QCOMPARE(sheet.first().first().toBool(), false);
        // Its own row reads the file, and the other rows stay pressable.
        needs->setReading({{upscaleHash, 42}});
        QTRY_COMPARE(find(app.window, "appNeedUse-model:x.pth")->property("text").toString(), QString("Reading your file… 42%"));
        QVERIFY(!find(app.window, "appNeedUse-model:x.pth")->isEnabled());
        QVERIFY(find(app.window, "appNeedGet-model:flux-2-klein-9b-Q4_K_M.gguf")->isEnabled());
        shoot("needs-panel-reading");
        needs->setReading({});
        // Every model covered: the header chip uses the files at once.
        needs->setUseSource([&](const QString &) { return mine; });
        needs->setPlan(needsPlan());
        QTRY_COMPARE(find(app.window, "appNeedsAll")->property("text").toString(), QString("Use my 2 files"));
        QVERIFY(find(app.window, "appNeedsHeadline")->property("text").toString().contains("you have them on disk"));
        shoot("needs-panel-all-covered");
        tap(app.window, find(app.window, "appNeedsAll"));
        QCOMPARE(used.size(), 1);
        QCOMPARE(used.first().first().toStringList(), (QStringList{upscaleHash, otherHash}));
        QCOMPARE(sheet.size(), 1); // no second sheet
        qDeleteAll(app.engine.rootObjects());
    }

    // The per-type controls are in the form and one key flips a switch (the values are test_app_view's).
    void everyKindOfInputHasItsControlAndASwitchTakesTheKeyboard() {
        App app(load(mediaApp));
        RunSetup setup;
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        RunService service(setup);
        CanvasRuns runs(&app.model, &app.workflows, &service, &app.registry);
        runs.registerCommands(app.commands);
        app.runs = &runs;
        QList<RunRequest> started;
        AppView view([&started](const RunRequest &request) { started << request; return QStringLiteral("r%1").arg(started.size()); },
                     [](const QString &) {}, &app.registry);
        bindAppView(app.windowView, view, app.workflows, app.model, service, app.commands, runs);
        app.appView = &view;
        QVERIFY(app.open());
        for (const char *name : {"appInput-image", "appInput-mask", "appInput-tapered", "appInput-model", "appInput-seed",
                                 "appSeedMode-seed", "appImageBrowse-image"})
            QVERIFY2(find(app.window, name), name);
        QQuickItem *toggle = find(app.window, "appInput-tapered");
        toggle->forceActiveFocus();
        QTRY_VERIFY(toggle->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_COMPARE(view.valueOf("tapered").toBool(), false);
        QCOMPARE(toggle->property("checked").toBool(), false);
        QVERIFY(app.commands.run("run.start"));
        QCOMPARE(started.first().document.graph.nodes.value("grow").inputs.value("tapered_corners").toJson(), QJsonValue(false));
        qDeleteAll(app.engine.rootObjects());
    }

    // A switch with a section heads it: the section's other inputs stay in the form, dimmed while it is off; Space flips it, the form says what
    // goes on in place of the stage, and the run's copy has the stage bypassed (spec 4.9). FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>
    // FUGUE_SHOT_TAG=<tag>] takes `toggle-section-on` and `toggle-section-off`.
    void aSwitchHeadsItsSectionAndTheOthersDimWhileItIsOff() {
        App app(load(stageApp), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "appSection-Upscale"));
        QQuickItem *toggle = find(app.window, "appInput-scale");
        QQuickItem *size = find(app.window, "appSectionInput-size");
        QVERIFY(toggle && size && find(app.window, "appInput-size"));
        QVERIFY(!find(app.window, "appInput-title")->parentItem()->objectName().startsWith("appSection")); // the plain input is not in the section
        QCOMPARE(toggle->property("checked").toBool(), true);
        QCOMPARE(size->opacity(), 1.0);
        const auto shot = [&](const char *name) {
            if (const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR"); !out.isEmpty()) {
                QTest::qWait(250);
                QDir().mkpath(out);
                QVERIFY(test_support::grab(app.window).save(out + "/" + name + qEnvironmentVariable("FUGUE_SHOT_TAG") + ".png"));
            }
        };
        shot("toggle-section-on");
        toggle->forceActiveFocus();
        QTRY_VERIFY(toggle->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_COMPARE(rig.view.valueOf("scale").toBool(), false);
        QTRY_COMPARE(toggle->property("checked").toBool(), false);
        QTRY_COMPARE(size->opacity(), 0.45);                         // dimmed, not hidden
        QVERIFY(find(app.window, "appInput-size"));
        bool said = false;
        for (QQuickItem *text : textsIn(app.window->contentItem()))
            said = said || text->property("text").toString() == QStringLiteral("Off: the picture goes on unscaled.");
        QVERIFY(said);
        shot("toggle-section-off");
        QVERIFY(app.commands.run("run.start"));
        QCOMPARE(rig.started.last().document.graph.nodes.value("up").mode, NodeMode::Bypass);
        QCOMPARE(app.model.document().graph.nodes.value("up").mode, NodeMode::Normal); // the open workflow is not changed
        emit rig.service.event("r1", {{"event", "run.done"}, {"status", "ok"}});
        QTRY_VERIFY(!rig.view.busy());
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_COMPARE(size->opacity(), 1.0);
        QVERIFY(app.commands.run("run.start"));
        QCOMPARE(rig.started.last().document.graph.nodes.value("up").mode, NodeMode::Normal);
        qDeleteAll(app.engine.rootObjects());
    }

    // Ctrl+V with a picture on the clipboard (the offscreen platform's own) fills the picture input; a focused text field keeps it.
    void ctrlVPastesAPictureIntoTheAppUnlessATextFieldHasTheFocus() {
        App app(load(mediaApp));
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "appInput-image"));
        QVERIFY(rig.view.valueOf("image").toString().isEmpty());
        QImage picture(6, 4, QImage::Format_RGB32);
        picture.fill(Qt::red);
        auto *data = new QMimeData;
        data->setImageData(picture);
        QGuiApplication::clipboard()->setMimeData(data);
        QQuickItem *seed = find(app.window, "appInput-seed");
        QVERIFY(seed);
        seed->forceActiveFocus(); // a text field: the key is its own
        QTRY_VERIFY(seed->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_V, Qt::ControlModifier);
        QTest::qWait(50);
        QVERIFY(rig.view.valueOf("image").toString().isEmpty());
        find(app.window, "appInput-image")->forceActiveFocus(); // the picture well: the page's paste
        QTest::keyClick(app.window, Qt::Key_V, Qt::ControlModifier);
        QTRY_VERIFY(!rig.view.valueOf("image").toString().isEmpty());
        QVERIFY(QFileInfo(rig.view.valueOf("image").toString()).isFile());
        qDeleteAll(app.engine.rootObjects());
    }

    // The performance budget (docs/canvas-look.md 20, Performance): an App view that has settled draws nothing: no animation, timer or
    // effect keeps the scene graph busy, so no frame is swapped for a second.
    // One function per look so the two land in different shards (each waits for the page to settle).
    void anIdleAppViewDoesNotRedrawInCalm() { idleAppViewDoesNotRedraw(QStringLiteral("calm")); }
    void anIdleAppViewDoesNotRedrawInFlat() { idleAppViewDoesNotRedraw(QStringLiteral("flat")); }

private:
    void idleAppViewDoesNotRedraw(const QString &preset) {
        App app(load(mediaApp));
        Rig rig(app);
        QVERIFY(app.open());
        QCOMPARE(app.settings.applyLookPreset(preset), QString());
        QTRY_VERIFY(find(app.window, "appInput-seed"));
        // Wait on the condition, not a fixed time: the page settles when 300 ms pass with no frame (the preset's colour changes and
        // the frosted controls' measure, 150 ms later, animate once); from then on it must stay so for half a second.
        const int frames = test_support::framesOnceSettled(app.window);
        QVERIFY2(frames >= 0, "the App view never stopped drawing");
        QCOMPARE(frames, 0);
        // The form's scroll bar shows (the fixture's form is taller than the page) with no track at rest: Material's fade wrote the
        // track's opacity to 1 when the bar showed (#823).
        QQuickItem *bar = scroll_checks::barOf(find(app.window, "appForm"));
        QVERIFY(bar && bar->isVisible());
        QCOMPARE(bar->property("background").value<QQuickItem *>()->opacity(), 0.0);
        qDeleteAll(app.engine.rootObjects());
    }

private slots:

    // The − and + of a Fixed seed in the form (docs/ui-ergonomics.md 2026-12-01): 24 px or more, they step the number the field shows by 1,
    // dim at the ends of the range (a press then does nothing), follow a number typed, and go away with Random and Increment.
    void aFixedSeedsMinusAndPlusStepTheNumberInTheFormAndGoInRandomAndIncrement() {
        App app(load(mediaApp));
        Rig rig(app);
        QVERIFY(app.open());
        app.window->resize(960, 1000); // the whole form in view: a press on a chip below the scroll's end would land on the bar
        QQuickItem *less = nullptr, *more = nullptr, *mode = nullptr;
        QTRY_VERIFY((less = find(app.window, "appSeedLess-seed")) && (more = find(app.window, "appSeedMore-seed"))
                    && (mode = find(app.window, "appSeedMode-seed")));
        QQuickItem *field = find(app.window, "appInput-seed");
        QVERIFY(field);
        QVERIFY(less->width() >= 24 && less->height() >= 24 && more->width() >= 24 && more->height() >= 24);
        QCOMPARE(field->property("text").toString(), QStringLiteral("3"));
        QTRY_VERIFY(find(app.window, "appForm")->height() >= 575); // laid out at the new size, the whole form in view
        app.window->grabWindow();
        tap(app.window, more);
        QTRY_COMPARE(field->property("text").toString(), QStringLiteral("4"));
        tap(app.window, less);
        tap(app.window, less);
        QTRY_COMPARE(field->property("text").toString(), QStringLiteral("2"));
        QCOMPARE(rig.view.valueOf("seed").toInt(), 2);
        QCOMPARE(rig.view.seedMode("seed"), QStringLiteral("fixed")); // a press never changes the mode
        // A number typed in the field is the one stepped.
        const auto typeSeed = [&](const QString &digits) {
            field->forceActiveFocus();
            QTest::keyClick(app.window, Qt::Key_A, Qt::ControlModifier);
            for (const QChar digit : digits)
                QTest::keyClick(app.window, digit.toLatin1());
        };
        typeSeed("41");
        QTRY_COMPARE(rig.view.valueOf("seed").toInt(), 41);
        tap(app.window, more);
        QTRY_COMPARE(field->property("text").toString(), QStringLiteral("42"));

        // The ends: 0 has no − and 2^53 - 1 no +; a press there changes nothing and the number is exact.
        typeSeed("0");
        QTRY_VERIFY(!less->isEnabled());
        tap(app.window, less);
        QCOMPARE(field->property("text").toString(), QStringLiteral("0"));
        typeSeed("9007199254740990");
        QTRY_VERIFY(less->isEnabled() && more->isEnabled());
        tap(app.window, more);
        QTRY_COMPARE(field->property("text").toString(), QStringLiteral("9007199254740991"));
        QTRY_VERIFY(!more->isEnabled());
        tap(app.window, more);
        QCOMPARE(field->property("text").toString(), QStringLiteral("9007199254740991"));
        QVERIFY(less->isEnabled());

        // Random and Increment: no buttons (the dice stays); Fixed brings them back.
        QMetaObject::invokeMethod(mode, "moved", Q_ARG(int, 1));
        QTRY_VERIFY(!find(app.window, "appSeedMore-seed") && !find(app.window, "appSeedLess-seed"));
        QVERIFY(find(app.window, "appSeedRoll-seed"));
        QMetaObject::invokeMethod(mode, "moved", Q_ARG(int, 2));
        QTRY_COMPARE(rig.view.seedMode("seed"), QStringLiteral("increment"));
        QVERIFY(!find(app.window, "appSeedMore-seed") && !find(app.window, "appSeedLess-seed"));
        QMetaObject::invokeMethod(mode, "moved", Q_ARG(int, 0));
        QTRY_VERIFY(find(app.window, "appSeedMore-seed") && find(app.window, "appSeedLess-seed"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // At the window's narrowest (640 px), at the default text size and at 20, every option of the seed's mode and of Run again is whole and
    // inside its card; in a right-to-left language, from the start or picked while the window is open, the highlight is on the chosen one.
    void theFormsChoosersStayInTheirCardsAtTheNarrowestAndRightToLeft() {
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        for (const bool mirroredFromTheStart : {false, true}) {
            App app(load(lookApp));
            Rig rig(app);
            if (mirroredFromTheStart)
                QVERIFY(pickLanguage(app, "he", Qt::RightToLeft));
            QVERIFY(app.open());
            app.window->resize(640, 1700);
            const auto box = [](QQuickItem *item) { return item->mapRectToScene(item->boundingRect()); };
            const auto fits = [&](const char *name, int options) -> QString {
                QQuickItem *seg = find(app.window, name);
                if (!seg)
                    return QStringLiteral("no %1").arg(name);
                QQuickItem *card = seg;
                while (card && !QByteArray(card->metaObject()->className()).startsWith("KitGroup"))
                    card = card->parentItem();
                if (!card)
                    return QStringLiteral("%1 has no card").arg(name);
                const QRectF in = box(card).intersected(box(find(app.window, "appPanel")));
                const QList<QQuickItem *> words = textsIn(seg);
                if (words.size() != options)
                    return QStringLiteral("%1 has %2 words").arg(name).arg(words.size());
                for (QQuickItem *word : words)
                    if (word->property("truncated").toBool() || !in.contains(box(word)))
                        return QStringLiteral("%1: %2 is cut or outside, %3 to %4 in a card %5 to %6").arg(name, word->property("text").toString())
                            .arg(box(word).x()).arg(box(word).right()).arg(in.x()).arg(in.right());
                QQuickItem *thumb = seg->findChild<QQuickItem *>("kitSegmentedThumb");
                if (!box(thumb).contains(box(words.at(seg->property("currentIndex").toInt()))))
                    return QStringLiteral("%1: the highlight is not on the chosen option").arg(name);
                return {};
            };
            for (const int text : {12, 20}) {
                QVERIFY(setTextSize(app, text));
                for (const char *name : {"appSeedMode-seed", "appLiveMode"})
                    QTRY_COMPARE(fits(name, 3), QString());
            }
            QVERIFY(setTextSize(app, 12));
            const bool rtl = !mirroredFromTheStart;
            QVERIFY(pickLanguage(app, rtl ? "he" : "en", rtl ? Qt::RightToLeft : Qt::LeftToRight));
            for (const char *name : {"appSeedMode-seed", "appLiveMode"})
                QTRY_COMPARE(fits(name, 3), QString());
            QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        }
    }

    // At the window's narrowest with large text the picture's file name is cut inside its chooser, and the whole of it is the tooltip.
    void aLongFileNameIsCutInsideItsChooserWithATooltip() {
        App app(load(lookApp));
        Rig rig(app);
        QVERIFY(app.open());
        app.window->resize(640, 1100);
        QVERIFY(setTextSize(app, 20));
        QQuickItem *chooser = nullptr;
        QTRY_VERIFY((chooser = find(app.window, "appImageChoose-image")));
        const QString name = "a-photograph-of-the-harbour-in-the-evening-1962.png";
        rig.view.setValue("image", "inputs/" + name);
        emit rig.view.valueChanged("image");
        QTRY_COMPARE(chooser->property("text").toString(), name);
        const auto box = [](QQuickItem *item) { return item->mapRectToScene(item->boundingRect()); };
        app.window->grabWindow(); // laid out
        const QList<QQuickItem *> words = textsIn(chooser);
        QCOMPARE(words.first()->property("text").toString(), name);
        QTRY_VERIFY(box(find(app.window, "appPanel")).contains(box(chooser)));
        QVERIFY(box(chooser).contains(box(words.first())));
        QVERIFY(words.first()->property("truncated").toBool());
        QVERIFY(words.first()->width() > 60); // room for a start and an end of it
        QTest::mouseMove(app.window, box(chooser).center().toPoint());
        QTRY_VERIFY(QQmlProperty(chooser, "ToolTip.visible", qmlContext(chooser)).read().toBool());
        QCOMPARE(QQmlProperty(chooser, "ToolTip.text", qmlContext(chooser)).read().toString(), name);
        rig.view.setValue("image", "inputs/a.png");
        emit rig.view.valueChanged("image");
        QTRY_COMPARE(chooser->property("tip").toString(), QString());
    }

    // The form's card stands off the panel's edges the same on its start and on its end side, left to right and mirrored, from the start
    // or picked while the window is open.
    void theFormsCardIsInsetTheSameWhenMirrored() {
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        QPointF plain; // start, end gap left to right
        for (const bool mirroredFromTheStart : {false, true}) {
            App app(load(lookApp));
            Rig rig(app);
            if (mirroredFromTheStart)
                QVERIFY(pickLanguage(app, "he", Qt::RightToLeft));
            QVERIFY(app.open());
            app.window->resize(1200, 1100);
            QTRY_VERIFY(find(app.window, "appSeedMode-seed"));
            const auto gaps = [&app]() -> QPointF {
                QQuickItem *card = find(app.window, "appSeedMode-seed");
                while (card && !QByteArray(card->metaObject()->className()).startsWith("KitGroup"))
                    card = card->parentItem();
                QQuickItem *panel = find(app.window, "appPanel");
                if (!card || !panel)
                    return {};
                const QRectF in = card->mapRectToScene(card->boundingRect()), out = panel->mapRectToScene(panel->boundingRect());
                const bool rtl = QGuiApplication::layoutDirection() == Qt::RightToLeft;
                const qreal left = in.left() - out.left(), right = out.right() - in.right();
                return rtl ? QPointF(right, left) : QPointF(left, right);
            };
            if (!mirroredFromTheStart) {
                QTRY_VERIFY(gaps().x() >= 8 && gaps().y() >= 8);
                plain = gaps();
                QVERIFY(pickLanguage(app, "he", Qt::RightToLeft));
            }
            QTRY_VERIFY2(gaps() == plain, qPrintable(QString("%1 and %2, left to right %3 and %4").arg(gaps().x()).arg(gaps().y()).arg(plain.x()).arg(plain.y())));
            QVERIFY(pickLanguage(app, "en", Qt::LeftToRight));
            QTRY_COMPARE(gaps(), plain);
        }
    }

    // FUGUE_SHOT_DIR=<folder> (FUGUE_SHOT_THEME, FUGUE_SHOT_TAG, FUGUE_SHOT_TEXT=20, FUGUE_SHOT_RTL=load|live: Hebrew from the start, or
    // picked in Omarchy while the window is open): the form's seed row on Fixed with its
    // − and +, on Random, and with a 16-digit number, at the window's narrowest (640 px) and at 1000 px. Pictures only.
    void theSeedRowsMinusAndPlusLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        App app(load(lookApp), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12});
        Rig rig(app);
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (const int text = qEnvironmentVariableIntValue("FUGUE_SHOT_TEXT"))
            QVERIFY(setTextSize(app, text));
        const QString rtl = qEnvironmentVariable("FUGUE_SHOT_RTL");
        if (rtl == "load")
            QVERIFY(pickLanguage(app, "he", Qt::RightToLeft));
        QVERIFY(app.open());
        if (rtl == "live")
            QVERIFY(pickLanguage(app, "he", Qt::RightToLeft));
        QTRY_VERIFY(find(app.window, "appSeedMore-seed"));
        for (const int width : {640, 1000}) {
            app.window->resize(width, app.theme.textSize() > 12 ? 1700 : 1100); // the whole form, the seed with it
            QTest::qWait(300);
            rig.view.setSeedMode("seed", "fixed");
            rig.view.setValue("seed", 3.0);
            rig.view.setSeedMode("seed", "fixed");
            QTest::qWait(200);
            QVERIFY(test_support::grab(app.window).save(QString("%1/app-seed-%2-%3-fixed.png").arg(out, tag).arg(width)));
            rig.view.setValue("seed", 4503599627370497.0);
            rig.view.setSeedMode("seed", "fixed"); // says the field to show it
            QTest::qWait(200);
            QVERIFY(test_support::grab(app.window).save(QString("%1/app-seed-%2-%3-long.png").arg(out, tag).arg(width)));
            rig.view.setSeedMode("seed", "random");
            QTest::qWait(200);
            QVERIFY(test_support::grab(app.window).save(QString("%1/app-seed-%2-%3-random.png").arg(out, tag).arg(width)));
        }
        qDeleteAll(app.engine.rootObjects());
    }

    // The seed row: Random and back to Fixed through the control keeps a number in the field; Clear empties a result.
    void theSeedModeControlReachesTheStoreAndClearEmptiesTheResult() {
        App app(load(mediaApp));
        Rig rig(app);
        QVERIFY(app.open());
        QQuickItem *mode = nullptr;
        QTRY_VERIFY((mode = find(app.window, "appSeedMode-seed")));
        QQuickItem *field = find(app.window, "appInput-seed");
        QCOMPARE(field->property("text").toString(), QStringLiteral("3"));
        QCOMPARE(mode->property("currentIndex").toInt(), 0); // Fixed
        // By key: the chooser is one tab stop, Right chooses Random, Left Fixed again; the number field then shows and hides.
        mode->forceActiveFocus();
        QTRY_VERIFY(mode->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Right);
        QTRY_COMPARE(rig.view.seedMode("seed"), QStringLiteral("random"));
        QTRY_COMPARE(field->property("text").toString(), QString());
        QTRY_COMPARE(mode->property("currentIndex").toInt(), 1);
        QTest::keyClick(app.window, Qt::Key_Left);
        QTRY_COMPARE(rig.view.seedMode("seed"), QStringLiteral("fixed"));
        QTRY_COMPARE(field->property("text").toString(), QStringLiteral("3"));
        // By the signal a press makes: Increment.
        QMetaObject::invokeMethod(mode, "moved", Q_ARG(int, 2));
        QTRY_COMPARE(rig.view.seedMode("seed"), QStringLiteral("increment"));
        QMetaObject::invokeMethod(mode, "moved", Q_ARG(int, 0));
        QTRY_COMPARE(rig.view.seedMode("seed"), QStringLiteral("fixed"));
        QCOMPARE(mode->property("currentIndex").toInt(), 0);

        QVERIFY(!find(app.window, "appClear"));
        const QString picture = app.dir.path() + "/a.png"; // a real file: the stage and the strip load it
        QVERIFY(QImage(4, 4, QImage::Format_RGB32).save(picture));
        rig.view.run();
        rig.view.onEvent("r1", QJsonObject{{"event", "run.started"}});
        rig.view.onEvent("r1", QJsonObject{{"event", "node.done"}, {"node", "save"},
                                           {"thumbnails", QJsonObject{{"image", QJsonObject{{"url", QUrl::fromLocalFile(picture).toString()}, {"source", picture},
                                                                                            {"width", 4}, {"height", 4}}}}}});
        QVERIFY(!find(app.window, "appClear")); // the run still goes: Cancel is in the toolbar's place
        QVERIFY(find(app.window, "appCancel"));
        rig.view.onEvent("r1", QJsonObject{{"event", "run.done"}, {"status", "ok"}});
        QQuickItem *clear = nullptr;
        QTRY_VERIFY((clear = find(app.window, "appClear")));
        QVERIFY(clear->isEnabled());
        // The "…" menu opens wide enough for its entries (owner, 2026-11-25: it opened as a 4px strip, no width was set).
        QObject *more = app.window->findChild<QObject *>("appMoreMenu");
        QVERIFY(more);
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = find(app.window, "appMore")));
        for (int attempt = 0; attempt < 5 && !more->property("opened").toBool(); ++attempt) { // the toolbar can still be settling on a cold start
            tap(app.window, chip);
            QTest::qWait(200);
        }
        QTRY_VERIFY(more->property("opened").toBool());
        QVERIFY2(more->property("width").toReal() >= 128, qPrintable(QString::number(more->property("width").toReal())));
        const QPointF under = chip->mapToScene(QPointF(0, chip->height()));
        QVERIFY(std::abs(more->property("y").toReal() - under.y()) < 16); // opens under the chip, not in the corner
        if (const QByteArray dir = qgetenv("FUGUE_SHOT_DIR"); !dir.isEmpty())
            test_support::grab(app.window).save(QString::fromLocal8Bit(dir) + "/app-more-menu.png");
        QMetaObject::invokeMethod(more, "close");
        QTRY_VERIFY(!more->property("visible").toBool());
        QTRY_VERIFY(find(app.window, "appReuseInputs")); // the toolbar has all its buttons: the layout is settled before the press
        QPointF where;
        QTRY_VERIFY((where == clear->mapToScene(QPointF())) || ((where = clear->mapToScene(QPointF())) != QPointF() && false)); // stopped moving
        QCOMPARE(rig.view.results().size(), 1);
        // The toolbar can still be settling on a cold start (the first run after a build compiles the QML): press again until it takes.
        for (int attempt = 0; attempt < 5 && !rig.view.results().isEmpty(); ++attempt) {
            if (QQuickItem *button = find(app.window, "appClear"))
                tap(app.window, button);
            QTest::qWait(300);
        }
        QTRY_VERIFY(rig.view.results().isEmpty());
        QTRY_VERIFY(!find(app.window, "appClear"));
        QVERIFY(rig.view.takes().isEmpty()); // Clear empties the stage and the strip (owner, 2026-11-25)
        QCOMPARE(rig.view.takeIndex(), -1);
        QVERIFY(!find(app.window, "appTakes"));
        qDeleteAll(app.engine.rootObjects());
    }

    // The mask input of the form: Paint mask opens the editor on the form's picture, a stroke shows in the editor's layer, and OK
    // sets the input to the stored file, which the run then binds (owner, 2026-11-25: "mask painting does not create or show the mask").
    void paintingAMaskInTheFormShowsTheStrokeAndSetsTheInput() {
        App app(load(mediaApp));
        Rig rig(app);
        QVERIFY(app.open());
        QTRY_VERIFY(find(app.window, "appInput-mask"));
        QTemporaryDir files;
        QImage picture(200, 150, QImage::Format_RGB32);
        picture.fill(Qt::gray);
        QVERIFY(picture.save(files.filePath("photo.png")));
        rig.view.setValue("image", files.filePath("photo.png"));
        QCOMPARE(rig.view.maskPicture().value("width").toInt(), 200);
        paintAMask(app, rig);
        qDeleteAll(app.engine.rootObjects());
    }

private:
    // Paint mask is pressed, a stroke is dragged over the picture and OK is taken: the stroke is in the editor's layer and the input
    // holds the stored mask, which the form says is Painted.
    void paintAMask(App &app, Rig &rig) {
        QPointF where; // the form settles as the picture loads: press where the button stopped
        QTRY_VERIFY((where == find(app.window, "appInput-mask")->mapToScene(QPointF())) || ((where = find(app.window, "appInput-mask")->mapToScene(QPointF())) != QPointF() && false));
        tap(app.window, find(app.window, "appInput-mask"));
        QObject *editor = nullptr; // a Popup, not an item: the form's Loader holds it
        const auto openEditor = [&] {
            for (QQuickItem *child : find(app.window, "appInput-mask")->parentItem()->childItems())
                if (QObject *made = child->property("item").value<QObject *>())
                    editor = made;
            return editor != nullptr;
        };
        QTRY_VERIFY(openEditor() && editor->property("opened").toBool());
        const QSizeF size = editor->property("imageSize").toSizeF();
        QCOMPARE(size, QSizeF(rig.view.maskPicture().value("width").toInt(), rig.view.maskPicture().value("height").toInt()));
        QVERIFY(size.width() > 0);
        auto *layer = editor->property("layer").value<fugue::MaskLayer *>();
        QVERIFY(layer);
        QTRY_VERIFY(layer->zoom() > 0);
        editor->setProperty("brushSize", qMax(4.0, size.height() / 8));
        QTest::qWait(60);
        const auto at = [&](double x, double y) {
            return layer->mapToScene(QPointF(layer->originX() + x * layer->zoom(), layer->originY() + y * layer->zoom())).toPoint();
        };
        const QPoint middle = at(size.width() / 2, size.height() / 2);
        const QImage before = test_support::grab(app.window);
        QTest::mousePress(app.window, Qt::LeftButton, {}, at(size.width() / 4, size.height() / 2));
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(app.window, at(size.width() * (0.25 + 0.05 * i), size.height() / 2));
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, at(size.width() * 0.65, size.height() / 2));
        QVERIFY(!layer->isEmpty());
        QTest::qWait(60);
        QVERIFY2(test_support::grab(app.window).pixel(middle) != before.pixel(middle), "the stroke is not drawn over the picture");
        if (const QByteArray dir = qgetenv("FUGUE_SHOT_DIR"); !dir.isEmpty()) { // the editor as the form opens it, to look at
            QTest::qWait(100);
            test_support::grab(app.window).save(QString("%1/app-mask-editor.png").arg(QString::fromLocal8Bit(dir)));
        }
        QCOMPARE(layer->valueAt(int(size.width() / 2), int(size.height() / 2)), 255);
        QMetaObject::invokeMethod(editor, "accept");
        const QString stored = rig.view.valueOf("mask").toString();
        QVERIFY2(!stored.isEmpty(), "OK left the mask input empty");
        QVERIFY(QFileInfo(stored).isFile());
        QTRY_COMPARE(find(app.window, "appMaskState-mask")->property("text").toString(), QStringLiteral("Painted"));
    }

};

FUGUE_TEST_MAIN(TestAppWindow, QGuiApplication)
#include "test_app_window.moc"
