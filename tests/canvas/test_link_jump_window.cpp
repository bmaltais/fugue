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

    static QPointF portAt(App &app, const QString &node, const QString &port, bool output) {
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
    static void point(App &app, const QString &node, const QString &port, bool output) {
        const QPointF at = portAt(app, node, port, output);
        QVERIFY(!at.isNull());
        QTest::mouseMove(app.window, app.screen(at.x() - 20, at.y() - 20)); // from off the port, so the move is seen
        QTest::mouseMove(app.window, app.screen(at.x(), at.y()));
        QTRY_COMPARE(app.canvas->property("hoverPort").toMap().value("node").toString(), node);
    }
    static void pointNowhere(App &app) {
        QTest::mouseMove(app.window, app.screen(560, 250));
        QTRY_VERIFY(app.canvas->property("hoverPort").toMap().isEmpty());
    }
    static QStringList selected(App &app) { return app.model.selectedIds(); }
    static QObject *popup(App &app) {
        for (QObject *o : app.window->findChildren<QObject *>("jumpMenu"))
            return o;
        // A Popup is not an item of the window's tree: look through the engine's objects.
        for (QObject *root : app.engine.rootObjects())
            if (QObject *found = root->findChild<QObject *>("jumpMenu"))
                return found;
        return nullptr;
    }
    static bool listOpen(App &app) {
        QObject *menu = popup(app);
        return menu && menu->property("visible").toBool();
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void jOnAnInputSocketGoesToItsSourceAndShiftJGoesBack() {
        App app(load(kGraph));
        QVERIFY(app.open());
        point(app, "gen", "prompt", false);
        app.key(Qt::Key_J);
        QTRY_COMPARE(selected(app), QStringList{"prompt"});
        QVERIFY(app.model.jumps()->canGoBack());
        app.key(Qt::Key_J, Qt::ShiftModifier);
        QTRY_COMPARE(selected(app), QStringList{"gen"});
        QVERIFY(!app.model.jumps()->canGoBack());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void jOnAnOutputWithTwoTargetsStepsAndTheMenuCommandOpensTheList() {
        App app(load(kGraph));
        QVERIFY(app.open());
        point(app, "prompt", "text", true);
        const QStringList order = [&] {
            QStringList ids;
            for (const QVariant &d : app.model.jumps()->destinations(app.canvas->property("hoverPort").toMap()))
                ids << d.toMap().value("node").toString();
            return ids;
        }();
        QCOMPARE(order, (QStringList{"gen", "join"}));
        app.key(Qt::Key_J);
        QTRY_COMPARE(selected(app), QStringList{"gen"});
        // The pointer is still where it was: the same port again steps on.
        point(app, "prompt", "text", true);
        app.key(Qt::Key_J);
        QTRY_COMPARE(selected(app), QStringList{"join"});
        // The command (the port's menu item) with the same port opens the list; Down and Enter pick.
        point(app, "prompt", "text", true);
        QVERIFY(app.commands.trigger("port.go-target"));
        QTRY_VERIFY(listOpen(app));
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!listOpen(app));
        QTRY_COMPARE(selected(app).size(), 1);
        QVERIFY(order.contains(selected(app).first()));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void jOnAListItemsRowGoesToThatItemsSource() {
        App app(load(kGraph));
        QVERIFY(app.open());
        // Find the second item's row by asking the model, as the pointer would hit it.
        const QPointF top = app.model.position("enc");
        QPointF row;
        for (qreal y = top.y(); y < top.y() + 400 && row.isNull(); y += 3) {
            const QVariantMap hit = app.model.listItemAt(top.x() + 50, y);
            if (hit.value("item").toInt() == 1 && hit.value("count").toInt() == 2)
                row = QPointF(top.x() + 50, y);
        }
        QVERIFY2(!row.isNull(), "no item row to point at");
        QTest::mouseMove(app.window, app.screen(row.x() - 15, row.y()));
        QTest::mouseMove(app.window, app.screen(row.x(), row.y()));
        QTRY_COMPARE(app.canvas->property("hoverItem").toMap().value("item").toInt(), 1);
        app.key(Qt::Key_J);
        QTRY_COMPARE(selected(app), QStringList{"b"});
    }

    // The sockets of a list input's rows are ports of their own: pointing at the second after the first is another port.
    void jOnTheSocketOfAnItemFollowsTheItemUnderThePointer() {
        App app(load(kGraph));
        QVERIFY(app.open());
        const QPointF top = app.model.position("enc");
        QMap<int, QPointF> socket;
        for (qreal y = top.y(); y < top.y() + 400; y += 2) {
            const QVariantMap hit = app.model.portAt(top.x(), y, 4);
            if (hit.value("node").toString() == "enc" && hit.value("port").toString() == "references" && hit.contains("item") && !socket.contains(hit.value("item").toInt()))
                socket.insert(hit.value("item").toInt(), QPointF(hit.value("x").toReal(), hit.value("y").toReal()));
        }
        QVERIFY2(socket.contains(0) && socket.contains(1), "the item sockets were not found");
        QTest::mouseMove(app.window, app.screen(socket[0].x() - 30, socket[0].y()));
        QTest::mouseMove(app.window, app.screen(socket[0].x(), socket[0].y()));
        QTRY_COMPARE(app.canvas->property("hoverPort").toMap().value("item").toInt(), 0);
        QTest::mouseMove(app.window, app.screen(socket[1].x(), socket[1].y()));
        QTRY_COMPARE(app.canvas->property("hoverPort").toMap().value("item").toInt(), 1);
        app.key(Qt::Key_J);
        QTRY_COMPARE(selected(app), QStringList{"b"});
    }

    // The jump moves the view under a pointer that does not: a port that lands under it is not the person's, and the key goes on.
    void jWithAStillPointerKeepsStepping() {
        App app(load(kGraph));
        QVERIFY(app.open());
        point(app, "prompt", "text", true);
        QStringList reached;
        for (int i = 0; i < 3; ++i) {
            app.key(Qt::Key_J);
            QTRY_COMPARE(selected(app).size(), 1);
            reached << selected(app).first();
            QTest::qWait(60); // the view settles under the pointer
        }
        QCOMPARE(reached, (QStringList{"gen", "join", "gen"}));
    }

    void jOnNothingDoesNothingAndWithANodeSelectedOffersItsLinks() {
        App app(load(kGraph));
        QVERIFY(app.open());
        pointNowhere(app);
        app.key(Qt::Key_J);
        QTest::qWait(50);
        QVERIFY(selected(app).isEmpty());
        QVERIFY(!listOpen(app));
        // The keyboard's way in: one node selected, no port under the pointer.
        app.model.select({"gen"});
        app.key(Qt::Key_J);
        QTRY_VERIFY(listOpen(app));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!listOpen(app));
        QCOMPARE(selected(app), QStringList{"gen"});
        // Down, Enter: the first entry is the input's source, the second the output's target.
        app.key(Qt::Key_J);
        QTRY_VERIFY(listOpen(app));
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QTRY_VERIFY(!listOpen(app));
        QTRY_VERIFY(selected(app) != QStringList{"gen"});
        QCOMPARE(selected(app).size(), 1);
        // A node with one link goes at once, with no list.
        app.model.select({"a"});
        app.key(Qt::Key_J);
        QTRY_COMPARE(selected(app), QStringList{"enc"});
        QVERIFY(!listOpen(app));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void jTypedInATextWidgetTypesAJ() {
        App app(load(kGraph));
        QVERIFY(app.open());
        QQuickItem *field = nullptr;
        QList<QQuickItem *> todo{app.window->contentItem()};
        while (!todo.isEmpty() && !field) {
            QQuickItem *at = todo.takeFirst();
            if (at->objectName() == "inputWidget" && at->property("nodeId").toString() == "prompt" && at->property("name").toString() == "text")
                field = at;
            todo << at->childItems();
        }
        QVERIFY(field);
        // A node is selected and linked, and the pointer is on a port: still the field's key.
        app.model.select({"prompt"});
        QTest::mouseClick(app.window, Qt::LeftButton, {}, field->mapToScene(QPointF(field->width() / 2, field->height() / 2)).toPoint());
        QTRY_VERIFY(app.commands.textFieldFocus());
        QTest::keyClick(app.window, Qt::Key_J);
        QTest::keyClick(app.window, 'J'); // Shift+J
        QTRY_VERIFY(app.model.document().graph.nodes.value("prompt").inputs.value("text").toJson().toString().contains("jJ"));
        QCOMPARE(selected(app), QStringList{"prompt"});
        QVERIFY(!listOpen(app));
        QVERIFY(!app.model.jumps()->canGoBack());
    }

    void jDoesNothingWhileADialogIsOpen() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"gen"});
        QVERIFY(app.commands.trigger("app.shortcuts")); // the shortcuts overlay: a modal popup
        QTest::qWait(100);
        app.key(Qt::Key_J);
        QTest::qWait(50);
        QVERIFY(!listOpen(app));
        QCOMPARE(selected(app), QStringList{"gen"});
        QVERIFY(app.commands.trigger("app.shortcuts")); // closed again
        QTest::qWait(100);
        // The same key works once it is closed.
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_J);
        QTRY_VERIFY(listOpen(app));
    }

    // The Canvas view's keys act on the picture: a key of the Graph is swallowed there (CanvasView's ShortcutOverride asks
    // actsOnGraph), and the 3D view claims the jump keys while it has the focus.
    void theCanvasViewAndThe3DViewKeepJFromTheGraph() {
        App app(load(kGraph));
        QVERIFY(app.open());
        QVERIFY(app.commands.actsOnGraph("port.jump"));
        QVERIFY(app.commands.actsOnGraph("port.back"));
        QCOMPARE(app.commands.ownerOfPress(Qt::Key_J, Qt::NoModifier), QStringLiteral("port.jump"));
        QCOMPARE(app.commands.ownerOfPress(Qt::Key_J, Qt::ShiftModifier), QStringLiteral("port.back"));
        QQmlComponent component(&app.engine, QUrl("qrc:/canvas/ViewportView.qml"));
        QVariantMap initial{{"look", QVariant::fromValue(app.theme.look())}};
        QScopedPointer<QObject> made(component.createWithInitialProperties(initial));
        QVERIFY2(made, qPrintable(component.errorString()));
        auto *view = qobject_cast<QQuickItem *>(made.data());
        view->setParentItem(app.window->contentItem());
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
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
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
        for (const Shot &each : {Shot{"catppuccin", "dark"}, Shot{"catppuccin-latte", "light"}}) {
            App app(load(kGraph), {}, Look{each.theme, 8});
            QVERIFY(app.open());
            point(app, "prompt", "text", true);
            QVERIFY(app.commands.trigger("port.go-target"));
            QTRY_VERIFY(listOpen(app));
            QTest::qWait(150);
            QVERIFY(test_support::grab(app.window).save(out + "/jump-list-" + each.name + ".png"));
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!listOpen(app));
            // The port's own menu: a right-click on an input's socket.
            const QPointF in = portAt(app, "gen", "prompt", false);
            QTest::mouseMove(app.window, app.screen(in.x(), in.y()));
            QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(in.x(), in.y()));
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(out + "/jump-menu-" + each.name + ".png"));
        }
    }
};

FUGUE_TEST_MAIN(TestLinkJumpWindow, QGuiApplication)
#include "test_link_jump_window.moc"
