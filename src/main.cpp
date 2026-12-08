// fugue — one line on what it does.

#include "fugue_version.h"
#include <cstring>
#include <memory>
#include <QCommandLineParser>
#include <QCommandLineOption>
#include <QGuiApplication>

#include "engine/ssh_session.h"
#include <QIcon>
#include <QKeySequence>
#include <QPointer>
#include <QLoggingCategory>
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QNetworkAccessManager>
#include <QTimer>
#include <QUrl>

#include "apps/app_launcher.h"
#include "apps/app_ref.h"
#include "apps/app_window.h"
#include "canvas/canvas_batch.h"
#include "canvas/canvas_commands.h"
#include "canvas/canvas_model.h"
#include "canvas/widget_edit.h"
#include "canvas/layout_check.h"
#include "search/node_search.h"
#include "commands/command_registry.h"
#include "cli/args.h"
#include "cli/cli.h"
#include "menu/color_history.h"
#include "menu/image_actions.h"
#include "menu/layout_colors.h"
#include "menu/menu_commands.h"
#include "engine/pack_loader.h"
#include "engine/paths.h"
#include "engine/remote_request.h"
#include "engine/registry.h"
#include "engine/template_feed.h"
#include "engine/template_feed_driver.h"
#include "engine/trust_store.h"
#include "node_type_reloads.h"
#include "photocraft/photocraft_panel.h"
#include "engine/fugue_home.h"
#include "engine/project.h"
#include "engine/node_kernel.h"
#include "nodes/builtin.h"
#include "qml_app.h"
#include "run/canvas_runs.h"
#include "panels/chrome_commands.h"
#include "panels/chrome_visibility.h"
#include "panels/side_panels.h"
#include "run/run_bar.h"
#include "search/node_library.h"
#include "workflow/recent_files.h"
#include "run/run_queue.h"
#include "run/run_service.h"
#include "engine/settings.h"
#include "settings/settings_model.h"
#include "open_outside.h"
#include "theme.h"
#include "canvas/active_canvas.h"
#include "workflow/workflows.h"
#include "tour_probe.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    // FUGUE_HOME or `--home <dir>`: one root for everything Fugue writes (spec 1.4.1). Before Qt and
    // every other call, so each QStandardPaths lookup and each child process sees the redirected folders.
    if (QString homeError; !fugue::applyFugueHome(argc, argv, &homeError)) {
        std::fprintf(stderr, "fugue: %s\n", qPrintable(homeError));
        return 2;
    }
    // `fugue layout check <file>` needs the window's fonts, so it is a GUI application on Qt's offscreen platform (layout_check.h).
    if (fugue::wantsLayoutCheck(argc, argv))
        return fugue::runLayoutCheck(argc, argv);
    // `fugue <command>` is the command line (spec 13): no QGuiApplication, no
    // display, no QML. It must be decided before any application object exists.
    if (fugue::cli::wantsCli(argc, argv))
        return fugue::cli::run(argc, argv,
                               {[](fugue::Registry &registry) {
                                    fugue::nodes::addBuiltinNodeTypes(registry);
                                    fugue::loadInstalledPacks(registry);
                                },
                                fugue::nodes::addBuiltinKernels});

    // The window only: with nothing selected it opens the project it last ran in (never the command line, so
    // scripts get the same session every time), and remembers where it is running.
    if (QString lastError; !fugue::applyLastUsedProject(&lastError))
        std::fprintf(stderr, "fugue: %s\n", qPrintable(lastError));
    // `fugue --app <ref>` is one app in a window of its own (#398); `--edit <ref>` is that app's workflow in the full window.
    const std::optional<QString> appArgument = fugue::appRefFromArgs(argc, argv);
    const std::optional<QString> editArgument = fugue::appRefFromArgs(argc, argv, "--edit");
    // `fugue photocraft` is the PhotoCraft panel alone, in a window of its own (#847, docs/photocraft-panel.md): the full window's objects but not
    // its start (no tabs, no recovery, no questions), as an app's own window is. The words before it (--home) are taken off already.
    const bool photocraftOnly = argc > 1 && std::strcmp(argv[1], "photocraft") == 0;
    const bool alone = appArgument.has_value() || photocraftOnly; // a window that is not the full one: nothing of its own to recover or restore
    if (!alone) {
        fugue::recordLastUsedProject(); // an app's window, or the panel, is not where the person last worked
        fugue::LauncherEntries::tidy(); // the menu loses entries of gone projects; old ones name the Default
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName("fugue");
    fugue::remote::installClearTextRuleForApplication(); // an http:// request never goes through a proxy (spec 8.7)
    fugue::openOutsideInProjects(); // a page, file or folder opens in the person's own program, in the ordinary session's environment
    fugue::sshResolveInBackground(true); // the window never waits on `ssh -G` (an ssh host's consent question): it asks on a pool thread
    app.setApplicationVersion(QStringLiteral(FUGUE_VERSION));
    // Qt Multimedia's FFmpeg backend prints ffmpeg's whole stream dump to stderr for every file a
    // player opens (the player on a video or song node, #116), which drowns the real messages.
    // Started from a terminal or a launcher that already holds an application ID, Qt's try to
    // register the app with the desktop portal fails with "Connection already associated with an
    // application ID" on every start; nothing is lost (file dialogs and the rest work), so that
    // category stays quiet too. QT_LOGGING_RULES still beats this.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.multimedia.ffmpeg.mediadataholder.info=false\n"
                                                    "qt.qpa.services.warning=false"));

    // Matches the window to fugue.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The window's icon is chosen by the Omarchy theme
    // (set below, once the theme is read); the light and dark names hold the same art for now.
    app.setDesktopFileName("fugue");

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    const auto setIcon = [&theme, &app] {
        const bool light = theme.light();
        app.setWindowIcon(QIcon::fromTheme(light ? "fugue" : "fugue-dark",
                                           QIcon(light ? ":/fugue-light.png" : ":/fugue-dark.png")));
    };
    setIcon();
    QObject::connect(&theme, &Theme::changed, &app, setIcon);
    // The command registry: the default keymap, then the user's changes to it (spec 12.5).
    fugue::CommandRegistry commands;
    fugue::registerDefaultCommands(commands);
    fugue::registerMenuCommands(commands);
    commands.loadKeymap(fugue::effectiveKeymapPath());

    // The canvas reads node types from the same registry the CLI fills (the built-ins, then the
    // packs) and starts on an empty workflow. The run thread fills its own the same way.
    const auto addNodeTypes = [](fugue::Registry &registry) {
        fugue::nodes::addBuiltinNodeTypes(registry);
        fugue::loadInstalledPacks(registry);
    };
    fugue::Registry registry;
    addNodeTypes(registry);
    CanvasModel canvasModel(&registry);
    // The open workflows: tabs, open, save, recovery, import (spec 11). It starts with one
    // empty workflow and has the previous session's recovery copies ready to offer.
    // An app's window keeps nothing of its own to recover or restore: its tab is the app, which a start brings back. Its
    // recovery copies and tab list go into a scratch folder, so they never mix with the full window's.
    QTemporaryDir appScratch;
    fugue::WorkflowLocations locations;
    if (alone) {
        locations.recoveryDir = appScratch.filePath("recovery");
        locations.sessionPath = appScratch.filePath("tabs.json");
    }
    fugue::Workflows workflows(&canvasModel, &registry, &commands, locations);
    fugue::registerFileCommands(commands, workflows);
    canvasModel.search()->registerCommands(commands);
    canvasModel.search()->setRecentFile(fugue::stateDir() + "/recent-nodes.json"); // the node types added lately (#943)
    // The canvas's edit, node and view commands; each edit is one step on its undo stack.
    registerCanvasCommands(commands, canvasModel);
    // The menus' commands that need the canvas, and when each can run (#50).
    fugue::bindMenuCommands(commands, canvasModel);
    // settings.json and providers.json (#51): the language, what new nodes start with and the
    // corner radius apply live from here; app.settings opens the panel.
    fugue::SettingsModel appSettings;
    appSettings.attach(&translator, &canvasModel, &registry, &theme);
    appSettings.registerCommands(commands, [](const QUrl &url) { fugue::openOutside(url); });
    // The first-run model folder setup (#619): a yes changes what the templates and the banner find on disk.
    QObject::connect(appSettings.modelSetup(), &fugue::ModelSetup::applied, &workflows, &fugue::Workflows::modelFoldersChanged);
    // The Settings Folders page, the folder kinds and "Use my file" (the first-run setup says applied too).
    QObject::connect(&appSettings, &fugue::SettingsModel::changed, &workflows, &fugue::Workflows::settingsChanged);
    QObject::connect(appSettings.modelSetup(), &fugue::ModelSetup::applied, workflows.readiness(), &fugue::ReadinessSheet::refresh);
    // The cache is kept within its limits at start and while idle, never during a run (10.6, #141).
    appSettings.cache()->startAutomatic();
    appSettings.cache()->setOpenKeys([&workflows] { return workflows.openFrozenKeys(); });
    // The window runs its own runs (spec 9.8) on a thread of their own, queued with the CLI's.
    fugue::ActiveCanvas activeCanvas; // the canvas last used in a Canvas view: a Region with no canvas reads it (#246)
    fugue::RunSetup runSetup;
    runSetup.activeCanvas = [&activeCanvas] { return activeCanvas.shown(); };
    workflows.setActiveCanvas(runSetup.activeCanvas);
    runSetup.addNodeTypes = addNodeTypes;
    runSetup.addKernels = fugue::nodes::addBuiltinKernels;
    fugue::RunService runService(runSetup);
    fugue::CanvasRuns runs(&canvasModel, &workflows, &runService, &registry);
    runs.registerCommands(commands);
    // The run toolbar's state and the Queue area's list (#60): the same queue the CLI's runs are in.
    // Which bars and panels are shown (#129): each registers with this, and the Bars and panels menu, focus
    // mode and the file that remembers it are its.
    fugue::ChromeVisibility chrome(fugue::stateDir() + "/chrome.json");
    fugue::RunBar runBar(&runs, fugue::stateDir() + "/run-bar.json", &chrome);
    fugue::RunQueue runQueue({}, &runService);
    // A managed host is updated on its own (update_hosts) only while no run is going or waiting (spec 8.7): from here, once the queue
    // has been read, and again whenever it changes.
    appSettings.hostUpdates()->setBusy([&runQueue] { return runQueue.count() > 0; });
    QObject::connect(&runQueue, &fugue::RunQueue::changed, appSettings.hostUpdates(), &fugue::HostUpdates::refresh);
    // The same for a RunPod pod's helper (spec 8.12): updated when this Fugue's queue is empty.
    appSettings.runpod()->setBusy([&runQueue] { return runQueue.count() > 0; });
    QObject::connect(&runQueue, &fugue::RunQueue::changed, appSettings.runpod(), [&appSettings, &runQueue] { appSettings.runpod()->setBusy([&runQueue] { return runQueue.count() > 0; }); });
    QObject::connect(appSettings.hostUpdates(), &fugue::HostUpdates::automaticNotice, &workflows, &fugue::Workflows::notify);
    QObject::connect(&runQueue, &QObject::destroyed, appSettings.hostUpdates(), [&appSettings] { appSettings.hostUpdates()->setBusy({}); appSettings.runpod()->setBusy({}); });
    // Where the workflow and its nodes run (#405): the run bar's choice, the node cards' badges and menus.
    fugue::RunOnModel runOn(&canvasModel);
    QObject::connect(&runOn, &fugue::RunOnModel::message, &workflows, &fugue::Workflows::notify);
    QObject::connect(&runOn, &fugue::RunOnModel::workflowChanged, workflows.readiness(), &fugue::ReadinessSheet::refresh);
    // A node's model picker opens on the place the node runs (#848).
    canvasModel.widgets()->setRunTarget([runOnAlive = QPointer<fugue::RunOnModel>(&runOn)](const QStringList &nodes) {
        return runOnAlive ? runOnAlive->runsOn(nodes) : QString();
    });
    // Get ready counts a node's files where Automatic sends it, the same answer (#848). That answer needs the providers' own: asking reads
    // them (at most every 30 s), and the sheet is planned again when they come.
    workflows.readiness()->setAutomaticOn([runOnAlive = QPointer<fugue::RunOnModel>(&runOn)](const QStringList &needs) {
        if (!runOnAlive)
            return QString();
        QTimer::singleShot(0, runOnAlive, [runOnAlive] { runOnAlive->refresh(false); }); // not from inside the plan
        return runOnAlive->automaticTarget(needs);
    });
    QObject::connect(&runOn, &fugue::RunOnModel::summaryChanged, workflows.readiness(), &fugue::ReadinessSheet::refresh);
    QObject::connect(&runOn, &fugue::RunOnModel::targetsChanged, &workflows, &fugue::Workflows::runTargetsChanged); // the banner: not every edit
    // This computer's "Run AI nodes on" (#941): a change in Settings, or a provider added or removed, shows at once.
    QObject::connect(&appSettings, &fugue::SettingsModel::changed, &runOn, &fugue::RunOnModel::syncDefault);
    QObject::connect(&appSettings, &fugue::SettingsModel::providersChanged, &runOn, &fugue::RunOnModel::syncDefault);
    QObject::connect(&runOn, &fugue::RunOnModel::defaultChanged, &runs, &fugue::CanvasRuns::recheck);
    QObject::connect(&runOn, &fugue::RunOnModel::defaultChanged, &workflows, &fugue::Workflows::usesChanged); // the Needs panel follows it
    // The Canvas view's task bar (#231): the bundled actions, queued through the same runs.
    fugue::CanvasActions canvasActions(&runService, &registry, &workflows);
    // Canvas > Automate > Batch… (#250): an action over a folder of pictures, through the same runs.
    fugue::CanvasBatch canvasBatch(&runService, &canvasActions);
    // The App view (#385): a workflow with an app block as one simple screen, its runs queued with the rest.
    fugue::AppView appView([&runService](const fugue::RunRequest &request) { return runService.start(request); },
                           [&runService](const QString &run) { runService.cancel(run); }, &registry);
    // What a node asks a provider for, so the Needs panel can name a node the paired helper cannot take (#491).
    const auto capabilityKernels = std::make_shared<fugue::Kernels>();
    fugue::nodes::addBuiltinKernels(*capabilityKernels);
    fugue::WindowView windowView; // what the body is now: the one answer for the keys, the panels, the drops and the bar
    fugue::bindAppView(windowView, appView, workflows, canvasModel, runService, commands, runs,
                       [capabilityKernels](const fugue::NodeType &type, const fugue::Values &inputs) {
                           return fugue::kernelRequirement(*capabilityKernels, type, inputs);
                       });
    // Add to launcher and Open in Fugue, in both windows' App view (#398).
    fugue::AppLauncher appLauncher(&appView, &workflows, {}, &registry);
    QObject::connect(&appLauncher, &fugue::AppLauncher::notice, &workflows, &fugue::Workflows::notify);
    if (alone) // closing an app's window, or the panel, never asks about unsaved work: it has none of its own
        commands.setHandler(QStringLiteral("app.quit"), [] { QCoreApplication::quit(); });
    // The apps shelf (#388): the catalog's apps for a window with nothing open, and File > Apps…. It reads nothing until the
    // window shows it, so a window started on a file or on the last session's tabs pays nothing for it.
    fugue::AppShelf appShelf([&workflows] { return workflows.cachedTemplates(); }, // read in the background, never on a click
                             [&workflows](const QString &id) { return workflows.openTemplateById(id); });
    appShelf.setOpenThen([&workflows](const QString &id, std::function<void(bool)> opened) { return workflows.openTemplateByIdThen(id, std::move(opened)); });
    appShelf.setBookmarksFile(fugue::stateDir() + "/app-bookmarks.json"); // pinned apps, per user (#470)
    appShelf.setActions([&workflows](const QString &id, const QString &title) { return workflows.duplicateTemplate(id, title); },
                        [&workflows](const QString &id, const QString &title) { return workflows.renameTemplate(id, title); });
    QObject::connect(&workflows, &fugue::Workflows::tabsChanged, &appShelf,
                     [&appShelf, &workflows] { appShelf.setLanding(workflows.currentIsPristine()); });
    // Open, Copy and Save Image on a node's menu (#57); failures go to the window banner.
    fugue::ImageActions imageActions(commands, canvasModel, runs);
    QObject::connect(&imageActions, &fugue::ImageActions::message, &workflows, &fugue::Workflows::notify);

    // The color picker's recent colors (#52), kept in the state folder, and node and Frame coloring with it.
    fugue::ColorHistory colorHistory(fugue::TrustStore::defaultPath().section('/', 0, -2) + "/recent-colors.json");
    fugue::LayoutColors layoutColors(canvasModel);

    // The side panels (#56): which is open and how wide, the node library's rows, the files lately open.
    fugue::SidePanels sidePanels(fugue::stateDir() + "/side-panels.json", &chrome);
    sidePanels.registerCommands(commands);
    fugue::registerChromeCommands(commands, chrome);
    // After the chrome commands: it sets App inputs' rule, which the chrome rows would otherwise set again.
    fugue::bindLeftBar(windowView, &sidePanels, appShelf, appView, workflows, &appLauncher, commands, appArgument.has_value());
    fugue::NodeLibrary nodeLibrary(&registry);
    fugue::ModelBrowser modelBrowser(&registry, &canvasModel); // the model library panel (#444)
    modelBrowser.follow(&workflows);
    fugue::RecentFiles recentFiles(fugue::stateDir() + "/recent-files.json");
    recentFiles.follow(&workflows);
    fugue::MediaLibrary mediaLibrary;

    // Projects (spec 1.4.2): the dialog's model; the window title and the chip follow it, and a switch starts
    // another process and closes this window through the quit command (which asks about unsaved work).
    fugue::ProjectModel projects;
    projects.setWindow([&commands] { return commands.unsavedWork(); }, [&commands] { commands.requestQuit(); });
    projects.registerCommands(commands);
    projects.bindTitle(workflows);

    // The window's areas (#217, spec 12.16): the layout kept in the root's state folder, read before the window is
    // made so it opens as it was left; a layout that cannot be read is said on the notice line.
    fugue::Workspace workspace(fugue::stateDir() + "/workspaces.json");
    QObject::connect(&workspace, &fugue::Workspace::message, &workflows, &fugue::Workflows::notify);
    // An app's own window (`--app`) has no areas: it neither reads the shared layout nor gets the area commands and panel.queue, so it
    // cannot change or write workspaces.json.
    if (!alone) {
        workspace.registerCommands(commands);
        workspace.restore();
    }
    // The PhotoCraft panel (#847): the models of its chosen action are the Canvas task bar's own question, asked of the same store and downloaded the same way. They are
    // read when the panel is first shown (the models of every action are looked for on disk then, never at the start of the full window).
    fugue::PhotoCraftPanel photoCraft;
    photoCraft.setSettingCommand([] { return fugue::currentSettings().photocraftCompanion; });
    photoCraft.setChoicePath(fugue::stateDir() + QStringLiteral("/photocraft.json"));
    // The Model of an action (Fill, Expand, Create) is read the same way: the files of its family on this computer and the catalog's, and the models of
    // the action as the command line will run it with the one chosen.
    photoCraft.setReadiness([&canvasActions](const QString &action, const QString &model) { return fugue::readinessOfAction(canvasActions, action, model); },
                            [&canvasActions](const QString &action, const QString &model) { canvasActions.downloadWithModel(action, model); });
    photoCraft.setModelChoices([&canvasActions](const QString &action) { return canvasActions.modelChoices(action); });
    photoCraft.setOwnWorkflows([&canvasActions] { return canvasActions.entries(); }, &registry); // "Your workflows": the person's own templates
    // Up and Down in its prompt walk the task bar's own prompt history, and what it runs is remembered there (one store, canvas-prompts.json).
    photoCraft.setHistory([&canvasActions](const QString &action) { return canvasActions.history(action); },
                          [&canvasActions](const QString &action, const QString &prompt) { canvasActions.remember(action, prompt); });
    photoCraft.setPlacesProgram(QCoreApplication::applicationFilePath()); // where its action can run (Run on) is `fugue canvas places`
    const auto readModels = [&photoCraft] {
        if (photoCraft.active())
            photoCraft.readinessChanged();
    };
    QObject::connect(&canvasActions, &fugue::CanvasActions::actionsChanged, &photoCraft, readModels);
    QObject::connect(&canvasActions, &fugue::CanvasActions::downloadsChanged, &photoCraft, readModels);


    const fugue::AppObjects objects{&translator, &theme,   &commands, &canvasModel,  &workflows,
                                    &appSettings, &runs, &imageActions, &colorHistory, &layoutColors,
                                    &runBar,      &runQueue,    &sidePanels,   &nodeLibrary,  &recentFiles,  &chrome,
                                    &mediaLibrary, &projects, &workspace, &canvasActions, &activeCanvas, &canvasBatch, &appView, &appLauncher, &appShelf, &runOn, &modelBrowser, &windowView, &photoCraft};
    // The registry is filled again when the packs or the trust change, so what is installed is
    // usable with no restart (#70). Made after what it refreshes, so it goes first.
    fugue::RegistryReloader reloader(&registry, addNodeTypes);
    reloader.setTrustFile(fugue::TrustStore::defaultPath());
    fugue::followNodeTypeReloads(reloader, objects);

    // The app a window is for, found before the window is made: its name is the window's identity in the launcher.
    std::optional<fugue::AppRef> appRef;
    if (const std::optional<QString> &named = appArgument ? appArgument : editArgument) {
        QString why;
        appRef = fugue::resolveApp(*named, fugue::TemplateLibrary::standardRoots(), &registry, &why);
        if (!appRef) {
            std::fprintf(stderr, "fugue: %s\n", qPrintable(why.isEmpty() ? QStringLiteral("name an app to open.") : why));
            if (appArgument)
                return 2; // a launcher entry whose app is gone: nothing to show but this
        }
    }
    if (appArgument)
        app.setDesktopFileName(fugue::LauncherEntries::desktopName(appRef->ref, fugue::fugueHome())); // ties the window to its launcher entry

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    fugue::exposeToQml(engine, objects);
    engine.load(QUrl(appArgument ? "qrc:/apps/AppWindow.qml" : photocraftOnly ? "qrc:/photocraft/PhotoCraftWindow.qml" : "qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;
    // Off unless FUGUE_TOUR_PROBE names a folder: lets a README tour ask where an item is by objectName (tour_probe.h).
    fugue::startTourProbe(qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()), &app);

    // `fugue path.fugue` opens that file (an image with a workflow in it works too). Qt has
    // already taken its own options (-platform, ...) off the arguments.
    QCommandLineParser parser;
    parser.addPositionalArgument("file", "A workflow to open.", "[file...]");
    parser.addOption({"app", "Open an app (a template id, a workflow, a template folder or a package) in a window of its own.", "app"});
    parser.addOption({"edit", "Open an app's workflow in the full window.", "app"});
    parser.parse(app.arguments());
    // A file named opens just that file and leaves the kept session alone; with none, the tabs the
    // last session had open come back (settings.json's restore_tabs, live), and are kept from here on.
    if (!alone) {
        workflows.setSessionEnabled(appSettings.restoreTabs());
        QObject::connect(&appSettings, &fugue::SettingsModel::changed, &workflows,
                         [&workflows, &appSettings] { workflows.setSessionEnabled(appSettings.restoreTabs()); });
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &workflows, &fugue::Workflows::flushSession);
        // A quit, not a crash: the recovery copies are not offered on the next start (spec 11.3).
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &workflows, &fugue::Workflows::dropRecoveryCopies);
    }
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &workspace, &fugue::Workspace::flush);
    // New templates without a release (#699): the driver checks once after the window shows, every 6 hours, and when the switch is
    // turned on; Browse templates and the apps list read again when the roots change.
    QNetworkAccessManager feedNetwork;
    fugue::TemplateFeed templateFeed(&feedNetwork);
    fugue::TemplateFeedDriver feedDriver(&templateFeed, {[&appSettings] { return appSettings.fetchTemplates(); }});
    QObject::connect(&feedDriver, &fugue::TemplateFeedDriver::rootsChanged, &workflows, &fugue::Workflows::refreshTemplateRoots);
    // The built-in skills come from the same roots.
    QObject::connect(&feedDriver, &fugue::TemplateFeedDriver::rootsChanged, canvasModel.widgets(), &WidgetEdit::refreshSkills);
    QObject::connect(&feedDriver, &fugue::TemplateFeedDriver::checked, &appSettings, [&appSettings] { appSettings.templatesChecked(); });
    QObject::connect(&appSettings, &fugue::SettingsModel::changed, &feedDriver, &fugue::TemplateFeedDriver::settingsChanged);
    if (!alone)
        feedDriver.start();
    // The first time, in the Default session, with no model folder yet: ask, before searching anything (#619).
    if (!alone)
        QTimer::singleShot(0, appSettings.modelSetup(), [&appSettings] { appSettings.modelSetup()->maybeOffer(); });
    if (appArgument) {
        // The app's workflow is its one tab, shown as the App view whatever its block's defaultView says; a file that is
        // not an app says so in the window. The launcher entry and Open in Fugue are about this app, a package included.
        fugue::openApp(workflows, *appRef, [&appView] { appView.showApp(); });
        appLauncher.setApp(*appRef);
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        if (window && !appRef->preview.isEmpty())
            window->setIcon(QIcon(appRef->preview));
        // Another app chosen from the page's Apps is this window's from then on, in place: its tab, its title (the view's), its
        // icon and its launcher entry.
        fugue::bindOwnAppWindow(
            appShelf, appView, appLauncher,
            [&registry](const QString &id) { return fugue::resolveApp(id, fugue::TemplateLibrary::standardRoots(), &registry); },
            [window](const fugue::AppRef &chosen) {
                if (window && !chosen.preview.isEmpty())
                    window->setIcon(QIcon(chosen.preview));
            });
    } else if (photocraftOnly) {
        // The panel alone: no file, no tab, no session of the full window's.
    } else if (appRef) {
        fugue::openApp(workflows, *appRef, [&appView] { appView.openInGraph(); });
    } else if (parser.positionalArguments().isEmpty()) {
        workflows.restoreSession();
    } else {
        workflows.openStartup(parser.positionalArguments());
    }
    appShelf.setLanding(workflows.currentIsPristine()); // after the files and tabs are in: a window with something open never offers Start blank
    // Fugue started with nothing open (no file, no restored tab, not an app's own window) shows the empty graph; with the setting start_with,
    // the Apps or the Templates window opens over it, once, after the first frame and the start's other questions (apps/app_window.h).
    fugue::StartWindow *startWindow = nullptr;
    if (const QString command = fugue::startWindowCommand(appSettings.startWith()); !alone && !command.isEmpty())
        startWindow = new fugue::StartWindow(
            workflows, appSettings.modelSetup(), [&commands, command] { commands.trigger(command); }, &workflows);

    // The Templates dialog's and the apps shelf's cards are read once the window has drawn its first frame and the start has
    // settled, in the background (Workflows::refreshTemplates), so the first click on Templates shows them at once.
    if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0))) {
        // frameSwapped comes from the render thread, queued here: a second frame may be queued before the first is seen.
        auto warm = std::make_shared<QMetaObject::Connection>();
        *warm = QObject::connect(window, &QQuickWindow::frameSwapped, &workflows, [warm, &workflows, startWindow] {
            if (!*warm)
                return;
            QObject::disconnect(*warm);
            *warm = {};
            QTimer::singleShot(1000, &workflows, [&workflows] { workflows.refreshTemplates(); });
            if (startWindow)
                QTimer::singleShot(0, startWindow, [startWindow] { startWindow->start(); });
        });
        // Once the cards are in, the Templates dialog itself is made ahead, between frames (Main.qml), so the first click does
        // not make it.
        auto prepare = std::make_shared<QMetaObject::Connection>();
        *prepare = QObject::connect(&workflows, &fugue::Workflows::templateCardsChanged, window, [prepare, window] {
            QObject::disconnect(*prepare);
            // Only the full window has a Templates dialog: the PhotoCraft panel and an app's window are other roots, and invoking a method they lack
            // wrote "No such method" to the journal at every start.
            if (window->metaObject()->indexOfMethod("prepareTemplatesDialog()") >= 0)
                QMetaObject::invokeMethod(window, "prepareTemplatesDialog");
        });
    }

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, &commands, shot] {
            if (auto *window = fugue::lookShotWindow(qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst())))
                window->grabWindow().save(shot);
            commands.quitNow(); // not quit(): the window would ask about unsaved work and the shot never ends
        });
    }

    return app.exec();
}
