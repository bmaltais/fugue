#pragma once

// The app's window (canvas_app.h) with the engine behind it as main() makes it: a RunService in a scratch folder and the CanvasRuns the
// window's cards read their pictures from. Shared by the 360 View tests (test_canvas_panorama.cpp, test_panorama_face_gpu.cpp).

#include <memory>

#include "canvas_app.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

namespace canvas_test {

struct RunApp {
    App app;
    std::unique_ptr<fugue::RunService> service;
    std::unique_ptr<fugue::CanvasRuns> runs;

    explicit RunApp(const QByteArray &graph, const Look &look = Look{}) : app(load(graph), {}, look) {
        fugue::RunSetup setup;
        setup.addNodeTypes = fugue::nodes::addBuiltinNodeTypes;
        setup.addKernels = fugue::nodes::addBuiltinKernels;
        setup.registerProviders = [](fugue::Registry &registry) { return registry.setProviders({}); };
        const QString root = app.dir.path();
        setup.runsRoot = root + "/runs";
        setup.queueDir = root + "/queue";
        setup.lockPath = root + "/engine.lock";
        setup.cacheRoot = root + "/results";
        setup.hashesPath = root + "/hashes.json";
        setup.thumbnailDir = root + "/thumbnails";
        setup.collectGarbage = false;
        service = std::make_unique<fugue::RunService>(setup);
        runs = std::make_unique<fugue::CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
        runs->registerCommands(app.commands);
        app.runs = runs.get();
    }
    ~RunApp() {
        qDeleteAll(app.engine.rootObjects());
        runs.reset();
        service.reset();
    }
    int steps() const { return app.model.undoStack()->count(); }
    QQuickItem *byName(const QString &name) const { return item(app.window->contentItem(), name); }
    QPoint scene(QQuickItem *in, qreal x, qreal y) const { return in->mapToScene(QPointF(x, y)).toPoint(); }
    QPoint centre(QQuickItem *in) const { return scene(in, in->width() / 2, in->height() / 2); }
};

} // namespace canvas_test
