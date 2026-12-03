// Tagged links (spec 4.5, docs/canvas-look.md 8.4): a link drawn as a stub with the source's title at each end. Two seams: the
// geometry and the collision rule (link_tags.cpp, on a few rectangles with a fixed text width), and the model (layout.links[key].tag:
// what is stored, what an edit, an undo, a paste or a rename does to it, which link is drawn as a wire). No window; the drawing is
// test_link_tags_window.

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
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

// Three pictures feed Text Encode's list of references; the middle one's link is tagged. A second Text Encode holds nothing yet.
const char *listed = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/cat.png"}},
    "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/hat.png"}},
    "c": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/dog.png"}},
    "enc": {"type": "fugue/text-encode", "version": "1.3.0",
            "inputs": {"prompt": "Put the hat on the cat", "references": [{"from": "a.image"}, {"from": "b.image"}, {"from": "c.image"}]}}
  }},
  "layout": {"nodes": {"a": {"pos": [0, 0]}, "b": {"pos": [0, 300]}, "c": {"pos": [0, 600]}, "enc": {"pos": [500, 0]}},
             "links": {"enc.references#1": {"tag": true}}}
})";

Document document(const char *json) {
    const Result<Document> loaded = Document::load(QByteArray(json));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// A fixed width: 6 world units per character at 11, scaled with the size; an elision keeps the characters that fit, less one for the ellipsis,
// half of them at each end.
const linktags::Text sixPerChar{
    [](const QString &text, qreal px) -> qreal { return text.size() * 6 * px / 11; },
    [](const QString &text, qreal px, qreal room) -> QString {
        const int chars = int(room / (6 * px / 11));
        if (chars >= text.size())
            return text;
        const int kept = std::max(0, chars - 1);
        return text.left((kept + 1) / 2) + QChar(0x2026) + text.right(kept / 2);
    }};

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
        const End end = endAt(true, 0, 50, "Generate Image"); // 14 characters, 84 wide
        // A node 100 along the line: the title gets what is left of it, less the margin, and is elided in the middle.
        QList<Mark> marks = linktags::place({end}, {QRectF(100, 0, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].text, QStringLiteral("Gene\u2026age"));
        QCOMPARE(marks[0].labelWidth, 8 * 6 + 1.0);
        QVERIFY(marks[0].labelWidth <= 100 - linktags::labelMargin - (linktags::stubLength + linktags::labelGap));
        QVERIFY(marks[0].elided);
        // A node too close to leave five of its characters: the stub stays, the title goes.
        marks = linktags::place({end}, {QRectF(60, 0, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].labelWidth, 0.0);
        QVERIFY(marks[0].text.isEmpty());
        QVERIFY(marks[0].elided);
        QVERIFY(marks[0].hit.width() >= linktags::stubLength); // still a tag to point at
        // A node off the line's band changes nothing.
        marks = linktags::place({end}, {QRectF(100, 200, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].labelWidth, 84 + 1.0);
        QCOMPARE(marks[0].text, QStringLiteral("Generate Image"));
        QVERIFY(!marks[0].elided);
        // A node behind the start (the port's own) is not in the way.
        marks = linktags::place({end}, {QRectF(-300, 0, 300, 200)}, 11, 1, sixPerChar);
        QVERIFY(!marks[0].elided);
    }

    // "P...t" says nothing (the dark picture at 100% showed it): a title shows at least five of its own characters, and a short one (eight or
    // fewer) is whole or not at all.
    void aShortenedTitleKeepsFiveCharactersAndAShortTitleIsWholeOrNothing() {
        const End longer = endAt(true, 0, 50, "Positive prompt"); // 15 characters
        // Room for six characters (36): five of the title and the ellipsis.
        QList<Mark> marks = linktags::place({longer}, {QRectF(44 + 36 + linktags::labelMargin, 0, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].text, QStringLiteral("Pos\u2026pt"));
        // Room for five: four characters and the ellipsis is too little.
        marks = linktags::place({longer}, {QRectF(44 + 30 + linktags::labelMargin, 0, 200, 200)}, 11, 1, sixPerChar);
        QVERIFY(marks[0].text.isEmpty());
        QVERIFY(marks[0].elided);
        // Eight characters: whole where it fits, never "Pr...pt".
        const End eight = endAt(true, 0, 50, "Negative"); // 48 wide
        marks = linktags::place({eight}, {QRectF(44 + 49 + linktags::labelMargin, 0, 200, 200)}, 11, 1, sixPerChar);
        QCOMPARE(marks[0].text, QStringLiteral("Negative"));
        marks = linktags::place({eight}, {QRectF(44 + 40 + linktags::labelMargin, 0, 200, 200)}, 11, 1, sixPerChar);
        QVERIFY(marks[0].text.isEmpty());
        QVERIFY(marks[0].elided);
        QVERIFY(linktags::legible("Seed", "Seed"));
        QVERIFY(!linktags::legible("Seed", "S\u2026d"));
        QVERIFY(!linktags::legible("Prompt text", "Pro\u2026"));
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

    // Drawing is no reason to refuse a workflow (as for `gap`): a `tag` that is not true or false, null included, is a plain wire.
    void aTagThatIsNotABooleanIsAPlainWireAndTheFileLoads() {
        for (const char *bad : {"\"yes\"", "null", "1", "[]"}) {
            const QByteArray text = QByteArray(chain).replace(R"("gen.prompt": {"tag": true})", QByteArray(R"("gen.prompt": {"tag": )") + bad + "}");
            const Result<Document> loaded = Document::load(text);
            QVERIFY2(loaded.ok(), bad);
            m_canvas->setDocument(loaded.value());
            QVERIFY2(!m_canvas->isTagged(rowInto("gen", "prompt")), bad);
            QVERIFY2(m_canvas->isTagged(rowInto("join", "a")), bad); // the others are as they were
        }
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

    // --- review fixes: what an edit does to the entries of layout.links ---

    // A copy leaves a list's linked items from outside out and the items that stay are renumbered: the entry of the middle item followed its
    // item (it was a tag on the wrong link, or none).
    void aTagFollowsItsListItemWhenItemsBeforeItAreLeftOut() {
        m_canvas->setDocument(document(listed));
        const int before = m_canvas->linkRowInto("enc", "references", 1);
        QVERIFY(m_canvas->isTagged(before));
        QVERIFY(!m_canvas->isTagged(m_canvas->linkRowInto("enc", "references", 0)));
        QVERIFY(!m_canvas->isTagged(m_canvas->linkRowInto("enc", "references", 2)));
        // Copy Text Encode with b and c: the link from a is outside the copy, so item 0 goes and b, c are items 0 and 1.
        m_canvas->select({"enc", "b", "c"});
        for (const bool clone : {false, true}) {
            const QStringList added = clone ? m_canvas->cloneSelection() : m_canvas->paste(m_canvas->copySelection());
            QCOMPARE(added.size(), 3);
            QString copy;
            for (const QString &id : added)
                if (m_canvas->document().graph.nodes.value(id).type == QLatin1String("fugue/text-encode"))
                    copy = id;
            QVERIFY(!copy.isEmpty());
            const int first = m_canvas->linkRowInto(copy, "references", 0), second = m_canvas->linkRowInto(copy, "references", 1);
            QVERIFY(first >= 0 && second >= 0);
            QCOMPARE(m_canvas->linkRowInto(copy, "references", 2), -1);
            QVERIFY2(m_canvas->isTagged(first), clone ? "clone" : "paste"); // b's link kept its tag, at its new number
            QVERIFY2(!m_canvas->isTagged(second), clone ? "clone" : "paste"); // and c's did not take one
            const QJsonObject links = linksOf(*m_canvas);
            QVERIFY(!links.contains(copy + ".references#2"));
            QVERIFY(links.contains(copy + ".references#0"));
            m_canvas->undo();
            m_canvas->select({"enc", "b", "c"});
        }
        // The original is as it was.
        QVERIFY(m_canvas->isTagged(m_canvas->linkRowInto("enc", "references", 1)));
    }

    // An entry the file holds for a link that is not there belongs to no one: a link made into that input later does not take it.
    void anEntryOfAnotherLinkIsNotTakenByANewLinkIntoTheSameInput() {
        QByteArray text(chain);
        text.replace(R"("join2": {"type")", R"("lone": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"steps": 8}},
    "join2": {"type")");
        text.replace(R"("join2.a": {"tag": true, "points": [[200, 300]]})", R"("join2.a": {"tag": true, "points": [[200, 300]]}, "lone.prompt": {"tag": true, "points": [[10, 10]]})");
        const Result<Document> loaded = Document::load(text);
        QVERIFY2(loaded.ok(), qPrintable(loaded.error().message));
        m_canvas->setDocument(loaded.value());
        QVERIFY(m_canvas->connectPorts("prompt", "text", "lone", "prompt"));
        const int row = rowInto("lone", "prompt");
        QVERIFY(row >= 0);
        QVERIFY(!m_canvas->isTagged(row));
        QVERIFY(!linksOf(*m_canvas).contains("lone.prompt"));
        QVERIFY(m_canvas->isTagged(rowInto("gen", "prompt"))); // the others are as they were
    }

    void makingAGroupCarriesTheTagOfALinkIntoItToTheOuterLink() {
        m_canvas->select({"gen"}); // prompt feeds it from outside, tagged; the link is the group's input now
        const QString instance = m_canvas->groups()->makeGroup();
        QVERIFY2(!instance.isEmpty(), qPrintable(m_canvas->groups()->problem()));
        const int into = rowInto(instance, "prompt");
        QVERIFY(into >= 0);
        QVERIFY(m_canvas->isTagged(into));
        QVERIFY(!linksOf(*m_canvas).value(instance + ".prompt").toObject().contains("points")); // a tag alone writes no empty list
        // Ungrouping gives it back to the inner link.
        m_canvas->select({instance});
        QVERIFY(!m_canvas->groups()->ungroupSelection().isEmpty());
        QVERIFY(m_canvas->isTagged(rowInto("gen", "prompt")));
        QVERIFY(!linksOf(*m_canvas).contains(instance + ".prompt"));
        // Both ends in the group: the tag stays with the inner link, and no empty `points` is written for it.
        m_canvas->select({"prompt", "gen"});
        const QString both = m_canvas->groups()->makeGroup();
        QVERIFY(!both.isEmpty());
        const QString type = m_canvas->document().graph.nodes.value(both).type;
        const QJsonObject inner = m_canvas->document().layout.value("groups").toObject().value(type).toObject().value("links").toObject();
        QCOMPARE(inner.value("gen.prompt").toObject(), (QJsonObject{{"tag", true}}));
        m_canvas->select({both});
        QVERIFY(!m_canvas->groups()->ungroupSelection().isEmpty());
        QCOMPARE(linksOf(*m_canvas).value("gen.prompt").toObject(), (QJsonObject{{"tag", true}}));
    }

    // --- review fixes: the link selection ---

    void aLinkIsSelectedByItsIdentityNotByTheInputItFillsAndUndoLetsGo() {
        const int row = rowInto("gen", "prompt");
        m_canvas->selectLinks({row});
        QCOMPARE(m_canvas->linkSelectionRows(), QList<int>{row});
        // Another source into the same input is another link: it comes up unselected.
        QVERIFY(m_canvas->connectPorts("join", "text", "gen", "prompt"));
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        // The old link back (an undo of the above is not it: that clears too) is not selected by what is left of the first selection.
        m_canvas->undo();
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        // Selecting a link, tagging it (one step) keeps it; undoing that step lets go.
        m_canvas->selectLinks({rowInto("save", "image")});
        QVERIFY(m_canvas->setTagged(m_canvas->linkSelectionRows(), true));
        QCOMPARE(m_canvas->linkSelectionRows().size(), 1);
        QSignalSpy changed(m_canvas.get(), &CanvasModel::linkSelectionChanged);
        m_canvas->undo();
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        QCOMPARE(changed.count(), 1);
        m_canvas->selectLinks({rowInto("save", "image")});
        m_canvas->redo();
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
    }

    void aChangeOfLevelOrDocumentLetsGoOfTheSelectedLinksAndSaysSo() {
        m_canvas->selectLinks({rowInto("gen", "prompt")});
        QSignalSpy changed(m_canvas.get(), &CanvasModel::linkSelectionChanged);
        m_canvas->setDocument(document(chain)); // a document, or a level: the rows are others
        QCOMPARE(changed.count(), 1);
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        // A level entered.
        m_canvas->select({"gen"});
        const QString instance = m_canvas->groups()->makeGroup();
        QVERIFY(!instance.isEmpty());
        m_canvas->selectLinks({rowInto("save", "image")});
        changed.clear();
        QVERIFY(m_canvas->groups()->enterGroup(instance));
        QCOMPARE(changed.count(), 1);
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
    }

    void clearLinkSelectionLeavesTheNodesAlone() {
        m_canvas->selectLinks({rowInto("gen", "prompt")});
        m_canvas->clearLinkSelection();
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        m_canvas->select({"save"});
        m_canvas->clearLinkSelection(); // nothing to clear: the nodes stay
        QCOMPARE(m_canvas->selectedIds(), QStringList{"save"});
    }

    // --- second review: what keeps the marks and the selection true ---

    QVariantMap markOf(const QString &id) const {
        for (const QVariant &mark : m_canvas->tagMarks())
            if (mark.toMap().value("id") == id)
                return mark.toMap();
        return {};
    }

    void aNodeAddedOrDeletedNextToATagMovesItsTitleWithNoLinkChange() {
        const QVariantMap before = markOf("t:gen.prompt");
        QVERIFY(!before.value("text").toString().isEmpty());
        // A node with no links over the title's line: no link row changes, only a node row comes.
        const QString lone = m_canvas->addNode("fugue/text", before.value("x").toReal() - 100, before.value("y").toReal() - 20);
        QVERIFY(!lone.isEmpty());
        QVERIFY(markOf("t:gen.prompt").value("text").toString().isEmpty()); // no room: the title goes, the stub stays
        QVERIFY(!markOf("t:gen.prompt").isEmpty());
        m_canvas->select({lone});
        m_canvas->deleteSelection();
        QCOMPARE(markOf("t:gen.prompt").value("text").toString(), before.value("text").toString());
    }

    void aSelectedLinkDoesNotComeBackWhenTheSameLinkIsDrawnAgain() {
        m_canvas->selectLinks({rowInto("gen", "prompt")});
        QCOMPARE(m_canvas->linkSelectionRows().size(), 1);
        QSignalSpy changed(m_canvas.get(), &CanvasModel::linkSelectionChanged);
        QVERIFY(m_canvas->disconnectInput("gen", "prompt")); // a cut: no select() on the way
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        QVERIFY(m_canvas->connectPorts("prompt", "text", "gen", "prompt"));
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        QVERIFY(changed.count() >= 1); // the window is told when the selection lets go
        // A link that is still there keeps its selection through an edit that remakes its row.
        m_canvas->selectLinks({rowInto("gen", "prompt")});
        QVERIFY(m_canvas->disconnectInput("save", "image")); // gen's links are made again with it
        QCOMPARE(m_canvas->linkSelectionRows(), QList<int>{rowInto("gen", "prompt")});
    }

    void hidingTheLinksWithLLetsGoOfTheSelectedLinks() {
        m_canvas->selectLinks({rowInto("gen", "prompt")});
        m_canvas->setLinksHidden(true);
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
    }

    void aPartlyTaggedFaceInputGivesItsTagsBackToTheSameLinksOnUngroup() {
        // gen.prompt and join.a both read prompt.text; only the first stays tagged.
        QVERIFY(m_canvas->setTagged({rowInto("join", "a"), rowInto("join2", "a")}, false));
        QVERIFY(m_canvas->isTagged(rowInto("gen", "prompt")));
        m_canvas->select({"gen", "join"});
        const QString instance = m_canvas->groups()->makeGroup();
        QVERIFY2(!instance.isEmpty(), qPrintable(m_canvas->groups()->problem()));
        // One face input stands for both links (the same source and type); it is tagged as a whole only when all are.
        const GroupDefinition *group = m_canvas->document().group(m_canvas->document().graph.nodes.value(instance).type);
        QVERIFY(group);
        QCOMPARE(group->inputs.size(), 1);
        QCOMPARE(group->inputs.first().targets.size(), 2);
        QVERIFY(!m_canvas->isTagged(rowInto(instance, group->inputs.first().name)));
        m_canvas->select({instance});
        QVERIFY(!m_canvas->groups()->ungroupSelection().isEmpty());
        QVERIFY(m_canvas->isTagged(rowInto("gen", "prompt")));
        QVERIFY(!m_canvas->isTagged(rowInto("join", "a")));
        QVERIFY(!m_canvas->isTagged(rowInto("join2", "a")));
        QVERIFY(!linksOf(*m_canvas).contains(instance + "." + group->inputs.first().name)); // the face link's entry is gone with the instance
        // All tagged and the user's own change of the face link after grouping win over what grouping remembered.
        QVERIFY(m_canvas->setTagged({rowInto("join", "a")}, true));
        m_canvas->select({"gen", "join"});
        const QString again = m_canvas->groups()->makeGroup();
        QVERIFY(!again.isEmpty());
        const QString face = m_canvas->document().group(m_canvas->document().graph.nodes.value(again).type)->inputs.first().name;
        QVERIFY(m_canvas->isTagged(rowInto(again, face))); // both tagged: the face link is
        QVERIFY(m_canvas->setTagged({rowInto(again, face)}, false));
        m_canvas->select({again});
        QVERIFY(!m_canvas->groups()->ungroupSelection().isEmpty());
        QVERIFY(!m_canvas->isTagged(rowInto("gen", "prompt")));
        QVERIFY(!m_canvas->isTagged(rowInto("join", "a")));
    }

    // --- review fixes: drawn or not ---

    void aWireHiddenByLIsNotThereToHoverClickOrOpenAMenuOn() {
        const QVariantMap reader = [&] {
            for (const QVariant &value : m_canvas->tagMarks())
                if (value.toMap().value("id") == "t:gen.prompt")
                    return value.toMap();
            return QVariantMap();
        }();
        const qreal x = reader.value("x").toReal() - 20, y = reader.value("y").toReal() + 6;
        QVERIFY(!m_canvas->linkAt(x, y, 6).isEmpty());
        // A plain wire: half way along save's link.
        const QPointF a = m_canvas->position("gen") + QPointF(180, 30), b = m_canvas->position("save") + QPointF(0, 30);
        m_canvas->setLinksHidden(true);
        QVERIFY(m_canvas->linkAt(x, y, 6).isEmpty()); // no tag
        for (qreal t = 0; t <= 1; t += 0.05)
            QVERIFY(m_canvas->linkAt(a.x() + (b.x() - a.x()) * t, a.y() + (b.y() - a.y()) * t, 40).isEmpty()); // no wire either
        // The press that would select it selects nothing.
        auto *gesture = m_canvas->gesture();
        gesture->setZoom(1);
        gesture->setTier(0);
        gesture->press({x, y}, {x, y}, Qt::LeftButton, 0, 8, false);
        gesture->release({x, y}, {x, y}, Qt::LeftButton, 0, 8);
        QVERIFY(m_canvas->linkSelectionRows().isEmpty());
        m_canvas->setLinksHidden(false);
        gesture->press({x, y}, {x, y}, Qt::LeftButton, 0, 8, false);
        gesture->release({x, y}, {x, y}, Qt::LeftButton, 0, 8);
        QCOMPARE(m_canvas->linkSelectionRows().size(), 1);
    }

    void theRerouteDotsOfATaggedLinkFollowItsWire() {
        // join2.a is tagged and has a reroute point: no dot at rest, and its dot when the wire is drawn.
        QVERIFY(m_canvas->reroutes().isEmpty());
        m_canvas->select({"join2"});
        QCOMPARE(m_canvas->reroutes().size(), 1);
        m_canvas->select({});
        QVERIFY(m_canvas->reroutes().isEmpty());
        m_canvas->selectLinks({rowInto("join2", "a")});
        QCOMPARE(m_canvas->reroutes().size(), 1);
        m_canvas->setTagged({rowInto("join2", "a")}, false);
        QCOMPARE(m_canvas->reroutes().size(), 1); // a plain wire has its dot
    }

    void theWireIsDrawnWhateverTheNumberOfSelectedLinks() {
        // `drawn` is what the window shows a wire by: true for a link a node at an end selects (the casing layer draws no more than 64).
        QSignalSpy changed(m_canvas->links(), &QAbstractItemModel::dataChanged);
        QCOMPARE(m_canvas->links()->data(m_canvas->links()->index(rowInto("gen", "prompt")), LinkList::Drawn).toBool(), false);
        m_canvas->select({"gen"});
        QCOMPARE(m_canvas->links()->data(m_canvas->links()->index(rowInto("gen", "prompt")), LinkList::Drawn).toBool(), true);
        QVERIFY(changed.count() >= 1);
        QCOMPARE(m_canvas->links()->data(m_canvas->links()->index(rowInto("join", "a")), LinkList::Drawn).toBool(), false); // another still a stub
        m_canvas->selectAll();
        for (const int row : {rowInto("gen", "prompt"), rowInto("join", "a"), rowInto("join2", "a")})
            QVERIFY(m_canvas->links()->data(m_canvas->links()->index(row), LinkList::Drawn).toBool());
        QCOMPARE(m_canvas->links()->data(m_canvas->links()->index(rowInto("save", "image")), LinkList::Drawn).toBool(), true); // a plain wire always
    }

    // --- review fixes: the marks ---

    void aMarkNamesTheLinkToAssistiveTools() {
        QStringList names;
        for (const QVariant &mark : m_canvas->tagMarks())
            names << mark.toMap().value("name").toString();
        names.sort();
        QVERIFY2(names.contains("Tagged link from Prompt to Generate Image, Prompt"), qPrintable(names.join(" | ")));
        QVERIFY2(names.contains("Tagged links from Prompt, 3 links"), qPrintable(names.join(" | ")));
        // A list item: its row's label.
        m_canvas->setDocument(document(listed));
        m_canvas->renameNode("b", "Hat");
        QStringList listNames;
        for (const QVariant &mark : m_canvas->tagMarks())
            listNames << mark.toMap().value("name").toString();
        QCOMPARE(listNames.size(), 2); // the reader's mark and the source's, one link each
        QCOMPARE(listNames.first(), QString("Tagged link from Hat to Text Encode, ") + m_canvas->itemLabel("enc", "references", 1));
        QCOMPARE(listNames.first(), QStringLiteral("Tagged link from Hat to Text Encode, Picture 2"));
    }

    // J on a selected node, with no port under the pointer, offers every link of the node in one list: the tagged ones are among them.
    void theTaggedLinksOfASelectedNodeAreReachedWithTheJumpKey() {
        QVariantList offered;
        QObject::connect(m_canvas->jumps(), &LinkJump::choiceAsked, m_canvas.get(), [&](const QVariantList &found) { offered = found; });
        m_canvas->select({"prompt"}); // its three links are tagged
        QVERIFY(m_canvas->jumps()->canJump({}));
        QVERIFY(m_canvas->jumps()->jump({}));
        QStringList nodes;
        for (const QVariant &destination : offered)
            nodes << destination.toMap().value("node").toString();
        nodes.sort();
        QCOMPARE(nodes, (QStringList{"gen", "join", "join2"}));
    }

    // The window's list follows the marks in place: a mark that stays is changed, not made again; only the marks that go or come are.
    void theListOfMarksChangesInPlaceWhenANodeMoves() {
        QCoreApplication::processEvents();
        TagList *list = m_canvas->tagList();
        QCOMPARE(list->rowCount(), 4);
        QSignalSpy inserted(list, &QAbstractItemModel::rowsInserted), removed(list, &QAbstractItemModel::rowsRemoved),
            reset(list, &QAbstractItemModel::modelReset), changed(list, &QAbstractItemModel::dataChanged);
        m_canvas->beginMove("gen");
        m_canvas->moveBy(0, 40);
        m_canvas->endMove();
        QTRY_VERIFY(changed.count() >= 1);
        QCOMPARE(inserted.count() + removed.count() + reset.count(), 0);
        QCOMPARE(list->rowCount(), 4);
        // A node selected takes its marks away (rows removed), and putting it back brings them (rows inserted).
        m_canvas->select({"gen"});
        QTRY_COMPARE(list->rowCount(), 2);
        QVERIFY(removed.count() >= 1);
        m_canvas->select({});
        QTRY_COMPARE(list->rowCount(), 4);
        QVERIFY(inserted.count() >= 1);
    }

    // A pan moves every mark with the world and changes none: nothing is worked out again for it.
    void aPanDoesNotWorkTheMarksOutAgain() {
        QCOMPARE(m_canvas->tagRows().size(), 4);
        const QList<TagRow> before = m_canvas->tagRows();
        QSignalSpy changed(m_canvas->links(), &QAbstractItemModel::dataChanged);
        m_canvas->gesture()->setPanX(120);
        m_canvas->gesture()->setPanY(-30);
        QCoreApplication::processEvents();
        QVERIFY(m_canvas->tagRows() == before);
        // A zoom does (the font and the room change).
        m_canvas->gesture()->setZoom(0.5);
        QCOMPARE(m_canvas->tagRows().first().fontPx, 16.0);
        m_canvas->gesture()->setZoom(1);
    }

    // FUGUE_TAG_BENCH=1: the time of one recompute of the marks while a node is dragged, in a graph of 200 nodes with 50 tagged links
    // (100 Text nodes each feeding a Generate Image; every second link tagged). It prints the numbers; nothing is asserted.
    void benchmark_marksWhileDragging() {
        if (qEnvironmentVariableIsEmpty("FUGUE_TAG_BENCH"))
            QSKIP("FUGUE_TAG_BENCH is not set");
        QJsonObject nodes, layoutNodes, links;
        for (int i = 0; i < 100; ++i) {
            const QString text = QStringLiteral("t%1").arg(i), gen = QStringLiteral("g%1").arg(i);
            nodes.insert(text, QJsonObject{{"type", "fugue/text"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"text", "a fox"}}}});
            nodes.insert(gen, QJsonObject{{"type", "fugue/generate-image"}, {"version", "1.0.0"},
                                          {"inputs", QJsonObject{{"prompt", QJsonObject{{"from", text + ".text"}}}}}});
            layoutNodes.insert(text, QJsonObject{{"pos", QJsonArray{(i % 5) * 700, (i / 5) * 420}}, {"title", QStringLiteral("Prompt number %1").arg(i)}});
            layoutNodes.insert(gen, QJsonObject{{"pos", QJsonArray{(i % 5) * 700 + 330, (i / 5) * 420 + 60}}});
            if (i % 2 == 0)
                links.insert(gen + ".prompt", QJsonObject{{"tag", true}});
        }
        const QJsonObject file{{"fugue", 1},
                               {"graph", QJsonObject{{"nodes", nodes}}},
                               {"layout", QJsonObject{{"nodes", layoutNodes}, {"links", links}}}};
        const Result<Document> loaded = Document::load(QJsonDocument(file).toJson());
        QVERIFY2(loaded.ok(), qPrintable(loaded.error().message));
        m_canvas->setDocument(loaded.value());
        QCOMPARE(m_canvas->taggedCount(), 50);
        qint64 total = 0;
        int runs = 0;
        QVERIFY(!m_canvas->tagRows().isEmpty());
        m_canvas->beginMove("g50");
        for (int step = 1; step <= 100; ++step) {
            m_canvas->moveBy(step * 2, step);
            QElapsedTimer timer;
            timer.start();
            const int marks = int(m_canvas->tagRows().size()); // the node moved, so the marks are worked out again here
            total += timer.nsecsElapsed();
            ++runs;
            QVERIFY(marks > 0);
        }
        m_canvas->endMove();
        qInfo().noquote() << QStringLiteral("TAG-BENCH recompute while dragging: %1 us per run over %2 runs, %3 marks")
                                 .arg(double(total) / runs / 1000.0, 0, 'f', 1).arg(runs).arg(m_canvas->tagMarks().size());
        // And a pan: the marks do not depend on it.
        total = 0;
        for (int step = 1; step <= 100; ++step) {
            m_canvas->gesture()->setPanX(step * 3);
            QElapsedTimer timer;
            timer.start();
            const int marks = int(m_canvas->tagRows().size());
            total += timer.nsecsElapsed();
            QVERIFY(marks > 0);
        }
        qInfo().noquote() << QStringLiteral("TAG-BENCH recompute while panning: %1 us per run over 100 runs")
                                 .arg(double(total) / 100 / 1000.0, 0, 'f', 1);
    }
};

QTEST_MAIN(TestLinkTags)
#include "test_link_tags.moc"
