// The room a node may need (spec 4.5): its card plus the largest picture a run can put on it, so a Frame fitted to it never changes
// size while a run goes on; Tidy fits to it; and the layout check says what does not.

#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QQuickStyle>
#include <QUndoStack>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "canvas_app.h"
#include "../readme_shot.h"
#include "engine/document.h"
#include "engine/node_picture.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

// A picture to put on a node: a square gradient with a frame, so it reads as a picture and shows where its edge is.
QUrl square(const QString &folder, const QString &name, const QColor &color) {
    QImage image(512, 512, QImage::Format_RGB32);
    QPainter painter(&image);
    painter.fillRect(image.rect(), color);
    painter.setPen(QPen(Qt::white, 12));
    painter.drawRect(image.rect().adjusted(6, 6, -6, -6));
    painter.drawLine(0, 0, 512, 512);
    painter.end();
    image.save(folder + "/" + name);
    return QUrl::fromLocalFile(folder + "/" + name);
}

Document document(const QByteArray &json) {
    const Result<Document> loaded = Document::load(json);
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// A Text that feeds a Sampler, a Decode and a Save Image, in a Frame that holds the lot with no room to spare below.
QByteArray workflow(const QString &frame) {
    return QStringLiteral(R"({
  "fugue": 1,
  "graph": {"nodes": {
    "text": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a fox"}},
    "sample": {"type": "fugue/sampler", "version": "1.0.0", "inputs": {}},
    "decode": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"latent": {"from": "sample.latent"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "decode.image"}}}
  }},
  "layout": {"nodes": {"text": {"pos": [0, 0]}, "sample": {"pos": [400, 0]}, "decode": {"pos": [800, 0]}, "save": {"pos": [1200, 0]}},
             "frames": [%1]}
})")
        .arg(frame)
        .toUtf8();
}

QRectF frameRect(const CanvasModel &canvas, int index = 0) {
    const QJsonArray r = canvas.document().layout.value("frames").toArray().at(index).toObject().value("rect").toArray();
    return QRectF(r[0].toDouble(), r[1].toDouble(), r[2].toDouble(), r[3].toDouble());
}

QStringList codes(const CanvasModel &canvas) {
    QStringList codes;
    for (const CanvasModel::LayoutProblem &problem : canvas.layoutProblems())
        codes << problem.code + QLatin1Char(':') + problem.frame + QLatin1Char(':') + problem.node + QLatin1Char(':') + problem.other;
    return codes;
}

} // namespace

class TestCanvasReserve : public QObject {
    Q_OBJECT

