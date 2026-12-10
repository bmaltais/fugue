// 360 View on the canvas (#1132, spec 14.2): the node's views as the model reads and writes them, and its face in the real window.
//
// Seam: the model (CanvasModel::panoramaViews and the writes) for the numbers and the undo steps, and the real window (Main.qml,
// offscreen) with CanvasRuns as main() makes them, for the face: its chips, its pointer and its wheel. The software renderer draws no
// shader, so the face says it needs a GPU there; the look itself is tested on a GPU (test_panorama_face_gpu.cpp, bin/gpu-shot). The
// maths is tested apart (tests/nodes/test_panorama_view.cpp).

#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>

#include "canvas_app.h"
#include "engine/panorama_view.h"
#include "run_app.h"

using namespace canvas_test;

namespace {

// load -> look (-> shown, a Preview that makes the node run), with `inputs` (JSON members) added to the 360 View's.
QByteArray graphOf(const QString &file, const QString &inputs = {}) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}},
    "look": {"type": "fugue/panorama-view", "version": "1.0.0", "inputs": {"picture": {"from": "load.image"}%2}},
    "shown": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "look.views"}}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "look": {"pos": [300, 0], "size": [420, 0]}, "shown": {"pos": [800, 0]}}, "view": {"center": [500, 200], "zoom": 1}}
})").arg(file, inputs.isEmpty() ? QString() : QStringLiteral(", ") + inputs).toUtf8();
}

QString panoramaFile(const QString &path) {
    QImage image(512, 256, QImage::Format_RGB32);
    image.fill(QColor(70, 110, 160));
    image.save(path, "PNG");
    return path;
}

QJsonArray viewsOf(const CanvasModel &model) {
    return QJsonArray::fromVariantList(model.panoramaViews("look").value("views").toList());
}

} // namespace

class TestCanvasPanorama : public QObject {
    Q_OBJECT

private slots:
    void theNodeStartsWithOneViewAndEveryWriteIsOneUndoStep() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        QVERIFY(app.model.isPanorama("look"));
        QVERIFY(!app.model.isPanorama("load"));
        QVERIFY(app.model.panoramaViews("load").isEmpty());
        QVariantMap now = app.model.panoramaViews("look");
        QCOMPARE(now.value("views").toList().size(), 1);
        QCOMPARE(now.value("selected").toInt(), 0);
        QVERIFY(now.value("editable").toBool());
        QCOMPARE(now.value("views").toList().first().toMap().value("focal").toDouble(), 24.0);

