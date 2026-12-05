// Dropping a node on a wire wires it in between (#949; canvas/canvas_splice.cpp, canvas_gesture.h), with a
// CanvasModel and no window: which wire a node fits, what the drop does, the one undo step and the refusals.
// FUGUE_SHOT_DIR=<folder> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>] takes the window pictures of the
// lit wire (skipped otherwise).

#include <QJsonArray>
#include <QQuickStyle>
#include <QStyleHints>
#include <QtTest>
#include <QUndoStack>

#include "canvas/canvas_gesture.h"
#include "canvas/canvas_model.h"
#include "canvas_app.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "window_grab.h"

using namespace fugue;
using canvas_test::App;
using canvas_test::Look;

namespace {

// load -> blur -> save along the top; a free Crop, a free Invert and a Text well below.
const char *graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "load": {"type": "fugue/load-image", "version": "1.3.0", "inputs": {}},
    "blur": {"type": "fugue/blur", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}},
    "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"image": {"from": "blur.image"}}},
    "crop": {"type": "fugue/crop", "version": "1.1.0", "inputs": {}},
    "invert": {"type": "fugue/invert", "version": "1.0.0", "inputs": {}},
    "text": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "snow"}}
  }},
  "layout": {"nodes": {"load": {"pos": [0, 0]}, "blur": {"pos": [900, 0]}, "save": {"pos": [1800, 0]},
                       "crop": {"pos": [0, 900]}, "invert": {"pos": [500, 900]}, "text": {"pos": [1000, 900]}}}
})";

Document load(const char *json) {
    const Result<Document> loaded = Document::load(QByteArray(json));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

struct Fixture {
    Registry registry;
    CanvasModel canvas{&registry};
    CanvasGesture &g;

    Fixture() : g(*canvas.gesture()) {
        nodes::addBuiltinNodeTypes(registry);
        canvas.setDocument(load(graph));
        g.setNavigation("legacy");
        g.setZoom(1);
        g.setTier(0);
        g.setFrameBand(canvas.headerHeight());
    }

    // The middle of the wire into `node.input`.
    QPointF onWire(const QString &node, const QString &input, int item = -1) const {
        const LinkList *links = canvas.links();
        const QHash<int, QByteArray> roles = links->roleNames();
        for (int i = 0; i < links->rowCount(); ++i) {
            QVariantMap values;
            for (auto it = roles.begin(); it != roles.end(); ++it)
                values.insert(QString::fromUtf8(it.value()), links->data(links->index(i, 0), it.key()));
            if (values.value("toNode") == node && values.value("toPort") == input && (item < 0 || values.value("item") == item))
                return {(values.value("x1").toReal() + values.value("x2").toReal()) / 2,
                        (values.value("y1").toReal() + values.value("y2").toReal()) / 2};
        }
        qFatal("no wire into %s.%s", qPrintable(node), qPrintable(input));
        return {};
    }
    // Where a node's top left goes for its box to be centred on the point.
    QPointF around(const QString &node, const QPointF &point) const {
        const QRectF box = canvas.nodeRect(node);
        return point - QPointF(box.width() / 2, box.height() / 2);
    }
    QPointF title(const QString &node) const {
        const QRectF r = canvas.nodeRect(node);
        return {r.center().x(), r.top() + canvas.headerHeight() / 2};
    }
    // Presses the node's title and drags it until its box is centred on `point`; returns the pointer.
    QPointF dragOnto(const QString &node, const QPointF &point, int held = Qt::NoModifier, int pressed = Qt::NoModifier) {
        const QPointF from = title(node);
        const QPointF to = from + around(node, point) - canvas.nodeRect(node).topLeft();
        g.press(from, from, Qt::LeftButton, pressed, 10, false);
        g.move(to, to, 10, held);
        return to;
    }
    void drop(const QPointF &at, int held = Qt::NoModifier) { g.release(at, at, Qt::LeftButton, held, 10); }
    QString source(const QString &node, const QString &input) const {
        const InputValue value = canvas.document().graph.nodes.value(node).inputs.value(input);
        return value.kind() == InputValue::Kind::Link ? value.from().node + '.' + value.from().port : QString();
    }
    int steps() const { return canvas.undoStack()->count(); }
};

} // namespace