    Registry m_registry;

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material"); // as main() does
        nodes::addBuiltinNodeTypes(m_registry);
    }

    // A node that makes no picture and previews none keeps its card; one that shows its picture reserves the square a result may be.
    void aNodeReservesTheLargestPictureItsRunsCanShow() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow("")));
        const qreal footer = canvas.unit() * 3; // the band a run gives any node (#758)
        QCOMPARE(canvas.reservedRect("text").height(), canvas.nodeRect("text").height() + footer);
        for (const char *id : {"sample", "decode", "save"}) {
            const QRectF card = canvas.nodeRect(id), room = canvas.reservedRect(id);
            QCOMPARE(room.topLeft(), card.topLeft());
            QCOMPARE(room.width(), card.width());
            QVERIFY2(room.height() > card.height() + card.width() * 0.4, id);
        }
        // What the card really becomes with the largest picture, and with a smaller one: the reservation holds both and does not move.
        for (const char *id : {"sample", "decode", "save"}) {
            const QRectF room = canvas.reservedRect(id);
            canvas.setRunState(id, {{"state", "cached"}, {"thumbnail", "file:///x.png"}, {"thumbnailAspect", 1.0}});
            QCOMPARE(canvas.nodeRect(id).height() + footer, room.height());
            QCOMPARE(canvas.reservedRect(id), room);
            canvas.setRunState(id, {{"state", "cached"}, {"thumbnail", "file:///x.png"}, {"thumbnailAspect", 0.5}});
            QVERIFY(canvas.nodeRect(id).height() < room.height());
            QCOMPARE(canvas.reservedRect(id), room);
            canvas.setRunState(id, {{"state", "stale"}}); // the result is dropped
            QCOMPARE(canvas.reservedRect(id), room);
        }
    }

    // A picture the mode hides still gets a live preview, drawn under the card a gap clear (LiveFrame.qml): that is reserved too, and a node
    // told to hide its picture shows no preview, so reserves none.
    void aHiddenPictureStillReservesItsLivePreview() {
        CanvasModel canvas(&m_registry);
        canvas.setDocument(document(workflow("")));
        canvas.setPictureMode(PictureMode::Sinks); // Sampler's picture is hidden; Decode's (a result) too; Save Image's stays
        const QRectF card = canvas.nodeRect("sample"), room = canvas.reservedRect("sample");
        QCOMPARE(room.height(), card.height() + canvas.unit() * 3 + qRound(canvas.unit()) + card.width());
        // (The layout's own word: the menu offers Hide only to a node that has a picture slot, which a Sampler has not.)
        QByteArray json = workflow("");
        json.replace(R"("sample": {"pos": [400, 0]})", R"("sample": {"pos": [400, 0], "picture": "hide"})");
        canvas.setDocument(document(json));
        canvas.setPictureMode(PictureMode::Sinks);
        QCOMPARE(canvas.reservedRect("sample").height(), canvas.nodeRect("sample").height() + canvas.unit() * 3);
    }

    // The check names the Frame and the node it does not hold, the stored rectangle is never touched by asking, and Tidy leaves a layout
    // the check accepts.
    void theCheckFlagsAFrameThatDoesNotHoldAPictureAndTidyFixesIt() {
        CanvasModel canvas(&m_registry);
        QByteArray json = workflow(R"({"id": "all", "title": "All", "rect": [-40, -40, 1700, 300], "nodes": []})");
        json.replace(R"("text": {"pos": [0, 0]})", R"("text": {"pos": [-900, 0]})"); // a Text outside: a Frame that holds a node Tidy leaves is not rebuilt
        canvas.setDocument(document(json));
        const QRectF stored = frameRect(canvas);
        const QStringList flagged = codes(canvas);
        QVERIFY2(flagged.contains("frame_too_small:all:sample:"), qPrintable(flagged.join(' ')));
        QVERIFY(flagged.contains("frame_too_small:all:decode:"));
        QVERIFY(flagged.contains("frame_too_small:all:save:"));
        QVERIFY(!flagged.contains("frame_too_small:all:text:")); // not in the Frame
        QCOMPARE(frameRect(canvas), stored);
        QVERIFY(!canvas.undoStack()->count());
        for (const CanvasModel::LayoutProblem &problem : canvas.layoutProblems())
            if (problem.code == QLatin1String("frame_too_small"))
                QVERIFY(problem.need.contains(canvas.reservedRect(problem.node))); // `need` is a rectangle that would hold it

        canvas.select({"sample", "decode", "save"});
        QVERIFY(canvas.tidySelection());
        const QRectF fitted = frameRect(canvas);
        for (const char *id : {"sample", "decode", "save"})
            QVERIFY2(fitted.contains(canvas.reservedRect(id)), id);
        QVERIFY2(codes(canvas).isEmpty(), qPrintable(codes(canvas).join(' ')));
        // The same fit with the result in: nothing changes with a run.
        const QRectF before = fitted;
        canvas.setRunState("decode", {{"state", "cached"}, {"thumbnail", "file:///x.png"}, {"thumbnailAspect", 1.0}});
        canvas.setRunState("sample", {{"state", "running"}, {"liveFrame", "file:///y.png"}, {"liveAspect", 1.0}});
        QCOMPARE(frameRect(canvas), before);
        QVERIFY(codes(canvas).isEmpty());
        QVERIFY(!canvas.tidySelection()); // and Tidy again moves nothing
    }

    // A node under another that the upper one's picture would cover is a fault of the layout, a node beside it is not.
    void theCheckFlagsNodesThatAPictureWouldCover() {
        CanvasModel canvas(&m_registry);
        QByteArray json = workflow("");
        json.replace(R"("save": {"pos": [1200, 0]})", R"("save": {"pos": [800, 260]})"); // Save Image right under Decode
        canvas.setDocument(document(json));
        QStringList flagged = codes(canvas);
        QVERIFY2(flagged.contains("nodes_overlap::decode:save"), qPrintable(flagged.join(' ')));
        QVERIFY(!canvas.nodeRect("decode").intersects(canvas.nodeRect("save"))); // they do not overlap as drawn now
        canvas.select({"decode", "save"});
        QVERIFY(canvas.tidySelection());
        QVERIFY2(codes(canvas).isEmpty(), qPrintable(codes(canvas).join(' ')));
    }

    // Not a check: the pictures that show a bundled template's frames holding their nodes' largest pictures, in the real window
    // (offscreen, the dark look), at rest and with a result on each node that can show one. Skips unless FUGUE_SHOT_DIR names a folder.
    void picturesOfTheMingFramesHoldingTheirPictures() {
        const QString folder = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (folder.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the pictures");
        QFile file(QFINDTESTDATA("../../templates/ming-image-02-design/workflow.fugue"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        canvas_test::App app(canvas_test::load(file.readAll()), {}, canvas_test::Look{{}, 8, QStringLiteral("compact")});
        QVERIFY(app.open());
        app.window->resize(2800, 1000);
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        QTest::qWait(300);
        const auto shoot = [&](const QString &name) {
            app.model.select({});
            app.model.requestFit();
            QTest::qWait(800);
            QVERIFY(readme_shot::graphOnly(app.window, app.canvas, 28).save(folder + "/" + name));
        };
        QDir().mkpath(folder);
        const QString pictures = app.dir.path();
        QVERIFY2(codes(app.model).isEmpty(), qPrintable(codes(app.model).join(' ')));
        shoot("1-at-rest.png");
        // A result on Decode, Upscale 2x and Save Image, and the Sampler's live preview in its card (a picture a run shows as it goes),
        // each the largest a picture can be (a square).
        const auto result = [&](const QString &node, const QColor &color) {
            app.model.setRunState(node, {{"state", "cached"}, {"thumbnail", square(pictures, node + ".png", color)},
                                         {"thumbnailAspect", 1.0}, {"thumbnailSize", QSizeF(512, 512)}});
        };
        app.model.setRunState("sample", {{"state", "running"}, {"thumbnail", square(pictures, "sample.png", QColor("#4a6b8a"))},
                                         {"thumbnailAspect", 1.0}, {"thumbnailSize", QSizeF(512, 512)}});
        result("decode", QColor("#7a5a3a"));
        result("restore", QColor("#3a7a5a"));
        result("save", QColor("#7a3a5a"));
        QVERIFY2(codes(app.model).isEmpty(), qPrintable(codes(app.model).join(' ')));
        shoot("2-pictures-in-the-cards.png");
        // The pictures hidden by the mode (Sinks and inputs only): the Sampler's and Decode's live previews are drawn under their cards.
        // (A run shows no result on a node whose picture the mode hides, so Upscale 2x's and Decode's results go.)
        app.model.setPictureMode(PictureMode::Sinks);
        app.model.setRunState("restore", {{"state", "stale"}});
        for (const QString &node : {QStringLiteral("sample"), QStringLiteral("decode")})
            app.model.setRunState(node, {{"state", "running"}, {"liveFrame", square(pictures, node + "-live.png", QColor("#8a6b4a")).toString()},
                                         {"liveAspect", 1.0}});
        QVERIFY2(codes(app.model).isEmpty(), qPrintable(codes(app.model).join(' ')));
        shoot("3-live-previews-under-the-cards.png");
    }
};

QTEST_MAIN(TestCanvasReserve)
#include "test_canvas_reserve.moc"
