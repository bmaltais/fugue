// A Frame's switch (spec 5.1): the nodes' own mode and the Frame's list of what it took, through every edit that moves, copies,
// groups or deletes them; its control panel item (4.5.2); and the check's warning. Model level, no window.

#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>
#include <QUndoStack>

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

// f1 holds a and b (b muted by hand), f2 inside f1's neighbour holds c; `out` lies outside both. Load Image feeds Invert,
// which starves when the loader goes (f3).
const char *graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "one"}},
    "b": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "two"}},
    "m": {"type": "fugue/text", "version": "1.0.0", "mode": "mute", "inputs": {"text": "muted"}},
    "c": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "three"}},
    "out": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "outside"}},
    "load": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {}},
    "inv": {"type": "fugue/invert", "version": "1.0.0", "inputs": {"image": {"from": "load.image"}}},
    "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "inv.image"}}}
  }},
  "layout": {"nodes": {"a": {"pos": [40, 100]}, "b": {"pos": [40, 400]}, "m": {"pos": [40, 700]}, "c": {"pos": [640, 100]},
                       "out": {"pos": [2000, 100]}, "load": {"pos": [40, 1400]}, "inv": {"pos": [640, 1400]}, "show": {"pos": [1200, 1400]}},
             "frames": [{"id": "f1", "title": "Words", "rect": [0, 0, 520, 1100], "nodes": ["a", "b", "m"]},
                        {"id": "f2", "title": "More", "rect": [600, 0, 520, 600], "nodes": ["c"]},
                        {"id": "f3", "title": "Source", "rect": [0, 1300, 520, 900], "nodes": ["load"]}]}
})";

Document load() {
    const Result<Document> loaded = Document::load(QByteArray(graph));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

struct Fixture {
    Registry registry;
    CanvasModel canvas{&registry};

    Fixture() {
        nodes::addBuiltinNodeTypes(registry);
        canvas.setDocument(load());
    }
    NodeMode mode(const QString &id) const { return canvas.document().graph.nodes.value(id).mode; }
    bool bypassed(const QString &id) const { return mode(id) == NodeMode::Bypass; }
    QString state(const QString &frame) const { return canvas.frameSwitch(frame).value("state").toString(); }
    QStringList taken(const QString &frame) const {
        QStringList ids;
        for (const QJsonValue &value : canvas.document().layout.value("frames").toArray())
            if (value.toObject().value("id").toString() == frame)
                for (const QJsonValue &id : value.toObject().value("bypassed").toArray())
                    ids << id.toString();
        ids.sort();
        return ids;
    }
    void moveTo(const QString &node, qreal x, qreal y) {
        const QPointF by = QPointF(x, y) - canvas.position(node);
        canvas.select({node});
        canvas.beginMove(node);
        canvas.moveBy(by.x(), by.y());
        canvas.endMove();
    }
    int steps() const { return canvas.undoStack()->index(); }
};

} // namespace

class TestFrameSwitch : public QObject {
    Q_OBJECT

private slots:
    void offAndOnKeepWhatThePersonDid() {
        Fixture f;
        QCOMPARE(f.state("f1"), QString("on"));
        f.canvas.select({"b"});
        f.canvas.toggleMode("bypass"); // by hand
        QCOMPARE(f.state("f1"), QString("mixed"));
        const int steps = f.steps();
        QVERIFY(f.canvas.toggleFrameSwitch("f1")); // mixed: the rest
        QCOMPARE(f.steps(), steps + 1);
        QCOMPARE(f.state("f1"), QString("off"));
        QCOMPARE(f.taken("f1"), QStringList({"a"}));
        QCOMPARE(f.mode("m"), NodeMode::Mute);
        QVERIFY(f.canvas.toggleFrameSwitch("f1"));
        QVERIFY(!f.bypassed("a"));
        QVERIFY(f.bypassed("b")); // the person's own stays
        QCOMPARE(f.mode("m"), NodeMode::Mute);
        QCOMPARE(f.state("f1"), QString("mixed"));
        QCOMPARE(f.taken("f1"), QStringList());
        f.canvas.undo();
        QCOMPARE(f.state("f1"), QString("off"));
        QCOMPARE(f.taken("f1"), QStringList({"a"}));

        // All bypassed by hand: the switch is off, and on gives every one back.
        f.canvas.setDocument(load());
        f.canvas.select({"c"});
        f.canvas.toggleMode("bypass");
        QCOMPARE(f.state("f2"), QString("off"));
        QVERIFY(f.canvas.toggleFrameSwitch("f2"));
        QCOMPARE(f.mode("c"), NodeMode::Normal);
    }

