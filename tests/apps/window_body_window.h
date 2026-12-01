#pragma once

// The real window (Main.qml, offscreen, QTest events only) with the App view, the shelf and the left bar, for the tests of its body
// (apps/window_view.h): one window for a whole file, each case on a tab of its own (`start`).

#include <QJsonDocument>
#include <QMimeData>
#include <QQuickStyle>
#include <QtTest>

#include "../canvas/canvas_app.h"
#include "apps/app_builder.h"
#include "apps/app_launcher.h"
#include "apps/app_shelf.h"
#include "apps/app_window.h"
#include "apps/needs_model.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

namespace window_body {

using namespace canvas_test;
using namespace fugue;

inline const char *const appJson = R"({"fugue": 1,
  "app": {"format": 1, "title": "Restyle", "description": "Paints a picture in a style.", "defaultView": "app",
          "inputs": [{"role": "prompt", "targets": ["encode.prompt"], "label": "Prompt"}], "outputs": [{"node": "save"}]},
  "graph": {"nodes": {
    "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "old words"}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"name": "out"}}}},
  "layout": {"nodes": {"encode": {"pos": [60, 80]}, "save": {"pos": [360, 80]}}}})";

inline QByteArray plainJson() {
    QJsonObject json = QJsonDocument::fromJson(appJson).object();
    json.remove("app");
    return QJsonDocument(json).toJson();
}

inline QQuickItem *shown(QQuickItem *from, const QString &name) {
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
inline QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

struct Rig {
    RunSetup setup;
    QList<RunRequest> started; // the App view's runs
    QStringList cancelled;     // ... and the ones it asked to cancel
    QString runId;             // what a run of the App view starts as; empty: it never goes
    RunService service;
    CanvasRuns runs;
    AppView view;
    AppShelf shelf;
    App &owner;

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
        out.addNodeTypes = [](Registry &registry) { nodes::addBuiltinNodeTypes(registry); };
        return out;
    }
    explicit Rig(App &app)
        : setup(setupIn(app.dir.path())), service(setup), runs(&app.model, &app.workflows, &service, &app.registry),
          view([this](const RunRequest &request) { started << request; return runId; }, [this](const QString &run) { cancelled << run; }, &app.registry),
          shelf([&app] { return app.workflows.cachedTemplates(); }, [&app](const QString &id) { return app.workflows.openTemplateById(id); }),
          owner(app) {
        runs.registerCommands(app.commands);
        app.runs = &runs;
        bindAppView(app.windowView, view, app.workflows, app.model, service, app.commands, runs);
        bindLeftBar(app.windowView, &app.sidePanels, shelf, view, app.workflows, nullptr, app.commands);
        QObject::connect(&app.workflows, &Workflows::tabsChanged, &shelf, [this, &app] { shelf.setLanding(app.workflows.currentIsPristine()); });
        app.appView = &view;
        app.appShelf = &shelf;
    }
};

class Test : public QObject {
protected:
    std::unique_ptr<App> m_app;
    std::unique_ptr<Rig> m_rig;

    App &app() { return *m_app; }
    Rig &rig() { return *m_rig; }
    QQuickItem *find(const char *name) { return shown(app().window->contentItem(), name); }
    QQuickItem *row(const char *tab) { return find(qPrintable(QString("sideTab-") + tab)); }
    bool lit(const char *tab) { return row(tab) && row(tab)->property("open").toBool(); }
    void press(const char *name) {
        QQuickItem *item = nullptr;
        QTRY_VERIFY2((item = find(name)) && item->width() > 0, name);
        QTest::mouseClick(app().window, Qt::LeftButton, {}, centerOf(item));
    }
    int nodes() { return int(app().model.document().graph.nodes.size()); }
    // A tab of the case's own with this document: one area, no panel, no library, the keyboard on nothing.
    void start(const QByteArray &json) {
        app().model.appBuilder()->cancel();
        app().commands.run("view.reset-layout");
        app().sidePanels.setTab({});
        QVERIFY(app().workflows.openText(QString::fromUtf8(json)));
        rig().shelf.closeLibrary();
        rig().started.clear();
        rig().cancelled.clear();
        rig().runId.clear();
        app().workflows.dismissNotice();
    }
    // The library over a tab of the case's own; No app yet over a plain one.
    void startInLibrary(const QByteArray &json) {
        start(json);
        press("sideTab-apps");
        QTRY_VERIFY(find("appsHome"));
    }
    void startOnNoApp() {
        start(plainJson());
        press("sideTab-app");
        QTRY_VERIFY(find("noAppView"));
    }
    // The results popover of the App page, while it is `state` (a page that went may leave its own behind for a moment).
    QObject *results(const char *state) {
        for (QObject *popup : app().window->findChildren<QObject *>("appLibrary"))
            if (popup->property(state).toBool())
                return popup;
        return nullptr;
    }
    void split() {
        QTRY_VERIFY(app().workspace.bodySize().width() > 1000); // the body has its size
        QVERIFY(app().workspace.splitArea(app().workspace.active(), "row") > 0);
        QTRY_VERIFY(find("areaHost"));
    }
    // Files dropped on the window, let go at `at`.
    void drop(const QStringList &paths, QPoint at) {
        QMimeData data;
        QList<QUrl> urls;
        for (const QString &path : paths)
            urls << QUrl::fromLocalFile(path);
        data.setUrls(urls);
        QDragEnterEvent enter(QPointF(at), Qt::CopyAction, &data, Qt::LeftButton, {});
        QCoreApplication::sendEvent(app().window, &enter);
        QDragMoveEvent move(QPointF(at), Qt::CopyAction, &data, Qt::LeftButton, {});
        QCoreApplication::sendEvent(app().window, &move);
        QDropEvent dropped(QPointF(at), Qt::CopyAction, &data, Qt::LeftButton, {});
        QCoreApplication::sendEvent(app().window, &dropped);
    }
    void openWindow() {
        QQuickStyle::setStyle("Material");
        m_app = std::make_unique<App>(load(plainJson()));
        m_rig = std::make_unique<Rig>(*m_app);
        QVERIFY(m_app->open());
        m_app->window->resize(1200, 760); // an App area is 800 at least
        QTRY_COMPARE(m_app->window->width(), 1200);
    }
    void shutWindow() {
        const QStringList warnings = m_app ? m_app->warnings : QStringList();
        m_rig.reset();
        m_app.reset();
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
    }
};

} // namespace window_body
