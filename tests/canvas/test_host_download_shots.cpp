// The question about the models a host lacks (spec 8.3, download on run), as a window shows it: with the version picker, with a model Fugue
// knows no source for (only Cancel), and while the files download. It also checks the dialog's answers reach CanvasRuns. Pictures are written
// only with a folder:
//
//   FUGUE_SHOT_DIR=<dir> FUGUE_SHOT_THEME=catppuccin FUGUE_SHOT_TAG=dark build/test_host_download_shots
//   FUGUE_SHOT_DIR=<dir> FUGUE_SHOT_THEME=catppuccin-latte FUGUE_SHOT_TAG=light build/test_host_download_shots
//
// Right to left: FUGUE_SHOT_RTL=1. Each picture is <dir>/<name>-<tag>.png.

#include <QDir>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QQuickItem>
#include <QQuickStyle>
#include <QtTest>

#include "canvas_app.h"
#include "run/canvas_runs.h"
#include "run/run_bar.h"
#include "run/run_service.h"
#include "../window_grab.h"

using namespace canvas_test;
using namespace fugue;

namespace {

QJsonObject model(const QString &name, double size, const QString &sourceHost, bool known, const QJsonArray &variants = {}, int variant = 0) {
    return QJsonObject{{"host", "gx10"}, {"model", name}, {"size", size}, {"source_host", sourceHost}, {"downloadable", known},
                       {"unknown_source", !known}, {"why", known ? QString() : QStringLiteral("Fugue doesn't know where to download it.")},
                       {"variants", variants}, {"variant", variant}, {"substitute", QString()}};
}

QJsonObject version(const QString &label, double size, bool fits, bool recommended, const QString &license = {}) {
    return QJsonObject{{"label", label}, {"name", label}, {"size", size}, {"fits", fits}, {"recommended", recommended}, {"source_host", "huggingface.co"},
                       {"license", license}, {"license_url", license.isEmpty() ? QString() : QStringLiteral("https://example.org/licenses")}};
}

// The question's line for the chosen version: what the service puts on the model (the chosen version's licence).
QJsonObject withLicense(QJsonObject model, const QJsonObject &chosen) {
    model["license"] = chosen.value("license");
    model["license_url"] = chosen.value("license_url");
    return model;
}

// An item by object name under `from`, through the visual tree (a Repeater's delegates are not its QObject children).
QQuickItem *itemNamed(QQuickItem *from, const QString &name) {
    if (from->objectName() == name)
        return from;
    for (QQuickItem *child : from->childItems())
        if (QQuickItem *found = itemNamed(child, name))
            return found;
    return nullptr;
}

} // namespace

class TestHostDownloadShots : public QObject {
    Q_OBJECT

    QTemporaryDir files;

