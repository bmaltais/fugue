// Jumping along a link (#838) in the real window (Main.qml, offscreen), keys and pointer only: the focus rules decide this feature.
// J on the port under the pointer (an input's socket, an output with two targets, a list item's row), on nothing, with a node
// selected and no pointer on a port (the keyboard's way in: the node's links in a list); J typed in a text widget types a j;
// J does nothing while a 3D view has the focus, while a dialog is open, nor in the Canvas view (it acts on the Graph);
// Shift+J goes back. FUGUE_SHOT_DIR: pictures of the port menu and the list, dark and light.

#include <QQuickStyle>
#include <QtTest>

#include "canvas_app.h"
#include "look.h"
#include "../test_shard.h"
#include "../window_grab.h"

using namespace canvas_test;

namespace {

const QByteArray kGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a fox"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}}},
    "join": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "prompt.text"}}},
    "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/cat.png"}},
    "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "/pics/hat.png"}},
    "enc": {"type": "fugue/text-encode", "version": "1.3.0",
            "inputs": {"prompt": "x", "references": [{"from": "a.image"}, {"from": "b.image"}]}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [20, 20]}, "gen": {"pos": [340, 20]}, "save": {"pos": [660, 20]},
                       "join": {"pos": [340, 330]}, "a": {"pos": [20, 330]}, "b": {"pos": [20, 460]}, "enc": {"pos": [660, 330]}},
             "view": {"center": [480, 340], "zoom": 1}}
})";

} // namespace

class TestLinkJumpWindow : public QObject {
    Q_OBJECT

    // One window for the whole class (a window costs about 0.3 s to make); init() puts the document, the view, the pointer and the
    // focus back, waiting on each.
    std::unique_ptr<App> m_app;
    QPointF m_pan;

