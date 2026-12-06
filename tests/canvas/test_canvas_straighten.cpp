// Rotate's Straighten on the canvas (#953, spec 12.7): the node's angle as the model reads and writes it, and the level line drawn on
// the picture on its face.
//
// Seam: the real window (Main.qml, offscreen) with CanvasRuns and RunService as main() makes them; the line is dragged with the mouse.
// The maths is tested apart (tests/engine/test_straighten.cpp), the kernel in tests/nodes/test_straighten_node.cpp.

#include <QDir>
#include <QImage>
#include <QPainter>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"
#include "window_grab.h"
#include "run/canvas_runs.h"
#include "run/run_service.h"

using namespace canvas_test;
using fugue::CanvasRuns;
using fugue::RunService;
using fugue::RunSetup;

namespace {

QString write(const QString &path, int width, int height) {
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::darkGreen);
    image.save(path, "PNG");
    return path;
}

// A sea under a sky, the horizon tilted `tilt` degrees (a picture to show the tool on).
QString horizon(const QString &path, int width, int height, double tilt) {
    QImage image(width, height, QImage::Format_RGB32);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.fillRect(image.rect(), QColor("#8fb8de"));
    painter.translate(width / 2.0, height / 2.0);
    painter.rotate(tilt);
    painter.fillRect(QRectF(-width, 0, 2.0 * width, height), QColor("#2f5d7c"));
    painter.setPen(QPen(QColor("#e8d9a8"), 3));
    painter.drawLine(QPointF(-width / 2.0, -height / 4.0), QPointF(width / 2.0, -height / 4.0 + 2));
    painter.end();
    image.save(path, "PNG");
    return path;
}

// load -> rotate.
QByteArray graphOf(const QString &file, const QString &rotateInputs = R"("angle": 0)") {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
    "turn": {"type": "fugue/rotate", "version": "1.1.0", "inputs": {"image": {"from": "load.image"}, "rotation": "none", %2}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "turn": {"pos": [300, 0]}}, "view": {"center": [400, 100], "zoom": 1}}
})").arg(file, rotateInputs).toUtf8();
}

struct RunApp {
    App app;
    std::unique_ptr<RunService> service;
    std::unique_ptr<CanvasRuns> runs;

    explicit RunApp(const QByteArray &graph, const Look &look = {}) : app(load(graph), {}, look) {
        RunSetup setup;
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
        service = std::make_unique<RunService>(setup);
        runs = std::make_unique<CanvasRuns>(&app.model, &app.workflows, service.get(), &app.registry);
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
};

} // namespace

class TestCanvasStraighten : public QObject {
    Q_OBJECT

private slots:
    void theAngleIsTheNodesNumberAndWritingItIsOneUndoStep() {
        QTemporaryDir files;
        App app(load(graphOf(write(files.filePath("a.png"), 100, 60))));
        QVERIFY(app.model.isRotate("turn"));
        QVERIFY(!app.model.isRotate("load"));
        QVERIFY(app.model.straightenAngle("load").isEmpty());
        QCOMPARE(app.model.straightenAngle("turn").value("angle").toDouble(), 0.0);
        QVERIFY(app.model.straightenAngle("turn").value("editable").toBool());

        QVERIFY(app.model.setStraightenAngle("turn", -4.123));
        QCOMPARE(app.model.undoStack()->count(), 1);
        QCOMPARE(app.model.straightenAngle("turn").value("angle").toDouble(), -4.12);
        QVERIFY(!app.model.setStraightenAngle("turn", -4.12)); // the same value is no edit
        QCOMPARE(app.model.undoStack()->count(), 1);
        QVERIFY(app.model.setStraightenAngle("turn", 400)); // held to the node's range
        QCOMPARE(app.model.straightenAngle("turn").value("angle").toDouble(), 180.0);
        app.model.undo();
        QCOMPARE(app.model.straightenAngle("turn").value("angle").toDouble(), -4.12);
        QVERIFY(!app.model.setStraightenAngle("load", 3));
    }

    void aLinkedAngleIsNotEditable() {
        QTemporaryDir files;
        App app(load(graphOf(write(files.filePath("a.png"), 100, 60), R"("angle": {"from": "load.image"})")));
        QVERIFY(!app.model.straightenAngle("turn").value("editable").toBool());
        QVERIFY(!app.model.setStraightenAngle("turn", 3));
        QCOMPARE(app.model.undoStack()->count(), 0);
    }

