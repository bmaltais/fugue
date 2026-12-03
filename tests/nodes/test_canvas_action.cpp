// Canvas actions (#231, docs/canvas-actions-design.md 1): the `action` block parsed, checked against the graph with the
// built-in node types, and bound into the run's copy of the workflow. Pure: no window, no store, no run. The bundled
// Generative fill action (share/actions/generative-fill.fugue) is checked and bound here too.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include "../test_paths.h"
#include "engine/canvas_act.h"
#include "engine/canvas_action.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/pack_loader.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;
using namespace fugue::canvas;

namespace {

const QString kTemplate = (fugueSourceDir() + QStringLiteral("/templates/generative-fill/workflow.fugue"));
const QString kBundled = (fugueSourceDir() + QStringLiteral("/share/actions/generative-fill.fugue"));

// A small fill: a Region, a Text Encode and a Sampler (stand-ins for the model chain), a Write.
QJsonObject fillWorkflow() {
    return QJsonDocument::fromJson(R"({
      "fugue": 1,
      "action": {"format": 1, "name": "Fill", "glyph": "sparkles", "selection": "required", "region": "region",
                 "inputs": [{"role": "prompt", "targets": ["encode.prompt"], "label": "Prompt"},
                            {"role": "seed", "targets": ["sample.seed"]},
                            {"role": "strength", "targets": ["sample.denoise"], "default": 1, "min": 0.05, "max": 1, "section": "Advanced"},
                            {"name": "steps", "targets": ["sample.steps"], "label": "Steps", "section": "Advanced"}]},
      "graph": {"nodes": {
        "region": {"type": "fugue/canvas-region", "version": "1.2.0",
                   "inputs": {"canvas": "", "revision": "head", "x": 0, "y": 0, "width": 64, "height": 64, "padding": 32}},
        "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "old words", "references": [{"from": "region.image"}]}},
        "sample": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"conditioning": {"from": "encode.conditioning"}, "seed": {"auto": "random"}, "steps": 4}},
        "write": {"type": "fugue/canvas-write", "version": "1.3.0",
                  "inputs": {"canvas": {"from": "region.canvas"}, "image": {"from": "region.image"}, "stitch": {"from": "region.stitch"}}}
      }}
    })").object();
}

Document load(const QJsonObject &json) {
    const Result<Document> loaded = Document::fromJson(json);
    if (!loaded)
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

QJsonObject withAction(QJsonObject workflow, const std::function<void(QJsonObject &)> &change) {
    QJsonObject action = workflow.value("action").toObject();
    change(action);
    workflow.insert("action", action);
    return workflow;
}

QJsonObject withNode(QJsonObject workflow, const QString &id, const QJsonObject &node) {
    QJsonObject graph = workflow.value("graph").toObject();
    QJsonObject nodes = graph.value("nodes").toObject();
    if (node.isEmpty())
        nodes.remove(id);
    else
        nodes.insert(id, node);
    graph.insert("nodes", nodes);
    workflow.insert("graph", graph);
    return workflow;
}

// Find by Text and Segment as stand-ins: the words and the Region's picture make a mask, which is the selection.
QJsonObject selectWorkflow() {
    return QJsonDocument::fromJson(R"({
      "fugue": 1,
      "action": {"format": 1, "name": "Select by words", "selection": "none", "region": "region",
                 "inputs": [{"role": "prompt", "targets": ["find.text"]}]},
      "graph": {"nodes": {
        "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "padding": 0}},
        "find": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": ""}},
        "boxes": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "find.text"}}},
        "segment": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}, "channel": {"from": "boxes.text"}}},
        "select": {"type": "fugue/canvas-select", "version": "1.0.0",
                   "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "segment.mask"}, "stitch": {"from": "region.stitch"}}}
      }}
    })").object();
}

// A select action that takes a click (#238 slice 4): Region of the whole picture, Points in Region on its stitch, a stand-in for Segment, Select.
QJsonObject pointsWorkflow() {
    return QJsonDocument::fromJson(R"({
      "fugue": 1,
      "action": {"format": 2, "name": "Select object", "selection": "none", "region": "region",
                 "inputs": [{"role": "include_points", "targets": ["points.include"]}, {"role": "include_box", "targets": ["points.box"]}]},
      "graph": {"nodes": {
        "region": {"type": "fugue/canvas-region", "version": "1.4.0", "inputs": {"canvas": "", "revision": "head", "padding": 0}},
        "points": {"type": "fugue/region-points", "version": "1.0.0", "inputs": {"include": "1 1", "exclude": "9 9", "box": "9 9 20 20", "stitch": {"from": "region.stitch"}}},
        "segment": {"type": "fugue/image-to-mask", "version": "1.0.1", "inputs": {"image": {"from": "region.image"}, "channel": {"from": "points.include"}}},
        "select": {"type": "fugue/canvas-select", "version": "1.0.0",
                   "inputs": {"canvas": {"from": "region.canvas"}, "mask": {"from": "segment.mask"}, "stitch": {"from": "region.stitch"}}}
      }}
    })").object();
}

QJsonObject nodeOf(const QJsonObject &workflow, const QString &id) { return workflow.value("graph").toObject().value("nodes").toObject().value(id).toObject(); }

QJsonObject withInputs(QJsonObject workflow, const QJsonArray &inputs) {
    return withAction(workflow, [&](QJsonObject &a) { a.insert("inputs", inputs); });
}

// `workflow` with a group `id` of these nodes, and an instance of it.
QJsonObject withGroup(QJsonObject workflow, const QString &id, const QJsonObject &nodes) {
    QJsonObject groups = workflow.value("groups").toObject();
    groups.insert(id, QJsonObject{{"version", "1.0.0"}, {"name", id}, {"inputs", QJsonArray{}}, {"outputs", QJsonArray{}}, {"nodes", nodes}});
    workflow.insert("groups", groups);
    return withNode(workflow, "instance", QJsonObject{{"type", id}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}});
}

const QJsonObject kWriteOfRegion{{"type", "fugue/canvas-write"}, {"version", "1.6.0"},
                                 {"inputs", QJsonObject{{"canvas", QJsonObject{{"from", "region.canvas"}}}, {"image", QJsonObject{{"from", "region.image"}}}}}};
const QJsonObject kNew{{"type", "fugue/canvas-new"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}};

QJsonObject selectFrom(const QString &region) {
    return {{"type", "fugue/canvas-select"}, {"version", "1.0.0"},
            {"inputs", QJsonObject{{"canvas", QJsonObject{{"from", region + ".canvas"}}}, {"mask", QJsonObject{{"from", "segment.mask"}}}}}};
}

QString firstMessage(const Errors &errors) { return errors.isEmpty() ? QString() : errors.first().message; }

} // namespace

class TestCanvasAction : public QObject {
    Q_OBJECT
    Registry m_registry;

