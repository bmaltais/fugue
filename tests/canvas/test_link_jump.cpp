// Jumping along a link (#838): from a port to the node at the other end, and back. At the model level (CanvasModel::jumps()):
// where each kind of port leads, the order the key steps through several targets, the history (per tab, per document, gone
// with a deleted node, never mistaken for a node that took its id), across a group's face, and that none of it edits.
//
// Seam: CanvasModel and its LinkJump with the real built-in node types and no window. The list and the keys are the window's;
// the commands and menus are checked by test_menus.

#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QUndoStack>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "canvas/link_jump.h"
#include "commands/command_registry.h"
#include "menu/menu_commands.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

// prompt feeds gen, join2 and join (placed top to bottom in that order, ids not alphabetical); gen feeds save; a and b are
// the two items of enc's references; gen.prompt has a reroute point on its wire.
const char *chain = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}, "steps": 8, "seed": 3}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "mode": "mute", "inputs": {"image": {"from": "gen.image"}, "name": "fox"}},
    "join": {"type": "fugue/text-concat", "version": "1.0.0", "mode": "bypass", "inputs": {"a": {"from": "prompt.text"}}},
    "join2": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "prompt.text"}}},
    "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/cat.png"}},
    "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/hat.png"}},
    "enc": {"type": "fugue/text-encode", "version": "1.3.0",
            "inputs": {"prompt": "x", "references": [{"from": "a.image"}, {"from": "b.image"}]}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [0, 100]}, "gen": {"pos": [300, 80]}, "save": {"pos": [640, 120]},
                       "join2": {"pos": [300, 350]}, "join": {"pos": [300, 600]},
                       "a": {"pos": [0, 900]}, "b": {"pos": [0, 1200]}, "enc": {"pos": [500, 900]}},
             "links": {"gen.prompt": {"points": [[150, 40], [200, 300]]}}}
})";

Document document(const char *json) {
    const Result<Document> loaded = Document::load(QByteArray(json));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

QVariantMap at(const QString &node, const QString &port, bool output = false, int item = -1) {
    return {{"node", node}, {"port", port}, {"output", output}, {"item", item}};
}

QStringList nodesOf(const QVariantList &destinations) {
    QStringList ids;
    for (const QVariant &d : destinations)
        ids << d.toMap().value("node").toString();
    return ids;
}

} // namespace

class TestLinkJump : public QObject {
    Q_OBJECT

    Registry m_registry;
    std::unique_ptr<CanvasModel> m_canvas;