    void drawingALineAlongATiltedHorizonLevelsItInOneStep() {
        QTemporaryDir files;
        RunApp r(graphOf(write(files.filePath("a.png"), 100, 60)));
        QVERIFY(r.app.open());
        QTRY_VERIFY(r.byName("straightenMouse") != nullptr);
        QQuickItem *area = r.byName("straightenMouse");
        QTRY_VERIFY(area->width() > 60);
        // A line sloping down to the right by 5 degrees: the picture turns 5 degrees counterclockwise.
        const qreal run = area->width() - 30;
        const qreal drop = run * std::tan(5.0 * M_PI / 180.0);
        r.app.drag(Qt::LeftButton, r.scene(area, 15, 15), r.scene(area, 15 + run, 15 + drop));
        QTRY_VERIFY(qAbs(r.app.model.straightenAngle("turn").value("angle").toDouble() + 5.0) < 0.6);
        QCOMPARE(r.steps(), 1);
        // The frame of what the angle keeps is now drawn along the line (turned the other way from the angle).
        QQuickItem *kept = r.byName("straightenKept");
        QTRY_VERIFY(kept && kept->isVisible());
        QVERIFY(qAbs(kept->rotation() - 5.0) < 0.6); // clockwise, as the line slopes down to the right
        // A click draws no line and writes nothing.
        r.app.drag(Qt::LeftButton, r.scene(area, 15, 15), r.scene(area, 17, 16));
        QCOMPARE(r.steps(), 1);
        r.app.model.undo();
        QCOMPARE(r.app.model.straightenAngle("turn").value("angle").toDouble(), 0.0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // #957: Rotate drawn over Load Image with its blank image-port row on the File widget, in the app's own Compact face and with
    // the card on top selected or not (the window tests ran Flat with plain cards): the press is the canvas's, selects and moves the
    // top card, and never opens the covered File menu.
    void aPressOnTheTopCardsBlankRowNeverReachesTheCoveredFile() {
        for (const bool selected : {true, false}) {
            QTemporaryDir files;
            RunApp r(graphOf(write(files.filePath("a.png"), 64, 48)), Look{"catppuccin", 8, "compact"});
            App &app = r.app;
            QVERIFY(app.open());
            QQuickItem *file = nullptr;
            QTRY_VERIFY((file = [&] {
                QList<QQuickItem *> todo{app.window->contentItem()};
                while (!todo.isEmpty()) {
                    QQuickItem *at = todo.takeFirst();
                    if (at->objectName() == "inputWidget" && at->property("nodeId").toString() == "load"
                        && at->property("name").toString() == "file")
                        return at;
                    todo << at->childItems();
                }
                return static_cast<QQuickItem *>(nullptr);
            }()));
            QQuickItem *turn = r.byName("node-turn");
            QQuickItem *dot = turn ? item(turn, "inputDot-image") : nullptr;
            QVERIFY(turn && dot);
            const QPoint target = file->mapToScene(QPointF(file->width() / 2, file->height() / 2)).toPoint();
            const QPoint rowAt = dot->mapToScene(QPointF(dot->width() / 2, dot->height() / 2)).toPoint();
            const QPoint middle = turn->mapToScene(QPointF(turn->width() / 2, 0)).toPoint();
            app.model.beginMove("turn");
            app.model.moveBy((target.x() - middle.x()) / app.zoom(), (target.y() - rowAt.y()) / app.zoom());
            app.model.endMove();
            app.model.select(selected ? QStringList{"turn"} : QStringList{});
            QTest::qWait(50);
            const QPointF w = QPointF(target - app.screen(0, 0)) / app.zoom();
            QCOMPARE(app.model.nodeAt(w.x(), w.y()), QStringLiteral("turn"));
            QVERIFY(app.model.cardUnderAt(w.x(), w.y()));
            const QPointF inCanvas = app.canvas->mapFromScene(QPointF(target));
            // Model seam: the top card has nothing of its own under the point (its rows' hover handlers are not controls).
            QVERIFY2(!app.model.takesPointer(turn, QPointF(target)), qPrintable(QString("selected %1: the top card takes the point").arg(selected)));
            // And the top card's own control there still takes the press.
            QQuickItem *own = nullptr;
            for (QList<QQuickItem *> todo{turn}; !todo.isEmpty();) {
                QQuickItem *at = todo.takeFirst();
                if (at->objectName() == "inputWidget" && at->isVisible() && at->width() > 0)
                    own = at;
                todo << at->childItems();
            }
            QVERIFY(own);
            QVERIFY(app.model.takesPointer(turn, QPointF(own->mapToScene(QPointF(own->width() / 2, own->height() / 2)))));
            QVariant covers;
            QVERIFY(QMetaObject::invokeMethod(app.canvas, "covers", Q_RETURN_ARG(QVariant, covers), Q_ARG(QVariant, inCanvas.x()),
                                              Q_ARG(QVariant, inCanvas.y())));
            QVERIFY2(covers.toBool(), qPrintable(QString("selected %1: covers() is false").arg(selected)));

            // Belt and braces: the covered File control is not met there either (CardTopMask), so even a press that got past the canvas
            // would not reach it.
            QQuickItem *fileMouse = item(file, "widgetMouse");
            QVERIFY(fileMouse);
            QVERIFY2(!fileMouse->contains(fileMouse->mapFromScene(QPointF(target))), "the covered File control is met under the top card");
            const QRectF before = app.model.nodeRect("turn");
            QTest::mousePress(app.window, Qt::LeftButton, {}, target);
            for (int i = 1; i <= 4; ++i)
                QTest::mouseMove(app.window, target + QPoint(0, i * 6));
            QTest::mouseRelease(app.window, Qt::LeftButton, {}, target + QPoint(0, 24));
            QTest::qWait(50);
            QObject *pickers = file->property("pickers").value<QObject *>();
            QObject *menu = pickers ? pickers->findChild<QObject *>("widgetMenu") : nullptr;
            QVERIFY2(!menu || !menu->property("opened").toBool(), qPrintable(QString("selected %1: the File menu opened").arg(selected)));
            QCOMPARE(app.model.selectedIds(), QStringList{"turn"});
            QVERIFY2(app.model.nodeRect("turn").y() > before.y() + 10, qPrintable(QString("selected %1: the card did not move").arg(selected)));
            QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        }
    }

    // #957: the thumbnail's info chip is a Rectangle with a hover handler only: where another card lies over it, it takes no press.
    void aCoveredInfoChipTakesNoPress() {
        QTemporaryDir files;
        RunApp r(graphOf(write(files.filePath("a.png"), 64, 48)), Look{"catppuccin", 8, "compact"});
        App &app = r.app;
        QVERIFY(app.open());
        app.model.setRunState("load", {{"state", "cached"}, {"thumbnail", QUrl::fromLocalFile(files.filePath("a.png")).toString()},
                                       {"thumbnailAspect", 4.0 / 3}, {"thumbnailInfo", "64 x 48"}});
        QQuickItem *load = r.byName("node-load");
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = load->findChild<QQuickItem *>("infoChip")) && chip->isVisible() && chip->width() > 0);
        // The picture loads off the thread and the card takes its height from it: the chip moves up when it lands. Aim at the settled chip.
        QTRY_VERIFY(chip->parentItem()->property("painted").toRectF().width() > 0);
        QTRY_COMPARE(load->height(), app.model.nodeRect("load").height());
        QQuickItem *turn = r.byName("node-turn");
        QQuickItem *dot = item(turn, "inputDot-image");
        QVERIFY(turn && dot);
        const QPoint target = chip->mapToScene(QPointF(chip->width() / 2, chip->height() / 2)).toPoint();
        QVERIFY(!app.model.takesPointer(load, QPointF(target))); // alone, the chip is a hover target only: no control of its own
        const QPoint rowAt = dot->mapToScene(QPointF(dot->width() / 2, dot->height() / 2)).toPoint();
        const QPoint middle = turn->mapToScene(QPointF(turn->width() / 2, 0)).toPoint();
        app.model.beginMove("turn");
        app.model.moveBy((target.x() - middle.x()) / app.zoom(), (target.y() - rowAt.y()) / app.zoom());
        app.model.endMove();
        QTest::qWait(50);
        const QPointF w = QPointF(target - app.screen(0, 0)) / app.zoom();
        QCOMPARE(app.model.nodeAt(w.x(), w.y()), QStringLiteral("turn"));
        QVERIFY(!app.model.takesPointer(turn, QPointF(target)));
        const QPointF inCanvas = app.canvas->mapFromScene(QPointF(target));
        QVariant covers;
        QVERIFY(QMetaObject::invokeMethod(app.canvas, "covers", Q_RETURN_ARG(QVariant, covers), Q_ARG(QVariant, inCanvas.x()), Q_ARG(QVariant, inCanvas.y())));
        QVERIFY(covers.toBool());
    }

