// Editing input values (spec 6.2, 3.2, 2.5) through the canvas model's widget editor
// (canvas/widget_edit.h): what each widget is told about its input, typed text turned into
// values and checked by the engine's rules, one undo step per commit, typing sessions,
// seeds, and the model picker's list. The window tests drive the same calls with keys.

#include <QJsonArray>
#include <QJsonObject>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QtTest>
#include <functional>
#include <memory>
#include <QUndoStack>

#include "canvas/canvas_model.h"
#include "canvas/group_edit.h"
#include "canvas/widget_edit.h"
#include "engine/characters.h"
#include "engine/document.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/host_models.h"
#include "engine/model_catalog.h"
#include "engine/model_library.h"
#include "engine/model_use.h"
#include "engine/paths.h"
#include "engine/prompt_styles.h"
#include "engine/registry.h"
#include "engine/run_targets.h"
#include "nodes/builtin.h"
#include "widget_fixture.h"
#include "workflow/model_downloads.h"
#include "../engine/fake_http.h"
#include "../engine/omarchy_fixture.h"

using namespace fugue;

namespace {

Document document(const char *json) {
    const Result<Document> loaded = Document::load(QByteArray(json));
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

// One node of every widget, a Text linked into a Text Concat, and a placeholder.
const char *fixture = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "all": {"type": "io.example.widgets/all", "version": "1.0.0", "inputs": {"count": 7}},
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "join": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "prompt.text"}}},
    "gone": {"type": "io.example.gone/thing", "version": "1.0.0", "inputs": {"level": 3}}
  }},
  "layout": {"nodes": {"all": {"pos": [0, 0]}, "prompt": {"pos": [400, 0], "title": "Prompt"},
                       "join": {"pos": [700, 0]}, "gone": {"pos": [0, 600]}}}
})";

bool writeModel(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

// A data folder of its own with the person's styles in it: "mine-a" has a negative and a keep of its own, "mine-b" others.
struct OwnStyles {
    QTemporaryDir home;
    QByteArray was = qgetenv("XDG_DATA_HOME");
    OwnStyles() {
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        if (!writeModel(dataDir() + "/styles/mine.json", R"({"prompt_styles": 1, "styles": [
              {"id": "mine-a", "label": "Mine A", "description": "A text.", "keep": "A keep.", "negative": "a-neg"},
              {"id": "mine-b", "label": "Mine B", "description": "B text.", "keep": "B keep.", "negative": "b-neg"}]})"))
            qFatal("no style file");
    }
    ~OwnStyles() { was.isNull() ? qunsetenv("XDG_DATA_HOME") : qputenv("XDG_DATA_HOME", was); }
};

// A group over a Style node that exposes its style, Description (as "look") and Negative, and one that exposes the style alone.
const char *groupedStyles = R"({"fugue": 1,
  "groups": {
    "local/styled": {"version": "1.0.0", "name": "Styled",
      "inputs": [{"name": "style", "targets": ["s.style"]}, {"name": "look", "targets": ["s.description"]},
                 {"name": "negative", "targets": ["s.negative"]}],
      "outputs": [{"name": "text", "from": "s.text"}],
      "nodes": {"s": {"type": "fugue/style", "version": "1.0.0",
                      "inputs": {"style": "mine-a", "description": "A text.", "negative": "a-neg"}}}},
    "local/bare": {"version": "1.0.0", "name": "Bare",
      "inputs": [{"name": "style", "targets": ["s.style"]}],
      "outputs": [{"name": "text", "from": "s.text"}],
      "nodes": {"s": {"type": "fugue/style", "version": "1.0.0", "inputs": {}}}}},
  "graph": {"nodes": {"g": {"type": "local/styled", "version": "1.0.0"}, "h": {"type": "local/bare", "version": "1.0.0"}}}})";

struct Fixture {
    Registry registry;
    CanvasModel canvas{&registry};
    WidgetEdit &edits;
    Fixture() : edits(*canvas.widgets()) {
        nodes::addBuiltinNodeTypes(registry);
        widget_test::addWidgetType(registry);
        canvas.setDocument(document(fixture));
    }
    QJsonValue stored(const QString &node, const QString &input) const {
        return canvas.document().graph.nodes.value(node).inputs.value(input).toJson();
    }
    int steps() const { return canvas.undoStack()->count(); }
};

} // namespace

