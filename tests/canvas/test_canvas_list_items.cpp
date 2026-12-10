// A list input's items on the canvas (spec 12.6, 2.7): each linked item has a row of its own under the input's label
// ("Picture 1 ← Load Image · cat.png"), a socket where its wire ends and a "+" row; a link dropped between rows goes in
// there, and an item moves by its grip, Alt+Up and Alt+Down or the context menu, each one undo step.
//
// Seam: CanvasModel and its CanvasGesture with the real built-in node types and no window (zoom 1, no pan: a screen point
// is a world point). What is drawn is checked by the look shots, not here.

#include <QSignalSpy>
#include <QUndoStack>
#include <QtTest>

#include "canvas/canvas_gesture.h"
#include "canvas/canvas_model.h"
#include "engine/document.h"
#include "engine/links.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

// Three Load Images; a Text Encode reads a and b as its references, an Image Grid reads c, and a fourth picture d is free.
const char *doc = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/cat.png"}},
    "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/hat.png"}},
    "c": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/dog.png"}},
    "enc": {"type": "fugue/text-encode", "version": "1.3.0",
            "inputs": {"prompt": "Put the hat of <Picture 2> on <Picture 1>", "references": [{"from": "a.image"}, {"from": "b.image"}]}},
    "grid": {"type": "fugue/image-grid", "version": "1.0.0", "inputs": {"images": {"from": "c.image"}}}
  }},
  "layout": {"nodes": {"a": {"pos": [0, 0]}, "b": {"pos": [0, 300]}, "c": {"pos": [0, 600], "title": "Dog"},
                       "enc": {"pos": [500, 0]}, "grid": {"pos": [500, 700]}}}
})";

constexpr qreal tolerance = 10;

Node made(const QString &type, const char *version, const QMap<QString, InputValue> &inputs) {
    Node node;
    node.type = type;
    node.version = *Version::parse(QString::fromLatin1(version));
    node.inputs = inputs;
    return node;
}

struct Fixture {
    Registry registry;
    CanvasModel canvas{&registry};
    CanvasGesture &g;

    explicit Fixture(const char *text = doc) : g(*canvas.gesture()) {
        nodes::addBuiltinNodeTypes(registry);
        const Result<Document> loaded = Document::load(QByteArray(text));
        if (!loaded.ok())
            qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
        canvas.setDocument(loaded.value());
        g.setNavigation("legacy");
        g.setZoom(1);
        g.setTier(0);
    }

    QVariantMap port(const QString &node, const QString &name) const {
        for (int i = 0; i < canvas.nodes()->rowCount(); ++i) {
            const QModelIndex index = canvas.nodes()->index(i, 0);
            if (canvas.nodes()->data(index, NodeList::NodeId).toString() != node)
                continue;
            for (const QVariant &p : canvas.nodes()->data(index, NodeList::Inputs).toList())
                if (p.toMap().value("name") == name)
                    return p.toMap();
        }
        qFatal("no port %s.%s", qPrintable(node), qPrintable(name));
    }
    QVariantList items(const QString &node, const QString &name) const { return port(node, name).value("items").toList(); }
    QStringList labels(const QString &node, const QString &name) const {
        QStringList out;
        for (const QVariant &item : items(node, name))
            out << item.toMap().value("label").toString() + " ← " + item.toMap().value("source").toString();
        return out;
    }
    // The world point of item k's row: x `dx` in from the node's left edge, y `dy` from the row's center.
    QPointF itemPoint(const QString &node, const QString &name, int k, qreal dx = 40, qreal dy = 0) const {
        const QRectF box = canvas.nodeRect(node);
        return {box.left() + dx, box.top() + items(node, name).at(k).toMap().value("y").toDouble() + dy};
    }
    QPointF output(const QString &node) const {
        const QRectF box = canvas.nodeRect(node);
        for (int i = 0; i < canvas.nodes()->rowCount(); ++i) {
            const QModelIndex index = canvas.nodes()->index(i, 0);
            if (canvas.nodes()->data(index, NodeList::NodeId).toString() == node)
                return {box.right(), box.top() + canvas.nodes()->data(index, NodeList::Outputs).toList().first().toMap().value("y").toDouble()};
        }
        qFatal("no node %s", qPrintable(node));
    }
    // The input end of the wire into item k (the link row whose item it is).
    QPointF wireEnd(const QString &node, const QString &input, int item) const {
        const LinkList *links = canvas.links();
        for (int i = 0; i < links->rowCount(); ++i) {
            const QModelIndex index = links->index(i, 0);
            if (links->data(index, LinkList::ToNode).toString() == node && links->data(index, LinkList::ToPort).toString() == input
                && std::max(0, links->data(index, LinkList::Item).toInt()) == item)
                return {links->data(index, LinkList::X2).toDouble(), links->data(index, LinkList::Y2).toDouble()};
        }
        qFatal("no wire into %s.%s#%d", qPrintable(node), qPrintable(input), item);
    }
    QStringList sources() const {
        QStringList out;
        for (const auto &[from, item] : linksIn(canvas.document().graph.nodes.value("enc").inputs.value("references")))
            out << from.node;
        return out;
    }

