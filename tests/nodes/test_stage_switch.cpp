// Switches (spec 4.9, engine/stage_check.h): an app or action input with no role and a `bypass` list takes a stage out of the run's copy
// while it is off. What is proved here: the binding (off bypasses, on puts back whatever the file says, the file is never changed), the
// check (a stage whose removal starves a reader through a strict input is refused in words that name the reader and the input, a stage
// that ends in a lazy Switch chosen by the same switch is accepted, what passes through is said) and the real template it is proved on.
// The window's form and the CLI are in test_app_view and test_cli_app.

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include "../test_paths.h"
#include "engine/app_binding.h"
#include "engine/canvas_act.h"
#include "engine/canvas_action.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/lazy_reach.h"
#include "engine/registry.h"
#include "engine/stage_check.h"
#include "nodes/builtin.h"

using namespace fugue;
using namespace fugue::app;

namespace {

// A picture through a stage that keeps its type (`up`), and one that goes through a latent and back (`enc`, `dec`), the way a second
// pass does. `pick` is a Switch at the exit of that second pass; `save` reads it. Written by `json`.
QJsonObject node(const char *type, const QJsonObject &inputs, const char *mode = nullptr) {
    QJsonObject out{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
    if (mode)
        out.insert("mode", mode);
    return out;
}

QJsonObject from(const char *port) { return QJsonObject{{"from", port}}; }

QJsonObject workflow(const QJsonObject &block, const QJsonObject &nodes) {
    return QJsonObject{{"fugue", 1}, {"app", block}, {"graph", QJsonObject{{"nodes", nodes}}}};
}

QJsonObject appBlock(const QJsonArray &inputs, int format = 2) {
    return QJsonObject{{"format", format}, {"title", "Stage"}, {"inputs", inputs}, {"outputs", QJsonArray{QJsonObject{{"node", "save"}}}}};
}

// Load, then Resize (the stage `up`, picture to picture), then Save.
QJsonObject pictureStage() {
    return QJsonObject{{"load", node("fugue/load-image", {{"file", "a.png"}})},
                       {"up", node("fugue/resize-megapixels", {{"image", from("load.image")}, {"megapixels", 4}})},
                       {"save", node("fugue/save-image", {{"image", from("up.image")}, {"name", "out"}})}};
}

// Load, an encode and a decode (the stage: picture to latent to picture), then Save, which reads the decode directly or through a Switch.
QJsonObject latentStage(bool throughSwitch) {
    QJsonObject nodes{{"load", node("fugue/load-image", {{"file", "a.png"}})},
                      {"enc", node("fugue/vae-encode", {{"image", from("load.image")}})},
                      {"dec", node("fugue/vae-decode", {{"latent", from("enc.latent")}})}};
    if (throughSwitch) {
        nodes.insert("pick", node("fugue/switch", {{"condition", true}, {"on_true", from("dec.image")}, {"on_false", from("load.image")}}));
        nodes.insert("save", node("fugue/save-image", {{"image", from("pick.value")}, {"name", "out"}}));
    } else {
        nodes.insert("save", node("fugue/save-image", {{"image", from("dec.image")}, {"name", "out"}}));
    }
    return nodes;
}

QJsonObject sw(const char *name, const QJsonArray &bypass, const QJsonObject &more = {}) {
    QJsonObject input{{"name", name}, {"bypass", bypass}, {"label", "Stage"}};
    for (auto it = more.begin(); it != more.end(); ++it)
        input.insert(it.key(), it.value());
    return input;
}

Document load(const QJsonObject &json) {
    const Result<Document> loaded = Document::fromJson(json);
    if (!loaded)
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

App appOfDocument(const Document &document) {
    const Result<std::optional<App>> parsed = appOf(document);
    if (!parsed || !parsed->has_value())
        qFatal("fixture has no readable app: %s", parsed ? "none" : qPrintable(parsed.error().message));
    return **parsed;
}

QString messages(const Errors &errors) {
    QStringList all;
    for (const Error &error : errors)
        all << error.message;
    return all.join(QLatin1Char('\n'));
}

CompileOptions allowUnset() {
    CompileOptions options;
    options.allowUnsetInputs = true; // the fixtures leave the pictures and the model to the run
    return options;
}

NodeMode modeOf(const Document &document, const char *node) { return document.graph.nodes.value(node).mode; }

} // namespace

class TestStageSwitch : public QObject {
    Q_OBJECT
    Registry m_registry;

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(m_registry); }

    // Off bypasses the listed nodes in the run's copy; on puts them back to normal whatever the file says; the file is never changed.
    void offBypassesTheStageAndOnPutsItBack() {
        QJsonObject nodes = pictureStage();
        nodes.insert("up", node("fugue/resize-megapixels", {{"image", from("load.image")}}, "mute")); // the file has it muted
        const Document document = load(workflow(appBlock({sw("scale", {"up"}, {{"off", "the picture goes on unscaled"}})}), nodes));
        const App app = appOfDocument(document);
        QVERIFY2(checkApp(app, document, m_registry).isEmpty(), qPrintable(messages(checkApp(app, document, m_registry))));

        const Result<Document> off = bindApp(document, app, {{"scale", false}});
        QVERIFY(off);
        QCOMPARE(modeOf(*off, "up"), NodeMode::Bypass);
        const Result<Document> on = bindApp(document, app, {{"scale", true}});
        QVERIFY(on);
        QCOMPARE(modeOf(*on, "up"), NodeMode::Normal); // not Mute, as the file had it
        const Result<Document> unsaid = bindApp(document, app, {});
        QCOMPARE(modeOf(*unsaid, "up"), NodeMode::Normal); // a switch is on unless something says otherwise
        const Result<Document> words = bindApp(document, app, {{"scale", "off"}});
        QCOMPARE(modeOf(*words, "up"), NodeMode::Bypass);
        QCOMPARE(modeOf(document, "up"), NodeMode::Mute); // the file's document is untouched

        // The run's copy compiles to what the words say: off, Save reads the picture straight from Load; on, it reads Resize.
        const Compilation compiledOff = compile(*off, m_registry);
        QVERIFY(compiledOff.ok());
        QVERIFY(!compiledOff->nodes.contains("up"));
        QCOMPARE(compiledOff->nodes.value("save").inputs.value("image").from().node, QStringLiteral("load"));
        const Compilation compiledOn = compile(*on, m_registry);
        QVERIFY(compiledOn.ok());
        QCOMPARE(compiledOn->nodes.value("save").inputs.value("image").from().node, QStringLiteral("up"));
    }

    // Load Image's Width and Height measure its picture; a bypass does not hand its `megapixels` setting on as both (#956, spec 3.5).
    void aBypassedLoadImageGivesNoSizeFromItsMegapixels() {
        const QJsonObject nodes{{"load", node("fugue/load-image", {{"file", "a.png"}, {"megapixels", 2}}, "bypass")},
                                {"gen", node("fugue/generate-image", {{"prompt", "a fox"}, {"width", from("load.width")}, {"height", from("load.height")}})},
                                {"save", node("fugue/save-image", {{"image", from("gen.image")}, {"name", "out"}})}};
        const Compilation compiled = compile(load(workflow(QJsonObject{}, nodes)), m_registry, allowUnset());
        QVERIFY(compiled.ok());
        const CompiledNode &gen = compiled->nodes.value("gen");
        QVERIFY(gen.inputs.value("width").isEmpty());
        QVERIFY(gen.inputs.value("height").isEmpty());
    }

    // Number Math declares `bypass_from: a`, so a bypassed one still hands its first number on (the Upscale template's wide and tall).
    void aBypassedNumberMathPassesItsAOn() {
        const QJsonObject nodes{{"wide", node("fugue/number-math", {{"a", 640}, {"b", 2}}, "bypass")},
                                {"gen", node("fugue/generate-image", {{"prompt", "a fox"}, {"width", from("wide.value")}})},
                                {"save", node("fugue/save-image", {{"image", from("gen.image")}, {"name", "out"}})}};
        const Compilation compiled = compile(load(workflow(QJsonObject{}, nodes)), m_registry, allowUnset());
        QVERIFY(compiled.ok());
        QCOMPARE(compiled->nodes.value("gen").inputs.value("width").literal().toInt(), 640);
    }

    void aDefaultOfFalseStartsTheStageOff() {
        const Document document = load(workflow(appBlock({sw("scale", {"up"}, {{"default", false}})}), pictureStage()));
        const App app = appOfDocument(document);
        QCOMPARE(modeOf(*bindApp(document, app, {}), "up"), NodeMode::Bypass);
        QCOMPARE(modeOf(*bindApp(document, app, {{"scale", true}}), "up"), NodeMode::Normal);
    }

    // A node that two inputs list stays out while any of them is off.
    void aNodeAnyInputBypassesStaysBypassed() {
        const Document document = load(workflow(appBlock({sw("one", {"up"}), sw("two", {"up"})}), pictureStage()));
        const App app = appOfDocument(document);
        QCOMPARE(modeOf(*bindApp(document, app, {{"one", false}, {"two", true}}), "up"), NodeMode::Bypass);
        QCOMPARE(modeOf(*bindApp(document, app, {{"one", true}, {"two", true}}), "up"), NodeMode::Normal);
    }

    // The declaration: a switch is of format 2, takes a boolean default, boolean targets, nodes of the workflow, and none of an app's outputs.
    void aSwitchIsDeclaredInWords() {
        const QJsonObject nodes = pictureStage();
        // Format 1 would be read by an older Fugue as a plain input, so the stage would run whatever the switch says.
        const Result<App> old = parseApp(appBlock({sw("scale", {"up"})}, 1));
        QVERIFY(!old);
        QVERIFY2(old.error().message.contains("only in a block of format 2"), qPrintable(old.error().message));
        const Result<App> number = parseApp(appBlock({sw("scale", {"up"}, {{"default", 3}})}));
        QVERIFY(!number);
        QVERIFY(number.error().message.contains("true (on) or false (off)"));
        const Result<App> words = parseApp(appBlock({sw("scale", {"up"}, {{"choices", QJsonArray{"a"}}})}));
        QVERIFY(!words);

        const auto checked = [&](const QJsonObject &input) {
            const Document document = load(workflow(appBlock({input}), nodes));
            return messages(checkApp(appOfDocument(document), document, m_registry));
        };
        QVERIFY2(checked(sw("scale", {"ghost"})).contains("ghost, which is not a node"), "a node the workflow lacks");
        QVERIFY2(checked(sw("scale", {"save"})).contains("an output of the app"), "the app's own output");
        QVERIFY2(checked(sw("scale", {"up"}, {{"targets", QJsonArray{"up.megapixels"}}})).contains("takes number, not true or false"), "a target that is not a boolean");
        QVERIFY2(checked(sw("scale", {"up"})).isEmpty(), qPrintable(checked(sw("scale", {"up"}))));
        // It is written back as it was read, and as format 2 whatever format the block said (a hand-made App value).
        const Document document = load(workflow(appBlock({sw("scale", {"up"}, {{"off", "x"}})}), nodes));
        QCOMPARE(toJson(appOfDocument(document)).value("inputs").toArray().at(0).toObject(), sw("scale", {"up"}, {{"off", "x"}}));
    }

    // Refused: with the stage off, Save has nothing on its image, because the decode has no picture to pass on.
    void aStageThatLeavesAReaderEmptyIsRefusedInWords() {
        const Document document = load(workflow(appBlock({sw("detail", {"enc", "dec"})}), latentStage(false)));
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().code, QStringLiteral("app_invalid"));
        QCOMPARE(errors.first().message,
                 QStringLiteral("The input \"detail\" cannot be turned off: Save Image (save) would get nothing on its input \"image\", "
                                "because the bypassed VAE Decode (dec) has no input of that type to pass on."));
        QVERIFY(errors.first().hint.contains("Put a Switch after the stage"));
        // The same through a stage that lists only the first node: the decode is still there and has nothing to read.
        const Document partial = load(workflow(appBlock({sw("detail", {"enc"})}), latentStage(false)));
        QVERIFY(messages(checkApp(appOfDocument(partial), partial, m_registry)).contains("VAE Decode (dec) would get nothing on its input \"latent\""));
    }

