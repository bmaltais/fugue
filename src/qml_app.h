#pragma once

// The window's C++ objects as its QML reads them: `import Fugue`, then App.theme,
// App.commands, App.canvasModel, ... Typed, so qmllint checks every use (tests/qmllint).
// main() and every test window wire them the same way, with exposeToQml() before
// engine.load(). A test window may leave settings, runs and imageActions out; QML reads them as null.

#include <QObject>
#include <QQuickWindow>
#include <QtQmlIntegration/qqmlintegration.h>

#include "apps/app_launcher.h" // a QML type (AppLauncher, Add to launcher and Open in Fugue, #398): the module registers it from here
#include "run/run_on_model.h" // a QML type (RunOnModel, #405)
#include "apps/app_shelf.h" // a QML type (AppShelf, the apps shelf's store, #388): registered from here too
#include "apps/window_view.h" // a QML type (WindowView, what the window's body is): registered from here too
#include "apps/app_view.h" // a QML type (AppView, the App view's store, #385): the module registers it from here
#include "canvas/active_canvas.h"
#include "canvas/canvas_actions.h"
#include "canvas/canvas_batch.h" // a QML type (CanvasBatch, Batch…'s backend): the module registers it from here
#include "canvas/canvas_history.h" // a QML type (CanvasHistory): the module registers it from here
#include "canvas/canvas_view_model.h" // a QML type (CanvasViewModel): the module registers it from here
#include "canvas/canvas_model.h"
#include "canvas/crop_qml.h" // a QML singleton (CropGeometry): the module registers it from here
#include "canvas/straighten_qml.h" // a QML singleton (StraightenGeometry)
#include "canvas/panorama_qml.h" // a QML singleton (PanoramaGeometry): 360 View's camera and frame
#include "canvas/frame_pick_qml.h" // a QML singleton (FramePick): Video Frame's frame rule
#include "canvas/point_cloud_item.h" // a QML item (PointCloudView, the 3D view's points): the module registers it from here
#include "canvas/view_orbit.h" // a QML type (ViewOrbit, the 3D view's navigation): likewise
#include "canvas/prompt_highlight.h" // a QML type (PromptHighlight, a text editor's syntax colours): the module registers it from here
#include "canvas/region_picker.h" // a QML type (RegionPicker): the module registers it from here
#include "canvas/guides_model.h" // a QML type (GuidesModel): the module registers it from here
#include "canvas/selection_landing.h" // a QML type (SelectionLanding, where a select action's result goes, #238): likewise
#include "canvas/object_select.h" // a QML type (ObjectSelect, click or drag to select an object, #238): likewise
#include "canvas/transform_gesture.h" // a QML type (TransformGesture, the Move and Free Transform gestures): the module registers it from here
#include "canvas/paint_target.h" // a QML type (PaintTarget, which tool paints the selection or the mask, #380)
#include "canvas/mask_layer.h" // a QML item (MaskLayer): the module registers it from here
#include "canvas/mask_tools.h" // a QML type (MaskTools, the tools and the brush of every surface that paints a mask, #511)
#include "canvas/paint_layer.h" // a QML item (PaintLayer): likewise
#include "canvas/float_place_qml.h" // a QML singleton (FloatPlace): the module registers it from here
#include "canvas/web_link.h" // a QML singleton (WebLink): the one opener of an address from data
#include "canvas/compare_detail_qml.h" // a QML singleton (CompareDetail): the module registers it from here
#include "commands/command_registry.h"
#include "menu/color_history.h"
#include "menu/image_actions.h"
#include "menu/portal_file_dialog.h" // a QML type (PortalFileDialog): the module registers it from here
#include "media/media_library.h"
#include "menu/layout_colors.h"
#include "panels/chrome_visibility.h"
#include "panels/side_panels.h"
#include "run/canvas_runs.h"
#include "run/run_bar.h"
#include "run/run_queue.h"
#include "search/node_library.h"
#include "canvas/new_canvas_model.h" // a QML type (NewCanvasModel, the New canvas dialog's): the module registers it from here
#include "canvas/canvas_export_model.h" // a QML type (CanvasExportModel, the two export dialogs'): the module registers it from here
#include "menu/menu_layout_qml.h" // a QML singleton (MenuLayout): the module registers it from here
#include "photocraft/photocraft_panel.h" // a QML type (PhotoCraftPanel, the PhotoCraft panel's model, #847): the module registers it from here
#include "photocraft/photocraft_theme.h" // a QML type (PhotoCraftTheme, the PhotoCraft panel's look): the module registers it from here
#include "settings/project_model.h"
#include "settings/settings_model.h"
#include "settings/settings_window_size.h" // a QML type (SettingsWindowSize, what the Settings window remembers, #748): the module registers it from here
#include "theme.h"
#include "translator.h"
#include "workflow/model_browser.h"
#include "workflow/recent_files.h"
#include "workflow/workflows.h"
#include "workspace/area_layout_qml.h" // a QML singleton (AreaLayout): the module registers it from here
#include "workspace/area_host.h" // a QML item (AreaHost): likewise
#include "workspace/view_registry.h" // a QML type (ViewRegistry): likewise
#include "workspace/workspace.h"

