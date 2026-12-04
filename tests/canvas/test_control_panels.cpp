// Control panels (spec 4.5.2): the layout.panels data round-tripping through the document, what each item resolves to, and the model's
// edits with their undo steps, with no window.

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>
#include <QUndoStack>

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

// Two Text nodes, a and b. The panel p1 holds one item of each kind: a result, a mirrored input, a node that is not there, a node
// of another type than it was added as, and an input the node has not got. Keys Fugue does not know sit at every level.
const char *graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "b": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "snow"}}
  }},
  "layout": {"nodes": {"a": {"pos": [0, 0]}, "b": {"pos": [0, 300]}},
             "panels": [{"id": "p1", "title": "Controls", "color": "blue", "pos": [500, 40], "note": "kept",
                         "sections": [{"title": "Prompt", "color": "green", "wide": true, "items": [
                           {"node": "a", "type": "fugue/text", "slider": 3},
                           {"node": "b", "type": "fugue/text", "input": "text"},
                           {"node": "gone", "type": "fugue/text"},
                           {"node": "a", "type": "fugue/other"},
                           {"node": "a", "type": "fugue/text", "input": "nothing"}]}]}]}
})";

Document load(const QByteArray &json) {
    const Result<Document> loaded = Document::load(json);
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

QJsonArray panelsOf(const Document &document) { return document.layout.value("panels").toArray(); }
QJsonArray filePanels() { return panelsOf(load(QByteArray(graph))); }

struct Fixture {
    Registry registry;
    CanvasModel canvas{&registry};

    Fixture() {
        nodes::addBuiltinNodeTypes(registry);
        canvas.setDocument(load(QByteArray(graph)));
    }

    QVariantMap panel(const QString &id) const {
        for (const QVariant &value : canvas.panels())
            if (value.toMap().value("id").toString() == id)
                return value.toMap();
        return {};
    }
    QVariantList sections(const QString &id) const { return panel(id).value("sections").toList(); }
    QVariantList items(const QString &id, int section) const { return sections(id).value(section).toMap().value("items").toList(); }
    QStringList statuses() const {
        QStringList statuses;
        for (const QVariant &item : items("p1", 0))
            statuses << item.toMap().value("status").toString();
        return statuses;
    }
    int steps() const { return canvas.undoStack()->count(); }
};

} // namespace

class TestControlPanels : public QObject {
    Q_OBJECT

private slots:
    void theFileKeepsEveryKeyThroughLoadSaveAndEdit() {
        Fixture f;
        QCOMPARE(panelsOf(load(f.canvas.document().save())), filePanels());

        f.canvas.renamePanel("p1", "  Knobs ");
        QJsonObject expected = filePanels().at(0).toObject();
        expected.insert("title", "Knobs");
        QCOMPARE(panelsOf(load(f.canvas.document().save())), QJsonArray{expected});
    }

    void aPanelOfTheWrongShapeIsRefused_data() {
        QTest::addColumn<QByteArray>("panels");
        QTest::newRow("not a list") << QByteArray(R"({})");
        QTest::newRow("title") << QByteArray(R"([{"id": "p1", "title": 3}])");
        QTest::newRow("pos") << QByteArray(R"([{"id": "p1", "pos": [1]}])");
        QTest::newRow("sections") << QByteArray(R"([{"id": "p1", "sections": 2}])");
        QTest::newRow("items") << QByteArray(R"([{"id": "p1", "sections": [{"items": [4]}]}])");
        QTest::newRow("input") << QByteArray(R"([{"id": "p1", "sections": [{"items": [{"input": false}]}]}])");
    }
    void aPanelOfTheWrongShapeIsRefused() {
        QFETCH(QByteArray, panels);
        const QByteArray file = R"({"fugue": 1, "graph": {"nodes": {}}, "layout": {"panels": )" + panels + "}}";
        QVERIFY(!Document::load(file).ok());
    }

