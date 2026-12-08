// Editing input values with the widgets in the real window (Main.qml, offscreen), with keys
// and clicks (spec 6.2, 3.2, 2.5, 12.4): every widget of 6.2 and the model picker, one undo
// step per edit, the inline error that keeps a bad value out, a linked input showing its
// source, Tab between fields, and the text-field focus rules that keep typed keys away from
// the commands.

#include <QClipboard>
#include <QQmlComponent>
#include <QPointingDevice>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QQuickStyle>
#include <QScopeGuard>
#include <QStyleHints>
#include <QUndoStack>

#include "canvas/widget_edit.h"
#include "engine/hash.h"
#include "engine/model_catalog.h"
#include "canvas_app.h"
#include "engine/skills.h"
#include "widget_fixture.h"
#include "../engine/fake_http.h"
#include "../engine/omarchy_fixture.h"
#include "../scroll_checks.h"
#include "../window_grab.h"
#include "../test_shard.h"

using namespace fugue;
using canvas_test::App;
using canvas_test::load;

namespace {

// The all-widgets node, a Text linked into a Text Concat; zoom 1, the world's origin at the
// window's top left.
const char *fixture = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "all": {"type": "io.example.widgets/all", "version": "1.0.0", "inputs": {"count": 7}},
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "join": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "prompt.text"}}}
  }},
  "layout": {"nodes": {"all": {"pos": [20, 20]}, "prompt": {"pos": [400, 20], "title": "Prompt"},
                       "join": {"pos": [400, 200]}},
             "view": {"center": [480, 340], "zoom": 1}}
})";

const char *promptGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "dyn": {"type": "fugue/dynamic-prompt", "version": "1.0.0", "inputs": {"template": "a photo of a {red|green|blue} {cat|dog|fox}"}},
    "tmpl": {"type": "fugue/text-template", "version": "1.0.0", "inputs": {"template": "{a}\n{b}"}}
  }},
  "layout": {"nodes": {"dyn": {"pos": [20, 20]}, "tmpl": {"pos": [420, 20]}},
             "view": {"center": [480, 340], "zoom": 1}}
})";

const char *styleGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "s": {"type": "fugue/style", "version": "1.0.0", "inputs": {"prompt": "a red fox in the snow"}},
    "b": {"type": "fugue/style-blend", "version": "1.0.0", "inputs": {"prompt": "two old friends on a bench", "style": "someones-own",
          "use": "Edit a photo", "description": "Repaint this photo as my own style.", "keep": "Keep the faces."}}
  }},
  "layout": {"nodes": {"s": {"pos": [20, 20], "size": [300, 0]}, "b": {"pos": [360, 20], "size": [300, 0]}},
             "view": {"center": [400, 300], "zoom": 1}}
})";

const char *skillGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {"w": {"type": "fugue/prompt-skill", "version": "1.0.0",
    "inputs": {"skill": "h3-image-edit", "description": "make the car pink"}}}},
  "layout": {"nodes": {"w": {"pos": [40, 40], "size": [320, 0]}}, "view": {"center": [450, 350], "zoom": 1}}
})";

// A Text Template whose template is unset (its default is two lines), and a second node with text inputs.
// A one-pixel picture for a node's thumbnail (an undecodable URL warns).
const char *kPixel = "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4//8/AAX+Av4N70a4AAAAAElFTkSuQmCC";

const char *unsetGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "tmpl": {"type": "fugue/text-template", "version": "1.0.0", "inputs": {}}
  }},
  "layout": {"nodes": {"tmpl": {"pos": [420, 20]}},
             "view": {"center": [480, 340], "zoom": 1}}
})";

struct WidgetApp : App {
    int quits = 0, fits = 0, searches = 0, runs = 0;
    explicit WidgetApp(const char *graph = fixture, const canvas_test::Look &look = {})
        : App(load(graph), widget_test::addWidgetType, look) {
        // Commands whose keys a field must keep: count them instead of acting.
        commands.setHandler("app.quit", [this] { ++quits; });
        commands.setHandler("view.fit", [this] { ++fits; });
        commands.setHandler("node.search", [this] { ++searches; });
        commands.setHandler("run.start", [this] { ++runs; });
        // The fixture's node type is a command node: allow its pack, as the trust question would.
        workflows.allowPendingTrust();
    }

    QQuickItem *widget(const QString &node, const QString &input) const {
        QList<QQuickItem *> todo{window->contentItem()};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "inputWidget" && at->property("nodeId").toString() == node
                && at->property("name").toString() == input)
                return at;
            todo << at->childItems();
        }
        return nullptr;
    }
    // A point in a widget, `share` of the way across, in window coordinates.
    QPoint in(const QString &node, const QString &input, qreal share = 0.5) const {
        QQuickItem *w = widget(node, input);
        if (!w)
            qFatal("no widget for %s.%s", qPrintable(node), qPrintable(input));
        return w->mapToScene(QPointF(w->width() * share, w->height() / 2)).toPoint();
    }
    QPoint atEnd(const QString &node, const QString &input) const {
        QQuickItem *w = widget(node, input);
        return w->mapToScene(QPointF(w->width() - 4, w->height() / 2)).toPoint();
    }
    void click(QPoint at) { QTest::mouseClick(window, Qt::LeftButton, {}, at); }
    void type(const QString &text) {
        for (const QChar c : text)
            QTest::keyClick(window, c.toLatin1());
    }

    QJsonValue stored(const QString &node, const QString &input) const {
        return model.document().graph.nodes.value(node).inputs.value(input).toJson();
    }
    int steps() const { return model.undoStack()->count(); }
    QQuickItem *focused() const { return window->activeFocusItem(); }
    bool typing() const { return commands.textFieldFocus(); }
    // A widget's menu or picker: they belong to the widget's pickers (WidgetPicker.qml).
    QObject *popup(const char *name) const {
        QList<QQuickItem *> todo{window->contentItem()};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "inputWidget")
                if (auto *pickers = at->property("pickers").value<QObject *>())
                    if (QObject *found = pickers->findChild<QObject *>(name))
                        return found;
            todo << at->childItems();
        }
        return nullptr;
    }
    bool menuOpen() const {
        QObject *menu = popup("widgetMenu");
        return menu && menu->property("opened").toBool();
    }
    QQuickItem *error() const { return canvas_test::item(window->contentItem(), "widgetError"); }
};

} // namespace