    // The pictures of the change (FUGUE_SHOT_DIR=<dir> FUGUE_SHOT_THEME=catppuccin FUGUE_SHOT_TAG=dark; the light ones catppuccin-latte):
    // the face with a tilted horizon and no angle (the hint), and after a line is drawn along it (the line, its angle, what is kept).
    void picturesOfTheFace() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QDir().mkpath(out);
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark"));
        QTemporaryDir files;
        RunApp r(graphOf(horizon(files.filePath("a.png"), 480, 320, 6.0)), Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 8});
        QVERIFY(r.app.open());
        QTRY_VERIFY(r.byName("straightenMouse") != nullptr);
        QQuickItem *area = r.byName("straightenMouse");
        QTRY_VERIFY(area->width() > 120);
        QTest::mouseMove(r.app.window, QPoint(2, r.app.window->height() - 2));
        QTest::qWait(300);
        const auto save = [&](const QString &name) {
            const QImage shot = test_support::grab(r.app.window);
            QRectF card = QRectF(area->mapToScene(QPointF(0, 0)), QSizeF(area->width(), area->height())).adjusted(-40, -70, 40, 50);
            QVERIFY(shot.copy(card.toRect().intersected(shot.rect())).save(out + "/straighten-" + name + "-" + tag + ".png"));
        };
        save("before");
        // A line along the tilted horizon: from the left edge's horizon to the right edge's.
        const double tilt = std::tan(6.0 * M_PI / 180.0);
        const qreal run = area->width() - 40;
        const qreal middle = area->height() / 2;
        r.app.drag(Qt::LeftButton, r.scene(area, 20, middle - run * tilt / 2), r.scene(area, 20 + run, middle + run * tilt / 2));
        QTRY_VERIFY(r.app.model.straightenAngle("turn").value("angle").toDouble() < -4);
        QTest::mouseMove(r.app.window, QPoint(2, r.app.window->height() - 2));
        QTest::qWait(300);
        save("after");
    }
};

QTEST_MAIN(TestCanvasStraighten)
#include "test_canvas_straighten.moc"