    Result<ActionGraph> check(const QJsonObject &workflow) {
        const Document document = load(workflow);
        const Result<std::optional<Action>> action = actionOf(document);
        if (!action)
            return action.errors();
        return checkAction(**action, document, m_registry);
    }

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(m_registry); }

    void theBlockParsesWithItsRolesAndPlainInputs() {
        const Result<std::optional<Action>> parsed = actionOf(load(fillWorkflow()));
        QVERIFY(parsed);
        QVERIFY(parsed->has_value());
        const Action &action = **parsed;
        QCOMPARE(action.name, QStringLiteral("Fill"));
        QCOMPARE(action.glyph, QStringLiteral("sparkles"));
        QCOMPARE(action.selection, QStringLiteral("required"));
        QCOMPARE(action.region, QStringLiteral("region"));
        QCOMPARE(action.inputs.size(), 4);
        QCOMPARE(action.inputs.at(0).key(), QStringLiteral("prompt"));
        QCOMPARE(action.inputs.at(3).key(), QStringLiteral("steps"));
        QCOMPARE(action.inputs.at(3).targets.first().toString(), QStringLiteral("sample.steps"));
        QCOMPARE(action.input("strength")->min.value(), 0.05);
        QCOMPARE(action.input("strength")->section, QStringLiteral("Advanced"));
        QVERIFY(action.needsPrompt()); // not optional, no fallback
    }

    void aWorkflowWithoutABlockIsNoAction() {
        QJsonObject plain = fillWorkflow();
        plain.remove("action");
        const Result<std::optional<Action>> parsed = actionOf(load(plain));
        QVERIFY(parsed);
        QVERIFY(!parsed->has_value());
    }

    // The block is a top-level key the document keeps (spec 4.1) and it is outside sourceHash: it changes no cache key.
    void theBlockSurvivesARoundTripAndIsOutsideTheSourceHash() {
        const Document with = load(fillWorkflow());
        QJsonObject bare = fillWorkflow();
        bare.remove("action");
        QCOMPARE(with.sourceHash(), load(bare).sourceHash());
        const Document again = Document::load(with.save()).value();
        QCOMPARE(again.extra.value("action"), fillWorkflow().value("action"));
    }

    void aMalformedBlockSaysWhatIsWrong_data() {
        QTest::addColumn<QJsonValue>("block");
        QTest::addColumn<QString>("words");
        const QJsonObject good = fillWorkflow().value("action").toObject();
        auto change = [&](const std::function<void(QJsonObject &)> &f) {
            QJsonObject b = good;
            f(b);
            return QJsonValue(b);
        };
        QTest::newRow("not an object") << QJsonValue(3) << "not an object";
        QTest::newRow("no name") << change([](QJsonObject &b) { b.remove("name"); }) << "no name";
        QTest::newRow("unknown role") << change([](QJsonObject &b) { b.insert("inputs", QJsonArray{QJsonObject{{"role", "colour"}, {"targets", QJsonArray{"a.b"}}}}); })
                                      << "does not know";
        QTest::newRow("no targets") << change([](QJsonObject &b) { b.insert("inputs", QJsonArray{QJsonObject{{"role", "seed"}}}); }) << "names no targets";
        QTest::newRow("bad target") << change([](QJsonObject &b) { b.insert("inputs", QJsonArray{QJsonObject{{"role", "seed"}, {"targets", QJsonArray{"nodot"}}}}); })
                                    << "not \"<node>.<input>\"";
        QTest::newRow("plain without name") << change([](QJsonObject &b) { b.insert("inputs", QJsonArray{QJsonObject{{"targets", QJsonArray{"a.b"}}}}); })
                                            << "no role and no name";
        QTest::newRow("twice") << change([](QJsonObject &b) {
            b.insert("inputs", QJsonArray{QJsonObject{{"role", "seed"}, {"targets", QJsonArray{"a.b"}}}, QJsonObject{{"role", "seed"}, {"targets", QJsonArray{"a.c"}}}});
        }) << "twice";
        const auto strength = [&](const QJsonObject &fields) {
            QJsonObject input{{"role", "strength"}, {"targets", QJsonArray{"sample.denoise"}}};
            for (auto it = fields.begin(); it != fields.end(); ++it)
                input.insert(it.key(), it.value());
            return change([&](QJsonObject &b) { b.insert("inputs", QJsonArray{input}); });
        };
        const QJsonArray words{"Light", "Default", "Restyle"};
        QTest::newRow("values without choices") << strength({{"choice_values", QJsonArray{1, 2}}, {"default", "a"}}) << "no choices to give them to";
        QTest::newRow("values not numbers") << strength({{"choices", words}, {"choice_values", QJsonArray{0.5, "x", 0.9}}, {"default", "Default"}})
                                            << "not a list of numbers";
        QTest::newRow("values not a list") << strength({{"choices", words}, {"choice_values", 0.5}, {"default", "Default"}}) << "not a list of numbers";
        QTest::newRow("too few values") << strength({{"choices", words}, {"choice_values", QJsonArray{0.55, 0.7}}, {"default", "Default"}})
                                        << "3 choices but 2 choice_values";
        QTest::newRow("twice choice") << strength({{"choices", QJsonArray{"A", "A"}}, {"choice_values", QJsonArray{1, 2}}, {"default", "A"}}) << "names a choice twice";
        QTest::newRow("default not a choice") << strength({{"choices", words}, {"choice_values", QJsonArray{0.55, 0.7, 0.9}}, {"default", 0.7}})
                                              << "`default` must be one of its choices";
        QTest::newRow("selection") << change([](QJsonObject &b) { b.insert("selection", "maybe"); }) << "required, optional, bounds or none";
    }
    void aMalformedBlockSaysWhatIsWrong() {
        QFETCH(QJsonValue, block);
        QFETCH(QString, words);
        const Result<Action> parsed = parseAction(block);
        QVERIFY(!parsed);
        QCOMPARE(parsed.error().code, QStringLiteral("action_invalid"));
        QVERIFY2(parsed.error().message.contains(words), qPrintable(parsed.error().message));
    }

    // choice_values (slice 4): a word of the choices stands for a number; the binding puts the number in the targets.
    void aChoiceStandsForItsNumber() {
        const QJsonArray words{"Light", "Default", "Restyle"};
        QJsonObject workflow = withAction(fillWorkflow(), [&](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"encode.prompt"}}},
                                          QJsonObject{{"role", "strength"}, {"targets", QJsonArray{"sample.denoise"}}, {"choices", words},
                                                      {"choice_values", QJsonArray{0.55, 0.7, 0.9}}, {"default", "Default"}, {"section", "Advanced"}}});
        });
        const Document document = load(workflow);
        const Result<std::optional<Action>> action = actionOf(document);
        QVERIFY2(action, qPrintable(firstMessage(action.errors())));
        QCOMPARE(*(*action)->input("strength")->choiceValues, (QList<double>{0.55, 0.7, 0.9}));
        const Result<ActionGraph> graph = checkAction(**action, document, m_registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        const auto denoise = [&](const QJsonValue &word) {
            QMap<QString, QJsonValue> values{{"prompt", "x"}};
            if (!word.isUndefined())
                values.insert("strength", word);
            const Result<Document> bound = bindAction(document, **action, *graph,
                                                      ActionBinding{"c1", "sha256:" + QString(64, 'a'), RouteRect{0, 0, 64, 64}, {}, {}, {}, values, {}});
            return bound ? QString::number(bound->graph.nodes.value("sample").inputs.value("denoise").literal().toDouble()) : firstMessage(bound.errors());
        };
        QCOMPARE(denoise(QJsonValue::Undefined), QStringLiteral("0.7")); // the default word
        QCOMPARE(denoise("Light"), QStringLiteral("0.55"));
        QCOMPARE(denoise("Restyle"), QStringLiteral("0.9"));
        QVERIFY2(denoise("Wild").contains("\"Wild\" is not one of the choices"), qPrintable(denoise("Wild")));
        // A target that is not a number cannot take one.
        const Document text = load(withAction(fillWorkflow(), [&](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"name", "tone"}, {"targets", QJsonArray{"encode.prompt"}}, {"choices", QJsonArray{"A"}},
                                                      {"choice_values", QJsonArray{1}}, {"default", "A"}}});
        }));
        const Result<std::optional<Action>> textAction = actionOf(text);
        QVERIFY(textAction);
        const Result<ActionGraph> textGraph = checkAction(**textAction, text, m_registry);
        QVERIFY(!textGraph);
        QVERIFY2(firstMessage(textGraph.errors()).contains("not a number"), qPrintable(firstMessage(textGraph.errors())));
    }

    void aLaterFormatNeedsANewerFugue() {
        const Result<Action> parsed = parseAction(withAction(fillWorkflow(), [](QJsonObject &a) { a.insert("format", 3); }).value("action"));
        QVERIFY(!parsed);
        QCOMPARE(parsed.error().code, QStringLiteral("unsupported_format_version"));
        QVERIFY(parsed.error().hint.contains("Needs a newer Fugue"));
    }

    // A select action that takes a click (#238 slice 4): the two roles go to one Points in Region on the selection's Region's stitch.
    void aSelectThatTakesAClickKnowsItsPointsNode() {
        const QJsonObject workflow = pointsWorkflow();
        const Document document = load(workflow);
        const Result<ActionGraph> graph = check(workflow);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QVERIFY(graph->makesSelection());
        QVERIFY(graph->takesClick());
        QCOMPARE(graph->points, QStringLiteral("points"));
        QVERIFY(graph->words.isEmpty()); // no prompt: nothing is "matched"
        QVERIFY(!check(selectWorkflow())->takesClick());
        // The run's, like the canvas, every port of the node: nothing but the click writes to it.
        for (const char *port : {"include", "exclude", "box", "stitch"})
            QVERIFY2(belongsToRun(*graph, document, {"points", port}), port);
        QVERIFY(!belongsToRun(*graph, document, {"segment", "channel"}));
        // Not a row of the popover or the Advanced list, and not a value `--set` can give.
        const Action action = **actionOf(document);
        QVERIFY(!inPopover(*action.input("include_points")));
        QVERIFY(!inPopover(*action.input("include_box")));
    }

    void theClickRolesAreRefusedWhereTheyCouldPutPointsInAnotherFrame_data() {
        QTest::addColumn<QJsonObject>("workflow");
        QTest::addColumn<QString>("words");
        const QJsonObject base = pointsWorkflow();
        const auto role = [](const QString &name, const QJsonArray &targets) { return QJsonObject{{"role", name}, {"targets", targets}}; };
        const auto taking = [&](const QJsonObject &workflow, const QJsonArray &include, const QJsonArray &box) {
            return withInputs(workflow, QJsonArray{role("include_points", include), role("include_box", box)});
        };
        const QJsonObject otherRegion{{"type", "fugue/canvas-region"}, {"version", "1.4.0"}, {"inputs", QJsonObject{{"canvas", ""}, {"padding", 0}}}};
        QJsonObject strayed = nodeOf(base, "points");
        strayed.insert("inputs", QJsonObject{{"include", "1 1"}, {"stitch", QJsonObject{{"from", "other.stitch"}}}});
        QJsonObject unlinked = nodeOf(base, "points");
        unlinked.insert("inputs", QJsonObject{{"include", "1 1"}});
        QJsonObject frozen = nodeOf(base, "points");
        frozen.insert("frozen", "sha256:" + QString(64, 'f'));
        const QJsonObject second = nodeOf(base, "points");
        QTest::newRow("only the points") << withInputs(base, QJsonArray{role("include_points", {"points.include"})}) << "has both include_points and include_box";
        QTest::newRow("only the box") << withInputs(base, QJsonArray{role("include_box", {"points.box"})}) << "has both include_points and include_box";
        QTest::newRow("beside a prompt") << withNode(withInputs(base, QJsonArray{role("include_points", {"points.include"}), role("include_box", {"points.box"}),
                                                                                  role("prompt", {"find.text"})}),
                                                     "find", QJsonObject{{"type", "fugue/text"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"text", ""}}}})
                                         << "words or a click";
        QTest::newRow("no select") << withNode(withNode(base, "select", {}), "write", kWriteOfRegion) << "makes a selection";
        QTest::newRow("the points onto the exclude") << taking(base, {"points.exclude"}, {"points.box"}) << "is not the include of a Points in Region";
        QTest::newRow("the box onto the include") << taking(base, {"points.include"}, {"points.include"}) << "is not the box of a Points in Region";
        QTest::newRow("onto another node") << taking(base, {"segment.channel"}, {"points.box"}) << "is not the include of a Points in Region";
        QTest::newRow("onto no node") << taking(base, {"nowhere.include"}, {"points.box"}) << "is not the include of a Points in Region";
        QTest::newRow("two targets") << taking(base, {"points.include", "points.include"}, {"points.box"}) << "exactly one input";
        QTest::newRow("two nodes") << taking(withNode(base, "again", second), {"points.include"}, {"again.box"}) << "different Points in Region nodes";
        QTest::newRow("a stitch of another Region") << withNode(withNode(base, "other", otherRegion), "points", strayed) << "does not come from the stitch of region";
        QTest::newRow("no stitch link") << withNode(base, "points", unlinked) << "does not come from the stitch of region";
        QTest::newRow("a plain input on the include") << withInputs(base, QJsonArray{role("include_points", {"points.include"}), role("include_box", {"points.box"}),
                                                                                      QJsonObject{{"name", "mine"}, {"targets", QJsonArray{"points.include"}}}})
                                                      << "fill in";
        QTest::newRow("a plain input on the stitch") << withInputs(base, QJsonArray{role("include_points", {"points.include"}), role("include_box", {"points.box"}),
                                                                                     QJsonObject{{"name", "mine"}, {"targets", QJsonArray{"points.stitch"}}}})
                                                     << "fill in";
        QTest::newRow("a frozen points node") << withNode(base, "points", frozen) << "is frozen";
        for (const char *mode : {"bypass", "mute"}) { // a bypassed node passes its first same-type input on: the canvas's pixels, as the Region's picture
            QJsonObject skipped = second;
            skipped.insert("mode", mode);
            QTest::newRow(qPrintable(QString("a %1 points node").arg(mode))) << withNode(base, "points", skipped) << "is not running";
        }
        QJsonObject shadowed = base;
        shadowed.insert("groups", QJsonObject{{"fugue/region-points", QJsonObject{{"version", "1.0.0"}, {"name", "x"}, {"inputs", QJsonArray{}}, {"outputs", QJsonArray{}}, {"nodes", QJsonObject{}}}}});
        QTest::newRow("a group called fugue/region-points") << shadowed << "the id of the built-in node";
    }
    void theClickRolesAreRefusedWhereTheyCouldPutPointsInAnotherFrame() {
        QFETCH(QJsonObject, workflow);
        QFETCH(QString, words);
        const Result<ActionGraph> graph = check(workflow);
        QVERIFY(!graph);
        QCOMPARE(graph.error().code, QStringLiteral("action_invalid"));
        QVERIFY2(graph.error().message.contains(words), qPrintable(graph.error().message));
    }

    // A click and a drag go to the same node, so binding writes all three of its texts and nothing of the file's stays.
    void bindingWritesAllThreeTextsOfTheClickAndNeverKeepsAnOldOne() {
        const Document document = load(pointsWorkflow()); // the file holds include "1 1", exclude "9 9" and box "9 9 20 20"
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        ActionBinding binding;
        binding.canvas = "c1";
        binding.revision = "sha256:" + QString(64, 'a');
        const QSize canvas(100, 60);
        const auto written = [&](const PointPrompt &prompt, const QString &port) {
            binding.points = prompt;
            return bindAction(document, action, graph, binding).value().graph.nodes.value("points").inputs.value(port).literal();
        };
        const PointPrompt clicked = PointPrompt::make({{5, 6}, {7, 8}}, std::nullopt, canvas).value();
        QCOMPARE(written(clicked, "include"), QJsonValue("5 6\n7 8"));
        QCOMPARE(written(clicked, "exclude"), QJsonValue("")); // the file's "9 9" does not stay
        QCOMPARE(written(clicked, "box"), QJsonValue(""));     // nor its box
        binding.points = clicked;
        QCOMPARE(bindAction(document, action, graph, binding)->graph.nodes.value("points").inputs.value("stitch").kind(), InputValue::Kind::Link);
        const PointPrompt dragged = PointPrompt::make({}, BoxCorners{{40, 30}, {10, 5}}, canvas).value();
        QCOMPARE(written(dragged, "box"), QJsonValue("10 5 40 30"));
        QCOMPARE(written(dragged, "include"), QJsonValue("")); // nor the file's point
        QCOMPARE(written(dragged, "exclude"), QJsonValue(""));
        QCOMPARE(written(PointPrompt::make({{5, 6}}, BoxCorners{{40, 30}, {10, 5}}, canvas).value(), "include"), QJsonValue("5 6")); // points beside a box stay
        QCOMPARE(document.graph.nodes.value("points").inputs.value("exclude").literal(), QJsonValue("9 9")); // the file is as it was
        // A value for a click role in the bar's values changes nothing: the click is the only way in.
        binding.points = clicked;
        binding.values.insert("include_points", "50 50");
        QCOMPARE(bindAction(document, action, graph, binding)->graph.nodes.value("points").inputs.value("include").literal(), QJsonValue("5 6\n7 8"));
        // No click, no run.
        binding.points.reset();
        const Result<Document> none = bindAction(document, action, graph, binding);
        QVERIFY(!none);
        QVERIFY2(none.error().message.contains("Click an object"), qPrintable(none.error().message));
    }

    void aDraggedBoxIsNormalisedCutToTheCanvasAndNeverEmpty_data() {
        QTest::addColumn<QList<QPoint>>("include");
        QTest::addColumn<QPoint>("first");
        QTest::addColumn<QPoint>("second");
        QTest::addColumn<QString>("text"); // "x1 y1 x2 y2", or the refusal's words
        QTest::newRow("as dragged") << QList<QPoint>{} << QPoint(10, 5) << QPoint(40, 30) << "10 5 40 30";
        QTest::newRow("any corner first") << QList<QPoint>{} << QPoint(40, 5) << QPoint(10, 30) << "10 5 40 30";
        QTest::newRow("the other diagonal") << QList<QPoint>{} << QPoint(40, 30) << QPoint(10, 5) << "10 5 40 30";
        QTest::newRow("the whole canvas") << QList<QPoint>{} << QPoint(0, 0) << QPoint(100, 60) << "0 0 100 60";
        QTest::newRow("past an edge") << QList<QPoint>{} << QPoint(-20, 50) << QPoint(30, 400) << "0 50 30 60";
        QTest::newRow("past every edge") << QList<QPoint>{} << QPoint(-5, -5) << QPoint(500, 500) << "0 0 100 60";
        QTest::newRow("with a point") << QList<QPoint>{{50, 20}} << QPoint(10, 5) << QPoint(40, 30) << "10 5 40 30";
        QTest::newRow("right of the canvas") << QList<QPoint>{} << QPoint(100, 5) << QPoint(140, 30) << "The box 100,5,140,30 is outside the canvas (100 x 60).";
        QTest::newRow("below it") << QList<QPoint>{} << QPoint(10, 70) << QPoint(40, 30 + 100) << "outside the canvas";
        QTest::newRow("before it, touching") << QList<QPoint>{} << QPoint(-30, 5) << QPoint(0, 30) << "The box -30,5,0,30 is outside the canvas";
        QTest::newRow("no width") << QList<QPoint>{} << QPoint(10, 5) << QPoint(10, 30) << "The box has no area";
        QTest::newRow("no height") << QList<QPoint>{} << QPoint(10, 5) << QPoint(40, 5) << "The box has no area";
        QTest::newRow("outside, with a good point") << QList<QPoint>{{50, 20}} << QPoint(200, 5) << QPoint(240, 30) << "is outside the canvas";
    }
    void aDraggedBoxIsNormalisedCutToTheCanvasAndNeverEmpty() {
        QFETCH(QList<QPoint>, include);
        QFETCH(QPoint, first);
        QFETCH(QPoint, second);
        QFETCH(QString, text);
        const Result<PointPrompt> made = PointPrompt::make(include, BoxCorners{first, second}, QSize(100, 60));
        if (text.at(0).isDigit()) {
            QVERIFY2(made, qPrintable(firstMessage(made.errors())));
            QCOMPARE(made->boxText(), text);
            QCOMPARE(made->include(), include);
            return;
        }
        QVERIFY(!made);
        QCOMPARE(made.error().code, QStringLiteral("act_refused"));
        QVERIFY2(made.error().message.contains(text), qPrintable(made.error().message));
    }

    // Never nothing: no include point and no box is no prompt.
    void aPromptIsPointsOrABoxNeverNothing() {
        QVERIFY(!PointPrompt::make({}, std::nullopt, QSize(100, 60)));
        QVERIFY(PointPrompt::make({{1, 1}}, std::nullopt, QSize(100, 60)));
        QVERIFY(PointPrompt::make({}, BoxCorners{{0, 0}, {5, 5}}, QSize(100, 60)));
    }

    void aPointRoleNeedsFormat2AndAnOlderFugueSaysSo() {
        const auto parsed = [](int format) { return parseAction(withAction(pointsWorkflow(), [&](QJsonObject &a) { a.insert("format", format); }).value("action")); };
        QVERIFY(parsed(2));
        const Result<Action> one = parsed(1);
        QVERIFY(!one);
        QCOMPARE(one.error().code, QStringLiteral("action_invalid"));
        QVERIFY2(one.error().message.contains("needs format 2"), qPrintable(one.error().message));
        QCOMPARE(parsed(3).error().code, QStringLiteral("unsupported_format_version"));
        // The box role is of format 2 as well.
        const Result<Action> box = parseAction(withAction(withInputs(pointsWorkflow(), QJsonArray{QJsonObject{{"role", "include_box"}, {"targets", QJsonArray{"points.box"}}}}),
                                                         [](QJsonObject &a) { a.insert("format", 1); }).value("action"));
        QVERIFY(!box);
        QVERIFY2(box.error().message.contains("include_box"), qPrintable(box.error().message));
        // A block that says no format is format 1; a block without click roles is read at 1 and 2 alike.
        QJsonObject silent = withAction(pointsWorkflow(), [](QJsonObject &a) { a.remove("format"); });
        QVERIFY(!parseAction(silent.value("action")));
        QCOMPARE(parseAction(withAction(selectWorkflow(), [](QJsonObject &a) { a.remove("format"); }).value("action"))->format, 1);
        QCOMPARE(parseAction(withAction(selectWorkflow(), [](QJsonObject &a) { a.insert("format", 2); }).value("action"))->format, 2);
    }

    // The click's roles are found by role, never by key: a name on one would make every check skip it, and a plain input that happens to be named
    // like a role stays a plain input (of format 1 too).
    void aClickRoleTakesNoName() {
        for (const char *role : {"include_points", "include_box"}) {
            QJsonArray inputs = pointsWorkflow().value("action").toObject().value("inputs").toArray();
            for (int at = 0; at < inputs.size(); ++at) {
                QJsonObject input = inputs.at(at).toObject();
                if (input.value("role").toString() == role) {
                    input.insert("name", "mine");
                    inputs[at] = input;
                }
            }
            const Result<Action> named = parseAction(withInputs(pointsWorkflow(), inputs).value("action"));
            QVERIFY2(!named, role);
            QCOMPARE(named.error().code, QStringLiteral("action_invalid"));
            QVERIFY2(named.error().message.contains(role) && named.error().message.contains("no name"), qPrintable(named.error().message));
        }
    }

    void aPlainInputNamedLikeAClickRoleIsAPlainInput() {
        for (const char *name : {"include_points", "include_box"}) {
            const QJsonObject workflow = withAction(selectWorkflow(), [&](QJsonObject &a) {
                a.insert("inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"find.text"}}}, QJsonObject{{"name", name}, {"targets", QJsonArray{"boxes.b"}}}});
            });
            const Document document = load(workflow);
            const Action action = **actionOf(document);
            QVERIFY2(!isClickRole(action.input(name)->role), name);
            const Result<ActionGraph> graph = checkAction(action, document, m_registry);
            QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
            QVERIFY(!graph->takesClick());
            ActionBinding binding;
            binding.canvas = "c1";
            binding.revision = "sha256:" + QString(64, 'a');
            binding.values.insert(name, "typed");
            binding.values.insert("prompt", "mug");
            const Document bound = bindAction(document, action, *graph, binding).value();
            QCOMPARE(bound.graph.nodes.value("boxes").inputs.value("b").literal(), QJsonValue("typed")); // bound like any plain input
        }
    }

    void aClicksPointsAreCheckedOnceAgainstTheCanvas_data() {
        QTest::addColumn<QList<QPoint>>("include");
        QTest::addColumn<QString>("words");
        QTest::newRow("good") << QList<QPoint>{{0, 0}, {99, 59}} << "";
        QTest::newRow("none") << QList<QPoint>{} << "Click an object on the picture first.";
        QTest::newRow("right of the canvas") << QList<QPoint>{{100, 20}} << "The point 100,20 is outside the canvas (100 x 60).";
        QTest::newRow("below it") << QList<QPoint>{{1, 60}} << "The point 1,60 is outside the canvas (100 x 60).";
        QTest::newRow("before it") << QList<QPoint>{{-1, 5}} << "The point -1,5 is outside the canvas";
        QTest::newRow("twice") << QList<QPoint>{{5, 5}, {5, 5}} << "The point 5,5 is given twice.";
        QList<QPoint> many;
        for (int n = 0; n < 33; ++n)
            many << QPoint(n, 1);
        QTest::newRow("33 points") << many << "At most 32 points";
        QTest::newRow("32 are many enough") << many.mid(0, 32) << "";
    }
    void aClicksPointsAreCheckedOnceAgainstTheCanvas() {
        QFETCH(QList<QPoint>, include);
        QFETCH(QString, words);
        const Result<PointPrompt> made = PointPrompt::make(include, std::nullopt, QSize(100, 60));
        if (words.isEmpty()) {
            QVERIFY2(made, qPrintable(firstMessage(made.errors())));
            QCOMPARE(made->include(), include);
            return;
        }
        QVERIFY(!made);
        QCOMPARE(made.error().code, QStringLiteral("act_refused"));
        QVERIFY2(made.error().message.contains(words), qPrintable(made.error().message));
    }

    void theCheckFindsTheRegionAndTheWrites() {
        const Result<ActionGraph> graph = check(fillWorkflow());
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QCOMPARE(graph->region, QStringLiteral("region"));
        QCOMPARE(graph->writes, QStringList{"write"});
        // With one Region the block need not name it.
        const Result<ActionGraph> unnamed = check(withAction(fillWorkflow(), [](QJsonObject &a) { a.remove("region"); }));
        QVERIFY(unnamed);
        QCOMPARE(unnamed->region, QStringLiteral("region"));
    }

    void aBindingThatDoesNotFitTheGraphIsBrokenWithTheReason_data() {
        QTest::addColumn<QJsonObject>("workflow");
        QTest::addColumn<QString>("words");
        const QJsonObject base = fillWorkflow();
        QTest::newRow("missing node") << withNode(base, "encode", {}) << "has no node encode";
        QTest::newRow("missing input") << withAction(base, [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"role", "seed"}, {"targets", QJsonArray{"sample.colour"}}}});
        }) << "has no input colour";
        QTest::newRow("wrong type") << withAction(base, [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"sample.steps"}}}});
        }) << "takes number, not text";
        QTest::newRow("mixed types") << withAction(base, [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"name", "mix"}, {"targets", QJsonArray{"sample.steps", "encode.prompt"}}}});
        }) << "different types";
        QTest::newRow("linked") << withAction(base, [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"name", "c"}, {"targets", QJsonArray{"sample.conditioning"}}}});
        }) << "linked to another node";
        QTest::newRow("no region") << withNode(withAction(base, [](QJsonObject &a) { a.remove("region"); }), "region", {}) << "no Canvas Region";
        QTest::newRow("two regions") << withNode(withAction(base, [](QJsonObject &a) { a.remove("region"); }), "second",
                                                 QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.2.0"}, {"inputs", QJsonObject{}}})
                                     << "does not say which one";
        QTest::newRow("region not a region") << withAction(base, [](QJsonObject &a) { a.insert("region", "encode"); }) << "not a Canvas Region";
        QTest::newRow("no write") << withNode(base, "write", {}) << "no Canvas Write";
        QTest::newRow("other canvas") << withNode(withNode(base, "elsewhere", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.2.0"},
                                                                                         {"inputs", QJsonObject{{"canvas", "other"}}}}),
                                                  "write2", QJsonObject{{"type", "fugue/canvas-write"}, {"version", "1.3.0"},
                                                                        {"inputs", QJsonObject{{"canvas", QJsonObject{{"from", "elsewhere.canvas"}}},
                                                                                               {"image", QJsonObject{{"from", "region.image"}}}}}})
                                      << "writes to another canvas";
    }
    void aBindingThatDoesNotFitTheGraphIsBrokenWithTheReason() {
        QFETCH(QJsonObject, workflow);
        QFETCH(QString, words);
        const Result<ActionGraph> graph = check(workflow);
        QVERIFY(!graph);
        QCOMPARE(graph.error().code, QStringLiteral("action_invalid"));
        QVERIFY2(graph.error().message.contains(words), qPrintable(graph.error().message));
        QVERIFY(!graph.error().hint.isEmpty());
    }

    // The canvas, the revision and the selection are the run's: no input of the block reaches them, under any name or through any
    // group, and what would answer for another canvas (a frozen node, a sink in a group, a group with a canvas node's id) is refused.
    void whatTheRunFillsInCannotBeSetByTheFile_data() {
        QTest::addColumn<QJsonObject>("workflow");
        QTest::addColumn<QString>("words");
        const QJsonObject base = fillWorkflow();
        const QJsonObject other = withNode(base, "other", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.2.0"}, {"inputs", QJsonObject{{"canvas", "else"}}}});
        const auto taking = [](const QJsonObject &workflow, const QJsonArray &targets, const QJsonObject &fields = {{"name", "harmless"}, {"label", "Style"}}) {
            QJsonObject input = fields;
            input.insert("targets", targets);
            return withAction(workflow, [&](QJsonObject &a) { a.insert("inputs", QJsonArray{input}); });
        };
        for (const char *port : {"canvas", "revision", "selection", "x", "y", "width", "height"})
            QTest::newRow(port) << taking(base, {QString("region.") + port}) << "fill in";
        QTest::newRow("with a default") << taking(base, {"region.canvas"}, {{"name", "n"}, {"default", "canvas-b"}}) << "fill in";
        QTest::newRow("as the prompt") << taking(base, {"region.canvas"}, {{"role", "prompt"}}) << "fill in";
        QTest::newRow("as the layer") << taking(base, {"region.selection"}, {{"role", "layer"}}) << "fill in";
        QTest::newRow("as the seed") << taking(base, {"region.x"}, {{"role", "seed"}}) << "fill in";
        QTest::newRow("a choice's numbers") << taking(base, {"region.width"}, {{"name", "n"}, {"choices", QJsonArray{"A"}}, {"choice_values", QJsonArray{1}}, {"default", "A"}}) << "fill in";
        QTest::newRow("among other targets") << taking(base, {"encode.prompt", "region.revision"}, {{"role", "prompt"}}) << "fill in";
        for (const char *port : {"canvas", "revision", "selection"})
            QTest::newRow(qPrintable(QString("another Region's ") + port)) << taking(other, {QString("other.") + port}) << "fill in";
        // A group that exposes a Region's canvas as "style", also second among its targets and two groups down.
        const QJsonObject region{{"type", "fugue/canvas-region"}, {"version", "1.2.0"}, {"inputs", QJsonObject{}}};
        const QJsonObject text{{"type", "fugue/text"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}};
        const auto exposing = [](const QJsonObject &nodes, const QJsonArray &targets) {
            return QJsonObject{{"version", "1.0.0"}, {"name", "Look"}, {"inputs", QJsonArray{QJsonObject{{"name", "style"}, {"targets", targets}}}}, {"outputs", QJsonArray{}}, {"nodes", nodes}};
        };
        QJsonObject grouped = base;
        grouped.insert("groups", QJsonObject{{"local/look", exposing({{"r", region}, {"t", text}}, {"t.text", "r.canvas"})},
                                             {"local/outer", exposing({{"in", QJsonObject{{"type", "local/look"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}}}, {"in.style"})}});
        QTest::newRow("through a group") << taking(withNode(grouped, "g", QJsonObject{{"type", "local/look"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}), {"g.style"}) << "fill in";
        QTest::newRow("through two groups") << taking(withNode(grouped, "g", QJsonObject{{"type", "local/outer"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}), {"g.style"}) << "fill in";
        const auto frozen = [&](const QString &node) {
            QJsonObject json = base.value("graph").toObject().value("nodes").toObject().value(node).toObject();
            json.insert("frozen", "sha256:" + QString(64, 'f'));
            return withNode(base, node, json);
        };
        QTest::newRow("a frozen Region") << frozen("region") << "is frozen";
        QTest::newRow("a frozen Write") << frozen("write") << "is frozen";
        const QJsonObject write{{"type", "fugue/canvas-write"}, {"version", "1.3.0"}, {"inputs", QJsonObject{}}};
        QJsonObject hidden = base;
        hidden.insert("groups", QJsonObject{{"local/w", exposing({{"r", region}, {"w", write}}, {"r.canvas"})}});
        QTest::newRow("a Write in a group") << withNode(hidden, "g", QJsonObject{{"type", "local/w"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}) << "inside the group Look";
        for (const char *type : {"fugue/canvas-region", "fugue/canvas-write", "fugue/canvas-new"}) {
            QJsonObject shadowed = base;
            shadowed.insert("groups", QJsonObject{{type, exposing({{"t", text}}, {"t.text"})}});
            QTest::newRow(qPrintable(QString("a group called ") + type)) << shadowed << "the id of the built-in node";
        }
        // A select action is under the same rules.
        const QJsonObject select = selectWorkflow();
        QTest::newRow("a select's canvas") << taking(select, {"region.canvas"}) << "fill in";
        QTest::newRow("a select's revision") << taking(select, {"region.revision"}, {{"role", "prompt"}}) << "fill in";
        QJsonObject frozenSelect = select.value("graph").toObject().value("nodes").toObject().value("select").toObject();
        frozenSelect.insert("frozen", "sha256:" + QString(64, 'f'));
        QTest::newRow("a frozen Select") << withNode(select, "select", frozenSelect) << "is frozen";
        QJsonObject shadowedSelect = select;
        shadowedSelect.insert("groups", QJsonObject{{"fugue/canvas-select", exposing({{"t", text}}, {"t.text"})}});
        QTest::newRow("a group called fugue/canvas-select") << shadowedSelect << "the id of the built-in node";
    }
    void whatTheRunFillsInCannotBeSetByTheFile() {
        QFETCH(QJsonObject, workflow);
        QFETCH(QString, words);
        const Result<ActionGraph> graph = check(workflow);
        QVERIFY(!graph);
        QCOMPARE(graph.error().code, QStringLiteral("action_invalid"));
        QStringList said;
        for (const Error &error : graph.errors())
            said << error.message;
        QVERIFY2(said.join('\n').contains(words), qPrintable(said.join('\n')));
    }

    // Every action Fugue ships stays one.
    void everyBundledAndTemplateActionFitsItsGraph() {
        QStringList files{kBundled};
        const QDir templates(fugueSourceDir() + QStringLiteral("/templates"));
        for (const QString &id : templates.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            files << templates.filePath(id + QStringLiteral("/workflow.fugue"));
        int actions = 0;
        for (const QString &file : std::as_const(files)) {
            const Result<Document> document = Document::loadFile(file);
            if (!document || !document->extra.contains("action"))
                continue;
            Result<std::optional<Action>> action = actionOf(*document);
            QVERIFY2(action, qPrintable(file + ": " + firstMessage(action.errors())));
            // Inputs of a pack that is not here wait for it, as in collectActions.
            (*action)->inputs.removeIf([&](const ActionInput &input) {
                return std::any_of(input.targets.cbegin(), input.targets.cend(), [&](const PortRef &t) {
                    const QString type = document->graph.nodes.value(t.node).type;
                    return !document->groups.contains(type) && !m_registry.nodeType(type);
                });
            });
            const Result<ActionGraph> graph = checkAction(**action, *document, m_registry);
            QVERIFY2(graph, qPrintable(file + ": " + firstMessage(graph.errors())));
            ++actions;
        }
        QVERIFY(actions > 1); // the loop saw the templates (the submodule is there)
    }

    // Were an input to name them all the same (a graph that was not checked), the shown canvas still goes in last.
    void theShownCanvasGoesInLast() {
        const Document document = load(withAction(fillWorkflow(), [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"name", "c"}, {"targets", QJsonArray{"region.canvas"}}, {"default", "canvas-b"}},
                                          QJsonObject{{"name", "r"}, {"targets", QJsonArray{"region.revision"}}, {"default", "other"}},
                                          QJsonObject{{"name", "x"}, {"targets", QJsonArray{"region.x"}}, {"default", 900}},
                                          QJsonObject{{"name", "s"}, {"targets", QJsonArray{"region.selection"}}, {"default", "sha256:b"}}});
        }));
        const ActionGraph graph = check(fillWorkflow()).value();
        const ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {}, {}};
        const Node region = bindAction(document, **actionOf(document), graph, binding)->graph.nodes.value("region");
        QCOMPARE(region.inputs.value("canvas").literal(), QJsonValue("c1"));
        QCOMPARE(region.inputs.value("revision").literal(), QJsonValue(binding.revision));
        QCOMPARE(region.inputs.value("x").literal(), QJsonValue(1));
        QVERIFY(!region.inputs.contains("selection"));
    }

    // A Region whose canvas comes over a link reads whatever the link brings, so a sink of it is not of the shown canvas.
    void aSinkOfARegionWithALinkedCanvasIsOfAnotherCanvas() {
        const QJsonObject linked{{"type", "fugue/canvas-region"}, {"version", "1.4.0"},
                                 {"inputs", QJsonObject{{"canvas", QJsonObject{{"from", "named.text"}}}}}};
        const QJsonObject named{{"type", "fugue/text"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"text", "canvas-0123456789ab"}}}};
        QJsonObject write = kWriteOfRegion;
        write.insert("inputs", QJsonObject{{"canvas", QJsonObject{{"from", "other.canvas"}}}, {"image", QJsonObject{{"from", "region.image"}}}});
        const Result<ActionGraph> fill = check(withNode(withNode(withNode(fillWorkflow(), "named", named), "other", linked), "write2", write));
        QVERIFY(!fill);
        QVERIFY2(fill.error().message.contains("writes to another canvas"), qPrintable(fill.error().message));
        const Result<ActionGraph> select = check(withNode(withNode(withNode(selectWorkflow(), "named", named), "other", linked), "select", selectFrom("other")));
        QVERIFY(!select);
        QVERIFY2(select.error().message.contains("selects on another canvas"), qPrintable(select.error().message));
    }

    // A select action (#238): one Canvas Select of the shown canvas; what reads the words, however far down, is known.
    void aSelectActionHasItsSelectAndKnowsWhatFollowsTheWords() {
        const Result<ActionGraph> graph = check(selectWorkflow());
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QVERIFY(graph->makesSelection());
        QCOMPARE(graph->selects, QStringList{"select"});
        QCOMPARE(graph->words, QStringList{"find"});
        QCOMPARE(graph->afterWords, (QSet<QString>{"boxes", "segment", "select"}));
        QVERIFY(!check(fillWorkflow())->makesSelection());
        // A blank Region beside the selection's is the shown canvas too.
        const Result<ActionGraph> second = check(withNode(withNode(selectWorkflow(), "other", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.4.0"}, {"inputs", QJsonObject{{"canvas", ""}}}}),
                                                          "select", selectFrom("other")));
        QVERIFY2(second, qPrintable(firstMessage(second.errors())));
    }

    void aSelectActionThatDoesMoreOrLessIsBrokenWithTheReason_data() {
        QTest::addColumn<QJsonObject>("workflow");
        QTest::addColumn<QString>("words");
        const QJsonObject base = selectWorkflow();
        QTest::newRow("two selects") << withNode(base, "again", selectFrom("region")) << "2 Canvas Selects";
        QTest::newRow("with a Write") << withNode(base, "write", kWriteOfRegion) << "both makes a selection and changes a canvas";
        QTest::newRow("with a New") << withNode(base, "new", kNew) << "both makes a selection and changes a canvas";
        QTest::newRow("a Write inside a group") << withGroup(base, "local/inner", {{"w", kWriteOfRegion}}) << "Canvas Write is inside the group local/inner";
        QTest::newRow("a New two groups down") << withGroup(withGroup(base, "local/deep", {{"n", kNew}}), "local/outer",
                                                            {{"d", QJsonObject{{"type", "local/deep"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}}})
                                               << "Canvas New is inside the group local/deep";
        QTest::newRow("a Select inside a group") << withGroup(withNode(base, "select", {}), "local/inner", {{"s", selectFrom("region")}}) << "inside the group local/inner";
        QTest::newRow("a hidden Select in a fill") << withGroup(fillWorkflow(), "local/inner", {{"s", selectFrom("region")}}) << "inside the group local/inner";
        QTest::newRow("bounds") << withAction(base, [](QJsonObject &a) { a.insert("selection", "bounds"); }) << "cannot grow the canvas";
        QTest::newRow("other canvas") << withNode(withNode(base, "other", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.4.0"}, {"inputs", QJsonObject{{"canvas", "else"}}}}),
                                                  "select", selectFrom("other"))
                                      << "selects on another canvas";
        QTest::newRow("no select") << withNode(base, "select", {}) << "Canvas Select";
    }
    void aSelectActionThatDoesMoreOrLessIsBrokenWithTheReason() {
        QFETCH(QJsonObject, workflow);
        QFETCH(QString, words);
        const Result<ActionGraph> graph = check(workflow);
        QVERIFY(!graph);
        QCOMPARE(graph.error().code, QStringLiteral("action_invalid"));
        QVERIFY2(firstMessage(graph.errors()).contains(words), qPrintable(firstMessage(graph.errors())));
        QVERIFY(!graph.error().hint.isEmpty());
    }

    // A group that contains itself, or two that contain each other, end the walk (the compile then refuses them), and a loop of links
    // ends the walk from the words.
    void aGroupThatContainsItselfAndALoopOfLinksEndTheWalks() {
        const auto instance = [](const QString &type) { return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}; };
        const QJsonObject self = withGroup(selectWorkflow(), "local/self", {{"again", instance("local/self")}});
        QVERIFY2(check(self), qPrintable(firstMessage(check(self).errors())));
        QCOMPARE(compile(load(self), m_registry).errors().value(0).code, QStringLiteral("group_recursion"));
        const QJsonObject pair = withGroup(withGroup(selectWorkflow(), "local/a", {{"b", instance("local/b")}, {"w", kWriteOfRegion}}), "local/b", {{"a", instance("local/a")}});
        const Result<ActionGraph> mixed = check(pair);
        QVERIFY(!mixed);
        QVERIFY(mixed.error().message.contains("inside the group local/a"));
        // A group whose exposed input is its own instance's.
        QJsonObject exposed = withGroup(selectWorkflow(), "local/self", {{"again", instance("local/self")}});
        QJsonObject groups = exposed.value("groups").toObject();
        QJsonObject group = groups.value("local/self").toObject();
        group.insert("inputs", QJsonArray{QJsonObject{{"name", "words"}, {"targets", QJsonArray{"again.words"}}}});
        groups.insert("local/self", group);
        exposed.insert("groups", groups);
        const Result<ActionGraph> targets = check(withAction(exposed, [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"instance.words"}}}});
        }));
        QVERIFY(!targets);
        QVERIFY(targets.error().message.contains("exposes no input words"));
        const QJsonObject loop = withNode(withNode(selectWorkflow(), "boxes", QJsonObject{{"type", "fugue/text-concat"}, {"version", "1.0.0"},
                                                                                          {"inputs", QJsonObject{{"a", QJsonObject{{"from", "find.text"}}}, {"b", QJsonObject{{"from", "back.text"}}}}}}),
                                          "back", QJsonObject{{"type", "fugue/text-concat"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"a", QJsonObject{{"from", "boxes.text"}}}}}});
        const Result<ActionGraph> looped = check(loop);
        QVERIFY2(looped, qPrintable(firstMessage(looped.errors())));
        QVERIFY(looped->afterWords.contains("back"));
    }

    void aSelectActionWithoutWordsAsksWhatToSelect() {
        const Document document = load(selectWorkflow());
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        const ActionBinding empty{"c1", "sha256:" + QString(64, 'a'), {}, {}, {}, {}, {{"prompt", " "}}, {}};
        QCOMPARE(bindAction(document, action, graph, empty).error().message, QStringLiteral("Type what to select first."));
    }

    // A group instance's exposed input is a target too (design 1.2), of its inner input's type.
    void aGroupsExposedInputIsATarget() {
        QJsonObject workflow = fillWorkflow();
        workflow.insert("groups", QJsonObject{{"local/words", QJsonObject{
            {"version", "1.0.0"}, {"name", "Words"},
            {"inputs", QJsonArray{QJsonObject{{"name", "words"}, {"targets", QJsonArray{"t.text"}}}}},
            {"outputs", QJsonArray{QJsonObject{{"name", "text"}, {"from", "t.text"}}}},
            {"nodes", QJsonObject{{"t", QJsonObject{{"type", "fugue/text"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}}}}}}}});
        workflow = withNode(workflow, "g", QJsonObject{{"type", "local/words"}, {"version", "1.0.0"}, {"inputs", QJsonObject{}}});
        workflow = withAction(workflow, [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"g.words"}}}});
        });
        const Result<ActionGraph> graph = check(workflow);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
    }

    // The binder: workflow and context give the run's document, exactly.
    void bindingPutsTheCanvasTheHeadTheRectangleAndTheValuesIn() {
        const Document document = load(fillWorkflow());
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        ActionBinding binding;
        binding.canvas = "c1";
        binding.revision = "sha256:" + QString(64, 'a');
        binding.rect = RouteRect{10, 20, 30, 40};
        binding.padding = 64;
        binding.scale = 2.5;
        binding.values = {{"prompt", "a red umbrella"}, {"seed", 1234}, {"strength", 3.0}};
        const Result<Document> bound = bindAction(document, action, graph, binding);
        QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
        const QJsonObject nodes = bound->toJson().value("graph").toObject().value("nodes").toObject();
        QCOMPARE(nodes.value("region").toObject().value("inputs").toObject(),
                 QJsonObject({{"canvas", "c1"}, {"revision", binding.revision}, {"x", 10}, {"y", 20}, {"width", 30}, {"height", 40},
                              {"padding", 64}, {"scale", 2.5}}));
        QCOMPARE(nodes.value("encode").toObject().value("inputs").toObject().value("prompt"), QJsonValue("a red umbrella"));
        const QJsonObject sample = nodes.value("sample").toObject().value("inputs").toObject();
        QCOMPARE(sample.value("seed"), QJsonValue(1234));
        QCOMPARE(sample.value("denoise"), QJsonValue(1.0)); // held to the block's max
        QCOMPARE(sample.value("steps"), QJsonValue(4));     // no value: the workflow's own
        // The file is never changed: the document given is as it was.
        QCOMPARE(document.graph.nodes.value("encode").inputs.value("prompt").literal(), QJsonValue("old words"));
        QCOMPARE(bound->sourceHash() == document.sourceHash(), false);
    }

    void aStoredSelectionGoesInByHashAndARectangleDropsAnOldOne() {
        QJsonObject workflow = fillWorkflow();
        QJsonObject withOld = withNode(workflow, "region", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.2.0"},
                                                                     {"inputs", QJsonObject{{"canvas", ""}, {"selection", "sha256:" + QString(64, 'b')}}}});
        const Document document = load(withOld);
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {{"prompt", "x"}}, {}};
        // A rectangle never reads the selection the file held.
        QVERIFY(!bindAction(document, action, graph, binding)->graph.nodes.value("region").inputs.contains("selection"));
        binding.selection = "sha256:" + QString(64, 'c');
        const Node region = bindAction(document, action, graph, binding)->graph.nodes.value("region");
        QCOMPARE(region.inputs.value("selection").literal(), QJsonValue(binding.selection));
        QCOMPARE(region.inputs.value("width").literal(), QJsonValue(3)); // its bounds, as Use selection writes them
    }

    void aNamedLayerIsReadInsteadOfThePictureAndNoneLeavesTheWorkflowsOwn() {
        const Document document = load(fillWorkflow());
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {{"prompt", "x"}}, {}};
        QVERIFY(!bindAction(document, action, graph, binding)->graph.nodes.value("region").inputs.contains("layer"));
        binding.layer = "Sky";
        QCOMPARE(bindAction(document, action, graph, binding)->graph.nodes.value("region").inputs.value("layer").literal(), QJsonValue("Sky"));
    }

    void anotherBlankRegionReadsTheSamePictureAndANamedOneIsLeftAlone() {
        QJsonObject workflow = withNode(fillWorkflow(), "ref", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.2.0"},
                                                                         {"inputs", QJsonObject{{"canvas", ""}, {"x", 5}}}});
        workflow = withNode(workflow, "other", QJsonObject{{"type", "fugue/canvas-region"}, {"version", "1.2.0"}, {"inputs", QJsonObject{{"canvas", "else"}}}});
        const Document document = load(workflow);
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        const ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {}, {}};
        const Document bound = bindAction(document, action, graph, binding).value();
        QCOMPARE(bound.graph.nodes.value("ref").inputs.value("canvas").literal(), QJsonValue("c1"));
        QCOMPARE(bound.graph.nodes.value("ref").inputs.value("revision").literal(), QJsonValue(binding.revision));
        QCOMPARE(bound.graph.nodes.value("ref").inputs.value("x").literal(), QJsonValue(5)); // its rectangle as written
        QCOMPARE(bound.graph.nodes.value("other").inputs.value("canvas").literal(), QJsonValue("else"));
        QVERIFY(!bound.graph.nodes.value("other").inputs.contains("revision"));
    }

    void anEmptyPromptTakesTheFallbackElseIsRefused() {
        const Document document = load(fillWorkflow());
        const Action action = **actionOf(document);
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        const ActionBinding empty{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {{"prompt", "  "}}, {}};
        const Result<Document> refused = bindAction(document, action, graph, empty);
        QVERIFY(!refused);
        QVERIFY(refused.error().message.contains("Type what to put"));
        const Document withFallback = load(withAction(fillWorkflow(), [](QJsonObject &a) {
            a.insert("inputs", QJsonArray{QJsonObject{{"role", "prompt"}, {"targets", QJsonArray{"encode.prompt"}}, {"fallback", "Continue the scene."}}});
        }));
        const Action fallback = **actionOf(withFallback);
        QVERIFY(!fallback.needsPrompt());
        const Document bound = bindAction(withFallback, fallback, graph, empty).value();
        QCOMPARE(bound.graph.nodes.value("encode").inputs.value("prompt").literal(), QJsonValue("Continue the scene."));
        // No selection where one is required: said in words, nothing bound.
        const ActionBinding none{"c1", "sha256:" + QString(64, 'a'), {}, {}, {}, {}, {{"prompt", "x"}}, {}};
        QVERIFY(bindAction(document, action, graph, none).error().message.contains("Select an area first"));
    }

    // A fallback that goes to the wrapper's own text (Generative fill with no words, #847): the typed words go to the Text Template's `a`, and with none the
    // whole instruction is the template, so the wrapper ("Add {a} in the middle of the area...") does not touch it and the Text Encode stays linked.
    static QJsonObject wrappedFill(const QJsonValue &fallbackTargets, const QString &fallback = "Fill in what is around.", const QJsonObject &extra = {}) {
        QJsonObject workflow = withNode(fillWorkflow(), "wrap", QJsonObject{{"type", "fugue/text-template"}, {"version", "1.0.0"},
                                                                          {"inputs", QJsonObject{{"template", "Add {a} in the middle."}, {"a", "a fern"}}}});
        workflow = withNode(workflow, "encode", QJsonObject{{"type", "fugue/text-encode"}, {"version", "1.0.0"},
                                                            {"inputs", QJsonObject{{"prompt", QJsonObject{{"from", "wrap.text"}}},
                                                                                   {"references", QJsonArray{QJsonObject{{"from", "region.image"}}}}}}});
        return withAction(workflow, [&](QJsonObject &a) {
            // With targets of its own the fallback is `fallback_text` and the prompt is not marked optional (an older Fugue then still needs it);
            // without, it is the plain optional prompt with a `fallback`, as before.
            QJsonObject prompt{{"role", "prompt"}, {"targets", QJsonArray{"wrap.a"}}};
            if (fallbackTargets.isUndefined())
                prompt.insert("optional", true);
            if (!fallback.isEmpty())
                prompt.insert(fallbackTargets.isUndefined() ? "fallback" : "fallback_text", fallback);
            if (!fallbackTargets.isUndefined())
                prompt.insert("fallback_targets", fallbackTargets);
            for (auto it = extra.begin(); it != extra.end(); ++it)
                prompt.insert(it.key(), it.value());
            QJsonArray inputs = a.value("inputs").toArray();
            inputs.replace(0, prompt);
            a.insert("inputs", inputs);
        });
    }
    void aFallbackCanBeTheWrappersOwnTextInsteadOfFillingItsPlaceholder() {
        const Document document = load(wrappedFill(QJsonArray{"wrap.template"}));
        const Action action = **actionOf(document);
        QVERIFY(!action.needsPrompt());
        QCOMPARE(action.input("prompt")->fallbackTargets.size(), 1);
        const Result<ActionGraph> checked = checkAction(action, document, m_registry);
        QVERIFY2(checked, qPrintable(firstMessage(checked.errors())));
        const ActionGraph graph = checked.value();
        const ActionBinding typed{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {{"prompt", "a red umbrella"}}, {}};
        const Document withWords = bindAction(document, action, graph, typed).value();
        QCOMPARE(withWords.graph.nodes.value("wrap").inputs.value("a").literal(), QJsonValue("a red umbrella"));
        QCOMPARE(withWords.graph.nodes.value("encode").inputs.value("prompt").from().toString(), QStringLiteral("wrap.text")); // the wrapper stays
        for (const QString &empty : {QString(), QString("   ")}) {
            const ActionBinding none{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {{"prompt", empty}}, {}};
            const Document without = bindAction(document, action, graph, none).value();
            QCOMPARE(without.graph.nodes.value("wrap").inputs.value("template").literal(), QJsonValue("Fill in what is around."));
            QCOMPARE(without.graph.nodes.value("wrap").inputs.value("a").literal(), QJsonValue("a fern")); // the workflow's own, unused
            QCOMPARE(without.graph.nodes.value("encode").inputs.value("prompt").from().toString(), QStringLiteral("wrap.text")); // still linked: the layer is named as for words
        }
        // No prompt given at all (a batch, a script that sends none) is the same.
        const ActionBinding unsaid{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {}, {}};
        QCOMPARE(bindAction(document, action, graph, unsaid).value().graph.nodes.value("wrap").inputs.value("template").literal(), QJsonValue("Fill in what is around."));
    }
    void aFallbackWithoutFallbackTargetsStillGoesToTheInputsOwnTargets() {
        const Document document = load(wrappedFill(QJsonValue(QJsonValue::Undefined)));
        const Action action = **actionOf(document);
        QVERIFY(action.input("prompt")->fallbackTargets.isEmpty());
        const ActionGraph graph = checkAction(action, document, m_registry).value();
        const ActionBinding none{"c1", "sha256:" + QString(64, 'a'), RouteRect{1, 2, 3, 4}, {}, {}, {}, {}, {}};
        const Document bound = bindAction(document, action, graph, none).value();
        QCOMPARE(bound.graph.nodes.value("wrap").inputs.value("a").literal(), QJsonValue("Fill in what is around."));
        QCOMPARE(bound.graph.nodes.value("encode").inputs.value("prompt").from().toString(), QStringLiteral("wrap.text"));
    }
    void aBadFallbackTargetIsSaidInWords() {
        struct Case {
            QJsonValue targets;
            QString fallback;
            QString says;
            QJsonObject extra = {};
        };
        const QList<Case> cases{
            {QJsonArray{"wrap.template"}, QString(), "a `fallback_text` to put there together"},
            {QJsonArray{"wrap.template"}, "   ", "a `fallback_text` to put there together"},
            {QJsonValue(QJsonValue::Undefined), QString(), "a `fallback_text` to put there together", {{"fallback_text", "y"}}},
            {QJsonArray{"wrap.template"}, "x", "both `fallback` and `fallback_text`", {{"fallback", "y"}}},
            {QJsonArray{"wrap.template"}, "x", "is `optional`: leave `optional` out", {{"optional", true}}},
            {QJsonArray{"wrap.template"}, "x", "which only a prompt takes", {{"role", "negative_prompt"}}},
            {QJsonArray{"nobody.prompt"}, "x", "fallback goes to nobody.prompt"},
            {QJsonArray{"sample.steps"}, "x", "which takes number, not text"},
            {QJsonArray{"encode"}, "x", "fallback target that is not"},
            {QJsonArray{}, "x", "not a list"},
            {QJsonValue("wrap.template"), "x", "not a list"},
        };
        for (const Case &c : cases) {
            const Document document = load(wrappedFill(c.targets, c.fallback, c.extra));
            const Result<std::optional<Action>> parsed = actionOf(document);
            Errors errors = parsed ? Errors{} : parsed.errors();
            if (parsed) {
                const Result<ActionGraph> checked = checkAction(**parsed, document, m_registry);
                errors = checked ? Errors{} : checked.errors();
            }
            QVERIFY2(!errors.isEmpty(), qPrintable("no error for " + c.says));
            QVERIFY2(firstMessage(errors).contains(c.says), qPrintable(c.says + " in: " + firstMessage(errors)));
        }
    }

    // The fugue-workflows template carries the same action (#231 slice 2): the Canvas view's task bar lists it from the
    // library; the file compiled into Fugue is only the fallback of a library that lacks it, so the two must agree.
    void theGenerativeFillTemplateCarriesTheBundledAction() {
        const Result<Document> tmpl = Document::loadFile(kTemplate);
        QVERIFY2(tmpl, qPrintable(firstMessage(tmpl.errors())));
        const Result<std::optional<Action>> action = actionOf(*tmpl);
        QVERIFY2(action && action->has_value(), "the template has no action block (is the templates submodule at the pinned commit?)");
        const Result<Document> bundled = Document::loadFile(kBundled);
        QVERIFY(bundled);
        QCOMPARE(tmpl->sourceHash(), bundled->sourceHash());
        QCOMPARE(tmpl->extra.value("action"), bundled->extra.value("action"));
    }

    // The bundled Generative fill (research 5.1): Text Encode's reference is the crop pre-filled with Fill Masked blur, the prompt is
    // wrapped by a Text Template (the action's prompt input targets wrap.a), its block fits its graph, and the bound copy compiles.
    void theBundledGenerativeFillFitsItsGraphAndItsBoundCopyCompiles() {
        const Result<Document> document = Document::loadFile(kBundled);
        QVERIFY2(document, qPrintable(firstMessage(document.errors())));
        const Result<std::optional<Action>> action = actionOf(*document);
        QVERIFY(action && action->has_value());
        QCOMPARE((*action)->name, QStringLiteral("Generative fill"));
        QVERIFY(!(*action)->needsPrompt()); // an empty prompt changes nothing on Klein (research G8): the action's fallback instruction fills from the surroundings
        QCOMPARE((*action)->input("prompt")->fallbackTargets.size(), 1);
        // A released Fugue, which reads neither `fallback_text` nor `fallback_targets` (the feed sends it this file), still needs the words: it would
        // otherwise put the instruction into the wrapper's `a` ("Add Remove the object ... in the middle of the area").
        QJsonObject older = document->extra.value("action").toObject();
        QJsonArray olderInputs = older.value("inputs").toArray();
        QJsonObject olderPrompt = olderInputs.at(0).toObject();
        QCOMPARE(olderPrompt.value("role").toString(), QStringLiteral("prompt"));
        olderPrompt.remove("fallback_text");
        olderPrompt.remove("fallback_targets");
        olderInputs.replace(0, olderPrompt);
        older.insert("inputs", olderInputs);
        Document olderDocument = *document;
        olderDocument.extra.insert("action", older);
        const Result<std::optional<Action>> olderAction = actionOf(olderDocument);
        QVERIFY(olderAction && olderAction->has_value());
        QVERIFY((*olderAction)->needsPrompt());
        const Result<ActionGraph> graph = checkAction(**action, *document, m_registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        const auto &nodes = document->graph.nodes;
        QCOMPARE(nodes.value("encode").inputs.value("references").items().first().from().toString(), QStringLiteral("prefill.image"));
        QCOMPARE(nodes.value("prefill").inputs.value("image").from().toString(), QStringLiteral("region.image"));
        QCOMPARE(nodes.value("prefill").inputs.value("mode").literal(), QJsonValue("blur"));
        QCOMPARE(nodes.value("encode").inputs.value("prompt").from().toString(), QStringLiteral("wrap.text"));
        QVERIFY(nodes.value("region").inputs.value("canvas").literal().toString().isEmpty()); // no canvas id in the file
        ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{100, 100, 200, 150}, {}, 100, 1.5, {{"prompt", "a red umbrella"}, {"seed", 7}}, {}};
        const Result<Document> bound = bindAction(*document, **action, *graph, binding);
        QVERIFY(bound);
        QCOMPARE(bound->graph.nodes.value("wrap").inputs.value("a").literal(), QJsonValue("a red umbrella")); // the words go into the wrapper
        QVERIFY(!hasErrors(compile(*bound, m_registry).problems()));
        // With no words: the fallback instruction is the wrapper's text, the Text Encode stays linked to it, and it still compiles.
        binding.values.remove("prompt");
        const Result<Document> filled = bindAction(*document, **action, *graph, binding);
        QVERIFY(filled);
        QCOMPARE(filled->graph.nodes.value("wrap").inputs.value("template").literal(),
                 QJsonValue("Remove the object and fill in what is behind it, matching the surroundings."));
        QCOMPARE(filled->graph.nodes.value("encode").inputs.value("prompt").from().toString(), QStringLiteral("wrap.text"));
        QVERIFY(!hasErrors(compile(*filled, m_registry).problems()));
    }

    // The Harmonize template (a pasted-together picture made one photograph): an optional selection, the prompt joined to the
    // built-in instruction, a full redraw under a soft mask. Its block fits its graph, no input overlaps, and the bound
    // copy compiles with and without a prompt.
    void theHarmonizeTemplateFitsItsGraphAndItsBoundCopyCompiles() {
        const Result<Document> document = Document::loadFile((fugueSourceDir() + QStringLiteral("/templates/harmonize/workflow.fugue")));
        QVERIFY2(document, qPrintable(firstMessage(document.errors())));
        const Result<std::optional<Action>> action = actionOf(*document);
        QVERIFY(action && action->has_value());
        QCOMPARE((*action)->name, QStringLiteral("Harmonize"));
        QCOMPARE((*action)->selection, QStringLiteral("optional"));
        QVERIFY(!(*action)->needsPrompt()); // the built-in instruction does the work; the prompt only adds to it
        const Result<ActionGraph> graph = checkAction(**action, *document, m_registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QStringList seen; // no two inputs bind one target
        for (const ActionInput &input : (*action)->inputs)
            for (const PortRef &target : input.targets) {
                const QString key = target.node + "." + target.port;
                QVERIFY2(!seen.contains(key), qPrintable(key + " is bound twice"));
                seen << key;
            }
        const auto &nodes = document->graph.nodes;
        QCOMPARE(nodes.value("sample").inputs.value("denoise").literal().toDouble(), 1.0); // below 1 the blurred seam is not redrawn: a frosted ring (GPU check, canvas-actions-verification)
        QVERIFY(nodes.value("sample").inputs.value("soft_mask").literal().toBool());       // seams strong, the rest light
        QVERIFY(nodes.value("region").inputs.value("canvas").literal().toString().isEmpty());
        for (const QVariantMap &prompt : {QVariantMap{}, QVariantMap{{"prompt", "warm evening light"}}}) {
            QMap<QString, QJsonValue> values{{"seed", 7}};
            if (prompt.contains("prompt"))
                values.insert("prompt", prompt.value("prompt").toString());
            // No selection (the whole picture), then a rectangle.
            for (const std::optional<RouteRect> &rect : {std::optional<RouteRect>{}, std::optional<RouteRect>{RouteRect{100, 100, 200, 150}}}) {
                ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), rect, {}, std::nullopt, std::nullopt, values, {}};
                const Result<Document> bound = bindAction(*document, **action, *graph, binding);
                QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
                QVERIFY(!hasErrors(compile(*bound, m_registry).problems()));
            }
        }
    }
    // The Refine, Remove and Expand templates (slice 5 and 7, the benchmark's recommendations in docs/inpaint-workflows): each block
    // fits its graph, no input binds one target twice, and the bound copy compiles with and without a prompt, with and without a
    // rectangle (Expand has no selection of its own: its Region gets the strip).
    void theRefineRemoveAndExpandTemplatesFitTheirGraphsAndTheirBoundCopiesCompile_data() {
        QTest::addColumn<QString>("id");
        QTest::addColumn<QString>("selection");
        QTest::addColumn<bool>("hasPrompt");
        QTest::newRow("refine") << "refine" << "required" << true;
        QTest::newRow("remove") << "remove" << "required" << false;
        QTest::newRow("expand") << "expand" << "bounds" << true;
    }
    void theRefineRemoveAndExpandTemplatesFitTheirGraphsAndTheirBoundCopiesCompile() {
        QFETCH(QString, id);
        QFETCH(QString, selection);
        QFETCH(bool, hasPrompt);
        const Result<Document> document = Document::loadFile((fugueSourceDir() + QStringLiteral("/templates/%1/workflow.fugue")).arg(id));
        QVERIFY2(document, qPrintable(firstMessage(document.errors())));
        const Result<std::optional<Action>> action = actionOf(*document);
        QVERIFY(action && action->has_value());
        QCOMPARE((*action)->selection, selection);
        QVERIFY(!(*action)->needsPrompt()); // Refine and Expand carry a fallback, Remove has no prompt at all
        QCOMPARE(bool((*action)->input("prompt")), hasPrompt);
        const Result<ActionGraph> graph = checkAction(**action, *document, m_registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QStringList seen;
        for (const ActionInput &input : (*action)->inputs)
            for (const PortRef &target : input.targets) {
                const QString key = target.node + "." + target.port;
                QVERIFY2(!seen.contains(key), qPrintable(key + " is bound twice"));
                seen << key;
            }
        const auto &nodes = document->graph.nodes;
        // The bar's Strength starts at the number the file holds (Refine: its default word stands for it).
        const ActionInput *strength = (*action)->input("strength");
        QVERIFY(strength);
        const double shown = strength->choiceValues ? strength->choiceValues->at(strength->choices->indexOf(strength->defaultValue.toString()))
                                                    : strength->defaultValue.toDouble();
        QCOMPARE(nodes.value("sample").inputs.value("denoise").literal().toDouble(), shown);
        QVERIFY(nodes.value("region").inputs.value("canvas").literal().toString().isEmpty());
        for (const bool withPrompt : {false, true}) {
            QMap<QString, QJsonValue> values{{"seed", 7}};
            if (withPrompt && hasPrompt)
                values.insert("prompt", "warm evening light");
            ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{100, 100, 200, 150}, {}, 128, 1.5, values, {}};
            const Result<Document> bound = bindAction(*document, **action, *graph, binding);
            QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
            QVERIFY(!hasErrors(compile(*bound, m_registry).problems()));
            if (hasPrompt)
                QVERIFY(!bound->graph.nodes.value("encode").inputs.value("prompt").literal().toString().trimmed().isEmpty()); // the fallback
        }
    }

    // Upscale (slice 8): the two templates (model, and plain Lanczos) end in a Canvas New sink, not a Write; the selection is `none`, so a
    // rectangle or a painted selection is left out and the Region keeps reading the whole picture; Scale is 2x or 4x by choice_values
    // into both multipliers, and each bound copy compiles. No model is needed to run this: the model is a requirement the bar offers.
    void theUpscaleTemplatesFitTheirGraphsAndReadTheWholePictureWhateverIsSelected_data() {
        QTest::addColumn<QString>("id");
        QTest::addColumn<bool>("model");
        QTest::newRow("with the model") << "upscale" << true;
        QTest::newRow("no model") << "upscale-no-model" << false;
    }
    void theUpscaleTemplatesFitTheirGraphsAndReadTheWholePictureWhateverIsSelected() {
        QFETCH(QString, id);
        QFETCH(bool, model);
        const Result<Document> document = Document::loadFile((fugueSourceDir() + QStringLiteral("/templates/%1/workflow.fugue")).arg(id));
        QVERIFY2(document, qPrintable(firstMessage(document.errors())));
        const Result<std::optional<Action>> action = actionOf(*document);
        QVERIFY2(action && action->has_value(), qPrintable(firstMessage(action.errors())));
        QCOMPARE((*action)->selection, QStringLiteral("none"));
        QVERIFY(!(*action)->input("prompt") && !(*action)->input("seed")); // one click
        QCOMPARE(bool((*action)->input("model")), model);
        const Result<ActionGraph> graph = checkAction(**action, *document, m_registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QCOMPARE(graph->news, QStringList{"new"});
        QVERIFY(graph->writes.isEmpty());
        const ActionInput *scale = (*action)->input("scale");
        QVERIFY(scale && scale->choiceValues);
        for (const QString &word : {QStringLiteral("2x"), QStringLiteral("4x")}) {
            // A rectangle and a stored selection are both left out: the Region's own rectangle (0: the whole) and padding stay.
            ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), RouteRect{100, 100, 200, 150}, "sha256:" + QString(64, 'b'), 128, 1.5,
                                  {{"scale", word}}, {}};
            const Result<Document> bound = bindAction(*document, **action, *graph, binding);
            QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
            const Node &region = bound->graph.nodes.value("region");
            QCOMPARE(region.inputs.value("width").literal().toInt(), 0);
            QCOMPARE(region.inputs.value("padding").literal().toInt(), 0);
            QCOMPARE(region.inputs.value("scale").literal().toDouble(), 1.0);
            QVERIFY(!region.inputs.contains("selection"));
            const double factor = word == "2x" ? 2.0 : 4.0;
            QCOMPARE(bound->graph.nodes.value("wide").inputs.value("b").literal().toDouble(), factor);
            QCOMPARE(bound->graph.nodes.value("tall").inputs.value("b").literal().toDouble(), factor);
            QVERIFY2(!hasErrors(compile(*bound, m_registry).problems()), qPrintable(firstMessage(compile(*bound, m_registry).problems())));
        }
    }

    // Create (#847, OpenFill parity): a new picture from words. `create` reads nothing of the canvas, so it has no Region (the one case the
    // check lets go), makes a new canvas and takes no selection; `create-layer` is `optional`: the selection's box, else the whole picture,
    // at the workflow's own padding 0 (the router decides nothing for it). Size is one of three words, each one number into the shape.
    void theCreateTemplatesFitTheirGraphsAndTheirBoundCopiesCompile_data() {
        QTest::addColumn<QString>("id");
        QTest::addColumn<QString>("selection");
        QTest::newRow("a new canvas") << "create" << "none";
        QTest::newRow("a layer") << "create-layer" << "optional";
    }
    void theCreateTemplatesFitTheirGraphsAndTheirBoundCopiesCompile() {
        QFETCH(QString, id);
        QFETCH(QString, selection);
        const Result<Document> document = Document::loadFile((fugueSourceDir() + QStringLiteral("/templates/%1/workflow.fugue")).arg(id));
        QVERIFY2(document, qPrintable(firstMessage(document.errors())));
        const Result<std::optional<Action>> action = actionOf(*document);
        QVERIFY2(action && action->has_value(), qPrintable(firstMessage(action.errors())));
        QCOMPARE((*action)->selection, selection);
        QVERIFY((*action)->needsPrompt());
        QVERIFY((*action)->input("seed"));
        const Result<ActionGraph> graph = checkAction(**action, *document, m_registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        const bool layer = id == "create-layer";
        QCOMPARE(graph->region.isEmpty(), !layer);
        QCOMPARE(graph->news, layer ? QStringList{} : QStringList{"new"});
        QCOMPARE(graph->writes, layer ? QStringList{"write"} : QStringList{});
        const QStringList sizes{"Square", "Landscape", "Portrait"};
        const QList<int> shapes{0, 1, 2};
        for (int at = 0; at < 3; ++at) {
            ActionBinding binding;
            binding.canvas = "c1";
            binding.revision = "sha256:" + QString(64, 'a');
            binding.rect = layer ? std::optional<RouteRect>(RouteRect{20, 30, 200, 150}) : std::nullopt;
            binding.values = {{"prompt", "a lighthouse"}, {"size", sizes.at(at)}};
            const Result<Document> bound = bindAction(*document, **action, *graph, binding);
            QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
            QCOMPARE(bound->graph.nodes.value("shape").inputs.value("b").literal().toInt(), shapes.at(at));
            QCOMPARE(bound->graph.nodes.value("encode").inputs.value("prompt").literal().toString(), QStringLiteral("a lighthouse"));
            if (layer) {
                const Node &region = bound->graph.nodes.value("region");
                QCOMPARE(region.inputs.value("x").literal().toInt(), 20);
                QCOMPARE(region.inputs.value("width").literal().toInt(), 200);
                QCOMPARE(region.inputs.value("padding").literal().toInt(), 0); // the box itself, not the router's room round it
                QCOMPARE(region.inputs.value("blend_room").literal().toInt(), 0); // nor the blend's: its Write does not blend (#882)
                QCOMPARE(region.inputs.value("canvas").literal().toString(), QStringLiteral("c1"));
            } else {
                QVERIFY(!bound->graph.nodes.contains(QString())); // nothing was made for a Region that is not there
            }
            const Compilation compiled = compile(*bound, m_registry);
            QVERIFY2(compiled.ok(), qPrintable(compiled.errors().value(0).message));
        }
        // A Write whose stitch does not come straight from the Region, or whose Blend is linked, may still blend: the Region keeps its room (#882).
        if (layer) {
            ActionBinding binding;
            binding.canvas = "c1";
            binding.revision = "sha256:" + QString(64, 'a');
            binding.rect = RouteRect{20, 30, 200, 150};
            binding.values = {{"prompt", "a lighthouse"}};
            for (const QString &change : {QStringLiteral("stitch elsewhere"), QStringLiteral("blend linked")}) {
                Document changed = *document;
                Node &write = changed.graph.nodes["write"];
                if (change == "stitch elsewhere")
                    write.inputs.remove(QStringLiteral("stitch"));
                else
                    write.inputs.insert(QStringLiteral("blend"), InputValue::link(PortRef{QStringLiteral("shape"), QStringLiteral("value")}));
                const Result<Document> bound = bindAction(changed, **action, *graph, binding);
                QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
                QVERIFY2(!bound->graph.nodes.value("region").inputs.contains("blend_room"), qPrintable(change));
            }
        }
        // Without a rectangle the layer action takes the whole picture: the Region keeps its 0 0 0 0.
        if (layer) {
            ActionBinding binding;
            binding.canvas = "c1";
            binding.revision = "sha256:" + QString(64, 'a');
            binding.values = {{"prompt", "a lighthouse"}};
            const Result<Document> bound = bindAction(*document, **action, *graph, binding);
            QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
            QCOMPARE(bound->graph.nodes.value("region").inputs.value("width").literal().toInt(), 0);
        }
    }

    // The one case a missing Region is allowed is an action of nothing but new canvases that takes no selection.
    void aRegionIsOnlyLeftOutOfAnActionThatReadsNothing_data() {
        QTest::addColumn<QJsonObject>("workflow");
        QTest::addColumn<QString>("words");
        const QJsonObject make{{"type", "fugue/solid-mask"}, {"version", "1.0.1"}, {"inputs", QJsonObject{}}};
        const QJsonObject newOf{{"type", "fugue/canvas-new"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"image", QJsonObject{{"from", "make.mask"}}}}}};
        const auto base = [&](const QString &selection) {
            QJsonObject workflow{{"fugue", 1}, {"action", QJsonObject{{"format", 1}, {"name", "Make"}, {"selection", selection}, {"inputs", QJsonArray{}}}},
                                 {"graph", QJsonObject{{"nodes", QJsonObject{{"make", make}, {"new", newOf}}}}}};
            return workflow;
        };
        QTest::newRow("a selection none") << base("none") << QString();
        QTest::newRow("a selection optional") << base("optional") << "no Canvas Region";
        QTest::newRow("a selection required") << base("required") << "no Canvas Region";
        QTest::newRow("a region named") << withAction(base("none"), [](QJsonObject &a) { a.insert("region", "region"); }) << "no Canvas Region";
        QTest::newRow("a Write and no Region") << withNode(base("none"), "write", kWriteOfRegion) << "no Canvas Region";
        QTest::newRow("nothing lands") << withNode(base("none"), "new", {}) << "no Canvas Region";
    }
    void aRegionIsOnlyLeftOutOfAnActionThatReadsNothing() {
        QFETCH(QJsonObject, workflow);
        QFETCH(QString, words);
        const Result<ActionGraph> graph = check(workflow);
        if (words.isEmpty()) {
            QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
            QVERIFY(graph->region.isEmpty() && graph->regions.isEmpty());
            return;
        }
        QVERIFY(!graph);
        QVERIFY2(graph.error().message.contains(words), qPrintable(graph.error().message));
    }

    // Remove background (slice 6): the template carries the Remove Background pack; with it loaded the block fits its graph (the layer
    // role goes to Region's Layer and Write's Onto, the model and the threshold to the pack's node), and the bound copy compiles with and
    // without a selection. The pack's absence is the window's offer (tests/canvas/test_canvas_actions.cpp), not this check's.
    void theRemoveBackgroundTemplateFitsItsGraphWithItsPackLoaded() {
        const QString folder = (fugueSourceDir() + QStringLiteral("/templates/remove-background-action"));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        const LoadedPack pack = loadPack(registry, folder + "/packs/io.github.bmaltais.fugue-remove-background");
        QVERIFY2(pack.enabled && pack.disabled.isEmpty(), "the carried pack does not load");
        const Result<Document> document = Document::loadFile(folder + "/workflow.fugue");
        QVERIFY2(document, qPrintable(firstMessage(document.errors())));
        const Result<std::optional<Action>> action = actionOf(*document);
        QVERIFY(action && action->has_value());
        QCOMPARE((*action)->selection, QStringLiteral("optional"));
        QVERIFY(!(*action)->input("prompt")); // one click: no prompt, no seed
        QVERIFY(!(*action)->input("seed"));
        const Result<ActionGraph> graph = checkAction(**action, *document, registry);
        QVERIFY2(graph, qPrintable(firstMessage(graph.errors())));
        QCOMPARE(graph->writes, QStringList{"write"});
        QVERIFY(document->graph.nodes.value("region").inputs.value("canvas").literal().toString().isEmpty());
        for (const std::optional<RouteRect> &rect : {std::optional<RouteRect>{}, std::optional<RouteRect>{RouteRect{20, 30, 200, 150}}}) {
            ActionBinding binding{"c1", "sha256:" + QString(64, 'a'), rect, {}, std::nullopt, std::nullopt, {{"layer", "Photo"}}, {}};
            const Result<Document> bound = bindAction(*document, **action, *graph, binding);
            QVERIFY2(bound, qPrintable(firstMessage(bound.errors())));
            QCOMPARE(bound->graph.nodes.value("region").inputs.value("layer").literal().toString(), QStringLiteral("Photo"));
            QCOMPARE(bound->graph.nodes.value("write").inputs.value("onto").literal().toString(), QStringLiteral("Photo"));
            QCOMPARE(bound->graph.nodes.value("region").inputs.value("padding").literal().toInt(), 0); // the layer whole, not the router's
            const Compilation compiled = compile(*bound, registry);
            QVERIFY2(compiled.ok(), qPrintable(compiled.errors().value(0).message));
        }
    }
};

QTEST_GUILESS_MAIN(TestCanvasAction)
#include "test_canvas_action.moc"
