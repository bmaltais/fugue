// Node search in the real window (Main.qml, offscreen): the double-click, Tab and Shift+A
// open it, a link let go on empty canvas opens it filtered, the keyboard picks a result,
// and Escape leaves the graph alone (spec 12.8, 12.4).

#include <QDir>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "search/node_search.h"
#include "qml_app.h"
#include "../window_grab.h"
#include "theme.h"
#include "translator.h"
#include "workflow/workflows.h"

using namespace fugue;

namespace {

QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

void typeText(QWindow *window, const QString &text) {
    for (const QChar c : text)
        QTest::keyClick(window, c.toLatin1());
}

const char *small = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [20, 100]}, "save": {"pos": [660, 300]}},
             "view": {"center": [480, 340], "zoom": 1}}
})";

// An Omarchy theme for the pictures; none (the defaults) otherwise.
QString themed(const QTemporaryDir &dir, const QString &name) {
    if (!name.isEmpty()) {
        QDir(dir.path()).mkpath("theme");
        for (const char *file : {"colors.toml", "light.mode"})
            QFile::copy("/usr/share/omarchy/themes/" + name + "/" + file, dir.filePath(QString("theme/") + file));
    }
    return dir.path();
}
QString shotTheme;

struct App {
    QTemporaryDir dir;
    Translator translator{dir.path() + "/language"};
    Theme theme{themed(dir, shotTheme)};
    Registry registry;
    CanvasModel model{&registry};
    CommandRegistry commands;
    fugue::Workflows workflows{&model, &registry, &commands, {dir.path() + "/recovery", dir.path() + "/trust.json"}};
    QQmlApplicationEngine engine;
    QStringList warnings;
    QQuickWindow *window = nullptr;
    QQuickItem *canvas = nullptr;
    QQuickItem *world = nullptr;

    App() {
        theme.setNodeStyle("flat"); // these tests place the pointer on the Flat face's ports (docs/canvas-look.md 20.14)
        nodes::addBuiltinNodeTypes(registry);
        registerDefaultCommands(commands);
        commands.setContextActive("canvas", true);
        model.search()->registerCommands(commands);
        const Result<Document> loaded = Document::load(small);
        if (!loaded.ok())
            qFatal("fixture does not load");
        model.setDocument(loaded.value());
        QObject::connect(&engine, &QQmlEngine::warnings, [this](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        fugue::exposeToQml(engine, {&translator, &theme, &commands, &model, &workflows});
    }

    bool open() {
        theme.look()->setPreset({{"areaGap", 0.0}}); // no gap between cards: these tests measure the canvas (docs/canvas-look.md 20.21)
        engine.load(QUrl("qrc:/Main.qml"));
        if (engine.rootObjects().isEmpty())
            return false;
        window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        if (!QTest::qWaitForWindowExposed(window))
            return false;
        window->requestActivate();
        if (!QTest::qWaitForWindowActive(window))
            return false;
        canvas = item(window->contentItem(), "canvas");
        world = item(window->contentItem(), "world");
        return canvas && world;
    }

    // A world point in window coordinates.
    QPoint screen(qreal x, qreal y) const {
        return canvas->mapToScene(QPointF(world->x() + x * world->scale(), world->y() + y * world->scale())).toPoint();
    }
    NodeSearch *search() { return model.search(); }
    // The popup and its parts are children of the window object tree, not of its content.
    QObject *part(const QString &name) { return engine.rootObjects().first()->findChild<QObject *>(name); }
    // An item inside the result list (its delegates are visual children of the list).
    QQuickItem *inResults(const QString &name) {
        auto *list = qobject_cast<QQuickItem *>(part("searchResults"));
        return list ? item(list, name) : nullptr;
    }
    bool popupOpen() { return part("nodeSearch")->property("opened").toBool(); }
    int currentResult() { return part("searchResults")->property("currentIndex").toInt(); }
    QString resultType(int row) { return search()->results()->data(search()->results()->index(row), SearchResults::TypeId).toString(); }
    void dragLink(const QPoint &from, const QPoint &to) {
        QTest::mousePress(window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(window, from + (to - from) * i / 8);
        QTest::mouseRelease(window, Qt::LeftButton, {}, to);
    }
    bool fieldFocused() {
        QObject *field = part("searchField");
        return field && field->property("activeFocus").toBool();
    }
};

} // namespace

class TestNodeSearchWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void aDoubleClickOnEmptyCanvasOpensSearchWithTheQueryFocused() {
        App app;
        QVERIFY(app.open());
        QVERIFY(!app.popupOpen());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.popupOpen());
        QVERIFY(app.search()->active());
        QCOMPARE(app.search()->point(), QPointF(300, 600));
        QTRY_VERIFY(app.fieldFocused());
        QVERIFY(app.part("searchResults")->property("count").toInt() > 5);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aDoubleClickOnANodeDoesNotOpenIt() {
        App app;
        QVERIFY(app.open());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(100, 130));
        QTest::qWait(100);
        QVERIFY(!app.search()->active());
    }

