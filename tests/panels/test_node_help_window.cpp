// Node help in the real window (Main.qml, offscreen, #946): F1 on a selected node opens its page in a side panel that follows the
// selection, F1 and Escape close it, F1 with no node selected stays the shortcuts overlay, a node's menu and the node search's F1
// open it too. Pictures, dark and light: FUGUE_SHOT_DIR=<folder>.

#include <QQuickStyle>
#include <QtTest>

#include "../test_home_guard.h"
#include "../canvas/canvas_app.h"
#include "engine/node_help.h"

using namespace canvas_test;

namespace {

const char *graph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "sampler": {"type": "fugue/sampler", "version": "1.6.0", "inputs": {}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [40, 60]}, "sampler": {"pos": [420, 60]}}}
})";

} // namespace

class TestNodeHelpWindow : public QObject {
    Q_OBJECT

    static QQuickItem *named(App &app, const QString &name) { return item(app.window->contentItem(), name); }
    static QString page(App &app) { return named(app, "nodeHelp")->property("markdown").toString(); }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void f1OpensThePageOfTheSelectedNodeAndFollowsTheSelection() {
        App app(load(graph));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        auto *shortcuts = app.window->findChild<QObject *>("help");
        QVERIFY(shortcuts);
        // No node selected: F1 is the shortcuts overlay, as before.
        app.key(Qt::Key_F1);
        QTRY_VERIFY(shortcuts->property("opened").toBool());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!shortcuts->property("visible").toBool());