class TestCanvasWidgets : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void aSpinTakesTypedNumbersAndKeepsTheKeys() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "count"));
        QTRY_VERIFY(app.typing());
        // The field starts with the value, selected: typing replaces it.
        QCOMPARE(app.focused()->property("text").toString(), QString("7"));
        app.type("12");
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "count"), QJsonValue(12));
        QCOMPARE(app.steps(), 1);
        QTRY_VERIFY(!app.typing());

        // Up and Down step; the edit is one step however many keys it took.
        app.click(app.in("all", "count"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_Up);
        app.key(Qt::Key_Up);
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "count"), QJsonValue(13));
        QCOMPARE(app.steps(), 2);

        app.key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(app.stored("all", "count"), QJsonValue(12));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aBadValueShowsWhyAndIsNotWritten() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "count"));
        QTRY_VERIFY(app.typing());
        app.type("101");
        QTRY_VERIFY(app.error() && app.error()->isVisible());
        app.key(Qt::Key_Return); // refused: the field stays
        QVERIFY(app.typing());
        // 1 and 10 were valid as they were typed; 101 is not, so 10 stays.
        QCOMPARE(app.stored("all", "count"), QJsonValue(10));
        app.key(Qt::Key_Backspace);
        QCOMPARE(app.stored("all", "count"), QJsonValue(10));
        QTRY_VERIFY(!app.error()->isVisible());
        // Escape puts the value back and leaves no step.
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "count"), QJsonValue(7));
        QCOMPARE(app.steps(), 0);
        QVERIFY(!app.error() || !app.error()->isVisible());
    }

    // While a run is going Escape cancels it (12.4), but not from a field being typed into:
    // there Escape puts the value back (spin, line) or ends the edit (multiline).
    void escapeInAFieldDuringARunIsTheFields() {
        WidgetApp app;
        int cancels = 0;
        app.commands.setHandler("run.cancel", [&cancels] { ++cancels; });
        app.commands.setContextActive("run", true);
        QVERIFY(app.open());
        app.click(app.in("all", "count"));
        QTRY_VERIFY(app.typing());
        app.type("12");
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "count"), QJsonValue(7));
        QCOMPARE(cancels, 0);

        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.type("fox");
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "notes"), QJsonValue("fox"));
        QCOMPARE(cancels, 0);

        // On the canvas Escape is the run's again.
        app.key(Qt::Key_Escape);
        QCOMPARE(cancels, 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void spinChevronsStepAndADragScrubs() {
        WidgetApp app;
        QVERIFY(app.open());
        QTest::mouseMove(app.window, app.in("all", "count"));
        app.click(app.in("all", "count", 0.02));
        QCOMPARE(app.stored("all", "count"), QJsonValue(6));
        app.click(app.atEnd("all", "count"));
        app.click(app.atEnd("all", "count"));
        QCOMPARE(app.stored("all", "count"), QJsonValue(8));
        QCOMPARE(app.steps(), 3);
        QVERIFY(!app.typing());
        // A drag of 60 units to the right is ten steps, one undo step in all.
        const QPoint from = app.in("all", "count");
        app.drag(Qt::LeftButton, from, from + QPoint(60, 0));
        QCOMPARE(app.stored("all", "count"), QJsonValue(18));
        QCOMPARE(app.steps(), 4);
        QCOMPARE(app.model.position("all"), QPointF(20, 20)); // the node did not move
    }

    void aSliderFollowsADragAndTakesTypedValues() {
        WidgetApp app;
        QVERIFY(app.open());
        app.drag(Qt::LeftButton, app.in("all", "amount", 0.1), app.in("all", "amount", 0.8));
        QCOMPARE(app.stored("all", "amount"), QJsonValue(0.8));
        QCOMPARE(app.steps(), 1);
        // A click with no drag types. "." would fit the view, and does not here.
        app.click(app.in("all", "amount"));
        QTRY_VERIFY(app.typing());
        const QPointF pan = app.pan();
        app.type("0.35");
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "amount"), QJsonValue(0.35));
        QCOMPARE(app.fits, 0);
        QCOMPARE(app.pan(), pan);
    }

    void aLineFieldOwnsBareKeysAndBackspace() {
        WidgetApp app;
        QVERIFY(app.open());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.screen(60, 30)); // select the node
        QCOMPARE(app.model.selectedIds(), QStringList{"all"});
        app.click(app.in("all", "name"));
        QTRY_VERIFY(app.typing());
        app.type("quilt.");
        app.key(Qt::Key_Backspace);
        app.key(Qt::Key_Tab); // to the next field, not node search
        QCOMPARE(app.stored("all", "name"), QJsonValue("quilt"));
        QCOMPARE(app.quits, 0);
        QCOMPARE(app.fits, 0);
        QCOMPARE(app.searches, 0);
        QVERIFY(app.model.document().graph.nodes.contains("all")); // Backspace did not delete it
        // Tab went to the next typed field (notes), Shift+Tab comes back.
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetArea"));
        app.key(Qt::Key_Tab, Qt::ShiftModifier);
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetInput"));
        QCOMPARE(app.focused()->property("text").toString(), QString("quilt"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.steps(), 1);
        // Without a field, the same keys are commands again.
        app.key(Qt::Key_Period);
        QCOMPARE(app.fits, 1);
    }

    // A wheel over an open multiline field scrolls its text while there is more to read;
    // anywhere else, or with nothing to scroll, it is the canvas's (zoom, in the legacy preset).
    void aWheelOverAnOpenMultilineFieldScrollsItOtherwiseZooms() {
        WidgetApp app;
        QVERIFY(app.open());
        auto wheelAt = [&](QPoint at) {
            QWheelEvent event(at, app.window->mapToGlobal(at), {}, QPoint(0, -120), Qt::NoButton, {},
                              Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(app.window, &event);
        };
        app.click(app.in("all", "notes"));
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetArea"));
        QQuickItem *flick = app.focused()->parentItem()->parentItem();
        // Short text: nothing to scroll, so the wheel zooms the canvas.
        app.type("one");
        wheelAt(app.focused()->mapToScene(QPointF(20, 10)).toPoint());
        QVERIFY2(app.zoom() < 1.0, qPrintable(QString::number(app.zoom())));
        const qreal zoom = app.zoom();
        // Long text: the wheel scrolls the field and the zoom stays.
        for (int i = 0; i < 40; ++i)
            app.key(Qt::Key_Return);
        QTRY_VERIFY(flick->property("contentHeight").toReal() > flick->height());
        flick->setProperty("contentY", 0);
        wheelAt(app.focused()->mapToScene(QPointF(20, 10)).toPoint());
        QTRY_VERIFY2(flick->property("contentY").toReal() > 0, "the field did not scroll");
        QCOMPARE(app.zoom(), zoom);
    }

    // An open multiline field whose text overflows, resized (its node or panel narrows and widens): the scroll bar's room follows
    // without a binding loop on the text's width (it warned at a width where the text came to overflow).
    void anOverflowingMultilineFieldResizesWithoutABindingLoop() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "notes"));
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetArea"));
        QQuickItem *edit = app.focused();
        edit->setProperty("text", QString("word ").repeated(200));
        QTRY_VERIFY(edit->property("gutter").toReal() > 0);
        QQuickItem *host = app.widget("all", "notes");
        for (int w = 300; w >= 10; --w) {
            host->setWidth(w);
            QCoreApplication::processEvents();
        }
        host->setWidth(300);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        QTRY_VERIFY(edit->property("gutter").toReal() > 0); // still overflowing: the bar keeps its room
    }

    void aMultilineFieldTakesNewLinesUntilFocusLeaves() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "notes"));
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetArea"));
        QVERIFY(app.typing());
        app.type("a fox");
        app.key(Qt::Key_Return);
        app.type("in snow");
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow")); // in the document as typed
        app.click(app.screen(700, 600)); // empty canvas
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow"));
        QCOMPARE(app.steps(), 1);
        // The face shows every line (#715: it showed only the first, though the row was sized for them all).
        QTRY_COMPARE(canvas_test::item(app.widget("all", "notes"), "widgetValue")->property("text").toString(),
                     QString("a fox\nin snow"));
        // Escape keeps the text too: a prompt is never lost to a key.
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_End, Qt::ControlModifier);
        app.type("!");
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow!"));
        QCOMPARE(app.steps(), 2);
    }

    // #715: a click puts the caret where it landed, so fixing one word does not replace the whole prompt.
    void aClickInAMultilineFieldPutsTheCaretWhereItLanded() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.type("hello world");
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QQuickItem *label = canvas_test::item(app.widget("all", "notes"), "widgetValue");
        QVERIFY(label);
        // Where "world" starts on the resting label.
        const qreal start = QFontMetricsF(label->property("font").value<QFont>()).horizontalAdvance("hello ");
        app.click(label->mapToScene(QPointF(start + 1, 8)).toPoint());
        QTRY_VERIFY(app.typing());
        app.type("X");
        QCOMPARE(app.stored("all", "notes"), QJsonValue("hello Xworld")); // nothing was selected
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "notes"), QJsonValue("hello Xworld"));
        QCOMPARE(app.steps(), 2); // one step per visit, as before
        // Tab into the field: the caret is at the end.
        app.click(app.in("all", "name"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_Tab);
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetArea"));
        app.type("!");
        QCOMPARE(app.stored("all", "notes"), QJsonValue("hello Xworld!"));
    }

    // #715 finding 8: Ctrl+Enter is Run from inside an open multiline field, not a new line.
    void controlEnterInAnOpenMultilineFieldRuns() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.type("a fox");
        app.key(Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(app.runs, 1);
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox")); // no new line
        QVERIFY(app.typing()); // the field stays open, as the form's does
    }


    // #715 slice 3: the text window, opened from the expand button and Alt+T, edits the input as one undo step and keeps the canvas live.
    void theTextWindowEditsTheInputFromTheButtonAndFromAltT() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        // The button shows on hover and not before.
        QTest::mouseMove(app.window, app.screen(700, 600)); // from elsewhere, so the move is a hover whatever the last test left
        QTest::mouseMove(app.window, app.in("all", "notes"));
        QTRY_VERIFY(canvas_test::item(app.widget("all", "notes"), "widgetExpand"));
        QQuickItem *button = canvas_test::item(app.widget("all", "notes"), "widgetExpand");
        QTRY_VERIFY(button->isVisible());
        app.click(button->mapToScene(QPointF(12, 12)).toPoint());
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        QVERIFY(app.typing()); // it is a text field: bare keys are its own
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Notes"));
        app.type("a fox");
        app.key(Qt::Key_Return);
        app.type("in snow");
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow")); // in the document as typed
        QCOMPARE(dialogItem("textCounts")->property("text").toString(), QString("13 characters · 4 words · 2 lines"));
        // Ctrl+Enter runs and leaves the window open.
        app.key(Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(app.runs, 1);
        QVERIFY(dialogItem("textArea")->hasActiveFocus());
        // Shift+Tab goes to the node's other text input (Name, a line), Tab back; the title follows. Past the last input Tab reaches
        // the window's buttons, and Tab from the button is the window's, not node search.
        app.key(Qt::Key_Tab, Qt::ShiftModifier);
        QTRY_COMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Name"));
        // A line input takes no Enter: no line break gets into it.
        app.key(Qt::Key_Return);
        QVERIFY(!dialogItem("textArea")->property("text").toString().contains('\n'));
        app.key(Qt::Key_Tab);
        QTRY_COMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Notes"));
        QCOMPARE(app.steps(), 1); // Name was not changed
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(!dialogItem("textArea")->hasActiveFocus());
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Notes"));
        // On a button no text field holds the keys, but the window does: the canvas behind gets none of them.
        app.model.select({"all"});
        app.key(Qt::Key_Delete);
        app.key(Qt::Key_Q);
        app.key(Qt::Key_Period);
        QVERIFY(app.model.document().graph.nodes.contains("all"));
        QCOMPARE(app.quits, 0);
        QCOMPARE(app.fits, 0);
        app.key(Qt::Key_Tab);
        QCOMPARE(app.searches, 0);
        QTRY_VERIFY(dialogItem("textArea")->hasActiveFocus());
        app.key(Qt::Key_Tab, Qt::ShiftModifier); // Notes is not the first: back to Name
        QTRY_COMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Name"));
        app.key(Qt::Key_Tab, Qt::ShiftModifier); // before the first: the buttons
        QTRY_VERIFY(!dialogItem("textArea")->hasActiveFocus());
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(dialogItem("textArea")->hasActiveFocus());
        app.key(Qt::Key_Tab);
        QTRY_COMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Notes"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!dialogItem("textArea"));
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow")); // Escape keeps the text
        QCOMPARE(app.steps(), 1);                                           // one visit, one step
        app.model.undoStack()->undo();
        QCOMPARE(app.stored("all", "notes"), QJsonValue(QJsonValue::Undefined)); // back to unset
        app.model.undoStack()->redo();
        // Alt+T on the selected node opens it on the first multiline input; the canvas behind stays usable.
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("a fox\nin snow"));
        app.key(Qt::Key_End, Qt::ControlModifier);
        app.type("!");
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow!"));
        app.click(app.screen(700, 600)); // the canvas takes the click: the window stays up
        QVERIFY(dialogItem("textArea"));
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier); // and Alt+T brings the typing back into it
        QTRY_VERIFY(dialogItem("textArea")->hasActiveFocus());
        app.type("?");
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox\nin snow!?"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!dialogItem("textArea"));
        QCOMPARE(app.steps(), 3); // the first visit, then each of the two typed in the second (the click ended the first's session)
    }

    // #715: a linked input shows the source's last text, read-only, and Go to source selects the source.
    void aLinkedInputInTheTextWindowIsReadOnlyAndGoesToItsSource() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({"join"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        QVERIFY(dialogItem("textArea")->property("readOnly").toBool());
        QVERIFY(dialogItem("textLinkNote")->property("text").toString().contains("has not made any text yet"));
        app.model.setRunState("prompt", {{"state", "cached"}, {"texts", QVariantMap{{"text", "a red fox"}}}});
        QTRY_COMPARE(dialogItem("textArea")->property("text").toString(), QString("a red fox"));
        app.type("x"); // read-only: nothing is typed
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("a red fox"));
        QCOMPARE(app.steps(), 0);
        QQuickItem *go = dialogItem("textGoToSource");
        QVERIFY(go);
        app.click(go->mapToScene(QPointF(go->width() / 2, go->height() / 2)).toPoint());
        QTRY_COMPARE(app.model.selectedIds(), QStringList{"prompt"});
        QVERIFY(dialogItem("textArea")); // the window stays
        app.key(Qt::Key_Escape);
    }

    // #715 slice 4: the manifest's `syntax` colours a prompt in the text window and in the inline editor, and the window's footer names the
    // first problem with its line.
    void aPromptIsColouredByItsSyntaxAndTheWindowNamesTheFirstProblem() {
        WidgetApp app(promptGraph);
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({"dyn"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        // Opening writes nothing: the highlighter's formatting reports the text as changed, and that is not typing.
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("a photo of a {red|green|blue} {cat|dog|fox}"));
        QCOMPARE(app.stored("dyn", "template"), QJsonValue("a photo of a {red|green|blue} {cat|dog|fox}"));
        QCOMPARE(app.steps(), 0);
        QObject *highlight = app.window->findChild<QObject *>("textHighlight");
        QVERIFY(highlight);
        QCOMPARE(highlight->property("syntax").toString(), QString("dynamic-prompt"));
        QVERIFY(!dialogItem("textProblem")->isVisible());
        app.type("{"); // an open brace at the end of the template
        QTRY_VERIFY(dialogItem("textProblem")->isVisible());
        QVERIFY2(dialogItem("textProblem")->property("text").toString().contains("The { is never closed (line 1, column "),
                 qPrintable(dialogItem("textProblem")->property("text").toString()));
        app.key(Qt::Key_Backspace);
        QTRY_VERIFY(!dialogItem("textProblem")->isVisible());
        // Tab to the next text input: a template with its own syntax; the seed is no text input.
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!dialogItem("textArea"));
        app.model.select({"tmpl"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_COMPARE(app.window->findChild<QObject *>("textHighlight")->property("syntax").toString(), QString("template"));
        app.key(Qt::Key_End, Qt::ControlModifier);
        app.type("{z}");
        QTRY_VERIFY2(dialogItem("textProblem")->property("text").toString().contains("unknown placeholder {z} (line 2, column "),
                     qPrintable(dialogItem("textProblem")->property("text").toString()));
        app.key(Qt::Key_Tab); // a: its syntax is none
        QTRY_COMPARE(app.window->findChild<QObject *>("textHighlight")->property("syntax").toString(), QString());
        QVERIFY(!dialogItem("textProblem")->isVisible());
        app.key(Qt::Key_Escape);
    }

    void theInlineEditorColoursAPromptToo() {
        WidgetApp app(promptGraph);
        QVERIFY(app.open());
        app.click(app.in("dyn", "template"));
        QTRY_VERIFY(app.typing());
        QObject *highlight = app.widget("dyn", "template")->findChild<QObject *>("widgetHighlight");
        QVERIFY(highlight);
        QCOMPARE(highlight->property("syntax").toString(), QString("dynamic-prompt"));
        app.key(Qt::Key_Escape);
        // A field of an input with no syntax has the highlighter with none.
        QTRY_VERIFY(!app.typing());
        app.click(app.in("tmpl", "a"));
        QTRY_VERIFY(app.typing());
        QCOMPARE(app.widget("tmpl", "a")->findChild<QObject *>("widgetHighlight")->property("syntax").toString(), QString());
        app.key(Qt::Key_Escape);
    }

    // #715 review: a text result is the output the card's excerpt shows, not the first text output in the card's order.
    void aTextResultIsTheOutputTheExcerptShows() {
        WidgetApp app(R"({"fugue": 1, "graph": {"nodes": {"song": {"type": "fugue/describe-song", "version": "1.0.0", "inputs": {}}}},
                         "layout": {"nodes": {"song": {"pos": [20, 20]}}, "view": {"center": [480, 340], "zoom": 1}}})");
        QVERIFY(app.open());
        app.model.setRunState("song", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.3}, {"thumbnailText", "la la la la la"},
                                       {"textKey", "lyrics"}, {"texts", QVariantMap{{"caption", "a calm tune"}, {"lyrics", "la la la la la"}}}});
        const QVariantMap result = app.model.resultText("song");
        QVERIFY(result.value("has").toBool());
        QCOMPARE(result.value("output").toString(), QString("lyrics"));
        QCOMPARE(result.value("text").toString(), QString("la la la la la"));
    }

    // #715 review: an unset multiline input starts its editor from the whole default, not the first line the card's face shows.
    void anUnsetMultilineStartsItsEditorFromTheWholeDefault() {
        WidgetApp app(unsetGraph);
        QVERIFY(app.open());
        app.click(app.in("tmpl", "template"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_End, Qt::ControlModifier);
        app.type("z");
        QCOMPARE(app.stored("tmpl", "template"), QJsonValue("{a}\n{b}z"));
    }

    // #715 review: a press on a line of the resting text puts the caret on that line, in both node styles (the editor has the resting
    // text's font and its 16 px lines).
    void aClickOnALaterLineOfTheRestingTextLandsOnThatLine() {
        for (const char *style : {"flat", "compact"}) {
            WidgetApp app(fixture, canvas_test::Look{"catppuccin", 8, style});
            QVERIFY(app.open());
            app.click(app.in("all", "notes"));
            QTRY_VERIFY(app.typing());
            app.type("l1");
            for (const char *line : {"l2", "l3", "l4", "l5"}) {
                app.key(Qt::Key_Return);
                app.type(line);
            }
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!app.typing());
            QQuickItem *label = canvas_test::item(app.widget("all", "notes"), "widgetValue");
            QVERIFY(label);
            QTRY_COMPARE(label->property("text").toString(), QString("l1\nl2\nl3\nl4\nl5"));
            app.click(label->mapToScene(QPointF(1, 3 * 16 + 8)).toPoint()); // the middle of the 4th line, at its start
            QTRY_VERIFY2(app.typing(), style);
            app.type("X");
            QCOMPARE(app.stored("all", "notes"), QJsonValue("l1\nl2\nl3\nXl4\nl5")) ;
            app.key(Qt::Key_Escape);
        }
    }

    // #715 review: Alt+T from an inline field is for that field, not for the selected node.
    void altTFromAnInlineFieldOpensThatField() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({"prompt"});
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Notes"));
        app.key(Qt::Key_Escape);
    }

    // #715 review: the window is the Graph's: it closes with the Graph, and Alt+T opens nothing on a Graph that is not shown.
    void theTextWindowGoesWithAHiddenGraph() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        QQuickItem *canvas = canvas_test::item(app.window->contentItem(), "canvas");
        QVERIFY(canvas);
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        canvas->setVisible(false);
        QTRY_VERIFY(!dialogItem("textArea"));
        app.key(Qt::Key_T, Qt::AltModifier);
        QTest::qWait(50);
        QVERIFY(!dialogItem("textArea"));
        canvas->setVisible(true);
    }

    // #715 review: moving the open window to another node ends the first visit's undo step first.
    void movingTheTextWindowToAnotherNodeEndsTheFirstVisit() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        app.type("a fox");
        QCOMPARE(app.steps(), 0); // the visit's step is still open
        app.model.select({"prompt"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_COMPARE(dialogItem("textTitle")->property("text").toString(), QString("Prompt · Text"));
        QCOMPARE(app.steps(), 1);
        QCOMPARE(app.stored("all", "notes"), QJsonValue("a fox"));
        app.key(Qt::Key_Escape);
    }

    // #715 review: a real paste of text with a break into a line input is one undo step with its fix, and Ctrl+Z does not loop.
    void aPasteWithABreakIntoALineInputIsOneUndoStep() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        app.key(Qt::Key_Tab, Qt::ShiftModifier); // Name, a line: "fugue"
        QTRY_COMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Name"));
        QGuiApplication::clipboard()->setText("p\nq");
        app.key(Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE(dialogItem("textArea")->property("text").toString(), QString("fuguep q"));
        QCOMPARE(app.stored("all", "name"), QJsonValue("fuguep q")); // in the document without the break too
        app.key(Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(dialogItem("textArea")->property("text").toString(), QString("fugue"));
        QTest::qWait(50);
        QCOMPARE(dialogItem("textArea")->property("text").toString(), QString("fugue")); // it stays
        app.key(Qt::Key_Escape);
    }

    // #715 review: Alt+T from a focused inline field needs no selection.
    void altTFromAnInlineFieldNeedsNoSelection() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({});
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("All widgets · Notes"));
        app.key(Qt::Key_Escape);
    }

    // #715 review: only the shown node's rows (and its link's source) refresh the window; another node's run does not.
    void theTextWindowIgnoresOtherNodesRuns() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        QObject *dialog = app.window->findChild<QObject *>("textDialog");
        QVERIFY(dialog);
        const int stamp = dialog->property("stamp").toInt();
        app.model.setRunState("prompt", {{"state", "cached"}, {"texts", QVariantMap{{"text", "x"}}}});
        QTest::qWait(30);
        QCOMPARE(dialog->property("stamp").toInt(), stamp);
        app.model.setRunState("all", {{"state", "error"}, {"error", "boom"}});
        QTRY_VERIFY(dialog->property("stamp").toInt() > stamp);
        app.key(Qt::Key_Escape);
    }

    // #715 review: a brace key and Tab in one batch leave no text of the closed editor in the next field's preview.
    void aKeyAndTabInOneBatchPreviewsNothingIntoTheNextField() {
        WidgetApp app(promptGraph);
        QVERIFY(app.open());
        app.click(app.in("tmpl", "template"));
        QTRY_VERIFY(app.typing());
        app.type("{");
        app.key(Qt::Key_Tab);
        QTRY_COMPARE(app.focused()->objectName(), QString("widgetArea"));
        QTest::qWait(50);
        QVERIFY(!app.error() || !app.error()->isVisible());
        app.key(Qt::Key_Escape);
    }

    // FUGUE_SHOT_DIR=<folder> (#715 slice 4): a Dynamic Prompt in the text window with an unclosed brace, dark and light. Pictures only.
    void aHighlightedPromptLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        for (const char *theme : {"catppuccin", "catppuccin-latte", "ethereal"}) {
            WidgetApp app(promptGraph, canvas_test::Look{theme, 8, "compact"});
            QVERIFY(app.open());
            app.window->resize(1000, 700);
            app.model.select({"dyn"});
            app.key(Qt::Key_T, Qt::AltModifier);
            const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
            QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
            app.key(Qt::Key_A, Qt::ControlModifier);
            app.type("# a portrait, one of each");
            app.key(Qt::Key_Return);
            app.type("{0.5::a red|2::a blue} fox in {2$$ and $$snow|mist|rain}, ${mood=calm} ${mood} light");
            app.key(Qt::Key_Return);
            app.type("__styles/ink__, \\{escaped\\}, {1-2$$a|b|{c|d}}");
            app.key(Qt::Key_Return);
            app.type("__wild__ and a stray } here");
            QTRY_VERIFY(dialogItem("textProblem")->isVisible());
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/prompt-highlight-%2.png").arg(out, theme)));
        }
    }

    // #715 slice 5: a double-click on a node's text result (the excerpt that stands where a picture would) opens the whole text,
    // read-only, in the text window, as a double-click on a picture opens its large view.
    void aDoubleClickOnATextResultOpensItReadOnly() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        const QString whole = "a red fox\nin the snow at dawn, soft light, detailed fur";
        app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.3},
                                         {"thumbnailText", "a red fox\nin the snow at dawn, soft li\u2026"}, {"texts", QVariantMap{{"text", whole}}}});
        QRectF excerpt;
        for (int row = 0; row < app.model.nodes()->rowCount(); ++row)
            if (app.model.nodes()->data(app.model.nodes()->index(row, 0), NodeList::NodeId).toString() == "prompt")
                excerpt = app.model.nodes()->data(app.model.nodes()->index(row, 0), NodeList::ThumbnailRect).toRectF().translated(app.model.position("prompt"));
        QVERIFY(!excerpt.isEmpty());
        // A single click only selects.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.screen(excerpt.center().x(), excerpt.center().y()));
        QVERIFY(!dialogItem("textArea"));
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(excerpt.center().x(), excerpt.center().y()));
        QTRY_VERIFY(dialogItem("textArea"));
        QCOMPARE(dialogItem("textArea")->property("text").toString(), whole);
        QVERIFY(dialogItem("textArea")->property("readOnly").toBool());
        QCOMPARE(dialogItem("textTitle")->property("text").toString(), QString("Prompt · Text"));
        QVERIFY(!dialogItem("textLinkLine")->isVisible()); // a result is not a link
        QCOMPARE(dialogItem("textCounts")->property("text").toString(), QString("55 characters · 12 words · 2 lines"));
        app.type("x"); // nothing is typed into a result
        QCOMPARE(dialogItem("textArea")->property("text").toString(), whole);
        QCOMPARE(app.steps(), 0);
        QCOMPARE(app.stored("prompt", "text"), QJsonValue("a red fox"));
        // A new run's text shows in the window.
        app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.3},
                                         {"thumbnailText", "a blue fox"}, {"texts", QVariantMap{{"text", "a blue fox"}}}});
        QTRY_COMPARE(dialogItem("textArea")->property("text").toString(), QString("a blue fox"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!dialogItem("textArea"));
        QCOMPARE(app.steps(), 0);
        // A picture node's double-click is not changed by it: a node with no text result opens nothing here.
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(excerpt.left() - 40, excerpt.center().y()));
        QVERIFY(!dialogItem("textArea"));
    }

    // A text result too long for its slot scrolls there, with a small bar made only then: the node keeps its size, the wheel over the
    // text scrolls it while the node is selected (as a 3D view's, #437) and is the canvas's otherwise, and a press, a drag and a
    // double-click on the words are the node's as before. The thumb drags either way.
    void aLongTextResultScrollsInItsNode() {
        WidgetApp app;
        QVERIFY(app.open());
        const auto node = [&] { return canvas_test::item(app.window->contentItem(), "node-prompt"); };
        const auto scroller = [&] { return canvas_test::item(node(), "textScroller"); };
        const auto role = [&](int what) {
            for (int row = 0; row < app.model.nodes()->rowCount(); ++row)
                if (app.model.nodes()->data(app.model.nodes()->index(row, 0), NodeList::NodeId).toString() == "prompt")
                    return app.model.nodes()->data(app.model.nodes()->index(row, 0), what);
            return QVariant();
        };
        QStringList lines;
        for (int i = 1; i <= 40; ++i)
            lines << QString("line %1 of a long answer").arg(i);
        const QString whole = lines.join('\n');
        const auto show = [&](const QString &text, bool dim = false) {
            app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.5}, {"thumbnailText", text},
                                             {"thumbnailDim", dim}, {"texts", QVariantMap{{"text", text}}}});
        };
        show("No result yet", true);
        const qreal height = role(NodeList::Height).toReal();
        QTest::qWait(50);
        QVERIFY(!scroller()); // a text that fits has no bar and no item for one

        show(whole);
        QCOMPARE(role(NodeList::Height).toReal(), height);
        QTRY_VERIFY(scroller() && scroll_checks::barOf(scroller()) && scroll_checks::barOf(scroller())->isVisible());
        const auto y = [&] { return scroller()->property("contentY").toDouble(); };
        const auto words = [&] {
            const QRectF slot = role(NodeList::ThumbnailRect).toRectF().translated(app.model.position("prompt"));
            return app.screen(slot.center().x(), slot.center().y());
        };
        // Not selected: the wheel and a two-finger pan are the canvas's, as if the text were not there, and the thumb still drags.
        const auto twoFingers = [&](QPoint at) {
            QWheelEvent event(at, app.window->mapToGlobal(at), {0, -30}, {0, -60}, Qt::NoButton, Qt::NoModifier, Qt::ScrollUpdate, false);
            QGuiApplication::sendEvent(app.window, &event);
        };
        QVERIFY(app.model.selectedIds().isEmpty());
        const qreal still = app.zoom();
        scroll_checks::wheelAt(app.window, words(), -120);
        QTRY_VERIFY(app.zoom() < still);
        const QPointF beforePan = app.pan();
        twoFingers(words());
        QTRY_VERIFY(app.pan() != beforePan);
        QCOMPARE(y(), 0.0);
        scroll_checks::dragThumb(app.window, scroll_checks::barOf(scroller()), 200);
        QTRY_VERIFY(y() > 0);
        scroller()->setProperty("contentY", 0.0);

        app.model.select({"prompt"});
        const qreal zoom = app.zoom();
        const QPointF pan = app.pan();
        twoFingers(words());
        QTRY_VERIFY(y() > 0);
        QCOMPARE(app.pan(), pan);
        scroller()->setProperty("contentY", 0.0);
        scroll_checks::wheelAt(app.window, words(), -120);
        QTRY_VERIFY(y() > 0);
        QCOMPARE(app.zoom(), zoom);
        QCOMPARE(app.pan(), pan);
        const qreal after = y();
        scroll_checks::waylandWheelAt(app.window, words(), -1);
        QTRY_VERIFY(y() > after);
        QCOMPARE(app.zoom(), zoom);
        // Ctrl+wheel is the canvas's zoom, over the words too.
        const qreal held = y();
        QWheelEvent zoomIn(words(), app.window->mapToGlobal(words()), {}, {0, 120}, Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QGuiApplication::sendEvent(app.window, &zoomIn);
        QTRY_VERIFY(app.zoom() > zoom);
        QCOMPARE(y(), held);
        // Off the words the plain wheel is the canvas's.
        const qreal zoomed = app.zoom();
        scroll_checks::wheelAt(app.window, app.at(5, 5), -120);
        QTRY_VERIFY(app.zoom() < zoomed);

        // The same text shown again keeps its place.
        const qreal kept = y();
        show(whole);
        QTest::qWait(30);
        QCOMPARE(y(), kept);
        // A taller node: a text that now fits loses the bar, and one that is still cut stays within its end.
        const auto tall = [&](const QString &text) {
            app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 1.0}, {"thumbnailText", text},
                                             {"texts", QVariantMap{{"text", text}}}});
        };
        const QString eight = lines.mid(0, 8).join('\n');
        show(eight);
        QTRY_VERIFY(scroller());
        tall(eight);
        QTRY_VERIFY(!scroller());
        show(whole);
        QTRY_VERIFY(scroller());
        scroll_checks::wheelAt(app.window, words(), -120 * 40);
        QTRY_VERIFY(y() > 0);
        tall(whole);
        QTRY_VERIFY(y() <= scroller()->property("contentHeight").toDouble() - scroller()->height() + 0.5);
        show(whole);
        scroll_checks::wheelAt(app.window, words(), -120);
        QTRY_VERIFY(y() > 0);

        // The thumb drags, and neither the node nor the canvas moves with it.
        const QPointF stood = app.model.position("prompt");
        const QPointF panned = app.pan();
        const qreal from = y();
        scroll_checks::dragThumb(app.window, scroll_checks::barOf(scroller()), -200);
        QTRY_VERIFY(y() < from);
        QCOMPARE(app.model.position("prompt"), stood);
        QCOMPARE(app.pan(), panned);

        // A double-click on the words opens the whole result, as before.
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, words());
        QTRY_VERIFY(canvas_test::item(app.window->contentItem(), "textArea"));
        QCOMPARE(canvas_test::item(app.window->contentItem(), "textArea")->property("text").toString(), whole);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!canvas_test::item(app.window->contentItem(), "textArea"));
        // A drag on the words moves the node, as before.
        QTest::qWait(QGuiApplication::styleHints()->mouseDoubleClickInterval() + 20);
        app.drag(Qt::LeftButton, words(), words() + QPoint(60, 40));
        QTRY_VERIFY(app.model.position("prompt") != stood);

        // Over a lower card (a number field under the words) a press and a drag stay the words' node's, and the wheel still scrolls them.
        const QRectF row = app.model.inputRowRect("all", "count");
        const QRectF slot = role(NodeList::ThumbnailRect).toRectF().translated(app.model.position("prompt"));
        app.model.select({"prompt"});
        app.model.beginMove("prompt");
        app.model.moveBy(row.center().x() - slot.center().x(), row.center().y() - slot.center().y());
        app.model.endMove();
        QTRY_VERIFY(app.model.cardUnderAt(row.center().x(), row.center().y()));
        const QPointF over = app.model.position("prompt");
        const qreal top = y();
        const qreal unmoved = app.zoom();
        scroll_checks::wheelAt(app.window, words(), 120);
        QTRY_VERIFY(y() < top || top == 0);
        scroll_checks::wheelAt(app.window, words(), -120);
        QTRY_VERIFY(y() > 0);
        QCOMPARE(app.zoom(), unmoved);
        QTest::qWait(QGuiApplication::styleHints()->mouseDoubleClickInterval() + 20);
        app.drag(Qt::LeftButton, words(), words() + QPoint(40, 0));
        QTRY_VERIFY(app.model.position("prompt") != over);
        QCOMPARE(app.stored("all", "count"), QJsonValue(7));

        // A new result starts at its top; one that fits has no bar, and the wheel over it zooms.
        scroll_checks::wheelAt(app.window, words(), -120);
        QTRY_VERIFY(y() > 0);
        show(whole + "\nand a last line");
        QTRY_COMPARE(y(), 0.0);
        show("a cat");
        QTRY_VERIFY(!scroller());
        const qreal fitted = app.zoom();
        scroll_checks::wheelAt(app.window, words(), -120);
        QTRY_VERIFY(app.zoom() < fitted);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A wheel never scrolls a text that another card covers, over that card's fields and buttons either (there the cover over the
    // nodes is not active): only the card on top at the point may, and only while it is selected.
    void aWheelNeverScrollsATextUnderAnotherCard() {
        WidgetApp app;
        QVERIFY(app.open());
        QStringList lines;
        for (int i = 1; i <= 40; ++i)
            lines << QString("line %1 of a long answer").arg(i);
        app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.5},
                                         {"thumbnailText", lines.join('\n')}});
        const auto scroller = [&] {
            return canvas_test::item(canvas_test::item(app.window->contentItem(), "node-prompt"), "textScroller");
        };
        QTRY_VERIFY(scroller() && scroll_checks::barOf(scroller()) && scroll_checks::barOf(scroller())->isVisible());
        const auto y = [&] { return scroller()->property("contentY").toDouble(); };
        const QPoint words = scroll_checks::centerOf(scroller());
        const auto world = [&](QPoint at) { return QPointF(at - app.screen(0, 0)) / app.zoom(); };
        const QPointF slot = world(words);
        const QPointF view = app.pan();

        for (const char *input : {"name", "count", "flag"}) {
            // The other card comes over the words, with this field of it on them; the text's node stays the selected one.
            app.model.select({"prompt"});
            const QPointF by = slot - world(app.in("all", input));
            app.model.beginMove("all");
            app.model.moveBy(by.x(), by.y());
            app.model.endMove();
            QTRY_VERIFY((app.in("all", input) - words).manhattanLength() <= 2);
            QCOMPARE(app.model.nodeAt(slot.x(), slot.y()), QStringLiteral("all"));
            QCOMPARE(app.model.selectedIds(), QStringList{"prompt"});
            for (const bool both : {false, true}) {
                if (both) // the covering card selected too, still on top
                    app.model.select({"prompt", "all"});
                scroll_checks::wheelAt(app.window, words, -120);
                scroll_checks::waylandWheelAt(app.window, words, -1);
                QTest::qWait(30);
                QVERIFY2(y() == 0, input);
                // The canvas took the wheel and zoomed: back to the same view for the next one.
                app.model.select({"prompt"});
                app.world->setScale(1);
                app.world->setPosition(view);
            }
        }
        // Where nothing covers them any more, they scroll.
        app.model.beginMove("all");
        app.model.moveBy(-600, 0);
        app.model.endMove();
        scroll_checks::wheelAt(app.window, words, -120);
        QTRY_VERIFY(y() > 0);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #929, #922: what a card shows takes the pointer only where the card is drawn on top, the same rule for the press, the wheel, the
    // pinch and the hover. A stand-in for a viewer of the card (a pinch, a wheel handler, a tap) under another card gets none of it,
    // and everything where nothing covers it.
    void aCoveredCardShowsNothingThatTakesThePointer() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *card = canvas_test::item(app.window->contentItem(), "node-prompt");
        QVERIFY(card);
        QQmlComponent component(&app.engine);
        component.setData(R"(import QtQuick
import "qrc:/canvas" as C
Item {
    id: stand
    required property var host
    property int wheels: 0
    property bool pinching: false
    containmentMask: C.CardTopMask { item: stand; card: stand.host }
    WheelHandler { acceptedDevices: PointerDevice.AllDevices; onWheel: ++stand.wheels }
    PinchHandler { target: null; onActiveChanged: if (active) stand.pinching = true; onActiveScaleChanged: stand.pinching = true; onCentroidChanged: stand.pinching = true }
})", {});
        std::unique_ptr<QObject> made(component.createWithInitialProperties({{"host", QVariant::fromValue(card)}}));
        auto *stand = qobject_cast<QQuickItem *>(made.get());
        QVERIFY2(stand, qPrintable(component.errorString()));
        stand->setParentItem(card);
        stand->setSize(card->size());

        const QPoint words = scroll_checks::centerOf(card);
        const QPointF slot = QPointF(words - app.screen(0, 0)) / app.zoom();
        QVERIFY(app.model.nodeAt(slot.x(), slot.y()) == QStringLiteral("prompt"));
        const QPointF local = card->mapFromScene(QPointF(words));
        QVERIFY(stand->contains(local));
        scroll_checks::wheelAt(app.window, words, -120);
        QTRY_COMPARE(stand->property("wheels").toInt(), 1);

        // Another card comes over the point: the stand-in is no longer met there, so it gets neither wheel nor pinch.
        const QPointF by = slot - QPointF(app.in("all", "name") - app.screen(0, 0)) / app.zoom();
        app.model.beginMove("all");
        app.model.moveBy(by.x(), by.y());
        app.model.endMove();
        QTRY_COMPARE(app.model.nodeAt(slot.x(), slot.y()), QStringLiteral("all"));
        QVERIFY(!stand->contains(local));
        scroll_checks::wheelAt(app.window, words, -120);
        QTest::qWait(30);
        QCOMPARE(stand->property("wheels").toInt(), 1);
        // Two fingers spreading apart on the point (a touch pinch: the same handler takes a touchpad's).
        const std::unique_ptr<QPointingDevice> screen(QTest::createTouchDevice());
        const auto pinch = [&] {
            QTest::touchEvent(app.window, screen.get()).press(0, words - QPoint(10, 0)).press(1, words + QPoint(10, 0));
            for (int i = 1; i <= 6; ++i)
                QTest::touchEvent(app.window, screen.get()).move(0, words - QPoint(10 + 6 * i, 0)).move(1, words + QPoint(10 + 6 * i, 0));
            QTest::touchEvent(app.window, screen.get()).release(0, words - QPoint(46, 0)).release(1, words + QPoint(46, 0));
        };
        pinch();
        QVERIFY(!stand->property("pinching").toBool());

        // Moved away again, it is met and takes the pointer as before.
        app.model.beginMove("all");
        app.model.moveBy(-600, 0);
        app.model.endMove();
        QTRY_VERIFY(stand->contains(local));
        pinch();
        QTRY_VERIFY(stand->property("pinching").toBool());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The magnifier's copy of a node keeps its own wheel (#74): its text scrolls there while the node is selected, only then.
    void theMagnifiersTextScrollsWhileSelected() {
        WidgetApp app;
        QVERIFY(app.open());
        QStringList lines;
        for (int i = 1; i <= 40; ++i)
            lines << QString("line %1 of a long answer").arg(i);
        app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.5},
                                         {"thumbnailText", lines.join('\n')}});
        app.world->setScale(0.3); // far out, where the magnifier opens
        const auto scroller = [&] {
            return canvas_test::item(canvas_test::item(app.window->contentItem(), "lensWorld"), "textScroller");
        };
        const auto y = [&] { return scroller() ? scroller()->property("contentY").toDouble() : -1.0; }; // -1: the magnifier is gone
        for (const bool selected : {true, false}) {
            app.model.select(selected ? QStringList{"prompt"} : QStringList{});
            QMetaObject::invokeMethod(app.canvas, "openLens", Q_ARG(QVariant, "prompt"));
            QTRY_VERIFY(scroller() && scroll_checks::barOf(scroller()) && scroll_checks::barOf(scroller())->isVisible());
            scroller()->setProperty("contentY", 0.0);
            QTest::qWait(50);
            const qreal zoom = app.zoom();
            scroll_checks::wheelAt(app.window, scroll_checks::centerOf(scroller()), -120);
            QTest::qWait(50);
            if (selected) {
                QVERIFY(y() > 0);
                QCOMPARE(app.zoom(), zoom);
            } else { // the canvas's wheel
                QVERIFY(app.zoom() < zoom);
            }
            QMetaObject::invokeMethod(app.canvas, "closeLens");
            app.world->setScale(0.3);
        }
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<folder> (#715 slice 5): a text result's window, read-only. Picture only.
    void aTextResultWindowLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        WidgetApp app;
        QVERIFY(app.open());
        app.window->resize(1000, 640);
        app.model.setRunState("prompt", {{"state", "cached"}, {"thumbnail", kPixel}, {"thumbnailAspect", 0.3},
                                         {"thumbnailText", "a red fox in the snow at dawn, soft light, detailed fur, shallow dep\u2026"},
                                         {"texts", QVariantMap{{"text", "a red fox in the snow at dawn, soft light, detailed fur, shallow depth of field, 35mm photo, film grain, muted colours, a quiet forest behind it"}}}});
        QRectF excerpt;
        for (int row = 0; row < app.model.nodes()->rowCount(); ++row)
            if (app.model.nodes()->data(app.model.nodes()->index(row, 0), NodeList::NodeId).toString() == "prompt")
                excerpt = app.model.nodes()->data(app.model.nodes()->index(row, 0), NodeList::ThumbnailRect).toRectF().translated(app.model.position("prompt"));
        QTest::qWait(100);
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(excerpt.center().x(), excerpt.center().y()));
        QTRY_VERIFY(canvas_test::item(app.window->contentItem(), "textArea"));
        QTest::qWait(200);
        QVERIFY(test_support::grab(app.window).save(out + "/text-result-window.png"));
    }

    // FUGUE_SHOT_DIR=<folder> (#715 slice 3): the text window on a long prompt, editable and linked. Picture only.
    void theTextWindowLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        WidgetApp app;
        QVERIFY(app.open());
        app.window->resize(1100, 760);
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        const auto dialogItem = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        QTRY_VERIFY(dialogItem("textArea") && dialogItem("textArea")->hasActiveFocus());
        app.type("a red fox in the snow at dawn, soft light, detailed fur, shallow depth of field,");
        app.key(Qt::Key_Return);
        app.type("35mm photo, film grain, muted colours, a quiet forest behind it with tall pines and a low mist rising between the trunks");
        app.key(Qt::Key_Return);
        app.type("negative: blurry, text, watermark");
        QTest::qWait(150);
        QVERIFY(test_support::grab(app.window).save(out + "/text-window.png"));
        app.key(Qt::Key_Escape);
        app.model.select({"join"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        app.model.setRunState("prompt", {{"state", "cached"}, {"texts", QVariantMap{{"text", "a red fox\nin the snow at dawn"}}}});
        QTest::qWait(150);
        QVERIFY(test_support::grab(app.window).save(out + "/text-window-linked.png"));
        // A narrow window, and the expand button on a hovered well.
        app.key(Qt::Key_Escape);
        app.window->resize(420, 640);
        QTest::qWait(100);
        app.model.select({"all"});
        app.key(Qt::Key_T, Qt::AltModifier);
        QTRY_VERIFY(dialogItem("textArea"));
        QTest::qWait(150);
        QVERIFY(test_support::grab(app.window).save(out + "/text-window-narrow.png"));
        app.key(Qt::Key_Escape);
        app.window->resize(900, 640);
        QTest::qWait(100);
        QTest::mouseMove(app.window, app.in("all", "notes"));
        QTest::qWait(150);
        QVERIFY(test_support::grab(app.window).save(out + "/text-expand-button.png"));
    }

    // #715: "+N lines" on the caption line exactly while the well cuts its text, and it counts what is hidden.
    void aCutMultilineWellSaysHowManyLinesItHides() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *well = app.widget("all", "notes");
        QVERIFY(well);
        QVERIFY(!canvas_test::item(well, "widgetMoreLines")); // an empty well shows whole: nothing is made
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.type("l1");
        for (int line = 2; line <= 12; ++line) {
            app.key(Qt::Key_Return);
            app.type(QString("l%1").arg(line));
        }
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QQuickItem *label = canvas_test::item(app.widget("all", "notes"), "widgetValue"); // the row may be made again
        QTRY_VERIFY(label->property("text").toString().endsWith("l12"));
        QTRY_VERIFY(label->property("truncated").toBool());
        const int shown = label->property("lineCount").toInt();
        QTRY_VERIFY(canvas_test::item(app.widget("all", "notes"), "widgetMoreLines"));
        QQuickItem *more = canvas_test::item(app.widget("all", "notes"), "widgetMoreLines");
        QTRY_VERIFY(more->isVisible());
        QCOMPARE(more->property("text").toString(), QString("+%1 lines").arg(12 - shown));
        // Cut back to what shows: the words go.
        app.click(app.in("all", "notes"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_A, Qt::ControlModifier);
        app.type("short");
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.typing());
        QTRY_VERIFY(!more->isVisible());
    }

    // #715: the tooltip of a cut value shows at most 12 lines, then "…" and how many are left; plain text, line breaks stay.
    void aCutValuesTooltipIsCappedAtTwelveLines() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *node = app.widget("all", "notes");
        while (node && node->metaObject()->indexOfMethod("cutTip(QVariant,QVariant)") < 0)
            node = node->parentItem();
        QVERIFY(node);
        const auto tip = [&](const QString &text) {
            QVariant out;
            QMetaObject::invokeMethod(node, "cutTip", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, text), Q_ARG(QVariant, 12));
            return out.toString();
        };
        QCOMPARE(tip("one\ntwo"), QString("one\ntwo")); // plain text: the tooltip is PlainText
        const QString twenty = QStringList(QList<QString>(20, "line")).join('\n');
        QCOMPARE(tip(twenty), QString("line\n").repeated(11) + "line…\n+8 lines");
        QVERIFY(tip(QString(2000, 'x')).endsWith("…\n+33 lines")); // 45 characters a line, 12 shown
        QCOMPARE(tip("a<b"), QString("a<b")); // no escaping: nothing reads it as markup
    }

    void aToggleFlipsOnAClick() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "flag"));
        QCOMPARE(app.stored("all", "flag"), QJsonValue(true));
        QTRY_VERIFY(canvas_test::item(app.widget("all", "flag"), "widgetToggle"));
        app.click(app.in("all", "flag"));
        QCOMPARE(app.stored("all", "flag"), QJsonValue(false));
        QCOMPARE(app.steps(), 2);
        app.key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(app.stored("all", "flag"), QJsonValue(true));
    }

    void aChoiceMenuNearTheWindowsBottomOpensAboveAndStaysInside() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *field = app.widget("all", "mode");
        QVERIFY(field);
        const int bottom = field->mapToScene(QPointF(0, field->height())).toPoint().y();
        app.window->resize(app.window->width(), bottom + 20);
        QTRY_COMPARE(app.window->height(), bottom + 20);
        QTRY_COMPARE(app.window->contentItem()->height(), qreal(bottom + 20)); // the popups' layer too
        app.click(app.in("all", "mode"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        auto *parent = menu->property("parent").value<QQuickItem *>();
        const QPointF at = parent->mapToScene(QPointF(menu->property("x").toReal(), menu->property("y").toReal()));
        const QRectF rect(at, QSizeF(menu->property("width").toReal(), menu->property("height").toReal()));
        QVERIFY2(QRectF(0, 0, app.window->width(), app.window->height()).contains(rect),
                 qPrintable(QString("%1,%2 %3x%4").arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height())));
        QVERIFY2(rect.bottom() <= field->mapToScene(QPointF(0, 0)).y() + 1, qPrintable(QString("%1,%2 %3x%4 window %5").arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height()).arg(app.window->height()))); // above the field
        // Right above it and aligned to it, not pushed into a corner.
        QVERIFY2(rect.bottom() >= field->mapToScene(QPointF(0, 0)).y() - 1
                     && qAbs(rect.left() - field->mapToScene(QPointF(0, 0)).x()) <= 1,
                 qPrintable(QString("%1,%2 %3x%4").arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height())));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.popup("widgetMenu"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aChoiceOpensItsMenu() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "mode"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        // The window's keys sleep while the menu is open: Down and Enter choose.
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "mode"), QJsonValue("b"));
        QTRY_VERIFY(!app.popup("widgetMenu"));
        app.click(app.in("all", "mode"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.popup("widgetMenu"));
        QCOMPARE(app.stored("all", "mode"), QJsonValue("b"));
        QCOMPARE(app.steps(), 1);
    }

    // A narrow node at half zoom: its choice list is sized for its entries, not for the field, and drawn at screen scale,
    // so every entry reads whole (owner: "it is impossible to read the items because the text is cut out").
    void aNarrowNodesChoiceListFitsItsEntriesAtScreenScale() {
        WidgetApp app(R"({"fugue": 1,
          "graph": {"nodes": {"pick": {"type": "io.example.widgets/long", "version": "1.0.0"}}},
          "layout": {"nodes": {"pick": {"pos": [40, 40], "size": [120, 0]}}, "view": {"center": [480, 340], "zoom": 0.5}}})");
        QVERIFY(app.open());
        QQuickItem *field = app.widget("pick", "sampler");
        QVERIFY(field);
        const qreal fieldOnScreen = field->mapToScene(QPointF(field->width(), 0)).x() - field->mapToScene(QPointF(0, 0)).x();
        app.click(app.in("pick", "sampler"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        QQuickItem *list = canvas_test::item(app.window->contentItem(), "widgetMenuList");
        QVERIFY(list);
        app.window->grabWindow(); // lays the rows out
        // Not bound to the field: much wider than it, and at scale 1 in the window whatever the canvas zoom.
        const qreal width = menu->property("width").toReal();
        QVERIFY2(width > 2 * fieldOnScreen, qPrintable(QString("menu %1, field %2").arg(width).arg(fieldOnScreen)));
        QCOMPARE(list->mapToScene(QPointF(100, 0)).x() - list->mapToScene(QPointF(0, 0)).x(), 100.0);
        int rows = 0;
        QList<QQuickItem *> todo{list};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "widgetMenuText" && at->isVisible()) {
                ++rows;
                QVERIFY2(!at->property("truncated").toBool(), qPrintable(at->property("text").toString()));
            }
            todo << at->childItems();
        }
        QCOMPARE(rows, 3);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.popup("widgetMenu"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<folder>: a narrow node's model list open, at 100% and 50% zoom. Pictures only; nothing is asserted.
    void aNarrowNodesModelListLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        QTemporaryDir models;
        for (const char *name : {"flux1-dev-kontext-Q4_K_M.gguf", "flux1-dev-kontext-Q8_0.gguf",
                                 "qwen-image-edit-2509-fp8_e4m3fn_scaled.safetensors", "hidream_i1_full_fp16.safetensors",
                                 "wan2.2_i2v_low_noise_14B_Q4_K_S.gguf"})
            QVERIFY(test::writeFixtureFile(models.filePath(QString("image-model/") + name), QByteArray(1000, 'm')));
        for (const char *zoom : {"1", "0.5"}) {
            const QByteArray graph = QByteArray(R"({"fugue": 1,
              "graph": {"nodes": {"all": {"type": "io.example.widgets/all", "version": "1.0.0",
                "inputs": {"model": {"resource": "fugue/image-model", "name": "qwen-image-edit-2509-fp8_e4m3fn_scaled.safetensors"}}}}},
              "layout": {"nodes": {"all": {"pos": [40, 40], "size": [170, 0]}}, "view": {"center": [480, 340], "zoom": )")
                                     + zoom + "}}}";
            WidgetApp app(graph.constData());
            app.model.widgets()->setModelRoots({models.path()});
            app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                                   std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
            QVERIFY(app.open());
            app.click(app.in("all", "model"));
            QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
            QTest::qWait(150);
            QVERIFY(test_support::grab(app.window).save(QString("%1/narrow-model-list-%2.png").arg(out, zoom)));
        }
    }

    // The Style node's picker: searched at once, by a tag and the start of a word of the description; Enter picks the match
    // and the node's boxes take its text.
    void theStylePickerSearchesAndFillsTheBoxes() {
        WidgetApp app(styleGraph);
        QVERIFY(app.open());
        app.window->resize(1100, 900);
        app.click(app.in("s", "style"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QCOMPARE(app.popup("widgetMenu")->property("searchable").toBool(), true);
        app.type("1860s iro"); // Tintype: its tag, and "iron" of its description
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!app.menuOpen());
        QCOMPARE(app.stored("s", "style"), QJsonValue("tintype"));
        QVERIFY(app.stored("s", "description").toString().contains("wet-plate"));
        QCOMPARE(app.steps(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A run that ends on the node finds its skill other than last time: the box says so, and keeping the previous text
    // chooses a copy of it beside the workflow.
    void anUpdatedSkillIsSaidOnTheNodeAndThePreviousOneKept() {
        QTemporaryDir dir;
        const QString file = dir.filePath("w.fugue");
        QVERIFY(QFile(file).open(QIODevice::WriteOnly));
        const QString mine = userSkillsDir() + "/h3-image-edit";
        QDir().mkpath(mine);
        const auto write = [&mine](const char *body) {
            QFile skill(mine + "/SKILL.md");
            return skill.open(QIODevice::WriteOnly) && skill.write(QByteArray("---\nname: mine\ndescription: d\n---\n") + body) > 0;
        };
        const auto cleanup = qScopeGuard([&mine] { QDir(mine).removeRecursively(); });
        QVERIFY(write("old"));
        WidgetApp app(skillGraph);
        app.model.setWorkflowFileSource([file] { return file; });
        QVERIFY(app.open());
        app.window->resize(1000, 760);
        WidgetEdit *edits = app.model.widgets();
        app.model.select({"w"});
        const auto shown = [&app] { return app.widget("w", "skill")->property("skillUpdated").toBool(); };
        const Result<FoundSkill> found = locateSkill(skillHome(file, {}), "h3-image-edit");
        rememberSkill(file, "w", "skill", "h3-image-edit", *found, skillHash(*readSkill(found->folder)));
        QVERIFY(write("new"));
        app.model.setRunState("w", {{"state", "done"}});
        QTRY_VERIFY(shown());
        // Kept from View skill, by keyboard: the text has the focus, and Tab past it reaches the window's buttons.
        app.commands.trigger("node.view-skill");
        const auto find = [&app](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        QTRY_VERIFY(find("textKeepSkill") && find("textKeepSkill")->isVisible());
        QTRY_VERIFY(find("textArea")->hasActiveFocus());
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(find("textKeepSkill")->hasActiveFocus());
        app.key(Qt::Key_Space);
        QCOMPARE(app.stored("w", "skill"), QJsonValue("h3-image-edit-2"));
        QCOMPARE(app.steps(), 1);
        QVERIFY(edits->skillView("w", "skill").value("text").toString().endsWith("old"));
        QTRY_VERIFY(!shown());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // View skill (#945): the SKILL.md in the text window, read-only, with where it is from and its version; the folder of
    // every source opens, and a link out of the person's folder is refused.
    void aSkillIsReadAndItsFolderOpened() {
        WidgetApp app(skillGraph);
        QList<QUrl> opened;
        app.model.setOpenUrl([&opened](const QUrl &url) { opened << url; });
        QVERIFY(app.open());
        app.window->resize(1000, 760);
        WidgetEdit *edits = app.model.widgets();
        app.model.select({"w"});
        QVERIFY(app.commands.isEnabled("node.view-skill"));
        QVERIFY(app.commands.isEnabled("node.open-skill-folder")); // a built-in one has a folder too
        QCOMPARE(edits->openSkillFolder("w", "skill"), QString());
        QCOMPARE(opened.size(), 1);
        QVERIFY(opened.takeLast().toLocalFile().endsWith("/skills/h3-image-edit"));
        QVERIFY(edits->skillView("w", "skill").value("source").toString().contains("installed with Fugue"));
        app.commands.trigger("node.view-skill");
        const auto find = [&app](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        QTRY_VERIFY(find("textArea"));
        QTRY_VERIFY(find("textArea")->property("text").toString().contains("<Subject 1>"));
        QCOMPARE(find("textArea")->property("readOnly").toBool(), true);
        QVERIFY(find("textOpenFolder")->isEnabled());
        QTRY_VERIFY(find("textSkillNote1"));
        QVERIFY(find("textSkillNote1")->property("text").toString().contains("Copy to this workflow"));
        app.key(Qt::Key_Escape);

        const QString mine = userSkillsDir() + "/h3-image-edit";
        QDir().mkpath(mine);
        QFile file(mine + "/SKILL.md");
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("---\nname: mine\ndescription: d\n---\n<b>mine</b>\n");
        file.close();
        QVERIFY(app.commands.isEnabled("node.open-skill-folder"));
        app.commands.trigger("node.open-skill-folder");
        QCOMPARE(opened, QList<QUrl>{QUrl::fromLocalFile(QFileInfo(mine).canonicalFilePath())});
        QVERIFY(edits->skillView("w", "skill").value("text").toString().contains("<b>mine</b>"));
        QVERIFY(QDir(mine).removeRecursively());
        QTemporaryDir away;
        QVERIFY(QFile::link(away.path(), mine));
        QVERIFY(!edits->openSkillFolder("w", "skill").isEmpty());
        QCOMPARE(opened.size(), 1);
        QVERIFY(QFile::remove(mine));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<folder> (#945): the Skill box, closed and with its list open, dark and light. Pictures only.
    void theSkillBoxLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        QDir().mkpath(userSkillsDir() + "/my-posters");
        QFile mine(userSkillsDir() + "/my-posters/SKILL.md");
        QVERIFY(mine.open(QIODevice::WriteOnly));
        mine.write("---\nname: my-posters\ndescription: How I like my posters described.\n---\n");
        mine.close();
        for (const auto &[theme, name] : {std::pair{"catppuccin", "dark"}, std::pair{"catppuccin-latte", "light"}}) {
            WidgetApp app(skillGraph, canvas_test::Look{theme, 8, "compact"});
            QVERIFY(app.open());
            app.window->resize(900, 760);
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-node-%2.png").arg(out, name)));
            app.click(app.in("w", "skill"));
            QTRY_VERIFY(app.menuOpen());
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-menu-%2.png").arg(out, name)));
            // Scrolled to the end: Copy to this workflow, off while unsaved.
            const QPoint over = app.in("w", "skill") + QPoint(0, 150);
            for (int i = 0; i < 12; ++i) {
                QWheelEvent wheel(over, app.window->mapToGlobal(over), {}, {0, -120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(app.window, &wheel);
                QTest::qWait(30);
            }
            QTest::qWait(500);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-menu-end-%2.png").arg(out, name)));
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!app.menuOpen());
            app.model.select({"w"});
            app.commands.trigger("node.view-skill");
            QTRY_VERIFY(canvas_test::item(app.window->contentItem(), "textArea"));
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-view-%2.png").arg(out, name)));
            app.key(Qt::Key_Escape);
            // A saved workflow whose skill changed since the node ran: the box, the list and the view say so.
            QTemporaryDir saved;
            const QString file = saved.filePath("w.fugue");
            QVERIFY(QFile(file).open(QIODevice::WriteOnly));
            app.model.setWorkflowFileSource([file] { return file; });
            const Result<FoundSkill> built = locateSkill({}, "h3-image-edit");
            QDir().mkpath(userSkillsDir() + "/h3-image-edit");
            QFile older(userSkillsDir() + "/h3-image-edit/SKILL.md");
            QVERIFY(older.open(QIODevice::WriteOnly));
            older.write("---\nname: h3-image-edit\ndescription: The version before.\n---\n");
            older.close();
            const Result<FoundSkill> was = locateSkill({}, "h3-image-edit");
            rememberSkill(file, "w", "skill", "h3-image-edit", *was, skillHash(*readSkill(was->folder)));
            QVERIFY(QDir(userSkillsDir() + "/h3-image-edit").removeRecursively());
            QVERIFY(built.ok());
            app.model.setRunState("w", {{"state", "done"}});
            QTest::qWait(500);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-updated-node-%2.png").arg(out, name)));
            app.click(app.in("w", "skill"));
            QTRY_VERIFY(app.menuOpen());
            for (int i = 0; i < 12; ++i) {
                const QPoint over = app.in("w", "skill") + QPoint(0, 150);
                QWheelEvent wheel(over, app.window->mapToGlobal(over), {}, {0, -120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(app.window, &wheel);
                QTest::qWait(30);
            }
            QTest::qWait(400);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-updated-menu-%2.png").arg(out, name)));
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!app.menuOpen());
            app.model.select({"w"});
            app.commands.trigger("node.view-skill");
            QTRY_VERIFY(canvas_test::item(app.window->contentItem(), "textArea"));
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/skill-updated-view-%2.png").arg(out, name)));
        }
        QVERIFY(QDir(userSkillsDir() + "/my-posters").removeRecursively());
    }

    // FUGUE_SHOT_DIR=<folder>: both Style nodes, and the picker open and searched, dark and light. Pictures only.
    void theStyleNodesLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        for (const auto &[theme, name] : {std::pair{"catppuccin", "dark"}, std::pair{"catppuccin-latte", "light"}}) {
            WidgetApp app(styleGraph, canvas_test::Look{theme, 8, "compact"});
            QVERIFY(app.open());
            app.window->resize(1100, 900);
            QVERIFY(app.model.widgets()->pickStyle("s", "style", "aged-1970s-print"));
            const auto shot = [&](const char *what) {
                QTest::qWait(300);
                return test_support::grab(app.window).save(QString("%1/style-%2-%3.png").arg(out, what, name));
            };
            QVERIFY(shot("nodes"));
            app.click(app.in("s", "style"));
            QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
            QVERIFY(shot("picker"));
            app.type("vint");
            QVERIFY(shot("picker-search"));
            QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        }
    }

    void fileAndFolderTakeTypedPathsAndThePicker() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "file"));
        QTRY_VERIFY(app.typing());
        app.type("/tmp/fox.png");
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "file"), QJsonValue("/tmp/fox.png"));

        app.click(app.atEnd("all", "file"));
        QObject *files = nullptr;
        QTRY_VERIFY((files = app.popup("widgetFileDialog")));
        const QString owl = app.dir.path() + "/owl.png";
        QFile file(owl);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        files->setProperty("selectedFile", QUrl::fromLocalFile(owl));
        QMetaObject::invokeMethod(files, "accepted"); // as the portal answers
        QVERIFY(QMetaObject::invokeMethod(files, "close"));
        QCOMPARE(app.stored("all", "file"), QJsonValue(owl));

        app.click(app.atEnd("all", "folder"));
        QObject *folders = nullptr;
        QTRY_VERIFY((folders = app.popup("widgetFolderDialog")));
        folders->setProperty("selectedFolder", QUrl::fromLocalFile(app.dir.path()));
        QMetaObject::invokeMethod(folders, "accepted");
        QVERIFY(QMetaObject::invokeMethod(folders, "close"));
        QCOMPARE(app.stored("all", "folder"), QJsonValue(app.dir.path()));
        QCOMPARE(app.steps(), 3);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aColorTakesHexAndThePicker() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("all", "tint"));
        QTRY_VERIFY(app.typing());
        app.type("teal");
        QTRY_VERIFY(app.error() && app.error()->isVisible());
        app.key(Qt::Key_A, Qt::ControlModifier);
        app.type("#00ff0080");
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "tint"), QJsonValue("#00ff0080"));
        QCOMPARE(app.steps(), 1);

        app.click(app.atEnd("all", "tint"));
        QObject *colors = nullptr;
        QTRY_VERIFY((colors = app.popup("widgetColorDialog")));
        colors->setProperty("selectedColor", QColor(255, 0, 0));
        QMetaObject::invokeMethod(colors, "accepted");
        QCOMPARE(app.stored("all", "tint"), QJsonValue("#ff0000"));
        QCOMPARE(app.steps(), 2);
    }

    void aSeedIsTypedOrSetToRandomizeOrIncrement() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.atEnd("all", "seed"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        app.key(Qt::Key_Down); // from Fixed to Randomize each run
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "seed"), QJsonValue(QJsonObject{{"auto", "random"}}));
        QTRY_COMPARE(canvas_test::item(app.widget("all", "seed"), "widgetValue")->property("text").toString(),
                     QString("random"));

        app.click(app.atEnd("all", "seed"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        app.key(Qt::Key_Down); // Increment after each run
        app.key(Qt::Key_Return);
        QCOMPARE(app.model.widgets()->seedMode("all", "seed"), QString("increment"));
        QVERIFY(app.stored("all", "seed").isDouble());

        app.click(app.in("all", "seed"));
        QTRY_VERIFY(app.typing());
        app.type("1234");
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "seed"), QJsonValue(1234));
        app.model.widgets()->advanceSeeds(); // after a run starts (#19)
        QCOMPARE(app.stored("all", "seed"), QJsonValue(1235));
        QCOMPARE(app.steps(), 4);
    }

    // The − and + of a Fixed seed (docs/ui-ergonomics.md 2026-12-01): a press adds or takes away 1, one undo step each, with a 24 px press area on
    // a 20 px well, stopped at the ends of the range (the button dims and a press does nothing, it never falls through to the editor), exact
    // to 2^53 - 1.
    void aFixedSeedsMinusAndPlusStepItByOneAndStopAtItsEnds() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *seed = app.widget("all", "seed");
        const auto button = [&](const char *name) { return canvas_test::item(seed, name); };
        QQuickItem *less = nullptr, *more = nullptr; // made when the seed first shows them
        QTRY_VERIFY((less = button("seedLess")) && (more = button("seedMore")) && less->isVisible() && more->isVisible());
        const auto at = [](QQuickItem *b, qreal dy = 0) {
            return b->mapToScene(QPointF(b->width() / 2, b->height() / 2 + dy)).toPoint();
        };
        const auto shown = [&] { return canvas_test::item(seed, "widgetValue")->property("text").toString(); };

        app.click(at(more)); // the default, 0, goes to 1
        QCOMPARE(app.stored("all", "seed"), QJsonValue(1));
        QTRY_COMPARE(shown(), QString("1"));
        QVERIFY(!app.typing()); // the press is the button's, not the well's
        app.click(at(more));
        app.click(at(less));
        QCOMPARE(app.stored("all", "seed"), QJsonValue(1));
        QCOMPARE(app.steps(), 3); // one undo step a press
        app.model.undoStack()->undo();
        QCOMPARE(app.stored("all", "seed"), QJsonValue(2));
        // The well is 20 px high and the press area 24: a press 11 px above or below the middle still lands on the button.
        QVERIFY(seed->height() < 24 && less->height() >= 24 && more->width() >= 24);
        app.click(at(more, -11));
        QCOMPARE(app.stored("all", "seed"), QJsonValue(3));
        app.click(at(less, 11));
        QCOMPARE(app.stored("all", "seed"), QJsonValue(2));

        // The bottom: − is dimmed and does nothing, and does not open the editor either.
        QCOMPARE(app.model.widgets()->setText("all", "seed", "0"), QString());
        QTRY_VERIFY(!less->property("usable").toBool());
        QVERIFY(more->property("usable").toBool());
        const int before = app.steps();
        app.click(at(less));
        QCOMPARE(app.stored("all", "seed"), QJsonValue(0));
        QCOMPARE(app.steps(), before);
        QVERIFY(!app.typing());

        // The top, past 2^31 and with no rounding: the last + lands on 2^53 - 1 exactly, the next does nothing.
        QCOMPARE(app.model.widgets()->setText("all", "seed", "9007199254740989"), QString());
        QTRY_VERIFY(more->property("usable").toBool());
        app.click(at(more));
        app.click(at(more));
        QCOMPARE(app.stored("all", "seed"), QJsonValue(qint64(9007199254740991)));
        QTRY_COMPARE(shown(), QString("9007199254740991"));
        QTRY_VERIFY(!more->property("usable").toBool());
        const int top = app.steps();
        app.click(at(more));
        QCOMPARE(app.stored("all", "seed"), QJsonValue(qint64(9007199254740991)));
        QCOMPARE(app.steps(), top);
        QVERIFY(!app.typing());
        app.click(at(less)); // and back down by exactly one
        QCOMPARE(app.stored("all", "seed"), QJsonValue(qint64(9007199254740990)));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Only a Fixed seed has them: not in Random or Increment (the dice menu changes the mode, the buttons never do), and they come back
    // on Fixed. A press on a button changes nothing else: the mode and the dice stay.
    void theButtonsShowOnFixedOnlyAndNeverChangeTheMode() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *seed = app.widget("all", "seed");
        QQuickItem *more = nullptr, *less = nullptr;
        QTRY_VERIFY((more = canvas_test::item(seed, "seedMore")) && (less = canvas_test::item(seed, "seedLess")) && more->isVisible());
        app.click(more->mapToScene(QPointF(12, 12)).toPoint());
        QCOMPARE(app.model.widgets()->seedMode("all", "seed"), QString("fixed"));
        for (const char *mode : {"random", "increment", "fixed"}) {
            app.model.widgets()->setSeedMode("all", "seed", mode);
            const bool fixed = QString(mode) == "fixed";
            QTRY_COMPARE_WITH_TIMEOUT(more->isVisible() && less->isVisible(), fixed, 2000);
        }
        // Random keeps its caption.
        app.model.widgets()->setSeedMode("all", "seed", "random");
        QTRY_COMPARE(canvas_test::item(seed, "widgetValue")->property("text").toString(), QString("random"));
        QVERIFY(!more->isVisible());
        QCOMPARE(app.stored("all", "seed"), QJsonValue(QJsonObject{{"auto", "random"}}));
    }

    // A seed with a wire has none, and gets them when the wire is taken out; a node too narrow to keep six digits of the number beside them
    // has none either, and its field still opens the editor as before.
    void aLinkedOrNarrowSeedHasNoButtons() {
        const char *linked = R"({"fugue": 1, "graph": {"nodes": {
            "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}},
            "all": {"type": "io.example.widgets/all", "version": "1.0.0", "inputs": {"seed": {"from": "prompt.text"}}}}},
          "layout": {"nodes": {"all": {"pos": [20, 20]}, "prompt": {"pos": [420, 20]}}, "view": {"center": [480, 340], "zoom": 1}}})";
        {
            WidgetApp app(linked);
            QVERIFY(app.open());
            QQuickItem *seed = app.widget("all", "seed");
            QVERIFY(seed);
            QVERIFY(!canvas_test::item(seed, "seedMore"));
            app.model.disconnectInput("all", "seed");
            QTRY_VERIFY(canvas_test::item(seed, "seedMore") && canvas_test::item(seed, "seedMore")->isVisible());
        }
        for (const char *style : {"flat", "compact"}) {
            const QByteArray narrow = QByteArray(R"({"fugue": 1, "graph": {"nodes": {
                "all": {"type": "io.example.widgets/all", "version": "1.0.0", "inputs": {"seed": 123456}}}},
              "layout": {"nodes": {"all": {"pos": [20, 20], "size": [160, 0]}}, "view": {"center": [480, 340], "zoom": 1}}})");
            WidgetApp app(narrow.constData(), canvas_test::Look{"catppuccin", 8, style});
            QVERIFY(app.open());
            QQuickItem *seed = app.widget("all", "seed");
            QVERIFY(seed);
            QVERIFY2(!canvas_test::item(seed, "seedMore") || !canvas_test::item(seed, "seedMore")->isVisible(), style);
            // The whole number is there to read.
            QCOMPARE(canvas_test::item(seed, "widgetValue")->property("text").toString(), QString("123456"));
            app.click(app.in("all", "seed"));
            QTRY_VERIFY2(app.typing(), style);
            app.key(Qt::Key_Escape);
        }
    }

    // Both node styles: the buttons show at the default width and step; the press area is at least 24 px in each.
    void theButtonsWorkInBothNodeStyles() {
        for (const char *style : {"flat", "compact"}) {
            WidgetApp app(fixture, canvas_test::Look{"catppuccin", 8, style});
            QVERIFY(app.open());
            QQuickItem *more = nullptr;
            QTRY_VERIFY2((more = canvas_test::item(app.widget("all", "seed"), "seedMore")) && more->isVisible(), style);
            QVERIFY2(more->width() >= 24 && more->height() >= 24, style);
            app.click(more->mapToScene(QPointF(more->width() / 2, more->height() / 2)).toPoint());
            QCOMPARE(app.stored("all", "seed"), QJsonValue(1));
        }
    }

    // FUGUE_SHOT_DIR=<folder> (FUGUE_SHOT_THEME, FUGUE_SHOT_STYLE, FUGUE_SHOT_TAG, FUGUE_SHOT_RTL=1): a seed on Fixed with its − and + at the
    // default width (a 16-digit seed, at 100%, 50% and 40% zoom, where a node shows no widgets), on Random, on Increment, on a Fixed node at the narrowest width, and with
    // the pointer over the +. Pictures only; nothing is asserted.
    void aFixedSeedsButtonsLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", "dark");
        for (const char *zoom : {"1", "0.5", "0.4"}) {
            const QByteArray graph = QByteArray(R"({"fugue": 1, "graph": {"nodes": {
              "fixed": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": 4503599627370497}},
              "small": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": 42}},
              "random": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": {"auto": "random"}}},
              "increment": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": 1234}},
              "narrow": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"seed": 4503599627370497}}}},
              "layout": {"nodes": {"fixed": {"pos": [20, 20]}, "small": {"pos": [20, 400]}, "random": {"pos": [330, 20]},
                                   "increment": {"pos": [330, 400], "increment": ["seed"]},
                                   "narrow": {"pos": [640, 20], "size": [160, 0]}},
                         "view": {"center": [420, 330], "zoom": )") + zoom + "}}}";
            WidgetApp app(graph.constData(), canvas_test::Look{qEnvironmentVariable("FUGUE_SHOT_THEME", "catppuccin"), 8,
                                                              qEnvironmentVariable("FUGUE_SHOT_STYLE", "compact")});
            QVERIFY(app.open());
            const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
            if (qEnvironmentVariable("FUGUE_SHOT_RTL") == "1")
                QGuiApplication::setLayoutDirection(Qt::RightToLeft);
            app.window->resize(1000, 760);
            app.workflows.dismissNotice();
            QTest::qWait(300);
            QQuickItem *more = canvas_test::item(app.widget("fixed", "seed"), "seedMore");
            if (QString(zoom) == "1" && more)
                QTest::mouseMove(app.window, more->mapToScene(QPointF(12, 12)).toPoint());
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/seed-steps-%2-zoom%3.png").arg(out, tag, zoom)));
        }
    }

    void theModelPickerListsModelsAndTakesAName() {
        WidgetApp app;
        const QJsonObject zimage{{"resource", "fugue/image-model"}, {"name", "z-image-turbo"}};
        app.model.widgets()->setModelSource([&](const QString &, const QStringList &,
                                                std::function<void(QList<WidgetEdit::Model>)> done) {
            done({widget_test::served("z-image-turbo", zimage, "ready", "This machine", "Z-Image Turbo"),
                  widget_test::served("flux2-klein", QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux2-klein"}},
                                      "loading", "gx10", "", "flux2-klein is starting. Wait for it to finish loading.")});
        });
        QVERIFY(app.open());
        QCOMPARE(canvas_test::item(app.widget("all", "model"), "widgetValue")->property("text").toString(),
                 QString("Any ready model"));
        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        // Any ready model, each instance's name over its model, Type a name.
        QCOMPARE(app.popup("widgetMenu")->property("entries").toList().size(), 6);
        app.key(Qt::Key_Down); // the heading cannot be chosen: straight to z-image-turbo
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "model"), QJsonValue(zimage));

        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        app.key(Qt::Key_Down); // from z-image-turbo, past gx10's heading, to flux2-klein
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return); // Type a name…
        QTRY_VERIFY(app.typing());
        QCOMPARE(app.focused()->property("text").toString(), QString("z-image-turbo"));
        app.type(" my-model "); // kept without the spaces
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("all", "model"),
                 QJsonValue(QJsonObject{{"resource", "fugue/image-model"}, {"name", "my-model"}}));

        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        app.key(Qt::Key_Return); // Any ready model: nothing listed is chosen, so it is first
        QCOMPARE(app.stored("all", "model"), QJsonValue(QJsonValue::Undefined));
        QCOMPARE(app.steps(), 3);
    }

    // #164: each model row says where the model lives: a glyph for this machine (a file, a
    // server here) or a paired host, its tooltip naming the host; a host that does not answer
    // keeps its models, dimmed, "host offline".
    void theModelPickerRowsSayWhereTheModelsLive() {
        QTemporaryDir models;
        QVERIFY(test::writeFixtureFile(models.filePath("image-model/turbo.safetensors"), QByteArray(2000, 'm')));
        WidgetApp app;
        app.model.widgets()->setModelRoots({models.path()});
        const auto handle = [](const QString &name) { return QJsonObject{{"resource", "fugue/image-model"}, {"name", name}}; };
        app.model.widgets()->setModelSource([&](const QString &, const QStringList &,
                                                std::function<void(QList<WidgetEdit::Model>)> done) {
            done({widget_test::served("here", handle("here"), "ready", "This machine"),
                  widget_test::served("shared", handle("shared"), "ready", "gx10", "", "", "gx10"),
                  widget_test::served("dark", handle("dark"), "unavailable", "spark", "", "spark is not answering.", "spark")});
        });
        QVERIFY(app.open());
        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QMap<QString, QVariantMap> rows;
        for (const QVariant &entry : app.popup("widgetMenu")->property("entries").toList())
            rows.insert(entry.toMap().value("text").toString(), entry.toMap());
        QCOMPARE(rows.value("here").value("place").toString(), QString("local"));
        QCOMPARE(rows.value("turbo").value("place").toString(), QString("local"));
        QCOMPARE(rows.value("shared").value("place").toString(), QString("host"));
        QCOMPARE(rows.value("shared").value("placeHost").toString(), QString("gx10"));
        QVERIFY(!rows.value("shared").value("dim").toBool());
        QCOMPARE(rows.value("dark").value("place").toString(), QString("host"));
        QVERIFY(rows.value("dark").value("dim").toBool());
        QCOMPARE(rows.value("dark").value("detail").toString(), QString("host offline"));
        // The badges are drawn, and say it in words.
        QStringList tips;
        std::function<void(QQuickItem *)> collect = [&](QQuickItem *from) {
            for (QQuickItem *child : from->childItems()) {
                if (child->objectName() == "widgetMenuPlace" && child->isVisible())
                    tips << child->property("tip").toString();
                collect(child);
            }
        };
        collect(app.window->contentItem());
        tips.sort();
        QCOMPARE(tips, (QStringList{"Host offline: spark", "On this computer", "On this computer", "Shared by gx10"}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aModelFileOnDiskIsPickedFromItsFolderAndStoredByHash() {
        // A ComfyUI models folder under Extra model folders (8.9), and no provider model.
        QTemporaryDir models;
        const QByteArray bytes(2 * 1000 * 1000, 'm');
        QVERIFY(test::writeFixtureFile(models.filePath("image-model/turbo.safetensors"), bytes));
        WidgetApp app;
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        QVERIFY(app.open());
        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QStringList rows;
        for (const QVariant &entry : app.popup("widgetMenu")->property("entries").toList()) {
            const QVariantMap e = entry.toMap();
            rows << (e.value("heading").toBool() ? "# " : "") + e.value("text").toString()
                        + (e.value("detail").toString().isEmpty() ? QString() : " | " + e.value("detail").toString());
        }
        QCOMPARE(rows, (QStringList{"Any ready model", "# " + models.filePath("image-model"), "turbo | safetensors  2 MB",
                                    "Type a name…"}));
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        // Hashed in the background, then stored as one step; the face shows the file's name.
        QTRY_COMPARE(app.stored("all", "model"),
                     QJsonValue(QJsonObject{{"resource", "fugue/image-model"}, {"name", "turbo.safetensors"},
                                            {"hash", sha256(bytes)}}));
        QTRY_COMPARE(canvas_test::item(app.widget("all", "model"), "widgetValue")->property("text").toString(),
                     QString("turbo"));
        QCOMPARE(app.steps(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #84: a long ComfyUI folder is filtered by typing. Every word must be in the file's name
    // or its folder; a heading with no match under it is left out; Escape empties the field first.
    // The menu is the left to right one mirrored: the search glyph, then the query with its hint at the field's start; a row's check, then its text;
    // and the scroll bar's gutter at the end of the rows where the bar is (the left right to left). Left to right nothing moves.
    void theMenuMirrorsRightToLeft_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void theMenuMirrorsRightToLeft() {
        QFETCH(bool, mirrored);
        QTemporaryDir models;
        for (int i = 0; i < 16; ++i) // more rows than the menu shows, so it scrolls and keeps its gutter clear of the bar
            QVERIFY(test::writeFixtureFile(models.filePath(QStringLiteral("image-model/m-%1.gguf").arg(i, 2, 10, QLatin1Char('0'))), "weights"));
        WidgetApp app;
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        QVERIFY(app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft); // after open: the window's translator sets it from the language
        const auto find = [&](const char *name) { return canvas_test::item(app.window->contentItem(), name); };
        const auto box = [](QQuickItem *item) { return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height())); };
        // Pick a file, so the next opening has a checked row.
        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        app.type("m-07");
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!app.menuOpen());
        app.click(app.in("all", "model"));
        QTRY_VERIFY(app.menuOpen());
        QQuickItem *glyph = nullptr, *field = nullptr, *hint = nullptr, *check = nullptr, *list = nullptr;
        QTRY_VERIFY((glyph = find("widgetMenuSearchGlyph")) && (field = find("widgetMenuSearch")) && (hint = find("widgetMenuSearchHint"))
                    && (check = find("widgetMenuCheck")) && (list = find("widgetMenuList")));
        app.window->grabWindow(); // lays the rows out
        QQuickItem *row = check->parentItem();
        QQuickItem *own = nullptr; // the checked row's own text
        for (QQuickItem *child : row->childItems())
            if (child->objectName() == "widgetMenuText")
                own = child;
        QVERIFY(own);
        const auto near = [](qreal a, qreal b) { return qAbs(a - b) < 0.5; };
        // All of it read again until the menu has been laid out (its width and the gutter settle as it opens); what is wrong, else empty.
        const auto problem = [&]() -> QString {
            const QRectF g = box(glyph), f = box(field), h = box(hint), c = box(check), l = box(list), r = box(row), text = box(own);
            const qreal gutter = l.width() - r.width(); // the scroll bar's, kept clear
            if (field->property("effectiveHorizontalAlignment").toInt() != (mirrored ? int(Qt::AlignRight) : int(Qt::AlignLeft)))
                return QStringLiteral("the query is not aligned to the start edge");
            const QString where = QStringLiteral(" glyph %1..%2 field %3..%4 hint %5..%6 check %7..%8 text %9..%10 list %11..%12 row %13..%14")
                                      .arg(g.left()).arg(g.right()).arg(f.left()).arg(f.right()).arg(h.left()).arg(h.right()).arg(c.left()).arg(c.right())
                                      .arg(text.left()).arg(text.right()).arg(l.left()).arg(l.right()).arg(r.left()).arg(r.right());
            if (gutter < 1)
                return "no gutter" + where;
            const bool ok = mirrored ? g.left() >= f.right() - 0.5 && near(h.right(), f.right()) && c.left() >= text.right() - 0.5 // glyph, query; check, then text
                                       && near(r.right(), l.right()) && near(r.left(), l.left() + gutter)
                                     : g.right() <= f.left() + 0.5 && near(h.left(), f.left()) && c.right() <= text.left() + 0.5
                                       && near(r.left(), l.left()) && near(r.right(), l.right() - gutter);
            return ok ? QString() : "misplaced" + where;
        };
        QTRY_VERIFY2(problem().isEmpty(), qPrintable(problem()));
        app.key(Qt::Key_Escape); // empties nothing (the field is empty), then closes
        QTRY_VERIFY(!app.menuOpen());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void typingInTheModelPickerFiltersTheModels() {
        QTemporaryDir models;
        for (const char *file : {"image-model/z-image-turbo-Q8_0.gguf", "image-model/flux-2-klein-4b-Q8_0.gguf",
                                 "image-model/flux-2-klein-9b-Q8_0.gguf", "image-model/sdxl/RealVisXL.safetensors"})
            QVERIFY(test::writeFixtureFile(models.filePath(file), "weights"));
        WidgetApp app;
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        QVERIFY(app.open());
        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        const auto rows = [&] {
            QStringList out;
            for (const QVariant &entry : menu->property("shown").toList()) {
                const QVariantMap e = entry.toMap();
                out << (e.value("heading").toBool() ? "# " : "") + e.value("text").toString();
            }
            return out;
        };
        QTRY_COMPARE(rows().size(), 7); // Any ready model, the folder, four files, Type a name…
        QVERIFY(canvas_test::item(app.window->contentItem(), "widgetMenuSearch")); // shown, and has the keys

        app.type("klein 9");
        QTRY_COMPARE(rows(), (QStringList{"# " + models.filePath("image-model"), "flux-2-klein-9b-Q8_0",
                                          "Type a name…"}));
        app.key(Qt::Key_Escape); // empties the field, the menu stays
        QTRY_COMPARE(rows().size(), 7);
        QVERIFY(app.menuOpen());

        app.type("safetensors"); // the extension is hidden, the search still finds it (#840)
        QTRY_COMPARE(rows(), (QStringList{"# " + models.filePath("image-model"), "sdxl/RealVisXL", "Type a name…"}));
        app.key(Qt::Key_Escape);
        QTRY_COMPARE(rows().size(), 7);

        app.type("sdxl"); // the subfolder is part of the name
        QTRY_COMPARE(rows(), (QStringList{"# " + models.filePath("image-model"), "sdxl/RealVisXL",
                                          "Type a name…"}));
        app.key(Qt::Key_Return); // the first match
        QTRY_VERIFY(!app.menuOpen());
        QTRY_COMPARE(app.stored("all", "model").toObject().value("name").toString(), QString("sdxl/RealVisXL.safetensors"));

        app.click(app.in("all", "model"));
        QTRY_VERIFY(app.menuOpen());
        menu = app.popup("widgetMenu");
        app.type("nothing like it");
        QTRY_COMPARE(rows(), (QStringList{"No model matches “nothing like it”", "Type a name…"}));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape); // then closes
        QTRY_VERIFY(!app.menuOpen());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A long model list shows a scroll bar with a thumb of a grabbable length, a press on the track
    // pages, and a short list shows none.
    void aLongModelListShowsAScrollBarAndAShortOneDoesNot() {
        QTemporaryDir models;
        for (int i = 0; i < 400; ++i)
            QVERIFY(test::writeFixtureFile(models.filePath(QStringLiteral("image-model/model-%1.gguf").arg(i, 3, 10, QLatin1Char('0'))), "w"));
        WidgetApp app;
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        QVERIFY(app.open());
        app.click(app.in("all", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QQuickItem *list = canvas_test::item(app.window->contentItem(), "widgetMenuList");
        QVERIFY(list);
        QQuickItem *bar = canvas_test::item(list, "fugueScrollBar");
        QVERIFY(bar);
        QTRY_VERIFY(bar->isVisible());
        QVERIFY(bar->property("size").toDouble() < 0.2);
        // 400 rows: the thumb is still 32px long.
        QQuickItem *thumb = bar->property("contentItem").value<QQuickItem *>();
        QVERIFY(thumb);
        QVERIFY2(thumb->height() >= 31.5, qPrintable(QString::number(thumb->height())));
        // Not a check: with FUGUE_SHOT_DIR set, saves the window with the long list open.
        if (const QByteArray dir = qgetenv("FUGUE_SHOT_DIR"); !dir.isEmpty()) {
            QTest::qWait(150);
            QVERIFY(test_support::grab(app.window).save(QString::fromUtf8(dir) + "/model-picker-scrollbar.png"));
        }
        // A press on the track under the thumb scrolls the list down a page.
        QCOMPARE(list->property("contentY").toDouble(), 0.0);
        const QPointF below = bar->mapToScene(QPointF(bar->width() / 2, bar->height() - 4));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, below.toPoint());
        QTRY_VERIFY(list->property("contentY").toDouble() > 0);
        // No row's text runs under the bar, and the wheel and the thumb scroll the list.
        const QString under = scroll_checks::contentUnderBar(list, bar);
        QVERIFY2(under.isEmpty(), qPrintable(under));
        const QString failed = scroll_checks::scrollsByWheelAndThumb(app.window, list);
        QVERIFY2(failed.isEmpty(), qPrintable(failed));
        app.key(Qt::Key_Escape);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.menuOpen());

        // A menu of a few choices fits: no bar.
        app.click(app.in("all", "mode"));
        QTRY_VERIFY(app.menuOpen());
        QQuickItem *shortList = canvas_test::item(app.window->contentItem(), "widgetMenuList");
        QVERIFY(shortList);
        QQuickItem *none = canvas_test::item(shortList, "fugueScrollBar");
        QVERIFY(none);
        QVERIFY(!none->isVisible());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #134: the Load Upscale Model node's picker lists the catalog under "Download", a filter finds
    // a model by its license or architecture, and picking one asks first: its license, its size and
    // where it comes from. Cancel fetches nothing; Download fetches it, checks it, and fills the input.
    void theUpscaleModelPickerOffersCatalogModelsAndAsksBeforeDownloading() {
        QTemporaryDir models;
        const QByteArray bytes(50000, 'u');
        fugue::test::FakeHttpServer server;
        QVERIFY(server.listen());
        int requests = 0;
        server.on("GET", "/m.safetensors", [&](const fugue::test::HttpRequest &) {
            ++requests;
            fugue::test::HttpResponse response;
            response.body = bytes;
            return response;
        });
        const auto entry = [&](const QString &id, const QString &license, bool commercial) {
            return QJsonObject{{"id", id}, {"resource", "fugue/upscale-model"}, {"title", "Model " + id},
                               {"description", "For " + id}, {"file", id + ".safetensors"},
                               {"url", QString::fromLatin1(server.origin()) + "/m.safetensors"}, {"size", bytes.size()},
                               {"sha256", sha256(bytes).mid(7)}, {"scale", 4}, {"architecture", "ESRGAN"},
                               {"license", license}, {"commercial", commercial}};
        };
        WidgetApp app(R"({"fugue": 1,
          "graph": {"nodes": {"load": {"type": "fugue/load-upscale-model", "version": "1.0.0"}}},
          "layout": {"nodes": {"load": {"pos": [20, 20]}}, "view": {"center": [480, 340], "zoom": 1}}})");
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        app.model.widgets()->setCatalog(ModelCatalog::parse(
            QJsonDocument(QJsonObject{{"catalog", 1}, {"models", QJsonArray{entry("alpha", "MIT", true), entry("beta", "CC-BY-NC-SA-4.0", false)}}})
                .toJson(),
            "test"));
        QVERIFY(app.open());
        app.click(app.in("load", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        const auto rows = [&] {
            QStringList out;
            for (const QVariant &entry : menu->property("shown").toList()) {
                const QVariantMap e = entry.toMap();
                out << (e.value("heading").toBool() ? "# " : "") + e.value("text").toString();
            }
            return out;
        };
        QTRY_COMPARE(rows(), (QStringList{"# Download", "Model alpha", "Model beta", "Type a name…"}));
        app.type("nc"); // matches the license "CC-BY-NC-SA-4.0" in the keywords, not in the row's text
        QTRY_COMPARE(rows(), (QStringList{"# Download", "Model beta", "Type a name…"}));
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!app.menuOpen());
        // The question names the license, says it is not for commercial use, and has fetched nothing.
        QObject *ask = nullptr;
        QTRY_VERIFY((ask = app.popup("downloadAsk")) != nullptr);
        QCOMPARE(canvas_test::item(app.window->contentItem(), "downloadAskLicense")->property("text").toString(),
                 QString("CC-BY-NC-SA-4.0, not for commercial use"));
        QCOMPARE(canvas_test::item(app.window->contentItem(), "downloadAskHost")->property("text").toString(), QString("127.0.0.1"));
        // No license address in the catalog entry: no "Read the license" button (an address that is not a plain web address is never offered).
        QVERIFY(!canvas_test::item(app.window->contentItem(), "downloadAskLicenseLink")->isVisible());
        QCOMPARE(requests, 0);
        QMetaObject::invokeMethod(canvas_test::item(app.window->contentItem(), "downloadAskCancel"), "clicked");
        QTRY_VERIFY(!app.popup("downloadAsk"));
        QTest::qWait(100);
        QCOMPARE(requests, 0);
        QCOMPARE(app.stored("load", "model"), QJsonValue(QJsonValue::Undefined));

        // Download: after the question's yes the file comes, and its handle is in the input.
        app.click(app.in("load", "model"));
        QTRY_VERIFY(app.menuOpen());
        app.type("alpha");
        app.key(Qt::Key_Return);
        QTRY_VERIFY(app.popup("downloadAsk"));
        QMetaObject::invokeMethod(canvas_test::item(app.window->contentItem(), "downloadAskOk"), "clicked");
        QTRY_COMPARE_WITH_TIMEOUT(app.stored("load", "model").toObject().value("hash").toString(), sha256(bytes), 10000);
        QCOMPARE(app.stored("load", "model").toObject().value("name").toString(), QString("alpha.safetensors"));
        QCOMPARE(requests, 1);
        QVERIFY(QFileInfo::exists(models.filePath("upscale_models/alpha.safetensors")));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #85: with FLUX.2 Klein 9B picked in Load Models, its text-encoder list puts Qwen3-8B first;
    // Qwen3-4B (too narrow) and T5-XXL (as wide, but T5) follow under "Other", dimmed; a file
    // whose header tells nothing is under "Other" too, not dimmed.
    void loadModelsListsTheTextEncodersThatFitFirst() {
        QTemporaryDir models;
        const auto header = [](const QJsonObject &shapes) {
            QJsonObject tensors;
            for (auto it = shapes.begin(); it != shapes.end(); ++it)
                tensors.insert(it.key(), QJsonObject{{"dtype", "F16"}, {"shape", it.value()}, {"data_offsets", QJsonArray{0, 0}}});
            const QByteArray json = QJsonDocument(tensors).toJson(QJsonDocument::Compact);
            QByteArray out;
            for (int i = 0; i < 8; ++i)
                out.append(char((quint64(json.size()) >> (8 * i)) & 0xff));
            return out + json;
        };
        const QByteArray klein9b = header({{"txt_in.weight", QJsonArray{4096, 12288}}, {"img_in.weight", QJsonArray{4096, 128}}});
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/klein9b.safetensors"), klein9b));
        QVERIFY(test::writeFixtureFile(models.filePath("text_encoders/qwen_3_4b.safetensors"),
                                       header({{"model.embed_tokens.weight", QJsonArray{151936, 2560}}})));
        QVERIFY(test::writeFixtureFile(models.filePath("text_encoders/qwen_3_8b.safetensors"),
                                       header({{"model.embed_tokens.weight", QJsonArray{151936, 4096}}})));
        QVERIFY(test::writeFixtureFile(models.filePath("text_encoders/t5xxl.safetensors"),
                                       header({{"encoder.embed_tokens.weight", QJsonArray{32128, 4096}},
                                               {"encoder.block.0.layer.0.SelfAttention.q.weight", QJsonArray{4096, 4096}}})));
        QVERIFY(test::writeFixtureFile(models.filePath("text_encoders/mystery.safetensors"), "not a header"));
        // Picked as the picker stores it: by hash (2.5).
        const QByteArray document = R"({"fugue": 1,
          "graph": {"nodes": {"models": {"type": "fugue/load-models", "version": "1.0.0",
            "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "name": "klein9b.safetensors",
                                           "hash": "HASH"}}}}},
          "layout": {"nodes": {"models": {"pos": [20, 20]}}, "view": {"center": [480, 340], "zoom": 1}}})";
        WidgetApp app(QByteArray(document).replace("HASH", sha256(klein9b).toUtf8()).constData());
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        app.model.widgets()->setCatalog(ModelCatalog()); // the picker's own rows, not the shipped Download rows
        QVERIFY(app.open());
        app.click(app.in("models", "text_encoder"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        const auto rows = [&] {
            QStringList out;
            for (const QVariant &entry : menu->property("entries").toList()) {
                const QVariantMap e = entry.toMap();
                out << (e.value("heading").toBool() ? "# " : "") + e.value("text").toString()
                           + (e.value("dim").toBool() ? " (dim)" : "");
            }
            return out;
        };
        QTRY_COMPARE(rows().join('|'), (QStringList{"None", "# Fits klein9b", "qwen_3_8b", "# Other",
                                                    "qwen_3_4b (dim)", "mystery", "t5xxl (dim)",
                                                    "Family: All", "Type a name…"})
                                           .join('|'));
        app.key(Qt::Key_Down); // None is first (the text encoder is optional since 1.4.0), then the one that fits
        app.key(Qt::Key_Return);
        QTRY_COMPARE(app.stored("models", "text_encoder").toObject().value("name").toString(), QString("qwen_3_8b.safetensors"));
        // The list opens on the model in use, checked (the owner, 2026-11-24): the stored diffusion model is
        // matched by its hash when the file's is known, else by its name, and only one entry is checked.
        QTRY_VERIFY(!app.menuOpen());
        app.click(app.in("models", "diffusion_model"));
        QTRY_VERIFY(app.menuOpen());
        menu = app.popup("widgetMenu");
        QStringList checked;
        for (const QVariant &entry : menu->property("entries").toList())
            if (entry.toMap().value("checked").toBool())
                checked << entry.toMap().value("text").toString();
        QCOMPARE(checked, QStringList{"klein9b"});
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #86: Apply LoRA, its model from Load Models with Klein 9B picked: the Klein 9B LoRA first,
    // the Klein 4B one (3072 wide) dimmed under "Other".
    void applyLoraListsTheLorasThatFitFirst() {
        QTemporaryDir models;
        const auto header = [](const QJsonObject &shapes) {
            QJsonObject tensors;
            for (auto it = shapes.begin(); it != shapes.end(); ++it)
                tensors.insert(it.key(), QJsonObject{{"dtype", "F16"}, {"shape", it.value()}, {"data_offsets", QJsonArray{0, 0}}});
            const QByteArray json = QJsonDocument(tensors).toJson(QJsonDocument::Compact);
            QByteArray out;
            for (int i = 0; i < 8; ++i)
                out.append(char((quint64(json.size()) >> (8 * i)) & 0xff));
            return out + json;
        };
        const QByteArray klein9b = header({{"txt_in.weight", QJsonArray{4096, 12288}},
                                           {"img_in.weight", QJsonArray{4096, 128}},
                                           {"double_blocks.0.img_attn.proj.weight", QJsonArray{4096, 4096}}});
        QVERIFY(test::writeFixtureFile(models.filePath("diffusion_models/klein9b.safetensors"), klein9b));
        const auto lora = [&](int width) {
            return header({{"diffusion_model.double_blocks.0.img_attn.proj.lora_A.weight", QJsonArray{16, width}},
                           {"diffusion_model.double_blocks.0.img_attn.proj.lora_B.weight", QJsonArray{width, 16}}});
        };
        QVERIFY(test::writeFixtureFile(models.filePath("loras/a-klein4b.safetensors"), lora(3072)));
        QVERIFY(test::writeFixtureFile(models.filePath("loras/b-klein9b.safetensors"), lora(4096)));
        const QByteArray document = R"({"fugue": 1,
          "graph": {"nodes": {
            "models": {"type": "fugue/load-models", "version": "1.0.0",
              "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "name": "klein9b.safetensors", "hash": "HASH"}}},
            "lora": {"type": "fugue/apply-lora", "version": "1.0.0", "inputs": {"model": {"from": "models.model"}}}}},
          "layout": {"nodes": {"models": {"pos": [20, 20]}, "lora": {"pos": [360, 20]}},
                     "view": {"center": [480, 340], "zoom": 1}}})";
        WidgetApp app(QByteArray(document).replace("HASH", sha256(klein9b).toUtf8()).constData());
        app.model.widgets()->setModelRoots({models.path()});
        app.model.widgets()->setModelSource([](const QString &, const QStringList &,
                                               std::function<void(QList<WidgetEdit::Model>)> done) { done({}); });
        app.model.widgets()->setCatalog(ModelCatalog()); // the picker's own rows, not the shipped Download rows
        QVERIFY(app.open());
        app.click(app.in("lora", "lora"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        const auto rows = [&] {
            QStringList out;
            for (const QVariant &entry : menu->property("entries").toList()) {
                const QVariantMap e = entry.toMap();
                out << (e.value("heading").toBool() ? "# " : "") + e.value("text").toString()
                           + (e.value("dim").toBool() ? " (dim)" : "");
            }
            return out;
        };
        QTRY_COMPARE(rows(), (QStringList{"# Fits klein9b", "b-klein9b", "# Other",
                                          "a-klein4b (dim)", "Type a name…"}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<folder> (#714): Apply LoRAs with two rows (the second off) and its empty "Add LoRA" row, beside the chain
    // of Apply LoRA nodes it replaces, in both node styles, dark and light, and right to left. Pictures only; nothing is asserted.
    void applyLorasLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        const char *graph = R"({"fugue": 1,
          "graph": {"nodes": {
            "models": {"type": "fugue/load-models", "version": "1.0.0",
              "inputs": {"diffusion_model": {"resource": "fugue/diffusion-model", "name": "flux-2-klein-9b.safetensors"}}},
            "one": {"type": "fugue/apply-lora", "version": "1.0.0",
              "inputs": {"model": {"from": "models.model"}, "lora": {"resource": "fugue/lora", "name": "detail-tweaker.safetensors"},
                         "strength": 0.8}},
            "two": {"type": "fugue/apply-lora", "version": "1.0.0",
              "inputs": {"model": {"from": "one.model"}, "lora": {"resource": "fugue/lora", "name": "ink-style.safetensors"}}},
            "stack": {"type": "fugue/apply-loras", "version": "1.0.0",
              "inputs": {"model": {"from": "models.model"},
                         "lora_1": {"resource": "fugue/lora", "name": "detail-tweaker.safetensors"}, "strength_1": 0.8,
                         "lora_2": {"resource": "fugue/lora", "name": "ink-style.safetensors"}, "enabled_2": false}}}},
          "layout": {"nodes": {"models": {"pos": [20, 120]}, "one": {"pos": [330, 20]}, "two": {"pos": [620, 20]},
                               "stack": {"pos": [330, 260]}},
                     "view": {"center": [470, 300], "zoom": 1}}})";
        struct Shot {
            const char *theme;
            const char *style;
            const char *tag;
            Qt::LayoutDirection direction;
        };
        for (const Shot &each : {Shot{"catppuccin", "compact", "compact-dark", Qt::LeftToRight},
                                 Shot{"catppuccin-latte", "compact", "compact-light", Qt::LeftToRight},
                                 Shot{"catppuccin", "flat", "flat-dark", Qt::LeftToRight},
                                 Shot{"catppuccin-latte", "flat", "flat-light", Qt::LeftToRight},
                                 Shot{"catppuccin", "compact", "compact-rtl", Qt::RightToLeft}}) {
            const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
            App app(load(graph), {}, canvas_test::Look{each.theme, 8, each.style});
            QVERIFY(app.open());
            QGuiApplication::setLayoutDirection(each.direction);
            app.window->resize(1000, 640);
            app.workflows.dismissNotice();
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QString("%1/apply-loras-%2.png").arg(out, each.tag)));
        }
    }

    void onFirstRunThePickerListsThePairedHostsModelsByHost() {
        // No providers.json, this machine with only text models, studio paired and running
        // two image models, lab paired and offline (spec 8.2's default): the real model
        // source, in the real window.
        test::PairedHome home;
        WidgetApp app(R"({"fugue": 1,
          "graph": {"nodes": {"generate": {"type": "fugue/generate-image", "version": "1.0.0",
                                           "inputs": {"prompt": "a lighthouse"}}}},
          "layout": {"nodes": {"generate": {"pos": [20, 20]}}, "view": {"center": [480, 340], "zoom": 1}}})");
        QVERIFY(app.open());
        app.click(app.in("generate", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QObject *menu = app.popup("widgetMenu");
        QTRY_VERIFY(menu->property("entries").toList().size() == 7);
        QStringList rows;
        for (const QVariant &entry : menu->property("entries").toList()) {
            const QVariantMap e = entry.toMap();
            rows << (e.value("heading").toBool() ? "# " : "") + e.value("text").toString()
                        + (e.value("detail").toString().isEmpty() ? QString() : " | " + e.value("detail").toString());
        }
        QCOMPARE(rows, (QStringList{"Any ready model", "# lab", "Z-Image Turbo | host offline", "# studio",
                                    "FLUX.2 Klein 4B", "Z-Image Turbo", "Type a name…"}));
        // What a model that is not ready needs, under its name.
        QVERIFY(menu->property("entries").toList().at(2).toMap().value("note").toString().contains("Turn on lab"));
        bool noteShown = false;
        QList<QQuickItem *> todo{menu->property("contentItem").value<QQuickItem *>()};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "widgetMenuNote" && at->isVisible() && at->height() > 0
                && at->property("text").toString().contains("Turn on lab"))
                noteShown = true;
            todo << at->childItems();
        }
        QVERIFY(noteShown);
        // Down skips the headings: lab's model, then studio's first.
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QCOMPARE(app.stored("generate", "model"),
                 QJsonValue(QJsonObject{{"resource", "fugue/image-model"}, {"name", "flux2-klein-4b-sdcpp-cuda"}}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void withNoModelThePickerSaysHowToGetOne() {
        WidgetApp app(R"({"fugue": 1,
          "graph": {"nodes": {"edit": {"type": "fugue/edit-image", "version": "1.0.0", "inputs": {"instruction": "x"}}}},
          "layout": {"nodes": {"edit": {"pos": [20, 20]}}, "view": {"center": [480, 340], "zoom": 1}}})");
        app.model.widgets()->setModelSource([](const QString &, const QStringList &capabilities,
                                               std::function<void(QList<WidgetEdit::Model>)> done) {
            QCOMPARE(capabilities, QStringList{"image.edit"});
            done({});
        });
        QVERIFY(app.open());
        app.click(app.in("edit", "model"));
        QTRY_VERIFY2(app.menuOpen(), qPrintable(app.warnings.join('\n')));
        QStringList rows;
        for (const QVariant &entry : app.popup("widgetMenu")->property("entries").toList())
            rows << entry.toMap().value("text").toString();
        QCOMPARE(rows, (QStringList{"Any ready model",
                                    "No image model available: start one in omarchy-local-ai or add a provider",
                                    "Type a name…"}));
        // The line that says so is no entry that is off: it keeps full contrast (a row that is off is drawn at half).
        app.window->grabWindow();
        bool said = false;
        QList<QQuickItem *> todo{app.popup("widgetMenu")->property("contentItem").value<QQuickItem *>()};
        while (!todo.isEmpty()) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "widgetMenuText" && at->isVisible() && at->property("text").toString().startsWith("No image model")) {
                said = true;
                QCOMPARE(at->opacity(), 1.0);
            }
            todo << at->childItems();
        }
        QVERIFY(said);
        app.key(Qt::Key_Escape);
    }

    // A node keeps its width, so a long file name is cut in its middle and keeps its extension, on a linked item's row and in a
    // line's well; each row's tooltip says it whole.
    void aCutFileNameKeepsItsEnd() {
        const QString name = QStringLiteral("pasted-20261129-202809-b0d879669f.png");
        const QByteArray graph = QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "picture": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/%1"}},
            "enc": {"type": "fugue/text-encode", "version": "1.3.0", "inputs": {"references": [{"from": "picture.image"}]}},
            "all": {"type": "io.example.widgets/all", "version": "1.0.0", "inputs": {"name": "%1"}}}},
            "layout": {"nodes": {"picture": {"pos": [20, 20]}, "enc": {"pos": [300, 20]}, "all": {"pos": [580, 20]}},
                       "view": {"center": [480, 340], "zoom": 1}}})").arg(name).toUtf8();
        WidgetApp app(graph.constData());
        QVERIFY(app.open());
        QTRY_VERIFY(canvas_test::item(app.window->contentItem(), "itemSource"));
        QQuickItem *source = canvas_test::item(app.window->contentItem(), "itemSource");
        QQuickItem *value = canvas_test::item(app.widget("all", "name"), "widgetValue");
        for (QQuickItem *cut : {source, value}) {
            QTRY_VERIFY(cut->property("truncated").toBool());
            QCOMPARE(cut->property("elide").toInt(), int(Qt::ElideMiddle));
        }
        // A file's row shows the name alone, and still counts as cut, so the row's tooltip gives the path.
        QQuickItem *file = app.widget("picture", "file");
        QVERIFY(canvas_test::item(file, "widgetValue")->property("text").toString().startsWith(QStringLiteral("pasted-")));
        QVERIFY(file->property("valueCut").toBool());
    }

    void aLinkedInputShowsItsSourceAndTakesNoTyping() {
        WidgetApp app;
        QVERIFY(app.open());
        QQuickItem *linked = app.widget("join", "a");
        QVERIFY(linked);
        QCOMPARE(canvas_test::item(linked, "widgetValue")->property("text").toString(), QString("Prompt · Text"));
        // A click there is a click on the node.
        app.click(app.in("join", "a"));
        QVERIFY(!app.typing());
        QCOMPARE(app.model.selectedIds(), QStringList{"join"});
        // Once the link is out, the widget is back.
        app.model.disconnectInput("join", "a");
        QTRY_COMPARE(canvas_test::item(app.widget("join", "a"), "widgetValue")->property("text").toString(),
                     QString(""));
        app.click(app.in("join", "a"));
        QTRY_VERIFY(app.typing());
    }

    void collapsingTheNodeEndsTheEdit() {
        WidgetApp app;
        QVERIFY(app.open());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.screen(60, 30)); // select the node
        app.click(app.in("all", "name"));
        QTRY_VERIFY(app.typing());
        app.type("owl");
        app.key(Qt::Key_C, Qt::AltModifier); // node.collapse is not a field's key
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.stored("all", "name"), QJsonValue("owl"));
        // The typing and the collapse are a step each.
        QCOMPARE(app.steps(), 2);
        app.key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(app.stored("all", "name"), QJsonValue("owl"));
        QVERIFY(!app.model.document().layout.value("nodes").toObject().value("all").toObject().value("collapsed").toBool());
        // Bypass while typing (Ctrl+B is not a field's key): again a step each.
        app.click(app.in("all", "name"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_End);
        app.type("s");
        app.key(Qt::Key_B, Qt::ControlModifier);
        QTRY_VERIFY(!app.typing());
        QCOMPARE(app.steps(), 3);
        QCOMPARE(app.stored("all", "name"), QJsonValue("owls"));
        QCOMPARE(app.model.document().graph.nodes.value("all").mode, NodeMode::Bypass);
    }

    void anotherTabEndsTheEditWithoutWritingIntoIt() {
        WidgetApp app;
        QVERIFY(app.open());
        app.click(app.in("prompt", "text"));
        QTRY_VERIFY(app.typing());
        app.key(Qt::Key_End, Qt::ControlModifier);
        app.type(" in snow");
        app.key(Qt::Key_N, Qt::ControlModifier); // a new tab: the field's edit ends first
        QCOMPARE(app.workflows.count(), 2);
        QTRY_VERIFY(!app.typing());
        QVERIFY(app.model.document().graph.nodes.isEmpty());
        app.workflows.setCurrent(0);
        QCOMPARE(app.stored("prompt", "text"), QJsonValue("a red fox in snow"));
        QCOMPARE(app.steps(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

FUGUE_TEST_MAIN(TestCanvasWidgets, QGuiApplication)
#include "test_canvas_widgets.moc"