class QQmlEngine;

namespace fugue {

struct AppObjects {
    Translator *translator = nullptr;
    Theme *theme = nullptr;
    CommandRegistry *commands = nullptr;
    CanvasModel *canvasModel = nullptr;
    Workflows *workflows = nullptr;
    SettingsModel *settings = nullptr; // optional
    CanvasRuns *runs = nullptr;        // optional
    ImageActions *imageActions = nullptr; // optional
    ColorHistory *colorHistory = nullptr; // optional
    LayoutColors *layoutColors = nullptr; // optional
    RunBar *runBar = nullptr;             // optional: the run toolbar (#60)
    RunQueue *runQueue = nullptr;         // optional, with runBar
    SidePanels *sidePanels = nullptr;     // optional: the side panels (#56)
    NodeLibrary *nodeLibrary = nullptr;   // optional, with sidePanels
    RecentFiles *recentFiles = nullptr;   // optional, with sidePanels
    ChromeVisibility *chrome = nullptr;   // optional: which bars and panels are shown (#129)
    MediaLibrary *mediaLibrary = nullptr; // optional: the media browser's results and thumbnails (#133)
    ProjectModel *projects = nullptr;     // optional: the projects dialog and the project chip (spec 1.4.2)
    Workspace *workspace = nullptr;       // optional: the window's areas (#217); none: one Graph area, as before
    CanvasActions *canvasActions = nullptr; // optional: the Canvas view's task bar (#231); none: no bar
    ActiveCanvas *activeCanvas = nullptr;   // optional: the canvas last used in a Canvas view (#246); QML reads null
    CanvasBatch *canvasBatch = nullptr;     // optional: Canvas > Automate > Batch… (#250); QML reads null
    AppView *appView = nullptr;             // optional: the App view of a workflow with an app block (#385); QML reads null
    AppLauncher *appLauncher = nullptr;     // optional, with appView: the launcher entry and Open in Fugue of the shown app (#398)
    AppShelf *appShelf = nullptr;           // optional: the apps shelf, the Apps window (#388); QML reads null
    RunOnModel *runOn = nullptr;            // optional: where the workflow and its nodes run (#405); QML reads null
    ModelBrowser *modelBrowser = nullptr;   // optional, with sidePanels: the model library panel (#444); QML reads null
    WindowView *windowView = nullptr;       // what the window's body is now (apps/window_view.h); exposeToQml makes one when none is given
    PhotoCraftPanel *photoCraft = nullptr;  // optional: the PhotoCraft panel's model (#847); QML reads null
};

class QmlApp : public QObject {
    Q_OBJECT
    QML_NAMED_ELEMENT(App)
    QML_SINGLETON
    QML_UNCREATABLE("made by exposeToQml()")
    Q_PROPERTY(Translator *translator READ translator CONSTANT)
    Q_PROPERTY(Theme *theme READ theme CONSTANT)
    Q_PROPERTY(fugue::CommandRegistry *commands READ commands CONSTANT)
    Q_PROPERTY(CanvasModel *canvasModel READ canvasModel CONSTANT)
    Q_PROPERTY(fugue::Workflows *workflows READ workflows CONSTANT)
    Q_PROPERTY(fugue::SettingsModel *settings READ settings CONSTANT)
    Q_PROPERTY(fugue::CanvasRuns *runs READ runs CONSTANT)
    Q_PROPERTY(fugue::ImageActions *imageActions READ imageActions CONSTANT)
    Q_PROPERTY(fugue::ColorHistory *colorHistory READ colorHistory CONSTANT)
    Q_PROPERTY(fugue::LayoutColors *layoutColors READ layoutColors CONSTANT)
    Q_PROPERTY(fugue::RunBar *runBar READ runBar CONSTANT)
    Q_PROPERTY(fugue::RunQueue *runQueue READ runQueue CONSTANT)
    Q_PROPERTY(fugue::SidePanels *sidePanels READ sidePanels CONSTANT)
    Q_PROPERTY(fugue::NodeLibrary *nodeLibrary READ nodeLibrary CONSTANT)
    Q_PROPERTY(fugue::RecentFiles *recentFiles READ recentFiles CONSTANT)
    Q_PROPERTY(fugue::ChromeVisibility *chrome READ chrome CONSTANT)
    Q_PROPERTY(fugue::MediaLibrary *mediaLibrary READ mediaLibrary CONSTANT)
    Q_PROPERTY(fugue::ProjectModel *projects READ projects CONSTANT)
    Q_PROPERTY(fugue::Workspace *workspace READ workspace CONSTANT)
    Q_PROPERTY(fugue::CanvasActions *canvasActions READ canvasActions CONSTANT)
    Q_PROPERTY(fugue::ActiveCanvas *activeCanvas READ activeCanvas CONSTANT)
    Q_PROPERTY(fugue::CanvasBatch *canvasBatch READ canvasBatch CONSTANT)
    Q_PROPERTY(fugue::AppView *appView READ appView CONSTANT)
    Q_PROPERTY(fugue::AppLauncher *appLauncher READ appLauncher CONSTANT)
    Q_PROPERTY(fugue::AppShelf *appShelf READ appShelf CONSTANT)
    Q_PROPERTY(fugue::RunOnModel *runOn READ runOn CONSTANT)
    Q_PROPERTY(fugue::ModelBrowser *modelBrowser READ modelBrowser CONSTANT)
    Q_PROPERTY(fugue::WindowView *windowView READ windowView CONSTANT)
    Q_PROPERTY(fugue::PhotoCraftPanel *photoCraft READ photoCraft CONSTANT)

public:
    explicit QmlApp(const AppObjects &objects, QObject *parent = nullptr) : QObject(parent), m_objects(objects) {}