    // Accepted: the stage ends in a lazy Switch, and the switch's own value is its condition, so off chooses the side that skips the stage.
    void aLazySwitchAtTheExitAcceptsIt() {
        const Document document = load(workflow(appBlock({sw("detail", {"enc", "dec"}, {{"targets", QJsonArray{"pick.condition"}}, {"off", "the picture goes on as it came"}})}),
                                                latentStage(true)));
        const App app = appOfDocument(document);
        QVERIFY2(checkApp(app, document, m_registry).isEmpty(), qPrintable(messages(checkApp(app, document, m_registry))));
        const Result<Document> off = bindApp(document, app, {{"detail", false}});
        QVERIFY(off);
        QCOMPARE(off->graph.nodes.value("pick").inputs.value("condition").literal(), QJsonValue(false)); // the same value drives the Switch
        QCOMPARE(modeOf(*off, "enc"), NodeMode::Bypass);
        QCOMPARE(modeOf(*off, "dec"), NodeMode::Bypass);
        const Compilation compiled = compile(*off, m_registry, allowUnset());
        QVERIFY2(compiled.ok(), qPrintable(messages(compiled.problems())));
        QVERIFY(compiled->skipped.isEmpty()); // nothing starves
        QCOMPARE(compiled->nodes.value("pick").lazyDropped.value("on_true"), QStringLiteral("upstream_empty")); // the stage's side is empty and not asked for
        const Result<Document> on = bindApp(document, app, {{"detail", true}});
        QCOMPARE(on->graph.nodes.value("pick").inputs.value("condition").literal(), QJsonValue(true));
        QCOMPARE(modeOf(*on, "dec"), NodeMode::Normal);
    }

