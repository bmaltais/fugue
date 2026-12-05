// Tagged links (docs/canvas-look.md 8.4) in the real window (Main.qml, offscreen): a tagged link draws no long wire at rest, only a stub
// and the source's title at each end; selecting a node at either end (or the link) draws the wire in full; J on a stub goes along the
// link; a click on a stub selects the link. The model's rules are test_link_tags; this is what only the window shows.
//
// FUGUE_SHOT_DIR=<dir> also writes the pictures (skipped otherwise): the scene as plain wires and as tags, in a dark and a light theme, at 100%
// and 50%, with the source selected, and right to left.

#include <QAccessible>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickStyle>
#include <QtTest>

#include "canvas_app.h"
#include "../test_shard.h"

using namespace canvas_test;

namespace {

// Prompt and Seed (an Inputs frame) feed three readers. `%LINKS%` is the layout's links: the tags, or nothing.
const QByteArray kScene = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox in a misty birch wood at dawn"}},
    "seed": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 4818231}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}, "seed": {"from": "seed.value"}, "steps": 8}},
    "refine": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}, "prompt": {"from": "prompt.text"}, "seed": {"from": "seed.value"}, "strength": 0.4}},
    "detail": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}, "seed": {"from": "seed.value"}, "steps": 20}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [56, 90], "title": "Prompt"}, "seed": {"pos": [56, 250], "title": "Seed"},
                       "gen": {"pos": [400, 50], "title": "Generate Image"}, "refine": {"pos": [700, 50], "title": "Refine"},
                       "detail": {"pos": [700, 420], "title": "Detail"}},
             "frames": [{"id": "f1", "title": "Inputs", "rect": [20, 20, 240, 330], "color": "blue", "nodes": ["prompt", "seed"]}],
             "links": %LINKS%,
             "view": {"center": [480, 330], "zoom": 1}}
})";

const char *kTags = R"({"gen.prompt": {"tag": true}, "gen.seed": {"tag": true}, "refine.prompt": {"tag": true}, "refine.seed": {"tag": true},
                       "detail.prompt": {"tag": true}, "detail.seed": {"tag": true}})";

QByteArray scene(bool tagged) { return QByteArray(kScene).replace("%LINKS%", tagged ? kTags : "{}"); }

// `pairs` Text nodes each feeding a Generate Image, every link tagged: more links than the casing layer draws (64) in a Select all.
QByteArray manyTagged(int pairs) {
    QJsonObject nodes, layoutNodes, links;
    for (int i = 0; i < pairs; ++i) {
        const QString text = QStringLiteral("t%1").arg(i), gen = QStringLiteral("g%1").arg(i);
        nodes.insert(text, QJsonObject{{"type", "fugue/text"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"text", "a fox"}}}});
        nodes.insert(gen, QJsonObject{{"type", "fugue/generate-image"}, {"version", "1.0.0"},
                                      {"inputs", QJsonObject{{"prompt", QJsonObject{{"from", text + ".text"}}}}}});
        layoutNodes.insert(text, QJsonObject{{"pos", QJsonArray{(i % 8) * 760, (i / 8) * 440}}, {"title", QStringLiteral("Prompt %1").arg(i)}});
        layoutNodes.insert(gen, QJsonObject{{"pos", QJsonArray{(i % 8) * 760 + 330, (i / 8) * 440 + 40}}});
        links.insert(gen + ".prompt", QJsonObject{{"tag", true}});
    }
    return QJsonDocument(QJsonObject{{"fugue", 1},
                                     {"graph", QJsonObject{{"nodes", nodes}}},
                                     {"layout", QJsonObject{{"nodes", layoutNodes}, {"links", links}, {"view", QJsonObject{{"center", QJsonArray{3000, 1800}}, {"zoom", 0.4}}}}}})
        .toJson();
}

} // namespace

class TestLinkTagsWindow : public QObject {
    Q_OBJECT

    std::unique_ptr<App> m_app;
    App &app() { return *m_app; }