    void thePanelsSayWhatEachItemResolvesTo() {
        Fixture f;
        const QVariantMap panel = f.panel("p1");
        QCOMPARE(panel.value("title").toString(), QStringLiteral("Controls"));
        QCOMPARE(panel.value("color").toString(), QStringLiteral("blue"));
        QCOMPARE(QPointF(panel.value("x").toReal(), panel.value("y").toReal()), QPointF(500, 40));
        QCOMPARE(f.sections("p1").value(0).toMap().value("color").toString(), QStringLiteral("green"));
        QCOMPARE(f.statuses(), QStringList({"ok", "ok", "node_missing", "type_differs", "input_missing"}));
        QCOMPARE(f.items("p1", 0).value(0).toMap().value("input").toString(), QString());
        QCOMPARE(f.items("p1", 0).value(1).toMap().value("input").toString(), QStringLiteral("text"));
    }

    void deletingANodeBreaksItsItemsAndUndoMendsThem() {
        Fixture f;
        QSignalSpy changed(&f.canvas, &CanvasModel::panelsChanged);
        f.canvas.select({"b"});
        f.canvas.deleteSelection();
        QCOMPARE(f.statuses().value(1), QStringLiteral("node_missing"));
        QCOMPARE(panelsOf(f.canvas.document()), filePanels()); // kept, never pruned
        QVERIFY(changed.count() > 0);

        changed.clear();
        f.canvas.undo();
        QCOMPARE(f.statuses().value(1), QStringLiteral("ok"));
        QVERIFY(changed.count() > 0);
    }

    void eachEditIsOneUndoStep() {
        Fixture f;
        QSignalSpy changed(&f.canvas, &CanvasModel::panelsChanged);
        // Runs one edit: it must be one step, named `text`, that undo takes back and redo returns, each told to the view.
        const auto step = [&](const QString &text, const std::function<void()> &edit) {
            const QJsonArray before = panelsOf(f.canvas.document());
            const int steps = f.steps();
            changed.clear();
            edit();
            const QJsonArray after = panelsOf(f.canvas.document());
            QVERIFY2(after != before, qPrintable(text));
            QCOMPARE(f.steps(), steps + 1);
            QCOMPARE(f.canvas.undoText(), text);
            QVERIFY2(changed.count() > 0, qPrintable(text));
            changed.clear();
            f.canvas.undo();
            QCOMPARE(panelsOf(f.canvas.document()), before);
            QVERIFY2(changed.count() > 0, qPrintable(text + " undone"));
            f.canvas.redo();
            QCOMPARE(panelsOf(f.canvas.document()), after);
        };

        QString id;
        step("Add Panel", [&] { id = f.canvas.addPanel(100.4, 200.6); });
        QCOMPARE(id, QStringLiteral("p2"));
        QCOMPARE(QPointF(f.panel(id).value("x").toReal(), f.panel(id).value("y").toReal()), QPointF(100, 201));
        QCOMPARE(f.sections(id).size(), 1);

        step("Rename Panel", [&] { f.canvas.renamePanel(id, "Mine"); });
        int section = -1;
        step("Add Section", [&] { section = f.canvas.addPanelSection(id, "Out"); });
        QCOMPARE(section, 1);
        step("Rename Section", [&] { f.canvas.renamePanelSection(id, 1, "Pictures"); });
        QCOMPARE(f.sections(id).value(1).toMap().value("title").toString(), QStringLiteral("Pictures"));
        step("Add to Panel", [&] { QVERIFY(f.canvas.addPanelItem(id, 1, "a")); });
        step("Add to Panel", [&] { QVERIFY(f.canvas.addPanelItem(id, 1, "a", "text")); });
        const QJsonArray added = panelsOf(f.canvas.document()).at(1).toObject().value("sections").toArray().at(1).toObject()
                                     .value("items").toArray();
        QCOMPARE(added, QJsonArray({QJsonObject{{"node", "a"}, {"type", "fugue/text"}},
                                    QJsonObject{{"node", "a"}, {"type", "fugue/text"}, {"input", "text"}}}));
        step("Remove from Panel", [&] { f.canvas.removePanelItem(id, 1, 0); });
        QCOMPARE(f.items(id, 1).size(), 1);
        step("Delete Section", [&] { f.canvas.deletePanelSection(id, 0); });
        QCOMPARE(f.sections(id).size(), 1);
        step("Delete Panel", [&] { f.canvas.deletePanel(id); });
        QVERIFY(f.panel(id).isEmpty());

        f.canvas.deletePanel("p1"); // the last one takes the key with it
        QVERIFY(!f.canvas.document().layout.contains("panels"));
    }