    QObject *ask(App &app) const { return app.window->findChild<QObject *>("hostDownloadAsk"); }
    // Presses one of the question's buttons: its own onClicked answers.
    void press(App &app, const char *name) {
        QObject *button = app.window->findChild<QObject *>(name);
        QVERIFY(button && button->property("visible").toBool() && button->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(button, "tapped"));
    }
    void shot(App &app, const QString &name) {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            return;
        QDir().mkpath(out);
        QTest::qWait(350);
        QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/%2-%3.png").arg(out, name, qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark")))));
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void theQuestionShowsTheModelsAndItsAnswersReachTheRuns() {
        for (const char *variable : {"FUGUE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"}) {
            QDir().mkpath(files.filePath(variable));
            qputenv(variable, files.filePath(variable).toLocal8Bit());
        }
        App app(load(QByteArray("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}")), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 8});
        RunSetup setup;
        setup.runsRoot = files.filePath("runs");
        setup.queueDir = files.filePath("queue");
        setup.lockPath = files.filePath("engine.lock");
        setup.cacheRoot = files.filePath("results");
        setup.hashesPath = files.filePath("hashes.json");
        setup.thumbnailDir = files.filePath("thumbnails");
        setup.collectGarbage = false;
        setup.registerProviders = [](Registry &) { return Errors(); };
        RunService service(setup);
        CanvasRuns runs(&app.model, &app.workflows, &service, &app.registry);
        app.runs = &runs;
        RunBar bar(&runs, files.filePath("run-bar.json"), &app.chrome); // the toolbar reads it
        app.runBar = &bar;
        QVERIFY(app.open());
        app.window->resize(1000, 720);
        QTest::mouseMove(app.window, QPoint(990, 700));
        QTest::qWait(300);
        QObject *box = nullptr;
        QTRY_VERIFY((box = ask(app)));
        QVERIFY(!box->property("visible").toBool());

        // Each version has a licence: the full-precision one a plain one, fp8 not for commercial use, Q8_0 asking for credit.
        const QJsonArray licensed{version("full-precision", 7751105712, false, false, "Apache-2.0"),
                                  version("fp8", 3900000000, true, true, "FLUX Non-Commercial License, not for commercial use"),
                                  version("Q8_0", 4300000000, true, false, "CC-BY-4.0, credit the author")};
        // Two models to download, the first with versions to choose among, and one Fugue knows no source for: only Cancel.
        const QJsonArray versions{version("full-precision", 7751105712, false, false), version("fp8", 3900000000, true, true), version("Q8_0", 4300000000, true, false)};
        QJsonObject blocked{{"models", QJsonArray{model("flux-2-klein-4b.safetensors", 7751105712, "huggingface.co", true, versions),
                                                  model("Qwen3-4B-Q8_0.gguf", 4280000000, "huggingface.co", true),
                                                  model("my-vae.safetensors", 336213556, "", false)}},
                            {"hosts", QJsonArray{"gx10"}}, {"downloadable", false}};
        emit service.hostDownloadsNeeded("run-1", blocked, 1);
        QTRY_VERIFY(box->property("visible").toBool());
        QTRY_VERIFY(box->property("opened").toBool());
        QCOMPARE(box->property("canDownload").toBool(), false);
        QVERIFY(!app.window->findChild<QObject *>("hostDownloadYes")->property("visible").toBool()); // only Cancel
        shot(app, "host-download-blocked");

        // Cancel answers no for that run.
        press(app, "hostDownloadCancel");
        QTRY_VERIFY(!box->property("visible").toBool());

        // All sources known: Download and run is the default; the picker shows the versions.
        QJsonObject askable{{"models", QJsonArray{withLicense(model("flux-2-klein-4b.safetensors", 7751105712, "huggingface.co", true, licensed, 1), licensed.at(1).toObject()),
                                                  model("Qwen3-4B-Q8_0.gguf", 4280000000, "huggingface.co", true)}},
                            {"hosts", QJsonArray{"gx10"}}, {"downloadable", true}};
        emit service.hostDownloadsNeeded("run-2", askable, 1);
        QTRY_VERIFY(box->property("opened").toBool());
        QCOMPARE(box->property("canDownload").toBool(), true);
        QVERIFY(app.window->findChild<QObject *>("hostDownloadYes")->property("visible").toBool());
        QVERIFY(itemNamed(qvariant_cast<QQuickItem *>(box->property("contentItem")), "hostDownloadVersion")); // the first model has versions
        QVERIFY(itemNamed(qvariant_cast<QQuickItem *>(box->property("contentItem")), "hostDownloadLicense")->property("visible").toBool());
        shot(app, "host-download-ask");
        press(app, "hostDownloadCancel");
        QTRY_VERIFY(!box->property("visible").toBool());

        // The version asking for credit chosen, the first model's long licence line wrapping under the picker.
        QJsonObject credit{{"models", QJsonArray{withLicense(model("flux-2-klein-4b.safetensors", 7751105712, "huggingface.co", true, licensed, 2), licensed.at(2).toObject()),
                                                 model("Qwen3-4B-Q8_0.gguf", 4280000000, "huggingface.co", true)}},
                           {"hosts", QJsonArray{"gx10"}}, {"downloadable", true}};
        emit service.hostDownloadsNeeded("run-3", credit, 1);
        QTRY_VERIFY(box->property("opened").toBool());
        shot(app, "host-download-credit");
        press(app, "hostDownloadCancel");
        QTRY_VERIFY(!box->property("visible").toBool());
        emit service.hostDownloadsNeeded("run-2", askable, 1);
        QTRY_VERIFY(box->property("opened").toBool());

        // Yes: the dialog shows the progress and only Cancel.
        press(app, "hostDownloadYes");
        emit service.event("run-2", QJsonObject{{"event", "run.downloading"}, {"index", 0}, {"count", 2}, {"stage", "fetching"}, {"model", "flux-2-klein-4b.safetensors"},
                                                {"host", "gx10"}, {"received", 3100000000.0}, {"total", 7751105712.0}});
        QTRY_VERIFY(box->property("downloading").toBool());
        QVERIFY(!app.window->findChild<QObject *>("hostDownloadYes")->property("visible").toBool());
        shot(app, "host-download-progress");
        press(app, "hostDownloadCancel");
        QTRY_VERIFY(!box->property("visible").toBool());
        // #997: "Always use gx10's copy of this file" appears only on a question that offers a host's own file; unticked by default, reachable by
        // Tab, named for assistive tools, and a question that is cancelled leaves nothing ticked for the next.
        QJsonObject own = model("flux-2-klein-4b.safetensors", 7751105712, "huggingface.co", true);
        own["same_name"] = true;
        own["host_file"] = "diffusion_models/flux-2-klein-4b.safetensors";
        own["host_size"] = 7751106712.0;
        QJsonObject use{{"models", QJsonArray{own}}, {"hosts", QJsonArray{"gx10"}}, {"downloadable", true}, {"fetches", 0}, {"uploads", 0}};
        emit service.hostDownloadsNeeded("run-4", use, 1);
        QTRY_VERIFY(box->property("opened").toBool());
        QObject *always = app.window->findChild<QObject *>("hostDownloadAlways");
        QVERIFY(always);
        QVERIFY(always->property("visible").toBool());
        QVERIFY(!always->property("checked").toBool());
        QVERIFY(always->property("activeFocusOnTab").toBool());
        QCOMPARE(always->property("text").toString(), QStringLiteral("Always use gx10's copy of this file"));
        QVERIFY(QMetaObject::invokeMethod(always, "toggled", Q_ARG(bool, true)));
        QTRY_VERIFY(box->property("always").toBool());
        shot(app, "host-download-always");
        press(app, "hostDownloadCancel"); // a no keeps nothing, and the next question starts unticked
        QTRY_VERIFY(!box->property("visible").toBool());
        QVERIFY(!box->property("always").toBool());
        // Two questions waiting: the second replaces the first in one change and starts unticked.
        emit service.hostDownloadsNeeded("run-6", use, 1);
        QTRY_VERIFY(box->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(always, "toggled", Q_ARG(bool, true)));
        QTRY_VERIFY(box->property("always").toBool());
        emit service.hostDownloadsNeeded("run-7", use, 1); // queued behind run-6
        press(app, "hostDownloadCancel");                 // run-6 answered: run-7's question is shown
        QTRY_COMPARE(box->property("shownRun").toString(), QStringLiteral("run-7"));
        QVERIFY(!box->property("always").toBool());
        QVERIFY(!always->property("checked").toBool());
        press(app, "hostDownloadCancel");
        QTRY_VERIFY(!box->property("visible").toBool());
        emit service.hostDownloadsNeeded("run-5", askable, 1); // a download of files the host lacks: no such choice
        QTRY_VERIFY(box->property("opened").toBool());
        QVERIFY(!always->property("visible").toBool());
        press(app, "hostDownloadCancel");
        QTRY_VERIFY(!box->property("visible").toBool());
        qDeleteAll(app.engine.rootObjects()); // the window goes before the runs and the bar it shows, as in main()
    }
};

QTEST_MAIN(TestHostDownloadShots)
#include "test_host_download_shots.moc"
