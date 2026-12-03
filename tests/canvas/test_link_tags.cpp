// Tagged links (spec 4.5, docs/canvas-look.md 8.4): a link drawn as a stub with the source's title at each end. Two seams: the
// geometry and the collision rule (link_tags.cpp, on a few rectangles with a fixed text width), and the model (layout.links[key].tag:
// what is stored, what an edit, an undo, a paste or a rename does to it, which link is drawn as a wire). No window; the drawing is
// test_link_tags_window.

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "canvas/link_tags.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;
using linktags::End;
using linktags::Mark;

namespace {

// prompt (Text) feeds gen, join and join2; gen feeds save. Only prompt's three links are tagged: gen.prompt, join.a, join2.a.
const char *chain = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}, "steps": 8}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}, "name": "fox"}},
    "join": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "prompt.text"}}},
    "join2": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "prompt.text"}}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [0, 100], "title": "Prompt"}, "gen": {"pos": [400, 80]}, "save": {"pos": [800, 120]},
                       "join": {"pos": [400, 400]}, "join2": {"pos": [400, 600]}},
             "links": {"gen.prompt": {"tag": true}, "join.a": {"tag": true}, "join2.a": {"tag": true, "points": [[200, 300]]}}}
})";

Document document(const char *json) {
    const Result<Document> loaded = Document::load(QByteArray(json));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// A fixed width: 6 world units per character at 11, scaled with the size.
const std::function<qreal(const QString &, qreal)> sixPerChar = [](const QString &text, qreal px) { return text.size() * 6 * px / 11; };

End endAt(bool source, qreal x, qreal y, const QString &title) {
    End end;
    end.source = source;
    end.port = QPointF(x, y);
    end.title = title;
    end.row = 0;
    end.rows = {0};
    return end;
}

QJsonObject linksOf(const CanvasModel &canvas) { return canvas.document().layout.value("links").toObject(); }

} // namespace

class TestLinkTags : public QObject {
    Q_OBJECT

    Registry m_registry;
    std::unique_ptr<CanvasModel> m_canvas;