    void whatCannotBeAddedAddsNothing() {
        Fixture f;
        QCOMPARE(f.canvas.addPanelSection("p1"), 1);
        const int steps = f.steps();
        // The same node and input twice in one panel, whatever the section.
        QVERIFY(!f.canvas.addPanelItem("p1", 1, "a"));
        QVERIFY(!f.canvas.addPanelItem("p1", 1, "b", "text"));
        QVERIFY(!f.canvas.addPanelItem("p1", 1, "gone2"));
        QVERIFY(!f.canvas.addPanelItem("p1", 1, "a", "nothing2"));
        QVERIFY(!f.canvas.addPanelItem("p1", 2, "b"));
        QVERIFY(!f.canvas.addPanelItem("p9", 0, "b"));
        QCOMPARE(f.canvas.addPanelSection("p9"), -1);
        f.canvas.renamePanel("p1", "Controls");
        f.canvas.renamePanelSection("p1", 7, "x");
        f.canvas.deletePanelSection("p1", -1);
        f.canvas.removePanelItem("p1", 0, 9);
        QCOMPARE(f.steps(), steps);
        // Another input, or the result, of a node already there is another item.
        QVERIFY(f.canvas.addPanelItem("p1", 1, "b"));
    }

    // A panel and each section take a color of their own, one step each; the same color again is none.
    void aPanelAndASectionTakeAColorEach() {
        Fixture f;
        f.canvas.setPanelColor("p1", -1, "red");
        f.canvas.setPanelColor("p1", 0, "#336699");
        QCOMPARE(f.panel("p1").value("color").toString(), QString("red"));
        QCOMPARE(f.sections("p1").value(0).toMap().value("color").toString(), QString("#336699"));
        QCOMPARE(f.steps(), 2);
        f.canvas.setPanelColor("p1", 0, "#336699");
        f.canvas.setPanelColor("p1", 7, "red");
        f.canvas.setPanelColor("gone", -1, "red");
        QCOMPARE(f.steps(), 2);
        f.canvas.setPanelColor("p1", -1, "");
        QVERIFY(!panelsOf(f.canvas.document()).first().toObject().contains("color"));
        QCOMPARE(f.sections("p1").value(0).toMap().value("color").toString(), QString("#336699"));
        f.canvas.undo();
        f.canvas.undo();
        f.canvas.undo();
        QCOMPARE(f.panel("p1").value("color").toString(), QString("blue"));
        QCOMPARE(f.sections("p1").value(0).toMap().value("color").toString(), QString("green"));
    }