    void aNodeChangedByHandIsForgotten() {
        Fixture f;
        f.canvas.setFrameSwitch("f1", false);
        QCOMPARE(f.taken("f1"), QStringList({"a", "b"}));
        f.canvas.select({"a"});
        f.canvas.toggleMode("bypass"); // back to normal by hand
        QCOMPARE(f.taken("f1"), QStringList({"b"}));
        QCOMPARE(f.state("f1"), QString("mixed"));
        f.canvas.toggleMode("bypass"); // and bypassed by hand again: the person's now
        f.canvas.setFrameSwitch("f1", true);
        QVERIFY(f.bypassed("a"));
        QVERIFY(!f.bypassed("b"));
    }

    void movingInAndOutOfAnOffFrameIsOneStep() {
        Fixture f;
        f.canvas.setFrameSwitch("f1", false);
        int steps = f.steps();
        f.moveTo("out", 280, 900);
        QCOMPARE(f.steps(), steps + 1);
        QVERIFY(f.bypassed("out"));
        QCOMPARE(f.taken("f1"), QStringList({"a", "b", "out"}));
        f.canvas.undo();
        QVERIFY(!f.bypassed("out"));
        f.canvas.redo();

        steps = f.steps();
        f.moveTo("a", 2000, 600);
        QCOMPARE(f.steps(), steps + 1);
        QVERIFY(!f.bypassed("a"));
        QCOMPARE(f.taken("f1"), QStringList({"b", "out"}));
        f.canvas.undo();
        QVERIFY(f.bypassed("a"));

        // From one off Frame into another: the new one holds it.
        f.canvas.setFrameSwitch("f2", false);
        f.moveTo("a", 700, 350);
        QVERIFY(f.bypassed("a"));
        QCOMPARE(f.taken("f2"), QStringList({"a", "c"}));
        QCOMPARE(f.taken("f1"), QStringList({"b", "out"}));

        // A node added into an off Frame is bypassed too.
        const QString added = f.canvas.addNode("fugue/text", 200, 600);
        QVERIFY(f.bypassed(added));
    }

    void movingAnOffFrameCarriesAndTakes() {
        Fixture f;
        f.canvas.setFrameSwitch("f2", false);
        f.canvas.beginFrameMove("f2");
        f.canvas.moveBy(1400, 0); // over `out`, which stays where it is
        f.canvas.endMove();
        QVERIFY(f.bypassed("c"));
        QVERIFY(f.bypassed("out"));
        QCOMPARE(f.taken("f2"), QStringList({"c", "out"}));
    }

    void aFrameInsideFollowsTheOuterOne() {
        Fixture f;
        // A Frame around f2, with `out` in it below f2.
        Document document = load();
        QJsonObject nodes = document.layout.value("nodes").toObject();
        nodes.insert("out", QJsonObject{{"pos", QJsonArray{640, 640}}});
        document.layout.insert("nodes", nodes);
        QJsonArray frames = document.layout.value("frames").toArray();
        frames.append(QJsonObject{{"id", "outer"}, {"title", "All"}, {"rect", QJsonArray{560, -40, 700, 800}}, {"nodes", QJsonArray{"c"}}});
        document.layout.insert("frames", frames);
        f.canvas.setDocument(document);
        f.canvas.setFrameSwitch("outer", false);
        QCOMPARE(f.state("f2"), QString("off"));
        f.canvas.setFrameSwitch("outer", true);
        QCOMPARE(f.state("f2"), QString("on"));
        // The inner one off first stays off through the outer one.
        f.canvas.setFrameSwitch("f2", false);
        f.canvas.setFrameSwitch("outer", false);
        f.canvas.setFrameSwitch("outer", true);
        QCOMPARE(f.state("f2"), QString("off"));
        // Deleting the inner Frame while the outer one is off hands its nodes on.
        f.canvas.setDocument(document);
        f.canvas.setFrameSwitch("f2", false);
        f.canvas.setFrameSwitch("outer", false);
        QCOMPARE(f.taken("outer"), QStringList({"out"}));
        f.canvas.deleteFrame("f2");
        QVERIFY(f.bypassed("c"));
        QCOMPARE(f.taken("outer"), QStringList({"c", "out"}));
    }