    QQuickItem *wires() { return item(app().window->contentItem(), "wires"); }
    QQuickItem *marks() { return item(app().window->contentItem(), "tagMarks"); }
    int count(QQuickItem *repeater) { return repeater ? repeater->property("count").toInt() : -1; }
    QQuickItem *at(QQuickItem *repeater, int i) {
        QQuickItem *found = nullptr;
        QMetaObject::invokeMethod(repeater, "itemAt", Q_RETURN_ARG(QQuickItem *, found), Q_ARG(int, i));
        return found;
    }
    int visibleWires() {
        int n = 0;
        for (int i = 0; i < count(wires()); ++i)
            n += at(wires(), i)->isVisible();
        return n;
    }
    // The model's own marks, found by id.
    QVariantMap mark(const QString &id) {
        for (const QVariant &m : app().model.tagMarks())
            if (m.toMap().value("id") == id)
                return m.toMap();
        return {};
    }
    void settle(bool tagged) {
        app().model.setDocument(load(scene(tagged)));
        app().model.setView(480, 330, 1);
        QMetaObject::invokeMethod(app().canvas, "applyView");
        app().canvas->forceActiveFocus();
    }

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        m_app = std::make_unique<App>(load(scene(true)));
        QVERIFY(app().open());
    }
    void cleanupTestCase() { m_app.reset(); }
    void init() {
        settle(true);
        QTest::mouseMove(app().window, app().screen(850, 600)); // the pointer on nothing
        QTRY_COMPARE(count(wires()), 7);
    }
    void cleanup() {
        if (m_app) // the pictures test took it down
            QVERIFY2(app().warnings.isEmpty(), qPrintable(app().warnings.join('\n')));
    }

    void aTaggedLinkDrawsNoLongWireAtRestOnlyStubsAndTitles() {
        QCOMPARE(visibleWires(), 1); // six tagged links draw no long path: only the plain wire into Refine
        // One stub per reader, one for each of the two sources, and each with the source's title: whole, or not at all (a six-character
        // title is never "P...t"; a mark with no room shows its stub and says the title in its tooltip).
        QTRY_COMPARE(count(marks()), 8);
        QStringList titles;
        for (int i = 0; i < count(marks()); ++i) {
            const QList<QQuickItem *> parts = at(marks(), i)->childItems();
            for (QQuickItem *part : parts)
                if (part->property("text").isValid() && part->isVisible())
                    titles << part->property("text").toString();
        }
        int shown = 0, hidden = 0;
        for (const QVariant &value : app().model.tagMarks()) {
            const QVariantMap mark = value.toMap();
            const QString text = mark.value("text").toString();
            QVERIFY2(text.isEmpty() || text == mark.value("title").toString(), qPrintable(text)); // whole or nothing
            QCOMPARE(mark.value("elided").toBool(), text.isEmpty());
            (text.isEmpty() ? hidden : shown)++;
        }
        QVERIFY(shown >= 4);
        QCOMPARE(titles.size(), shown); // the window draws what the model says, and no hidden title
        for (const QString &title : titles)
            QVERIFY(title == "Prompt" || title == "Seed");
        QCOMPARE(shown + hidden, 8);
        // The same scene with no tags draws all seven wires.
        settle(false);
        QTRY_COMPARE(visibleWires(), 7);
        QTRY_COMPARE(count(marks()), 0);
    }

    void selectingANodeAtEitherEndDrawsItsWiresInFull() {
        app().model.select({"seed"});
        QTRY_VERIFY(app().canvas->property("highlightRows").toList().size() == 3); // its three links, with the casing
        QTRY_COMPARE(count(marks()), 4); // Seed's own stub and its three reader stubs are gone; Prompt's stay
        for (const QVariant &row : app().canvas->property("highlightRows").toList())
            QCOMPARE(app().model.links()->data(app().model.links()->index(row.toInt()), LinkList::FromNode).toString(), QStringLiteral("seed"));
        // A reader at the other end does the same for its own links.
        app().model.select({"refine"});
        QTRY_VERIFY(app().canvas->property("highlightRows").toList().size() >= 3); // prompt, seed and gen into it
        QTRY_COMPARE(count(marks()), 4); // the two sources' stubs go (a wire leaves each); the other readers' stay
        app().model.select({});
        QTRY_COMPARE(count(marks()), 8);
        QTRY_VERIFY(app().canvas->property("highlightRows").toList().isEmpty());
    }

    void aClickOnAStubSelectsTheLinkAndTheLongWireShows() {
        const QVariantMap stub = mark("t:detail.prompt");
        QVERIFY(!stub.isEmpty());
        const QPointF on(stub.value("x").toReal() - 20, stub.value("y").toReal() + 6); // on the stub, 6 off its line
        QTest::mouseMove(app().window, app().screen(on.x() - 10, on.y() - 30));
        QTest::mouseMove(app().window, app().screen(on.x(), on.y()));
        QTRY_COMPARE(app().canvas->property("hoverLink").toMap().value("mark").toString(), QStringLiteral("t:detail.prompt"));
        // The pointer over the stub: J goes along its link, here to the source.
        QCOMPARE(app().model.jumps()->hovered().value("node").toString(), QStringLiteral("detail"));
        QTest::mouseClick(app().window, Qt::LeftButton, {}, app().screen(on.x(), on.y()));
        QCOMPARE(app().model.linkSelectionRows().size(), 1);
        QVERIFY(app().model.selectedIds().isEmpty()); // a link, not a node
        QTRY_VERIFY(app().canvas->property("highlightRows").toList().contains(app().model.linkSelectionRows().first()));
        QTRY_COMPARE(count(marks()), 6); // its reader stub is a wire now, and so is the source's (a wire leaves that port)
        // The picked wire is drawn over the nodes too, and both ends are ringed; with nothing picked, neither.
        const int picked = app().model.linkSelectionRows().first();
        QTRY_COMPARE(app().canvas->property("pickedRows").toList(), QVariantList{picked});
        const QModelIndex wire = app().model.links()->index(picked);
        const QVariantList ends = app().canvas->property("linkEnds").toList();
        QCOMPARE(ends.size(), 2);
        QCOMPARE(ends.at(0).toMap().value("node"), app().model.links()->data(wire, LinkList::FromNode));
        QCOMPARE(ends.at(1).toMap().value("node"), app().model.links()->data(wire, LinkList::ToNode));
        // Both end port marks are drawn again on top, and a rebuilt model (a new node style) keeps the rings and marks.
        const auto shown = [this](const QString &name) {
            int found = 0;
            if (const QQuickItem *layer = item(app().window->contentItem(), "pickedWires"))
                for (const QQuickItem *child : layer->childItems())
                    found += child->objectName() == name && child->isVisible();
            return found;
        };
        QTRY_COMPARE(shown("linkEndRing"), 2);
        QTRY_COMPARE(shown("pickedPort"), 2);
        const QString style = app().model.nodeStyle();
        app().model.setNodeStyle(style == "compact" ? QStringLiteral("flat") : QStringLiteral("compact"));
        QTRY_COMPARE(shown("linkEndRing"), 2);
        QTRY_COMPARE(shown("pickedPort"), 2);
        app().model.setNodeStyle(style);
        QTRY_COMPARE(shown("linkEndRing"), 2);
        app().model.clearLinkSelection();
        QTRY_VERIFY(app().canvas->property("linkEnds").toList().isEmpty());
        QVERIFY(app().canvas->property("pickedRows").toList().isEmpty());
        app().model.selectLinks({picked});
        // J, with the pointer on a stub, is the jump along the link.
        app().model.select({});
        QTest::mouseMove(app().window, app().screen(on.x() + 2, on.y() + 4));
        QTRY_COMPARE(app().model.jumps()->hovered().value("node").toString(), QStringLiteral("detail"));
        app().key(Qt::Key_J);
        QCOMPARE(app().model.selectedIds(), QStringList{"prompt"});
    }

    void theTagCommandsRunFromTheirKeys() {
        app().model.select({"prompt"});
        app().key(Qt::Key_T); // untags the three links that leave Prompt
        QCOMPARE(app().model.taggedCount(), 3);
        app().key(Qt::Key_T);
        QCOMPARE(app().model.taggedCount(), 6);
        app().key(Qt::Key_L, Qt::ShiftModifier); // Show tagged
        QVERIFY(app().model.showTagged());
        QTRY_COMPARE(visibleWires(), 7);
        QCOMPARE(count(marks()), 0);
        app().key(Qt::Key_L, Qt::ShiftModifier);
        QVERIFY(!app().model.showTagged());
        QTRY_COMPARE(visibleWires(), 4); // Prompt is still selected: its three links are wires, and the plain one
        app().model.select({});
        QTRY_COMPARE(visibleWires(), 1);
    }

    void theMapTierDrawsFaintWiresAndNoStubs() {
        app().model.setView(480, 330, 0.4);
        QMetaObject::invokeMethod(app().canvas, "applyView");
        QTRY_COMPARE(app().canvas->property("tier").toInt(), 1);
        QTRY_COMPARE(count(marks()), 0);
        QTRY_COMPARE(visibleWires(), 7);
        for (int i = 0; i < count(wires()); ++i)
            if (at(wires(), i)->property("tagged").toBool())
                QCOMPARE(at(wires(), i)->opacity(), 0.3);
            else
                QCOMPARE(at(wires(), i)->opacity(), 0.8);
    }


    // After Select all, a tagged link must still be drawn: the casing layer lights no more than 64 wires, and it was the only thing that
    // drew a tagged link's wire.
    void aSelectAllOfMoreThanSixtyFourTaggedLinksDrawsEveryWire() {
        app().model.setDocument(load(manyTagged(72)));
        app().model.setView(3000, 1800, 1);
        QMetaObject::invokeMethod(app().canvas, "applyView");
        QTRY_COMPARE(count(wires()), 72);
        QCOMPARE(visibleWires(), 0); // at rest: stubs only
        app().model.selectAll();
        QTRY_COMPARE(visibleWires(), 72);
        QVERIFY(app().canvas->property("highlightRows").toList().isEmpty()); // too many to light: the wires themselves are drawn
        QTRY_COMPARE(count(marks()), 0); // and no stub is left beside a wire
        app().model.select({});
        QTRY_COMPARE(visibleWires(), 0);
        QTRY_VERIFY(count(marks()) > 0);
    }

    // A short tagged link: the middle of its (hidden) wire is inside both stubs. Hovering the tag shows no cut handle, and a click on it
    // selects the link instead of removing it.
    void aClickOnATagOfAShortLinkNeverCutsIt() {
        const char *pair = R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}},
            "b": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "a.text"}}}}},
            "layout": {"nodes": {"a": {"pos": [100, 100], "title": "Prompt"}, "b": {"pos": [600, 100]}}, "links": {"b.prompt": {"tag": true}}}})";
        app().model.setDocument(load(pair));
        app().model.setView(480, 330, 1);
        QMetaObject::invokeMethod(app().canvas, "applyView");
        QTRY_COMPARE(count(marks()), 2);
        // Put b's input level with a's output and 70 along from it: the middle of the wire is then in the stubs of both ends.
        const QRectF a = app().model.nodeRect("a");
        QVariantMap out = mark("s:a.text"), in = mark("t:b.prompt");
        app().model.beginMove("b");
        app().model.moveBy(a.right() + 70 - app().model.nodeRect("b").left(), out.value("y").toReal() - in.value("y").toReal());
        app().model.endMove();
        QTRY_COMPARE(count(marks()), 2);
        out = mark("s:a.text");
        in = mark("t:b.prompt");
        const QPointF middle((out.value("x").toReal() + in.value("x").toReal()) / 2, out.value("y").toReal());
        QVERIFY(mark("s:a.text").value("hit").toRectF().contains(middle) && mark("t:b.prompt").value("hit").toRectF().contains(middle));
        QTest::mouseMove(app().window, app().screen(middle.x() - 10, middle.y() - 30));
        QTest::mouseMove(app().window, app().screen(middle.x(), middle.y()));
        QTRY_VERIFY(!app().canvas->property("hoverLink").toMap().value("mark").toString().isEmpty());
        QQuickItem *handle = item(app().window->contentItem(), "cutHandle");
        QVERIFY(handle);
        QVERIFY(!handle->isVisible());
        QTest::mouseClick(app().window, Qt::LeftButton, {}, app().screen(middle.x(), middle.y()));
        QVERIFY(app().model.linkRowInto("b", "prompt") >= 0); // the link is still there
        QCOMPARE(app().model.linkSelectionRows().size(), 1); // selected, as a click on a tag does
        // The selected link is a wire now, under the pointer: still no handle there, so a second click does not cut it. The 1 px move
        // looks again at what is under the pointer (a frame does too, at no set time).
        QTRY_COMPARE(count(marks()), 0);
        const QPoint again = app().screen(middle.x(), middle.y()) + QPoint(1, 0);
        QTest::mouseMove(app().window, again);
        QTRY_VERIFY(app().canvas->property("hoverLink").toMap().contains("row"));
        QVERIFY(app().canvas->property("hoverLink").toMap().value("mark").toString().isEmpty());
        QVERIFY(!handle->isVisible());
        QTest::mouseClick(app().window, Qt::LeftButton, {}, again);
        QVERIFY(app().model.linkRowInto("b", "prompt") >= 0);
        // Away and back: it is a wire like any other.
        QTest::mouseMove(app().window, again + QPoint(0, -40));
        QTest::mouseMove(app().window, again);
        QTRY_VERIFY(handle->isVisible());
    }

    void escapeLetsGoOfTheSelectedLinksAndLeavesTheNodesAlone() {
        app().model.selectLinks({app().model.linkRowInto("detail", "prompt")});
        QCOMPARE(app().model.linkSelectionRows().size(), 1);
        app().key(Qt::Key_Escape);
        QVERIFY(app().model.linkSelectionRows().isEmpty());
        // With nodes selected and no link, Escape does what it did: it leaves the selection.
        app().model.select({"gen"});
        app().key(Qt::Key_Escape);
        QCOMPARE(app().model.selectedIds(), QStringList{"gen"});
    }

    // The links picked by a click are not Escape's alone: the same press is also what it was (Leave the group).
    void oneEscapeLeavesAGroupAndLetsGoOfTheSelectedLinksToo() {
        app().model.select({"gen", "refine"});
        const QString instance = app().model.groups()->makeGroup();
        QVERIFY2(!instance.isEmpty(), qPrintable(app().model.groups()->problem()));
        QVERIFY(app().model.groups()->enterGroup(instance));
        QVERIFY(app().model.inGroup());
        app().canvas->forceActiveFocus();
        const int inner = app().model.linkRowInto("refine", "image");
        QVERIFY(inner >= 0);
        app().model.selectLinks({inner});
        QCOMPARE(app().model.linkSelectionRows().size(), 1);
        app().key(Qt::Key_Escape);
        QVERIFY(!app().model.inGroup());
        QVERIFY(app().model.linkSelectionRows().isEmpty());
    }

    // With the links hidden (L) there is nothing to hold on to: the selection goes, and Escape is the window's.
    void hidingTheLinksLetsGoOfTheSelectedLinks() {
        app().model.selectLinks({app().model.linkRowInto("detail", "prompt")});
        QCOMPARE(app().model.linkSelectionRows().size(), 1);
        app().key(Qt::Key_L);
        QVERIFY(app().model.linksHidden());
        QVERIFY(app().model.linkSelectionRows().isEmpty());
        app().key(Qt::Key_L);
        QVERIFY(!app().model.linksHidden());
    }

    void selectNoneAlsoLetsGoOfTheSelectedLinks() {
        app().model.selectLinks({app().model.linkRowInto("detail", "prompt")});
        QVERIFY(app().model.selectedIds().isEmpty());
        QVERIFY(app().commands.isEnabled("edit.select-none")); // with only a link selected
        app().key(Qt::Key_A, Qt::AltModifier);
        QVERIFY(app().model.linkSelectionRows().isEmpty());
    }

    void eachTagIsNamedForAssistiveToolsAndPressedToSelectItsLink() {
        QTRY_COMPARE(count(marks()), 8);
        QStringList names;
        for (int i = 0; i < count(marks()); ++i) {
            QAccessibleInterface *face = QAccessible::queryAccessibleInterface(at(marks(), i));
            QVERIFY(face);
            QCOMPARE(face->role(), QAccessible::Button);
            names << face->text(QAccessible::Name);
        }
        QVERIFY2(names.contains("Tagged link from Seed to Generate Image, Seed"), qPrintable(names.join(" | ")));
        QVERIFY2(names.contains("Tagged links from Seed, 3 links"), qPrintable(names.join(" | ")));
        for (int i = 0; i < count(marks()); ++i) {
            QAccessibleInterface *face = QAccessible::queryAccessibleInterface(at(marks(), i));
            if (face->text(QAccessible::Name) != "Tagged link from Seed to Generate Image, Seed")
                continue;
            QVERIFY(face->actionInterface());
            face->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        }
        QCOMPARE(app().model.linkSelectionRows().size(), 1);
    }

    // Dragging a node changes the marks near it in place: the item of a mark that stays is the same item.
    void aMarkThatStaysKeepsItsItemWhenANodeMoves() {
        QTRY_COMPARE(count(marks()), 8);
        QList<QQuickItem *> before;
        for (int i = 0; i < count(marks()); ++i)
            before << at(marks(), i);
        app().model.beginMove("detail");
        for (int step = 1; step <= 5; ++step)
            app().model.moveBy(0, step * 4);
        app().model.endMove();
        QTest::qWait(100);
        QCOMPARE(count(marks()), 8);
        for (int i = 0; i < count(marks()); ++i)
            QVERIFY(before.contains(at(marks(), i)));
    }

    // FUGUE_SHOT_DIR=<dir>: the pictures. The same scene, plain and tagged, dark and light, 100% and 50%, the source selected, right to left.
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("FUGUE_SHOT_DIR is not set");
        QDir().mkpath(out);
        m_app.reset();
        struct Shot {
            QString name;
            QString theme;
            bool tagged;
            qreal zoom;
            QString select;
            bool rtl;
        };
        const QList<Shot> shots{
            {"dark_before_100", "ethereal", false, 1, "", false},       {"dark_after_100", "ethereal", true, 1, "", false},
            {"dark_before_50", "ethereal", false, 0.5, "", false},      {"dark_after_50", "ethereal", true, 0.5, "", false},
            {"dark_after_100_seed", "ethereal", true, 1, "seed", false}, {"dark_after_50_seed", "ethereal", true, 0.5, "seed", false},
            {"dark_after_100_rtl", "ethereal", true, 1, "", true},      {"dark_after_100_seed_rtl", "ethereal", true, 1, "seed", true},
            {"light_before_100", "flexoki-light", false, 1, "", false}, {"light_after_100", "flexoki-light", true, 1, "", false},
            {"light_before_50", "flexoki-light", false, 0.5, "", false}, {"light_after_50", "flexoki-light", true, 0.5, "", false},
            {"light_after_100_seed", "flexoki-light", true, 1, "seed", false}, {"light_after_50_seed", "flexoki-light", true, 0.5, "seed", false},
            {"light_after_100_rtl", "flexoki-light", true, 1, "", true},
        };
        for (const Shot &shot : shots) {
            Look look;
            look.theme = shot.theme;
            App picture(load(scene(shot.tagged)), {}, look);
            QVERIFY(picture.open());
            QGuiApplication::setLayoutDirection(shot.rtl ? Qt::RightToLeft : Qt::LeftToRight);
            picture.model.setView(480, 330, shot.zoom);
            QMetaObject::invokeMethod(picture.canvas, "applyView");
            if (!shot.select.isEmpty())
                picture.model.select({shot.select});
            QTest::mouseMove(picture.window, picture.screen(-400, -400)); // off the canvas
            QTest::qWait(400);
            QVERIFY(test_support::grab(picture.window).save(out + "/" + shot.name + ".png"));
            QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        }
        // A Select all of more tagged links than the casing layer lights (64): every wire is drawn, and none is left as a stub.
        for (const QString &theme : {QStringLiteral("ethereal"), QStringLiteral("flexoki-light")}) {
            Look look;
            look.theme = theme;
            App picture(load(manyTagged(72)), {}, look);
            QVERIFY(picture.open());
            picture.model.setView(1500, 800, 0.5);
            QMetaObject::invokeMethod(picture.canvas, "applyView");
            QTest::mouseMove(picture.window, picture.screen(-400, -400));
            QTest::qWait(300);
            QVERIFY(test_support::grab(picture.window).save(out + "/" + (theme == "ethereal" ? "dark" : "light") + "_72_rest.png"));
            picture.model.selectAll();
            QTest::qWait(400);
            QVERIFY(test_support::grab(picture.window).save(out + "/" + (theme == "ethereal" ? "dark" : "light") + "_72_select_all.png"));
        }
    }
};

FUGUE_TEST_MAIN(TestLinkTagsWindow, QGuiApplication)
#include "test_link_tags_window.moc"