    // A panel goes with a copy of its nodes when every item's node is in it (4.5.2), under a new id and on the new nodes, moved
    // with them; one that shows anything else stays behind. Clone and Paste are one step each.
    void aPanelIsCopiedWithAllTheNodesItShows() {
        Fixture f;
        const QString only = f.canvas.addPanelWith(40, 600, "a", "text");
        const QString both = f.canvas.addPanelWith(400, 600, "a", "");
        QVERIFY(f.canvas.addPanelItem(both, 0, "b", "text"));
        f.canvas.setPanelColor(only, 0, "red");
        const QString empty = f.canvas.addPanel(0, 900);
        const int panels = int(f.canvas.panels().size());
        const int steps = f.steps();

        f.canvas.select({"a"});
        const QStringList added = f.canvas.cloneSelection();
        QCOMPARE(added.size(), 1);
        QCOMPARE(f.canvas.panels().size(), panels + 1); // `only`: not p1 or `both` (they show b too), not `empty`
        const QVariantMap copy = f.canvas.panels().last().toMap();
        QVERIFY(copy.value("id") != only && copy.value("id") != both && copy.value("id") != empty);
        const QVariantMap section = copy.value("sections").toList().value(0).toMap();
        QCOMPARE(section.value("color").toString(), QString("red"));
        const QVariantMap item = section.value("items").toList().value(0).toMap();
        QCOMPARE(item.value("node").toString(), added.first());
        QCOMPARE(item.value("status").toString(), QString("ok"));
        const QPointF moved = f.canvas.position(added.first()) - f.canvas.position("a");
        QVERIFY(!moved.isNull());
        QCOMPARE(QPointF(copy.value("x").toReal(), copy.value("y").toReal()), QPointF(40, 600) + moved);
        QCOMPARE(f.steps(), steps + 1);
        f.canvas.undo();
        QCOMPARE(f.canvas.panels().size(), panels);

        // Both nodes: both panels, into another workflow, where they keep working.
        f.canvas.select({"a", "b"});
        const QString text = f.canvas.copySelection();
        CanvasModel other{&f.registry};
        QCOMPARE(other.paste(text).size(), 2);
        QCOMPARE(other.panels().size(), 2);
        for (const QVariant &panel : other.panels())
            for (const QVariant &entry : panel.toMap().value("sections").toList().value(0).toMap().value("items").toList())
                QCOMPARE(entry.toMap().value("status").toString(), QString("ok"));
        other.undo();
        QVERIFY(other.panels().isEmpty());

        // A drag with Alt takes the copy's panel along: left behind it would lie hidden under the original.
        f.canvas.select({"a"});
        f.canvas.beginCloneMove("a");
        f.canvas.moveBy(50, 50);
        f.canvas.endMove();
        QCOMPARE(f.canvas.panels().size(), panels + 1);
        const QVariantMap dragged = f.canvas.panels().last().toMap();
        QCOMPARE(QPointF(dragged.value("x").toReal(), dragged.value("y").toReal()), QPointF(90, 650));
        QCOMPARE(f.panel(only).value("x").toInt(), 40);
        f.canvas.undo(); // the clone, its panel and its drag are one step
        QCOMPARE(f.canvas.panels().size(), panels);
    }

    // A panel inside a group is that level's: made there, it is in the file under layout.groups and comes back as it was.
    void aPanelInsideAGroupSavesAndLoads() {
        Fixture f;
        f.canvas.select({"a"});
        const QString instance = f.canvas.groups()->makeGroup(false);
        QVERIFY(!instance.isEmpty());
        QVERIFY(f.canvas.groups()->enterGroup(instance));
        QVERIFY(f.canvas.panels().isEmpty()); // the outer level's panels are not here
        const int steps = f.steps();
        const QString id = f.canvas.addPanelWith(20, 30, "a", "text");
        QCOMPARE(f.items(id, 0).value(0).toMap().value("status").toString(), QString("ok"));
        QCOMPARE(f.steps(), steps + 1);
        f.canvas.beginPanelMove(id);
        f.canvas.moveBy(5, 5);
        f.canvas.endMove();
        f.canvas.setPanelColor(id, -1, "green");

        // A copy made inside is of that level too.
        f.canvas.select({"a"});
        f.canvas.cloneSelection();
        QCOMPARE(f.canvas.panels().size(), 2);
        f.canvas.undo();

        const Document saved = load(f.canvas.document().save());
        const QString group = saved.graph.nodes.value(instance).type;
        QCOMPARE(panelsOf(saved).size(), 1); // p1 at the top
        const QJsonArray inner = saved.layout.value("groups").toObject().value(group).toObject().value("panels").toArray();
        QCOMPARE(inner.size(), 1);

        CanvasModel again{&f.registry};
        again.setDocument(saved);
        QVERIFY(again.groups()->enterGroup(instance));
        QCOMPARE(again.panels().size(), 1);
        const QVariantMap panel = again.panels().first().toMap();
        QCOMPARE(panel.value("color").toString(), QString("green"));
        QCOMPARE(QPointF(panel.value("x").toReal(), panel.value("y").toReal()), QPointF(25, 35));
        QVERIFY(again.groups()->leaveGroup());
        QCOMPARE(again.panels().size(), 1);
        QCOMPARE(again.panels().first().toMap().value("id").toString(), QString("p1"));
    }