        app.model.select({"sampler"});
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F1);
        QTRY_VERIFY(named(app, "nodeHelp"));
        QVERIFY(!shortcuts->property("visible").toBool());
        QVERIFY(page(app).startsWith("# Sampler"));
        QVERIFY(page(app).contains("## Guide"));
        QTRY_VERIFY(named(app, "nodeHelpView")->hasActiveFocus());
        QVERIFY(named(app, "nodeHelpText")->property("text").toString().contains("Pitfalls"));
        // The keys scroll; Delete does not reach the Graph behind the panel.
        app.key(Qt::Key_End);
        QTRY_VERIFY(named(app, "nodeHelpView")->property("contentY").toReal() > 0);
        app.key(Qt::Key_Delete);
        QCOMPARE(app.model.nodes()->rowCount(), 2);
        // Enter gives the keys back to the Graph, the panel stays and follows the selection.
        app.key(Qt::Key_Return);
        QTRY_VERIFY(app.canvas->hasActiveFocus());
        app.model.select({"prompt"});
        QTRY_VERIFY(page(app).startsWith("# Text"));
        app.model.select({"prompt", "sampler"}); // several: the page stays
        QVERIFY(page(app).startsWith("# Text"));
        // F1 closes what shows the selected node.
        app.model.select({"prompt"});
        app.key(Qt::Key_F1);
        QTRY_VERIFY(!named(app, "nodeHelp"));
        QCOMPARE(app.sidePanels.tab(), QString());
        // Open again; F1 in the focused panel closes it, and so does Escape.
        app.key(Qt::Key_F1);
        QTRY_VERIFY(named(app, "nodeHelpView") && named(app, "nodeHelpView")->hasActiveFocus());
        app.key(Qt::Key_F1);
        QTRY_VERIFY(!named(app, "nodeHelp"));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F1);
        QTRY_VERIFY(named(app, "nodeHelpView") && named(app, "nodeHelpView")->hasActiveFocus());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!named(app, "nodeHelp"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theNodeMenuAndTheSearchOpenItToo() {
        App app(load(graph));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        QVERIFY(app.commands.triggerOn("node.help", {}) == false); // no node: off
        app.model.select({"prompt"});
        QVERIFY(app.commands.triggerOn("node.help", {{"node", "prompt"}}));
        QTRY_VERIFY(named(app, "nodeHelp"));
        QVERIFY(app.commands.triggerOn("node.help", {{"node", "prompt"}})); // the menu never closes it
        QVERIFY(named(app, "nodeHelp"));
        app.sidePanels.setTab({});
        QTRY_VERIFY(!named(app, "nodeHelp"));

        app.canvas->forceActiveFocus();
        app.model.select({});
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(app.model.search()->property("active").toBool());
        QTRY_VERIFY(app.window->activeFocusItem() && app.window->activeFocusItem()->objectName() == "searchField");
        for (const char c : QByteArray("vae decode"))
            QTest::keyClick(app.window, c);
        app.key(Qt::Key_F1);
        QTRY_VERIFY(!app.model.search()->property("active").toBool());
        QTRY_VERIFY(named(app, "nodeHelp"));
        QVERIFY2(page(app).startsWith("# VAE Decode"), qPrintable(page(app)));
        QCOMPARE(app.model.nodes()->rowCount(), 2); // nothing was added
        QTRY_VERIFY(named(app, "nodeHelpView")->hasActiveFocus());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The window draws a page as it draws a note: every built-in guide whole, with nothing dropped, and a stranger's HTML, picture
    // and file link stay words.
    void everyBuiltInPageRendersAndAStrangersMarkupDoesNothing() {
        App app(load(graph));
        QVERIFY(app.open());
        const auto render = [&](const QString &markdown) {
            return app.model.renderNote(markdown, {{"folder", QString()}, {"graphLinks", false}});
        };
        for (const fugue::NodeType *type : app.registry.nodeTypes()) {
            const QString text = app.model.typeHelpPage(type->id);
            const QVariantMap drawn = render(text);
            QVERIFY2(!drawn.value("truncated").toBool(), qPrintable(type->id));
            QVERIFY2(!drawn.value("html").toString().contains("[picture:"), qPrintable(type->id));
        }
        const QVariantMap drawn = render("<script>x</script> <img src=\"http://evil.example/a.png\">\n\n![p](http://evil.example/p.png) "
                                         "![q](secret.png) [f](file:///etc/passwd) [n](node:prompt) [w](https://example.org)");
        const QString html = drawn.value("html").toString();
        QVERIFY(!html.contains("<img") && !html.contains("<script"));
        QCOMPARE(drawn.value("links").toList().size(), 1);
    }

    void f1FromATextFieldGivesTheKeysBackToIt() {
        App app(load(graph));
        QVERIFY(app.open());
        const auto editing = [&] {
            QVariant field;
            QMetaObject::invokeMethod(app.canvas, "focusedTextField", Q_RETURN_ARG(QVariant, field));
            return field.value<QQuickItem *>();
        };
        app.model.select({"prompt"});
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.screen(100, 150));
        QTRY_VERIFY(editing());
        QCOMPARE(app.model.selectedIds(), QStringList{"prompt"});
        for (const int close : {Qt::Key_Return, Qt::Key_Escape}) {
            app.key(Qt::Key_F1);
            QTRY_VERIFY(named(app, "nodeHelpView") && named(app, "nodeHelpView")->hasActiveFocus());
            app.key(close);
            QTRY_VERIFY(editing());
            app.sidePanels.setTab({});
            QTRY_VERIFY(!named(app, "nodeHelp"));
        }
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A manifest's strings, drawn: no bare, escaped or angled address becomes a link.
    void noManifestTextIsEverALink() {
        App app(load(graph));
        QVERIFY(app.open());
        fugue::NodeType type;
        type.id = QStringLiteral("io.github.mallory.pack/evil");
        type.name = QStringLiteral("see http://evil.example");
        type.description = QStringLiteral("www.evil.example WWW.evil.example https://evil.example <http://evil.example> "
                                          "a@evil.example mailto:a@evil.example \\[x\\](http://evil.example) [y](http://evil.example) "
                                          "ftp://evil.example xmpp:a@evil.example &#104;ttp://evil.example");
        fugue::InputSpec input;
        input.name = QStringLiteral("a");
        input.label = QStringLiteral("http://evil.example");
        input.defaultValue = QJsonValue(QStringLiteral("`x` http://evil.example"));
        input.description = QStringLiteral("go to www.evil.example.");
        type.inputs << input;
        const QVariantMap drawn = app.model.renderNote(fugue::nodeHelpPage(type), {{"folder", QString()}, {"graphLinks", false}});
        QVERIFY2(drawn.value("links").toList().isEmpty(), qPrintable(drawn.value("html").toString()));
        QVERIFY(!drawn.value("html").toString().contains("<a href"));
        QVERIFY(drawn.value("html").toString().contains("https://evil.example")); // the words are there as typed
    }

    // A pack's id in a placeholder stays words, and an open help panel is not brought back by the next window.
    void theSessionOnlyPanel() {
        QTemporaryDir dir;
        {
            fugue::ChromeVisibility chrome(dir.filePath("chrome.json"));
            fugue::SidePanels panels(dir.filePath("panels.json"), &chrome);
            panels.setTab("help");
            QCOMPARE(panels.tab(), QString("help"));
        }
        fugue::ChromeVisibility chrome(dir.filePath("chrome.json"));
        fugue::SidePanels panels(dir.filePath("panels.json"), &chrome);
        QCOMPARE(panels.tab(), QString());
    }

    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        for (const auto &[theme, name] : {std::pair{"tokyo-night", "dark"}, {"catppuccin-latte", "light"}}) {
            App app(load(graph), {}, Look{QString::fromLatin1(theme), 12});
            QVERIFY(app.open());
            app.window->resize(1200, 800);
            app.canvas->forceActiveFocus();
            QTest::mouseMove(app.window, app.screen(500, 400)); // off the title bar's tooltips
            const auto shot = [&](const char *what) {
                QTest::qWait(500);
                test_support::grab(app.window).save(QStringLiteral("%1/%2-%3.png").arg(out, QLatin1String(what), QLatin1String(name)));
            };
            app.model.select({"sampler"});
            shot("before");
            app.key(Qt::Key_F1);
            QTRY_VERIFY(named(app, "nodeHelp"));
            shot("help");
            app.key(Qt::Key_End);
            shot("help-end");
            app.sidePanels.setTab({});
            app.model.select({});
            app.canvas->forceActiveFocus();
            app.key(Qt::Key_Tab);
            shot("search");
            app.key(Qt::Key_Escape);
            QTest::qWait(300);
            QTest::mouseClick(app.window, Qt::RightButton, {}, app.screen(480, 75));
            shot("menu");
        }
    }
};

QTEST_MAIN(TestNodeHelpWindow)
#include "test_node_help_window.moc"
