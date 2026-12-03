// Tagged links (docs/canvas-look.md 8.4) in the real window (Main.qml, offscreen): a tagged link draws no long wire at rest, only a stub
// and the source's title at each end; selecting a node at either end (or the link) draws the wire in full; J on a stub goes along the
// link; a click on a stub selects the link. The model's rules are test_link_tags; this is what only the window shows.
//
// FUGUE_SHOT_DIR=<dir> also writes the pictures (skipped otherwise): the scene as plain wires and as tags, in a dark and a light theme, at 100%
// and 50%, with the source selected, and right to left.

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
        // One stub per reader, one for each of the two sources, and each with the source's title.
        QTRY_COMPARE(count(marks()), 8);
        QStringList titles;
        for (int i = 0; i < count(marks()); ++i) {
            const QList<QQuickItem *> parts = at(marks(), i)->childItems();
            for (QQuickItem *part : parts)
                if (part->property("text").isValid())
                    titles << part->property("text").toString();
        }
        titles.sort();
        QCOMPARE(titles, (QStringList{"Prompt", "Prompt", "Prompt", "Prompt", "Seed", "Seed", "Seed", "Seed"}));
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
    }
};

FUGUE_TEST_MAIN(TestLinkTagsWindow, QGuiApplication)
#include "test_link_tags_window.moc"