    // Make group and Ungroup are one undo step each, panels and all.
    void groupingAndUngroupingUndoThePanelsInOneStep() {
        Fixture f;
        const QString id = f.canvas.addPanelWith(40, 600, "a", "text");
        const QJsonArray before = panelsOf(f.canvas.document());
        f.canvas.select({"a"});
        const int steps = f.steps();
        const QString instance = f.canvas.groups()->makeGroup(false);
        QCOMPARE(f.steps(), steps + 1);
        // `text` was not on the face: the item is kept, broken.
        QCOMPARE(f.items(id, 0).value(0).toMap().value("status").toString(), QString("node_missing"));
        QCOMPARE(panelsOf(f.canvas.document()), before);

        // A panel made inside comes out with the nodes.
        QVERIFY(f.canvas.groups()->enterGroup(instance));
        const QString inside = f.canvas.addPanelWith(10, 10, "a", "text");
        QVERIFY(!inside.isEmpty());
        QVERIFY(f.canvas.groups()->leaveGroup());
        const QJsonArray grouped = panelsOf(f.canvas.document());
        f.canvas.select({instance});
        const int again = f.steps();
        QCOMPARE(f.canvas.groups()->ungroupSelection().size(), 1);
        QCOMPARE(f.steps(), again + 1);
        QCOMPARE(f.canvas.panels().size(), 3); // p1, ours, and the one from inside under another id
        for (const QString &panel : {id, f.canvas.panels().last().toMap().value("id").toString()})
            QCOMPARE(f.items(panel, 0).value(0).toMap().value("status").toString(), QString("ok"));
        f.canvas.undo();
        QCOMPARE(panelsOf(f.canvas.document()), grouped);
        QCOMPARE(f.canvas.document().layout.value("groups").toObject().size(), 1);
    }

    // Ungroup and Make unique inside a group keep what the inner group's layout holds: the level shown does not carry it itself.
    void ungroupingInsideAGroupKeepsTheInnerPanels() {
        Fixture f;
        f.canvas.select({"a"});
        const QString inner = f.canvas.groups()->makeGroup(false);
        QVERIFY(f.canvas.groups()->enterGroup(inner));
        QVERIFY(!f.canvas.addPanelWith(10, 10, "a", "text").isEmpty());
        QVERIFY(f.canvas.groups()->leaveGroup());
        f.canvas.select({inner});
        const QString outer = f.canvas.groups()->makeGroup(false);
        QVERIFY(f.canvas.groups()->enterGroup(outer));
        QVERIFY(f.canvas.panels().isEmpty());

        f.canvas.select({inner});
        const int steps = f.steps();
        QVERIFY(!f.canvas.groups()->makeUnique().isEmpty());
        f.canvas.select({inner});
        QCOMPARE(f.canvas.groups()->ungroupSelection().size(), 1);
        QCOMPARE(f.steps(), steps + 2);
        QCOMPARE(f.canvas.panels().size(), 1);
        QCOMPARE(f.items(f.canvas.panels().first().toMap().value("id").toString(), 0).value(0).toMap().value("status").toString(),
                 QString("ok"));
        f.canvas.undo();
        QVERIFY(f.canvas.panels().isEmpty());
    }

    // Inside a group, Make group also exposes what the outer face drives: an item on such an input follows it to the new instance.
    void makingAGroupInsideAGroupFollowsTheOuterFace() {
        Fixture f;
        f.canvas.select({"a"});
        const QString outer = f.canvas.groups()->makeGroup(false);
        QVERIFY(f.canvas.groups()->enterGroup(outer));
        QVERIFY(f.canvas.groups()->exposeInput("a", "text", QString()));
        const QString panel = f.canvas.addPanelWith(10, 10, "a", "text");
        f.canvas.select({"a"});
        const QString inner = f.canvas.groups()->makeGroup(false);
        QVERIFY(!inner.isEmpty());
        const QVariantMap item = f.items(panel, 0).value(0).toMap();
        QCOMPARE(item.value("node").toString(), inner);
        QCOMPARE(item.value("status").toString(), QString("ok"));
    }

