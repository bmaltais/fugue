// The PhotoCraft panel's window (#847, photocraft/PhotoCraftWindow.qml, offscreen, QTest events only): what shows in each state, Enter and
// Shift+Enter in the prompt, Escape, Get ready. The states themselves are test_photocraft_panel's; here a fake companion
// (tests/photocraft/fake_companion.sh) puts the panel in each one and the window is looked at.

#include <QFile>
#include <QImage>
#include <QQuickStyle>
#include <QTemporaryDir>
#include <QtTest>

#include "../canvas/canvas_app.h"
#include "../test_paths.h"
#include "photocraft/photocraft_panel.h"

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

void tap(QQuickWindow *window, QQuickItem *button) {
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

void write(const QString &path, const QString &text) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(text.toUtf8());
}

} // namespace

class TestPhotoCraftWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }
    void cleanup() {
        qunsetenv("FAKE_PC_DIR");
        qunsetenv("FUGUE_PHOTOCRAFT");
    }

    void eachStateShowsItsPieces() {
        QTemporaryDir scene;
        qputenv("FAKE_PC_DIR", scene.path().toUtf8());
        const QString fake = fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh");
        QTemporaryDir emptyBin;
        PhotoCraftPanel panel; // before the app: it outlives the window
        panel.setPollInterval(40);
        panel.setSearchPaths({emptyBin.path()});
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        ModelsReadiness models;
        models.kind = ModelsReadiness::Kind::Ready;
        int fetched = 0;
        panel.setReadiness([&models] { return models; }, [&fetched] { ++fetched; });
        App app(load("{\"fugue\": 1, \"graph\": {\"nodes\": {}}}"));
        app.photoCraft = &panel;
        app.windowUrl = QUrl("qrc:/photocraft/PhotoCraftWindow.qml");
        QVERIFY(app.open());
        QQuickWindow *window = app.window;
        QCOMPARE(window->title(), QStringLiteral("Fugue PhotoCraft")); // fixed, for a window rule
        QCOMPARE(window->minimumWidth(), window->maximumWidth());      // a fixed width: a compositor floats it
        QVERIFY(window->width() < 400);
        QVERIFY(panel.active()); // shown: the poll runs

        // No companion: said in plain words, with what to install; nothing can go.
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("unavailable"));
        QTRY_VERIFY(find(window, "photoCraftProblem"));
        QCOMPARE(noticeTitle(window, "photoCraftProblem"), QStringLiteral("The PhotoCraft companion is not installed."));
        QVERIFY(textOf(window, "photoCraftProblemBody").contains(QStringLiteral("fugue-photocraft")));
        QVERIFY(!find(window, "photoCraftStart"));
        QVERIFY(!find(window, "photoCraftStatus"));
        QQuickItem *generate = find(window, "photoCraftGenerate");
        QVERIFY(generate && !generate->isEnabled());
        QVERIFY(!textOf(window, "photoCraftBlocker").isEmpty());

        // PhotoCraft is not running: Start PhotoCraft.
        write(scene.filePath("down"), "");
        qputenv("FUGUE_PHOTOCRAFT", fake.toUtf8());
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("not-running"));
        QTRY_VERIFY(find(window, "photoCraftStart"));
        QCOMPARE(noticeTitle(window, "photoCraftProblem"), QStringLiteral("PhotoCraft is not running with Fugue."));
        QVERIFY(find(window, "photoCraftStart")->isEnabled());
        QCOMPARE(textOf(window, "photoCraftBlocker"), QStringLiteral("Start PhotoCraft first."));
        tap(window, find(window, "photoCraftStart"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));

        // A picture and a selection: the facts, and the prompt has the keyboard.
        QTRY_VERIFY(find(window, "photoCraftStatus"));
        QVERIFY(!find(window, "photoCraftProblem"));
        QVERIFY(textOf(window, "photoCraftStatus").startsWith(QStringLiteral("PhotoCraft 0.23.1 · ")));
        QVERIFY(textOf(window, "photoCraftStatus").endsWith(QStringLiteral(" · selection 200 × 330")));
        QQuickItem *edit = find(window, "photoCraftPrompt-edit");
        QVERIFY(edit);
        QTRY_VERIFY(edit->hasActiveFocus());
        QVERIFY(!find(window, "photoCraftGenerate")->isEnabled());
        QCOMPARE(textOf(window, "photoCraftBlocker"), QStringLiteral("Describe what to put in the selection."));
        QVERIFY(find(window, "photoCraftModelsText")); // ready models: said quietly, no Get ready
        QCOMPARE(textOf(window, "photoCraftModelsText"), QStringLiteral("The models for Generative fill are here."));
        QVERIFY(!find(window, "photoCraftGetReady"));
        QVERIFY(find(window, "photoCraftSeedMode"));
        QVERIFY(!find(window, "photoCraftSeedLess")); // random: no number to step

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

        // The fill is going: its words, the frame, Cancel; nothing else can be changed.
        QTRY_VERIFY(find(window, "photoCraftRun"));
        QTRY_COMPARE(textOf(window, "photoCraftRunWords"), QStringLiteral("Fugue is working · step 2 of 4"));
        QTRY_VERIFY(find(window, "photoCraftPreview"));
        QVERIFY(find(window, "photoCraftCancel")->isEnabled());
        QVERIFY(!find(window, "photoCraftGenerate"));
        QVERIFY(!edit->isEnabled());
        QVERIFY(!find(window, "photoCraftSeedLess"));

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

        // A fill that could not be put back keeps its result: the reason, and Show file.
        write(scene.filePath("result.psd"), "psd");
        write(scene.filePath("fill.script"), QStringLiteral("{\"event\": \"failed\", \"reason\": \"The picture changed while Fugue worked.\", \"saved_to\": \"%1\"}\n")
                                                 .arg(scene.filePath("result.psd")));
        tap(window, find(window, "photoCraftGenerate"));
        QTRY_COMPARE(noticeTitle(window, "photoCraftResult"), QStringLiteral("The picture changed while Fugue worked."));
        QTRY_VERIFY(find(window, "photoCraftShowFile"));
        QTRY_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(find(window, "photoCraftGenerate")->isEnabled());

        // Models that are not here: what is missing, Get ready, and Generate waits.
        models.kind = ModelsReadiness::Kind::Missing;
        models.missing = 3;
        models.size = QStringLiteral("8.9 GB");
        models.canFetch = true;
        panel.readinessChanged();
        QTRY_VERIFY(find(window, "photoCraftGetReady"));
        QCOMPARE(textOf(window, "photoCraftModelsText"), QStringLiteral("Generative fill needs 3 models, 8.9 GB."));
        QVERIFY(!find(window, "photoCraftGenerate")->isEnabled());
        QCOMPARE(textOf(window, "photoCraftBlocker"), QStringLiteral("Get the models first."));
        tap(window, find(window, "photoCraftGetReady"));
        QCOMPARE(fetched, 1);

        // Right to left: the row's buttons trade sides, as every Fugue window's do.
        models.kind = ModelsReadiness::Kind::Ready;
        panel.readinessChanged();
        QTRY_VERIFY(find(window, "photoCraftGenerate")->isEnabled());
        const qreal ltr = find(window, "photoCraftGenerate")->mapToScene(QPointF(0, 0)).x();
        QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_VERIFY(find(window, "photoCraftGenerate")->mapToScene(QPointF(0, 0)).x() < window->width() / 2);
        QVERIFY(ltr > window->width() / 2);
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);

        // Hidden: no more asking.
        window->hide();
        QTRY_VERIFY(!panel.active());
        app.closeWindow();
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }
};

QTEST_MAIN(TestPhotoCraftWindow)
#include "test_photocraft_window.moc"