    void deletingLeavesNothingStuck() {
        Fixture f;
        f.canvas.setFrameSwitch("f1", false);
        f.canvas.select({"a"});
        f.canvas.deleteSelection();
        QCOMPARE(f.taken("f1"), QStringList({"b"}));
        f.canvas.deleteFrame("f1");
        QVERIFY(!f.bypassed("b"));
        QCOMPARE(f.mode("m"), NodeMode::Mute);
        f.canvas.undo();
        QVERIFY(f.bypassed("b"));
        QCOMPARE(f.taken("f1"), QStringList({"b"}));
    }

    void copiesAreNeverLeftBypassedWithNoFrame() {
        Fixture f;
        f.canvas.setFrameSwitch("f1", false);
        // A node alone: Normal wherever it lands outside an off Frame.
        f.canvas.select({"a"});
        const QString text = f.canvas.copySelection();
        f.canvas.setPointer(3000, 100);
        const QStringList pasted = f.canvas.paste(text, false);
        QCOMPARE(pasted.size(), 1);
        QVERIFY(!f.bypassed(pasted.first()));
        // Pasted into the off Frame, it is taken.
        f.canvas.setPointer(200, 800);
        const QStringList inside = f.canvas.paste(text, false);
        QVERIFY(f.bypassed(inside.first()));
        QVERIFY(f.taken("f1").contains(inside.first()));

        // The whole Frame: the copy is off and holds its own list; turning it on gives back its own nodes alone.
        f.canvas.setDocument(load());
        f.canvas.setFrameSwitch("f1", false);
        f.canvas.select({"a", "b", "m"});
        const QString whole = f.canvas.copySelection();
        f.canvas.setPointer(4000, 100);
        const QStringList copies = f.canvas.paste(whole, false);
        QCOMPARE(copies.size(), 3);
        const QString frame = f.canvas.frames().last().toMap().value("id").toString();
        QVERIFY(frame != "f1");
        QCOMPARE(f.state(frame), QString("off"));
        QCOMPARE(f.taken(frame).size(), 2);
        for (const QString &id : f.taken(frame))
            QVERIFY(copies.contains(id));
        f.canvas.setFrameSwitch(frame, true);
        QCOMPARE(f.state("f1"), QString("off"));
        QCOMPARE(f.state(frame), QString("on"));

        // Duplicate (Clone) goes by the same rules: one node of an off Frame, cloned beside itself inside it, is taken.
        f.canvas.setDocument(load());
        f.canvas.setFrameSwitch("f1", false);
        f.canvas.select({"a"});
        const QStringList cloned = f.canvas.cloneSelection();
        QCOMPARE(cloned.size(), 1);
        QVERIFY(f.bypassed(cloned.first()));
        QVERIFY(f.taken("f1").contains(cloned.first()));
    }

    void groupingTakesTheSwitchsBypassOffTheInnerNodes() {
        Fixture f;
        f.canvas.setFrameSwitch("f1", false);
        f.canvas.select({"a", "b"});
        const QString instance = f.canvas.groups()->makeGroup(false);
        QVERIFY(!instance.isEmpty());
        const Document document = f.canvas.document();
        const GroupDefinition group = *document.group(document.graph.nodes.value(instance).type);
        for (const Node &inner : group.nodes)
            QCOMPARE(inner.mode, NodeMode::Normal);
        // The instance stands where they did, in the Frame that is off.
        QVERIFY(f.bypassed(instance));
        QCOMPARE(f.taken("f1"), QStringList({instance}));
        // Ungrouped in the off Frame, they are taken again.
        f.canvas.select({instance});
        const QStringList back = f.canvas.groups()->ungroupSelection();
        QCOMPARE(back.size(), 2);
        for (const QString &id : back)
            QVERIFY(f.bypassed(id));
        f.canvas.setFrameSwitch("f1", true);
        for (const QString &id : back)
            QVERIFY(!f.bypassed(id));
    }