    // A panel with no section could take no item.
    void theLastSectionStays() {
        Fixture f;
        const int steps = f.steps();
        f.canvas.deletePanelSection("p1", 0);
        QCOMPARE(f.sections("p1").size(), 1);
        QCOMPARE(f.steps(), steps);
    }

    // A new panel made with an input is one step, and none is made for an input the node has not got.
    void aPanelMadeWithAnInputIsOneStep() {
        Fixture f;
        const int steps = f.steps();
        QVERIFY(f.canvas.addPanelWith(0, 0, "a", "nothing").isEmpty());
        QCOMPARE(f.steps(), steps);
        const QString id = f.canvas.addPanelWith(0, 0, "a", "text");
        QCOMPARE(f.items(id, 0).size(), 1);
        QCOMPARE(f.steps(), steps + 1);
        f.canvas.undoStack()->undo();
        QVERIFY(f.panel(id).isEmpty());
    }

    // A result is a panel item as an input is. It is offered where the card has a slot: here a group with an image output, not one
    // that makes a text, and never a Text node.
    void aResultIsOfferedWhereTheCardHasASlotForOne() {
        Fixture f;
        f.canvas.setDocument(load(R"({"fugue": 1,
  "groups": {
    "local/draws": {"version": "1.0.0", "name": "Draws", "inputs": [], "outputs": [{"name": "image", "from": "inner.image"}],
                    "nodes": {"inner": {"type": "fugue/generate-image", "version": "1.0.0"}}},
    "local/says": {"version": "1.0.0", "name": "Says", "inputs": [], "outputs": [{"name": "text", "from": "inner.text"}],
                   "nodes": {"inner": {"type": "fugue/text", "version": "1.0.0"}}}
  },
  "graph": {"nodes": {"draws": {"type": "local/draws", "version": "1.0.0"}, "says": {"type": "local/says", "version": "1.0.0"},
                      "show": {"type": "fugue/preview", "version": "1.0.0"}, "text": {"type": "fugue/text", "version": "1.0.0"}}}})"));
        QVERIFY(f.canvas.canShowResult("show"));
        QVERIFY(f.canvas.canShowResult("draws"));
        QVERIFY(!f.canvas.canShowResult("says"));
        QVERIFY(!f.canvas.canShowResult("text"));
        QVERIFY(!f.canvas.canShowResult("gone"));

        const QString id = f.canvas.addPanelWith(0, 0, "show", "");
        QCOMPARE(f.items(id, 0).value(0).toMap().value("input").toString(), QString());
        QVERIFY(f.canvas.addPanelWith(0, 0, "gone", "").isEmpty());
        f.canvas.undoStack()->undo();
        QVERIFY(f.panel(id).isEmpty());
    }

    void aWholeMoveIsOneUndoStep() {
        Fixture f;
        QSignalSpy changed(&f.canvas, &CanvasModel::panelsChanged);
        const auto pos = [&] { return QPointF(f.panel("p1").value("x").toReal(), f.panel("p1").value("y").toReal()); };
        f.canvas.beginPanelMove("p1");
        f.canvas.moveBy(10, 5);
        QCOMPARE(pos(), QPointF(510, 45)); // live
        QCOMPARE(changed.count(), 1);
        f.canvas.moveBy(30.4, -20);
        f.canvas.endMove();
        QCOMPARE(pos(), QPointF(530, 20));
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.canvas.undoText(), QStringLiteral("Move"));
        changed.clear();
        f.canvas.undo();
        QCOMPARE(pos(), QPointF(500, 40));
        QVERIFY(changed.count() > 0);

        f.canvas.redo();
        f.canvas.beginPanelMove("p1"); // back where it started: nothing to undo
        f.canvas.moveBy(5, 5);
        f.canvas.moveBy(0, 0);
        f.canvas.endMove();
        QCOMPARE(f.steps(), 1);
        f.canvas.moveBy(99, 99); // the move is over
        QCOMPARE(pos(), QPointF(530, 20));
    }
};

QTEST_MAIN(TestControlPanels)
#include "test_control_panels.moc"