    LinkJump &jumps() { return *m_canvas->jumps(); }
    QStringList selected() const { return m_canvas->selectedIds(); }
    // The workflow as the file would have it: what an edit would change.
    QByteArray saved() const { return m_canvas->document().save(); }
    // The first group on the chain: `gen` made a group (a card `card` in the chain, `gen` inside).
    QString makeGroupOfGen() {
        m_canvas->select({"gen"});
        const QString instance = m_canvas->groups()->makeGroup(false);
        if (instance.isEmpty())
            qFatal("no group: %s", qPrintable(m_canvas->groups()->problem()));
        return instance;
    }

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(m_registry); }
    void init() {
        m_canvas = std::make_unique<CanvasModel>(&m_registry);
        m_canvas->setDocument(document(chain));
    }

    void anInputLeadsToItsSource() {
        const QVariantList found = jumps().destinations(at("gen", "prompt"));
        QCOMPARE(nodesOf(found), QStringList{"prompt"});
        QCOMPARE(found.first().toMap().value("port").toString(), QStringLiteral("text"));
        QVERIFY(found.first().toMap().value("output").toBool());
        QVERIFY(jumps().canGo(at("gen", "prompt"), false));
        QVERIFY(!jumps().canGo(at("gen", "prompt"), true));
        QSignalSpy moved(m_canvas.get(), &CanvasModel::viewMoveRequested);
        QVERIFY(jumps().jump(at("gen", "prompt")));
        QCOMPARE(selected(), QStringList{"prompt"});
        QCOMPARE(moved.count(), 1); // brought into view
    }

    void aPortWithNoLinkOffersNothing() {
        QVERIFY(jumps().destinations(at("gen", "negative")).isEmpty());
        QVERIFY(jumps().destinations(at("save", "name")).isEmpty()); // a written value
        QVERIFY(jumps().destinations(at("save", "image", true)).isEmpty()); // an output nothing reads
        QVERIFY(jumps().destinations(at("nobody", "x")).isEmpty());
        QVERIFY(!jumps().canGo(at("gen", "negative"), false));
        QVERIFY(!jumps().jump(at("gen", "negative")));
        QVERIFY(!jumps().goFrom(at("gen", "negative")));
        QVERIFY(selected().isEmpty());
        QVERIFY(!jumps().canGoBack());
    }

    void aRerouteOnTheWireIsFollowed() {
        // The point sits in layout.links; the link is still prompt to gen.
        QVERIFY(m_canvas->document().layout.value("links").toObject().contains("gen.prompt"));
        QCOMPARE(nodesOf(jumps().destinations(at("gen", "prompt"))), QStringList{"prompt"});
        QCOMPARE(nodesOf(jumps().destinations(at("prompt", "text", true))).first(), QStringLiteral("gen"));
    }

    void anOutputWithSeveralTargetsHasAStableReadingOrder() {
        // Top to bottom on the canvas, not by id.
        const QStringList order{"gen", "join2", "join"};
        QCOMPARE(nodesOf(jumps().destinations(at("prompt", "text", true))), order);
        QCOMPARE(nodesOf(jumps().destinations(at("prompt", "text", true))), order);
        // Pressing the key again on the port steps on, and round.
        QStringList reached;
        for (int i = 0; i < 4; ++i) {
            QVERIFY(jumps().jump(at("prompt", "text", true)));
            reached << selected();
        }
        QCOMPARE(reached, (QStringList{"gen", "join2", "join", "gen"}));
        // With the pointer gone, the key goes on from the node it reached.
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"join2"});
        // A one-per-item input lists each item; a row names its one.
        QCOMPARE(nodesOf(jumps().destinations(at("enc", "references"))), (QStringList{"a", "b"}));
        QCOMPARE(nodesOf(jumps().destinations(at("enc", "references", false, 1))), QStringList{"b"});
    }

    void aJumpFromAListItemGoesToThatItemsSource() {
        QVERIFY(jumps().jump(at("enc", "references", false, 1)));
        QCOMPARE(selected(), QStringList{"b"});
        // The focused row stands for the port when nothing is pointed at.
        m_canvas->select({"enc"});
        m_canvas->setItemFocus("enc", "references", 0);
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"a"});
    }

    void aMutedOrBypassedTargetStillJumps() {
        QCOMPARE(m_canvas->document().graph.nodes.value("save").mode, NodeMode::Mute);
        QVERIFY(jumps().jump(at("gen", "image", true)));
        QCOMPARE(selected(), QStringList{"save"});
        QCOMPARE(m_canvas->document().graph.nodes.value("join").mode, NodeMode::Bypass);
        QVERIFY(jumps().jump(at("join", "a")));
        QCOMPARE(selected(), QStringList{"prompt"});
        QVERIFY(jumps().goFrom(at("save", "image"))); // from a muted node's input too
        QCOMPARE(selected(), QStringList{"gen"});
    }

    void backReturnsToTheNodeYouCameFrom() {
        QVERIFY(!jumps().canGoBack());
        QVERIFY(!jumps().back());
        QVERIFY(jumps().jump(at("gen", "prompt")));   // gen -> prompt
        QVERIFY(jumps().jump(at("prompt", "text", true))); // prompt -> gen
        QVERIFY(jumps().jump(at("prompt", "text", true))); // stepping on is not a new place
        QCOMPARE(selected(), QStringList{"join2"});
        QCOMPARE(jumps().depth(), 2);
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"prompt"});
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"gen"});
        QVERIFY(!jumps().canGoBack());
        QVERIFY(!jumps().back());
    }

    void aChoiceIsAskedForWithSeveralTargetsAndOneWithOne() {
        QSignalSpy asked(&jumps(), &LinkJump::choiceAsked);
        QVERIFY(jumps().goFrom(at("prompt", "text", true)));
        QCOMPARE(asked.count(), 1);
        QVERIFY(selected().isEmpty()); // nothing happens until one is picked
        const QVariantList offered = asked.first().at(0).toList();
        QCOMPARE(nodesOf(offered), (QStringList{"gen", "join2", "join"}));
        QVERIFY(offered.first().toMap().value("text").toString().contains("Generate"));
        QCOMPARE(asked.first().at(1).toString(), QStringLiteral("prompt"));
        QVERIFY(jumps().goTo(offered.at(2).toMap()));
        QCOMPARE(selected(), QStringList{"join"});
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"prompt"});
        // One target: no list.
        QVERIFY(jumps().goFrom(at("gen", "prompt")));
        QCOMPARE(asked.count(), 1);
        QCOMPARE(selected(), QStringList{"prompt"});
    }

    void aNodeDeletedSinceIsSkippedByBack() {
        QVERIFY(jumps().jump(at("gen", "prompt")));        // from gen
        QVERIFY(jumps().jump(at("join2", "a")));           // from join2
        QCOMPARE(jumps().depth(), 2);
        m_canvas->select({"join2"});
        m_canvas->deleteSelection();
        QCOMPARE(jumps().depth(), 1);
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"gen"});
        QVERIFY(!jumps().back());
    }

    void aNodeThatTakesTheIdOfADeletedOneIsNotTheOldPlace() {
        QVERIFY(jumps().jump(at("gen", "prompt"))); // came from gen
        Document whole = m_canvas->document();
        const Node old = whole.graph.nodes.take("gen");
        whole.graph.nodes.remove("save");
        m_canvas->commitWhole(whole, "delete");
        // A different node now has the id.
        whole = m_canvas->document();
        Node fresh = old;
        fresh.inputs.clear();
        whole.graph.nodes.insert("gen", fresh);
        m_canvas->commitWhole(whole, "again");
        QVERIFY(m_canvas->document().graph.nodes.contains("gen"));
        QVERIFY(!jumps().canGoBack());
        QVERIFY(!jumps().back());
        QCOMPARE(selected(), QStringList{"prompt"});
    }

    void aNewDocumentStartsWithNoHistory() {
        QVERIFY(jumps().jump(at("gen", "prompt")));
        QVERIFY(jumps().canGoBack());
        m_canvas->setDocument(document(chain)); // the same ids, another document
        QVERIFY(!jumps().canGoBack());
        QVERIFY(!jumps().back());
        QVERIFY(!jumps().jump({})); // no step to go on with either
    }

    void aTabKeepsItsOwnHistory() {
        QVERIFY(jumps().jump(at("gen", "prompt")));
        const LinkJump::Memory first = jumps().takeMemory(); // what Workflows does when another tab is shown
        QVERIFY(!jumps().canGoBack());
        m_canvas->setDocument(document(chain));
        QVERIFY(jumps().jump(at("gen", "image", true)));
        QCOMPARE(selected(), QStringList{"save"});
        const LinkJump::Memory second = jumps().takeMemory();
        m_canvas->setDocument(document(chain));
        jumps().setMemory(first);
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"gen"}); // the first tab's place, not the second's
        jumps().setMemory(second);
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"gen"});
        QCOMPARE(jumps().depth(), 0);
    }

    void jumpingIsNotAnEdit() {
        const QByteArray before = saved();
        const int steps = m_canvas->undoStack()->count();
        const int index = m_canvas->undoStack()->index();
        QSignalSpy edited(m_canvas.get(), &CanvasModel::edited);
        QVERIFY(jumps().jump(at("prompt", "text", true)));
        QVERIFY(jumps().jump(at("prompt", "text", true)));
        QVERIFY(jumps().jump(at("gen", "image", true)));
        QVERIFY(jumps().back());
        QVERIFY(jumps().back());
        QCOMPARE(edited.count(), 0);
        QCOMPARE(m_canvas->undoStack()->count(), steps);
        QCOMPARE(m_canvas->undoStack()->index(), index);
        QVERIFY(!m_canvas->undoStack()->canUndo());
        // The graph is as it was (the viewport is the one thing a jump moves).
        QCOMPARE(m_canvas->document().toJson().value("graph"), Document::load(before).value().toJson().value("graph"));
    }

    // The keyboard's way in: one node selected and no port to act on offers every link of the node in one list.
    void aSelectedNodeOffersItsLinksWhenNoPortIsPointedAt() {
        QSignalSpy asked(&jumps(), &LinkJump::choiceAsked);
        QVERIFY(!jumps().canJump({}));
        QVERIFY(!jumps().jump({}));
        m_canvas->select({"gen", "save"}); // two nodes: no one to offer links for
        QVERIFY(!jumps().canJump({}));
        m_canvas->select({"gen"});
        QVERIFY(jumps().canJump({}));
        QVERIFY(jumps().jump({}));
        QCOMPARE(asked.count(), 1);
        const QVariantList offered = asked.first().at(0).toList();
        // The inputs first (the source), then the outputs (the target), each saying which port it is.
        QCOMPARE(nodesOf(offered), (QStringList{"prompt", "save"}));
        QVERIFY(offered.at(0).toMap().value("text").toString().contains("\u2190"));
        QVERIFY(offered.at(1).toMap().value("text").toString().contains("\u2192"));
        QCOMPARE(selected(), QStringList{"gen"}); // nothing until one is picked
        QVERIFY(jumps().goTo(offered.at(1).toMap()));
        QCOMPARE(selected(), QStringList{"save"});
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"gen"});
        // One link: no list.
        m_canvas->select({"save"});
        QVERIFY(jumps().jump({}));
        QCOMPARE(asked.count(), 1);
        QCOMPARE(selected(), QStringList{"gen"});
        // A node with no link has nothing.
        Document whole = m_canvas->document();
        whole.graph.nodes["join"].inputs.clear();
        m_canvas->commitWhole(whole, "unlink");
        m_canvas->select({"join"});
        QVERIFY(!jumps().canJump({}));
        QVERIFY(!jumps().jump({}));
    }

    // A menu opened on a node by key (Shift+F10, the toolbar's "...") names the node and no port: the pointer's port is not its.
    void aMenuTargetWithANodeAndNoPortIgnoresThePointerAndTheFocusedRow() {
        jumps().setHovered(at("gen", "prompt"));
        m_canvas->select({"enc"});
        m_canvas->setItemFocus("enc", "references", 1);
        QVERIFY(jumps().portFor({{"node", "save"}}).isEmpty());
        QVERIFY(!jumps().canGo({{"node", "save"}}, false));
        QVERIFY(!jumps().goFrom({{"node", "save"}}));
        QVERIFY(selected() == QStringList{"enc"});
        // The key on that target offers the node's own links, not the hovered port's source.
        QSignalSpy asked(&jumps(), &LinkJump::choiceAsked);
        QVERIFY(jumps().jump({{"node", "save"}})); // one link: at once
        QCOMPARE(selected(), QStringList{"gen"});
        QVERIFY(jumps().jump({{"node", "gen"}}));
        QCOMPARE(asked.count(), 1);
        QCOMPARE(nodesOf(asked.first().at(0).toList()), (QStringList{"prompt", "save"}));
    }

    // The walk of the key ends when the person selects: a click on the node again, or on another, starts afresh.
    void aStepDoesNotOutliveTheSelection() {
        QSignalSpy asked(&jumps(), &LinkJump::choiceAsked);
        jumps().setHovered(at("prompt", "text", true));
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"gen"});
        m_canvas->select({"prompt"}); // the person selects the node the walk started from
        jumps().setHovered({});
        QVERIFY(jumps().jump({})); // no port: the node's links are offered, not the walk's next target
        QCOMPARE(asked.count(), 1);
        QCOMPARE(selected(), QStringList{"prompt"});
        // One link: the walk had one place; reselecting the node and pressing the key lists its links again.
        QVERIFY(jumps().jump(at("gen", "prompt")));
        QCOMPARE(selected(), QStringList{"prompt"});
        QVERIFY(jumps().jump({})); // nothing to step through: the node's links
        QCOMPARE(asked.count(), 2);
        m_canvas->select({"gen"});
        m_canvas->select({"prompt"});
        QVERIFY(jumps().jump({}));
        QCOMPARE(asked.count(), 3);
        // A step whose node is gone ends too.
        QVERIFY(jumps().jump(at("prompt", "text", true)));
        const QString reached = selected().first();
        m_canvas->select({reached});
        m_canvas->deleteSelection();
        QVERIFY(!jumps().canJump({}));
    }

    // The view moved under the still pointer: the port now under it is not the person's, so the key goes on with the walk.
    void aStillPointerKeepsTheWalksPort() {
        jumps().setHovered(at("prompt", "text", true));
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"gen"});
        jumps().setHovered(at("gen", "prompt")); // a socket slid under the pointer
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"join2"}); // the next target of prompt.text, not prompt (gen.prompt's source)
        jumps().pointerMoved(); // a real move
        jumps().setHovered(at("join2", "a"));
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"prompt"});
    }

    void titlesFollowTheLayoutOfTheLevelAndSameTitlesAreToldApart() {
        const QString card = makeGroupOfGen();
        Document whole = m_canvas->document();
        const QString group = whole.graph.nodes.value(card).type;
        QJsonObject groups = whole.layout.value("groups").toObject();
        QJsonObject level = groups.value(group).toObject();
        QJsonObject nodes = level.value("nodes").toObject();
        QJsonObject gen = nodes.value("gen").toObject();
        gen.insert("title", "My sampler");
        nodes.insert("gen", gen);
        level.insert("nodes", nodes);
        groups.insert(group, level);
        whole.layout.insert("groups", groups);
        QJsonObject top = whole.layout.value("nodes").toObject();
        for (const char *id : {"join", "join2"})
            top.insert(id, [&] { QJsonObject o = top.value(id).toObject(); o.insert("title", "Cat"); return o; }());
        whole.layout.insert("nodes", top);
        m_canvas->commitWhole(whole, "titles");
        const QString input = m_canvas->document().groups.value(group).inputs.first().name;
        const QVariantList in = jumps().destinations(at(card, input));
        QCOMPARE(in.at(1).toMap().value("title").toString(), QStringLiteral("My sampler"));
        QVERIFY(in.at(1).toMap().value("text").toString().startsWith("My sampler"));
        // Two nodes of one title in one list carry their ids.
        const QVariantList out = jumps().destinations(at("prompt", "text", true));
        QStringList words;
        for (const QVariant &d : out)
            words << d.toMap().value("text").toString();
        QVERIFY2(words.contains("Cat (join) \u203a A") && words.contains("Cat (join2) \u203a A"), qPrintable(words.join("|")));
    }

    void aPinThatAModelPickMadeGivesWayToRunOn() {
        Document whole = m_canvas->document();
        whole.graph.runOn = "local";
        whole.graph.nodes["join"].provider = "gx10";
        whole.graph.nodes["join2"].provider = "gx10";
        QJsonObject nodes = whole.layout.value("nodes").toObject();
        QJsonObject join = nodes.value("join").toObject();
        join.insert("host_pin", QJsonObject{{"host", "gx10"}}); // join's pin was made by a pick: automatic
        nodes.insert("join", join);
        whole.layout.insert("nodes", nodes);
        m_canvas->commitWhole(whole, "pins");
        QMap<QString, QString> pins;
        for (const QVariant &d : jumps().destinations(at("prompt", "text", true)))
            pins.insert(d.toMap().value("node").toString(), d.toMap().value("pin").toString());
        QCOMPARE(pins.value("join2"), QStringLiteral("gx10")); // its own, chosen
        QCOMPARE(pins.value("join"), QStringLiteral("local")); // gives way to Run on
    }

    void aJumpIsIgnoredWhileAGestureIsOn() {
        const QByteArray before = saved();
        const int steps = m_canvas->undoStack()->count();
        m_canvas->beginLinkDrag("prompt", "text", true);
        QVERIFY(!m_canvas->linkDrag().isEmpty());
        QVERIFY(!jumps().canJump(at("gen", "prompt")));
        QVERIFY(!jumps().jump(at("gen", "prompt")));
        QVERIFY(!jumps().goFrom(at("gen", "prompt")));
        QVERIFY(!jumps().back());
        QVERIFY(!m_canvas->linkDrag().isEmpty()); // the drag was not ended by the key
        m_canvas->endLinkDrag();
        QCOMPARE(m_canvas->undoStack()->count(), steps);
        QCOMPARE(saved(), before);
        QVERIFY(jumps().jump(at("gen", "prompt")));
    }

    // Jumps and undo: an edit and its undo leave the history; an undo that brings a deleted node back does not make it a place again.
    void undoLeavesTheHistoryAlone() {
        QVERIFY(jumps().jump(at("gen", "prompt")));
        QCOMPARE(jumps().depth(), 1);
        Document whole = m_canvas->document();
        whole.graph.nodes["save"].inputs.insert("name", InputValue::literal("other"));
        m_canvas->commitWhole(whole, "name");
        QCOMPARE(jumps().depth(), 1);
        m_canvas->undo();
        QCOMPARE(jumps().depth(), 1);
        QVERIFY(jumps().back());
        QCOMPARE(selected(), QStringList{"gen"});
        // The place was deleted, then restored by undo: not a place any more (a node that was away is not the one it was).
        QVERIFY(jumps().jump(at("gen", "prompt")));
        m_canvas->select({"gen"});
        m_canvas->deleteSelection();
        QCOMPARE(jumps().depth(), 0);
        m_canvas->undo();
        QVERIFY(m_canvas->document().graph.nodes.contains("gen"));
        QCOMPARE(jumps().depth(), 0);
        QVERIFY(!jumps().back());
    }

    // Out of a group, the other end is in reading order on the outer level, an item of a list says which, and a face output
    // without a label of its own is named as the inner port is.
    void crossingOutOfAGroupKeepsReadingOrderItemWordsAndLabels() {
        const QString card = makeGroupOfGen();
        Document whole = m_canvas->document();
        const QString output = whole.groups.value(whole.graph.nodes.value(card).type).outputs.first().name;
        QVERIFY(whole.groups.value(whole.graph.nodes.value(card).type).outputs.first().label.isEmpty());
        Node save2 = whole.graph.nodes.value("save");
        save2.mode = NodeMode::Normal;
        save2.inputs.insert("image", InputValue::link({card, output}));
        whole.graph.nodes.insert("save2", save2);
        whole.graph.nodes["enc"].inputs.insert("references", InputValue::list({InputValue::link({card, output}), InputValue::link({card, output})}));
        QJsonObject nodes = whole.layout.value("nodes").toObject();
        nodes.insert("save2", QJsonObject{{"pos", QJsonArray{640, -100}}});
        whole.layout.insert("nodes", nodes);
        m_canvas->commitWhole(whole, "more feeds");
        QVERIFY(m_canvas->groups()->enterGroup(card));
        const QVariantList out = jumps().destinations(at("gen", "image", true));
        QCOMPARE(nodesOf(out), (QStringList{"save2", "save", "enc", "enc"})); // by place on the outer level, not by id
        const QString first = out.at(2).toMap().value("text").toString(), second = out.at(3).toMap().value("text").toString();
        QVERIFY2(first != second, qPrintable(first + " | " + second));
        QVERIFY(first.contains("1") && second.contains("2"));
        // The card's output as a source, named as the inner port is named.
        QVERIFY(m_canvas->groups()->leaveGroup());
        const QString text = jumps().destinations(at("save", "image")).first().toMap().value("text").toString();
        QVERIFY2(text.endsWith("\u203a Image"), qPrintable(text));
    }

    // A group in a group: a port two levels down leads out through both faces, and a jump leaves both groups.
    void aNestedGroupIsCrossedThroughEachFace() {
        const QString outer = makeGroupOfGen();
        QVERIFY(m_canvas->groups()->enterGroup(outer));
        m_canvas->select({"gen"});
        const QString inner = m_canvas->groups()->makeGroup(false);
        QVERIFY2(!inner.isEmpty(), qPrintable(m_canvas->groups()->problem()));
        QVERIFY(m_canvas->groups()->enterGroup(inner));
        QCOMPARE(m_canvas->scope(), (QStringList{outer, inner}));
        const QVariantList in = jumps().destinations(at("gen", "prompt"));
        QCOMPARE(nodesOf(in), QStringList{"prompt"});
        QCOMPARE(in.first().toMap().value("scope").toStringList(), QStringList());
        QCOMPARE(nodesOf(jumps().destinations(at("gen", "image", true))), QStringList{"save"});
        QVERIFY(jumps().jump(at("gen", "prompt")));
        QVERIFY(m_canvas->scope().isEmpty());
        QCOMPARE(selected(), QStringList{"prompt"});
        // Back goes in again, two levels, to the node.
        QVERIFY(jumps().back());
        QCOMPARE(m_canvas->scope(), (QStringList{outer, inner}));
        QCOMPARE(selected(), QStringList{"gen"});
        // Inwards from the top: the outer card's input leads into the first group, one face at a time.
        QVERIFY(m_canvas->groups()->leaveGroup());
        QVERIFY(m_canvas->groups()->leaveGroup());
        const QString input = m_canvas->document().groups.value(m_canvas->document().graph.nodes.value(outer).type).inputs.first().name;
        const QVariantList into = jumps().destinations(at(outer, input));
        QCOMPARE(into.last().toMap().value("scope").toStringList(), QStringList{outer});
        QCOMPARE(into.last().toMap().value("node").toString(), inner);
    }

    // A walk goes on before the focused row of a list is asked: with a row focused on the node reached, J keeps stepping.
    void aWalkGoesOnBeforeTheFocusedRow() {
        Document whole = m_canvas->document();
        Node enc2 = whole.graph.nodes.value("enc");
        whole.graph.nodes.insert("enc2", enc2);
        QJsonObject nodes = whole.layout.value("nodes").toObject();
        nodes.insert("enc2", QJsonObject{{"pos", QJsonArray{900, 900}}});
        whole.layout.insert("nodes", nodes);
        m_canvas->commitWhole(whole, "enc2");
        jumps().setHovered(at("a", "image", true));
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"enc"});
        jumps().pointerMoved();
        jumps().setHovered({});
        m_canvas->setItemFocus("enc", "references", 1);
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"enc2"}); // the next target of a.image, not the source of enc's row 2 (b)
        QVERIFY(jumps().jump({}));
        QCOMPARE(selected(), QStringList{"enc"});
    }

    // A loaded document may hold a group that holds itself (only the compiler refuses it): nothing here ends in a loop.
    void groupsThatHoldThemselvesDoNotLoopTheJumpKeys() {
        for (const bool mutual : {false, true}) {
            const char *json = mutual ? R"({"fugue": 1,
              "graph": {"nodes": {"c": {"type": "local/a", "version": "1.0.0", "inputs": {}},
                                  "j": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "c.o"}}}}},
              "groups": {
                "local/a": {"version": "1.0.0", "name": "A", "inputs": [{"name": "i", "targets": ["me.i"]}],
                            "outputs": [{"name": "o", "from": "me.o"}],
                            "nodes": {"me": {"type": "local/b", "version": "1.0.0", "inputs": {}}}},
                "local/b": {"version": "1.0.0", "name": "B", "inputs": [{"name": "i", "targets": ["me.i"]}],
                            "outputs": [{"name": "o", "from": "me.o"}],
                            "nodes": {"me": {"type": "local/a", "version": "1.0.0", "inputs": {}}}}},
              "layout": {"nodes": {"c": {"pos": [0, 0]}, "j": {"pos": [300, 0]}}}})"
                                   : R"({"fugue": 1,
              "graph": {"nodes": {"c": {"type": "local/loop", "version": "1.0.0", "inputs": {}},
                                  "j": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "c.o"}}}}},
              "groups": {"local/loop": {"version": "1.0.0", "name": "Loop", "inputs": [{"name": "i", "targets": ["me.i"]}],
                            "outputs": [{"name": "o", "from": "me.o"}],
                            "nodes": {"me": {"type": "local/loop", "version": "1.0.0", "inputs": {}}}}},
              "layout": {"nodes": {"c": {"pos": [0, 0]}, "j": {"pos": [300, 0]}}}})";
            m_canvas->setDocument(document(json));
            m_canvas->select({"j"});
            QVERIFY(jumps().canJump({})); // the label of the source's port, through the faces
            QCOMPARE(nodesOf(jumps().destinations(at("j", "a"))), QStringList{"c"});
            QCOMPARE(nodesOf(jumps().destinations(at("c", "o", true))), (QStringList{"j", "me"}));
            QVERIFY(jumps().jump(at("j", "a")));
            QVERIFY(m_canvas->scope().isEmpty());
            QVERIFY(jumps().jump(at("c", "o", true)));
            QVERIFY(jumps().jump(at("c", "o", true)));
            QCOMPARE(m_canvas->scope().size(), 1); // into the group, one face at a time
            QVERIFY(m_canvas->groups()->enterGroup("me"));
            QVERIFY(!jumps().destinations(at("me", "o", true)).isEmpty()); // out through the face again
            QVERIFY(m_canvas->groups()->enterGroup("me"));
            QVERIFY(jumps().canJump(at("me", "o", true)));
            jumps().jump(at("me", "o", true)); // out through the faces: it ends
            jumps().jump(at("me", "i")); // an input that leads nowhere: it ends too
            QVERIFY(jumps().canGoBack());
        }
    }

    // The Canvas view's keys act on the picture, and its ShortcutOverride swallows a key whose owner acts on the Graph: the jump keys are.
    void theJumpKeysActOnTheGraphAndAreBoundToJ() {
        fugue::CommandRegistry registry;
        fugue::registerDefaultCommands(registry);
        fugue::registerMenuCommands(registry);
        registry.setContextActive("canvas", true);
        QVERIFY(registry.actsOnGraph("port.jump"));
        QVERIFY(registry.actsOnGraph("port.back"));
        for (const char *id : {"port.jump", "port.back"})
            registry.setHandler(QString::fromLatin1(id), [] {});
        QCOMPARE(registry.ownerOfPress(Qt::Key_J, Qt::NoModifier), QStringLiteral("port.jump"));
        QCOMPARE(registry.ownerOfPress(Qt::Key_J, Qt::ShiftModifier), QStringLiteral("port.back"));
    }

    // The user's own J on another command in the Graph's context wins, and Fugue says so with its other keymap problems.
    void aUserKeyOnJIsAKeymapProblemNotASilentLoss() {
        fugue::CommandRegistry registry;
        fugue::registerDefaultCommands(registry);
        fugue::registerMenuCommands(registry);
        registry.setContextActive("canvas", true);
        QVERIFY2(registry.problems().isEmpty(), qPrintable(registry.problems().join('\n')));
        registry.applyKeymap(R"({"add": [{"command": "node.pin", "key": "J"}]})");
        QVERIFY(registry.keys("node.pin").contains("J"));
        QStringList problems = registry.problems();
        QCOMPARE(problems.size(), 1);
        QVERIFY(problems.first().contains("port.jump") && problems.first().contains("node.pin"));
    }

    // --- across a group's face ---

    void aGroupCardsPortGoesOutAndIntoTheGroup() {
        const QString card = makeGroupOfGen();
        QVERIFY(m_canvas->scope().isEmpty());
        // The card's input: where its link comes from, then the inner node it feeds.
        const QString input = m_canvas->document().groups.value(m_canvas->document().graph.nodes.value(card).type).inputs.first().name;
        const QVariantList in = jumps().destinations(at(card, input));
        QCOMPARE(in.size(), 2);
        QCOMPARE(in.at(0).toMap().value("node").toString(), QStringLiteral("prompt"));
        QCOMPARE(in.at(1).toMap().value("node").toString(), QStringLiteral("gen"));
        QCOMPARE(in.at(1).toMap().value("crossing").toString(), QStringLiteral("into"));
        QVERIFY(jumps().jump(at(card, input)));
        QCOMPARE(selected(), QStringList{"prompt"});
        QVERIFY(jumps().jump(at(card, input)));
        QCOMPARE(m_canvas->scope(), QStringList{card});
        QCOMPARE(selected(), QStringList{"gen"});
        // The key goes round: back out to the first.
        QVERIFY(jumps().jump({}));
        QCOMPARE(m_canvas->scope(), QStringList());
        QCOMPARE(selected(), QStringList{"prompt"});
        // The card's output: the nodes after it, and the inner node that gives it.
        const QString output = m_canvas->document().groups.value(m_canvas->document().graph.nodes.value(card).type).outputs.first().name;
        const QVariantList out = jumps().destinations(at(card, output, true));
        QCOMPARE(nodesOf(out), (QStringList{"save", "gen"}));
    }

    void anExposedPortInsideLeavesTheGroupAndBackComesBackIn() {
        const QString card = makeGroupOfGen();
        QVERIFY(m_canvas->groups()->enterGroup(card));
        // gen.prompt is exposed: its other end is the outer link's, outside.
        const QVariantList out = jumps().destinations(at("gen", "prompt"));
        QCOMPARE(nodesOf(out), QStringList{"prompt"});
        QCOMPARE(out.first().toMap().value("crossing").toString(), QStringLiteral("out of"));
        QCOMPARE(nodesOf(jumps().destinations(at("gen", "image", true))), QStringList{"save"});
        QVERIFY(jumps().jump(at("gen", "prompt")));
        QVERIFY(m_canvas->scope().isEmpty());
        QCOMPARE(selected(), QStringList{"prompt"});
        // Back: into the group again, on the node the jump left.
        QVERIFY(jumps().back());
        QCOMPARE(m_canvas->scope(), QStringList{card});
        QCOMPARE(selected(), QStringList{"gen"});
    }

    void aGroupTheHistoryWasInCanBeGone() {
        const QString card = makeGroupOfGen();
        QVERIFY(m_canvas->groups()->enterGroup(card));
        QVERIFY(jumps().jump(at("gen", "prompt"))); // left the group from gen
        QVERIFY(jumps().canGoBack());
        m_canvas->select({card});
        m_canvas->deleteSelection();
        QVERIFY(!jumps().canGoBack());
        QVERIFY(!jumps().back());
    }

    void aPortWithNoOuterLinkStaysInsideWithNothingToOffer() {
        const QString card = makeGroupOfGen();
        // Unlink the card's input: the inner port has no other end.
        Document whole = m_canvas->document();
        const QString group = whole.graph.nodes.value(card).type;
        const QString input = whole.groups.value(group).inputs.first().name;
        whole.graph.nodes[card].inputs.remove(input);
        m_canvas->commitWhole(whole, "unlink");
        QVERIFY(m_canvas->groups()->enterGroup(card));
        QVERIFY(jumps().destinations(at("gen", "prompt")).isEmpty());
        QVERIFY(!jumps().jump(at("gen", "prompt")));
        QCOMPARE(m_canvas->scope(), QStringList{card});
    }

    void placesAreOnTheDestinationsWhenTheyDiffer() {
        Document whole = m_canvas->document();
        whole.graph.nodes["join"].provider = "gx10";
        m_canvas->commitWhole(whole, "pin");
        const QVariantList found = jumps().destinations(at("prompt", "text", true));
        QStringList pins;
        for (const QVariant &d : found)
            pins << d.toMap().value("pin").toString();
        QCOMPARE(pins, (QStringList{"", "", "gx10"}));
    }
};

QTEST_MAIN(TestLinkJump)
#include "test_link_jump.moc"