    void typingFiltersAndEnterAddsTheNodeAtThePoint() {
        App app;
        QVERIFY(app.open());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.fieldFocused());
        typeText(app.window, "crop");
        QTRY_VERIFY(app.search()->count() >= 1);
        const int before = app.model.nodes()->rowCount();
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!app.popupOpen());
        QCOMPARE(app.model.nodes()->rowCount(), before + 1);
        const QString id = app.model.selectedIds().value(0);
        QCOMPARE(app.model.position(id), QPointF(300, 600));
        QCOMPARE(app.model.nodes()->data(app.model.nodes()->index(before), NodeList::TypeId).toString(),
                 QString("fugue/crop"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void downArrowMovesTheChoice() {
        App app;
        QVERIFY(app.open());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.fieldFocused());
        typeText(app.window, "image");
        QTRY_VERIFY(app.search()->count() >= 3);
        const QString second =
            app.search()->results()->data(app.search()->results()->index(1), SearchResults::TypeId).toString();
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_COMPARE(app.part("searchResults")->property("currentIndex").toInt(), 1);
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!app.popupOpen());
        const int last = app.model.nodes()->rowCount() - 1;
        QCOMPARE(app.model.nodes()->data(app.model.nodes()->index(last), NodeList::TypeId).toString(), second);
    }

    void escapeClosesAndAddsNothing() {
        App app;
        QVERIFY(app.open());
        const int before = app.model.nodes()->rowCount();
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.popupOpen());
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!app.popupOpen());
        QTRY_VERIFY(!app.search()->active());
        QCOMPARE(app.model.nodes()->rowCount(), before);
        // And it opens again.
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 620));
        QTRY_VERIFY(app.popupOpen());
    }

    void tabOpensSearchAtThePointer() {
        App app;
        QVERIFY(app.open());
        QTest::mouseMove(app.window, app.screen(250, 560));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(app.popupOpen());
        QVERIFY(qAbs(app.search()->point().x() - 250) < 2);
        QVERIFY(qAbs(app.search()->point().y() - 560) < 2);
    }

    void shiftAOpensSearchAtThePointer() {
        App app;
        QVERIFY(app.open());
        QTest::mouseMove(app.window, app.screen(400, 520));
        QTest::keyClick(app.window, Qt::Key_A, Qt::ShiftModifier);
        QTRY_VERIFY(app.popupOpen());
        QVERIFY(qAbs(app.search()->point().x() - 400) < 2);
    }

    void typingInTheSearchBoxDoesNotRunShortcuts() {
        // `q` quits, `n` and `l` are bare-letter commands; in the box they are letters.
        App app;
        QVERIFY(app.open());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.fieldFocused());
        typeText(app.window, "qnl");
        QCOMPARE(app.part("searchField")->property("text").toString(), QString("qnl"));
    }

    void aLinkLetGoOnEmptyCanvasOpensFilteredSearchAndAcceptingLinksIt() {
        App app;
        QVERIFY(app.open());
        // The prompt's text output (260, 144: 20 + 240 wide, 100 + 28 + 4 + 12) dragged to empty canvas.
        const QPoint from = app.screen(260, 144), to = app.screen(300, 600);
        QTest::mousePress(app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(app.window, from + (to - from) * i / 8);
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, to);
        QTRY_VERIFY(app.popupOpen());
        QCOMPARE(app.search()->link().value("node").toString(), QString("prompt"));
        QVERIFY(app.part("searchFilter")->property("visible").toBool());
        // Nodes with no text input are left out.
        QTRY_VERIFY(app.fieldFocused());
        typeText(app.window, "brightness");
        QTRY_COMPARE(app.search()->count(), 0);
        QTRY_VERIFY(app.part("noResults")->property("visible").toBool());
        for (int i = 0; i < 10; ++i)
            QTest::keyClick(app.window, Qt::Key_Backspace);
        typeText(app.window, "concat");
        QTRY_VERIFY(app.search()->count() > 0);
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!app.popupOpen());
        QCOMPARE(app.model.links()->rowCount(), 1);
        QCOMPARE(app.model.links()->data(app.model.links()->index(0), LinkList::FromNode).toString(),
                 QString("prompt"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #943: the Preview is chosen, so Enter links it; the arrows go row to row over the headings. The drop is low in the
    // window, so the popup is moved up over the pointer: the row under a resting pointer must not take the choice.
    void aDroppedOutputOffersPreviewFirstAndEnterLinksIt() {
        App app;
        QVERIFY(app.open());
        app.search()->noteAdded("fugue/text-concat");
        const QPoint drop(app.window->width() - 60, app.window->height() - 60); // the popup is moved in both ways
        app.dragLink(app.screen(260, 144), drop);
        QTRY_VERIFY(app.popupOpen());
        QTRY_VERIFY(app.fieldFocused());
        QTest::qWait(200); // the open transition, and any hover it brings
        QCOMPARE(app.currentResult(), 0);
        QCOMPARE(app.resultType(0), QString("fugue/preview"));
        QCOMPARE(app.resultType(1), QString("fugue/text-concat"));
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_COMPARE(app.currentResult(), 1);
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_COMPARE(app.currentResult(), 2); // past the first category heading
        QTest::keyClick(app.window, Qt::Key_Up);
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_COMPARE(app.currentResult(), 0);
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!app.popupOpen());
        QCOMPARE(app.model.links()->rowCount(), 1);
        const QString added = app.model.links()->data(app.model.links()->index(0), LinkList::ToNode).toString();
        QCOMPARE(app.model.selectedIds(), QStringList{added});
        QCOMPARE(app.model.links()->data(app.model.links()->index(0), LinkList::ToPort).toString(), QString("value"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #948: opened low in a small window, the popup grows while it fades in and is moved up to keep its footer inside.
    void searchOpenedLowStaysInsideTheWindow_data() {
        QTest::addColumn<bool>("dropped");
        QTest::newRow("plain") << false;
        QTest::newRow("dropped wire") << true;
    }
    void searchOpenedLowStaysInsideTheWindow() {
        QFETCH(bool, dropped);
        App app;
        QVERIFY(app.open());
        app.window->resize(900, 600);
        QTRY_COMPARE(app.window->contentItem()->height(), 600.0);
        const QPoint low(app.window->width() / 2, app.window->height() - 60);
        if (dropped)
            app.dragLink(app.screen(260, 144), low);
        else
            QTest::mouseDClick(app.window, Qt::LeftButton, {}, low);
        QTRY_VERIFY(app.popupOpen());
        QTest::qWait(200);
        QCOMPARE(app.currentResult(), 0); // the popup came up under the pointer, which rests
        auto *popup = app.part("nodeSearch");
        const qreal y = popup->property("y").toReal(), height = popup->property("height").toReal();
        QVERIFY2(y >= 0 && y + height <= app.window->height(),
                 qPrintable(QString("y %1 + height %2 in %3").arg(y).arg(height).arg(app.window->height())));
        if (const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR"); !shots.isEmpty()) {
            QTest::qWait(200);
            QDir().mkpath(shots);
            QVERIFY(test_support::grab(app.window).save(shots + "/low-" + (dropped ? "dropped" : "plain") + ".png"));
        }
        // A pointer that moves takes the row it is on.
        auto *list = qobject_cast<QQuickItem *>(app.part("searchResults"));
        const QPoint over = list->mapToScene(QPointF(list->width() / 2, list->height() / 2)).toPoint();
        QTest::mouseMove(app.window, over);
        QTest::mouseMove(app.window, over + QPoint(4, 0));
        QTRY_VERIFY(app.currentResult() > 0);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<folder>: a dropped image output's results, dark and light, for a person to look at.
    void savesThePicturesOfADroppedLink() {
        const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (shots.isEmpty())
            QSKIP("FUGUE_SHOT_DIR is not set");
        QDir().mkpath(shots);
        const auto restore = qScopeGuard([] { shotTheme.clear(); });
        for (const auto &[tag, theme] : {std::pair{"dark", "ethereal"}, std::pair{"light", "flexoki-light"}}) {
            shotTheme = theme;
            App app;
            QVERIFY(app.open());
            const QString load = app.model.addNode("fugue/load-image", 20, 300);
            for (const char *type : {"fugue/resize", "fugue/crop", "fugue/save-image"})
                app.search()->noteAdded(type);
            const auto picture = [&](const QString &name) {
                QTest::qWait(400);
                return test_support::grab(app.window).save(shots + "/" + name + "-" + tag + ".png");
            };
            app.search()->openFromLink({{"node", load}, {"port", "image"}, {"output", true}}, 300, 100);
            QTRY_VERIFY(app.popupOpen());
            QVERIFY(picture("from-output"));
            app.search()->close();
            QTRY_VERIFY(!app.popupOpen());
            app.search()->openFromLink({{"node", "save"}, {"port", "image"}, {"output", false}}, 300, 100);
            QTRY_VERIFY(app.popupOpen());
            QVERIFY(picture("from-input"));
        }
    }

    void aResultShowsCategoryPortsAndVersion() {
        App app;
        QVERIFY(app.open());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.fieldFocused());
        typeText(app.window, "resize");
        QTRY_VERIFY(app.search()->count() >= 1);
        QTRY_VERIFY(app.inResults("resultCategory"));
        QCOMPARE(app.inResults("resultCategory")->property("text").toString(), QString("Image › Transform · fugue"));
        const QString version = app.registry.nodeType("fugue/resize")->version.toString(); // shown with its zero parts dropped: 1.0.0 is "v1"
        QCOMPARE(app.inResults("resultVersion")->property("text").toString(), QString("v%1").arg(QString(version).remove(QRegularExpression("(\\.0)+$"))));
        auto *ports = app.inResults("resultPorts");
        QVERIFY(ports);
        QVERIFY(ports->childItems().size() >= 4); // the image and size inputs, an output
    }

    // Right to left the popup is the left to right one mirrored: the glyph, the query and the Esc key stand in the other order, the query's
    // hint at the field's start (where the typed text goes), and a result reads tile, name and category, ports and version from the right.
    void thePopupMirrorsRightToLeft_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void thePopupMirrorsRightToLeft() {
        QFETCH(bool, mirrored);
        App app;
        QVERIFY(app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft); // after open: the window's translator sets it from the language
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.popupOpen());
        QTRY_VERIFY(app.fieldFocused());
        const auto box = [&](QQuickItem *it) { return QRectF(it->mapToScene(QPointF(0, 0)), QSizeF(it->width(), it->height())); };
        const auto named = [&](const char *name) {
            auto *it = qobject_cast<QQuickItem *>(app.part(name));
            if (!it)
                qFatal("no %s", name);
            return box(it);
        };
        const auto near = [](qreal a, qreal b) { return qAbs(a - b) < 0.5; };
        // Read again until the popup has laid out.
        const auto fieldRow = [&] {
            const QRectF glyph = named("searchGlyph"), field = named("searchField"), esc = named("searchEsc"), hint = named("searchHint");
            if (app.part("searchField")->property("effectiveHorizontalAlignment").toInt() != (mirrored ? int(Qt::AlignRight) : int(Qt::AlignLeft)))
                return false; // the query's text starts at the start edge, as the hint
            return mirrored ? glyph.left() >= field.right() - 0.5 && field.left() >= esc.right() - 0.5 && near(hint.right(), field.right())
                            : glyph.right() <= field.left() + 0.5 && field.right() <= esc.left() + 0.5 && near(hint.left(), field.left());
        };
        QTRY_VERIFY(fieldRow());
        typeText(app.window, "resize");
        QTRY_VERIFY(app.search()->count() >= 1);
        QTRY_VERIFY(app.inResults("resultVersion"));
        const auto resultRow = [&] {
            const QRectF name = box(app.inResults("resultName")), category = box(app.inResults("resultCategory")),
                         ports = box(app.inResults("resultPorts")), version = box(app.inResults("resultVersion"));
            return mirrored ? name.left() >= ports.right() - 0.5 && ports.left() >= version.right() - 0.5 && near(category.right(), name.right())
                            : name.right() <= ports.left() + 0.5 && ports.right() <= version.left() + 0.5 && near(category.left(), name.left());
        };
        QTRY_VERIFY(resultRow());
        if (const QString shots = qEnvironmentVariable("FUGUE_SHOT_DIR"); !shots.isEmpty()) { // FUGUE_SHOT_DIR=<folder>: the picture, for a person to look at
            QTest::qWait(400);
            QDir().mkpath(shots);
            QVERIFY(test_support::grab(app.window).save(shots + "/node-search-" + (mirrored ? "rtl" : "ltr") + ".png"));
        }
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void clickingAResultAddsIt() {
        App app;
        QVERIFY(app.open());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(300, 600));
        QTRY_VERIFY(app.fieldFocused());
        typeText(app.window, "blend");
        QTRY_VERIFY(app.search()->count() >= 1); // Stitch and its group have a Blend input too
        QTRY_VERIFY(app.inResults("searchResult"));
        auto *row = app.inResults("searchResult");
        const int before = app.model.nodes()->rowCount();
        const QPointF at = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, at.toPoint());
        QTRY_COMPARE(app.model.nodes()->rowCount(), before + 1);
    }
};

QTEST_MAIN(TestNodeSearchWindow)
#include "test_node_search_window.moc"