class TestWidgetEdit : public QObject {
    Q_OBJECT

private slots:
    // The Style node: a pick writes the style's text into the boxes as one step, the text follows `use` only while it is the
    // style's own, and a linked box is left alone.
    void aPickedStyleFillsTheBoxesInOneStepAndFollowsUseUntilEdited() {
        const QTemporaryDir home;
        const QByteArray was = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", home.path().toUtf8()); // a data folder of its own for the person's styles
        const auto restore = qScopeGuard([&] { was.isNull() ? qunsetenv("XDG_DATA_HOME") : qputenv("XDG_DATA_HOME", was); });
        QVERIFY(writeModel(dataDir() + "/styles/broken.json", "{ nope"));
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {
            "s": {"type": "fugue/style", "version": "1.0.0", "inputs": {"negative": "blurry"}},
            "words": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "linked"}},
            "wired": {"type": "fugue/style", "version": "1.0.0", "inputs": {"description": {"from": "words.text"}}}}}})"));
        const PromptStyles library = PromptStyles::load();
        const PromptStyle tintype = *library.find("tintype");

        QVERIFY(f.edits.pickStyle("s", "style", "tintype"));
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.stored("s", "style"), QJsonValue("tintype"));
        QCOMPARE(f.stored("s", "description"), QJsonValue(tintype.description));
        QCOMPARE(f.stored("s", "keep"), QJsonValue(tintype.keep));
        QCOMPARE(f.stored("s", "negative"), QJsonValue("blurry")); // typed words stay
        f.canvas.undo();
        QCOMPARE(f.stored("s", "negative"), QJsonValue("blurry"));
        QVERIFY(!f.edits.value("s", "style").isValid());
        f.canvas.redo();

        // Switching use swaps the style's own text, in the same step as the switch.
        QCOMPARE(f.edits.setValue("s", "use", kUseEdit), QString());
        QCOMPARE(f.steps(), 2);
        QCOMPARE(f.stored("s", "description"), QJsonValue(tintype.edit));
        // Text the person changed stays, and picking the style again puts its own back.
        QCOMPARE(f.edits.setText("s", "description", "My own."), QString());
        QCOMPARE(f.edits.setValue("s", "use", kUseNewPicture), QString());
        QCOMPARE(f.stored("s", "description"), QJsonValue("My own."));
        QVERIFY(f.edits.pickStyle("s", "style", "tintype"));
        QCOMPARE(f.stored("s", "description"), QJsonValue(tintype.description));
        const int steps = f.steps();
        QVERIFY(f.edits.pickStyle("s", "style", "tintype")); // nothing to change: no step
        QCOMPARE(f.steps(), steps);

        QVERIFY(f.edits.pickStyle("wired", "style", "tintype"));
        QCOMPARE(f.stored("wired", "description").toObject().value("from").toString(), QString("words.text"));
        QCOMPARE(f.stored("wired", "keep"), QJsonValue(tintype.keep));

        // The picker: a broken file said first, then headings over styles that search by tag and description.
        const QVariantList rows = f.edits.styles("s", "style");
        QVERIFY(rows.at(0).toMap().value("note").toString().contains("broken.json"));
        QCOMPARE(rows.at(2).toMap().value("heading").toBool(), true);
        const QVariantMap row = rows.at(3).toMap(); // after "No style" and the heading
        QVERIFY(row.value("keywords").toString().contains("vintage"));
        QCOMPARE(f.edits.styleName("tintype"), tintype.label);
        QVERIFY(f.edits.styleName("nobodys").contains("not on this computer"));
        QVERIFY(!f.edits.pickStyle("s", "style", "nobodys"));
    }

    // Load Character's name (widget `character`): the menu lists the folders of documents/characters that hold a splat, read as it
    // opens; a held name that is not among them heads the list, and with none kept one disabled row says so. A pick is a plain value.
    void aCharacterIsPickedFromTheFolderReadWhenTheMenuOpens() {
        const QTemporaryDir home;
        const QByteArray was = qgetenv("HOME");
        qputenv("HOME", home.path().toUtf8());
        const auto restore = qScopeGuard([&was] { qputenv("HOME", was); });
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {
            "c": {"type": "fugue/load-character", "version": "1.0.0", "inputs": {"name": "Gone"}},
            "d": {"type": "fugue/load-character", "version": "1.0.0"}}}})"));
        QVariantList rows = f.edits.characters("d", "name");
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.at(0).toMap().value("enabled").toBool(), false);

        for (const char *name : {"bob", "Ada"})
            QVERIFY(writeModel(characterFolder(name) + "/" + kCharacterSplat, "ply"));
        QDir().mkpath(characterFolder("no splat"));
        rows = f.edits.characters("c", "name");
        QCOMPARE(rows.size(), 3); // the held name, then Ada and bob: sorted without regard to case, the folder with no splat left out
        QVERIFY(rows.at(0).toMap().value("text").toString().contains("not saved"));
        QCOMPARE(rows.at(0).toMap().value("checked").toBool(), true);
        QCOMPARE(rows.at(1).toMap().value("value").toString(), QString("Ada"));
        QCOMPARE(rows.at(2).toMap().value("value").toString(), QString("bob"));

        QCOMPARE(f.edits.setValue("c", "name", "Ada"), QString());
        QCOMPARE(f.stored("c", "name"), QJsonValue("Ada"));
        QCOMPARE(f.edits.characters("c", "name").at(0).toMap().value("checked").toBool(), true);
        QCOMPARE(f.edits.characters("c", "name").size(), 2);
        QVERIFY(f.edits.characters("all", "count").isEmpty()); // an input of another widget has none
    }

    // Negative and Keep take a picked style's text only while empty or still holding the style's before: typed words stay.
    void aPickNeverWipesATypedNegativeOrKeep() {
        const OwnStyles own;
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {"s": {"type": "fugue/style", "version": "1.0.0"}}}})"));
        QVERIFY(f.edits.pickStyle("s", "style", "mine-a"));
        QCOMPARE(f.stored("s", "negative"), QJsonValue("a-neg"));
        QVERIFY(f.edits.pickStyle("s", "style", "mine-b")); // still the style's own: replaced
        QCOMPARE(f.stored("s", "negative"), QJsonValue("b-neg"));
        QCOMPARE(f.stored("s", "keep"), QJsonValue("B keep."));
        QCOMPARE(f.edits.setText("s", "negative", "hands"), QString());
        QCOMPARE(f.edits.setText("s", "keep", "The sky."), QString());
        QVERIFY(f.edits.pickStyle("s", "style", "mine-a"));
        QCOMPARE(f.stored("s", "description"), QJsonValue("A text."));
        QCOMPARE(f.stored("s", "negative"), QJsonValue("hands"));
        QCOMPARE(f.stored("s", "keep"), QJsonValue("The sky."));
    }

    // The card menu's "No style" clears the id alone.
    void noStyleClearsTheStyleAndKeepsTheBoxes() {
        const OwnStyles own;
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {"s": {"type": "fugue/style", "version": "1.0.0"}}}})"));
        QVERIFY(f.edits.pickStyle("s", "style", "mine-a"));
        const QVariantMap none = f.edits.styles("s", "style").at(0).toMap();
        QCOMPARE(none.value("text").toString(), QString("No style"));
        QCOMPARE(none.value("value").toString(), QString());
        const int steps = f.steps();
        QVERIFY(f.edits.pickStyle("s", "style", ""));
        QCOMPARE(f.steps(), steps + 1);
        QVERIFY(!f.edits.value("s", "style").isValid());
        QCOMPARE(f.stored("s", "description"), QJsonValue("A text."));
        QCOMPARE(f.stored("s", "negative"), QJsonValue("a-neg"));
    }

    // On a group's card the pick writes the exposed inputs that lead to the style node's boxes; without Description it is refused.
    void aPickOnAGroupWritesItsExposedBoxesOrSaysWhyNot() {
        const OwnStyles own;
        Fixture f;
        f.canvas.setDocument(document(groupedStyles));
        QSignalSpy said(&f.edits, &WidgetEdit::notice);
        // The boxes hold mine-a's text inside the group: it counts as the style's own, and an empty text has to be said.
        QVERIFY(f.edits.pickStyle("g", "style", "tintype"));
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.stored("g", "style"), QJsonValue("tintype"));
        QCOMPARE(f.stored("g", "look"), QJsonValue(PromptStyles::load().find("tintype")->description));
        QCOMPARE(f.stored("g", "negative"), QJsonValue(""));
        QVERIFY(f.edits.pickStyle("g", "style", "mine-b"));
        QCOMPARE(f.stored("g", "look"), QJsonValue("B text."));
        QCOMPARE(f.stored("g", "negative"), QJsonValue("b-neg"));
        QCOMPARE(said.size(), 0);

        const int steps = f.steps();
        QVERIFY(!f.edits.pickStyle("h", "style", "mine-b"));
        QCOMPARE(f.steps(), steps);
        QCOMPARE(said.size(), 1);
        QVERIFY2(said.at(0).at(0).toString().contains("Description"), qPrintable(said.at(0).at(0).toString()));

        // Inside the group, a Description its card gives would not take the text either: refused too.
        f.canvas.setDocument(document(R"({"fugue": 1,
          "groups": {"local/half": {"version": "1.0.0", "name": "Half", "inputs": [{"name": "look", "targets": ["s.description"]}],
            "outputs": [{"name": "text", "from": "s.text"}],
            "nodes": {"s": {"type": "fugue/style", "version": "1.0.0", "inputs": {}}}}},
          "graph": {"nodes": {"i": {"type": "local/half", "version": "1.0.0", "inputs": {"look": "Set outside."}}}}})"));
        QVERIFY(f.canvas.groups()->enterGroup("i"));
        QVERIFY(!f.edits.pickStyle("s", "style", "mine-b"));
        QCOMPARE(said.size(), 2);
        QVERIFY2(said.at(1).at(0).toString().contains("card of this group"), qPrintable(said.at(1).at(0).toString()));
    }

    // The library is read when the picker opens, not each time a card names its style.
    void aStylesNameIsReadAgainOnlyWhenThePickerOpens() {
        const OwnStyles own;
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {"s": {"type": "fugue/style", "version": "1.0.0"}}}})"));
        QVERIFY(f.edits.styleName("late").contains("not on this computer"));
        QVERIFY(writeModel(dataDir() + "/styles/late.json",
                           R"({"prompt_styles": 1, "styles": [{"id": "late", "label": "Late one", "description": "L."}]})"));
        QVERIFY(f.edits.styleName("late").contains("not on this computer"));
        f.edits.styles("s", "style");
        QCOMPARE(f.edits.styleName("late"), QString("Late one"));
    }

    void eachInputNamesItsWidgetAndConstraints() {
        Fixture f;
        const QVariantMap count = f.edits.spec("all", "count");
        QCOMPARE(count.value("widget").toString(), QString("spin"));
        QCOMPARE(count.value("min").toDouble(), 0.0);
        QCOMPARE(count.value("max").toDouble(), 100.0);
        QCOMPARE(count.value("integer").toBool(), true);
        QCOMPARE(count.value("default").toDouble(), 4.0);
        const QHash<QString, QString> widgets{{"amount", "slider"}, {"name", "line"},     {"notes", "multiline"},
                                              {"flag", "toggle"},   {"mode", "choice"},   {"file", "file"},
                                              {"folder", "folder"}, {"tint", "color"},    {"seed", "seed"},
                                              {"model", "model"}};
        for (auto it = widgets.begin(); it != widgets.end(); ++it)
            QCOMPARE(f.edits.spec("all", it.key()).value("widget").toString(), it.value());
        QCOMPARE(f.edits.spec("all", "mode").value("choices").toStringList(), (QStringList{"a", "b", "c"}));
        // Wire-only inputs and a placeholder's inputs have no widget.
        QVERIFY(f.edits.spec("all", "image").isEmpty());
        QVERIFY(f.edits.spec("gone", "level").isEmpty());
        QVERIFY(f.edits.spec("nobody", "count").isEmpty());
    }

    void typedNumbersAreCheckedByTheEngineAndOneStepEach() {
        Fixture f;
        QCOMPARE(f.edits.setText("all", "count", "12"), QString());
        QCOMPARE(f.stored("all", "count"), QJsonValue(12));
        QCOMPARE(f.steps(), 1);
        // Out of range, not whole, not a number: nothing is written and the reason is given.
        QVERIFY(f.edits.setText("all", "count", "101").contains("maximum"));
        QVERIFY(!f.edits.setText("all", "count", "2.5").isEmpty());
        QVERIFY(!f.edits.setText("all", "count", "lots").isEmpty());
        QCOMPARE(f.stored("all", "count"), QJsonValue(12));
        QCOMPARE(f.steps(), 1);
        // Typed numbers follow one rule (typed_number.h): a point always; a comma only where the language writes the
        // decimal point as one; never a thousands separator. Spaces around do not matter.
        const QLocale before;
        const auto restore = qScopeGuard([&] { QLocale::setDefault(before); });
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        QVERIFY(f.edits.setText("all", "amount", " 0,25 ").contains("separator")); // never 25, never 0.25 in English
        QCOMPARE(f.edits.setText("all", "amount", " 0.25 "), QString());
        QCOMPARE(f.stored("all", "amount"), QJsonValue(0.25));
        for (const char *grouped : {"1,000", "12,500", "1.000,5", "1,000.5"}) {
            const QString why = f.edits.setText("all", "count", grouped);
            QVERIFY2(why.contains("separator"), qPrintable(QString::fromLatin1(grouped) + ": " + why));
        }
        QCOMPARE(f.stored("all", "count"), QJsonValue(12));
        QLocale::setDefault(QLocale(QLocale::Danish, QLocale::Denmark));
        QCOMPARE(f.edits.check("all", "amount", "0,5"), QString());
        QVERIFY(f.edits.setText("all", "count", "1.000,5").contains("separator"));
        // The same value again is no step.
        QCOMPARE(f.edits.setText("all", "amount", "0,25"), QString());
        QCOMPARE(f.steps(), 2);
        f.canvas.undo();
        QCOMPARE(f.stored("all", "amount"), QJsonValue(QJsonValue::Undefined));
    }

    void emptyTextUnsetsWhatCanBeUnset() {
        Fixture f;
        QCOMPARE(f.edits.setText("all", "width", "512"), QString());
        QCOMPARE(f.edits.setText("all", "width", ""), QString());
        QCOMPARE(f.stored("all", "width"), QJsonValue(QJsonValue::Undefined));
        // A number with a default goes back to it.
        QCOMPARE(f.edits.setText("all", "count", ""), QString());
        QVERIFY(!f.canvas.document().graph.nodes.value("all").inputs.contains("count"));
        // Text is text, empty included; an optional path with no default is unset.
        QCOMPARE(f.edits.setText("all", "name", ""), QString());
        QCOMPARE(f.stored("all", "name"), QJsonValue(""));
        QCOMPARE(f.edits.setText("all", "file", "/tmp/a.png"), QString());
        QCOMPARE(f.edits.setText("all", "file", ""), QString());
        QCOMPARE(f.stored("all", "file"), QJsonValue(QJsonValue::Undefined));
    }

    void valuesOfEachKind() {
        Fixture f;
        QCOMPARE(f.edits.setValue("all", "flag", true), QString());
        QCOMPARE(f.stored("all", "flag"), QJsonValue(true));
        QVERIFY(!f.edits.setValue("all", "flag", QStringLiteral("yes")).isEmpty());
        QCOMPARE(f.edits.setValue("all", "mode", QStringLiteral("c")), QString());
        QCOMPARE(f.stored("all", "mode"), QJsonValue("c"));
        QVERIFY(f.edits.setValue("all", "mode", QStringLiteral("d")).contains("not a valid"));
        QCOMPARE(f.edits.setText("all", "tint", "#00ff0080"), QString());
        QVERIFY(!f.edits.setText("all", "tint", "green").isEmpty());
        QCOMPARE(f.stored("all", "tint"), QJsonValue("#00ff0080"));
        QCOMPARE(f.edits.setColor("all", "tint", QColor(255, 0, 0)), QString());
        QCOMPARE(f.stored("all", "tint"), QJsonValue("#ff0000"));
        QCOMPARE(f.edits.setColor("all", "tint", QColor(255, 0, 0, 128)), QString());
        QCOMPARE(f.stored("all", "tint"), QJsonValue("#ff000080"));
        QCOMPARE(f.edits.setPath("all", "file", QUrl::fromLocalFile("/tmp/fox.png")), QString());
        QCOMPARE(f.stored("all", "file"), QJsonValue("/tmp/fox.png"));
        QCOMPARE(f.edits.setPath("all", "folder", QStringLiteral("/tmp/out")), QString());
        QCOMPARE(f.stored("all", "folder"), QJsonValue("/tmp/out"));
        QCOMPARE(f.steps(), 7);
        // A placeholder's input and a missing node are never written.
        QVERIFY(!f.edits.setText("gone", "level", "4").isEmpty());
        QVERIFY(!f.edits.setText("nobody", "count", "4").isEmpty());
        QCOMPARE(f.steps(), 7);
    }

    void aTypingSessionIsOneStep() {
        Fixture f;
        f.edits.begin("prompt", "text");
        QCOMPARE(f.edits.preview("a red"), QString());
        // Each valid value is in the document as it is typed.
        QCOMPARE(f.stored("prompt", "text"), QJsonValue("a red"));
        QCOMPARE(f.edits.preview("a red cat"), QString());
        f.edits.finish();
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.stored("prompt", "text"), QJsonValue("a red cat"));
        f.canvas.undo();
        QCOMPARE(f.stored("prompt", "text"), QJsonValue("a red fox"));

        // An invalid value is not written; the last valid one stays.
        f.edits.begin("all", "count");
        QCOMPARE(f.edits.preview("9"), QString());
        QVERIFY(!f.edits.preview("9x").isEmpty());
        QCOMPARE(f.stored("all", "count"), QJsonValue(9));
        f.edits.finish();
        QCOMPARE(f.canvas.undoStack()->index(), 1);

        // Cancel puts the value back and leaves no step.
        f.edits.begin("all", "count");
        QCOMPARE(f.edits.preview("50"), QString());
        f.edits.cancel();
        QCOMPARE(f.stored("all", "count"), QJsonValue(9));
        QCOMPARE(f.canvas.undoStack()->index(), 1);
        QVERIFY(!f.edits.editing());
    }

    void aSessionEndsWhenTheDocumentIsReplaced() {
        Fixture f;
        QSignalSpy dropped(&f.edits, &WidgetEdit::sessionEnded);
        f.edits.begin("prompt", "text");
        QCOMPARE(f.edits.preview("snow"), QString());
        f.canvas.setDocument(document(fixture)); // another tab, or a file opened
        QCOMPARE(dropped.count(), 1);
        QVERIFY(!f.edits.editing());
        // A late preview or finish writes nothing.
        QVERIFY(!f.edits.preview("rain").isEmpty());
        f.edits.finish();
        QCOMPARE(f.stored("prompt", "text"), QJsonValue("a red fox"));
        QCOMPARE(f.steps(), 0);
    }

    void anotherEditEndsTheSessionAsItsOwnStep() {
        Fixture f;
        QSignalSpy ended(&f.edits, &WidgetEdit::sessionEnded);
        f.edits.begin("prompt", "text");
        QCOMPARE(f.edits.preview("snow"), QString());
        // A toggle, a command, a seed advance: not merged into the typing.
        QCOMPARE(f.edits.setValue("all", "flag", true), QString());
        QCOMPARE(ended.count(), 1);
        QVERIFY(!f.edits.editing());
        QCOMPARE(f.steps(), 2);
        f.canvas.undo();
        QCOMPARE(f.stored("all", "flag"), QJsonValue(QJsonValue::Undefined));
        QCOMPARE(f.stored("prompt", "text"), QJsonValue("snow"));
        // The field's late finish does nothing.
        f.edits.finish();
        QCOMPARE(f.steps(), 2);

        f.edits.begin("all", "count");
        QCOMPARE(f.edits.preview("9"), QString());
        f.canvas.select({"all"});
        f.canvas.toggleCollapsed();
        QCOMPARE(f.canvas.undoStack()->index(), 3);
        f.canvas.undo();
        QCOMPARE(f.stored("all", "count"), QJsonValue(9));
    }

    void aSessionOnANodeThatGoesAwayWritesNothing() {
        Fixture f;
        f.edits.begin("prompt", "text");
        QCOMPARE(f.edits.preview("snow"), QString());
        f.canvas.undo(); // finishes the session's step and undoes it
        f.canvas.select({"prompt"});
        f.canvas.deleteSelection();
        QVERIFY(!f.edits.preview("rain").isEmpty());
        f.edits.finish();
        QVERIFY(!f.canvas.document().graph.nodes.contains("prompt"));
    }

    void stepsAreHeldInRangeAndRounded() {
        Fixture f;
        QCOMPARE(f.edits.stepped("all", "count", 7, 1), 8.0);
        QCOMPARE(f.edits.stepped("all", "count", 99, 5), 100.0);
        QCOMPARE(f.edits.stepped("all", "count", 1, -5), 0.0);
        QCOMPARE(f.edits.stepped("all", "amount", 0.1, 4), 0.3); // not 0.30000000000000004
        QCOMPARE(f.edits.stepped("all", "width", 512, 1), 576.0);
        QCOMPARE(f.edits.valueAt("all", "amount", 0.62), 0.6);
        QCOMPARE(f.edits.valueAt("all", "amount", 1.4), 1.0);
        QCOMPARE(f.edits.fraction("all", "amount", 0.25), 0.25);
        QCOMPARE(WidgetEdit::numberText(12), QString("12"));
        QCOMPARE(WidgetEdit::numberText(0.25), QString("0.25"));
    }

    // Spec Appendix A (#19): a node added on the canvas starts its seeds on randomize, as
    // ComfyUI's do; the manifest's default (and so the CLI) stays a fixed number.
    void aNodeAddedOnTheCanvasStartsItsSeedOnRandomize() {
        Fixture f;
        const QString id = f.canvas.addNode("io.example.widgets/all", 0, 400);
        QCOMPARE(f.edits.seedMode(id, "seed"), QString("random"));
        QCOMPARE(f.stored(id, "seed"), QJsonValue(QJsonObject{{"auto", "random"}}));
    }

    // Leaving randomize keeps the seed of the result the node shows, so the image the user
    // liked can be made again; with no result one is drawn.
    void leavingRandomizeKeepsTheSeedOfTheLastResult() {
        Fixture f;
        f.edits.setSeedMode("all", "seed", "random");
        f.canvas.setRunState("all", {{"state", "cached"}, {"values", QVariantMap{{"seed", "1234"}}}});
        f.edits.setSeedMode("all", "seed", "fixed");
        QCOMPARE(f.stored("all", "seed"), QJsonValue(1234));
    }

    // A node with a Count made Count items from its seed (2.7): the next run starts after them, wrapping at the seed's maximum.
    void incrementStepsBySeedsCount() {
        Fixture f;
        f.canvas.setDocument(document(R"({
          "fugue": 1,
          "graph": {"nodes": {"smp": {"type": "fugue/sampler", "version": "1.6.0", "inputs": {"seed": 10, "count": 4}}}},
          "layout": {"nodes": {"smp": {"pos": [0, 0], "increment": ["seed"]}}}
        })"));
        f.edits.advanceSeeds();
        QCOMPARE(f.stored("smp", "seed"), QJsonValue(14));
        QCOMPARE(f.edits.setText("smp", "count", "1"), QString());
        f.edits.advanceSeeds();
        QCOMPARE(f.stored("smp", "seed"), QJsonValue(15));
        QCOMPARE(f.edits.setText("smp", "count", "3"), QString());
        QCOMPARE(f.edits.setText("smp", "seed", "9007199254740990"), QString());
        f.edits.advanceSeeds();
        QCOMPARE(f.stored("smp", "seed"), QJsonValue(1)); // the run made ...990, ...991 and 0: the next starts at 1
    }

    // A Seed node shared by Samplers has no Count of its own: it steps by the largest Count it feeds, so no picture comes again.
    void aSharedSeedStepsByTheLargestCountItFeeds() {
        Fixture f;
        f.canvas.setDocument(document(R"({
          "fugue": 1,
          "graph": {"nodes": {"s": {"type": "fugue/seed", "version": "1.0.0", "inputs": {"seed": 10}},
                              "a": {"type": "fugue/sampler", "version": "1.6.0", "inputs": {"seed": {"from": "s.seed"}, "count": 4}},
                              "b": {"type": "fugue/sampler", "version": "1.6.0", "inputs": {"seed": {"from": "s.seed"}, "count": 2}}}},
          "layout": {"nodes": {"s": {"pos": [0, 0], "increment": ["seed"]}, "a": {"pos": [300, 0]}, "b": {"pos": [300, 400]}}}
        })"));
        f.edits.advanceSeeds();
        QCOMPARE(f.stored("s", "seed"), QJsonValue(14));
    }

    void seedsAreFixedRandomOrIncrement() {
        Fixture f;
        QCOMPARE(f.edits.seedMode("all", "seed"), QString("fixed"));
        f.edits.setSeedMode("all", "seed", "random");
        QCOMPARE(f.stored("all", "seed"), QJsonValue(QJsonObject{{"auto", "random"}}));
        QCOMPARE(f.edits.seedMode("all", "seed"), QString("random"));
        // Back to a number: one is drawn, within the input's range.
        f.edits.setSeedMode("all", "seed", "increment");
        QVERIFY(f.stored("all", "seed").isDouble());
        QCOMPARE(f.edits.seedMode("all", "seed"), QString("increment"));
        const QJsonObject entry = f.canvas.document().layout.value("nodes").toObject().value("all").toObject();
        QCOMPARE(entry.value("increment").toArray(), QJsonArray{"seed"});
        QCOMPARE(f.steps(), 2);

        QCOMPARE(f.edits.setText("all", "seed", "41"), QString());
        f.edits.advanceSeeds();
        QCOMPARE(f.stored("all", "seed"), QJsonValue(42));
        QCOMPARE(f.steps(), 4);
        // Past the maximum it starts again at the minimum.
        QCOMPARE(f.edits.setText("all", "seed", "9007199254740991"), QString());
        f.edits.advanceSeeds();
        QCOMPARE(f.stored("all", "seed"), QJsonValue(0));

        // Fixed keeps the number and drops the increment.
        f.edits.setSeedMode("all", "seed", "fixed");
        QCOMPARE(f.stored("all", "seed"), QJsonValue(0));
        QVERIFY(!f.canvas.document().layout.value("nodes").toObject().value("all").toObject().contains("increment"));
        // The file keeps the choice.
        f.edits.setSeedMode("all", "seed", "increment");
        const Result<Document> reloaded = Document::load(f.canvas.document().save());
        QVERIFY(reloaded.ok());
        f.canvas.setDocument(reloaded.value());
        QCOMPARE(f.edits.seedMode("all", "seed"), QString("increment"));
        // Only a seed input has modes.
        f.edits.setSeedMode("all", "count", "random");
        QCOMPARE(f.stored("all", "count"), QJsonValue(7));
    }

    // The − and + of a Fixed seed (docs/ui-ergonomics.md 2026-12-01): 1 at a time, one undo step a press, held at the ends of the range
    // with no wrap, and whole numbers up to 2^53 - 1 where a float would round.
    void aFixedSeedStepsByOneAndStopsAtItsEnds() {
        Fixture f;
        const auto steps = [&] { return f.edits.seedSteps("all", "seed"); };
        const auto onTheFace = [&] { // the row's port carries the same answer, for the widget
            for (const QVariant &p : f.canvas.nodes()->data(f.canvas.nodes()->index(0, 0), NodeList::Inputs).toList())
                if (p.toMap().value("name") == "seed")
                    return p.toMap().value("seedSteps").toMap();
            return QVariantMap();
        };
        // Unset, it shows its default, 0: nothing below it.
        QVERIFY(steps().value("shown").toBool());
        QVERIFY(!steps().value("down").toBool());
        QVERIFY(steps().value("up").toBool());
        QVERIFY(!f.edits.stepSeed("all", "seed", -1));
        QCOMPARE(f.steps(), 0);
        QVERIFY(f.edits.stepSeed("all", "seed", 1));
        QCOMPARE(f.stored("all", "seed"), QJsonValue(1));
        QCOMPARE(f.steps(), 1);
        QVERIFY(steps().value("down").toBool());
        QCOMPARE(onTheFace(), steps());
        QVERIFY(f.edits.stepSeed("all", "seed", -1));
        QCOMPARE(f.stored("all", "seed"), QJsonValue(0));
        QCOMPARE(f.steps(), 2);
        f.canvas.undoStack()->undo(); // one press, one step
        QCOMPARE(f.stored("all", "seed"), QJsonValue(1));
        f.canvas.undoStack()->undo();
        QCOMPARE(f.canvas.undoStack()->index(), 0); // both presses undone, nothing else was on the stack

        // Past 2^31, 2^32 and 2^53 - 2: each step is exactly 1, and the stored number is exact.
        for (const char *start : {"2147483647", "4294967295", "9007199254740989"}) {
            QCOMPARE(f.edits.setText("all", "seed", start), QString());
            const qint64 before = QString(start).toLongLong();
            QVERIFY(f.edits.stepSeed("all", "seed", 1));
            QCOMPARE(qint64(f.stored("all", "seed").toDouble()), before + 1);
            QVERIFY(f.edits.stepSeed("all", "seed", -1));
            QCOMPARE(qint64(f.stored("all", "seed").toDouble()), before);
        }
        // The top: the last step lands on 2^53 - 1 and the next does nothing (no wrap, no step on the undo stack).
        QCOMPARE(f.edits.setText("all", "seed", "9007199254740990"), QString());
        QVERIFY(f.edits.stepSeed("all", "seed", 1));
        QCOMPARE(f.stored("all", "seed"), QJsonValue(qint64(9007199254740991)));
        QVERIFY(!steps().value("up").toBool());
        QVERIFY(steps().value("down").toBool());
        const int count = f.steps();
        QVERIFY(!f.edits.stepSeed("all", "seed", 1));
        QCOMPARE(f.stored("all", "seed"), QJsonValue(qint64(9007199254740991)));
        QCOMPARE(f.steps(), count);
        // It survives the file: the number saved is the number shown.
        const Result<Document> reloaded = Document::load(f.canvas.document().save());
        QVERIFY(reloaded.ok());
        QCOMPARE(reloaded.value().graph.nodes.value("all").inputs.value("seed").toJson(), QJsonValue(qint64(9007199254740991)));
    }

    // Only a seed that is Fixed and stands on its own has them: Random, Increment, a wire, a text and a value no seed can be show none.
    void theStepsAreOffForASeedThatIsNotAFixedWholeNumber() {
        Fixture f;
        QVERIFY(f.edits.seedSteps("all", "seed").value("shown").toBool());
        f.edits.setSeedMode("all", "seed", "random");
        QVERIFY(!f.edits.seedSteps("all", "seed").value("shown").toBool());
        QVERIFY(!f.edits.stepSeed("all", "seed", 1));
        QCOMPARE(f.stored("all", "seed"), QJsonValue(QJsonObject{{"auto", "random"}}));
        f.edits.setSeedMode("all", "seed", "increment");
        QVERIFY(!f.edits.seedSteps("all", "seed").value("shown").toBool());
        const QJsonValue number = f.stored("all", "seed");
        QVERIFY(!f.edits.stepSeed("all", "seed", 1));
        QCOMPARE(f.stored("all", "seed"), number);
        f.edits.setSeedMode("all", "seed", "fixed");
        QVERIFY(f.edits.seedSteps("all", "seed").value("shown").toBool());
        // Not a seed at all.
        QVERIFY(!f.edits.seedSteps("all", "count").value("shown").toBool());
        QVERIFY(!f.edits.stepSeed("all", "count", 1));
        QCOMPARE(f.stored("all", "count"), QJsonValue(7));

        // Linked, written as text, or not a whole number: shown on no face.
        for (const char *seed : {R"({"from": "prompt.text"})", R"("12")", "1.5", "-3", "9007199254740992"}) {
            Fixture other;
            const QByteArray json = QString(R"({"fugue": 1, "graph": {"nodes": {
                "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}},
                "all": {"type": "io.example.widgets/all", "version": "1.0.0", "inputs": {"seed": %1}}}},
                "layout": {"nodes": {"all": {"pos": [0, 0]}, "prompt": {"pos": [400, 0]}}}})").arg(QString::fromLatin1(seed)).toUtf8();
            other.canvas.setDocument(document(json.constData()));
            QVERIFY2(!other.edits.seedSteps("all", "seed").value("shown").toBool(), seed);
            QVERIFY2(!other.edits.stepSeed("all", "seed", 1), seed);
            QCOMPARE(other.steps(), 0);
        }
    }

    // #840: building a model menu lists files and may rename nothing on the canvas: no node row is reset, laid out or changed.
    void listingModelsLeavesTheNodeListAlone() {
        QTemporaryDir models;
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/a.gguf"), "x"));
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/a.safetensors"), "y"));
        Fixture f;
        f.canvas.setDocument(document(R"({
          "fugue": 1,
          "graph": {"nodes": {"load": {"type": "fugue/load-models", "version": "1.4.0", "inputs": {}}}},
          "layout": {"nodes": {"load": {"pos": [0, 0]}}}
        })"));
        f.edits.setModelRoots({models.path()});
        f.edits.setModelSource([](const QString &, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        QSignalSpy reset(f.canvas.nodes(), &QAbstractItemModel::modelReset);
        QSignalSpy layout(f.canvas.nodes(), &QAbstractItemModel::layoutChanged);
        QSignalSpy changed(f.canvas.nodes(), &QAbstractItemModel::dataChanged);
        f.edits.requestModels("load", "diffusion_model");
        QCOMPARE(f.edits.models("load", "diffusion_model").size() >= 2, true);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(layout.count(), 0);
        QCOMPARE(changed.count(), 0);
    }

    // #735: a paired helper's models are a group below the local ones; picking one names the file by its hash and pins the provider
    // nodes that take the model to that host, as one undo step. Nothing here reaches a network: the list is the kept one.
    void aPairedHostsModelIsListedBelowAndPicksPinTheNodesThatTakeIt() {
        QTemporaryDir kept, models;
        const QString hash = QString(64, 'a');
        ProviderInstance gx10;
        gx10.name = QStringLiteral("gx10");
        gx10.type = QStringLiteral("fugue-helper");
        gx10.address = QStringLiteral("http://gx10.example:8787");
        fugue::test::FakeHttpServer host;
        QVERIFY(host.listen());
        const QJsonObject reply{{"models", QJsonArray{QJsonObject{{"name", "diffusion_models/z-image-turbo-Q8_0.gguf"}, {"size", 4000.0}, {"sha256", hash}, {"folder", "diffusion_models"}},
                                                       QJsonObject{{"name", "diffusion_models/unhashed.gguf"}, {"size", 5.0}, {"sha256", QJsonValue()}, {"folder", "diffusion_models"}}}},
                                {"hashing", 0}};
        host.on("POST", "/fugue/v1/models", [&](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, QJsonDocument(reply).toJson(QJsonDocument::Compact)};
        });
        HostModelCache cache(kept.filePath("lists"));
        const auto reach = [&host](const ProviderInstance &paired) {
            ProviderInstance atTheFake = paired;
            atTheFake.address = QString::fromLatin1(host.origin());
            return createProvider(atTheFake);
        };
        bool fetched = false;
        cache.refresh(gx10, false, {}, [&fetched](const HostModelList &) { fetched = true; }, reach);
        QTRY_VERIFY_WITH_TIMEOUT(fetched, 5000);

        Fixture f;
        f.canvas.setDocument(document(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "load": {"type": "fugue/load-models", "version": "1.4.0", "inputs": {}},
            "sample": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {"model": {"from": "load.model"}}}
          }},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "sample": {"pos": [400, 0]}}}
        })"));
        f.edits.setModelRoots({models.path()});
        f.edits.setModelSource([](const QString &, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        f.edits.setHostModels([gx10] { return QList<ProviderInstance>{gx10}; }, &cache, reach);
        f.edits.requestModels("load", "diffusion_model");
        QVariantList listed; // the catalog's downloads come after them: not this test's
        for (const QVariant &each : f.edits.models("load", "diffusion_model"))
            if (!each.toMap().value("catalog").toBool())
                listed << each;
        QCOMPARE(listed.size(), 2);
        const auto named = [&listed](const QString &name) {
            for (const QVariant &each : listed)
                if (each.toMap().value("name").toString() == name)
                    return each.toMap();
            return QVariantMap();
        };
        const QVariantMap row = named("z-image-turbo-Q8_0.gguf");
        QVERIFY(row.value("remote").toBool());
        QCOMPARE(row.value("host").toString(), QStringLiteral("gx10"));
        QCOMPARE(row.value("name").toString(), QStringLiteral("z-image-turbo-Q8_0.gguf"));
        QVERIFY(!row.value("family").toString().isEmpty()); // the family filter takes remote rows too

        const int before = f.steps();
        QCOMPARE(f.edits.setRemoteModel("load", "diffusion_model", row.value("handle").toMap(), "gx10"), QString());
        QCOMPARE(f.steps(), before + 1); // the handle and the pin: one step
        const QJsonObject stored = f.stored("load", "diffusion_model").toObject();
        QCOMPARE(stored.value("hash").toString(), "sha256:" + hash);
        QCOMPARE(stored.value("resource").toString(), QStringLiteral("fugue/diffusion-model"));
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QStringLiteral("gx10"));
        QCOMPARE(f.canvas.document().graph.nodes.value("load").provider, QString()); // Load Models runs nothing
        f.canvas.undoStack()->undo();
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QString());

        // A pick that is not remote takes back exactly the pin the remote pick set, in the same step; a pin the person set is never touched.
        QCOMPARE(f.edits.setRemoteModel("load", "diffusion_model", row.value("handle").toMap(), "gx10"), QString());
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QStringLiteral("gx10"));
        const int afterRemote = f.steps();
        QCOMPARE(f.edits.setValue("load", "diffusion_model", QVariantMap{{"resource", "fugue/diffusion-model"}, {"name", "local.gguf"}, {"hash", "sha256:" + QString(64, 'b')}}), QString());
        QCOMPARE(f.steps(), afterRemote + 1);
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QString()); // run placed locally again
        QVERIFY(!f.canvas.document().layout.value("nodes").toObject().value("sample").toObject().contains("host_pin"));
        {
            Document pinned = f.canvas.document();
            pinned.graph.nodes["sample"].provider = QStringLiteral("spark"); // the person's own pin
            f.canvas.commit(pinned, "Pin");
        }
        QCOMPARE(f.edits.setRemoteModel("load", "diffusion_model", row.value("handle").toMap(), "gx10"), QString());
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QStringLiteral("spark")); // not overwritten
        QCOMPARE(f.edits.setValue("load", "diffusion_model", QVariantMap{{"resource", "fugue/diffusion-model"}, {"name", "local.gguf"}, {"hash", "sha256:" + QString(64, 'b')}}), QString());
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QStringLiteral("spark")); // nor cleared
        f.canvas.undoStack()->undo();
        f.canvas.undoStack()->undo();
        f.canvas.undoStack()->undo(); // back before the person's pin

        // A file the host has not hashed (#848): named by its name and size, and the nodes go to the host; the run finds it there by both
        // and plans no download (hostModelLacks), and the host is asked to hash it. Another file of that name (another size, or a handle
        // with no size, as another host's file would be matched) is not it: a download question, not a silent wrong file.
        const int asked = int(host.requestsTo("POST", "/fugue/v1/models").size());
        QCOMPARE(f.edits.setRemoteModel("load", "diffusion_model", named("unhashed.gguf").value("handle").toMap(), "gx10"), QString());
        const QJsonObject byName = f.stored("load", "diffusion_model").toObject();
        QCOMPARE(byName.value("name").toString(), QStringLiteral("unhashed.gguf"));
        QVERIFY(!byName.contains("hash"));
        QCOMPARE(byName.value("size").toDouble(), 5.0);
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QStringLiteral("gx10"));
        QTRY_VERIFY_WITH_TIMEOUT(int(host.requestsTo("POST", "/fugue/v1/models").size()) > asked, 5000);
        QVERIFY(host.requestsTo("POST", "/fugue/v1/models").last().body.contains("diffusion_models/unhashed.gguf"));
        const HostHasFn has = cache.hasFunction({gx10});
        QCOMPARE(has("gx10", byName), HostHas::Has);
        QVERIFY(hostModelLacks({{"sample", "gx10", "unhashed.gguf", byName, false}}, has).isEmpty());
        QJsonObject otherSize = byName;
        otherSize.insert("size", 6.0);
        QCOMPARE(has("gx10", otherSize), HostHas::Lacks);
        QJsonObject noSize = byName;
        noSize.remove("size");
        QCOMPARE(has("gx10", noSize), HostHas::Lacks);
        f.canvas.undoStack()->undo();
        // Deleting the node that made a host pin takes the pin back with it: no stale pin sends the sampler to gx10.
        QCOMPARE(f.edits.setRemoteModel("load", "diffusion_model", row.value("handle").toMap(), "gx10"), QString());
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QStringLiteral("gx10"));
        Document without = f.canvas.document();
        without.graph.nodes.remove("load");
        f.canvas.commit(without, "Delete");
        QCOMPARE(f.canvas.document().graph.nodes.value("sample").provider, QString());
        QVERIFY(!f.canvas.document().layout.value("nodes").toObject().value("sample").toObject().contains("host_pin"));
    }

    // #848: after a pick of a file the host has not hashed, the host is asked again while it hashes, and no longer once an ask fails
    // (the kept list still says hashing), the host is no longer paired here, or the widget editor is gone.
    void hashPollingStopsAtAFailedAskAGoneHostOrAGoneEditor() {
        ProviderInstance gx10;
        gx10.name = QStringLiteral("gx10");
        gx10.type = QStringLiteral("fugue-helper");
        gx10.address = QStringLiteral("http://gx10.example:8787");
        fugue::test::FakeHttpServer host;
        QVERIFY(host.listen());
        bool fail = false;
        host.on("POST", "/fugue/v1/models", [&](const fugue::test::HttpRequest &) {
            if (fail)
                return fugue::test::HttpResponse{500, QByteArrayLiteral(R"({"error": {"code": "helper_failed", "message": "boom"}})")};
            const QJsonObject reply{{"models", QJsonArray{QJsonObject{{"name", "diffusion_models/unhashed.gguf"}, {"size", 5.0}, {"sha256", QJsonValue()},
                                                                      {"folder", "diffusion_models"}}}},
                                    {"hashing", 1}};
            return fugue::test::HttpResponse{200, QJsonDocument(reply).toJson(QJsonDocument::Compact)};
        });
        const auto reach = [&host](const ProviderInstance &paired) {
            ProviderInstance atTheFake = paired;
            atTheFake.address = QString::fromLatin1(host.origin());
            return createProvider(atTheFake);
        };
        const auto asks = [&host] { return int(host.requestsTo("POST", "/fugue/v1/models").size()); };
        const QVariantMap handle{{"resource", "fugue/diffusion-model"}, {"name", "unhashed.gguf"}, {"size", 5.0}};
        const char *graph = R"({"fugue": 1,
          "graph": {"nodes": {"load": {"type": "fugue/load-models", "version": "1.4.0", "inputs": {}},
                              "sample": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {"model": {"from": "load.model"}}}}},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "sample": {"pos": [400, 0]}}}})";
        // Polls until `stop` is done, then asks no more over many intervals.
        const auto stopsAfter = [&](const std::function<void(std::unique_ptr<Fixture> &, bool &paired)> &stop) {
            QTemporaryDir kept;
            HostModelCache cache(kept.filePath("lists"));
            bool fetched = false;
            fail = false;
            cache.refresh(gx10, false, {}, [&fetched](const HostModelList &) { fetched = true; }, reach);
            QTRY_VERIFY_WITH_TIMEOUT(fetched, 5000);
            bool paired = true;
            auto f = std::make_unique<Fixture>();
            f->canvas.setDocument(document(graph));
            f->edits.setHostModels([&paired, gx10] { return paired ? QList<ProviderInstance>{gx10} : QList<ProviderInstance>{}; }, &cache, reach, 10);
            const int before = asks();
            QCOMPARE(f->edits.setRemoteModel("load", "diffusion_model", handle, "gx10"), QString());
            QTRY_VERIFY_WITH_TIMEOUT(asks() >= before + 3, 5000); // the hash ask, then polls
            stop(f, paired);
            QTest::qWait(40);
            const int settled = asks();
            QTest::qWait(150);
            QCOMPARE(asks(), settled);
        };
        stopsAfter([&fail](std::unique_ptr<Fixture> &, bool &) { fail = true; });
        stopsAfter([](std::unique_ptr<Fixture> &, bool &paired) { paired = false; });
        stopsAfter([](std::unique_ptr<Fixture> &f, bool &) { f.reset(); });
    }

    // #848: with a host's list known, the picker's chips are All, This computer and the host, each with its count; the menu opens on where
    // the node runs (the provider nodes the model reaches), a chip keeps the files at that place, and a file not where the node runs says so.
    void thePickersPlacesFollowWhereTheNodeRunsAndMarkWhatIsNotThere() {
        QTemporaryDir kept, models;
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/here-only.gguf"), "x"));
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/shared.gguf"), "y"));
        ProviderInstance gx10;
        gx10.name = QStringLiteral("gx10");
        gx10.type = QStringLiteral("fugue-helper");
        gx10.address = QStringLiteral("http://gx10.example:8787");
        fugue::test::FakeHttpServer host;
        QVERIFY(host.listen());
        const QJsonObject reply{{"models", QJsonArray{QJsonObject{{"name", "diffusion_models/shared.gguf"}, {"size", 1.0}, {"sha256", QJsonValue()}, {"folder", "diffusion_models"}},
                                                       QJsonObject{{"name", "diffusion_models/there-only.gguf"}, {"size", 9.0}, {"sha256", QJsonValue()}, {"folder", "diffusion_models"}}}},
                                {"hashing", 0}};
        host.on("POST", "/fugue/v1/models", [&](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, QJsonDocument(reply).toJson(QJsonDocument::Compact)};
        });
        HostModelCache cache(kept.filePath("lists"));
        const auto reach = [&host](const ProviderInstance &paired) {
            ProviderInstance atTheFake = paired;
            atTheFake.address = QString::fromLatin1(host.origin());
            return createProvider(atTheFake);
        };
        bool fetched = false;
        cache.refresh(gx10, false, {}, [&fetched](const HostModelList &) { fetched = true; }, reach);
        QTRY_VERIFY_WITH_TIMEOUT(fetched, 5000);

        Fixture f;
        f.canvas.setDocument(document(R"({
          "fugue": 1,
          "graph": {"nodes": {
            "load": {"type": "fugue/load-models", "version": "1.4.0", "inputs": {}},
            "sample": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {"model": {"from": "load.model"}}}
          }},
          "layout": {"nodes": {"load": {"pos": [0, 0]}, "sample": {"pos": [400, 0]}}}
        })"));
        f.edits.setModelRoots({models.path()});
        f.edits.setModelSource([](const QString &, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        f.edits.setHostModels([gx10] { return QList<ProviderInstance>{gx10}; }, &cache, reach);
        QString runsOn; // where RunOnModel says the nodes go
        QStringList askedAbout;
        f.edits.setRunTarget([&](const QStringList &nodes) {
            askedAbout = nodes;
            return runsOn;
        });
        f.edits.requestModels("load", "diffusion_model");

        QCOMPARE(f.edits.runPlace("load", "diffusion_model"), QStringLiteral("computer"));
        QCOMPARE(askedAbout, QStringList{"sample"}); // a loader runs where the nodes its model reaches do
        runsOn = QStringLiteral("gx10");
        QCOMPARE(f.edits.runPlace("load", "diffusion_model"), QStringLiteral("host:gx10"));

        QStringList chips;
        for (const QVariant &chip : f.edits.modelPlaces("load", "diffusion_model"))
            chips << chip.toMap().value("id").toString() + "=" + chip.toMap().value("count").toString();
        QCOMPARE(chips, (QStringList{"=3", "computer=2", "host:gx10=2"}));

        const auto rows = [&](const QString &place) {
            QMap<QString, QVariantMap> byName;
            for (const QVariant &each : f.edits.models("load", "diffusion_model", place))
                if (!each.toMap().value("catalog").toBool())
                    byName.insert(each.toMap().value("name").toString(), each.toMap());
            return byName;
        };
        QCOMPARE(rows("host:gx10").keys(), (QStringList{"shared.gguf", "there-only.gguf"}));
        QCOMPARE(rows("computer").keys(), (QStringList{"here-only.gguf", "shared.gguf"}));
        const QMap<QString, QVariantMap> all = rows({});
        QCOMPARE(all.size(), 3);
        QCOMPARE(all.value("here-only.gguf").value("notAt").toString(), QStringLiteral("Not on gx10"));
        QVERIFY(!all.value("shared.gguf").contains("notAt"));
        QVERIFY(all.value("shared.gguf").value("where").toString().contains("gx10 (by name)"));
        QVERIFY(!all.value("there-only.gguf").contains("notAt"));
        QCOMPARE(all.value("there-only.gguf").value("host").toString(), QStringLiteral("gx10"));
        runsOn.clear(); // this computer: what only the host has is marked
        QCOMPARE(rows({}).value("there-only.gguf").value("notAt").toString(), QStringLiteral("Not on this computer"));
        QVERIFY(!rows({}).value("here-only.gguf").contains("notAt"));
    }

    // #1148: narrowed to the host the node runs on, this computer's files that the host lacks are offered after its own when its kept list says
    // it takes uploads (with room, and a file type it takes); a host without them keeps the narrowing.
    void aHostThatTakesUploadsOffersThisComputersFilesItLacks() {
        QTemporaryDir kept, models;
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/here-only.gguf"), "x"));
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/shared.gguf"), "y"));
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/pickle.ckpt"), "z")); // a type no host takes
        ProviderInstance gx10;
        gx10.name = QStringLiteral("gx10");
        gx10.type = QStringLiteral("fugue-helper");
        gx10.address = QStringLiteral("http://gx10.example:8787");
        const auto narrowedRows = [&](const QJsonObject &fetch, const QString &place) {
            fugue::test::FakeHttpServer host;
            [&] { QVERIFY(host.listen()); }();
            const QJsonObject reply{{"models", QJsonArray{QJsonObject{{"name", "diffusion_models/shared.gguf"}, {"size", 1.0}, {"sha256", QJsonValue()}, {"folder", "diffusion_models"}},
                                                           QJsonObject{{"name", "diffusion_models/there-only.gguf"}, {"size", 9.0}, {"sha256", QJsonValue()}, {"folder", "diffusion_models"}}}},
                                    {"hashing", 0},
                                    {"fetch", fetch}};
            host.on("POST", "/fugue/v1/models", [&](const fugue::test::HttpRequest &) {
                return fugue::test::HttpResponse{200, QJsonDocument(reply).toJson(QJsonDocument::Compact)};
            });
            HostModelCache cache(kept.filePath("lists-" + QString::number(QRandomGenerator::global()->generate())));
            const auto reach = [&host](const ProviderInstance &paired) {
                ProviderInstance atTheFake = paired;
                atTheFake.address = QString::fromLatin1(host.origin());
                return createProvider(atTheFake);
            };
            bool fetched = false;
            cache.refresh(gx10, false, {}, [&fetched](const HostModelList &) { fetched = true; }, reach);
            [&] { QTRY_VERIFY_WITH_TIMEOUT(fetched, 5000); }();
            Fixture f;
            f.canvas.setDocument(document(R"({
              "fugue": 1,
              "graph": {"nodes": {
                "load": {"type": "fugue/load-models", "version": "1.4.0", "inputs": {}},
                "sample": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {"model": {"from": "load.model"}}}
              }},
              "layout": {"nodes": {"load": {"pos": [0, 0]}, "sample": {"pos": [400, 0]}}}
            })"));
            f.edits.setModelRoots({models.path()});
            f.edits.setModelSource([](const QString &, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
            f.edits.setHostModels([gx10] { return QList<ProviderInstance>{gx10}; }, &cache, reach);
            f.edits.setRunTarget([](const QStringList &) { return QStringLiteral("gx10"); });
            f.edits.requestModels("load", "diffusion_model");
            QStringList names; // in the menu's order
            QVariantMap byName;
            for (const QVariant &each : f.edits.models("load", "diffusion_model", place))
                if (!each.toMap().value("catalog").toBool()) {
                    names << each.toMap().value("name").toString();
                    byName.insert(names.last(), each.toMap());
                }
            return std::make_pair(names, byName);
        };
        const QString narrowed = QStringLiteral("host:gx10");

        // Takes uploads: the file it lacks follows its own, saying it is uploaded, and the file it has is listed once.
        const auto [names, rows] = narrowedRows(QJsonObject{{"enabled", true}, {"upload", true}, {"free_bytes", 1e9}}, narrowed);
        QCOMPARE(names, (QStringList{"shared.gguf", "there-only.gguf", "here-only.gguf"}));
        QCOMPARE(rows.value("here-only.gguf").toMap().value("notAt").toString(), QStringLiteral("Uploaded to gx10 when run"));
        QCOMPARE(rows.value("here-only.gguf").toMap().value("uploadTo").toString(), QStringLiteral("gx10"));
        QVERIFY(rows.value("here-only.gguf").toMap().contains("path")); // the local handle, as a pick under This computer stores it
        QVERIFY(!rows.value("shared.gguf").toMap().contains("notAt"));
        QVERIFY(!rows.value("shared.gguf").toMap().contains("uploadTo"));

        // The chips and the other places are as they were.
        QCOMPARE(narrowedRows(QJsonObject{{"upload", true}}, QStringLiteral("computer")).first.size(), 3);
        QVERIFY(!narrowedRows(QJsonObject{{"upload", true}}, QString()).second.value("here-only.gguf").toMap().contains("uploadTo"));
        // Without uploads, or without room for the file: today's narrowing.
        QCOMPARE(narrowedRows(QJsonObject{{"enabled", true}}, narrowed).first, (QStringList{"shared.gguf", "there-only.gguf"}));
        QCOMPARE(narrowedRows(QJsonObject{{"upload", true}, {"free_bytes", 0}}, narrowed).first, (QStringList{"shared.gguf", "there-only.gguf"}));
    }

    void theModelPickerListsModelsOfTheInputsType() {
        Fixture f;
        QString askedFor;
        std::function<void(QList<WidgetEdit::Model>)> answer;
        f.edits.setModelSource([&](const QString &type, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) {
            askedFor = type;
            answer = std::move(done);
        });
        QSignalSpy changed(&f.edits, &WidgetEdit::modelsChanged);
        f.edits.requestModels("all", "model");
        QCOMPARE(askedFor, QString("fugue/image-model"));
        QVERIFY(f.edits.modelsLoading("all", "model"));
        const QJsonObject zimage{{"resource", "fugue/image-model"}, {"name", "z-image-turbo"}};
        answer({widget_test::served("z-image-turbo", zimage, "ready", "This machine")});
        QVERIFY(!f.edits.modelsLoading("all", "model"));
        QVERIFY(changed.count() >= 1);
        const QVariantList listed = f.edits.models("all", "model");
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.first().toMap().value("name").toString(), QString("z-image-turbo"));

        QCOMPARE(f.edits.setModel("all", "model", listed.first().toMap().value("handle").toMap()), QString());
        QCOMPARE(f.stored("all", "model"), QJsonValue(zimage));
        // A handle of another resource type is refused by the engine's check.
        QVERIFY(!f.edits.setModel("all", "model", QVariantMap{{"resource", "fugue/lora"}, {"name", "x"}}).isEmpty());
        // Unset: any ready model (8.4).
        f.edits.unset("all", "model");
        QCOMPARE(f.stored("all", "model"), QJsonValue(QJsonValue::Undefined));
    }

    void thePickerListsModelFilesOnDiskByFolderBesideTheProvidersModels() {
        QTemporaryDir fugueModels, comfy;
        QVERIFY(writeModel(comfy.filePath("image-model/b.gguf"), "b"));
        QVERIFY(writeModel(fugueModels.filePath("image-model/sub/a.safetensors"), "a"));
        Fixture f;
        f.edits.setModelRoots({fugueModels.path(), comfy.path()});
        const QJsonObject served{{"resource", "fugue/image-model"}, {"name", "z-image-turbo"}};
        f.edits.setModelSource([&](const QString &, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) {
            done({widget_test::served("z-image-turbo", served, "ready", "This machine")});
        });
        f.edits.requestModels("all", "model");
        const QVariantList listed = f.edits.models("all", "model");
        QCOMPARE(listed.size(), 3);
        // What providers offer first, then each folder's files in the folders' order.
        QCOMPARE(listed.at(0).toMap().value("provider").toString(), QString("This machine"));
        const QVariantMap a = listed.at(1).toMap();
        QCOMPARE(a.value("name").toString(), QString("sub/a.safetensors"));
        QCOMPARE(a.value("folder").toString(), fugueModels.filePath("image-model"));
        QCOMPARE(a.value("path").toString(), fugueModels.filePath("image-model/sub/a.safetensors"));
        QCOMPARE(a.value("size").toLongLong(), 1);
        QCOMPARE(a.value("provider").toString(), QString());
        // Not hashed yet: listing reads no model file, so the handle has no hash.
        QVERIFY(!a.value("handle").toMap().contains("hash"));
        QCOMPARE(listed.at(2).toMap().value("folder").toString(), comfy.filePath("image-model"));
    }

    void pickingAFileOnDiskHashesItInTheBackgroundOnceThenStoresItsHandle() {
        QTemporaryDir models;
        const QString path = models.filePath("image-model/flux/model.safetensors");
        QVERIFY(writeModel(path, QByteArray(3 * 1024 * 1024, 'w')));
        FileHashes running(FileHashes::defaultPath());
        Fixture f;
        f.edits.setModelRoots({models.path()});
        const int before = f.steps();
        QSignalSpy hashing(&f.edits, &WidgetEdit::hashingChanged);
        QCOMPARE(f.edits.setDiskModel("all", "model", path), QString());
        // Nothing is stored until the hash is known; meanwhile the input says it is reading.
        QCOMPARE(f.stored("all", "model"), QJsonValue(QJsonValue::Undefined));
        QVERIFY(f.edits.hashState("all", "model").contains("progress"));
        QTRY_VERIFY(f.edits.hashState("all", "model").isEmpty());
        QVERIFY(hashing.count() >= 2);
        const QString hash = sha256(QByteArray(3 * 1024 * 1024, 'w'));
        QCOMPARE(f.stored("all", "model"),
                 QJsonValue(QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux/model.safetensors"}, {"hash", hash}}));
        QCOMPARE(f.steps(), before + 1);
        // Remembered for every Fugue process, and listed with it. A run's store, open since
        // before the pick (the window's run thread), finds the file by it: the node gets its path.
        FileHashes stored(FileHashes::defaultPath());
        QCOMPARE(stored.known(path), hash);
        QCOMPARE(running.known(path), hash);
        const Result<QJsonValue> given = ModelLibrary({models.path()}, &f.registry)
                                             .withPaths(f.stored("all", "model"), running, ModelLibrary::Hashing::RememberedOnly);
        QVERIFY(given.ok());
        QCOMPARE(given.value().toObject().value("path").toString(), path);
        f.edits.requestModels("all", "model");
        QCOMPARE(f.edits.models("all", "model").last().toMap().value("handle").toMap().value("hash").toString(), hash);

        // A file whose hash is remembered is set at once.
        f.edits.unset("all", "model");
        QCOMPARE(f.edits.setDiskModel("all", "model", path), QString());
        QVERIFY(f.edits.hashState("all", "model").isEmpty());
        QCOMPARE(f.stored("all", "model").toObject().value("hash").toString(), hash);
    }

    // #605: a node whose model is not on disk, whose same weights are in another file, offers it; Use it is the pick of that file,
    // one undo step, and Undo gives the node its own model back.
    void aMissingModelOffersTheFileOfTheSameWeightsAndUseItIsOneUndoStep() {
        QTemporaryDir models;
        Fixture f;
        const QString type = QStringLiteral("fugue/diffusion-model");
        const QString folder = ModelLibrary({models.path()}, &f.registry).folders(*PortType::parse(type)).value(0);
        const QByteArray header = R"({"cap_embedder.1.weight": {"dtype": "F16", "shape": [3840, 2560], "data_offsets": [0, 0]},
                                      "x_embedder.weight": {"dtype": "F16", "shape": [3840, 64], "data_offsets": [0, 0]}})";
        QByteArray file;
        for (int i = 0; i < 8; ++i)
            file.append(char((quint64(header.size()) >> (8 * i)) & 0xff));
        file += header;
        const QString path = folder + "/z_image_turbo_bf16.safetensors";
        QVERIFY(writeModel(path, file));
        const QJsonObject wanted{{"resource", type}, {"name", "z_image_turbo_int8_convrot.safetensors"},
                                 {"hash", "sha256:" + QString(64, QLatin1Char('9'))}};
        f.canvas.setDocument(document(QByteArray(R"({"fugue": 1, "graph": {"nodes": {"models": {"type": "fugue/load-models", "version": "1.0.0",
            "inputs": {"diffusion_model": )" + QJsonDocument(wanted).toJson(QJsonDocument::Compact) + "}}}}}").constData()));
        f.edits.setModelRoots({models.path()});

        const QVariantList offers = f.edits.onDiskOffers("models");
        QCOMPARE(offers.size(), 1);
        QCOMPARE(offers.first().toMap().value("input").toString(), QString("diffusion_model"));
        QCOMPARE(offers.first().toMap().value("file").toString(), QString("z_image_turbo_bf16.safetensors"));
        QCOMPARE(offers.first().toMap().value("same").toString(), QString("same model, bf16"));

        const int before = f.steps();
        QCOMPARE(f.edits.setDiskModel("models", "diffusion_model", offers.first().toMap().value("path").toString()), QString());
        QTRY_COMPARE(f.stored("models", "diffusion_model").toObject().value("name").toString(), QString("z_image_turbo_bf16.safetensors"));
        QCOMPARE(f.steps(), before + 1);
        QVERIFY(f.edits.onDiskOffers("models").isEmpty()); // the file is here now: nothing to offer
        f.canvas.undoStack()->undo();
        QCOMPARE(f.stored("models", "diffusion_model").toObject(), wanted);
    }

    void anotherValueSetWhileAFileIsHashedWins() {
        QTemporaryDir models;
        const QString path = models.filePath("image-model/big.gguf");
        QVERIFY(writeModel(path, QByteArray(4 * 1024 * 1024, 'q')));
        Fixture f;
        f.edits.setModelRoots({models.path()});
        QCOMPARE(f.edits.setDiskModel("all", "model", path), QString());
        QCOMPARE(f.edits.setModel("all", "model", QVariantMap{{"resource", "fugue/image-model"}, {"name", "flux2-klein"}}), QString());
        QVERIFY(f.edits.hashState("all", "model").isEmpty());
        // The hash still arrives and is remembered, but does not replace the picked model.
        QTRY_COMPARE(FileHashes(FileHashes::defaultPath()).known(path), sha256(QByteArray(4 * 1024 * 1024, 'q')));
        QTest::qWait(50);
        QCOMPARE(f.stored("all", "model").toObject().value("name").toString(), QString("flux2-klein"));
    }

    void aPickWaitsForItsLevelAndIsDroppedWhenTheDocumentIsReplaced() {
        QTemporaryDir models;
        const QString path = models.filePath("image-model/large.gguf");
        const QByteArray bytes(6 * 1024 * 1024, 'g');
        QVERIFY(writeModel(path, bytes));
        Fixture f;
        f.edits.setModelRoots({models.path()});
        f.canvas.select({"prompt", "join"});
        const QString group = f.canvas.groups()->makeGroup();
        QVERIFY2(!group.isEmpty(), qPrintable(f.canvas.groups()->problem()));
        // Picked on the top level, then into a group while it is read: the group's nodes never
        // show it, and the handle is stored once the top level is back.
        QCOMPARE(f.edits.setDiskModel("all", "model", path), QString());
        QVERIFY(f.canvas.groups()->enterGroup(group));
        QVERIFY(f.edits.hashState("all", "model").isEmpty());
        QTRY_COMPARE(FileHashes(FileHashes::defaultPath()).known(path), sha256(bytes));
        QTest::qWait(50);
        QVERIFY(f.canvas.groups()->leaveGroup());
        QCOMPARE(f.stored("all", "model").toObject().value("hash").toString(), sha256(bytes));

        // Another document (a tab, a file opened) drops a pick still being read.
        const QString other = models.filePath("image-model/other.gguf");
        QVERIFY(writeModel(other, bytes + "o"));
        f.edits.unset("all", "model");
        QCOMPARE(f.edits.setDiskModel("all", "model", other), QString());
        f.canvas.setDocument(document(fixture));
        QVERIFY(f.edits.hashState("all", "model").isEmpty());
        QTRY_VERIFY(!FileHashes(FileHashes::defaultPath()).known(other).isEmpty());
        QTest::qWait(50);
        QCOMPARE(f.stored("all", "model"), QJsonValue(QJsonValue::Undefined));
    }

    // ---- models to download from the catalog (#134) ----

    static ModelCatalog catalogOf(const QString &url, const QByteArray &bytes, bool commercial = true) {
        const QJsonObject entry{{"id", "cat"}, {"resource", "fugue/image-model"}, {"title", "Catalog model"},
                                {"description", "Good for tests."}, {"file", "cat.safetensors"}, {"url", url},
                                {"size", bytes.size()}, {"sha256", sha256(bytes).mid(7)}, {"scale", 4},
                                {"architecture", "ESRGAN"}, {"license", "MIT"}, {"commercial", commercial}};
        return ModelCatalog::parse(QJsonDocument(QJsonObject{{"catalog", 1}, {"models", QJsonArray{entry}}}).toJson(), "test");
    }

    void thePickerListsCatalogModelsNotOnDiskAndNamesWhatFiltersMatch() {
        QTemporaryDir models;
        Fixture f;
        f.edits.setModelRoots({models.path()});
        f.edits.setModelSource([](const QString &, const QStringList &, std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        f.edits.setCatalog(catalogOf("https://example.org/cat.safetensors", "abc"));
        f.edits.requestModels("all", "model");
        QVariantList listed = f.edits.models("all", "model");
        QCOMPARE(listed.size(), 1);
        const QVariantMap entry = listed.first().toMap();
        QCOMPARE(entry.value("catalog").toBool(), true);
        QCOMPARE(entry.value("id").toString(), QString("cat"));
        QCOMPARE(entry.value("detail").toString(), QString("4x · ESRGAN · MIT · 1 MB"));
        QVERIFY(entry.value("keywords").toString().contains("esrgan", Qt::CaseInsensitive));
        QCOMPARE(entry.value("note").toString(), QString("Good for tests."));
        QCOMPARE(entry.value("size").toLongLong(), 3);
        // The question's facts: license, source host, size, and the folder it will be saved in.
        const QVariantMap info = f.edits.catalogInfo("all", "model", "cat");
        QCOMPARE(info.value("licenseLine").toString(), QString("MIT"));
        QCOMPARE(info.value("host").toString(), QString("example.org"));
        QCOMPARE(info.value("folder").toString(), models.filePath("image-model"));
        QVERIFY(f.edits.catalogInfo("all", "model", "nope").isEmpty());
        QVERIFY(f.edits.catalogInfo("all", "count", "cat").isEmpty());
        // Once a file of that name is on disk it is listed as a file, not offered again.
        QVERIFY(writeModel(models.filePath("image-model/cat.safetensors"), "abc"));
        f.edits.requestModels("all", "model");
        listed = f.edits.models("all", "model");
        QCOMPARE(listed.size(), 1);
        QVERIFY(!listed.first().toMap().value("catalog").toBool());
    }

    void downloadingACatalogModelFetchesItChecksItAndPutsItsHandleInTheInput() {
        QTemporaryDir models;
        const QByteArray bytes(200000, 'c');
        fugue::test::FakeHttpServer server;
        QVERIFY(server.listen());
        server.on("GET", "/cat.safetensors", [&](const fugue::test::HttpRequest &) {
            fugue::test::HttpResponse response;
            response.body = bytes;
            return response;
        });
        Fixture f;
        ModelDownloads downloads;
        f.edits.setDownloads(&downloads);
        f.edits.setModelRoots({models.path()});
        f.edits.setCatalog(catalogOf(QString::fromLatin1(server.origin()) + "/cat.safetensors", bytes));
        f.edits.requestModels("all", "model");
        const int before = f.steps();
        QCOMPARE(f.edits.downloadCatalogModel("all", "model", "cat"), QString());
        QVERIFY(downloads.busy());
        QCOMPARE(downloads.what(), QString("pick"));
        QTRY_VERIFY(!downloads.busy());
        QCOMPARE(f.stored("all", "model"),
                 QJsonValue(QJsonObject{{"resource", "fugue/image-model"}, {"name", "cat.safetensors"}, {"hash", sha256(bytes)}}));
        QCOMPARE(f.steps(), before + 1);
        QVERIFY(QFileInfo::exists(models.filePath("image-model/cat.safetensors")));
    }

    void aCatalogDownloadWhoseBytesDoNotMatchItsHashPutsNothingInTheInput() {
        QTemporaryDir models;
        fugue::test::FakeHttpServer server;
        QVERIFY(server.listen());
        server.on("GET", "/cat.safetensors", [](const fugue::test::HttpRequest &) {
            fugue::test::HttpResponse response;
            response.body = "something else entirely";
            return response;
        });
        Fixture f;
        ModelDownloads downloads;
        f.edits.setDownloads(&downloads);
        f.edits.setModelRoots({models.path()});
        f.edits.setCatalog(catalogOf(QString::fromLatin1(server.origin()) + "/cat.safetensors", "the bytes the catalog hashed"));
        QCOMPARE(f.edits.downloadCatalogModel("all", "model", "cat"), QString());
        QTRY_VERIFY(!downloads.busy());
        QVERIFY(!downloads.failure().isEmpty());
        QCOMPARE(f.stored("all", "model"), QJsonValue(QJsonValue::Undefined));
        QVERIFY(!QFileInfo::exists(models.filePath("image-model/cat.safetensors")));
    }

    void aCatalogDownloadIsRefusedForAnotherTypeALinkOrNoDownloadLine() {
        QTemporaryDir models;
        Fixture f;
        f.edits.setModelRoots({models.path()});
        f.edits.setCatalog(catalogOf("https://example.org/cat.safetensors", "abc"));
        QVERIFY(!f.edits.downloadCatalogModel("all", "model", "cat").isEmpty()); // no download line
        ModelDownloads downloads;
        f.edits.setDownloads(&downloads);
        QVERIFY(!f.edits.downloadCatalogModel("all", "model", "nope").isEmpty());
        QVERIFY(!f.edits.downloadCatalogModel("all", "count", "cat").isEmpty());
        QVERIFY(!downloads.busy());
    }

    void aFileThatIsNotAModelOfTheInputsTypeIsRefused() {
        QTemporaryDir models;
        QVERIFY(writeModel(models.filePath("elsewhere/x.gguf"), "x"));
        Fixture f;
        f.edits.setModelRoots({models.path()});
        QVERIFY(!f.edits.setDiskModel("all", "model", models.filePath("elsewhere/x.gguf")).isEmpty());
        QVERIFY(!f.edits.setDiskModel("all", "count", models.filePath("elsewhere/x.gguf")).isEmpty());
        QCOMPARE(f.stored("all", "model"), QJsonValue(QJsonValue::Undefined));
    }

    void withoutProvidersJsonThePickerListsThePairedHostsModelsForTheNodesCapability() {
        // The owner's first run (spec 8.2): no providers.json, this machine sets up only text
        // models, and a paired host runs two image models. The picker asks the default
        // instances, and lists by instance what offers the node's capability.
        test::PairedHome home;
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {
            "generate": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a fox"}},
            "edit": {"type": "fugue/edit-image", "version": "1.0.0", "inputs": {"instruction": "make it blue"}}}}})"));
        f.edits.requestModels("generate", "model");
        QVERIFY(f.edits.modelsLoading("generate", "model"));
        QTRY_VERIFY(!f.edits.modelsLoading("generate", "model"));
        const QVariantList listed = f.edits.models("generate", "model");
        QStringList seen;
        for (const QVariant &each : listed) {
            const QVariantMap m = each.toMap();
            seen << m.value("provider").toString() + ": " + m.value("title").toString() + " (" + m.value("status").toString() + ")";
        }
        // This machine offers no image model; lab is offline; neighbour is not paired.
        QCOMPARE(seen, (QStringList{"lab: Z-Image Turbo (unavailable)", "studio: FLUX.2 Klein 4B (ready)",
                                    "studio: Z-Image Turbo (ready)"}));
        const QVariantMap klein = listed.at(1).toMap();
        QCOMPARE(klein.value("name").toString(), QString("flux2-klein-4b-sdcpp-cuda"));
        QCOMPARE(klein.value("note").toString(), QString());
        QVERIFY(listed.at(0).toMap().value("note").toString().contains("lab is offline"));
        // Picking stores the handle, never the title.
        QCOMPARE(f.edits.setModel("generate", "model", klein.value("handle").toMap()), QString());
        QCOMPARE(f.stored("generate", "model"),
                 QJsonValue(QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux2-klein-4b-sdcpp-cuda"}}));

        // Edit Image asks for image.edit: only the model that edits.
        f.edits.requestModels("edit", "model");
        QTRY_VERIFY(!f.edits.modelsLoading("edit", "model"));
        const QVariantList edits = f.edits.models("edit", "model");
        QCOMPARE(edits.size(), 1);
        QCOMPARE(edits.first().toMap().value("title").toString(), QString("FLUX.2 Klein 4B"));
        QCOMPARE(edits.first().toMap().value("provider").toString(), QString("studio"));
    }

    void aProvidersFileWinsOverThePairedHosts() {
        test::PairedHome home;
        QVERIFY(test::writeFixtureFile(home.dir.filePath("config/fugue/providers.json"),
                                       R"({"providers": [{"name": "This machine", "type": "omarchy"}]})"));
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {
            "generate": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": "a fox"}}}}})"));
        f.edits.requestModels("generate", "model");
        QTRY_VERIFY(!f.edits.modelsLoading("generate", "model"));
        QVERIFY(f.edits.models("generate", "model").isEmpty());
        QCOMPARE(f.edits.modelsEmptyText("generate", "model"),
                 QString("No image model available: start one in omarchy-local-ai or add a provider"));
    }

    // A text node lists the text models (text.generate), here the paired host's, and none of
    // the image models.
    void aTextNodesPickerListsTheTextModels() {
        test::PairedHome home;
        Fixture f;
        f.canvas.setDocument(document(R"({"fugue": 1, "graph": {"nodes": {
            "enhance": {"type": "fugue/enhance-prompt", "version": "1.0.0", "inputs": {"prompt": "a fox"}}}}})"));
        f.edits.requestModels("enhance", "model");
        QTRY_VERIFY(!f.edits.modelsLoading("enhance", "model"));
        QStringList titles;
        for (const QVariant &entry : f.edits.models("enhance", "model"))
            if (entry.toMap().contains("handle"))
                titles.append(entry.toMap().value("title").toString() + " @ " + entry.toMap().value("provider").toString());
        QVERIFY2(titles.contains("Qwen3.5 2B @ studio"), qPrintable(titles.join(", ")));
        for (const QString &title : titles)
            QVERIFY2(!title.contains("FLUX") && !title.contains("Z-Image"), qPrintable(title));
        QCOMPARE(f.edits.modelsEmptyText("enhance", "model"),
                 QString("No text model available: start one in omarchy-local-ai or add a provider"));
    }

    void aLinkedInputShowsItsSource() {
        Fixture f;
        QCOMPARE(f.edits.source("join", "a"), QString("Prompt · Text"));
        QCOMPARE(f.edits.source("join", "b"), QString());
        QVERIFY(!f.edits.value("join", "a").isValid());
        // Typing into it is refused: unlink it first.
        QVERIFY(!f.edits.setText("join", "a", "x").isEmpty());
    }

    void theFaceSaysWhichWidgetEachRowHas() {
        Fixture f;
        const QVariantList inputs =
            f.canvas.nodes()->data(f.canvas.nodes()->index(0, 0), NodeList::Inputs).toList();
        QHash<QString, QVariantMap> byName;
        for (const QVariant &each : inputs)
            byName.insert(each.toMap().value("name").toString(), each.toMap());
        QCOMPARE(byName.value("seed").value("widgetType").toString(), QString("seed"));
        // A resource input is a value row with the model picker (2.5), not a wire-only slot.
        QCOMPARE(byName.value("model").value("widgetType").toString(), QString("model"));
        QVERIFY(byName.value("model").value("widget").toBool());
        QVERIFY(!byName.value("image").value("widget").toBool());
    }

    // #715: the text window lists a node's text inputs and types into the input through a session of its own.
    void theTextWindowListsTheTextInputsOfANode() {
        Fixture f;
        QStringList names;
        for (const QVariant &input : f.edits.textInputs("all"))
            names << input.toMap().value("name").toString() + ":" + input.toMap().value("widget").toString();
        QCOMPARE(names, (QStringList{"name:line", "notes:multiline"}));
        QVERIFY(f.edits.textInputs("gone").isEmpty()); // a placeholder has no widgets
        QVERIFY(f.canvas.textEditNode("").isEmpty()); // nothing selected
        f.canvas.select({"prompt"});
        QCOMPARE(f.canvas.textEditNode(""), QString("prompt"));
        QCOMPARE(f.canvas.textEditNode("all"), QString("all")); // the node a menu was opened on wins
        QVERIFY(f.canvas.textEditNode("gone").isEmpty());
    }

    // #715 slice 5: a double-click on a text result's excerpt opens the whole result: it says where the excerpt is, and what the text is.
    void aTextResultsExcerptIsWhereADoubleClickOpensItsWholeText() {
        Fixture f;
        QVERIFY(!f.canvas.resultText("prompt").value("has").toBool()); // before a run
        f.canvas.setRunState("prompt", {{"state", "cached"}, {"thumbnail", "data:,"}, {"thumbnailAspect", 0.3},
                                        {"thumbnailText", "a red fox\nin the snow"},
                                        {"texts", QVariantMap{{"text", "a red fox\nin the snow at dawn, soft light"}}}});
        const QVariantMap result = f.canvas.resultText("prompt");
        QVERIFY(result.value("has").toBool());
        QCOMPARE(result.value("output").toString(), QString("text"));
        QCOMPARE(result.value("label").toString(), QString("Text"));
        QCOMPARE(result.value("text").toString(), QString("a red fox\nin the snow at dawn, soft light"));
        QRectF excerpt; // in the world: the card's own rectangle moved to where the node is
        for (int row = 0; row < f.canvas.nodes()->rowCount(); ++row)
            if (f.canvas.nodes()->data(f.canvas.nodes()->index(row, 0), NodeList::NodeId).toString() == "prompt")
                excerpt = f.canvas.nodes()->data(f.canvas.nodes()->index(row, 0), NodeList::ThumbnailRect).toRectF().translated(f.canvas.position("prompt"));
        QVERIFY(!excerpt.isEmpty());
        QVERIFY(f.canvas.textResultAt("prompt", excerpt.center().x(), excerpt.center().y()));
        QVERIFY(!f.canvas.textResultAt("prompt", excerpt.left() - 30, excerpt.center().y())); // off the excerpt
        QVERIFY(!f.canvas.pictureAt("prompt", excerpt.center().x(), excerpt.center().y()));   // a text is not a picture
        // A placeholder, a number and a node with no text are not text results.
        f.canvas.setRunState("prompt", {{"state", "cached"}, {"thumbnail", "data:,"}, {"thumbnailAspect", 0.3},
                                        {"thumbnailText", "No result yet"}, {"thumbnailDim", true},
                                        {"texts", QVariantMap{{"text", "x"}}}});
        QVERIFY(!f.canvas.textResultAt("prompt", excerpt.center().x(), excerpt.center().y()));
        f.canvas.setRunState("prompt", {{"state", "cached"}, {"thumbnail", "data:,"}, {"thumbnailAspect", 0.3}, {"thumbnailText", "42"}});
        QVERIFY(!f.canvas.textResultAt("prompt", excerpt.center().x(), excerpt.center().y()));
        QVERIFY(!f.canvas.resultText("all").value("has").toBool());
        QVERIFY(!f.canvas.textResultAt("gone", 0, 0));
    }

    void aVisitToTheTextWindowIsOneStepAndAnInterruptedOneBeginsAnother() {
        Fixture f;
        QCOMPARE(f.edits.typeInto("all", "notes", "a"), QString());
        QCOMPARE(f.edits.typeInto("all", "notes", "a fox"), QString());
        QCOMPARE(f.edits.typeInto("all", "notes", "a fox\nin snow"), QString());
        QVERIFY(f.edits.editing());
        f.edits.finishInto("all", "name"); // not this input's session: it stays open
        QVERIFY(f.edits.editing());
        f.edits.finishInto("all", "notes");
        QVERIFY(!f.edits.editing());
        QCOMPARE(f.stored("all", "notes"), QJsonValue("a fox\nin snow"));
        QCOMPARE(f.steps(), 1);
        // Another field takes the session while the window is open (a drag on the canvas, a run advancing a seed): the next key
        // is a step of its own, written to the notes and never to the field that has the session.
        f.edits.typeInto("all", "notes", "a fox\nin snow!");
        f.edits.begin("all", "count");
        QCOMPARE(f.edits.typeInto("all", "notes", "a fox\nin snow!!"), QString());
        QCOMPARE(f.stored("all", "notes"), QJsonValue("a fox\nin snow!!"));
        QCOMPARE(f.stored("all", "count"), QJsonValue(7));
        f.edits.finishInto("all", "notes");
        QCOMPARE(f.steps(), 3);
        f.canvas.undo();
        QCOMPARE(f.stored("all", "notes"), QJsonValue("a fox\nin snow!"));
        // The window's text is checked as the inline field's: a linked input takes none.
        QVERIFY(!f.edits.typeInto("join", "a", "x").isEmpty());
    }

    void aLinkedInputShowsTheTextItsSourceMadeInItsLastRun() {
        Fixture f;
        QVERIFY(!f.edits.linkedText("prompt", "text").value("linked").toBool());
        QVariantMap before = f.edits.linkedText("join", "a");
        QVERIFY(before.value("linked").toBool());
        QCOMPARE(before.value("source").toString(), QString("prompt"));
        QCOMPARE(before.value("sourceTitle").toString(), QString("Prompt"));
        QVERIFY(!before.value("has").toBool()); // it has not run
        f.canvas.setRunState("prompt", {{"state", "cached"}, {"texts", QVariantMap{{"text", "a red fox\nin the snow"}}}});
        const QVariantMap after = f.edits.linkedText("join", "a");
        QVERIFY(after.value("has").toBool());
        QCOMPARE(after.value("text").toString(), QString("a red fox\nin the snow"));
        QVERIFY(!after.value("output").toString().isEmpty());
        f.canvas.setRunState("prompt", {{"state", "error"}, {"error", "boom"}});
        QCOMPARE(f.canvas.runError("prompt"), QString("boom"));
        QVERIFY(!f.edits.linkedText("join", "a").value("has").toBool());
    }

    void revealSelectsTheNodeAndBringsItIntoView() {
        Fixture f;
        QSignalSpy moved(&f.canvas, &CanvasModel::viewMoveRequested);
        f.canvas.reveal("prompt");
        QCOMPARE(f.canvas.selectedIds(), QStringList{"prompt"});
        QCOMPARE(moved.count(), 1);
        f.canvas.reveal("nowhere"); // nothing changes
        QCOMPARE(moved.count(), 1);
        QCOMPARE(f.canvas.selectedIds(), QStringList{"prompt"});
    }
};

QTEST_MAIN(TestWidgetEdit)
#include "test_widget_edit.moc"