class TestCanvasSplice : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void aDraggedNodeGoesIn() {
        Fixture f;
        const QPointF was = f.canvas.position("crop");
        const QPointF at = f.dragOnto("crop", f.onWire("blur", "image"));
        QCOMPARE(f.g.spliceAt().value("toNode").toString(), QString("blur"));
        QCOMPARE(f.g.spliceAt().value("input").toString(), QString("image"));
        QCOMPARE(f.g.spliceAt().value("output").toString(), QString("image"));
        const QPointF dropped = f.canvas.position("crop");
        f.drop(at);
        QVERIFY(f.g.spliceAt().isEmpty());
        QCOMPARE(f.source("crop", "image"), QString("load.image"));
        QCOMPARE(f.source("blur", "image"), QString("crop.image"));
        QCOMPARE(f.source("save", "image"), QString("blur.image"));
        QCOMPARE(f.canvas.position("crop"), dropped);
        // One step takes back the wires and the move.
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.canvas.undoStack()->undoText(), QString("Insert node"));
        f.canvas.undoStack()->undo();
        QCOMPARE(f.source("blur", "image"), QString("load.image"));
        QCOMPARE(f.source("crop", "image"), QString());
        QCOMPARE(f.canvas.position("crop"), was);
    }

    // Two nodes level with each other: the wire between them has no height.
    void aLevelWire() {
        Fixture f;
        Document document = f.canvas.document();
        document.graph.nodes.remove("save");
        document.graph.nodes.insert("preview", document.graph.nodes.value("blur"));
        document.graph.nodes["preview"].inputs.insert("image", InputValue::link({"blur", "image"}));
        QJsonObject layout = document.layout.value("nodes").toObject();
        layout.insert("preview", QJsonObject{{"pos", QJsonArray{1800, 0}}});
        document.layout.insert("nodes", layout);
        f.canvas.setDocument(document);
        const QPointF level = f.onWire("preview", "image");
        QCOMPARE(f.canvas.spliceTypeAt("fugue/crop", level.x(), level.y() - 40).value("toNode").toString(), QString("preview"));
    }

    void altTurnsItOff() {
        Fixture f;
        const QPointF at = f.dragOnto("crop", f.onWire("blur", "image"), Qt::AltModifier);
        QVERIFY(f.g.spliceAt().isEmpty());
        f.g.altChanged(false); // let go with a still pointer: lit again
        QVERIFY(!f.g.spliceAt().isEmpty());
        f.g.altChanged(true);
        QVERIFY(f.g.spliceAt().isEmpty());
        f.drop(at, Qt::AltModifier);
        QCOMPARE(f.source("blur", "image"), QString("load.image"));
        QCOMPARE(f.source("crop", "image"), QString());
        QCOMPARE(f.canvas.undoStack()->undoText(), QString("Move"));
    }

    // Alt at the press clones; released during the drag, the clone goes into the wire.
    void aCloneGoesInOnceAltIsLetGo() {
        Fixture f;
        const int nodes = int(f.canvas.document().graph.nodes.size());
        const QPointF was = f.canvas.position("crop");
        const QPointF at = f.dragOnto("crop", f.onWire("blur", "image"), Qt::NoModifier, Qt::AltModifier);
        QVERIFY(!f.g.spliceAt().isEmpty());
        f.drop(at);
        QCOMPARE(f.canvas.document().graph.nodes.size(), nodes + 1);
        QCOMPARE(f.canvas.position("crop"), was);
        QVERIFY(f.source("blur", "image") != QString("load.image"));
        QCOMPARE(f.source("crop", "image"), QString());
        QCOMPARE(f.steps(), 1);
        f.canvas.undoStack()->undo();
        QCOMPARE(f.canvas.document().graph.nodes.size(), nodes);
        QCOMPARE(f.source("blur", "image"), QString("load.image"));
    }

    void aLostPointerAndSeveralNodesPlainDrop() {
        Fixture f;
        f.dragOnto("crop", f.onWire("blur", "image"));
        f.g.cancel();
        QCOMPARE(f.source("blur", "image"), QString("load.image"));

        Fixture two;
        two.canvas.select({"crop", "text"}, "replace");
        const QPointF at = two.dragOnto("crop", two.onWire("blur", "image"));
        QVERIFY(two.g.spliceAt().isEmpty());
        two.drop(at);
        QCOMPARE(two.source("blur", "image"), QString("load.image"));
    }

    void whatDoesNotFit() {
        Fixture f;
        const auto fits = [&f](const QString &node, const QString &into) {
            f.canvas.beginMove(node);
            const QPointF by = f.around(node, f.onWire(into, "image")) - f.canvas.position(node);
            f.canvas.moveBy(by.x(), by.y());
            const bool lit = !f.canvas.spliceForMove().isEmpty();
            f.canvas.moveBy(0, 0);
            f.canvas.endMove();
            return lit;
        };
        QVERIFY(!fits("text", "blur")); // no input or output of an image
        QVERIFY(fits("invert", "blur"));
        // A node already wired with the wire's type: on its input, then on its output.
        QVERIFY(f.canvas.connectPorts("load", "image", "invert", "image"));
        QVERIFY(!fits("invert", "save"));
        f.canvas.disconnectInput("invert", "image");
        QVERIFY(f.canvas.connectPorts("crop", "image", "invert", "image"));
        QVERIFY(!fits("crop", "blur"));
        f.canvas.disconnectInput("invert", "image");
        // A hidden or tagged wire is not there to drop on.
        f.canvas.setLinksHidden(true);
        QVERIFY(!fits("crop", "blur"));
        f.canvas.setLinksHidden(false);
        QVERIFY(fits("crop", "blur"));
    }

    // A wire of another type may stay on the node; one that would close a loop refuses.
    void partlyWiredAndLoops() {
        Fixture f;
        const QString side = f.canvas.addNode("fugue/load-image", 0, 1500);
        const QString size = f.canvas.addNode("fugue/crop-to-mask", 500, 1500);
        QVERIFY(f.canvas.connectPorts(side, "image", size, "image"));
        QVERIFY(f.canvas.connectPorts(size, "width", "crop", "width"));
        QPointF at = f.dragOnto("crop", f.onWire("blur", "image"));
        QVERIFY(!f.g.spliceAt().isEmpty());
        f.drop(at);
        QCOMPARE(f.source("crop", "width"), size + ".width");
        QCOMPARE(f.source("crop", "image"), QString("load.image"));
        QCOMPARE(f.source("blur", "image"), QString("crop.image"));

        // The width now comes from blur's picture, which would then be downstream of the node going in before blur.
        Fixture loop;
        const QString measure = loop.canvas.addNode("fugue/crop-to-mask", 500, 1500);
        QVERIFY(loop.canvas.connectPorts("blur", "image", measure, "image"));
        QVERIFY(loop.canvas.connectPorts(measure, "width", "crop", "width"));
        at = loop.dragOnto("crop", loop.onWire("blur", "image"));
        QVERIFY(loop.g.spliceAt().isEmpty());
        loop.drop(at);
        QCOMPARE(loop.source("blur", "image"), QString("load.image"));
    }

    void aNewNodeFromTheLibrary() {
        Fixture f;
        // The pointer holds it by the middle of its title bar: a little above the wire, its box lies on it.
        const QPointF at = f.onWire("save", "image") - QPointF(0, 40);
        const QVariantMap lit = f.canvas.spliceTypeAt("fugue/crop", at.x(), at.y());
        QCOMPARE(lit.value("toNode").toString(), QString("save"));
        QVERIFY(f.canvas.spliceTypeAt("fugue/text", at.x(), at.y()).isEmpty());
        QVERIFY(f.canvas.spliceTypeAt("fugue/crop", at.x(), at.y() + 600).isEmpty());
        const int nodes = int(f.canvas.document().graph.nodes.size());

        const QString id = f.canvas.addNodeOnWire("fugue/crop", at.x(), at.y());
        QCOMPARE(f.source(id, "image"), QString("blur.image"));
        QCOMPARE(f.source("save", "image"), id + ".image");
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.canvas.undoStack()->undoText(), QString("Insert node"));
        f.canvas.undoStack()->undo();
        QCOMPARE(f.canvas.document().graph.nodes.size(), nodes);
        QCOMPARE(f.source("save", "image"), QString("blur.image"));

        const QString plain = f.canvas.addNodeOnWire("fugue/crop", at.x(), at.y(), false); // Alt
        QCOMPARE(f.source(plain, "image"), QString());
        const QRectF box = f.canvas.nodeRect(plain); // the same place with or without the wire
        QVERIFY(qAbs(box.center().x() - at.x()) <= 1);
        QVERIFY(qAbs(box.top() + f.canvas.headerHeight() / 2 - at.y()) <= 1);
        QCOMPARE(f.canvas.undoStack()->undoText(), QString("Add node"));
    }

    // Only the wire dropped on; its reroute points split at the node, and its tag stays with the target.
    void otherWiresReroutesAndTags() {
        Fixture f;
        Document document = f.canvas.document();
        document.graph.nodes["text"].inputs.clear();
        document.graph.nodes.insert("other", document.graph.nodes.value("save"));
        QJsonObject layout = document.layout.value("nodes").toObject();
        layout.insert("other", QJsonObject{{"pos", QJsonArray{1800, -900}}});
        document.layout.insert("nodes", layout);
        // The new node will be "n1": an entry already there for its input is no one's.
        document.layout.insert("links", QJsonObject{{"save.image", QJsonObject{{"points", QJsonArray{"nowhere", QJsonArray{1300, 400},
                                                                                                    QJsonArray{1700, 400}}},
                                                                             {"tag", true}}}});
        f.canvas.setDocument(document);
        const QPointF between(1500, 400);
        // A tagged link at rest is a stub, not a wire: nothing to drop on.
        QVERIFY(f.canvas.spliceTypeAt("fugue/invert", between.x(), between.y()).value("toNode").toString() != QString("save"));
        f.canvas.setShowTagged(true);
        QCOMPARE(f.canvas.spliceTypeAt("fugue/invert", between.x(), between.y()).value("segment").toInt(), 1);
        const QString id = f.canvas.addNodeOnWire("fugue/invert", between.x(), between.y());
        QCOMPARE(f.source("save", "image"), id + ".image");
        QCOMPARE(f.source("other", "image"), QString("blur.image"));
        const QJsonObject links = f.canvas.document().layout.value("links").toObject();
        QCOMPARE(links.value(id + ".image").toObject().value("points").toArray(), (QJsonArray{QJsonArray{1300, 400}}));
        QCOMPARE(links.value("save.image").toObject().value("points").toArray(), (QJsonArray{QJsonArray{1700, 400}}));
        QVERIFY(links.value("save.image").toObject().value("tag").toBool());
        QVERIFY(!links.value(id + ".image").toObject().contains("tag"));
    }

    // An entry the file holds for the node's unlinked input is not taken by the link the insert makes.
    void aStaleEntryIsNotInherited() {
        Fixture f;
        Document document = f.canvas.document();
        document.layout.insert("links", QJsonObject{{"crop.image", QJsonObject{{"points", QJsonArray{QJsonArray{1, 2}}}, {"tag", true}}}});
        f.canvas.setDocument(document);
        f.drop(f.dragOnto("crop", f.onWire("blur", "image")));
        QCOMPARE(f.source("crop", "image"), QString("load.image"));
        QVERIFY(!f.canvas.document().layout.value("links").toObject().contains("crop.image"));
    }

    void aPinnedNodeSelectedWithItIsStillSeveral() {
        Fixture f;
        Document document = f.canvas.document();
        QJsonObject layout = document.layout.value("nodes").toObject();
        layout.insert("text", QJsonObject{{"pos", QJsonArray{1000, 900}}, {"pinned", true}});
        document.layout.insert("nodes", layout);
        f.canvas.setDocument(document);
        f.canvas.select({"crop", "text"}, "replace");
        const QPointF at = f.dragOnto("crop", f.onWire("blur", "image"));
        QVERIFY(f.g.spliceAt().isEmpty());
        f.drop(at);
        QCOMPARE(f.source("blur", "image"), QString("load.image"));
    }

    // An undo from a key ends the move: nothing stays lit.
    void anUndoMidDragPutsTheLightOut() {
        Fixture f;
        QVERIFY(f.canvas.connectPorts("text", "text", f.canvas.addNode("fugue/text-concat", 0, 2000), "a"));
        f.dragOnto("crop", f.onWire("blur", "image"));
        QVERIFY(!f.g.spliceAt().isEmpty());
        f.canvas.undo();
        QVERIFY(f.g.spliceAt().isEmpty());
    }

    // A wire into a list input's item: that item alone now comes through the node.
    void anItemOfAList() {
        Fixture f;
        const QString grid = f.canvas.addNode("fugue/image-grid", 900, 1500);
        QVERIFY(f.canvas.connectPorts("load", "image", grid, "images"));
        QVERIFY(f.canvas.connectPorts("blur", "image", grid, "images"));
        const QPointF at = f.dragOnto("invert", f.onWire(grid, "images", 1));
        QCOMPARE(f.g.spliceAt().value("item").toInt(), 1);
        f.drop(at);
        const InputValue images = f.canvas.document().graph.nodes.value(grid).inputs.value("images");
        QCOMPARE(images.items().size(), 2);
        QCOMPARE(images.items().at(0).from().node, QString("load"));
        QCOMPARE(images.items().at(1).from().node, QString("invert"));
        QCOMPARE(f.source("invert", "image"), QString("blur.image"));
    }

    // The real window: a row dragged out of the node library lights the wire and goes in; with Alt held it is only added.
    void aDragOutOfTheNodeLibrary() {
        App app(load(graph));
        QVERIFY(app.open());
        app.window->resize(1400, 800);
        app.commands.run("panel.nodes");
        QQuickItem *root = app.window->contentItem();
        QTRY_VERIFY(canvas_test::item(root, "nodeLibraryList"));
        app.nodeLibrary.setQuery("Resize to Megapixels");
        QQuickItem *list = canvas_test::item(root, "nodeLibraryList");
        QObject *canvas = app.window->findChild<QObject *>("canvas");
        QQuickItem *surface = qobject_cast<QQuickItem *>(canvas);
        QVERIFY(surface);
        // The last row listed is the node (its category above it).
        QTRY_VERIFY(list->property("count").toInt() >= 2);
        QQuickItem *row = nullptr;
        QTRY_VERIFY(QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, row),
                                              Q_ARG(int, list->property("count").toInt() - 1))
                    && row);
        QTest::qWait(100);
        const QPoint from = row->mapToScene(QPointF(row->width() / 3, row->height() / 2)).toPoint();
        // A point of the picture wire into blur, in the window.
        const auto onScreen = [&] {
            const LinkList *links = app.model.links();
            const QModelIndex wire = links->index(0, 0);
            const QPointF world((links->data(wire, LinkList::X1).toReal() + links->data(wire, LinkList::X2).toReal()) / 2,
                                (links->data(wire, LinkList::Y1).toReal() + links->data(wire, LinkList::Y2).toReal()) / 2);
            // The canvas maps one way only: the view's origin and scale give the other.
            const auto toWorld = [&](qreal x) {
                QVariant point;
                QMetaObject::invokeMethod(canvas, "toWorld", Q_RETURN_ARG(QVariant, point), Q_ARG(QVariant, x), Q_ARG(QVariant, x));
                return point.toPointF();
            };
            const QPointF origin = toWorld(0);
            const qreal scale = 100 / (toWorld(100).x() - origin.x());
            return surface->mapToScene((world - origin) * scale).toPoint();
        };
        const int nodes = int(app.model.document().graph.nodes.size());
        for (const Qt::KeyboardModifiers held : {Qt::KeyboardModifiers(Qt::AltModifier), Qt::KeyboardModifiers()}) {
            const QPoint to = onScreen() - QPoint(8, 8);
            QTest::mousePress(app.window, Qt::LeftButton, held, from);
            for (int step = 1; step <= 8; ++step)
                QTest::mouseMove(app.window, from + (to - from) * step / 8);
            QTest::mouseEvent(QTest::MouseMove, app.window, Qt::NoButton, held, to + QPoint(1, 1));
            if (held) {
                QCOMPARE(canvas->property("spliceRow").toInt(), -1);
            } else {
                QTRY_VERIFY(canvas->property("spliceRow").toInt() >= 0);
                // Alt with the pointer still, wherever the focus is.
                QTest::keyPress(app.window, Qt::Key_Alt, Qt::AltModifier);
                QCOMPARE(canvas->property("spliceRow").toInt(), -1);
                QTest::keyRelease(app.window, Qt::Key_Alt, Qt::NoModifier);
                QTRY_VERIFY(canvas->property("spliceRow").toInt() >= 0);
            }
            QTest::mouseRelease(app.window, Qt::LeftButton, held, to);
            QCOMPARE(canvas->property("spliceRow").toInt(), -1);
            QTRY_COMPARE(int(app.model.document().graph.nodes.size()), nodes + 1);
            const InputValue into = app.model.document().graph.nodes.value("blur").inputs.value("image");
            QCOMPARE(into.from().node == QLatin1String("load"), bool(held));
            app.model.undoStack()->undo();
        }
        // A cancelled drag adds nothing; one whose panel closes leaves nothing lit and adds nothing.
        for (const bool closed : {false, true}) {
            const QPoint to = onScreen() - QPoint(8, 8);
            QTest::mousePress(app.window, Qt::LeftButton, {}, from);
            for (int step = 1; step <= 8; ++step)
                QTest::mouseMove(app.window, from + (to - from) * step / 8);
            QTest::mouseMove(app.window, to + QPoint(1, 1));
            QTRY_VERIFY(canvas->property("spliceRow").toInt() >= 0);
            if (closed) {
                app.commands.run("panel.nodes");
                QTRY_COMPARE(canvas->property("spliceRow").toInt(), -1);
            } else {
                // The handler's own signal, which Qt sends before it goes inactive when its grab is cancelled.
                QObject *handler = nullptr;
                for (QObject *child : row->findChildren<QObject *>())
                    if (QByteArray(child->metaObject()->className()).contains("DragHandler"))
                        handler = child;
                QVERIFY(handler);
                const QMetaObject *meta = handler->metaObject();
                const QMetaMethod canceled = meta->method(meta->indexOfSignal("canceled(QEventPoint)"));
                QVERIFY(canceled.invoke(handler, Qt::DirectConnection, QEventPoint()));
            }
            QTest::mouseRelease(app.window, Qt::LeftButton, {}, to);
            QTRY_COMPARE(canvas->property("spliceRow").toInt(), -1);
            QTest::qWait(50);
            QCOMPARE(int(app.model.document().graph.nodes.size()), nodes);
        }
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The window, a Crop held over the picture wire (the node library's drag, which sets paletteSplice).
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        App app(load(graph), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("catppuccin")), 12});
        QVERIFY(app.open());
        app.window->resize(1400, 800);
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/before-" + tag + ".png"));
        app.model.beginMove("crop");
        const QRectF crop = app.model.nodeRect("crop");
        const LinkList *links = app.model.links();
        const QModelIndex wire = links->index(0, 0);
        const QPointF middle((links->data(wire, LinkList::X1).toReal() + links->data(wire, LinkList::X2).toReal()) / 2,
                             (links->data(wire, LinkList::Y1).toReal() + links->data(wire, LinkList::Y2).toReal()) / 2);
        const QPointF by = middle - QPointF(crop.width() / 2, 20) - crop.topLeft();
        app.model.moveBy(by.x(), by.y());
        const QVariantMap at = app.model.spliceForMove();
        QVERIFY(!at.isEmpty());
        QObject *canvas = app.window->findChild<QObject *>("canvas");
        QVERIFY(canvas);
        canvas->setProperty("paletteSplice", at);
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/lit-" + tag + ".png"));
        app.model.endMove(true);
        canvas->setProperty("paletteSplice", QVariantMap());
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).save(out + "/after-" + tag + ".png"));
        // A node laid over a wire, then the wire picked: it is followed over the node to both its ends.
        app.model.beginMove("text");
        const QPointF onto = QPointF(middle.x() + 250, 0) - app.model.position("text");
        app.model.moveBy(onto.x(), onto.y());
        app.model.endMove();
        app.model.select({});
        app.model.selectLinks({app.model.linkRowInto("blur", "image")});
        QTest::qWait(300);
        QCOMPARE(canvas->property("linkEnds").toList().size(), 2);
        QVERIFY(test_support::grab(app.window).save(out + "/picked-" + tag + ".png"));
    }
};

QTEST_MAIN(TestCanvasSplice)
#include "test_canvas_splice.moc"