    void thePanelItemFollowsItsFrame() {
        Fixture f;
        const QString panel = f.canvas.addPanelWithFrame(3000, 0, "f2");
        QVERIFY(!panel.isEmpty());
        QVERIFY(!f.canvas.addPanelFrame(panel, 0, "f2")); // once
        QVERIFY(!f.canvas.addPanelFrame(panel, 0, "nothing"));
        const auto items = [&] { return f.canvas.panels().value(0).toMap().value("sections").toList().value(0).toMap().value("items").toList(); };
        QCOMPARE(items().value(0).toMap().value("frame").toString(), QString("f2"));
        QCOMPARE(items().value(0).toMap().value("status").toString(), QString("ok"));
        // Only the frame is written.
        const QJsonObject written = f.canvas.document().layout.value("panels").toArray().at(0).toObject().value("sections").toArray().at(0)
                                        .toObject().value("items").toArray().at(0).toObject();
        QCOMPARE(written, (QJsonObject{{"frame", "f2"}}));
        QVERIFY(Document::load(f.canvas.document().save()).ok());
        f.canvas.renameFrame("f2", "Sharpen");
        QCOMPARE(f.canvas.frameSwitch("f2").value("title").toString(), QString("Sharpen"));
        // A copy of the Frame's node takes a panel of its switch along, on the new Frame.
        f.canvas.select({"c"});
        const QString text = f.canvas.copySelection();
        f.canvas.setPointer(4000, 100);
        f.canvas.paste(text, false);
        QCOMPARE(f.canvas.panels().size(), 2);
        const QString copied = f.canvas.panels().value(1).toMap().value("sections").toList().value(0).toMap().value("items").toList()
                                   .value(0).toMap().value("frame").toString();
        QCOMPARE(copied, f.canvas.frames().last().toMap().value("id").toString());
        // A deleted Frame's switch leaves the panels in the same step: its id is the next Frame's.
        const int steps = f.steps();
        f.canvas.deleteFrame("f2");
        QCOMPARE(f.steps(), steps + 1);
        QCOMPARE(items().size(), 0);
        f.canvas.undo();
        QCOMPARE(items().size(), 1);
    }

    void theCheckSaysWhatWouldStarve() {
        Fixture f;
        const auto said = [&](const QString &frame) { return f.canvas.frameSwitch(frame).value("warning").toString(); };
        QCOMPARE(said("f3"), QString()); // after a pause, not on the edit's path
        QTRY_VERIFY(!said("f3").isEmpty());
        const QString warning = said("f3");
        QVERIFY2(warning.contains("Invert (inv)") && warning.contains("image"), qPrintable(warning));
        QCOMPARE(said("f1"), QString());
        // And the same while the Frame is off.
        f.canvas.setFrameSwitch("f3", false);
        QTest::qWait(450);
        QCOMPARE(said("f3"), warning);
    }

    void aFrameBypassedByHandTakesNothingIn() {
        Fixture f;
        f.canvas.select({"c"});
        f.canvas.toggleMode("bypass");
        QCOMPARE(f.state("f2"), QString("off"));
        f.moveTo("out", 700, 350);
        QVERIFY(!f.bypassed("out"));
        QCOMPARE(f.taken("f2"), QStringList());
    }

    void groupingAcrossAnOffFramesEdgeKeepsThemBypassed() {
        Fixture f;
        f.moveTo("out", -800, 0);
        f.canvas.setFrameSwitch("f1", false);
        f.canvas.select({"a", "out"}); // the instance stands at the selection's corner, outside the Frame
        const int steps = f.steps();
        const QString instance = f.canvas.groups()->makeGroup(false);
        QVERIFY(!instance.isEmpty());
        QCOMPARE(f.steps(), steps + 1);
        QVERIFY(!f.bypassed(instance));
        const Document document = f.canvas.document();
        const GroupDefinition group = *document.group(document.graph.nodes.value(instance).type);
        QCOMPARE(group.nodes.value("a").mode, NodeMode::Bypass);
        QCOMPARE(group.nodes.value("out").mode, NodeMode::Normal);
    }

    void theKeysSwitchTheSmallestFrameOfTheSelection() {
        Fixture f;
        QCOMPARE(f.canvas.frameOfSelection(), QString());
        f.canvas.select({"a", "b"});
        QCOMPARE(f.canvas.frameOfSelection(), QString("f1"));
        f.canvas.select({"a", "out"});
        QCOMPARE(f.canvas.frameOfSelection(), QString());
        QCOMPARE(f.canvas.frameOfNode("c"), QString("f2")); // a node's menu goes by its node
    }
};

QTEST_MAIN(TestFrameSwitch)
#include "test_frame_switch.moc"
