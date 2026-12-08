// The PhotoCraft panel's window (#847, photocraft/PhotoCraftWindow.qml, offscreen, QTest events only): what shows in each state, Enter and
// Shift+Enter in the prompt, Escape, Get ready. The states themselves are test_photocraft_panel's; here a fake companion
// (tests/photocraft/fake_companion.sh) puts the panel in each one and the window is looked at.

#include <algorithm>

#include <QDir>
#include <QFile>
#include <QHash>
#include <QImage>
#include <QPointer>
#include <QQmlComponent>
#include <QQuickStyle>
#include <QTemporaryDir>
#include <QtTest>
#include <memory>

#include "../canvas/canvas_actions_rig.h"
#include "../canvas/canvas_app.h"
#include "../fugue_home_variables.h"
#include "../test_paths.h"
#include "../window_grab.h"
#include "own_knobs.h"
#include "engine/fugue_home.h"
#include "engine/project.h"
#include "photocraft/photocraft_panel.h"
#include "settings/project_model.h"

using namespace canvas_test;
using namespace fugue;

namespace {

// The item of that name that is shown (a hidden one is not looked at).
QQuickItem *shown(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = shown(child, name))
            return found;
    }
    return nullptr;
}

QQuickItem *find(QQuickWindow *window, const QString &name) { return shown(window->contentItem(), name); }

// The body scrolls: an item below or above what it shows is brought into view first, as a person scrolls to it.
void reveal(QQuickWindow *window, QQuickItem *item) {
    QQuickItem *body = shown(window->contentItem(), QStringLiteral("photoCraftBody"));
    if (!body || !body->isAncestorOf(item))
        return;
    const QPointF at = item->mapToItem(body, QPointF());
    const qreal y = body->property("contentY").toReal();
    if (at.y() < 0)
        body->setProperty("contentY", y + at.y());
    else if (at.y() + item->height() > body->height())
        body->setProperty("contentY", y + at.y() + item->height() - body->height());
}

// Whether the item lies whole within what the body shows now (not scrolled out above or below).
bool inView(QQuickWindow *window, QQuickItem *item) {
    QQuickItem *body = shown(window->contentItem(), QStringLiteral("photoCraftBody"));
    if (!body || !item)
        return false;
    const QPointF at = item->mapToItem(body, QPointF());
    return at.y() >= 0 && at.y() + item->height() <= body->height();
}

// A tap lands where the button is now: wait until a layout that is still moving (a row that appeared, a section that opened) has stopped.
void tap(QQuickWindow *window, QQuickItem *button) {
    reveal(window, button);
    QPointF last = button->mapToScene(QPointF());
    for (int still = 0, spins = 0; still < 3 && spins < 100; ++spins) {
        QTest::qWait(10);
        reveal(window, button);
        const QPointF now = button->mapToScene(QPointF());
        still = now == last ? still + 1 : 0;
        last = now;
    }
    QTest::mouseClick(window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
}

QString textOf(QQuickWindow *window, const QString &name) {
    QQuickItem *found = find(window, name);
    return found ? found->property("text").toString() : QString();
}

// The title of a KitNotice is its objectName + "Title".
QString noticeTitle(QQuickWindow *window, const QString &name) { return textOf(window, name + "Title"); }

void typeText(QQuickWindow *window, const char *text) {
    for (const char *c = text; *c; ++c)
        QTest::keyClick(window, *c);
}

// Chooses a list's entry by its value (the panel's WidgetMenu): opens it with its button, then picks the row.
void choose(QQuickWindow *window, const QString &button, const QString &menuName, const QString &value) {
    QQuickItem *opener = find(window, button);
    QVERIFY2(opener, qPrintable(button));
    tap(window, opener);
    QObject *menu = nullptr;
    QTRY_VERIFY((menu = window->findChild<QObject *>(menuName)) && menu->property("opened").toBool());
    const QVariantList entries = menu->property("entries").toList();
    for (int i = 0; i < entries.size(); ++i)
        if (entries.at(i).toMap().value("value").toString() == value) {
            QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, i));
            return;
        }
    QFAIL(qPrintable(QStringLiteral("no %1 in %2").arg(value, menuName)));
}

// An action: its segment of the action bar when it has one (Fill, Remove, Expand), else its row of the More menu.
void pickAction(QQuickWindow *window, const QString &name) {
    if (QQuickItem *segment = find(window, QStringLiteral("photoCraftAction-") + name)) {
        tap(window, segment);
        return;
    }
    choose(window, QStringLiteral("photoCraftActionMore"), QStringLiteral("photoCraftActionMenu"), name);
}

// Run on is a list under Options: the fold is opened first when it is closed.
void choosePlace(QQuickWindow *window, const QString &value) {
    if (!find(window, "photoCraftPlaces"))
        tap(window, find(window, "photoCraftOptions"));
    QTRY_VERIFY(find(window, "photoCraftPlaces"));
    choose(window, "photoCraftPlaces", "photoCraftPlaceMenu", value);
}

// The footer's end: the one primary of the state (or Cancel while a run goes), where it always is.
QQuickItem *primary(QQuickWindow *window) {
    for (const char *name : {"photoCraftGenerate", "photoCraftCancel", "photoCraftKeep", "photoCraftStart"})
        if (QQuickItem *button = find(window, QLatin1String(name)))
            return button;
    return nullptr;
}

// A picture of the window for a person to compare with the spec's mockup, only when FUGUE_SHOT_DIR names a folder: the states the hidden
// session cannot reach with a real Fugue (a stand-in place's question, models that are not here).
void shoot(QQuickWindow *window, const QString &name) {
    const QString folder = qEnvironmentVariable("FUGUE_SHOT_DIR");
    if (folder.isEmpty())
        return;
    QTest::qWait(50); // the layout and the images settle
    QVERIFY(test_support::grab(window).save(folder + QLatin1Char('/') + name + QStringLiteral(".png")));
}

void write(const QString &path, const QString &text) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(text.toUtf8());
}

// What an item is called in a failure: its objectName, else its text, else its type, with the named item it is in.
QString nameOf(QQuickItem *item) {
    QString name = item->objectName();
    if (name.isEmpty())
        name = item->property("text").toString().left(40);
    if (name.isEmpty())
        name = QString::fromLatin1(item->metaObject()->className());
    for (QQuickItem *up = item->parentItem(); up; up = up->parentItem())
        if (!up->objectName().isEmpty())
            return name + QStringLiteral(" (in ") + up->objectName() + QLatin1Char(')');
    return name;
}

// Every shown item that does not fit the window across (owner's test, 2026-12-08: Remove's description, the Margin field, the dice and the
// choosers' chevrons ran past the window's right edge), and every text that cannot fit its own width: a wrapped text with a word wider than
// it, or a text that neither wraps nor elides and is cut. Eliding is meant for open-ended words (a file or model name, a label in its
// column), never for a segment's word, a fixed choice ("Upsc…" for Upscale). Only the outermost item that does not fit is named: what is
// inside it is past the edge with it.
void misfits(QQuickItem *item, qreal windowWidth, QStringList &found) {
    for (QQuickItem *child : item->childItems()) {
        if (!child->isVisible() || child->opacity() <= 0)
            continue;
        if (child->width() > 0 && child->height() > 0) {
            const QRectF at = child->mapRectToScene(QRectF(0, 0, child->width(), child->height()));
            if (at.left() < -0.5 || at.right() > windowWidth + 0.5) {
                found << QStringLiteral("%1 spans %2 to %3").arg(nameOf(child)).arg(at.left()).arg(at.right());
                continue;
            }
            if (child->inherits("QQuickText")) {
                const bool wraps = child->property("wrapMode").toInt() != 0;
                const bool elides = child->property("elide").toInt() != 0;
                const qreal content = child->property("contentWidth").toReal();
                const qreal room = child->width() - child->property("leftPadding").toReal() - child->property("rightPadding").toReal();
                if ((wraps || !elides) && content > room + 0.5)
                    found << QStringLiteral("%1 is %2 wide in %3").arg(nameOf(child)).arg(content).arg(room);
                if (child->objectName() == QLatin1String("photoCraftSegmentLabel") && child->property("truncated").toBool())
                    found << QStringLiteral("%1 is cut").arg(nameOf(child));
            }
        }
        misfits(child, windowWidth, found);
    }
}

void fitsTheWindow(QQuickWindow *window, const QString &when) {
    QTest::qWait(30); // the layout settles
    QStringList found;
    misfits(window->contentItem(), window->width(), found);
    QVERIFY2(found.isEmpty(), qPrintable(when + QStringLiteral(": ") + found.join(QStringLiteral("; "))));
}

// The environment a root changes (FUGUE_HOME and the XDG folders), put back when it goes, so a test that enters a project leaves none behind.
struct SavedHome {
    QHash<QByteArray, QByteArray> values;
    QList<QByteArray> unset;
    SavedHome() {
        for (const char *variable : kFugueHomeVariables) {
            if (qEnvironmentVariableIsSet(variable))
                values.insert(variable, qgetenv(variable));
            else
                unset << variable;
        }
    }
    ~SavedHome() {
        for (auto it = values.cbegin(); it != values.cend(); ++it)
            qputenv(it.key().constData(), it.value());
        for (const QByteArray &variable : std::as_const(unset))
            qunsetenv(variable.constData());
    }
};

// The first misfit ends the test: what follows would tap where the controls are not.
#define FITS(when)                                                                                                                             \
    do {                                                                                                                                       \
        fitsTheWindow(window, when);                                                                                                           \
        if (QTest::currentTestFailed())                                                                                                        \
            return;                                                                                                                            \
    } while (false)

} // namespace

class TestPhotoCraftWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }
    void cleanup() {
        qunsetenv("FAKE_PC_DIR");
        qunsetenv("FUGUE_PHOTOCRAFT");
    }

    // The form is the chosen action's row and nothing else: the prompt, the seed and one chooser for each input show or not as the row says,
    // Generate is Generate for each of them, and a selection is asked for only by the actions that need one.
    void theFormChangesWithTheChosenAction() {
        QTemporaryDir scene;
        QTemporaryDir kept;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("status.json"), R"({"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 9, "height": 9}, "selection": null, "reason": null, "code": "no_selection"})");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setChoicePath(kept.filePath("photocraft.json"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        const auto pick = [&](const char *action) { pickAction(window, QLatin1String(action)); };
        const auto form = [&](bool prompt, bool seed, const QStringList &inputs) {
            QCOMPARE(bool(find(window, "photoCraftPrompt")), prompt);
            QCOMPARE(panel.showsSeed(), seed); // the seed is under Options
            for (const char *name : {"side", "amount", "method", "scale"})
                QCOMPARE(bool(find(window, QStringLiteral("photoCraftInput-") + QLatin1String(name))), inputs.contains(QLatin1String(name)));
        };

        // Fill: the prompt, the seed, no chooser; it needs a selection and says so.
        QTRY_VERIFY(find(window, "photoCraftActions"));
        QTRY_COMPARE(textOf(window, "photoCraftBlocker"), QStringLiteral("Select an area in PhotoCraft."));
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Generate")); // the action's verb (spec 4.3)
        form(true, true, {});
        QVERIFY(!find(window, "photoCraftDescription"));
        // Remove: no prompt and the seed; it needs a selection too.
        pick("remove");
        QTRY_VERIFY(find(window, "photoCraftAction-remove") && panel.action() == QStringLiteral("remove"));
        form(false, true, {});
        QCOMPARE(textOf(window, "photoCraftBlocker"), QStringLiteral("Select an area in PhotoCraft."));
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Remove"));
        QCOMPARE(textOf(window, "photoCraftDescription"), QStringLiteral("Removes what is selected and fills in from around it.")); // not an empty gap
        // Expand: no prompt, the seed, a side and an amount; no selection needed, so Generate is ready with none.
        pick("expand");
        QTRY_VERIFY(panel.action() == QStringLiteral("expand"));
        form(false, true, {"side", "amount"});
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Expand"));
        QVERIFY(find(window, "photoCraftInput-side-left") && find(window, "photoCraftInput-amount-50%"));
        QVERIFY(find(window, "photoCraftGenerate")->isEnabled());
        QVERIFY(!find(window, "photoCraftBlocker"));
        QCOMPARE(panel.inputs().at(0).toMap().value("current").toString(), QStringLiteral("right"));
        tap(window, find(window, "photoCraftInput-side-bottom"));
        QTRY_COMPARE(panel.inputs().at(0).toMap().value("current").toString(), QStringLiteral("bottom"));
        // Upscale: no prompt, no seed, a scale.
        pick("upscale");
        QTRY_VERIFY(panel.action() == QStringLiteral("upscale"));
        form(false, false, {"method", "scale"});
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Upscale"));
        // The fourth segment shows the rare action chosen by its glyph, its one name the tooltip.
        QCOMPARE(textOf(window, "photoCraftActionMore"), QStringLiteral("Upscale"));
        QCOMPARE(find(window, "photoCraftActionMore")->property("glyph").toString(), QStringLiteral("scaling"));
        QVERIFY(find(window, "photoCraftInput-method-best") && find(window, "photoCraftInput-scale-4x") && !find(window, "photoCraftInput-scale-3x"));
        tap(window, find(window, "photoCraftInput-method-best")); // Best detail offers 2× and 3×
        QTRY_VERIFY(find(window, "photoCraftInput-scale-3x") && !find(window, "photoCraftInput-scale-4x"));
        // Remove background: nothing but the button.
        pick("cutout");
        QTRY_VERIFY(panel.action() == QStringLiteral("cutout"));
        form(false, false, {});
        QVERIFY(find(window, "photoCraftGenerate")->isEnabled());
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Remove background")); // the More menu's name too
        // The choice is kept for the next open.
        QCOMPARE(panel.action(), QStringLiteral("cutout"));
        pick("fill");
        QTRY_VERIFY(panel.action() == QStringLiteral("fill"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("no-selection"));
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A run of three variations ends in a strip of them: a click shows one in PhotoCraft, Keep keeps it, and the refusals are in words. The count is
    // chosen in the form (only Fill has it) and the Repaint margin waits under a fold that is closed at first.
    // Expand's seven shapes do not fit side by side in the panel's width: one button with a menu, and only the rows that matter (#847).
    void aShapeChooserWithManyChoicesIsAMenuAndTheRowsThatDoNotMatterAreNotDrawn() {
        QTemporaryDir scene;
        QTemporaryDir kept;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("status.json"), R"({"connected": true, "version": "0.24.0", "document": {"name": "nook.jpg", "width": 9, "height": 9}, "selection": null, "reason": null, "code": "no_selection"})");
        write(scene.filePath("actions.json"), R"([{"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "optional", "seed": true, "result": "grow",
            "inputs": [{"name": "ratio", "choices": ["none", "original", "1:1", "5:4", "4:3", "3:2", "16:9"], "default": "none"},
                       {"name": "orientation", "choices": ["landscape", "portrait"], "default": "landscape", "only_when": {"input": "ratio", "choices": ["5:4", "4:3", "3:2", "16:9"]}},
                       {"name": "side", "choices": ["left", "right", "top", "bottom"], "default": "right", "only_when": {"input": "ratio", "choices": ["none"]}},
                       {"name": "amount", "choices": ["25%", "50%"], "default": "25%", "only_when": {"input": "ratio", "choices": ["none"]}}]}])");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setChoicePath(kept.filePath("photocraft.json"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_VERIFY(find(window, "photoCraftInputMenuButton-ratio"));
        QVERIFY(!find(window, "photoCraftInput-ratio")); // not seven stacked segments
        QCOMPARE(textOf(window, "photoCraftInputMenuButton-ratio"), QStringLiteral("One side"));
        QVERIFY(find(window, "photoCraftInput-side-left") && find(window, "photoCraftInput-amount-50%") && !find(window, "photoCraftInput-orientation-portrait"));
        tap(window, find(window, "photoCraftInputMenuButton-ratio"));
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = window->findChild<QObject *>("photoCraftInputMenu-ratio")) && menu->property("opened").toBool());
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, 6)); // 16:9
        QTRY_COMPARE(panel.inputs().at(0).toMap().value("current").toString(), QStringLiteral("16:9"));
        QTRY_VERIFY(find(window, "photoCraftInput-orientation-portrait"));
        QVERIFY(!find(window, "photoCraftInput-side-left") && !find(window, "photoCraftInput-amount-50%"));
        QCOMPARE(textOf(window, "photoCraftInputMenuButton-ratio"), QStringLiteral("16:9"));
    }

    // The Model of Fill sits under the Advanced fold: a button with what is chosen that opens Fugue's list (the action's own, the files here, the
    // catalog's not yet here), a choice in it is the panel's, and Model library… opens Fugue's own library in a window of its own.
    void theModelIsChosenUnderAdvancedAndTheModelLibraryOpens() {
        QTemporaryDir scene;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("actions.json"), R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "result": "layer",
             "inputs": [{"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"}])");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({});
        int listed = 0;
        panel.setModelChoices([&listed](const QString &) {
            ++listed;
            return QVariantList{QVariantMap{{"value", ""}, {"title", "flux-2-klein-4b-fp8"}, {"size", 4070624520LL}, {"here", true}, {"own", true}},
                                QVariantMap{{"value", "flux-2-klein-4b-Q4_K_M.gguf"}, {"title", "flux-2-klein-4b-Q4_K_M"}, {"size", 2500000000LL}, {"here", true}, {"own", false}},
                                QVariantMap{{"value", "flux-2-klein-4b-Q8_0.gguf"}, {"title", "FLUX.2 Klein 4B (Q8_0)"}, {"size", 4300644928LL}, {"here", false}, {"own", false}}};
        });
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QTRY_VERIFY(find(window, "photoCraftOptions")); // the Model alone is enough for the fold
        QVERIFY(!find(window, "photoCraftModelButton"));
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftModelButton"));
        QCOMPARE(textOf(window, "photoCraftModelButton"), QStringLiteral("flux-2-klein-4b-fp8 (default)"));
        // Its list: the own model, the file that is here, then what is not on this computer under its heading.
        tap(window, find(window, "photoCraftModelButton"));
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = window->findChild<QObject *>("photoCraftModelMenu")) && menu->property("opened").toBool());
        const QVariantList entries = menu->property("entries").toList();
        QStringList texts;
        for (const QVariant &entry : entries)
            texts << entry.toMap().value("text").toString();
        QCOMPARE(texts, (QStringList{"flux-2-klein-4b-fp8 (default)", "flux-2-klein-4b-Q4_K_M", "Not on this computer", "FLUX.2 Klein 4B (Q8_0)"}));
        QCOMPARE(entries.at(3).toMap().value("detail").toString(), QStringLiteral("Download, 4.3 GB"));
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, 1));
        QTRY_COMPARE(panel.modelInput().value("value").toString(), QStringLiteral("flux-2-klein-4b-Q4_K_M.gguf"));
        QTRY_COMPARE(textOf(window, "photoCraftModelButton"), QStringLiteral("flux-2-klein-4b-Q4_K_M"));
        // Model library… (in ⋯) is Fugue's own, in a window of its own that the panel keeps and raises.
        QVERIFY(!window->findChild<QObject *>("photoCraftModelLibraryWindow"));
        choose(window, "photoCraftMore", "photoCraftMoreMenu", "library");
        QObject *library = nullptr;
        QTRY_VERIFY((library = window->findChild<QObject *>("photoCraftModelLibraryWindow")) && library->property("visible").toBool());
        QCOMPARE(library->property("title").toString(), QStringLiteral("Fugue Model library"));
        QVERIFY(library->findChild<QObject *>("modelLibrarySearch"));
        // An action with no Model has neither the row nor the button (and no fold of its own).
        pickAction(window, "cutout");
        QTRY_VERIFY(!find(window, "photoCraftModelButton"));
        QVERIFY(!find(window, "photoCraftOptions"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void variationsAreChosenInTheWindow() {
        QTemporaryDir scene;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        QStringList previews;
        for (int i = 1; i <= 3; ++i) {
            QImage picture(80, 60, QImage::Format_RGB32);
            picture.fill(QColor::fromHsv(i * 100, 200, 200));
            previews << scene.filePath(QStringLiteral("preview-%1.png").arg(i));
            QVERIFY(picture.save(previews.last()));
        }
        write(scene.filePath("fill.script"), QStringLiteral("{\"event\": \"state\", \"state\": \"generating\"}\n"
                                                           "{\"event\": \"done\", \"layer\": \"Generative Fill\", \"document\": null, \"seconds\": {\"out\": 1, \"fugue\": 2, \"back\": 1}, "
                                                           "\"job\": \"3fa9c1\", \"visible\": 1, \"variations\": ["
                                                           "{\"index\": 1, \"layer\": \"Fill 1 (1 of 3)\", \"preview\": \"%1\", \"seed\": 7}, "
                                                           "{\"index\": 2, \"layer\": \"Fill 1 (2 of 3)\", \"preview\": \"%2\", \"seed\": 8}, "
                                                           "{\"index\": 3, \"layer\": \"Fill 1 (3 of 3)\", \"preview\": null, \"seed\": 9}]}\n")
                                                    .arg(previews.at(0), previews.at(1)));
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({});
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));

        // Fill has the count (one, as before) and the fold; the margin is not shown until the fold is opened, and Remove has no count.
        QTRY_VERIFY(find(window, "photoCraftVariations"));
        QVERIFY(find(window, "photoCraftVariations-1") && find(window, "photoCraftVariations-4") && !find(window, "photoCraftVariations-5"));
        QCOMPARE(panel.variationCount(), 1);
        QVERIFY(find(window, "photoCraftOptions"));
        QVERIFY(!find(window, "photoCraftInput-repaint_margin"));
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftInput-repaint_margin"));
        panel.setInput(QStringLiteral("repaint_margin"), QStringLiteral("20"));
        QTRY_COMPARE(find(window, "photoCraftInput-repaint_margin")->property("value").toDouble(), 20.0);
        QCOMPARE(find(window, "photoCraftInput-repaint_margin")->property("valueText").toString(), QStringLiteral("20%"));
        tap(window, find(window, "photoCraftAction-remove"));
        QTRY_VERIFY(!find(window, "photoCraftVariations"));
        QVERIFY(find(window, "photoCraftOptions")); // Remove has the margin too
        tap(window, find(window, "photoCraftAction-fill"));
        QTRY_VERIFY(find(window, "photoCraftVariations-3"));
        tap(window, find(window, "photoCraftVariations-3"));
        QTRY_COMPARE(panel.variationCount(), 3);

        // Generate: the review takes the form's place (spec 4.4 Variations): which is shown and its seed, its large picture, the strip of three with
        // the first marked, what was asked; Keep is the one primary.
        panel.setPrompt(QStringLiteral("a tall potted fern"));
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        const auto endOf = [window](const char *name) { QQuickItem *b = find(window, QLatin1String(name)); return b ? b->mapToScene(QPointF(b->width(), b->height())) : QPointF(); };
        const QPointF primaryEnd = endOf("photoCraftGenerate");
        const int height = window->height();
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftVariationsStrip"));
        QTRY_COMPARE(endOf("photoCraftKeep"), primaryEnd); // the frame stays through the review: Keep is where Generate was
        QCOMPARE(window->height(), height);
        QCOMPARE(textOf(window, "photoCraftVariationsTitle"), QStringLiteral("Variation 1 of 3"));
        QCOMPARE(textOf(window, "photoCraftVariationSeed"), QStringLiteral("seed 7"));
        QCOMPARE(textOf(window, "photoCraftVariationsCaption"), QStringLiteral("“\u2068a tall potted fern\u2069”"));
        QVERIFY(find(window, "photoCraftVariation-1") && find(window, "photoCraftVariation-2") && find(window, "photoCraftVariation-3") && !find(window, "photoCraftVariation-4"));
        QTRY_VERIFY(find(window, "photoCraftVariationPicture-1") && find(window, "photoCraftVariationPicture-2")); // a picture for each that has one
        QVERIFY(!find(window, "photoCraftVariationPicture-3"));                                                     // the third has its number alone
        QTRY_VERIFY(find(window, "photoCraftVariationPreview"));                                                    // the shown one, large
        QVERIFY(!find(window, "photoCraftGenerate") && !find(window, "photoCraftRun") && !find(window, "photoCraftResult"));
        QVERIFY(find(window, "photoCraftKeep")->property("primary").toBool());
        QVERIFY(find(window, "photoCraftKeepAll") && find(window, "photoCraftDiscard"));
        QVERIFY(!find(window, "photoCraftForm") && !find(window, "photoCraftActions")->isEnabled()); // the form waits for the choice
        const auto picks = [&scene] {
            QFile calls(scene.filePath("calls"));
            return calls.open(QIODevice::ReadOnly) ? QString::fromUtf8(calls.readAll()).count(QStringLiteral("start pick")) : -1;
        };

        // The keys (spec 4.5): → and ← step through them, a number shows that one; past the ends and the shown one's number ask nothing.
        QTest::keyClick(window, Qt::Key_Left);
        QTest::keyClick(window, Qt::Key_1);
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(textOf(window, "photoCraftVariationsTitle"), QStringLiteral("Variation 2 of 3"));
        QCOMPARE(textOf(window, "photoCraftVariationSeed"), QStringLiteral("seed 8"));
        QTest::keyClick(window, Qt::Key_3);
        QTRY_COMPARE(textOf(window, "photoCraftVariationsTitle"), QStringLiteral("Variation 3 of 3"));
        QVERIFY(find(window, "photoCraftVariationPreviewSpinner") == nullptr); // no picture: the canvas alone, no spinner
        QTest::keyClick(window, Qt::Key_Right);
        QTest::keyClick(window, Qt::Key_4);
        QTest::keyClick(window, Qt::Key_1);
        QTRY_COMPARE(textOf(window, "photoCraftVariationsTitle"), QStringLiteral("Variation 1 of 3"));
        QCOMPARE(picks(), 3);
        // A click shows another one in PhotoCraft and moves the mark.
        tap(window, find(window, "photoCraftVariation-2"));
        QTRY_COMPARE(textOf(window, "photoCraftVariationsTitle"), QStringLiteral("Variation 2 of 3"));
        QCOMPARE(picks(), 4);

        // Enter keeps the shown one: the strip goes, the words say which, Generate is back.
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!find(window, "photoCraftVariationsStrip"));
        QTRY_COMPARE(noticeTitle(window, "photoCraftResult"), QStringLiteral("Kept variation 2 as the layer “\u2068Fill 1\u2069”."));
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        QTRY_VERIFY(find(window, "photoCraftPrompt-edit")->hasActiveFocus()); // the prompt has the keys back

        // Another run, and PhotoCraft's picture was changed meanwhile: Shift+Enter keeps them all, refused in the companion's words (the run
        // finished: never "did not finish"), no strip, nothing kept.
        write(scene.filePath("keep.json"), R"({"event": "failed", "reason": "The picture was changed since the fill, so Fugue leaves it alone.", "code": "moved"})");
        write(scene.filePath("keep.exit"), "1");
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftVariationsStrip"));
        QTest::keyClick(window, Qt::Key_Return, Qt::ShiftModifier);
        QTRY_VERIFY(!find(window, "photoCraftVariationsStrip"));
        QTRY_COMPARE(noticeTitle(window, "photoCraftFailure"), QStringLiteral("The picture was changed since the fill, so Fugue leaves it alone."));
        {
            QFile calls(scene.filePath("calls"));
            QVERIFY(calls.open(QIODevice::ReadOnly));
            QVERIFY(QString::fromUtf8(calls.readAll()).contains(QStringLiteral("start keep 3fa9c1 all --json")));
        }
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());

        // A refusal that leaves them as they were: the strip stays, with the words, and Discard still ends it.
        write(scene.filePath("pick.json"), R"({"event": "failed", "reason": "Fugue could not show that variation.", "code": "failed"})");
        write(scene.filePath("pick.exit"), "1");
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftVariationsStrip"));
        tap(window, find(window, "photoCraftVariation-3"));
        QTRY_COMPARE(noticeTitle(window, "photoCraftVariationsProblem"), QStringLiteral("Fugue could not show that variation."));
        QCOMPARE(textOf(window, "photoCraftVariationsTitle"), QStringLiteral("Variation 1 of 3"));
        tap(window, find(window, "photoCraftDiscard"));
        QTRY_VERIFY(!find(window, "photoCraftVariationsStrip"));
        QTRY_COMPARE(noticeTitle(window, "photoCraftResult"), QStringLiteral("Discarded the variations. The picture is as it was."));
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Up and Down in the prompt walk the Canvas task bar's own history (#847): the real CanvasActions store, read through the keys in the real window,
    // and what the panel runs is in that store for the task bar's field too.
    void upAndDownInThePromptWalkTheTaskBarsOwnHistory() {
        QTemporaryDir scene;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", (fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh")).toUtf8());
        actions_test::Rig rig;
        rig.actions->remember(QStringLiteral("generative-fill"), QStringLiteral("a red umbrella")); // typed in the task bar earlier
        rig.actions->remember(QStringLiteral("generative-fill"), QStringLiteral("a fern"));
        rig.actions->remember(QStringLiteral("expand"), QStringLiteral("a wide beach"));
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({});
        panel.setHistory([&rig](const QString &action) { return rig.actions->history(action); },
                         [&rig](const QString &action, const QString &prompt) { rig.actions->remember(action, prompt); });
        rig.app.photoCraft = &panel;
        rig.app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(rig.app.open());
        QQuickWindow *window = rig.app.window;
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QQuickItem *edit = nullptr;
        QTRY_VERIFY((edit = find(window, "photoCraftPrompt-edit")));
        QTRY_VERIFY(edit->hasActiveFocus());
        const auto shows = [&](const QString &words) { QCOMPARE(edit->property("text").toString(), words); QCOMPARE(panel.prompt(), words); };
        QTest::keyClick(window, Qt::Key_Up);
        shows(QStringLiteral("a fern"));
        QTest::keyClick(window, Qt::Key_Up);
        shows(QStringLiteral("a red umbrella"));
        QTest::keyClick(window, Qt::Key_Up); // the oldest: it stays
        shows(QStringLiteral("a red umbrella"));
        QTest::keyClick(window, Qt::Key_Down);
        shows(QStringLiteral("a fern"));
        QTest::keyClick(window, Qt::Key_Down);
        shows(QString());
        // The person's own words keep the cursor's keys.
        typeText(window, "my words");
        QTest::keyClick(window, Qt::Key_Up);
        shows(QStringLiteral("my words"));
        for (int i = 0; i < 8; ++i)
            QTest::keyClick(window, Qt::Key_Backspace);
        shows(QString());
        // A run puts its words in the same store: the task bar's field would bring them back.
        write(scene.filePath("fill.script"), QStringLiteral("{\"event\": \"done\", \"layer\": \"Fill\", \"seconds\": {\"out\": 1, \"fugue\": 1, \"back\": 1}}\n"));
        typeText(window, "a lamp");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!panel.running() && !panel.resultKind().isEmpty());
        QCOMPARE(rig.actions->history(QStringLiteral("generative-fill")), (QStringList{"a lamp", "a fern", "a red umbrella"}));
        QCOMPARE(rig.actions->history(QStringLiteral("expand")), QStringList{"a wide beach"}); // another action's list is as it was
        rig.app.closeWindow(); // before the panel goes: the window reads it to its end
    }

    // The frame never moves (docs/photocraft-panel.md "Frame"): the window's height and the primary's place at the footer's end stay as they are across a
    // change of action, the Advanced fold, a run and its result; only the body's content changes. Each action keeps its own words.
    void theFrameStaysStillAndEachActionKeepsItsWords() {
        QTemporaryDir scene;
        QTemporaryDir kept;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("actions.json"), R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "result": "layer", "count": {"max": 4},
             "inputs": [{"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true},
                        {"name": "strength", "choices": [], "default": "100", "range": {"min": 10, "max": 100}, "advanced": true},
                        {"name": "size", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true}]},
            {"name": "remove", "fugue_action": "remove", "selection": "required", "prompt": "none", "seed": true, "result": "layer", "inputs": []},
            {"name": "create", "fugue_action": "create", "selection": "optional", "prompt": "required", "seed": true, "result": "document", "inputs": []}])");
        write(scene.filePath("fill.script"), "{\"event\": \"state\", \"state\": \"generating\"}\nwait\n");
        write(scene.filePath("places.json"), R"({"ok": true, "data": {"action": "generative-fill", "places": [
            {"name": "", "kind": "auto", "state": "unknown", "billed": false},
            {"name": "local", "kind": "local", "state": "ready", "billed": false},
            {"name": "gx10", "kind": "host", "state": "ready", "billed": false}]}})");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({});
        panel.setChoicePath(kept.filePath("photocraft.json"));
        panel.setPlacesProgram(fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_places_fugue.sh"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QTRY_VERIFY(primary(window) && find(window, "photoCraftActionMore") && panel.places()->shown());
        QCOMPARE(window->width(), 290);
        const int base = window->height();
        QVERIFY2(base >= 370 && base <= 390, qPrintable(QString::number(base))); // the review whole: its picture is 274 × 154
        // The frame is as tall as `height`, its least and most size with it (a tiling compositor floats it), and the primary ends the footer.
        int height = base;
        const auto still = [&](const char *when) {
            QTest::qWait(30); // a layout that would move has moved
            QQuickItem *button = primary(window);
            QVERIFY2(button, when);
            QCOMPARE(window->height(), height);
            QCOMPARE(window->minimumHeight(), height);
            QCOMPARE(window->maximumHeight(), height);
            const QPointF at = button->mapToScene(QPointF(button->width(), button->height()));
            QVERIFY2(qAbs(at.y() - (height - 1 - 8)) <= 1 && qAbs(at.x() - (window->width() - 1 - 8)) <= 1,
                     qPrintable(QStringLiteral("%1: the primary ends at %2,%3").arg(QLatin1String(when)).arg(at.x()).arg(at.y())));
        };
        still("ready");

        // Each action keeps its own words: Create's never show in Fill.
        tap(window, find(window, "photoCraftPrompt"));
        typeText(window, "a brass lamp");
        QCOMPARE(panel.prompt(), QStringLiteral("a brass lamp"));
        pickAction(window, "create");
        QTRY_COMPARE(panel.action(), QStringLiteral("create"));
        still("create");
        QTRY_COMPARE(find(window, "photoCraftPrompt-edit")->property("text").toString(), QString());
        tap(window, find(window, "photoCraftPrompt"));
        typeText(window, "a red barn");
        tap(window, find(window, "photoCraftAction-remove"));
        QTRY_COMPARE(panel.action(), QStringLiteral("remove"));
        still("remove");
        tap(window, find(window, "photoCraftAction-fill"));
        QTRY_COMPARE(panel.action(), QStringLiteral("fill"));
        QTRY_COMPARE(find(window, "photoCraftPrompt-edit")->property("text").toString(), QStringLiteral("a brass lamp"));
        pickAction(window, "create");
        QTRY_COMPARE(panel.prompt(), QStringLiteral("a red barn"));
        tap(window, find(window, "photoCraftAction-fill"));
        QTRY_COMPARE(panel.prompt(), QStringLiteral("a brass lamp"));
        // The keyboard reaches every action (spec 4.5): Shift+Tab from the prompt is More, Space opens it; Ctrl+1, 2 and 3 choose the
        // bar's actions and Ctrl+4 opens More, from the prompt too; the bar is one tab stop whose arrows choose.
        tap(window, find(window, "photoCraftPrompt"));
        QTest::keyClick(window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(find(window, "photoCraftActionMore")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Space);
        QPointer<QObject> menu;
        QTRY_VERIFY((menu = window->findChild<QObject *>("photoCraftActionMenu")) && menu->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!menu || !menu->property("opened").toBool()); // a closed menu is destroyed
        QTest::keyClick(window, Qt::Key_Backtab, Qt::ShiftModifier); // the bar, before More
        QTRY_VERIFY(find(window, "photoCraftActionBar")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(panel.action(), QStringLiteral("remove"));
        tap(window, find(window, "photoCraftAction-fill"));
        tap(window, find(window, "photoCraftPrompt"));
        QTest::keyClick(window, Qt::Key_3, Qt::ControlModifier);
        QTest::qWait(30);
        QCOMPARE(panel.action(), QStringLiteral("fill")); // this companion's bar is Fill and Remove: Ctrl+3 is nothing
        QTest::keyClick(window, Qt::Key_2, Qt::ControlModifier);
        QTRY_COMPARE(panel.action(), QStringLiteral("remove"));
        QTest::keyClick(window, Qt::Key_1, Qt::ControlModifier);
        QTRY_COMPARE(panel.action(), QStringLiteral("fill"));
        QTest::keyClick(window, Qt::Key_4, Qt::ControlModifier);
        QTRY_VERIFY((menu = window->findChild<QObject *>("photoCraftActionMenu")) && menu->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!menu || !menu->property("opened").toBool());
        QCOMPARE(panel.action(), QStringLiteral("fill"));

        // The fold, open and closed: the window grows down to Options, Run on (their last row) in view with no scrolling (owner,
        // 2026-12-08: "expand down to not hide options"), and back when they close.
        QQuickItem *body = find(window, "photoCraftBody");
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftInput-repaint_margin") && find(window, "photoCraftPlace"));
        QTRY_VERIFY(window->height() > base);
        const int grown = window->height();
        height = grown;
        still("advanced open");
        QCOMPARE(body->property("contentY").toReal(), 0.0);
        QVERIFY(!body->property("interactive").toBool()); // nothing to scroll
        QVERIFY(inView(window, find(window, "photoCraftPlace")));
        { // the slider fills its row to the panel's padding, its typed value inside it
            QQuickItem *value = find(window, "photoCraftInput-repaint_margin");
            QVERIFY(value);
            const qreal end = value->mapToScene(QPointF(value->width(), 0)).x();
            QVERIFY2(qAbs(end - (window->width() - 9)) <= 1, qPrintable(QStringLiteral("the value ends at %1, not at the padding").arg(end)));
        }
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(!find(window, "photoCraftInput-repaint_margin"));
        height = base;
        still("advanced closed");

        // A run (Cancel takes the primary's place), then its result: the window keeps the form's height, Options open.
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftPlace"));
        height = grown;
        still("advanced open again");
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftCancel"));
        QVERIFY(!find(window, "photoCraftGenerate"));
        still("running");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(find(window, "photoCraftResult"));
        QTRY_VERIFY(find(window, "photoCraftGenerate"));
        still("result");

        // A screen too short for the form: the window stops at it less a margin and the body scrolls; opening Options brings Run on into view.
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(!find(window, "photoCraftPlace"));
        window->setProperty("availableHeight", grown + 48 - 40);
        height = std::min(base, grown - 40);
        still("short screen, advanced closed");
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftPlace"));
        height = grown - 40;
        still("short screen, advanced open");
        QVERIFY(body->property("interactive").toBool());
        QTRY_VERIFY(inView(window, find(window, "photoCraftPlace")));
        QVERIFY(body->property("contentY").toReal() > 0);
        QVERIFY(find(window, "fugueScrollBar"));

        // The engine's one tooltip is PhotoCraft's only over this window: another of Fugue's windows keeps Fugue's look.
        QQmlComponent other(&app.engine);
        other.setData("import QtQuick\nimport QtQuick.Controls\nWindow { property var tip: ToolTip.toolTip; Item { objectName: \"elsewhere\" } }", QUrl());
        std::unique_ptr<QObject> elsewhere(other.create());
        QVERIFY2(elsewhere, qPrintable(other.errorString()));
        QObject *tip = elsewhere->property("tip").value<QObject *>();
        QVERIFY(tip);
        const QColor fugueInk = app.theme.look()->property("text").value<QColor>();
        const QColor craftInk = window->property("look").value<CanvasLook *>()->property("text").value<QColor>();
        QVERIFY(fugueInk != craftInk);
        const auto ink = [tip] { return tip->property("contentItem").value<QQuickItem *>()->property("color").value<QColor>(); };
        tip->setProperty("parent", QVariant::fromValue(find(window, "photoCraftMore")));
        QTRY_COMPARE(ink(), craftInk);
        tip->setProperty("parent", QVariant::fromValue(elsewhere->findChild<QQuickItem *>("elsewhere")));
        QTRY_COMPARE(ink(), fugueInk);
        tip->setProperty("parent", QVariant());
        elsewhere.reset();
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The person's own workflows have a heading of their own in More, after Whole picture (slice 5 D5).
    void ownWorkflowsHaveTheirOwnHeadingInMore() {
        QTemporaryDir scene;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("actions.json"), R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "result": "layer", "inputs": []},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"},
            {"name": "workflow", "fugue_action": "workflow", "selection": "optional", "prompt": "optional", "seed": true, "inputs": [], "result": "layer"}])");
        canvas::ActionEntry mine;
        mine.id = QStringLiteral("my-fill");
        mine.own = true;
        mine.action = canvas::Action{};
        mine.action->name = QStringLiteral("My fill");
        mine.graph.writes = QStringList{QStringLiteral("write")};
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({});
        panel.setOwnWorkflows([&] { return QList<canvas::ActionEntry>{mine}; });
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_VERIFY(panel.phaseName() == QLatin1String("ready") && find(window, "photoCraftActionMore"));
        tap(window, find(window, "photoCraftActionMore"));
        QPointer<QObject> menu;
        QTRY_VERIFY((menu = window->findChild<QObject *>("photoCraftActionMenu")) && menu->property("opened").toBool());
        QStringList texts;
        for (const QVariant &entry : menu->property("entries").toList())
            texts << entry.toMap().value("text").toString();
        QCOMPARE(texts, (QStringList{"Whole picture", "Remove background", "Your workflows", "My fill"}));
        QTest::keyClick(window, Qt::Key_Escape);
    }

    void eachStateShowsItsPieces() {
        QTemporaryDir scene;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        const QString fake = fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh");
        QTemporaryDir emptyBin;
        PhotoCraftPanel panel; // before the app: it outlives the window
        panel.setPollInterval(40);
        panel.setSearchPaths({emptyBin.path()});
        panel.setBundledFolder({}); // none shipped here: the notice is that of no companion at all
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        ModelsReadiness models;
        models.kind = ModelsReadiness::Kind::Ready;
        int fetched = 0;
        panel.setReadiness([&models](const QString &, const QString &) { return models; }, [&fetched](const QString &, const QString &) { ++fetched; });
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QCOMPARE(window->title(), QStringLiteral("Fugue PhotoCraft")); // fixed, for a window rule
        QCOMPARE(window->minimumWidth(), window->maximumWidth());      // a fixed size: a tiling compositor floats it at that size
        QCOMPARE(window->minimumHeight(), window->maximumHeight());
        QCOMPARE(window->height(), window->minimumHeight());
        QVERIFY(window->width() < 400);
        QVERIFY(panel.active()); // shown: the poll runs

        // No companion: said in plain words, with what to install; nothing can go.
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QTRY_VERIFY(find(window, "photoCraftProblem"));
        QCOMPARE(noticeTitle(window, "photoCraftProblem"), QStringLiteral("Fugue cannot reach PhotoCraft"));
        QCOMPARE(textOf(window, "photoCraftProblemBody"), QStringLiteral("The PhotoCraft companion is missing."));
        // What a machine said (a settings key, an environment variable) is only under Details, closed at first, with its copy button inside.
        QVERIFY(find(window, "photoCraftProblemDetailsToggle") && !find(window, "photoCraftProblemDetailsText"));
        tap(window, find(window, "photoCraftProblemDetailsToggle"));
        QTRY_VERIFY(find(window, "photoCraftProblemDetailsText"));
        QVERIFY(textOf(window, "photoCraftProblemDetailsText").contains(QStringLiteral("FUGUE_PHOTOCRAFT")));
        QVERIFY(find(window, "photoCraftProblemDetailsCopy"));
        QVERIFY(!find(window, "photoCraftStart"));
        QCOMPARE(textOf(window, "photoCraftStatus"), QStringLiteral("not connected"));
        QCOMPARE(textOf(window, "photoCraftRecheck"), QStringLiteral("Try again")); // the dead end has a way out, at the primary's place
        QVERIFY(!find(window, "photoCraftGenerate"));
        QVERIFY(!find(window, "photoCraftPrompt"));
        QVERIFY(!find(window, "photoCraftActions"));

        // PhotoCraft is not running: Start PhotoCraft.
        write(scene.filePath("down"), "");
        qputenv("FUGUE_PHOTOCRAFT", fake.toUtf8());
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("not-running"));
        QTRY_VERIFY(find(window, "photoCraftStart"));
        QCOMPARE(noticeTitle(window, "photoCraftProblem"), QStringLiteral("PhotoCraft is not open"));
        QVERIFY(!find(window, "photoCraftRecheck"));
        QVERIFY(find(window, "photoCraftStart")->isEnabled());
        QVERIFY(!find(window, "photoCraftGenerate") && !find(window, "photoCraftPrompt") && !find(window, "photoCraftActions")); // one notice and Start PhotoCraft, no dead form
        tap(window, find(window, "photoCraftStart"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));

        // A picture and a selection: the facts, and the prompt has the keyboard.
        QTRY_VERIFY(find(window, "photoCraftStatus"));
        QVERIFY(!find(window, "photoCraftProblem"));
        QCOMPARE(textOf(window, "photoCraftStatus"), QStringLiteral("\u2068nook.jpg\u2069 · 200 × 330")); // the version is ⋯'s
        QCOMPARE(panel.version(), QStringLiteral("0.23.1"));
        QQuickItem *edit = nullptr;
        QTRY_VERIFY((edit = find(window, "photoCraftPrompt-edit")));
        QTRY_VERIFY(edit->hasActiveFocus());
        QVERIFY(find(window, "photoCraftGenerate")->isEnabled()); // Fill needs no words: it fills from the surroundings
        QVERIFY(!find(window, "photoCraftBlocker"));
        QVERIFY(!find(window, "photoCraftModelsText")); // models that are here say nothing, as the task bar's status row
        QVERIFY(!find(window, "photoCraftGetReady"));
        // The seed is one field under Options: empty is Random, typed digits fix it, Up and Down step it, × empties it, the dice rolls one.
        // Closed, Options lists it in its header.
        QVERIFY(!find(window, "photoCraftSeed"));
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftSeed"));
        QVERIFY(panel.optionsOpen());
        QCOMPARE(textOf(window, "photoCraftSeed"), QString());
        QVERIFY(!find(window, "photoCraftSeedClear"));
        tap(window, find(window, "photoCraftSeed"));
        typeText(window, "42");
        QTRY_COMPARE(panel.seedText(), QStringLiteral("42"));
        QTest::keyClick(window, Qt::Key_Up);
        QTRY_COMPARE(textOf(window, "photoCraftSeed"), QStringLiteral("43"));
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(textOf(window, "photoCraftSeed"), QStringLiteral("41"));
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(!find(window, "photoCraftSeed"));
        QCOMPARE(textOf(window, "photoCraftOptionsSummary"), QStringLiteral("Seed 41"));
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftSeedClear"));
        tap(window, find(window, "photoCraftSeedClear"));
        QTRY_COMPARE(textOf(window, "photoCraftSeed"), QString());
        QVERIFY(panel.seedText().isEmpty());
        tap(window, find(window, "photoCraftSeedRoll"));
        QTRY_VERIFY(!textOf(window, "photoCraftSeed").isEmpty());
        panel.setSeedText(QString());
        tap(window, find(window, "photoCraftOptions"));
        QTRY_COMPARE(textOf(window, "photoCraftOptionsSummary"), QStringLiteral("All at default"));
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Generate"));
        QVERIFY(find(window, "photoCraftActions"));
        tap(window, find(window, "photoCraftPrompt"));

        // Shift+Enter is a new line; Enter runs.
        typeText(window, "a fern");
        QTest::keyClick(window, Qt::Key_Return, Qt::ShiftModifier);
        typeText(window, "in the corner");
        QCOMPARE(edit->property("text").toString(), QStringLiteral("a fern\nin the corner"));
        QCOMPARE(panel.prompt(), QStringLiteral("a fern\nin the corner"));
        QVERIFY(panel.running() == false);
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());

        const QString frame = scene.filePath("frame.png");
        QImage picture(64, 48, QImage::Format_RGB32);
        picture.fill(Qt::darkCyan);
        QVERIFY(picture.save(frame));
        write(scene.filePath("fill.script"), QStringLiteral("{\"event\": \"state\", \"state\": \"generating\"}\n"
                                                           "{\"event\": \"progress\", \"step\": 2, \"of\": 4, \"preview\": \"%1\"}\nwait\n").arg(frame));
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(panel.phaseName(), QStringLiteral("running"));

        // The fill is going: the run takes the form's place (spec 4.4 Running): what was asked, the frame, the step and its time, Cancel.
        QTRY_VERIFY(find(window, "photoCraftRun"));
        QCOMPARE(textOf(window, "photoCraftRunCaption"), QStringLiteral("“\u2068a fern\nin the corner\u2069”"));
        QTRY_COMPARE(textOf(window, "photoCraftRunWords"), QStringLiteral("Fugue is working · step 2 of 4"));
        QCOMPARE(textOf(window, "photoCraftRunTime"), QStringLiteral("0 s"));
        QTRY_VERIFY(find(window, "photoCraftPreview"));
        QVERIFY(!find(window, "photoCraftPreviewSpinner")); // the frame came: no spinner
        QVERIFY(find(window, "photoCraftCancel")->isEnabled());
        QVERIFY(!find(window, "photoCraftCancel")->property("primary").toBool()); // a calm outline: Cancel is safe
        QVERIFY(!find(window, "photoCraftGenerate"));
        QVERIFY(!find(window, "photoCraftForm") && !find(window, "photoCraftActions")->isEnabled());

        // Escape cancels the fill and goes no further.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(find(window, "photoCraftResult"));
        QCOMPARE(noticeTitle(window, "photoCraftResult"), QStringLiteral("Cancelled. The picture is as it was."));
        QVERIFY(!find(window, "photoCraftRun"));
        QVERIFY(window->isVisible());
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QTest::keyClick(window, Qt::Key_Escape); // nothing is going: nothing happens, and the window stays
        QVERIFY(window->isVisible());
        QCOMPARE(panel.phaseName(), QStringLiteral("ready"));
        QCOMPARE(panel.prompt(), QStringLiteral("a fern\nin the corner"));
        // The caption is about the picture as the run left it: changing the words takes it away (spec 4.4 Done).
        QVERIFY(find(window, "photoCraftResult"));
        typeText(window, "s");
        QTRY_VERIFY(!find(window, "photoCraftResult"));

        // A fill that could not be put back keeps its result: plain words (the run finished: never "did not finish"), the path under Details, Show file.
        write(scene.filePath("result.psd"), "psd");
        write(scene.filePath("fill.script"), QStringLiteral("{\"event\": \"failed\", \"reason\": \"Fugue's result is ready, but the picture changed size, so it was not pasted. "
                                                           "Fugue's result is kept in %1.\", \"saved_to\": \"%1\", \"code\": \"not_pasted\"}\n")
                                                 .arg(scene.filePath("result.psd")));
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_COMPARE(noticeTitle(window, "photoCraftFailure"), QStringLiteral("Fugue's result is ready, but the picture changed size, so it was not pasted."));
        QVERIFY(find(window, "photoCraftFailure")->property("details").toString().contains(scene.filePath("result.psd")));
        QVERIFY(!find(window, "photoCraftResult")); // the footer's caption is not the message's words again
        QTRY_VERIFY(find(window, "photoCraftShowFile"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(find(window, "photoCraftGenerate")->isEnabled());

        // Its × takes the failure away (one message at a time: the next one shows).
        tap(window, find(window, "photoCraftFailureDismiss"));
        QTRY_VERIFY(!find(window, "photoCraftFailure"));
        // Models that are not here: what is missing, and the primary is the download, with its size (spec 4.4 Models missing).
        models.kind = ModelsReadiness::Kind::Missing;
        models.missing = 3;
        models.size = QStringLiteral("8.9 GB");
        models.canFetch = true;
        panel.readinessChanged();
        QTRY_COMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Download 8.9 GB"));
        QCOMPARE(textOf(window, "photoCraftModelsText"), QStringLiteral("Generative fill needs 3 models (8.9 GB) the first time."));
        QVERIFY(find(window, "photoCraftGenerate")->isEnabled());
        QVERIFY(!find(window, "photoCraftBlocker")); // one message: the models say why, and the blocker is not said twice
        shoot(window, QStringLiteral("models-missing"));
        tap(window, find(window, "photoCraftGenerate"));
        QCOMPARE(fetched, 1);

        // Right to left: the row's buttons trade sides, as every Fugue window's do.
        models.kind = ModelsReadiness::Kind::Ready;
        panel.readinessChanged();
        QTRY_COMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Generate"));
        QTest::qWait(30); // the footer lays out the shorter word
        const qreal ltr = find(window, "photoCraftGenerate")->mapToScene(QPointF(0, 0)).x();
        QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_VERIFY(find(window, "photoCraftGenerate")->mapToScene(QPointF(0, 0)).x() < window->width() / 2);
        QVERIFY(ltr > window->width() / 2);
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);

        // The companion's list cannot be read: said, with Try again, and no form.
        write(scene.filePath("actions.json"), "not json");
        panel.refreshActions();
        QTRY_VERIFY(find(window, "photoCraftActionsProblem"));
        QCOMPARE(noticeTitle(window, "photoCraftActionsProblem"), QStringLiteral("Fugue could not read what the companion can do."));
        QVERIFY(!find(window, "photoCraftGenerate")->isEnabled() && !find(window, "photoCraftPrompt") && !find(window, "photoCraftActions"));
        QFile::remove(scene.filePath("actions.json"));
        QTRY_VERIFY(find(window, "photoCraftActionsAgain"));
        tap(window, find(window, "photoCraftActionsAgain"));
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        QVERIFY(!find(window, "photoCraftActionsProblem"));

        // Hidden: no more asking.
        window->hide();
        QTRY_VERIFY(!panel.active());
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A finished run's caption beside the primary at text size 12 is whole in two lines at most, a slow run's time and the dot before it on one
    // line (owner's screenshot, 2026-12-08: the "s" of "24.8 s" sat alone on a second line), and no form names a layer, a file or a prompt,
    // which gave way mid-word ("Opened “photo...oCraft · 6.0 s").
    void aFinishedRunsCaptionIsWhole() {
        QTemporaryDir scene;
        QTemporaryDir kept;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("actions.json"), R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": false, "result": "layer", "inputs": []},
            {"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "optional", "seed": false, "result": "grow",
             "inputs": [{"name": "ratio", "choices": ["none", "original", "16:9"], "default": "none"},
                        {"name": "orientation", "choices": ["landscape", "portrait"], "default": "landscape", "only_when": {"input": "ratio", "choices": ["16:9"]}},
                        {"name": "side", "choices": ["left", "right"], "default": "right", "only_when": {"input": "ratio", "choices": ["none"]}},
                        {"name": "amount", "choices": ["25%", "50%"], "default": "50%", "only_when": {"input": "ratio", "choices": ["none"]}}]},
            {"name": "create", "fugue_action": "create", "selection": "optional", "prompt": "required", "seed": false, "result": "document", "count": {"max": 4}, "inputs": []},
            {"name": "select", "fugue_action": "select-by-words", "selection": "optional", "prompt": "required", "seed": false, "inputs": [], "result": "selection"},
            {"name": "select-subject", "fugue_action": "select-subject", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "selection"},
            {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "result": "document", "inputs": []},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"}])");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setChoicePath(kept.filePath("photocraft.json"));
        Look look;
        look.textSize = 12;
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"), {}, look);
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        const QString seconds = QStringLiteral(R"("seconds": {"out": 1.2, "fugue": 122.4, "back": 1.2})"); // 124.8 s: a slow run's time is the widest
        struct Case { const char *action; const char *ratio; const char *prompt; int count; const char *done; const char *says; };
        const Case cases[] = {
            {"fill", nullptr, "remove the lamp post and the bench by the window", 1, R"("layer": "Remove the lamp post and the bench by the window",)", "Added a layer"},
            {"upscale", nullptr, nullptr, 1, R"j("document": "photo.png (upscaled 2x) - fp-upscale-ba5720-result.png",)j", "Opened in PhotoCraft"},
            {"create", nullptr, "a red barn", 2, R"j("documents": ["a red barn (1 of 2)", "a red barn (2 of 2)"],)j", "Opened 2 pictures"},
            {"select", nullptr, "the left flower pot on the window sill", 1, R"("selection": true,)", "Selected by words"},
            {"select-subject", nullptr, nullptr, 1, R"("selection": true,)", "Selected the subject"},
            {"cutout", nullptr, nullptr, 1, R"("layer": "Cutout",)", "Added a layer"},
            {"expand", "none", nullptr, 1, "", "Expanded right by 50%"},
            {"expand", "original", nullptr, 1, "", "Expanded to the original shape"},
            {"expand", "16:9", nullptr, 1, "", "Expanded to 16:9, landscape"},
        };
        for (const Case &c : cases) {
            const QString action = QLatin1String(c.action);
            pickAction(window, action);
            QTRY_COMPARE(panel.action(), action);
            if (c.ratio)
                panel.setInput(QStringLiteral("ratio"), QLatin1String(c.ratio));
            if (c.prompt)
                panel.setPrompt(QLatin1String(c.prompt));
            panel.setVariationCount(c.count);
            write(scene.filePath(action + ".script"), QStringLiteral(R"({"event": "done", %1 %2})").arg(QLatin1String(c.done), seconds) + "\n");
            QTRY_VERIFY(find(window, "photoCraftGenerate") && find(window, "photoCraftGenerate")->isEnabled());
            tap(window, find(window, "photoCraftGenerate"));
            QTRY_COMPARE(panel.resultText(), QLatin1String(c.says) + QStringLiteral(" · 124.8\u00A0s"));
            QTRY_VERIFY(find(window, "photoCraftResultTitle"));
            QQuickItem *caption = find(window, "photoCraftResultTitle");
            QVERIFY(caption->property("text").toString().endsWith(QStringLiteral("·\u00A0124.8\u00A0s")));
            QTRY_VERIFY(caption->property("lineCount").toInt() <= 2);
            QVERIFY2(!caption->property("truncated").toBool(), c.says);
            panel.setPrompt(QString());
            panel.setVariationCount(1);
        }
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A door in PhotoCraft (Fugue…, or an action that cannot run from there now, #847 slice 4) brings the window forward where it is the only
    // window, as `fugue photocraft` makes it (driven 2026-12-08: Fugue… left PhotoCraft focused): activated, and shown again when minimized or hidden.
    void aDoorBringsTheWindowForward() {
        QTemporaryDir scene;
        QTemporaryDir kept;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        PhotoCraftPanel panel;
        panel.setChoicePath(kept.filePath("photocraft.json"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QWindow photoCraft; // the window the person picked the door in
        photoCraft.resize(100, 100);
        photoCraft.show();
        photoCraft.requestActivate();
        QTRY_COMPARE(QGuiApplication::focusWindow(), &photoCraft);
        emit panel.raiseRequested();
        QTRY_COMPARE(QGuiApplication::focusWindow(), window);
        window->showMinimized();
        emit panel.raiseRequested();
        QTRY_VERIFY(window->visibility() != QWindow::Minimized);
        window->hide();
        emit panel.raiseRequested();
        QTRY_VERIFY(window->isVisible());
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Run on (#847 slice 6): the places Fugue lists are a chooser under Options, what Fugue says of the chosen one is the message, Generate says Download and
    // run where a host gets the models first, and a run that would pass a budget, send the picture off this computer or use a host's own file of a model's name
    // asks first. The question is a sheet in place of the form (spec 4.4 Question): Cancel has the focus, Enter does nothing, Escape is Cancel, the yes is
    // that run's alone and the next run asks again.
    void runOnIsAChoiceOfPlacesAndARunAsksFirstOnASheet() {
        QTemporaryDir scene;
        QTemporaryDir kept;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", fugueSourceDir().toUtf8() + "/tests/photocraft/fake_companion.sh");
        write(scene.filePath("fill.script"), "{\"event\": \"done\", \"layer\": \"Fill\", \"document\": null, \"seconds\": {\"out\": 1, \"fugue\": 2, \"back\": 1}}\n");
        // Options taller than the least window: it grows down to them when they open.
        write(scene.filePath("actions.json"), R"([{"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "result": "layer", "count": {"max": 4},
            "inputs": [{"name": "strength", "choices": [], "default": "100", "range": {"min": 10, "max": 100}, "advanced": true},
                       {"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true},
                       {"name": "size", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true},
                       {"name": "amount", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true}]},
            {"name": "remove", "fugue_action": "remove", "selection": "required", "prompt": "none", "seed": true, "result": "layer", "inputs": []}])");
        write(scene.filePath("places.json"), R"({"ok": true, "data": {"action": "generative-fill", "places": [
            {"name": "", "kind": "auto", "state": "unknown", "billed": false},
            {"name": "local", "kind": "local", "state": "ready", "billed": false},
            {"name": "gx10", "kind": "host", "state": "ready", "billed": false, "models": {"total": 3, "missing": 2, "missing_here": 0, "fetchable": 2, "size_bytes": 8351029224, "unknown_sizes": 0, "licenses": [], "problems": []}},
            {"name": "studio", "kind": "host", "state": "ready", "billed": false, "models": {"total": 3, "missing": 1, "missing_here": 0, "fetchable": 0, "size_bytes": 0, "unknown_sizes": 0, "licenses": [], "problems": [],
              "host_files": [{"model": "qwen3/Qwen3-4B-Q8_0.gguf", "file": "klein/Qwen3-4B-Q8_0.gguf", "size": 4280404704}]}},
            {"name": "Cloud", "kind": "cloud", "state": "ready", "billed": false, "off_machine": true, "allowed": false, "cost": {"kind": "about", "amount": "$0.02"},
             "budget": [{"instance": "Cloud", "state": "over", "budget_usd": 0.05, "spent_usd": 0.04, "reserved_usd": 0, "remaining_usd": 0.01, "estimate_usd": 0.02, "at_least": false, "percent": 120}]}]}})");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setChoicePath(kept.filePath("photocraft.json"));
        panel.setPlacesProgram(fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_places_fugue.sh"));
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_VERIFY(find(window, "photoCraftOptions") && panel.places()->shown());
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(find(window, "photoCraftPlace"));
        // Opening Options brings them into view, Run on (the last row) included, with no scrolling by the person (owner's test, 2026-12-08:
        // it opened below the fold of the fixed window).
        QTRY_VERIFY(inView(window, find(window, "photoCraftPlace")));
        QVERIFY(inView(window, find(window, "photoCraftOptions")));
        QCOMPARE(textOf(window, "photoCraftPlaces"), QStringLiteral("Automatic"));
        QVERIFY(!find(window, "photoCraftPlaceLine")); // Automatic says nothing
        QVERIFY(!find(window, "photoCraftPlaceChip"));
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Generate"));
        // This computer is where a run goes by default: no chip either (owner's test, 2026-12-08).
        choosePlace(window, "local");
        QTRY_COMPARE(textOf(window, "photoCraftPlaces"), QStringLiteral("This computer"));
        QVERIFY(!find(window, "photoCraftPlaceChip"));
        // A host that lacks models it can get: said, and Generate is Download and run; where it runs shows in the footer too.
        choosePlace(window, "gx10");
        QTRY_VERIFY(textOf(window, "photoCraftPlaceLine").startsWith(QStringLiteral("gx10 does not have 2 of the models for Generative fill")));
        QTRY_COMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Download and run"));
        QVERIFY(find(window, "photoCraftPlaceChip"));
        // A service off this computer that would pass its month: the line says the cost and where the picture goes; Generate asks first.
        choosePlace(window, "Cloud");
        QTRY_VERIFY(textOf(window, "photoCraftPlaceLine").contains(QStringLiteral("This run costs about $0.02.")));
        QVERIFY(textOf(window, "photoCraftPlaceLine").contains(QStringLiteral("Sends your picture and words to Cloud.")));
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        const QPointF primaryEnd = find(window, "photoCraftGenerate")->mapToScene(QPointF(find(window, "photoCraftGenerate")->width(), find(window, "photoCraftGenerate")->height()));
        const int height = window->height();
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftPlaceAsk"));
        QCOMPARE(textOf(window, "photoCraftPlaceAskTitle"), QStringLiteral("This run would go past a monthly budget"));
        QVERIFY(textOf(window, "photoCraftPlaceAskLine").contains(QStringLiteral("Cloud: this run costs $0.020")));
        QVERIFY(!find(window, "photoCraftForm") && !find(window, "photoCraftGenerate") && !find(window, "photoCraftPlaceLine")); // the sheet is the whole question
        QVERIFY(!find(window, "photoCraftActions")->isEnabled());
        QVERIFY(!find(window, "photoCraftPlaceAskYes")->property("primary").toBool());
        // The frame stays: the same height, and the yes ends where the primary ends.
        QCOMPARE(window->height(), height);
        QTRY_COMPARE(find(window, "photoCraftPlaceAskYes")->mapToScene(QPointF(find(window, "photoCraftPlaceAskYes")->width(), find(window, "photoCraftPlaceAskYes")->height())), primaryEnd);
        QTRY_VERIFY(find(window, "photoCraftPlaceAskCancel")->hasActiveFocus());
        shoot(window, QStringLiteral("question-sheet"));
        QTest::keyClick(window, Qt::Key_Return); // Enter does nothing here: never a yes, never a no
        QTest::keyClick(window, Qt::Key_Enter);
        const QString asked = panel.action();
        QTest::keyClick(window, Qt::Key_2, Qt::ControlModifier); // the question is for this action: the shortcut cannot swap it under the yes
        QVERIFY(find(window, "photoCraftPlaceAsk") && !panel.running());
        QCOMPARE(panel.action(), asked);
        tap(window, find(window, "photoCraftPlaceAskCancel")); // Cancel: the sheet goes and nothing runs
        QTRY_VERIFY(!find(window, "photoCraftPlaceAsk"));
        QVERIFY(!panel.running() && find(window, "photoCraftForm"));
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftPlaceAsk"));
        QTest::keyClick(window, Qt::Key_Escape); // Escape is Cancel
        QTRY_VERIFY(!find(window, "photoCraftPlaceAsk"));
        QVERIFY(!panel.running());
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftPlaceAsk"));
        tap(window, find(window, "photoCraftPlaceAskYes")); // Run anyway
        QTRY_COMPARE(panel.resultKind(), QStringLiteral("done"));
        {
            QFile calls(scene.filePath("calls"));
            QVERIFY(calls.open(QIODevice::ReadOnly));
            QVERIFY2(QString::fromUtf8(calls.readAll()).contains(QStringLiteral("--provider Cloud --allow-remote Cloud --over-budget Cloud --json")), "the yes is in the run's flags");
        }
        tap(window, find(window, "photoCraftGenerate")); // the yes was for that run alone
        QTRY_VERIFY(find(window, "photoCraftPlaceAsk"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!find(window, "photoCraftPlaceAsk"));

        // A host that has its own file of a model's name and another size: the window's question, and the yes is --use-host-files of that run.
        choosePlace(window, "studio");
        QTRY_VERIFY(textOf(window, "photoCraftPlaceLine").contains(QStringLiteral("studio has a file named klein/Qwen3-4B-Q8_0.gguf (4.3 GB)")));
        QCOMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Generate"));
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftPlaceAsk"));
        QCOMPARE(textOf(window, "photoCraftPlaceAskTitle"), QStringLiteral("Use the files studio has?"));
        QCOMPARE(textOf(window, "photoCraftPlaceAskLine"), QStringLiteral("studio has a file named klein/Qwen3-4B-Q8_0.gguf (4.3 GB). Use it?"));
        QCOMPARE(textOf(window, "photoCraftPlaceAskYes"), QStringLiteral("Use and run"));
        tap(window, find(window, "photoCraftPlaceAskYes"));
        const auto called = [&scene](const QString &what) {
            QFile calls(scene.filePath("calls"));
            return calls.open(QIODevice::ReadOnly) && QString::fromUtf8(calls.readAll()).contains(what);
        };
        QTRY_VERIFY2(called(QStringLiteral("--on studio --use-host-files --json")), "the yes is in the run's flags");
        QTRY_VERIFY(panel.resultKind() == QStringLiteral("done"));
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The header names the project the panel works in, as the full window's chip (`fugue photocraft` opens in the last-used one, and its
    // workflows are the ones under Your workflows), and says nothing in the Default. A long name is elided and never widens the window.
    void theHeaderNamesTheProjectOutsideTheDefault_data() {
        QTest::addColumn<int>("textSize");
        QTest::newRow("12") << 12;
        QTest::newRow("16") << 16;
    }
    void theHeaderNamesTheProjectOutsideTheDefault() {
        QFETCH(int, textSize);
        const SavedHome saved;
        QTemporaryDir dir;
        QTemporaryDir emptyBin;
        for (const char *variable : kFugueHomeVariables)
            qunsetenv(variable);
        for (const auto &[variable, folder] : {std::pair{"XDG_CONFIG_HOME", "base/config"}, std::pair{"XDG_DATA_HOME", "base/data"},
                                               std::pair{"XDG_STATE_HOME", "base/state"}, std::pair{"XDG_CACHE_HOME", "base/cache"},
                                               std::pair{"XDG_RUNTIME_DIR", "base/run"}})
            qputenv(variable, dir.filePath(QLatin1String(folder)).toLocal8Bit());
        QDir().mkpath(dir.filePath("base/run"));
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setSearchPaths({emptyBin.path()});
        panel.setBundledFolder({});
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        ProjectModel projects([](const LaunchSpec &) { return true; }); // nothing is started
        Look look;
        look.textSize = textSize;
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"), {}, look);
        app.photoCraft = &panel;
        app.projects = &projects;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QTRY_VERIFY(find(window, "photoCraftStatus"));
        QVERIFY(!find(window, "photoCraftProject")); // the Default: nothing to tell, as the chip

        const QString name = QStringLiteral("A project with a very long name indeed");
        const Result<ProjectEntry> made = createProject(name, dir.filePath("p/long"), {});
        QVERIFY2(made.ok(), "project not made");
        QVERIFY(setFugueHome(made->root, nullptr));
        projects.refresh();
        QQuickItem *label = nullptr;
        QTRY_VERIFY((label = find(window, "photoCraftProject")));
        QCOMPARE(label->property("text").toString(), name);
        QTRY_VERIFY(label->property("truncated").toBool()); // elided, never wider than its quarter
        QVERIFY(label->width() <= qreal(window->width()) / 4 + 0.5);
        QVERIFY(label->property("tip").toString().contains(name)); // whole in the tooltip
        QCOMPARE(window->title(), QStringLiteral("Fugue PhotoCraft")); // the title stays fixed, for a window rule
        FITS(QStringLiteral("a long project name"));
        shoot(window, QStringLiteral("project-%1").arg(textSize));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Every control and every line fits the 290 px window across, in every state, at text size 12 (the owner's, 2026-12-08) and larger: each
    // action with Options closed and open, a run, its result, the review, the question, the problems and a message (owner's test,
    // 2026-12-08: on Remove with Options open the description, the Margin field, the dice and the choosers' chevrons ran past the right edge).
    void everyControlFitsTheWindow_data() {
        QTest::addColumn<int>("textSize");
        QTest::newRow("12") << 12;
        QTest::newRow("16") << 16;
    }
    void everyControlFitsTheWindow() {
        QFETCH(int, textSize);
        QTemporaryDir scene;
        QTemporaryDir kept;
        QTemporaryDir emptyBin;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        const QString fake = fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh");
        // The companion's eight actions as it lists them, each with what it can show: Remove's margin and Model, Expand's shapes and sides,
        // Create's sizes, Upscale's choosers, a long model name.
        write(scene.filePath("actions.json"), R"([
            {"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "result": "layer", "count": {"max": 4},
             "inputs": [{"name": "strength", "choices": [], "default": "100", "range": {"min": 10, "max": 100}, "advanced": true},
                        {"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true},
                        {"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]},
            {"name": "remove", "fugue_action": "remove", "selection": "required", "prompt": "none", "seed": true, "result": "layer",
             "inputs": [{"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true},
                        {"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]},
            {"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "optional", "seed": true, "result": "grow",
             "inputs": [{"name": "ratio", "choices": ["none", "original", "1:1", "5:4", "4:3", "3:2", "16:9"], "default": "none"},
                        {"name": "orientation", "choices": ["landscape", "portrait"], "default": "landscape", "only_when": {"input": "ratio", "choices": ["5:4", "4:3", "3:2", "16:9"]}},
                        {"name": "side", "choices": ["left", "right", "top", "bottom"], "default": "right", "only_when": {"input": "ratio", "choices": ["none"]}},
                        {"name": "amount", "choices": ["25%", "50%"], "default": "25%", "only_when": {"input": "ratio", "choices": ["none"]}},
                        {"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]},
            {"name": "create", "fugue_action": "create", "selection": "optional", "prompt": "required", "seed": true, "result": "document", "count": {"max": 4},
             "inputs": [{"name": "size", "choices": ["square", "landscape", "portrait"], "default": "square"},
                        {"name": "result_as", "choices": ["image", "layer"], "default": "image", "results": {"image": "document", "layer": "layer"}, "fugue_actions": {"image": "create", "layer": "create-layer"}}]},
            {"name": "select", "fugue_action": "select-by-words", "selection": "optional", "prompt": "required", "seed": false, "inputs": [], "result": "selection"},
            {"name": "select-subject", "fugue_action": "select-subject", "selection": "none", "prompt": "none", "seed": false, "inputs": [], "result": "selection"},
            {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "result": "document",
             "inputs": [{"name": "method", "choices": ["fast", "best"], "default": "fast", "fugue_actions": {"fast": "upscale", "best": "upscale-best-detail"}},
                        {"name": "scale", "choices": ["2x", "4x"], "default": "2x", "depends_on": {"input": "method", "choices": {"fast": ["2x", "4x"], "best": ["2x", "3x"]}}}]},
            {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"},
            {"name": "workflow", "fugue_action": "workflow", "selection": "optional", "prompt": "optional", "seed": true, "inputs": [], "result": "layer"}])");
        write(scene.filePath("places.json"), R"({"ok": true, "data": {"action": "generative-fill", "places": [
            {"name": "", "kind": "auto", "state": "unknown", "billed": false},
            {"name": "local", "kind": "local", "state": "ready", "billed": false},
            {"name": "Cloud", "kind": "cloud", "state": "ready", "billed": false, "off_machine": true, "allowed": false, "cost": {"kind": "about", "amount": "$0.02"},
             "budget": [{"instance": "Cloud", "state": "over", "budget_usd": 0.05, "spent_usd": 0.04, "reserved_usd": 0, "remaining_usd": 0.01, "estimate_usd": 0.02, "at_least": false, "percent": 120}]}]}})");
        PhotoCraftPanel panel;
        panel.setPollInterval(40);
        panel.setSearchPaths({emptyBin.path()});
        panel.setBundledFolder({});
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setChoicePath(kept.filePath("photocraft.json"));
        panel.setPlacesProgram(fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_places_fugue.sh"));
        Registry registry; // an own workflow with an input of each kind under Options, its reference a long file name (slice 5 C)
        const QList<canvas::ActionEntry> own{test_support::knobs(registry)};
        panel.setOwnWorkflows([&] { return own; }, &registry);
        const QString reference = kept.filePath(QStringLiteral("a reference picture with a very long name.png"));
        QImage(8, 8, QImage::Format_RGB32).save(reference);
        panel.setModelChoices([](const QString &) {
            return QVariantList{QVariantMap{{"value", ""}, {"title", "flux-2-klein-4b-fp8-with-a-long-name"}, {"size", 4070624520LL}, {"here", true}, {"own", true}}};
        });
        ModelsReadiness models;
        models.kind = ModelsReadiness::Kind::Ready;
        panel.setReadiness([&models](const QString &, const QString &) { return models; }, [](const QString &, const QString &) {});
        Look look;
        look.textSize = textSize;
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"), {}, look);
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QCOMPARE(app.theme.textSize(), textSize);

        // The problems: no companion, then PhotoCraft not open.
        QTRY_VERIFY(find(window, "photoCraftProblem"));
        FITS("no companion");
        write(scene.filePath("down"), "");
        qputenv("FUGUE_PHOTOCRAFT", fake.toUtf8());
        QTRY_VERIFY(find(window, "photoCraftStart"));
        FITS("not open");
        QFile::remove(scene.filePath("down"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QTRY_VERIFY(panel.places()->shown());

        // Each action, Options closed and open.
        for (const char *action : {"fill", "remove", "expand", "create", "select", "select-subject", "upscale", "cutout", "workflow:knobs"}) {
            pickAction(window, QLatin1String(action));
            QTRY_COMPARE(panel.action(), QLatin1String(action));
            if (QLatin1String(action) == QLatin1String("workflow:knobs"))
                panel.setInput(QStringLiteral("reference"), reference);
            FITS(QLatin1String(action) + QStringLiteral(", Options closed"));
            if (!find(window, "photoCraftOptions"))
                continue;
            tap(window, find(window, "photoCraftOptions"));
            QTRY_VERIFY(panel.optionsOpen());
            panel.setSeedText(QStringLiteral("1234567890123456")); // the widest seed, its × shown
            FITS(QLatin1String(action) + QStringLiteral(", Options open"));
            shoot(window, QStringLiteral("options-") + QString::fromLatin1(action).replace(QLatin1Char(':'), QLatin1Char('-')));
            // A compositor that sizes the window wider for a moment (Hyprland tiles a new window before it floats it at its fixed size):
            // the form lays out again at 290 px once the window is back.
            const int width = window->width();
            window->setMaximumWidth(width * 2);
            window->resize(width * 2, window->height());
            QTRY_COMPARE(window->contentItem()->width(), qreal(width * 2));
            QTest::qWait(30);
            window->resize(width, window->height());
            window->setMaximumWidth(width);
            QTRY_COMPARE(window->contentItem()->width(), qreal(width));
            FITS(QLatin1String(action) + QStringLiteral(", Options open, after a wider moment"));
            panel.setSeedText(QString());
            tap(window, find(window, "photoCraftOptions"));
            QTRY_VERIFY(!panel.optionsOpen());
        }

        // A message: the models are not here.
        pickAction(window, "fill");
        QTRY_COMPARE(panel.action(), QStringLiteral("fill"));
        tap(window, find(window, "photoCraftOptions"));
        QTRY_VERIFY(panel.optionsOpen());
        models.kind = ModelsReadiness::Kind::Missing;
        models.missing = 3;
        models.size = QStringLiteral("8.9 GB");
        models.canFetch = true;
        panel.readinessChanged();
        QTRY_VERIFY(find(window, "photoCraftModelsText"));
        FITS("models missing");
        models.kind = ModelsReadiness::Kind::Ready;
        panel.readinessChanged();
        QTRY_COMPARE(textOf(window, "photoCraftGenerate"), QStringLiteral("Generate"));

        // A run, then its result.
        panel.setPrompt(QStringLiteral("a tall potted fern by the window, in the evening light"));
        write(scene.filePath("fill.script"), "{\"event\": \"state\", \"state\": \"generating\"}\n{\"event\": \"progress\", \"step\": 2, \"of\": 4}\nwait\n");
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftRun") && find(window, "photoCraftCancel"));
        FITS("running");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(find(window, "photoCraftResult"));
        FITS("cancelled");

        // The review of three variations.
        write(scene.filePath("fill.script"), "{\"event\": \"done\", \"layer\": \"Generative Fill\", \"document\": null, \"seconds\": {\"out\": 1, \"fugue\": 2, \"back\": 1}, "
                                             "\"job\": \"3fa9c1\", \"visible\": 1, \"variations\": [{\"index\": 1, \"layer\": \"Fill 1 (1 of 3)\", \"preview\": null, \"seed\": 7}, "
                                             "{\"index\": 2, \"layer\": \"Fill 1 (2 of 3)\", \"preview\": null, \"seed\": 8}, {\"index\": 3, \"layer\": \"Fill 1 (3 of 3)\", \"preview\": null, \"seed\": 9}]}\n");
        panel.setVariationCount(3);
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftVariationsStrip") && find(window, "photoCraftKeep"));
        FITS("review");
        tap(window, find(window, "photoCraftDiscard"));
        QTRY_VERIFY(find(window, "photoCraftGenerate"));
        FITS("discarded");

        // The question: a service past its month.
        panel.setVariationCount(1);
        choosePlace(window, "Cloud");
        QTRY_VERIFY(find(window, "photoCraftPlaceLine"));
        FITS("a place's line");
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_VERIFY(find(window, "photoCraftPlaceAsk"));
        FITS("question");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!find(window, "photoCraftPlaceAsk"));
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

QTEST_MAIN(TestPhotoCraftWindow)
#include "test_photocraft_window.moc"