    App &app() { return *m_app; }
    static QPointF portIn(App &app, const QString &node, const QString &port, bool output) {
        const NodeList *nodes = app.model.nodes();
        for (int r = 0; r < nodes->rowCount(); ++r) {
            if (nodes->data(nodes->index(r), NodeList::NodeId).toString() != node)
                continue;
            for (const QVariant &p : nodes->data(nodes->index(r), output ? NodeList::Outputs : NodeList::Inputs).toList())
                if (p.toMap().value("name") == port)
                    return app.model.position(node)
                           + QPointF(output ? nodes->data(nodes->index(r), NodeList::Width).toReal() : 0, p.toMap().value("y").toReal());
        }
        return {};
    }
    // The pointer on a port: waits for the canvas to take it as the hovered one.
    void point(const QString &node, const QString &port, bool output) {
        const QPointF at = portIn(app(), node, port, output);
        QVERIFY(!at.isNull());
        QTest::mouseMove(app().window, app().screen(at.x() - 20, at.y() - 20)); // from off the port, so the move is seen
        QTest::mouseMove(app().window, app().screen(at.x(), at.y()));
        QTRY_COMPARE(app().canvas->property("hoverPort").toMap().value("node").toString(), node);
    }
    void pointNowhere() {
        QTest::mouseMove(app().window, app().screen(560, 250));
        QTRY_VERIFY(app().canvas->property("hoverPort").toMap().isEmpty());
        QTRY_VERIFY(app().canvas->property("hoverItem").toMap().isEmpty());
    }
    QStringList selected() { return app().model.selectedIds(); }
    // A popup is not an item of the window's tree: found through the engine's objects.
    QObject *named(const char *name) {
        for (QObject *root : app().engine.rootObjects())
            if (QObject *found = root->findChild<QObject *>(name))
                return found;
        return nullptr;
    }
    bool listOpen() {
        QObject *menu = named("jumpMenu");
        return menu && menu->property("visible").toBool();
    }

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        m_app = std::make_unique<App>(load(kGraph));
        QVERIFY(app().open());
        m_pan = app().pan();
    }
    void cleanupTestCase() { m_app.reset(); }
    void init() {
        app().model.setDocument(load(kGraph)); // no history, no selection, the text as it was
        app().model.setView(480, 340, 1);
        QMetaObject::invokeMethod(app().canvas, "applyView");
        QTRY_COMPARE(app().pan(), m_pan);
        app().canvas->forceActiveFocus();
        QTRY_VERIFY(!app().commands.textFieldFocus());
        QTRY_VERIFY(!listOpen());
        pointNowhere();
    }
    void cleanup() { QVERIFY2(app().warnings.isEmpty(), qPrintable(app().warnings.join('\n'))); }

    void jOnAnInputSocketGoesToItsSourceAndShiftJGoesBack() {
        point("gen", "prompt", false);
        app().key(Qt::Key_J);
        QCOMPARE(selected(), QStringList{"prompt"});
        QVERIFY(app().model.jumps()->canGoBack());
        app().key(Qt::Key_J, Qt::ShiftModifier);
        QCOMPARE(selected(), QStringList{"gen"});
        QVERIFY(!app().model.jumps()->canGoBack());
    }

    void jOnAnOutputWithTwoTargetsStepsAndTheMenuCommandOpensTheList() {
        point("prompt", "text", true);
        QStringList order;
        for (const QVariant &d : app().model.jumps()->destinations(app().canvas->property("hoverPort").toMap()))
            order << d.toMap().value("node").toString();
        QCOMPARE(order, (QStringList{"gen", "join"}));
        app().key(Qt::Key_J);
        QCOMPARE(selected(), QStringList{"gen"});
        // The pointer moves again to the same port: the same port steps on.
        point("prompt", "text", true);
        app().key(Qt::Key_J);
        QCOMPARE(selected(), QStringList{"join"});
        // The command (the port's menu item) with the same port opens the list; Down and Enter pick.
        point("prompt", "text", true);
        QVERIFY(app().commands.trigger("port.go-target"));
        QTRY_VERIFY(listOpen());
        app().key(Qt::Key_Down);
        app().key(Qt::Key_Return);
        QTRY_VERIFY(!listOpen());
        QCOMPARE(selected().size(), 1);
        QVERIFY(order.contains(selected().first()));
    }

    void jOnAListItemsRowGoesToThatItemsSource() {
        // Find the second item's row by asking the model, as the pointer would hit it.
        const QPointF top = app().model.position("enc");
        QPointF row;
        for (qreal y = top.y(); y < top.y() + 400 && row.isNull(); y += 3) {
            const QVariantMap hit = app().model.listItemAt(top.x() + 50, y);
            if (hit.value("item").toInt() == 1 && hit.value("count").toInt() == 2)
                row = QPointF(top.x() + 50, y);
        }
        QVERIFY2(!row.isNull(), "no item row to point at");
        QTest::mouseMove(app().window, app().screen(row.x() - 15, row.y()));
        QTest::mouseMove(app().window, app().screen(row.x(), row.y()));
        QTRY_COMPARE(app().canvas->property("hoverItem").toMap().value("item").toInt(), 1);
        app().key(Qt::Key_J);
        QCOMPARE(selected(), QStringList{"b"});
    }

    // The sockets of a list input's rows are ports of their own: pointing at the second after the first is another port.
    void jOnTheSocketOfAnItemFollowsTheItemUnderThePointer() {
        const QPointF top = app().model.position("enc");
        QMap<int, QPointF> socket;
        for (qreal y = top.y(); y < top.y() + 400; y += 2) {
            const QVariantMap hit = app().model.portAt(top.x(), y, 4);
            if (hit.value("node").toString() == "enc" && hit.value("port").toString() == "references" && hit.contains("item") && !socket.contains(hit.value("item").toInt()))
                socket.insert(hit.value("item").toInt(), QPointF(hit.value("x").toReal(), hit.value("y").toReal()));
        }
        QVERIFY2(socket.contains(0) && socket.contains(1), "the item sockets were not found");
        QTest::mouseMove(app().window, app().screen(socket[0].x() - 30, socket[0].y()));
        QTest::mouseMove(app().window, app().screen(socket[0].x(), socket[0].y()));
        QTRY_COMPARE(app().canvas->property("hoverPort").toMap().value("item").toInt(), 0);
        QTest::mouseMove(app().window, app().screen(socket[1].x(), socket[1].y()));
        QTRY_COMPARE(app().canvas->property("hoverPort").toMap().value("item").toInt(), 1);
        app().key(Qt::Key_J);
        QCOMPARE(selected(), QStringList{"b"});
    }

    void jOnNothingDoesNothingAndWithANodeSelectedOffersItsLinks() {
        QSignalSpy asked(app().model.jumps(), &LinkJump::choiceAsked);
        QSignalSpy changed(&app().model, &CanvasModel::selectionChanged);
        app().key(Qt::Key_J); // keys act synchronously: nothing came of it
        QCOMPARE(asked.count(), 0);
        QCOMPARE(changed.count(), 0);
        QVERIFY(!listOpen());
        // The keyboard's way in: one node selected, no port under the pointer.
        app().model.select({"gen"});
        app().key(Qt::Key_J);
        QCOMPARE(asked.count(), 1);
        QTRY_VERIFY(listOpen());
        app().key(Qt::Key_Escape);
        QTRY_VERIFY(!listOpen());
        QCOMPARE(selected(), QStringList{"gen"});
        // Down, Enter: the first entry is the input's source, the second the output's target.
        app().key(Qt::Key_J);
        QTRY_VERIFY(listOpen());
        app().key(Qt::Key_Down);
        app().key(Qt::Key_Return);
        QTRY_VERIFY(!listOpen());
        QVERIFY(selected() != QStringList{"gen"});
        QCOMPARE(selected().size(), 1);
        // A node with one link goes at once, with no list.
        app().model.select({"a"});
        app().key(Qt::Key_J);
        QCOMPARE(selected(), QStringList{"enc"});
        QCOMPARE(asked.count(), 2);
    }

    void jTypedInATextWidgetTypesAJ() {
        QQuickItem *field = nullptr;
        QList<QQuickItem *> todo{app().window->contentItem()};
        while (!todo.isEmpty() && !field) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "inputWidget" && at->property("nodeId").toString() == "prompt" && at->property("name").toString() == "text")
                field = at;
            todo << at->childItems();
        }
        QVERIFY(field);
        // A node is selected and linked: still the field's key.
        app().model.select({"prompt"});
        QTest::mouseClick(app().window, Qt::LeftButton, {}, field->mapToScene(QPointF(field->width() / 2, field->height() / 2)).toPoint());
        QTRY_VERIFY(app().commands.textFieldFocus());
        QTest::keyClick(app().window, Qt::Key_J);
        QTest::keyClick(app().window, 'J'); // Shift+J
        QTRY_VERIFY(app().model.document().graph.nodes.value("prompt").inputs.value("text").toJson().toString().contains("jJ"));
        QCOMPARE(selected(), QStringList{"prompt"});
        QVERIFY(!listOpen());
        QVERIFY(!app().model.jumps()->canGoBack());
        app().key(Qt::Key_Escape);
        QTRY_VERIFY(!app().commands.textFieldFocus());
    }

    // A modal popup puts the window's shortcuts to sleep while it is shown, its exit transition included (CommandUi's `awake` follows
    // `visible`): a key is lost for that last moment, as it is for every command, and works once the popup is gone. Waited on, not timed.
    void jDoesNothingWhileADialogIsOpen() {
        QSignalSpy asked(app().model.jumps(), &LinkJump::choiceAsked);
        app().model.select({"gen"});
        QVERIFY(app().commands.trigger("app.shortcuts")); // the shortcuts overlay: a modal popup
        QObject *help = nullptr;
        QTRY_VERIFY((help = named("help")) && help->property("opened").toBool());
        app().key(Qt::Key_J);
        QCOMPARE(asked.count(), 0);
        QCOMPARE(selected(), QStringList{"gen"});
        QVERIFY(app().commands.trigger("app.shortcuts")); // closed again
        QTRY_VERIFY(!help->property("visible").toBool());
        app().canvas->forceActiveFocus();
        app().key(Qt::Key_J);
        QCOMPARE(asked.count(), 1);
        QTRY_VERIFY(listOpen());
        app().key(Qt::Key_Escape);
        QTRY_VERIFY(!listOpen());
    }

    // The 3D view claims the jump keys while it has the focus (ViewportView's ShortcutOverride); the Canvas view's keys are the Graph's
    // to refuse (test_link_jump asks actsOnGraph).
    void the3DViewKeepsJFromTheGraph() {
        QQmlComponent component(&app().engine, QUrl("qrc:/canvas/ViewportView.qml"));
        QVariantMap initial{{"look", QVariant::fromValue(app().theme.look())}};
        QScopedPointer<QObject> made(component.createWithInitialProperties(initial));
        QVERIFY2(made, qPrintable(component.errorString()));
        auto *view = qobject_cast<QQuickItem *>(made.data());
        view->setParentItem(app().window->contentItem());
        for (const auto &[key, modifiers] : {std::pair{Qt::Key_J, Qt::KeyboardModifiers()}, {Qt::Key_J, Qt::KeyboardModifiers(Qt::ShiftModifier)}}) {
            QKeyEvent event(QEvent::ShortcutOverride, key, modifiers);
            event.setAccepted(false);
            QCoreApplication::sendEvent(view, &event);
            QVERIFY2(event.isAccepted(), "the 3D view lets a jump key through to the Graph");
        }
        QKeyEvent other(QEvent::ShortcutOverride, Qt::Key_P, Qt::NoModifier);
        other.setAccepted(false);
        QCoreApplication::sendEvent(view, &other); // a key of the Graph's that is not a jump's keeps the old behavior (no cloud: not the view's)
        QVERIFY(!other.isAccepted());
        view->setParentItem(nullptr);
    }

    // FUGUE_SHOT_DIR=<folder>: the port's menu with the jump entries, and the list, dark and light.
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        struct Shot {
            const char *theme, *name;
        };
        m_app.reset();
        for (const Shot &each : {Shot{"catppuccin", "dark"}, Shot{"catppuccin-latte", "light"}}) {
            m_app = std::make_unique<App>(load(kGraph), std::function<void(fugue::Registry &)>{}, Look{each.theme, 8});
            QVERIFY(app().open());
            point("prompt", "text", true);
            QVERIFY(app().commands.trigger("port.go-target"));
            QTRY_VERIFY(listOpen());
            QVERIFY(test_support::grab(app().window).save(out + "/jump-list-" + each.name + ".png"));
            app().key(Qt::Key_Escape);
            QTRY_VERIFY(!listOpen());
            // The port's own menu: a right-click on an input's socket.
            const QPointF in = portIn(app(), "gen", "prompt", false);
            QTest::mouseMove(app().window, app().screen(in.x(), in.y()));
            QTest::mouseClick(app().window, Qt::RightButton, {}, app().screen(in.x(), in.y()));
            QVERIFY(test_support::grab(app().window).save(out + "/jump-menu-" + each.name + ".png"));
            m_app.reset();
        }
        m_app = std::make_unique<App>(load(kGraph)); // cleanupTestCase's own
    }
};

FUGUE_TEST_MAIN(TestLinkJumpWindow, QGuiApplication)
#include "test_link_jump_window.moc"
