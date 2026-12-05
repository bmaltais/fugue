#pragma once

// The app's window around a canvas model, as main() makes it, for tests that drive the real
// window (Main.qml, offscreen) with the mouse and keys.

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QWheelEvent>
#include <QtTest>

#include <functional>

#include "canvas/canvas_commands.h"
#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/document.h"
#include "engine/pack_loader.h"
#include "engine/registry.h"
#include "menu/menu_commands.h"
#include "media/media_library.h"
#include "node_type_reloads.h"
#include "panels/chrome_commands.h"
#include "panels/chrome_visibility.h"
#include "panels/side_panels.h"
#include "search/node_library.h"
#include "workflow/recent_files.h"
#include "nodes/builtin.h"
#include "qml_app.h"
#include "search/node_search.h"
#include "settings/settings_model.h"
#include "theme.h"
#include "translator.h"
#include "workflow/workflows.h"
#include "../cpu_time.h"
#include "../window_grab.h"

namespace canvas_test {

inline QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

inline fugue::Document load(const QByteArray &json) {
    const fugue::Result<fugue::Document> loaded = fugue::Document::load(json);
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// An Omarchy theme for the window: a shipped theme's palette by name (empty: Theme's
// fallbacks, the dark ones: App tells the Theme the system is dark, so the pixels the tests measure do not depend on what the
// host's platform says; the light fallback has its own tests in fugue_tests.cpp) and Hyprland's rounding (negative: none, as without Hyprland). The canvas draws
// with that rounding too, written as the old corner_radius setting, which migrates to the Corners slider (none: the default).
struct Look {
    QString theme;
    int radius = -1;
    // The node card's face (settings.json's node_style). The window tests measure the Flat face (docs/canvas-look.md 4 to 9: row
    // heights, port places, pixels), so it is Flat unless a test asks for the Compact one (test_canvas_node_style).
    QString nodeStyle = QStringLiteral("flat");
    int textSize = 0; // the desktop's base text size (0: the default, 12)
};

// Writes the theme's folder into `dir`; the fake hyprctl that reports the rounding, or empty.
inline QString prepareLook(const QTemporaryDir &dir, const Look &look) {
    if (!look.theme.isEmpty()) {
        const QString from = QStringLiteral("/usr/share/omarchy/themes/") + look.theme;
        QDir(dir.path()).mkpath("theme");
        QFile::copy(from + "/colors.toml", dir.filePath("theme/colors.toml"));
        if (QFile::exists(from + "/light.mode"))
            QFile::copy(from + "/light.mode", dir.filePath("theme/light.mode"));
    }
    if (look.textSize > 0) {
        QFile size(dir.filePath("shell.toml"));
        if (size.open(QIODevice::WriteOnly))
            size.write("[font]\nbase-size = " + QByteArray::number(look.textSize) + "\n");
    }
    // Under FUGUE_HOME (a project's own settings) the file is the project's, not this one.
    if (!qEnvironmentVariableIsSet("FUGUE_HOME")) {
        QDir(dir.path()).mkpath("config/fugue");
        QFile settings(dir.filePath("config/fugue/settings.json"));
        if (settings.open(QIODevice::WriteOnly))
            settings.write((look.radius < 0 ? QStringLiteral("{\"node_style\": \"%1\"}\n").arg(look.nodeStyle)
                                            : QStringLiteral("{\"corner_radius\": %1, \"node_style\": \"%2\"}\n").arg(look.radius).arg(look.nodeStyle))
                               .toUtf8());
        settings.close();
    }
    if (look.radius < 0)
        return {};
    QFile script(dir.filePath("hyprctl"));
    if (!script.open(QIODevice::WriteOnly))
        return {};
    script.write(QStringLiteral("#!/bin/sh\necho '{\"int\": %1}'\n").arg(look.radius).toUtf8());
    script.close();
    script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return script.fileName();
}

struct App {
    // Declared first, so destroyed last: once the engine and everything it made are gone, the events they left behind (deferred deletes,
    // timers) are run before the next test builds its own engine. Back to back, the QML of a new window was seen to be made while the
    // last one's leftovers ran, and a Question or the theme read from it came back empty, under load (docs: tests/canvas/canvas_app.h).
    // Only a window makes the QML that those leftovers can disturb: an App that never opened one (a test of the actions' runner, test_canvas_actions)
    // skips the 40 ms.
    bool windowOpened = false;
    struct SettleAfterTeardown {
        const bool &windowOpened;
        ~SettleAfterTeardown() {
            if (!windowOpened)
                return;
            for (int i = 0; i < 4; ++i) {
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                QTest::qWait(10);
            }
        }
    } settleAfterTeardown{windowOpened}; // first member but one: destroyed last but one (a bool needs no teardown)
    QTemporaryDir dir;
    QString hyprctl;
    Translator translator{dir.path() + "/language"};
    Theme theme;
    fugue::Registry registry;
    CanvasModel model{&registry};
    fugue::CommandRegistry commands;
    fugue::Workflows workflows{&model, &registry, &commands, {dir.path() + "/recovery", dir.path() + "/trust.json"}};
    // settings.json and providers.json in the test's own folder, never the owner's.
    // In a project root (FUGUE_HOME set, test_projects_window) the files are the project's own.
    fugue::SettingsModel settings{qEnvironmentVariableIsSet("FUGUE_HOME") ? QString() : dir.path() + "/config/fugue/settings.json",
                                  qEnvironmentVariableIsSet("FUGUE_HOME") ? QString() : dir.path() + "/config/fugue/providers.json"};
    // A test's own runs (test_canvas_run), set before open(); the window runs without them.
    fugue::CanvasRuns *runs = nullptr;
    fugue::RunBar *runBar = nullptr;     // the run toolbar's (test_canvas_run), likewise
    fugue::RunQueue *runQueue = nullptr;
    fugue::ImageActions *imageActions = nullptr; // likewise (test_canvas_image_actions)
    fugue::ProjectModel *projects = nullptr;     // the projects dialog's and the chip's (test_projects_window), likewise
    fugue::CanvasActions *canvasActions = nullptr; // the Canvas view's task bar (test_canvas_actions_window), likewise
    fugue::CanvasBatch *canvasBatch = nullptr;     // Canvas > Automate > Batch… (test_canvas_batch_window), likewise
    fugue::AppView *appView = nullptr;             // the App view's store (test_app_window), likewise
    fugue::AppLauncher *appLauncher = nullptr;     // Add to launcher and Open in Fugue (test_app_window), likewise
    QUrl windowUrl{"qrc:/Main.qml"};               // an app's own window (qrc:/apps/AppWindow.qml, test_app_window) has no canvas
    fugue::AppShelf *appShelf = nullptr;           // the apps shelf's store (test_app_shelf_window), likewise
    fugue::RunOnModel *runOn = nullptr;            // where the workflow and its nodes run (test_run_on_window), likewise
    // The side panels (#56), with their state in the test's own folder.
    fugue::ChromeVisibility chrome{dir.path() + "/chrome.json"};
    fugue::SidePanels sidePanels{dir.path() + "/side-panels.json", &chrome};
    fugue::NodeLibrary nodeLibrary{&registry};
    fugue::ModelBrowser modelBrowser{&registry, &model}; // the model library panel (#444)
    fugue::RecentFiles recentFiles{dir.path() + "/recent-files.json"};
    // The media browser's results (#133): the run folders and thumbnails are the test's own.
    fugue::MediaLibrary mediaLibrary{dir.path() + "/runs", dir.path() + "/thumbs", dir.path() + "/media.json"};
    // The color picker's recent colors (#52), in the test's own folder, and layout coloring.
    fugue::ColorHistory colorHistory{dir.path() + "/recent-colors.json"};
    fugue::LayoutColors layoutColors{model};
    // The window's areas (#217), their layout kept in the test's own folder.
    fugue::Workspace workspace{dir.path() + "/workspaces.json"};
    fugue::WindowView windowView; // what the body is now; a test's rig gives it the App view and the shelf
    fugue::PhotoCraftPanel *photoCraft = nullptr; // the PhotoCraft panel's model (test_photocraft_window), set before open()
    fugue::ActiveCanvas activeCanvas; // the canvas last used in a Canvas view (#246)
    // Before the engine, so it outlives it: the engine's teardown can still warn, into this list (declared after it, the list was
    // destroyed first and the warning wrote into freed memory, a heap corruption that surfaced as an abort or a 300 s hang).
    QStringList warnings;
    QQmlApplicationEngine engine;
    QList<QUrl> openedUrls; // what help.docs and help.report-issue opened
    QQuickWindow *window = nullptr;
    QQuickItem *canvas = nullptr;
    QQuickItem *world = nullptr;
    // Fills the registry again as main()'s does (#70): the built-ins, the test's types and the
    // packs of the test's own XDG data folder, which it watches. Wired to the window in open().
    std::unique_ptr<fugue::RegistryReloader> reloader;

    // `addTypes` adds node types of the test's own before the document opens, and again at each
    // reload; `look` is the theme and corner radius to draw with.
    explicit App(const fugue::Document &document, const std::function<void(fugue::Registry &)> &addTypes = {},
                 const Look &look = {})
        : hyprctl(prepareLook(dir, look)), theme(dir.path(), nullptr, hyprctl) {
        theme.setSystemScheme(Qt::ColorScheme::Dark);
        const auto fill = [addTypes](fugue::Registry &into) {
            fugue::nodes::addBuiltinNodeTypes(into);
            if (addTypes)
                addTypes(into);
            fugue::loadInstalledPacks(into); // the test's own (XDG) packs folder, mostly empty
        };
        fill(registry);
        reloader = std::make_unique<fugue::RegistryReloader>(&registry, fill);
        fugue::registerDefaultCommands(commands);
        fugue::registerMenuCommands(commands);
        fugue::registerFileCommands(commands, workflows);
        model.search()->registerCommands(commands);
        registerCanvasCommands(commands, model);
        fugue::bindMenuCommands(commands, model, [this](const QUrl &url) { openedUrls << url; });
        nodeLibrary.refresh(); // the registry is filled now
        sidePanels.registerCommands(commands);
        fugue::registerChromeCommands(commands, chrome);
        workspace.registerCommands(commands);
        recentFiles.follow(&workflows);
        settings.attach(&translator, &model, &registry, &theme); // as main.cpp does
        settings.cache()->setOpenKeys([this] { return workflows.openFrozenKeys(); });
        settings.registerCommands(commands, [this](const QUrl &url) { openedUrls << url; });
        // Opened as a file is: one tab, nothing unsaved.
        workflows.openText(QString::fromUtf8(document.save()));
        QObject::connect(&engine, &QQmlEngine::warnings, [this](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
    }

    ~App() { QCoreApplication::removeTranslator(&translator); }

    // Destroys the window before the stores a test made after the App (and gave it by pointer) go: with a store gone first, the live
    // bindings of the window read it as null while the window is torn down, and warn on every one.
    void closeWindow() {
        const auto roots = engine.rootObjects();
        for (QObject *root : roots)
            delete root;
        window = nullptr;
        canvas = nullptr;
        world = nullptr;
    }

    bool open() {
        // As main() does: the English catalog gives counted strings their plural forms.
        QCoreApplication::installTranslator(&translator);
        const fugue::AppObjects objects{&translator, &theme, &commands, &model, &workflows, &settings, runs, imageActions, &colorHistory, &layoutColors, runBar, runQueue, &sidePanels, &nodeLibrary, &recentFiles, &chrome, &mediaLibrary, projects, &workspace, canvasActions, &activeCanvas, canvasBatch, appView, appLauncher, appShelf, runOn, &modelBrowser, &windowView, photoCraft};
        fugue::followNodeTypeReloads(*reloader, objects);
        fugue::exposeToQml(engine, objects);
        // The window tests measure the layout of the canvas and the areas, not the gaps of the Calm look (docs/canvas-look.md 20.21): they run
        // with no gap between cards; test_panels_kit_window applies the Calm preset to check the gaps.
        theme.look()->setPreset({{"areaGap", 0.0}});
        windowOpened = true;
        engine.load(windowUrl);
        if (engine.rootObjects().isEmpty())
            return false;
        window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        if (!window || !QTest::qWaitForWindowExposed(window))
            return false;
        window->requestActivate();
        if (!QTest::qWaitForWindowActive(window))
            return false;
        canvas = item(window->contentItem(), "canvas");
        world = item(window->contentItem(), "world");
        if (qEnvironmentVariable("FUGUE_SHOT_RTL") == "1") // the pictures of every window test, right to left (the translator sets the language's direction)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        return (canvas && world) || windowUrl != QUrl("qrc:/Main.qml");
    }

    // Settings opens as a sheet over the canvas (#942). This asks for it at `page` and moves it to its own window, as the sheet's
    // "Open in its own window" does (a window already shown is the one that answers).
    void openSettingsWindow(const QString &page = {}) const {
        QMetaObject::invokeMethod(window, "openSettings", Q_ARG(QString, page));
        if (!settingsWindow() || !settingsWindow()->isVisible())
            QMetaObject::invokeMethod(window, "popOutSettings");
    }

    // The Settings window (#748): a window of its own that Main.qml makes the first time the sheet is popped out; null before that.
    QQuickWindow *settingsWindow() const {
        for (QWindow *candidate : QGuiApplication::allWindows())
            if (candidate->objectName() == QLatin1String("settingsWindow"))
                return qobject_cast<QQuickWindow *>(candidate);
        return nullptr;
    }

    qreal zoom() const { return world->scale(); }
    // A point of the canvas (its own coordinates) in window coordinates: the menu bar is above it.
    QPoint at(qreal x, qreal y) const { return canvas->mapToScene(QPointF(x, y)).toPoint(); }
    QPointF pan() const { return world->position(); }
    // A world point in window coordinates.
    QPoint screen(qreal x, qreal y) const {
        return canvas->mapToScene(QPointF(world->x() + x * zoom(), world->y() + y * zoom())).toPoint();
    }

    void drag(Qt::MouseButton button, QPoint from, QPoint to, Qt::KeyboardModifiers modifiers = {}) {
        QTest::mousePress(window, button, modifiers, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(window, from + (to - from) * i / 8);
        QTest::mouseRelease(window, button, modifiers, to);
    }

    void key(int key, Qt::KeyboardModifiers modifiers = {}) {
        QTest::keyClick(window, Qt::Key(key), modifiers);
    }
};

} // namespace canvas_test