    Translator *translator() const { return m_objects.translator; }
    Theme *theme() const { return m_objects.theme; }
    CommandRegistry *commands() const { return m_objects.commands; }
    CanvasModel *canvasModel() const { return m_objects.canvasModel; }
    Workflows *workflows() const { return m_objects.workflows; }
    SettingsModel *settings() const { return m_objects.settings; }
    CanvasRuns *runs() const { return m_objects.runs; }
    ImageActions *imageActions() const { return m_objects.imageActions; }
    ColorHistory *colorHistory() const { return m_objects.colorHistory; }
    LayoutColors *layoutColors() const { return m_objects.layoutColors; }
    RunBar *runBar() const { return m_objects.runBar; }
    RunQueue *runQueue() const { return m_objects.runQueue; }
    SidePanels *sidePanels() const { return m_objects.sidePanels; }
    NodeLibrary *nodeLibrary() const { return m_objects.nodeLibrary; }
    RecentFiles *recentFiles() const { return m_objects.recentFiles; }
    ChromeVisibility *chrome() const { return m_objects.chrome; }
    MediaLibrary *mediaLibrary() const { return m_objects.mediaLibrary; }
    ProjectModel *projects() const { return m_objects.projects; }
    Workspace *workspace() const { return m_objects.workspace; }
    CanvasActions *canvasActions() const { return m_objects.canvasActions; }
    ActiveCanvas *activeCanvas() const { return m_objects.activeCanvas; }
    CanvasBatch *canvasBatch() const { return m_objects.canvasBatch; }
    AppView *appView() const { return m_objects.appView; }
    AppLauncher *appLauncher() const { return m_objects.appLauncher; }
    AppShelf *appShelf() const { return m_objects.appShelf; }
    RunOnModel *runOn() const { return m_objects.runOn; }
    ModelBrowser *modelBrowser() const { return m_objects.modelBrowser; }
    WindowView *windowView() const { return m_objects.windowView; }
    PhotoCraftPanel *photoCraft() const { return m_objects.photoCraft; }

    // Puts `text` on the system clipboard as plain text (KitCopyButton: an error message a person pastes into a bug report).
    Q_INVOKABLE void copyText(const QString &text) const;
    // Whether a modal popup is open in `window` (ModalGuard::modalPopupOpen).
    Q_INVOKABLE bool modalPopupOpen(QQuickWindow *window) const;

private:
    AppObjects m_objects;
};

// Makes `objects` the App singleton of `engine`, which owns it from here. Call it once per
// engine, before engine.load(); the objects must outlive the engine's QML.
void exposeToQml(QQmlEngine &engine, const AppObjects &objects);

} // namespace fugue