        // Looking around changes the selected view's numbers: yaw wraps, pitch and focal are held to their ranges.
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 190.123}, {"pitch", 120}, {"focal", 500}}));
        QCOMPARE(app.model.undoStack()->count(), 1);
        QJsonObject view = viewsOf(app.model).first().toObject();
        QCOMPARE(view.value("yaw").toDouble(), -169.88);
        QCOMPARE(view.value("pitch").toDouble(), 90.0);
        QCOMPARE(view.value("focal").toDouble(), 200.0);
        QVERIFY(!app.model.setPanoramaCamera("look", {{"yaw", 190.123}, {"pitch", 120}, {"focal", 500}})); // the same again is no edit
        QCOMPARE(app.model.undoStack()->count(), 1);
        app.model.undo();
        QCOMPARE(viewsOf(app.model).first().toObject().value("yaw").toDouble(), 0.0);
        QCOMPARE(viewsOf(app.model).first().toObject().value("focal").toDouble(), 24.0);
    }

    void addingAViewAtAClickedDirectionKeepsTheLensAndShapeAndTheOthersAsTheyAre() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 40}, {"pitch", 10}, {"roll", 7}, {"focal", 35}}));
        QVERIFY(app.model.setPanoramaAspect("look", "16:9"));
        QCOMPARE(app.model.undoStack()->count(), 2);
        const QJsonObject first = viewsOf(app.model).at(0).toObject();
        QVERIFY(app.model.addPanoramaView("look", -120.123, 20));
        QCOMPARE(app.model.undoStack()->count(), 3); // views and selected together: one step
        QVariantMap now = app.model.panoramaViews("look");
        QCOMPARE(now.value("selected").toInt(), 1);
        QCOMPARE(now.value("views").toList().size(), 2);
        QCOMPARE(viewsOf(app.model).at(0).toObject(), first); // views already there never change
        const QVariantMap added = now.value("views").toList().at(1).toMap();
        QCOMPARE(added.value("yaw").toDouble(), -120.12);
        QCOMPARE(added.value("pitch").toDouble(), 20.0);
        QCOMPARE(added.value("roll").toDouble(), 0.0);
        QCOMPARE(added.value("focal").toDouble(), 35.0);
        QCOMPARE(added.value("aspect").toString(), QString("16:9"));
        // A direction beyond a pole or a turn is held to its range.
        QVERIFY(app.model.addPanoramaView("look", 200, 120));
        QCOMPARE(viewsOf(app.model).at(2).toObject().value("yaw").toDouble(), -160.0);
        QCOMPARE(viewsOf(app.model).at(2).toObject().value("pitch").toDouble(), 90.0);
        QVERIFY(!app.model.addPanoramaView("look", qQNaN(), 0));
        // Undo takes the add: the views and their selection come back together.
        app.model.undo();
        app.model.undo();
        now = app.model.panoramaViews("look");
        QCOMPARE(now.value("views").toList().size(), 1);
        QCOMPARE(now.value("selected").toInt(), 0);
        app.model.redo();
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 1);
    }

    // A view moved or zoomed on the map is the view shown from then on, in the same undo step.
    void aCameraWrittenForAnotherViewSelectsItInOneStep() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        QVERIFY(app.model.addPanoramaView("look", 90, 0));
        QVERIFY(app.model.addPanoramaView("look", -90, 0));
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 2);
        const int steps = app.model.undoStack()->count();
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 120}, {"pitch", 15}}, 1));
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 1);
        QCOMPARE(viewsOf(app.model).at(1).toObject().value("yaw").toDouble(), 120.0);
        QCOMPARE(viewsOf(app.model).at(1).toObject().value("pitch").toDouble(), 15.0);
        QCOMPARE(viewsOf(app.model).at(2).toObject().value("yaw").toDouble(), -90.0); // the others stay
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("yaw").toDouble(), 0.0);
        QVERIFY(app.model.setPanoramaCamera("look", {{"focal", 50}}, 0)); // by the wheel over an outline
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("focal").toDouble(), 50.0);
        QVERIFY(!app.model.setPanoramaCamera("look", {{"focal", 50}}, 9)); // no such view
        app.model.undo();
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 1);
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("focal").toDouble(), 24.0);
        // The selected view moved by its own index is no selection change.
        QVERIFY(app.model.setPanoramaCamera("look", {{"yaw", 100}}, 1));
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 1);
    }

    void selectingEditingAndRemovingViews() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        for (int i = 0; i < 3; ++i)
            QVERIFY(app.model.addPanoramaView("look", 10.0 * (i + 1), 0));
        QCOMPARE(viewsOf(app.model).size(), 4);
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 3);
        QVERIFY(app.model.selectPanoramaView("look", 1));
        QVERIFY(!app.model.selectPanoramaView("look", 1)); // already
        QVERIFY(!app.model.selectPanoramaView("look", 9));
        QVERIFY(app.model.setPanoramaAspect("look", "9:16")); // edits the second view only
        QVERIFY(!app.model.setPanoramaAspect("look", "7:3")); // not one of the choices
        QCOMPARE(viewsOf(app.model).at(1).toObject().value("aspect").toString(), QString("9:16"));
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("aspect").toString(), QString("3:2"));
        const int steps = app.model.undoStack()->count();
        // Removing a view before the selected one keeps the selected view shown; removing the selected one shows the next.
        QVERIFY(app.model.removePanoramaView("look", 0));
        QCOMPARE(app.model.undoStack()->count(), steps + 1);
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("aspect").toString(), QString("9:16"));
        QVERIFY(app.model.removePanoramaView("look", 0));
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(viewsOf(app.model).at(0).toObject().value("yaw").toDouble(), 20.0);
        QVERIFY(app.model.removePanoramaView("look", 1));
        QCOMPARE(app.model.panoramaViews("look").value("selected").toInt(), 0);
        QVERIFY(!app.model.removePanoramaView("look", 0)); // the last one stays
        QCOMPARE(viewsOf(app.model).size(), 1);
    }

    void thereAreAtMostThirtyTwoViews() {
        QTemporaryDir files;
        App app(load(graphOf(panoramaFile(files.filePath("a.png")))));
        for (int i = 1; i < fugue::panorama::kMaxViews; ++i)
            QVERIFY(app.model.addPanoramaView("look", i, 0));
        QVERIFY(!app.model.addPanoramaView("look", 0, 0));
        QCOMPARE(viewsOf(app.model).size(), fugue::panorama::kMaxViews);
    }

    // At the limit a click on an empty spot says so, once, for a moment, and writes nothing; below it there is no hint.
    void aClickOnAnEmptySpotAtTheLimitSaysAtMostThirtyTwoViews() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        for (int i = 1; i < fugue::panorama::kMaxViews - 1; ++i)
            QVERIFY(r.app.model.addPanoramaView("look", i, 0));
        r.app.model.select({"look"});
        QQuickItem *map = nullptr;
        QTRY_VERIFY((map = r.byName("panoramaMap")) && map->width() > 100);
        QQuickItem *hint = r.byName("panoramaHint");
        QVERIFY(hint);
        QVERIFY(!hint->isVisible());
        const auto click = [&](double u, double v) { QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(map, u * map->width(), v * map->height())); };
        click(0.1, 0.9); // the 32nd view
        QTRY_COMPARE(viewsOf(r.app.model).size(), fugue::panorama::kMaxViews);
        QVERIFY(!hint->isVisible());
        const int steps = r.steps();
        click(0.3, 0.1); // the other pole: no frame there
        QTRY_VERIFY(hint->isVisible());
        QCOMPARE(hint->property("text").toString(), QString("At most 32 views"));
        QCOMPARE(viewsOf(r.app.model).size(), fugue::panorama::kMaxViews);
        QCOMPARE(r.steps(), steps);
        QTRY_VERIFY_WITH_TIMEOUT(!hint->isVisible(), 5000); // it goes by itself
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The face says how many pixels the selected view comes out at: `size` in Fixed mode, the panorama's own detail in Match mode.
    void theFaceShowsTheSizeOfTheSelectedView() {
        QTemporaryDir files;
        const auto sizeOf = [&](const QString &inputs, const QString &expected) {
            RunApp r(graphOf(panoramaFile(files.filePath("a.png")), inputs));
            QVERIFY(r.app.open());
            r.app.window->resize(1000, 700);
            r.app.model.select({"look"});
            QQuickItem *text = nullptr;
            QTRY_VERIFY((text = r.byName("panoramaSize")) != nullptr);
            QTRY_COMPARE(text->property("text").toString(), expected);
            QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
        };
        sizeOf({}, "1024 px");
        sizeOf(R"("size": 640)", "640 px");
        sizeOf(R"("size_mode": "Match the panorama")", "120 px"); // 24 mm on 512 px: 1.5 * 512 / 2 pi = 122, to a multiple of 8
    }

    void linkedOrBrokenViewsCannotBeEdited() {
        QTemporaryDir files;
        {
            App app(load(graphOf(panoramaFile(files.filePath("a.png")), R"("views": {"from": "load.image"})")));
            QVERIFY(!app.model.panoramaViews("look").value("editable").toBool());
            QVERIFY(!app.model.setPanoramaCamera("look", {{"yaw", 3}}));
            QVERIFY(!app.model.addPanoramaView("look", 0, 0));
            QCOMPARE(app.model.undoStack()->count(), 0);
        }
        App broken(load(graphOf(panoramaFile(files.filePath("a.png")), R"("views": "[]")")));
        const QVariantMap now = broken.model.panoramaViews("look");
        QVERIFY(!now.value("editable").toBool());
        QVERIFY(now.value("problem").toString().contains("no view"));
        QVERIFY(!broken.model.addPanoramaView("look", 0, 0));
    }

    // The face in the window: the map's clicks, drags and wheel and the live view's drag and wheel write through the model, one undo step each.
    void theMapAddsPicksMovesAndZoomsInOneStepEach() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = r.byName("panoramaView")) && face->width() > 100);
        // No GPU in the software scene graph: the face says so, and does the rest.
        if (r.app.window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software) {
            QQuickItem *status = r.byName("panoramaStatus");
            QVERIFY(status && status->isVisible());
            QCOMPARE(status->property("text").toString(), QString("The 360 view needs a GPU."));
            QVERIFY(!r.byName("panoramaLook")->isVisible());
        }
        QVERIFY(!r.byName("panoramaAdd")); // no Add view button, no chips
        QVERIFY(!r.byName("panoramaChip0"));
        QQuickItem *map = r.byName("panoramaMap");
        QVERIFY(map);
        QCOMPARE(map->width(), 2 * map->height()); // the panorama is 2:1
        const auto at = [&](double u, double v) { return r.scene(map, u * map->width(), v * map->height()); };
        const auto view = [&](int i) { return viewsOf(r.app.model).at(i).toObject(); };

        // A click on an empty spot adds a view centred there (yaw from the click's x, pitch from its height), and picks it.
        QVERIFY(!r.byName("panoramaRemove")->isVisible()); // one view stays: no x
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, at(0.8, 0.3));
        QTRY_COMPARE(viewsOf(r.app.model).size(), 2);
        QCOMPARE(r.steps(), 1);
        QCOMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 1);
        QVERIFY2(qAbs(view(1).value("yaw").toDouble() - 108) < 1.0, qPrintable(QString::number(view(1).value("yaw").toDouble())));
        QVERIFY2(qAbs(view(1).value("pitch").toDouble() - 36) < 1.0, qPrintable(QString::number(view(1).value("pitch").toDouble())));
        QCOMPARE(view(0).value("yaw").toDouble(), 0.0); // the first view never changed

        // A click on an outline picks that view, one step; on the picked one nothing is written.
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, at(0.5, 0.5));
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(r.steps(), 2);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, at(0.5, 0.5));
        QCOMPARE(r.steps(), 2);

        // A drag on the picked outline moves its centre (the pointer's 0.1 of the width is 36 degrees): one step, none for a click.
        r.app.drag(Qt::LeftButton, at(0.5, 0.5), at(0.6, 0.5));
        QTRY_COMPARE(r.steps(), 3);
        QVERIFY2(qAbs(view(0).value("yaw").toDouble() - 36) < 2.0, qPrintable(QString::number(view(0).value("yaw").toDouble())));
        QCOMPARE(view(0).value("pitch").toDouble(), 0.0);
        QCOMPARE(view(1).value("yaw").toDouble(), view(1).value("yaw").toDouble());

        // A drag on another outline moves that view and picks it, in one step.
        r.app.drag(Qt::LeftButton, at(0.8, 0.3), at(0.7, 0.35));
        QTRY_COMPARE(r.steps(), 4);
        QCOMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 1);
        QVERIFY2(qAbs(view(1).value("yaw").toDouble() - 72) < 2.0, qPrintable(QString::number(view(1).value("yaw").toDouble())));
        QVERIFY2(qAbs(view(1).value("pitch").toDouble() - 27) < 2.0, qPrintable(QString::number(view(1).value("pitch").toDouble())));
        QVERIFY2(qAbs(view(0).value("yaw").toDouble() - 36) < 2.0, "the other view stays");

        // The wheel over an outline: a run of notches is one step after a pause, on that view, whichever was picked.
        const auto wheel = [&](const QPoint &where, int notches) {
            for (int i = 0; i < notches; ++i) {
                QWheelEvent event(where, r.app.window->mapToGlobal(where), QPoint(), QPoint(0, 120), Qt::NoButton, {}, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(r.app.window, &event);
                QTest::qWait(30);
            }
        };
        wheel(at(0.6, 0.5), 3); // view 1 (index 0) is under (0.6, 0.5); view 2 is the picked one
        QTRY_COMPARE_WITH_TIMEOUT(r.steps(), 5, 3000);
        QVERIFY(qAbs(view(0).value("focal").toDouble() - 24 * std::pow(1.1, 3)) < 0.2);
        QCOMPARE(view(1).value("focal").toDouble(), 24.0);
        QCOMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);

        // The live view below the map: a drag looks around (the picture follows the pointer), a click writes nothing.
        QQuickItem *pointer = r.byName("panoramaPointer");
        QVERIFY(pointer);
        const QPoint from = r.centre(pointer);
        const double yaw = view(0).value("yaw").toDouble();
        r.app.drag(Qt::LeftButton, from, from + QPoint(40, 0));
        QTRY_COMPARE(r.steps(), 6);
        QVERIFY(view(0).value("yaw").toDouble() < yaw - 3);
        r.app.drag(Qt::LeftButton, from, from + QPoint(1, 1));
        QCOMPARE(r.steps(), 6);

        // Delete removes the picked view, and the x on its outline too; the last one stays.
        QTest::keyClick(r.app.window, Qt::Key_Delete);
        QTRY_COMPARE(viewsOf(r.app.model).size(), 1);
        QCOMPARE(r.steps(), 7);
        QTest::keyClick(r.app.window, Qt::Key_Delete);
        QCOMPARE(viewsOf(r.app.model).size(), 1);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, at(0.1, 0.8));
        QTRY_COMPARE(viewsOf(r.app.model).size(), 2);
        QQuickItem *remove = r.byName("panoramaRemove");
        QTRY_VERIFY(remove->isVisible());
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(remove));
        QTRY_COMPARE(viewsOf(r.app.model).size(), 1);
        QCOMPARE(r.steps(), 9);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // An outline across the 0/360 edge is picked from both sides of it.
    void aViewOverTheEdgeIsPickedOnBothSides() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        QVERIFY(r.app.model.addPanoramaView("look", 90, 0));
        QVERIFY(r.app.model.setPanoramaCamera("look", {{"yaw", 180}}, 0));
        QVERIFY(r.app.model.selectPanoramaView("look", 1));
        r.app.model.select({"look"});
        QQuickItem *map = nullptr;
        QTRY_VERIFY((map = r.byName("panoramaMap")) && map->width() > 100);
        const int base = r.steps();
        const auto clickAt = [&](double u) { QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(map, u * map->width(), 0.5 * map->height())); };
        clickAt(0.02); // view 1 looks at yaw 180: its frame spans u 0.9 to 1 and on from 0 to 0.1
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(r.steps(), base + 1);
        QVERIFY(r.app.model.selectPanoramaView("look", 1));
        clickAt(0.98);
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QCOMPARE(r.steps(), base + 3);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A wheel run or a key run waits half a second to be announced; whatever else happens in that time announces it first, so no zoom is
    // lost: a click on the map (an add, a pick), the shape, the x, and a write from elsewhere (an undo, an agent, another window).
    void aRunNotAnnouncedYetIsKeptByWhatComesNext() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *pointer = nullptr;
        QQuickItem *map = nullptr;
        QTRY_VERIFY((pointer = r.byName("panoramaPointer")) && pointer->width() > 100);
        QVERIFY((map = r.byName("panoramaMap")));
        const auto zoom = [&](int notches) {
            const QPointF at = pointer->mapToScene(QPointF(pointer->width() / 2, pointer->height() / 2));
            for (int i = 0; i < notches; ++i) {
                QWheelEvent wheel(at, r.app.window->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton, {}, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(r.app.window, &wheel);
                QTest::qWait(20);
            }
        };
        const auto clickMap = [&](double u, double v) { QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.scene(map, u * map->width(), v * map->height())); };
        const auto focalOf = [&](int view) { return viewsOf(r.app.model).at(view).toObject().value("focal").toDouble(); };

        // A click on an empty spot straight after a zoom: the zoom is the first view's, and the new view has it too.
        zoom(3);
        clickMap(0.8, 0.3);
        QTRY_COMPARE(viewsOf(r.app.model).size(), 2);
        QVERIFY2(qAbs(focalOf(0) - 24 * std::pow(1.1, 3)) < 0.2, qPrintable(QString::number(focalOf(0))));
        QVERIFY2(qAbs(focalOf(1) - focalOf(0)) < 0.01, qPrintable(QString::number(focalOf(1))));
        QCOMPARE(r.steps(), 2);

        // A pick straight after a zoom of the second view: the zoom is written before the first view is shown.
        zoom(2);
        clickMap(0.5, 0.5);
        QTRY_COMPARE(r.app.model.panoramaViews("look").value("selected").toInt(), 0);
        QVERIFY2(qAbs(focalOf(1) - 24 * std::pow(1.1, 5)) < 0.3, qPrintable(QString::number(focalOf(1))));
        QCOMPARE(r.steps(), 4);

        // A write from elsewhere keeps the pending zoom, on top of itself.
        zoom(2);
        QVERIFY(r.app.model.setPanoramaAspect("look", "16:9"));
        QTRY_VERIFY2(qAbs(focalOf(0) - 24 * std::pow(1.1, 5)) < 0.3, qPrintable(QString::number(focalOf(0))));
        QCOMPARE(viewsOf(r.app.model).at(0).toObject().value("aspect").toString(), QString("16:9"));
        QCOMPARE(r.steps(), 6);

        // The x straight after a zoom: the zoom is written, then the view goes.
        QVERIFY(r.app.model.selectPanoramaView("look", 1));
        const int steps = r.steps();
        zoom(2);
        QQuickItem *remove = r.byName("panoramaRemove");
        QTRY_VERIFY(remove->isVisible());
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(remove));
        QTRY_COMPARE(viewsOf(r.app.model).size(), 1);
        QCOMPARE(r.steps(), steps + 2);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Open, Copy and Save Image act on the view the node made (the selected one) once it ran, not on the panorama its slot shows.
    void theImageActionsTakeTheSelectedViewOnceItRan() {
        QTemporaryDir files;
        const QString panorama = panoramaFile(files.filePath("a.png"));
        RunApp r(graphOf(panorama));
        QVERIFY(r.app.open());
        QCOMPARE(r.runs->imageFile("look"), panorama); // before a run: the picture it looks into
        QVERIFY(r.app.model.addPanoramaView("look", 90, 0));
        QVERIFY(r.app.model.setPanoramaAspect("look", "1:1"));
        QVERIFY(r.app.model.selectPanoramaView("look", 0));
        r.run();
        const QString first = r.runs->imageFile("look");
        QVERIFY(first != panorama && QFileInfo(first).isFile());
        QCOMPARE(QImage(first).size(), QSize(1024, 683)); // view 1 is 3:2
        QVERIFY(r.app.model.selectPanoramaView("look", 1));
        const QString second = r.runs->imageFile("look");
        QVERIFY(second != first && second != panorama);
        QCOMPARE(QImage(second).size(), QSize(1024, 1024)); // view 2 is 1:1
        // The face keeps looking into the panorama (a view shown as the panorama is a flat picture, warped), run or not.
        QCOMPARE(r.runs->panoramaSource("look"), panorama);
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *face = nullptr;
        QTRY_VERIFY((face = r.byName("panoramaView")) && face->width() > 10);
        // The file is looked up again whenever the card's picture changes (a run does): then too it is the panorama, not the view.
        QUrl again;
        QVERIFY(QMetaObject::invokeMethod(face, "fileFor", Q_RETURN_ARG(QUrl, again), Q_ARG(QUrl, face->property("thumbnail").toUrl())));
        QCOMPARE(again.toLocalFile(), panorama);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The focal length field takes a number; letters are not one and change nothing (they were read as 0, which holds to 10 mm).
    void theFocalFieldIgnoresWhatIsNotANumber() {
        QTemporaryDir files;
        RunApp r(graphOf(panoramaFile(files.filePath("a.png"))));
        QVERIFY(r.app.open());
        r.app.window->resize(1000, 700);
        r.app.model.select({"look"});
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = r.byName("panoramaFocal")) && field->width() > 10);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(field));
        QTRY_VERIFY(field->hasActiveFocus());
        for (const char letter : QByteArray("abc"))
            QTest::keyClick(r.app.window, letter);
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QCOMPARE(r.steps(), 0);
        QCOMPARE(viewsOf(r.app.model).first().toObject().value("focal").toDouble(), 24.0);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, r.centre(field));
        QTRY_VERIFY(field->hasActiveFocus());
        for (const char digit : QByteArray("50"))
            QTest::keyClick(r.app.window, digit);
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(viewsOf(r.app.model).first().toObject().value("focal").toDouble(), 50.0);
        QCOMPARE(r.steps(), 1);
    }
};

QTEST_MAIN(TestCanvasPanorama)
#include "test_canvas_panorama.moc"