    // Refused: the Switch exists but nothing tells it to choose the other side while the stage is off.
    void aSwitchThatStillChoosesTheStageIsRefused() {
        const Document document = load(workflow(appBlock({sw("detail", {"enc", "dec"})}), latentStage(true))); // pick.condition is written true
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.contains("Switch (pick) would ask for its input \"on_true\", which the stage no longer feeds"), qPrintable(errors.first().message));
        QVERIFY(errors.first().hint.contains("Give the Switch's condition to this input's targets"));
    }

    // What passes through: the block's words, else the nodes that read the stage and what they read instead.
    void whatPassesThroughIsSaid() {
        const Document said = load(workflow(appBlock({sw("scale", {"up"}, {{"off", "the picture goes on unscaled"}})}), pictureStage()));
        QCOMPARE(switchReports(appOfDocument(said), said, m_registry).first().off, QStringLiteral("Off: the picture goes on unscaled."));
        const Document composed = load(workflow(appBlock({sw("scale", {"up"})}), pictureStage()));
        const QList<SwitchReport> reports = switchReports(appOfDocument(composed), composed, m_registry);
        QCOMPARE(reports.size(), 1);
        QCOMPARE(reports.first().key, QStringLiteral("scale"));
        QCOMPARE(reports.first().off, QStringLiteral("Off: Save Image (save) takes Load Image (load) instead."));
        QVERIFY(reports.first().errors.isEmpty());
    }

    // An action's block is the same list: a switch is of format 3 (2 was the click roles, and a Fugue that reads 2 would run the stage whatever the
    // switch says), is bound the same way and is checked in checkAction.
    void anActionTakesTheSameSwitch() {
        QJsonObject nodes = pictureStage();
        nodes.remove("load");
        nodes.remove("save");
        nodes.insert("region", node("fugue/canvas-region", {}));
        nodes.insert("up", node("fugue/resize-megapixels", {{"image", from("region.image")}, {"megapixels", 4}}));
        nodes.insert("write", node("fugue/canvas-write", {{"image", from("up.image")}, {"canvas", from("region.canvas")}}));
        const auto block = [](int format) {
            return QJsonObject{{"format", format}, {"name", "Scale"}, {"selection", "none"}, {"inputs", QJsonArray{sw("scale", {"up"})}}};
        };
        const auto make = [&](int format) { return load(QJsonObject{{"fugue", 1}, {"action", block(format)}, {"graph", QJsonObject{{"nodes", nodes}}}}); };
        QVERIFY(!canvas::actionOf(make(1)));
        const Result<std::optional<canvas::Action>> second = canvas::actionOf(make(2));
        QVERIFY(!second);
        QVERIFY2(second.error().message.contains("only in a block of format 3"), qPrintable(second.error().message));
        const Result<canvas::Action> future = canvas::parseAction(QJsonObject{{"format", 4}, {"name", "Scale"}});
        QCOMPARE(future.error().code, QStringLiteral("unsupported_format_version"));
        const Document document = make(3);
        const Result<std::optional<canvas::Action>> parsed = canvas::actionOf(document);
        QVERIFY2(parsed, parsed ? "" : qPrintable(parsed.error().message));
        const canvas::Action &action = **parsed;
        const Result<canvas::ActionGraph> graph = canvas::checkAction(action, document, m_registry);
        QVERIFY2(graph, graph ? "" : qPrintable(graph.errors().first().message));
        QCOMPARE(graph->switchOff.value("scale"), QStringLiteral("Off: Canvas Write (write) takes Canvas Region (region) instead.")); // worked out once, with the check
        canvas::ActionBinding binding;
        binding.canvas = "c1";
        binding.revision = "r1";
        binding.rect = canvas::RouteRect{0, 0, 64, 64};
        binding.values.insert("scale", false);
        const Result<Document> off = canvas::bindAction(document, action, *graph, binding);
        QVERIFY2(off, off ? "" : qPrintable(off.errors().first().message));
        QCOMPARE(modeOf(*off, "up"), NodeMode::Bypass);
        binding.values.insert("scale", true);
        QCOMPARE(modeOf(*canvas::bindAction(document, action, *graph, binding), "up"), NodeMode::Normal);
    }

    // A stage that is off needs none of its models: a run's copy has the stage bypassed, a bypassed node never runs, so the models a run needs (what
    // readiness, `app run`, `canvas act` and `canvas places` ask for) leave out what it holds. The file's own list (Document::models) is unchanged.
    void aStageThatIsOffNeedsNoModels() {
        const QJsonObject handle{{"resource", "fugue/upscale-model"}, {"hash", "sha256:" + QString(64, QLatin1Char('c'))}, {"name", "x.pth"}};
        QJsonObject nodes = pictureStage();
        nodes.insert("um", node("fugue/load-upscale-model", {{"model", handle}}));
        nodes.insert("up", node("fugue/upscale-with-model", {{"image", from("load.image")}, {"model", from("um.model")}}));
        const Document document = load(workflow(appBlock({sw("scale", {"um", "up"})}), nodes));
        const App app = appOfDocument(document);
        QCOMPARE(modelsThatRun(*bindApp(document, app, {{"scale", true}})).size(), 1);
        QCOMPARE(modelsThatRun(*bindApp(document, app, {{"scale", false}})).size(), 0);
        QCOMPARE(document.models().size(), 1); // the file's own list: the requirements and a share package keep the model

        // An action: `canvas act --set scale=off` and `canvas places` read the copy withValues gives.
        QJsonObject actionNodes = nodes;
        actionNodes.remove("load");
        actionNodes.remove("save");
        actionNodes.insert("region", node("fugue/canvas-region", {}));
        actionNodes.insert("up", node("fugue/upscale-with-model", {{"image", from("region.image")}, {"model", from("um.model")}}));
        actionNodes.insert("write", node("fugue/canvas-write", {{"image", from("up.image")}, {"canvas", from("region.canvas")}}));
        const Document actionDocument = load(QJsonObject{{"fugue", 1},
                                                         {"action", QJsonObject{{"format", 3}, {"name", "Scale"}, {"selection", "none"}, {"inputs", QJsonArray{sw("scale", {"um", "up"})}}}},
                                                         {"graph", QJsonObject{{"nodes", actionNodes}}}});
        const Result<std::optional<canvas::Action>> parsed = canvas::actionOf(actionDocument);
        QVERIFY2(parsed, parsed ? "" : qPrintable(parsed.error().message));
        canvas::ActionEntry entry;
        entry.document = actionDocument;
        entry.action = **parsed;
        QCOMPARE(modelsThatRun(canvas::withValues(entry, {{"scale", true}})).size(), 1);
        const Document off = canvas::withValues(entry, {{"scale", false}});
        QCOMPARE(modelsThatRun(off).size(), 0);
        QCOMPARE(modeOf(off, "up"), NodeMode::Bypass); // what `canvas places` skips when it counts the services the nodes ask for
        QCOMPARE(modelsThatRun(canvas::withValues(entry, {})).size(), 1); // no value, no default: the stage is on
    }

    // What the check could not settle comes with the listed action (the bar's popover says it); the action is not broken for it.
    void anActionListsWhatTheCheckCouldNotSettle() {
        QJsonObject nodes{{"region", node("fugue/canvas-region", {})},
                          {"up", node("io.example.missing/ghost", {{"image", from("region.image")}})},
                          {"write", node("fugue/canvas-write", {{"image", from("up.image")}, {"canvas", from("region.canvas")}})}};
        const QJsonObject json{{"fugue", 1},
                               {"action", QJsonObject{{"format", 3}, {"name", "Scale"}, {"selection", "none"}, {"inputs", QJsonArray{sw("scale", {"up"})}}}},
                               {"graph", QJsonObject{{"nodes", nodes}}}};
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile file(dir.filePath("scale.fugue"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(json).toJson());
        file.close();
        const QList<canvas::ActionEntry> entries = canvas::collectActions({canvas::ActionSource{"scale", file.fileName(), false, {}}}, m_registry);
        QCOMPARE(entries.size(), 1);
        QVERIFY2(entries.first().broken.isEmpty(), qPrintable(entries.first().broken));
        QCOMPARE(entries.first().warned.size(), 1);
        QVERIFY2(entries.first().warned.first().contains("was not checked for turning off"), qPrintable(entries.first().warned.join('\n')));
    }

    // The check is remembered by what it read: an app of four switches is 16 compiles, so a window that lists the template again, a download that finishes,
    // or another command must not pay them again. A changed graph, block or node type is another answer. FUGUE_SHOW_TIMES=1 prints the times.
    void theCheckIsRememberedByWhatItRead() {
        QJsonObject nodes{{"load", node("fugue/load-image", {{"file", "a.png"}})}};
        QJsonArray switches;
        QString last = "load";
        for (const char *name : {"s1", "s2", "s3", "s4"}) {
            const QString id = QString("up%1").arg(name);
            nodes.insert(id, node("fugue/resize-megapixels", {{"image", from(qPrintable(last + ".image"))}, {"megapixels", 4}}));
            switches.append(sw(name, {id}));
            last = id;
        }
        nodes.insert("save", node("fugue/save-image", {{"image", from(qPrintable(last + ".image"))}, {"name", "out"}}));
        const Document document = load(workflow(appBlock(switches), nodes));
        const App app = appOfDocument(document);
        const auto timed = [&](const Document &doc, const char *what) {
            QElapsedTimer timer;
            timer.start();
            const Errors errors = checkApp(app, doc, m_registry);
            if (qEnvironmentVariableIsSet("FUGUE_SHOW_TIMES"))
                qInfo("stage check, %s: %lld ms", what, qint64(timer.elapsed()));
            return errors;
        };
        forgetSwitchChecks();
        const int before = switchChecksRun();
        const Errors first = timed(document, "first call (16 compiles)");
        QVERIFY2(first.isEmpty(), qPrintable(messages(first)));
        QCOMPARE(switchChecksRun(), before + 1);
        const Errors again = timed(document, "second call (remembered)");
        QCOMPARE(messages(again), messages(first));
        QCOMPARE(switchChecksRun(), before + 1); // nothing compiled
        // The graph changed: another answer. The block changed: another answer.
        Document edited = document;
        edited.graph.nodes["ups1"].inputs.insert("megapixels", InputValue::fromJson(8));
        timed(edited, "edited graph");
        QCOMPARE(switchChecksRun(), before + 2);
        const Document other = load(workflow(appBlock(QJsonArray{switches.at(0), switches.at(1)}), nodes));
        checkApp(appOfDocument(other), other, m_registry);
        QCOMPARE(switchChecksRun(), before + 3);
        forgetSwitchChecks();
        timed(document, "after forgetting (as before the memory)");
        QCOMPARE(switchChecksRun(), before + 4);
    }

    // The measurement behind the memory: a real template with four switches is 16 compiles (the reference and 15 combinations), twice that with optional
    // pictures (flux2 klein has five), what each window listing, download or command paid before. FUGUE_SHOW_TIMES=1 prints the cold and remembered times.
    void aRealTemplateWithFourSwitchesIsCheckedOncePerContent_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QStringList>("stages");
        QTest::newRow("flux2 klein, 12 nodes, 5 optional pictures") << "flux2-klein-9b-da-edit" << QStringList{"size", "ref1", "ref2", "ref3"};
        QTest::newRow("retro game title screen, 22 nodes") << "retro-game-title-screen" << QStringList{"pixels", "key", "match", "small"};
    }
    void aRealTemplateWithFourSwitchesIsCheckedOncePerContent() {
        QFETCH(QString, name);
        QFETCH(QStringList, stages);
        QFile file(fugueSourceDir() + QStringLiteral("/templates/") + name + QStringLiteral("/workflow.fugue"));
        if (!file.open(QIODevice::ReadOnly))
            QSKIP("the templates submodule is not checked out");
        QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
        QJsonObject block = json.value("app").toObject();
        block.insert("format", 2);
        QJsonArray inputs = block.value("inputs").toArray();
        for (const QString &stage : stages)
            inputs.append(sw(qPrintable(QStringLiteral("off_") + stage), {stage}));
        block.insert("inputs", inputs);
        json.insert("app", block);
        const Document document = load(json);
        const App app = appOfDocument(document);
        const auto timed = [&](const char *what) {
            QElapsedTimer timer;
            timer.start();
            checkApp(app, document, m_registry);
            if (qEnvironmentVariableIsSet("FUGUE_SHOW_TIMES"))
                qInfo("%s, 4 switches, %s: %.2f ms", qPrintable(name), what, double(timer.nsecsElapsed()) / 1e6);
        };
        forgetSwitchChecks();
        const int before = switchChecksRun();
        timed("cold");
        timed("remembered");
        forgetSwitchChecks();
        timed("cold again");
        timed("remembered again");
        QCOMPARE(switchChecksRun(), before + 2);
    }

    // Review fixes (the stage switch's merge gate). A Switch whose condition is linked to another node cannot be judged, so either side counts as asked.
    void aSwitchWhoseConditionIsLinkedIsNotPassedUnchecked() {
        QJsonObject nodes = latentStage(true);
        nodes.insert("flag", node("fugue/not", {{"value", true}}));
        nodes.insert("pick", node("fugue/switch", {{"condition", from("flag.value")}, {"on_true", from("dec.image")}, {"on_false", from("load.image")}}));
        const Document document = load(workflow(appBlock({sw("detail", {"enc", "dec"})}), nodes));
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.contains("Switch (pick) would ask for its input \"on_true\", which the stage no longer feeds"), qPrintable(messages(errors)));
    }

    // Two switches that are each fine alone and starve a reader together: the Switch takes the stage B side when A is off, and B's side is gone when B is off.
    void switchesOffTogetherAreCheckedToo() {
        QJsonObject nodes = latentStage(true);
        nodes.insert("enc2", node("fugue/vae-encode", {{"image", from("load.image")}}));
        nodes.insert("dec2", node("fugue/vae-decode", {{"latent", from("enc2.latent")}}));
        nodes.insert("pick", node("fugue/switch", {{"condition", true}, {"on_true", from("dec.image")}, {"on_false", from("dec2.image")}}));
        const auto check = [&](const QJsonArray &inputs) {
            const Document document = load(workflow(appBlock(inputs), nodes));
            return checkApp(appOfDocument(document), document, m_registry);
        };
        const QJsonObject a = sw("a", {"enc", "dec"}, {{"targets", QJsonArray{"pick.condition"}}});
        const QJsonObject b = sw("b", {"enc2", "dec2"});
        QVERIFY2(check({a}).isEmpty(), qPrintable(messages(check({a}))));
        QVERIFY2(check({b}).isEmpty(), qPrintable(messages(check({b}))));
        const Errors both = check({a, b});
        QCOMPARE(both.size(), 1);
        QVERIFY2(both.first().message.startsWith("The input \"a\" and the input \"b\" cannot be turned off together: If/Else Switch (pick) would ask for its input \"on_false\""), qPrintable(messages(both)));
    }

    // The filled state is checked too: an optional picture the file saved as bypassed is Normal when a run fills it (bindApp), so the reference is
    // that copy, and only the emptied scenario finds the Switch asking for the side its empty picture does not feed.
    void anOptionalPictureSavedBypassedIsCheckedFilled() {
        QJsonObject nodes = latentStage(true);
        nodes.insert("other", node("fugue/load-image", {{"file", "b.png"}}, "bypass"));
        nodes.insert("pick", node("fugue/switch", {{"condition", true}, {"on_true", from("dec.image")}, {"on_false", from("other.image")}}));
        const QJsonObject picture{{"role", "image"}, {"name", "other"}, {"targets", QJsonArray{"other.file"}}, {"optional", true}, {"bypass", QJsonArray{"other"}}, {"label", "Other"}};
        const QJsonObject detail = sw("detail", {"enc", "dec"}, {{"targets", QJsonArray{"pick.condition"}}});
        const Document document = load(workflow(appBlock({picture, detail}), nodes));
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.startsWith("The input \"detail\" cannot be turned off while the optional pictures are left empty:"), qPrintable(messages(errors)));
    }

    // Optional pictures meet as they always did: a node two of them list takes the mode of the later one in the list. Only a switch is "off wins".
    void aNodeTwoOptionalPicturesListTakesTheLaterOnesMode() {
        QJsonObject nodes = pictureStage();
        nodes.insert("load2", node("fugue/load-image", {{"file", "b.png"}}));
        const auto picture = [](const char *name, const char *target) {
            return QJsonObject{{"role", "image"}, {"name", name}, {"targets", QJsonArray{target}}, {"optional", true}, {"bypass", QJsonArray{"up"}}, {"label", name}};
        };
        const Document document = load(workflow(appBlock({picture("first", "load.file"), picture("second", "load2.file")}), nodes));
        const App app = appOfDocument(document);
        QCOMPARE(modeOf(*bindApp(document, app, {{"first", "a.png"}, {"second", ""}}), "up"), NodeMode::Bypass);
        QCOMPARE(modeOf(*bindApp(document, app, {{"first", ""}, {"second", "b.png"}}), "up"), NodeMode::Normal); // not bypassed by the earlier, empty one
        QCOMPARE(modeOf(*bindApp(document, app, {{"first", ""}, {"second", ""}}), "up"), NodeMode::Bypass);
        // A switch is the exception: off wins over a picture that is filled, and over a switch that is on with the picture empty.
        const QJsonObject both = sw("scale", {"up"});
        const Document withSwitch = load(workflow(appBlock({picture("first", "load.file"), both}), nodes));
        const App app2 = appOfDocument(withSwitch);
        QCOMPARE(modeOf(*bindApp(withSwitch, app2, {{"first", "a.png"}, {"scale", false}}), "up"), NodeMode::Bypass);
        QCOMPARE(modeOf(*bindApp(withSwitch, app2, {{"first", ""}, {"scale", true}}), "up"), NodeMode::Bypass);
        QCOMPARE(modeOf(*bindApp(withSwitch, app2, {{"first", "a.png"}, {"scale", true}}), "up"), NodeMode::Normal);
    }

    // A switch off with an optional picture left empty: the Switch takes the picture's side when the stage is off, and the empty picture feeds nothing.
    void aSwitchOffWithAnOptionalPictureEmptyIsCheckedToo() {
        QJsonObject nodes = latentStage(true);
        nodes.insert("other", node("fugue/load-image", {{"file", "b.png"}}));
        nodes.insert("pick", node("fugue/switch", {{"condition", true}, {"on_true", from("dec.image")}, {"on_false", from("other.image")}}));
        const QJsonObject picture{{"role", "image"}, {"name", "other"}, {"targets", QJsonArray{"other.file"}}, {"optional", true}, {"bypass", QJsonArray{"other"}}, {"label", "Other"}};
        const QJsonObject detail = sw("detail", {"enc", "dec"}, {{"targets", QJsonArray{"pick.condition"}}});
        const Document document = load(workflow(appBlock({picture, detail}), nodes));
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.startsWith("The input \"detail\" cannot be turned off while the optional pictures are left empty: If/Else Switch (pick) would ask for its input \"on_false\""),
                 qPrintable(messages(errors)));
    }

    // A bypassed node passes the first input of its output's type, and a mask is only an image: a reader's mask input must not get the picture.
    void aStageThatTurnsAPictureIntoAMaskIsRefusedForItsReader() {
        const QJsonObject nodes{{"load", node("fugue/load-image", {{"file", "a.png"}})},
                                {"i2m", node("fugue/image-to-mask", {{"image", from("load.image")}})},
                                {"overlay", node("fugue/overlay-mask", {{"image", from("load.image")}, {"mask", from("i2m.mask")}})},
                                {"save", node("fugue/save-image", {{"image", from("overlay.image")}, {"name", "out"}})}};
        const Document document = load(workflow(appBlock({sw("outline", {"i2m"})}), nodes));
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.contains("cannot be turned off: Overlay Mask (overlay) would take its mask input \"mask\" from Load Image (load), which is a picture, not a mask"),
                 qPrintable(messages(errors)));
        // A stage that keeps a mask a mask is fine: Invert Mask passes its mask on.
        QJsonObject kept = nodes;
        kept.insert("i2m2", node("fugue/invert-mask", {{"mask", from("i2m.mask")}}));
        kept.insert("overlay", node("fugue/overlay-mask", {{"image", from("load.image")}, {"mask", from("i2m2.mask")}}));
        const Document fine = load(workflow(appBlock({sw("invert", {"i2m2"})}), kept));
        QVERIFY2(checkApp(appOfDocument(fine), fine, m_registry).isEmpty(), qPrintable(messages(checkApp(appOfDocument(fine), fine, m_registry))));
    }

    // A pack node's output of the type image declares no `role` whether it is a picture or a mask (a pack need not say): when the stage's removal
    // feeds a mask input from one, the check cannot tell, so it warns and does not refuse (a core node's picture is known, and refused above).
    void aPackOutputWithNoRoleOnlyWarnsForTheMaskGuard() {
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        const Result<NodeType> packSource = NodeType::fromJson(QJsonObject{
            {"manifest", 1}, {"id", "io.example.test/pack-source"}, {"version", "1.0.0"}, {"name", "Pack Source"}, {"runtime", QJsonObject{{"kind", "builtin"}}}, {"inputs", QJsonArray{}},
            {"outputs", QJsonArray{QJsonObject{{"name", "out"}, {"type", "image"}}}}}); // no role, as a pack may leave it
        QVERIFY2(packSource.ok(), packSource.ok() ? "" : qPrintable(packSource.error().message));
        QVERIFY(registry.add(packSource.value()).isEmpty());
        const QJsonObject nodes{{"src", node("io.example.test/pack-source", {})},
                                {"i2m", node("fugue/image-to-mask", {{"image", from("src.out")}})},
                                {"overlay", node("fugue/overlay-mask", {{"image", from("src.out")}, {"mask", from("i2m.mask")}})},
                                {"save", node("fugue/save-image", {{"image", from("overlay.image")}, {"name", "out"}})}};
        const Document document = load(workflow(appBlock({sw("outline", {"i2m"})}), nodes));
        const Errors errors = checkApp(appOfDocument(document), document, registry);
        QVERIFY2(!hasErrors(errors), qPrintable(messages(errors)));
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().severity, Error::Severity::Warning);
        QVERIFY2(errors.first().message.contains("does not say whether it is a mask"), qPrintable(messages(errors)));
    }

    // A workflow that does not compile with the switches on (here a node of a pack that is not installed) is not checked, and says so: a warning, not a pass.
    void aWorkflowThatDoesNotCompileIsSaidToBeUnchecked() {
        QJsonObject nodes = pictureStage();
        nodes.insert("ghost", node("io.example.missing/ghost", {}));
        const Document document = load(workflow(appBlock({sw("scale", {"up"})}), nodes));
        const Errors errors = checkApp(appOfDocument(document), document, m_registry);
        QVERIFY2(!hasErrors(errors), qPrintable(messages(errors)));
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().severity, Error::Severity::Warning);
        QVERIFY2(errors.first().message.startsWith("The input \"scale\" was not checked for turning off: the workflow does not compile with its switches on ("), qPrintable(messages(errors)));
        const QList<SwitchReport> reports = switchReports(appOfDocument(document), document, m_registry);
        QCOMPARE(reports.size(), 1);
        QVERIFY(reports.first().off.isEmpty());
    }

    // An old file keeps loading: a `bypass` list on a role-less input of a block that is too old is ignored, with a warning that names the format.
    void aBypassListOfAnOldBlockIsIgnoredWithAWarning() {
        const QJsonObject plain{{"name", "scale"}, {"label", "Size"}, {"targets", QJsonArray{"up.megapixels"}}, {"bypass", QJsonArray{"up"}}};
        const Document document = load(workflow(appBlock({plain}, 1), pictureStage()));
        const App app = appOfDocument(document);
        QVERIFY(!isSwitch(app.inputs.first()));
        QCOMPARE(modeOf(*bindApp(document, app, {{"scale", 2}}), "up"), NodeMode::Normal); // as before: the list means nothing here
        const Errors errors = checkApp(app, document, m_registry);
        QVERIFY2(!hasErrors(errors), qPrintable(messages(errors)));
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.contains("ignores: a switch needs format 2"), qPrintable(messages(errors)));
        QCOMPARE(toJson(app).value("format").toInt(), 1); // and it is written back as it was
        QCOMPARE(toJson(app).value("inputs").toArray().at(0).toObject().value("bypass").toArray(), QJsonArray{"up"});
        // The same input in a block of format 2 is a switch (its target a plain number, so it is refused in words).
        const Result<App> now = parseApp(appBlock({plain}, 2));
        QVERIFY(now);
        QVERIFY(isSwitch(now->inputs.first()));

        // An action: format 2 (the click roles) ignores it; 3 reads a switch.
        QJsonObject nodes = pictureStage();
        nodes.remove("load");
        nodes.remove("save");
        nodes.insert("region", node("fugue/canvas-region", {}));
        nodes.insert("up", node("fugue/resize-megapixels", {{"image", from("region.image")}, {"megapixels", 4}}));
        nodes.insert("write", node("fugue/canvas-write", {{"image", from("up.image")}, {"canvas", from("region.canvas")}}));
        const QJsonObject block{{"format", 2}, {"name", "Scale"}, {"selection", "none"}, {"inputs", QJsonArray{plain}}};
        const Document action = load(QJsonObject{{"fugue", 1}, {"action", block}, {"graph", QJsonObject{{"nodes", nodes}}}});
        const Result<std::optional<canvas::Action>> parsed = canvas::actionOf(action);
        QVERIFY2(parsed, parsed ? "" : qPrintable(parsed.error().message));
        QVERIFY(!isSwitch((*parsed)->inputs.first()));
        const Result<canvas::ActionGraph> graph = canvas::checkAction(**parsed, action, m_registry);
        QVERIFY2(graph, graph ? "" : qPrintable(graph.errors().first().message));
        QCOMPARE(graph.warnings().size(), 1);
        QVERIFY2(graph.warnings().first().message.contains("ignores: a switch needs format 3"), qPrintable(messages(graph.warnings())));
    }

    // An `off` key on a plain input of an old block was never read: the file still loads, the key is ignored, and checking says so. In a block that
    // holds switches it is refused.
    void anOffKeyOnAPlainInputOfAnOldBlockIsIgnoredWithAWarning() {
        const QJsonObject plain{{"name", "scale"}, {"label", "Size"}, {"targets", QJsonArray{"up.megapixels"}}, {"off", "unscaled"}};
        const Document document = load(workflow(appBlock({plain}, 1), pictureStage()));
        const App app = appOfDocument(document);
        QVERIFY(app.inputs.first().off.isEmpty());
        const Errors errors = checkApp(app, document, m_registry);
        QVERIFY2(!hasErrors(errors), qPrintable(messages(errors)));
        QCOMPARE(errors.size(), 1);
        QVERIFY2(errors.first().message.contains("`off` key, which only a switch takes"), qPrintable(messages(errors)));
        const Result<App> now = parseApp(appBlock({plain}, 2));
        QVERIFY(!now);
        QVERIFY2(now.error().message.contains("has `off`, which only a switch"), qPrintable(now.error().message));
    }

    // An action's own nodes (Region, Write, New, Select, Points in Region) are not a stage's to list, and a stage may not leave one without an input it had.
    void anActionSwitchMayNotTouchTheRunsOwnNodes() {
        const auto check = [&](const QJsonObject &input, const QJsonObject &nodes) {
            const Document document = load(QJsonObject{{"fugue", 1},
                                                       {"action", QJsonObject{{"format", 3}, {"name", "Scale"}, {"selection", "none"}, {"inputs", QJsonArray{input}}}},
                                                       {"graph", QJsonObject{{"nodes", nodes}}}});
            const Result<std::optional<canvas::Action>> parsed = canvas::actionOf(document);
            if (!parsed)
                qFatal("fixture: %s", qPrintable(parsed.error().message));
            const Result<canvas::ActionGraph> graph = canvas::checkAction(**parsed, document, m_registry);
            return graph ? QString() : messages(graph.errors());
        };
        QJsonObject nodes{{"region", node("fugue/canvas-region", {})},
                          {"up", node("fugue/resize-megapixels", {{"image", from("region.image")}, {"megapixels", 4}})},
                          {"write", node("fugue/canvas-write", {{"image", from("up.image")}, {"canvas", from("region.canvas")}})}};
        QVERIFY2(check(sw("scale", {"up"}), nodes).isEmpty(), qPrintable(check(sw("scale", {"up"}), nodes)));
        QVERIFY2(check(sw("scale", {"write"}), nodes).contains("bypasses write, a Canvas Write, which puts the result on the canvas: the run itself needs it"), qPrintable(check(sw("scale", {"write"}), nodes)));
        QVERIFY2(check(sw("scale", {"up", "region"}), nodes).contains("bypasses region, a Canvas Region"), qPrintable(check(sw("scale", {"up", "region"}), nodes)));
        // A stage that feeds the Write's optional picture and is empty when it is off: the Write would write nothing, and is not skipped.
        nodes.insert("enc", node("fugue/vae-encode", {{"image", from("region.image")}}));
        nodes.insert("dec", node("fugue/vae-decode", {{"latent", from("enc.latent")}}));
        nodes.insert("write", node("fugue/canvas-write", {{"image", from("dec.image")}, {"canvas", from("region.canvas")}}));
        const QString lost = check(sw("detail", {"enc", "dec"}), nodes);
        QVERIFY2(lost.contains("cannot be turned off: Canvas Write (write) would lose its input \"image\", which VAE Decode (dec) fed, and the run itself needs it"), qPrintable(lost));
    }

    // The real template: Retro Game Title Screen's pixel pass is a picture-to-picture stage. Switches are added to its block here (the
    // shipped template is not changed).
    void theRealTemplateTakesAStageOutAndRefusesAnother() {
        QFile file(fugueSourceDir() + QStringLiteral("/templates/retro-game-title-screen/workflow.fugue"));
        if (!file.open(QIODevice::ReadOnly))
            QSKIP("the templates submodule is not checked out");
        QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
        QJsonObject block = json.value("app").toObject();
        block.insert("format", 2);
        QJsonArray inputs = block.value("inputs").toArray();
        inputs.append(sw("pixelate", {"pixels"}, {{"label", "Pixelate"}, {"section", "Pixelate"}, {"off", "the picture goes on as drawn"}}));
        block.insert("inputs", inputs);
        json.insert("app", block);
        const Document document = load(json);
        const App app = appOfDocument(document);
        QVERIFY2(checkApp(app, document, m_registry).isEmpty(), qPrintable(messages(checkApp(app, document, m_registry))));
        const Result<Document> off = bindApp(document, app, {{"pixelate", false}});
        QVERIFY(off);
        const Compilation compiledOff = compile(*off, m_registry, allowUnset());
        QVERIFY(compiledOff.ok());
        QVERIFY(!compiledOff->nodes.contains("pixels"));
        QCOMPARE(compiledOff->nodes.value("save").inputs.value("image").from().node, QStringLiteral("start")); // the picture the pixel pass would have taken
        QCOMPARE(modeOf(document, "pixels"), NodeMode::Normal);

        // Refused: the scene's decode is the destination of the paste, and with it bypassed there is no picture to paste onto.
        QJsonArray bad = inputs;
        bad.append(sw("redraw_scene", {"scene"}, {{"label", "Scene"}}));
        block.insert("inputs", bad);
        json.insert("app", block);
        const Document refused = load(json);
        const Errors errors = checkApp(appOfDocument(refused), refused, m_registry);
        QVERIFY(!errors.isEmpty());
        QVERIFY2(messages(errors).contains("The input \"redraw_scene\" cannot be turned off: Composite Masked (place) would get nothing on its input \"destination\""), qPrintable(messages(errors)));
    }
};

QTEST_GUILESS_MAIN(TestStageSwitch)
#include "test_stage_switch.moc"