    void press(const QPointF &p, int modifiers = 0) {
        if (g.admit(Qt::LeftButton, Qt::LeftButton))
            g.press(p, p, Qt::LeftButton, modifiers, tolerance, false);
    }
    void move(const QPointF &p) { g.move(p, p, tolerance); }
    void release(const QPointF &p) { g.release(p, p, Qt::LeftButton, 0, tolerance); }
    void drag(const QPointF &from, const QPointF &to) {
        press(from);
        move(from + QPointF(0, 20));
        move(to);
        release(to);
    }
};

} // namespace

class TestCanvasListItems : public QObject {
    Q_OBJECT

private slots:
    // A link from Each item is a row that runs once per item, not a numbered item of one list: the row says so, and the rows after it keep
    // their place in what each run gets (the picture beside it is the run's second).
    void aRowFedByEachItemSaysItRunsPerItem() {
        const char *withEach = R"({
          "fugue": 1,
          "graph": {"nodes": {
            "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/cat.png"}},
            "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/hat.png"}},
            "each": {"type": "fugue/each-item", "version": "1.0.0", "inputs": {"list": {"from": "a.image"}}},
            "enc": {"type": "fugue/text-encode", "version": "1.3.0",
                    "inputs": {"prompt": "x", "references": [{"from": "each.items"}, {"from": "b.image"}]}}
          }},
          "layout": {"nodes": {"a": {"pos": [0, 0]}, "b": {"pos": [0, 300]}, "each": {"pos": [250, 0]}, "enc": {"pos": [500, 0]}}}
        })";
        Fixture f(withEach);
        QCOMPARE(f.labels("enc", "references"), QStringList({"Picture (each item) ← Each item", "Picture 2 ← Load Image · hat.png"}));
    }

    // Each linked item is a row under the label, named as the manifest's item_label says, with where it comes from; its wire
    // ends at its row, and the "+" row is under the last one. A node with nothing linked keeps the one port.
    void eachItemHasARowWhereItsWireEnds() {
        Fixture f;
        QCOMPARE(f.labels("enc", "references"),
                 QStringList({"Picture 1 ← Load Image · cat.png", "Picture 2 ← Load Image · hat.png"}));
        const QVariantMap refs = f.port("enc", "references");
        const qreal row = f.canvas.rowHeight();
        // Two items and no label row: the "+" row is drawn only while a link is dragged, over the row below, and takes no room.
        QCOMPARE(refs.value("rowHeight").toDouble(), 2 * row);
        QCOMPARE(refs.value("addTop").toDouble(), refs.value("rowTop").toDouble() + 2 * row);
        QCOMPARE(f.port("enc", "first_frame").value("rowTop").toDouble(), refs.value("rowTop").toDouble() + 2 * row);
        // The hover help of a row names the input.
        QCOMPARE(f.items("enc", "references").at(0).toMap().value("tip").toString(), QString("References, picture 1 of 2"));
        QCOMPARE(f.items("enc", "references").at(1).toMap().value("tip").toString(), QString("References, picture 2 of 2"));
        QCOMPARE(f.wireEnd("enc", "references", 0), f.itemPoint("enc", "references", 0, 0));
        QCOMPARE(f.wireEnd("enc", "references", 1), f.itemPoint("enc", "references", 1, 0));
        // Pictures with no item_label are Images, and a source's own title is used (one link is item 0).
        QCOMPARE(f.labels("grid", "images"), QStringList({"Image 1 ← Dog · dog.png"}));
        QCOMPARE(f.wireEnd("grid", "images", 0), f.itemPoint("grid", "images", 0, 0));
        QVERIFY(!f.port("enc", "first_frame").contains("items"));
        // A rename upstream is followed.
        f.canvas.renameNode("a", "Cat");
        QCOMPARE(f.labels("enc", "references").first(), QString("Picture 1 ← Cat · cat.png"));
    }

    // The label row stays while nothing is linked (its socket is the drop target) and goes with the first link: the node is
    // one row shorter with items than the label plus its items were.
    void theLabelRowIsOnlyThereWithNoItems() {
        Fixture f;
        const qreal row = f.canvas.rowHeight();
        Document doc = f.canvas.document();
        doc.graph.nodes["enc"].inputs.remove("references");
        f.canvas.setDocument(doc);
        QVERIFY(!f.port("enc", "references").contains("items"));
        QCOMPARE(f.port("enc", "references").value("rowHeight").toDouble(), row);
        const qreal bare = f.canvas.nodeRect("enc").height();
        // A link dropped on the label row of the empty list becomes its first item.
        const QRectF box = f.canvas.nodeRect("enc");
        f.drag(f.output("a"), {box.left(), box.top() + f.port("enc", "references").value("y").toDouble()});
        QCOMPARE(f.sources(), QStringList({"a"}));
        QCOMPARE(f.port("enc", "references").value("rowHeight").toDouble(), row); // one item: the row replaces the label
        QCOMPARE(f.canvas.nodeRect("enc").height(), bare);
        QCOMPARE(f.items("enc", "references").size(), 1);
    }

    // Collapsed, or zoomed out past full detail, the node has one port for the list and every wire ends at it; the port says
    // how many it holds.
    void collapsedOrZoomedOutAllWiresEndAtTheOnePort() {
        Fixture f;
        QCOMPARE(f.port("enc", "references").value("countLabel").toString(), QString("References (2)"));
        f.canvas.setItemRows(false);
        const QPointF portEnd = f.canvas.nodeRect("enc").topLeft() + QPointF(0, f.port("enc", "references").value("y").toDouble());
        QCOMPARE(f.wireEnd("enc", "references", 0), portEnd);
        QCOMPARE(f.wireEnd("enc", "references", 1), portEnd);
        QVERIFY(f.canvas.listItemAt(f.itemPoint("enc", "references", 0).x(), f.itemPoint("enc", "references", 0).y()).isEmpty());
        f.canvas.setItemRows(true);
        QCOMPARE(f.wireEnd("enc", "references", 1), f.itemPoint("enc", "references", 1, 0));

        f.canvas.select({"enc"});
        f.canvas.toggleCollapsed();
        QVERIFY(!f.port("enc", "references").contains("items"));
        QCOMPARE(f.wireEnd("enc", "references", 0).y(), f.canvas.nodeRect("enc").top() + f.canvas.headerHeight() / 2);
        QCOMPARE(f.wireEnd("enc", "references", 1), f.wireEnd("enc", "references", 0));
    }

    // A link dragged over the rows goes in where the line is: before an item on its upper half, after it on its lower half,
    // last on the "+" row. The hint names what it becomes. One undo step.
    void aLinkDroppedBetweenRowsGoesInThere() {
        Fixture f;
        QSignalSpy line(&f.g, &CanvasGesture::insertAtChanged);
        f.press(f.output("c"));
        f.move(f.output("c") + QPointF(30, 0));
        const QPointF upperOfSecond = f.itemPoint("enc", "references", 1, 60, -4);
        f.move(upperOfSecond);
        QCOMPARE(f.g.insertAt().value("item").toInt(), 1);
        QCOMPARE(f.g.insertAt().value("hint").toString(), QString("becomes Picture 2"));
        QCOMPARE(f.g.insertAt().value("y").toDouble(), f.itemPoint("enc", "references", 1, 0, -f.canvas.rowHeight() / 2).y());
        f.release(upperOfSecond);
        QVERIFY(f.g.insertAt().isEmpty());
        QCOMPARE(f.sources(), QStringList({"a", "c", "b"}));
        QCOMPARE(f.labels("enc", "references").at(1), QString("Picture 2 ← Dog · dog.png"));
        QCOMPARE(f.canvas.undoStack()->count(), 1);
        f.canvas.undo();
        QCOMPARE(f.sources(), QStringList({"a", "b"}));

        // The lower half of the last row: at the end, and the "+" row is where the line goes.
        f.drag(f.output("c"), f.itemPoint("enc", "references", 1, 60, 4));
        QCOMPARE(f.sources(), QStringList({"a", "b", "c"}));
        f.canvas.undo();

        // The lower half of the first row: after it.
        f.drag(f.output("c"), f.itemPoint("enc", "references", 0, 60, 4));
        QCOMPARE(f.sources(), QStringList({"a", "c", "b"}));
        f.canvas.undo();
        // The "+" row: at the end.
        const QRectF box = f.canvas.nodeRect("enc");
        const QVariantMap refs = f.port("enc", "references");
        f.drag(f.output("c"), {box.left() + 60, box.top() + refs.value("addTop").toDouble() + 4});
        QCOMPARE(f.sources(), QStringList({"a", "b", "c"}));
        f.canvas.undo();
        // Over the "+" row, a socket of the row it covers wins when the link fits it: c's picture goes to First frame.
        const QPointF frame(box.left(), box.top() + f.port("enc", "first_frame").value("y").toDouble());
        f.drag(f.output("c"), frame);
        QCOMPARE(f.sources(), QStringList({"a", "b"}));
        QCOMPARE(f.canvas.document().graph.nodes.value("enc").inputs.value("first_frame").from().node, QString("c"));
        f.canvas.undo();
        QVERIFY(line.count() > 0);
    }

    // Pressing an item's socket picks its link up: let go between other rows, the item has moved, as one step.
    void anItemsLinkPickedUpGoesWhereItIsDropped() {
        Fixture f;
        f.drag(f.itemPoint("enc", "references", 0, 0), f.itemPoint("enc", "references", 1, 60, 4));
        QCOMPARE(f.sources(), QStringList({"b", "a"}));
        QCOMPARE(f.canvas.undoStack()->count(), 1);
        f.canvas.undo();
        QCOMPARE(f.sources(), QStringList({"a", "b"}));
        // Ctrl+Alt+click on an item's socket takes that item out only.
        const QPointF second = f.itemPoint("enc", "references", 1, 0);
        f.press(second, Qt::ControlModifier | Qt::AltModifier);
        f.release(second);
        QCOMPARE(f.sources(), QStringList({"a"}));
    }

    // An item moves by its grip (the line shows where), by Alt+Up and Alt+Down on the row the keys act on, and by the context
    // menu's Move up, Move down and Disconnect: each one undo step, and the focus follows the item.
    void anItemMovesByItsGripTheKeysAndTheMenu() {
        Fixture f;
        // The grip: from the first row to the lower half of the second.
        const qreal grip = 4 * f.canvas.unit();
        const QPointF first = f.itemPoint("enc", "references", 0, grip);
        QVERIFY(f.canvas.listItemAt(first.x(), first.y()).value("grip").toBool());
        f.press(first);
        QCOMPARE(f.g.current(), QString("reorder"));
        QCOMPARE(f.canvas.itemFocus().value("item").toInt(), 0);
        f.move(first + QPointF(0, 20));
        f.move(f.itemPoint("enc", "references", 1, grip, 4));
        QCOMPARE(f.g.insertAt().value("hint").toString(), QString("becomes Picture 2"));
        f.release(f.itemPoint("enc", "references", 1, grip, 4));
        QCOMPARE(f.sources(), QStringList({"b", "a"}));
        QCOMPARE(f.canvas.undoStack()->count(), 1);
        QCOMPARE(f.canvas.undoText(), QString("Reorder"));
        QCOMPARE(f.canvas.itemFocus().value("item").toInt(), 1); // it followed the item

        // The keys act on the focused row of a selected node.
        QVERIFY(f.canvas.canMoveItemBy({}, -1));
        QVERIFY(!f.canvas.canMoveItemBy({}, 1)); // already last
        QVERIFY(f.canvas.moveItemBy({}, -1));
        QCOMPARE(f.sources(), QStringList({"a", "b"}));
        QCOMPARE(f.canvas.itemFocus().value("item").toInt(), 0);
        f.canvas.select({"a"});
        QVERIFY(!f.canvas.canMoveItemBy({}, 1)); // its node is not selected
        // The menu names its item.
        const QVariantMap target{{"node", "enc"}, {"port", "references"}, {"item", 0}};
        QVERIFY(f.canvas.moveItemBy(target, 1));
        QCOMPARE(f.sources(), QStringList({"b", "a"}));
        QVERIFY(f.canvas.canDisconnectItem(target));
        QVERIFY(f.canvas.disconnectInput("enc", "references", 0));
        QCOMPARE(f.sources(), QStringList({"a"}));
        QCOMPARE(f.canvas.undoStack()->count(), 4);
        f.canvas.undo();
        f.canvas.undo();
        QCOMPARE(f.sources(), QStringList({"a", "b"}));

        // A press somewhere else ends the focus.
        const QPointF title(f.canvas.nodeRect("grid").center().x(), f.canvas.nodeRect("grid").top() + f.canvas.headerHeight() / 2);
        f.press(title);
        f.release(title);
        QVERIFY(f.canvas.itemFocus().isEmpty());
    }

    // A grip drag past the list's ends puts the item first or last (a link dropped on the last row's lower half goes last, an item
    // dragged up there goes first); off the node's width nothing moves.
    void anItemDraggedPastTheEndsGoesFirstOrLastAndOffTheNodeNowhere() {
        Fixture f;
        f.drag(f.itemPoint("enc", "references", 0, 0), f.itemPoint("enc", "references", 1, 60, 4)); // a, b -> b, a
        QCOMPARE(f.sources(), QStringList({"b", "a"}));
        const qreal grip = 4 * f.canvas.unit();
        const QRectF box = f.canvas.nodeRect("enc");
        // Item 1 (a) up above the first row, still in the node: first.
        f.drag(f.itemPoint("enc", "references", 1, grip), {box.left() + grip, f.itemPoint("enc", "references", 0).y() - 30});
        QCOMPARE(f.sources(), QStringList({"a", "b"}));
        // Item 0 (a) far below the "+" row, still over the node's width: last.
        f.drag(f.itemPoint("enc", "references", 0, grip), {box.left() + grip, box.bottom() + 200});
        QCOMPARE(f.sources(), QStringList({"b", "a"}));
        // Off the node's width: nothing moves, and no line is shown there.
        const int steps = f.canvas.undoStack()->count();
        const QPointF first = f.itemPoint("enc", "references", 0, grip);
        f.press(first);
        f.move(first + QPointF(0, 20));
        f.move({box.right() + 80, f.itemPoint("enc", "references", 1).y() + 4});
        QVERIFY(f.g.insertAt().isEmpty());
        f.release({box.right() + 80, f.itemPoint("enc", "references", 1).y() + 4});
        QCOMPARE(f.sources(), QStringList({"b", "a"}));
        QCOMPARE(f.canvas.undoStack()->count(), steps);
    }

    // A link that gives a number of items only a run says (a list output, a Count above 1, a node such a link maps) is one row
    // "Picture 2…"; the rows after it, and a link put after it, have no number, since their place is not known before the run.
    void numbersStopAtALinkThatGivesSeveral() {
        Fixture f;
        Document doc = f.canvas.document();
        doc.graph.nodes.insert("choose", made("fugue/choose-images", "1.0.0", {{"images", InputValue::link({"c", "image"})}}));
        doc.graph.nodes["enc"].inputs.insert("references", InputValue::list({InputValue::link({"a", "image"}), InputValue::link({"choose", "images"}),
                                                                             InputValue::link({"b", "image"})}));
        f.canvas.setDocument(doc);
        QCOMPARE(f.labels("enc", "references"), QStringList({"Picture 1 ← Load Image · cat.png", "Picture 2… ← Choose Images",
                                                             "Picture … ← Load Image · hat.png"}));
        QCOMPARE(f.canvas.itemLabel("enc", "references", 3), QString("Picture …")); // the "+" row
        // The chip: before the list output a link keeps its number, after it it has none.
        f.press(f.output("c"));
        f.move(f.output("c") + QPointF(30, 0));
        f.move(f.itemPoint("enc", "references", 1, 60, -4));
        QCOMPARE(f.g.insertAt().value("hint").toString(), QString("becomes Picture 2"));
        f.move(f.itemPoint("enc", "references", 1, 60, 4));
        QCOMPARE(f.g.insertAt().value("hint").toString(), QString("becomes Picture …"));
        f.release(f.itemPoint("enc", "references", 1, 60, 4));

        // A Sampler with Count 4 maps the VAE Decode after it: four pictures at run time, so the same.
        doc = f.canvas.document();
        doc.graph.nodes.insert("sample", made("fugue/sampler", "1.6.0", {{"count", InputValue::literal(4)}}));
        doc.graph.nodes.insert("decode", made("fugue/vae-decode", "1.0.0", {{"latent", InputValue::link({"sample", "latent"})}}));
        doc.graph.nodes["enc"].inputs.insert("references", InputValue::list({InputValue::link({"decode", "image"}), InputValue::link({"a", "image"})}));
        f.canvas.setDocument(doc);
        QCOMPARE(f.labels("enc", "references"), QStringList({"Picture 1… ← VAE Decode", "Picture … ← Load Image · cat.png"}));
        // Count 1 gives one picture: numbered again.
        doc.graph.nodes["sample"].inputs.insert("count", InputValue::literal(1));
        f.canvas.setDocument(doc);
        QCOMPARE(f.labels("enc", "references"), QStringList({"Picture 1 ← VAE Decode", "Picture 2 ← Load Image · cat.png"}));
    }

    // The row the keys act on names an item by its place: an undo, an edit of its node, a delete or another document ends it,
    // so Alt+Up never moves another item than the one shown.
    void theKeysRowEndsWhenItsNodeChanges() {
        Fixture f;
        f.canvas.select({"enc"});
        f.canvas.setItemFocus("enc", "references", 0);
        QVERIFY(f.canvas.moveItemBy({}, 1)); // a, b -> b, a; the focus follows a to 1
        QCOMPARE(f.canvas.itemFocus().value("item").toInt(), 1);
        f.canvas.undo();
        QVERIFY(f.canvas.itemFocus().isEmpty());
        QVERIFY(!f.canvas.canMoveItemBy({}, -1));
        // An edit of another node keeps it; of its own node, or another document, ends it.
        f.canvas.setItemFocus("enc", "references", 1);
        f.canvas.renameNode("grid", "Sheet");
        QCOMPARE(f.canvas.itemFocus().value("item").toInt(), 1);
        QVERIFY(f.canvas.disconnectInput("enc", "references", 0));
        QVERIFY(f.canvas.itemFocus().isEmpty());
        f.canvas.setItemFocus("enc", "references", 0);
        f.canvas.setDocument(f.canvas.document());
        QVERIFY(f.canvas.itemFocus().isEmpty());
    }

    // Hovering a row names its wire and the node it comes from (the window lights them).
    void aRowNamesItsWireAndSource() {
        Fixture f;
        const QPointF p = f.itemPoint("enc", "references", 1, 60);
        const QVariantMap hit = f.canvas.listItemAt(p.x(), p.y());
        QCOMPARE(hit.value("item").toInt(), 1);
        QCOMPARE(hit.value("fromNode").toString(), QString("b"));
        QVERIFY(!hit.value("grip").toBool());
        const int row = hit.value("link").toInt();
        QVERIFY(row >= 0);
        QCOMPARE(f.canvas.links()->data(f.canvas.links()->index(row, 0), LinkList::FromNode).toString(), QString("b"));
    }
};

QTEST_MAIN(TestCanvasListItems)
#include "test_canvas_list_items.moc"