    int rowInto(const QString &node, const QString &input) const { return m_canvas->linkRowInto(node, input); }
    QStringList markIds() const {
        QStringList ids;
        for (const QVariant &mark : m_canvas->tagMarks())
            ids << mark.toMap().value("id").toString();
        ids.sort();
        return ids;
    }

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(m_registry); }
    void init() {
        m_canvas = std::make_unique<CanvasModel>(&m_registry);
        m_canvas->setDocument(document(chain));
    }

    // --- the geometry and the collision rule ---

    void aSourceStubLeavesRightAndAReaderStubArrivesFromTheLeft() {
        const QList<Mark> marks = linktags::place({endAt(true, 100, 50, "Seed"), endAt(false, 500, 50, "Seed")}, {}, 11, 1, sixPerChar);
        QCOMPARE(marks.size(), 2);
        const Mark &out = marks[0].end.source ? marks[0] : marks[1];
        const Mark &in = marks[0].end.source ? marks[1] : marks[0];
        QCOMPARE(out.dir, 1.0);
        QCOMPARE(out.labelX, 100 + linktags::stubLength + linktags::labelGap);
        QCOMPARE(in.dir, -1.0);
        QCOMPARE(in.labelX, 500 - linktags::stubLength - linktags::labelGap); // the title ends here and runs to the left
        QVERIFY(out.labelWidth > 0 && in.labelWidth > 0);
        QVERIFY(!out.elided);
    }

    void aLongTitleIsCappedAndItsTooltipSaysItWhole() {
        const QList<Mark> marks = linktags::place({endAt(true, 0, 0, "Negative prompt for portraits and faces")}, {}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].labelWidth, linktags::labelMax);
        QVERIFY(marks[0].elided);
    }

    void aTitleThatWouldRunIntoANodeIsShortenedThenHidden() {
        const End end = endAt(true, 0, 50, "Generate Image"); // 84 wide
        // A node 100 along the line: the title gets what is left of it, less the margin.
        QList<Mark> marks = linktags::place({end}, {QRectF(100, 0, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].labelWidth, 100 - linktags::labelMargin - (linktags::stubLength + linktags::labelGap));
        QVERIFY(marks[0].elided);
        // A node too close to leave `labelMin`: the stub stays, the title goes.
        marks = linktags::place({end}, {QRectF(60, 0, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].labelWidth, 0.0);
        QVERIFY(marks[0].elided);
        QVERIFY(marks[0].hit.width() >= linktags::stubLength); // still a tag to point at
        // A node off the line's band changes nothing.
        marks = linktags::place({end}, {QRectF(100, 200, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].labelWidth, 84 + 1.0);
        QVERIFY(!marks[0].elided);
        // A node behind the start (the port's own) is not in the way.
        marks = linktags::place({end}, {QRectF(-300, 0, 300, 200)}, 11, 1, sixPerChar);
        QVERIFY(!marks[0].elided);
    }

    void aTitleThatWouldRunIntoAnEarlierTitleGivesWay() {
        // A source's title runs right from x = 44, a reader's at x = 120 runs left from 76: they meet. The one placed first (the
        // upper, then the left) keeps its room; the stub of the other stays.
        const QList<Mark> marks = linktags::place({endAt(true, 0, 50, "Prompt"), endAt(false, 120, 50, "Seed")}, {}, 11, 1, sixPerChar);
        QCOMPARE(marks.size(), 2);
        QVERIFY(marks[0].end.source && marks[0].labelWidth > 0);
        QCOMPARE(marks[1].labelWidth, 0.0);
        QVERIFY(marks[1].elided);
        // Two rows apart do not meet.
        const QList<Mark> apart = linktags::place({endAt(true, 0, 50, "Prompt"), endAt(false, 120, 90, "Seed")}, {}, 11, 1, sixPerChar);
        QVERIFY(apart[0].labelWidth > 0 && apart[1].labelWidth > 0);
    }

    void theTitleKeepsEightPixelsOnScreenBelowThreeQuartersZoom() {
        QCOMPARE(linktags::fontSize(11, 1.0), 11.0);
        QCOMPARE(linktags::fontSize(11, 0.75), 11.0);
        QCOMPARE(linktags::fontSize(11, 0.5), 16.0); // 16 world units at 0.5 are 8 px on screen
        // The room grows with the size, so a short title is not elided by the floor alone.
        const QList<Mark> marks = linktags::place({endAt(true, 0, 0, "Seed")}, {}, 11, 0.5, sixPerChar);
        QCOMPARE(marks[0].fontPx, 16.0);
        QVERIFY(!marks[0].elided);
    }

    void theHitAreaIsAtLeastTwentyScreenPixelsTall() {
        for (const qreal zoom : {1.0, 0.5}) {
            const QList<Mark> marks = linktags::place({endAt(true, 0, 50, "Seed")}, {}, 11, zoom, sixPerChar);
            QVERIFY2(marks[0].hit.height() * zoom >= 20 - 1e-9, qPrintable(QString::number(zoom)));
            QVERIFY(marks[0].hit.contains(QPointF(linktags::stubLength / 2, 50 + 9 / zoom)));
        }
    }

    // --- what is stored ---

    void aTagIsAFlagOnTheLinkEntryAndNothingElseChanges() {
        const QByteArray before = m_canvas->document().save();
        QVERIFY(m_canvas->document().layout.value("links").toObject().value("gen.prompt").toObject().value("tag").toBool());
        // The workflow runs the same with the tags: they are layout (4.5), and what a run reads is the graph.
        Document plain = document(chain);
        plain.layout.remove("links");
        const auto graphOf = [](const QByteArray &bytes) { return QJsonDocument::fromJson(bytes).object().value("graph"); };
        QCOMPARE(graphOf(m_canvas->document().save()), graphOf(plain.save()));
        QCOMPARE(m_canvas->document().save(), before);
        const Result<Document> reloaded = Document::load(before);
        QVERIFY(reloaded.ok());
        QCOMPARE(reloaded.value().layout.value("links"), m_canvas->document().layout.value("links"));
    }

    void aLinkWithNoEntryIsAPlainWireAndAnOldFileIsUnchanged() {
        Document old = document(chain);
        old.layout.remove("links");
        m_canvas->setDocument(old);
        QCOMPARE(m_canvas->tagMarks().size(), 0);
        QCOMPARE(m_canvas->taggedCount(), 0);
        QVERIFY(!m_canvas->document().layout.contains("links")); // loading writes nothing
    }

    void aTagThatIsNotABooleanIsRefused() {
        const QByteArray bad = QByteArray(chain).replace(R"("gen.prompt": {"tag": true})", R"("gen.prompt": {"tag": "yes"})");
        const Result<Document> loaded = Document::load(bad);
        QVERIFY(!loaded.ok());
        QVERIFY2(loaded.error().message.contains("layout.links.gen.prompt.tag"), qPrintable(loaded.error().message));
    }

    void taggingAndUntaggingIsOneUndoStepEach() {
        const int row = rowInto("save", "image");
        QVERIFY(!m_canvas->isTagged(row));
        QVERIFY(m_canvas->setTagged({row}, true));
        QVERIFY(linksOf(*m_canvas).value("save.image").toObject().value("tag").toBool());
        QCOMPARE(m_canvas->undoText(), QStringLiteral("Tag links"));
        m_canvas->undo();
        QVERIFY(!linksOf(*m_canvas).contains("save.image"));
        QVERIFY(!m_canvas->isTagged(row));
        m_canvas->redo();
        QVERIFY(m_canvas->isTagged(row));
        // Untagging drops the entry when nothing else is in it, and keeps reroute points.
        QVERIFY(m_canvas->setTagged({row}, false));
        QCOMPARE(m_canvas->undoText(), QStringLiteral("Untag links"));
        QVERIFY(!linksOf(*m_canvas).contains("save.image"));
        QVERIFY(m_canvas->setTagged({rowInto("join2", "a")}, false));
        QCOMPARE(linksOf(*m_canvas).value("join2.a").toObject(), (QJsonObject{{"points", QJsonArray{QJsonArray{200, 300}}}}));
        QVERIFY(!m_canvas->setTagged({rowInto("join2", "a")}, false)); // already so: no step
    }

    void theTagCommandUntagsWhenAllAreTaggedElseTagsAll() {
        m_canvas->select({"prompt"}); // its three links leave it, all tagged
        QCOMPARE(m_canvas->tagTargets().size(), 3);
        QVERIFY(m_canvas->allTagged(m_canvas->tagTargets()));
        QVERIFY(m_canvas->toggleTag());
        QCOMPARE(m_canvas->taggedCount(), 0);
        QVERIFY(m_canvas->setTagged({rowInto("join", "a")}, true)); // one of three: a mixed lot tags them all
        QVERIFY(!m_canvas->allTagged(m_canvas->tagTargets()));
        QVERIFY(m_canvas->toggleTag());
        QCOMPARE(m_canvas->taggedCount(), 3);
        QVERIFY(m_canvas->allTagged(m_canvas->tagTargets()));
        // A link selected is the target, not the links of a node.
        m_canvas->selectLinks({rowInto("save", "image")});
        QCOMPARE(m_canvas->tagTargets(), QList<int>{rowInto("save", "image")});
        m_canvas->select({"gen"});
        QVERIFY(m_canvas->linkSelectionRows().isEmpty()); // a selection of nodes is not one of links
    }

    // --- copy, paste, duplicate, Tidy, rewire ---

    void aTagGoesWithItsLinkInACopyAndInAClone() {
        m_canvas->select({"prompt", "gen"});
        const QString text = m_canvas->copySelection();
        const QStringList pasted = m_canvas->paste(text);
        QCOMPARE(pasted.size(), 2);
        // The copy of gen reads the copy of prompt: that link is tagged, as the original is.
        int tagged = 0;
        for (const QString &id : pasted) {
            const int row = m_canvas->linkRowInto(id, "prompt");
            if (row >= 0 && m_canvas->isTagged(row))
                ++tagged;
        }
        QCOMPARE(tagged, 1);
        m_canvas->undo(); // one step
        QCOMPARE(m_canvas->taggedCount(), 3);
        // Duplicate (Ctrl+D) is the same path.
        m_canvas->select({"prompt", "join2"});
        const QStringList clones = m_canvas->cloneSelection();
        QCOMPARE(clones.size(), 2);
        QCOMPARE(m_canvas->taggedCount(), 4);
        // The copy of a tag with no points holds no empty `points`.
        const QJsonObject links = linksOf(*m_canvas);
        for (auto it = links.constBegin(); it != links.constEnd(); ++it)
            QVERIFY2(!it.value().toObject().contains("points") || !it.value().toObject().value("points").toArray().isEmpty(),
                     qPrintable(it.key()));
    }

    void paste_connectedKeepsTheTagOfALinkFromOutside() {
        m_canvas->select({"join"}); // reads prompt, which is not copied
        const QString text = m_canvas->copySelection();
        const QStringList plain = m_canvas->paste(text, false);
        QCOMPARE(plain.size(), 1);
        QVERIFY(m_canvas->linkRowInto(plain.first(), "a") < 0); // no link, so no tag entry either
        QVERIFY(!linksOf(*m_canvas).contains(plain.first() + ".a"));
        m_canvas->undo();
        const QStringList connected = m_canvas->paste(text, true);
        QCOMPARE(connected.size(), 1);
        const int row = m_canvas->linkRowInto(connected.first(), "a");
        QVERIFY(row >= 0);
        QVERIFY(m_canvas->isTagged(row));
    }

    void aTagStaysWithItsLinkWhenTheLinkIsReplaced() {
        const int row = rowInto("gen", "prompt");
        QVERIFY(m_canvas->isTagged(row));
        // Another source into the same input: the new link is not tagged.
        m_canvas->select({"join"}); // join is a Text Concat: its output is text, as gen.prompt takes
        QVERIFY(m_canvas->connectPorts("join", "text", "gen", "prompt"));
        const int now = rowInto("gen", "prompt");
        QVERIFY(now >= 0);
        QVERIFY(!m_canvas->isTagged(now));
        QVERIFY(!linksOf(*m_canvas).contains("gen.prompt"));
    }

    void tidyKeepsATagAndDropsOnlyTheBend() {
        m_canvas->selectAll();
        QVERIFY(m_canvas->tidySelection());
        QCOMPARE(m_canvas->taggedCount(), 3);
        QVERIFY(!linksOf(*m_canvas).value("join2.a").toObject().contains("points"));
    }

    // --- what is drawn ---

    void everyTaggedLinkIsAStubAtRestWithOneMarkPerEnd() {
        // Three readers and one source port: three reader marks and one source mark.
        QCOMPARE(markIds(), (QStringList{"s:prompt.text", "t:gen.prompt", "t:join.a", "t:join2.a"}));
        for (const QVariant &value : m_canvas->tagMarks()) {
            const QVariantMap mark = value.toMap();
            QCOMPARE(mark.value("title").toString(), QStringLiteral("Prompt")); // the source's title, at both ends
            QCOMPARE(mark.value("dir").toReal(), mark.value("source").toBool() ? 1.0 : -1.0);
        }
        QCOMPARE(m_canvas->tagMarks().first().toMap().value("rows").toList().size() >= 1, true);
    }

    void aNodeAtEitherEndDrawsItsLinksAsWires() {
        m_canvas->select({"gen"}); // a reader of prompt
        // That link is a wire now: its reader mark and the source's mark (a wire leaves that port) are gone, the others stay.
        QCOMPARE(markIds(), (QStringList{"t:join.a", "t:join2.a"}));
        m_canvas->select({"prompt"});
        QCOMPARE(markIds(), QStringList());
        m_canvas->select({"save"}); // an end of no tagged link
        QCOMPARE(markIds().size(), 4);
    }

    void aSelectedLinkAndShowTaggedDrawWires() {
        m_canvas->selectLinks({rowInto("join", "a")});
        QCOMPARE(markIds(), (QStringList{"t:gen.prompt", "t:join2.a"}));
        m_canvas->select({});
        QCOMPARE(markIds().size(), 4);
        m_canvas->setShowTagged(true);
        QVERIFY(m_canvas->tagMarks().isEmpty());
        m_canvas->setShowTagged(false);
        QCOMPARE(markIds().size(), 4);
    }

    void theMapAndOverviewTiersDrawNoMarks() {
        m_canvas->gesture()->setTier(1);
        QVERIFY(m_canvas->tagMarks().isEmpty()); // the window draws faint wires there
        m_canvas->gesture()->setTier(0);
        QCOMPARE(markIds().size(), 4);
    }

    void theTitleFollowsARenameAtEveryTag() {
        QCOMPARE(m_canvas->tagMarks().first().toMap().value("title").toString(), QStringLiteral("Prompt"));
        m_canvas->renameNode("prompt", "Fox prompt");
        for (const QVariant &mark : m_canvas->tagMarks())
            QCOMPARE(mark.toMap().value("title").toString(), QStringLiteral("Fox prompt"));
        QCOMPARE(m_canvas->tagMarks().size(), 4);
        m_canvas->undo();
        for (const QVariant &mark : m_canvas->tagMarks())
            QCOMPARE(mark.toMap().value("title").toString(), QStringLiteral("Prompt"));
        // Nothing of the title is stored on the links.
        m_canvas->renameNode("prompt", "Fox prompt");
        QVERIFY(!QJsonDocument(linksOf(*m_canvas)).toJson().contains("Fox"));
    }

    void aStubIsFoundWhereTheLongWireWouldNotBe() {
        const QVariantList marks = m_canvas->tagMarks();
        QVariantMap reader;
        for (const QVariant &value : marks)
            if (value.toMap().value("id") == QStringLiteral("t:join.a"))
                reader = value.toMap();
        QVERIFY(!reader.isEmpty());
        const qreal x = reader.value("x").toReal() - 20, y = reader.value("y").toReal() + 8; // on the stub, 8 off its line
        const QVariantMap hit = m_canvas->linkAt(x, y, 6);
        QCOMPARE(hit.value("toNode").toString(), QStringLiteral("join"));
        QCOMPARE(hit.value("mark").toString(), QStringLiteral("t:join.a"));
        QCOMPARE(hit.value("stub").toMap().value("node").toString(), QStringLiteral("join")); // J goes along the link from here
        QVERIFY(!hit.value("stub").toMap().value("output").toBool());
        // Half way along the long wire there is nothing now.
        const QPointF a = m_canvas->position("prompt") + QPointF(180, 30), b = m_canvas->position("join") + QPointF(0, 30);
        QVERIFY(m_canvas->linkAt((a.x() + b.x()) / 2, (a.y() + b.y()) / 2, 6).value("toNode").toString() != QStringLiteral("join"));
        // Drawn as a wire (its end selected), the wire is found there and the stub is not.
        m_canvas->select({"join"});
        QVERIFY(m_canvas->linkAt(x, y, 6).value("mark").toString().isEmpty());
    }

    void aSourceTagStandsForEveryTaggedLinkOfItsOutput() {
        QVariantMap source;
        for (const QVariant &value : m_canvas->tagMarks())
            if (value.toMap().value("source").toBool())
                source = value.toMap();
        QCOMPARE(source.value("rows").toList().size(), 3);
        const QVariantMap hit = m_canvas->linkAt(source.value("x").toReal() + 20, source.value("y").toReal(), 6);
        QCOMPARE(hit.value("rows").toList().size(), 3);
        QVERIFY(hit.value("stub").toMap().value("output").toBool());
    }
};

QTEST_MAIN(TestLinkTags)
#include "test_link_tags.moc"
