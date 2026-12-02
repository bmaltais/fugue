// Settings as a window of its own (#748): one window however often it is asked for, its size kept between runs, closed by Escape, Ctrl+W,
// Ctrl+, and its close button, usable beside the canvas, ended with the main window, and showing what it opens in itself. The pages are
// tested by test_settings_panel; here is what the window adds. Files live in the temporary folders of the test environment.

#include <QFile>
#include <QtTest>

#include "canvas_app.h"
#include "engine/paths.h"
#include "settings/model_setup.h"
#include "tour_probe.h"
#include "../test_shard.h"
#include "../window_grab.h"

using namespace canvas_test;

namespace {

const QByteArray emptyDoc = R"({"fugue": 1, "graph": {"nodes": {}}})";
const QByteArray oneNode = R"({"fugue": 1, "graph": {"nodes": {"p": {"type": "fugue/preview", "version": "1.0.0", "inputs": {}}}},
  "layout": {"nodes": {"p": {"pos": [0, 0]}}, "view": {"center": [0, 0], "zoom": 1}}})";

QQuickItem *visibleItem(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (child->isVisible() && child->objectName() == name)
            return child;
        if (QQuickItem *found = child->isVisible() ? visibleItem(child, name) : nullptr)
            return found;
    }
    return nullptr;
}

QQuickItem *find(QQuickWindow *window, const QString &name) { return window ? visibleItem(window->contentItem(), name) : nullptr; }

int settingsWindows() {
    int count = 0;
    for (QWindow *window : QGuiApplication::allWindows())
        count += window->objectName() == QLatin1String("settingsWindow");
    return count;
}

// `want`, cut to the screen the Settings window opens on (the window fits itself to it).
QSize fitted(App &app, QSize want) {
    const QSize screen = app.settingsWindow()->screen()->availableGeometry().size();
    return {qMax(app.settingsWindow()->minimumWidth(), qMin(want.width(), screen.width())),
            qMax(app.settingsWindow()->minimumHeight(), qMin(want.height(), screen.height()))};
}

// A model folder setup sheet of the main window (place "") that is open: Settings' own is a child of the main window too.
bool sheetOpenInTheMainWindow(App &app) {
    const auto sheets = app.window->findChildren<QObject *>("modelSetupSheet");
    return std::any_of(sheets.cbegin(), sheets.cend(), [](QObject *sheet) { return sheet->property("place").toString().isEmpty() && sheet->property("opened").toBool(); });
}

bool shown(App &app) { return app.settingsWindow() && app.settingsWindow()->isVisible() && app.settingsWindow()->isExposed(); }

} // namespace

class TestSettingsWindow : public QObject {
    Q_OBJECT

    static QString sizeFile() { return fugue::stateDir() + "/settings-window.json"; }

private slots:
    void init() { QFile::remove(sizeFile()); }

    // One window, kept: the command again (or the bar's tab, or a pack install) finds the page asked for in the window that is there.
    void askingTwiceRaisesTheOneWindowAtThePageAsked() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QVERIFY(!app.settingsWindow());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QQuickWindow *first = app.settingsWindow();
        QCOMPARE(first->title(), QString("Fugue Settings")); // the title a window rule goes by
        QCOMPARE(first->transientParent(), app.window); // a dialog of the main window, which compositors float
        QCOMPARE(first->findChild<QObject *>("settingsPanel")->property("page").toString(), QString("general"));
        QVERIFY(QMetaObject::invokeMethod(app.window, "openSettings", Q_ARG(QString, "packs")));
        QCOMPARE(settingsWindows(), 1);
        QCOMPARE(app.settingsWindow(), first);
        QTRY_COMPARE(first->findChild<QObject *>("settingsPanel")->property("page").toString(), QString("packs"));
        app.commands.trigger("app.settings"); // no page asked: the one it had
        QCOMPARE(first->findChild<QObject *>("settingsPanel")->property("page").toString(), QString("packs"));
        QCOMPARE(settingsWindows(), 1);
    }

    void escapeCtrlWTheKeyOfSettingsAndTheCloseButtonCloseIt_data() {
        QTest::addColumn<int>("key");
        QTest::addColumn<int>("modifiers");
        QTest::newRow("Escape") << int(Qt::Key_Escape) << 0;
        QTest::newRow("Ctrl+W") << int(Qt::Key_W) << int(Qt::ControlModifier);
        QTest::newRow("Ctrl+,") << int(Qt::Key_Comma) << int(Qt::ControlModifier);
        QTest::newRow("the close button") << 0 << 0;
    }
    void escapeCtrlWTheKeyOfSettingsAndTheCloseButtonCloseIt() {
        QFETCH(int, key);
        QFETCH(int, modifiers);
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QVERIFY(QTest::qWaitForWindowActive(app.settingsWindow()));
        if (key != 0) {
            QTest::keyClick(app.settingsWindow(), Qt::Key(key), Qt::KeyboardModifiers(modifiers));
        } else {
            QQuickItem *close = nullptr;
            QTRY_VERIFY((close = find(app.settingsWindow(), "heroClose")));
            QTest::mouseClick(app.settingsWindow(), Qt::LeftButton, {}, close->mapToScene(QPointF(close->width() / 2, close->height() / 2)).toPoint());
        }
        QTRY_VERIFY(!app.settingsWindow()->isVisible());
        app.commands.trigger("app.settings"); // and it opens again, the same window
        QTRY_VERIFY(shown(app));
        QCOMPARE(settingsWindows(), 1);
    }

    // Escape in a popup of the window closes the popup and not the window.
    void escapeInAPopupOfTheWindowClosesThePopupOnly() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QVERIFY(QTest::qWaitForWindowActive(app.settingsWindow()));
        app.settings.modelSetup()->show(false, "settings"); // a modal sheet of the window, Escape of which is Skip
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = app.settingsWindow()->findChild<QObject *>("modelSetupSheet")) && sheet->property("opened").toBool());
        QTest::keyClick(app.settingsWindow(), Qt::Key_Escape);
        QTRY_VERIFY(!sheet->property("visible").toBool());
        QVERIFY(app.settingsWindow()->isVisible());
    }

    // The window's size is kept in the state folder and is what the next one opens at; only a resize by the person writes it.
    void itsSizeSurvivesARestart() {
        {
            App app(load(emptyDoc));
            QVERIFY(app.open());
            app.commands.trigger("app.settings");
            QTRY_VERIFY(shown(app));
            QCOMPARE(app.settingsWindow()->size(), fitted(app, QSize(880, 600))); // the default
            QVERIFY(!QFile::exists(sizeFile())); // nothing written for a window that was not resized
            QTRY_VERIFY(app.settingsWindow()->property("settled").toBool());
            app.settingsWindow()->resize(500, 460); // smaller than any screen: no fitting is in the way
            QTRY_VERIFY(QFile::exists(sizeFile())); // after the resize settled
            app.settingsWindow()->close();
        }
        App again(load(emptyDoc));
        QVERIFY(again.open());
        again.commands.trigger("app.settings");
        QTRY_VERIFY(shown(again));
        QCOMPARE(again.settingsWindow()->size(), QSize(500, 460));
    }

    // A size the compositor gave (a tiling layout, a rule, the configure of the first show) comes in the first moment and is not kept.
    void aSizeGivenWhileItOpensIsNotKept() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QVERIFY(app.settingsWindow() && app.settingsWindow()->isVisible());
        app.settingsWindow()->resize(500, 460); // as it opens
        QTRY_VERIFY(app.settingsWindow()->property("settled").toBool());
        QTest::qWait(700); // longer than the save waits
        QVERIFY(!QFile::exists(sizeFile()));
        app.settingsWindow()->close();
        QVERIFY(!QFile::exists(sizeFile()));
    }

    // A size kept on a bigger screen opens fitted to this one, and fitting it writes nothing: what was kept stays.
    void aKeptSizeBiggerThanTheScreenIsFittedAndLeftAsItWas() {
        QDir().mkpath(fugue::stateDir());
        QFile file(sizeFile());
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"width": 15000, "height": 15000})");
        file.close();
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        const QSize screen = app.settingsWindow()->screen()->availableGeometry().size();
        QVERIFY(app.settingsWindow()->width() <= qMax(screen.width(), app.settingsWindow()->minimumWidth()));
        QVERIFY(app.settingsWindow()->height() <= qMax(screen.height(), app.settingsWindow()->minimumHeight()));
        QVERIFY(app.settingsWindow()->width() < 15000);
        app.settingsWindow()->close();
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll().contains("15000")); // not overwritten by the fitted size
    }

    // The program may end with the window shown and a resize under the save's wait: the quit keeps it.
    void aResizeJustBeforeQuittingIsKept() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QTRY_VERIFY(app.settingsWindow()->property("settled").toBool());
        app.settingsWindow()->resize(500, 460);
        QTRY_VERIFY(app.settingsWindow()->property("sizedByPerson").toBool()); // seen by the window
        QVERIFY(!QFile::exists(sizeFile())); // not yet: the save waits for the resize to end
        app.commands.quitNow(); // no question, and Settings stays shown
        QVERIFY(QFile::exists(sizeFile()));
    }

    // Beside the canvas: the main window takes keys and presses while Settings is open, and Settings' keys are its own.
    void theCanvasIsEditedWhileSettingsIsOpenAndTabDoesNotReachIt() {
        App app(load(oneNode));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QVERIFY(QTest::qWaitForWindowActive(app.settingsWindow()));
        QQuickItem *focused = app.settingsWindow()->activeFocusItem();
        QTest::keyClick(app.settingsWindow(), Qt::Key_Tab); // the main window's Tab is the node search: not here
        QTRY_VERIFY(app.settingsWindow()->activeFocusItem() != focused); // the Tab was Settings' own: its focus moved
        QTest::qWait(100); // the node search, if it had opened, is up by now
        QVERIFY(!find(app.window, "searchField"));
        QVERIFY(app.model.selectedIds().isEmpty());
        app.window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(app.window));
        app.canvas->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_A, Qt::ControlModifier); // select all, in the window behind
        QTRY_COMPARE(app.model.selectedIds(), QStringList{"p"});
        QVERIFY(app.settingsWindow()->isVisible());
    }

    // The program ends with the main window, and a close that the quit question refused leaves both.
    void closingTheMainWindowClosesSettingsAndARefusedCloseLeavesBoth() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        app.commands.setUnsavedWork(true);
        app.window->close();
        QVERIFY(app.window->isVisible()); // refused: it asks
        QVERIFY(app.settingsWindow()->isVisible());
        app.commands.setUnsavedWork(false);
        app.window->close();
        QVERIFY(!app.window->isVisible());
        QVERIFY(!app.settingsWindow()->isVisible());
    }

    // A question of the main window never opens behind Settings (a floating transient window stays over the tiled main window): Settings
    // closes first. Any such question does it, the quit one here, asked by the command (the key of Settings runs the same command).
    void aQuestionOfTheMainWindowClosesSettingsFirst() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QVERIFY(QTest::qWaitForWindowActive(app.settingsWindow()));
        app.commands.setUnsavedWork(true);
        app.commands.trigger("app.quit");
        QTRY_VERIFY(find(app.window, "quitKeep"));
        QTRY_VERIFY(!app.settingsWindow()->isVisible());
    }

    // The model folder setup of Settings goes when Settings is closed in any way, and a request from the main window then opens it there.
    void closingSettingsEndsItsModelSetupAndGetReadyAsksAgainInTheMainWindow() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        app.settings.modelSetup()->show(false, "settings");
        QTRY_VERIFY(app.settingsWindow()->findChild<QObject *>("modelSetupSheet"));
        app.settingsWindow()->close(); // as the window manager does (Super+W)
        QTRY_VERIFY(!app.settings.modelSetup()->isOpen());
        app.settings.modelSetup()->show(false);
        QTRY_VERIFY(sheetOpenInTheMainWindow(app));
        app.settings.modelSetup()->skip();
    }

    // The look shot (OMARCHY_LOOK_KEYS="Ctrl+,") takes the Settings window while it is the one shown.
    void theLookShotTakesTheSettingsWindowWhileItIsShown() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(fugue::lookShotWindow(app.window), app.window);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QCOMPARE(fugue::lookShotWindow(app.window), app.settingsWindow());
        app.settingsWindow()->close();
        QCOMPARE(fugue::lookShotWindow(app.window), app.window);
    }

    // Not only the questions: any modal popup that opens in the main window (here the model folder setup of Get ready) closes Settings first.
    void aModalPopupOfTheMainWindowClosesSettingsFirst() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        app.settings.modelSetup()->show(false); // the main window's: Get ready's "Find model folders…"
        QTRY_VERIFY(sheetOpenInTheMainWindow(app));
        QTRY_VERIFY(!app.settingsWindow()->isVisible());
        app.settings.modelSetup()->skip();
    }

    // Ctrl+Q in Settings is the quit command: the window does nothing of its own, the question closes it.
    void quitFromSettingsAsksInTheMainWindowAndSettingsStepsAside() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        QVERIFY(QTest::qWaitForWindowActive(app.settingsWindow()));
        app.commands.setUnsavedWork(true);
        QTest::keyClick(app.settingsWindow(), Qt::Key_Q, Qt::ControlModifier);
        QTRY_VERIFY(find(app.window, "quitKeep"));
        QTRY_VERIFY(!app.settingsWindow()->isVisible());
    }

    // A question of Settings' own stays in Settings: the window is not closed under it.
    void aQuestionOfSettingsItselfLeavesItOpen() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews"); // Settings > Cache asks about the previews
        QTRY_VERIFY(shown(app));
        QTRY_VERIFY(find(app.settingsWindow(), "cacheQuestion"));
        QVERIFY(app.settingsWindow()->isVisible());
    }

    // What Settings opens shows in Settings: the model folder setup asked from Folders is not behind it, and the main window's own is there.
    void theModelFolderSetupShowsInTheWindowThatAskedForIt() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(shown(app));
        app.settings.modelSetup()->show(false, "settings");
        QObject *inSettings = app.settingsWindow()->findChild<QObject *>("modelSetupSheet");
        QTRY_VERIFY(inSettings && inSettings->property("opened").toBool());
        QCOMPARE(app.window->findChildren<QObject *>("modelSetupSheet"), QList<QObject *>{inSettings}); // the one, none made in the main window
        app.settings.modelSetup()->skip();
        QTRY_VERIFY(!inSettings->property("visible").toBool());
        app.settings.modelSetup()->show(false); // Get ready's and the first run's: the main window's
        QObject *inMain = nullptr;
        QTRY_VERIFY(app.window->findChildren<QObject *>("modelSetupSheet").size() == 2);
        inMain = app.window->findChildren<QObject *>("modelSetupSheet").first() == inSettings ? app.window->findChildren<QObject *>("modelSetupSheet").last()
                                                                                               : app.window->findChildren<QObject *>("modelSetupSheet").first();
        QTRY_VERIFY(inMain->property("opened").toBool());
        QVERIFY(!inSettings->property("visible").toBool());
        app.settings.modelSetup()->skip();
    }
};

FUGUE_TEST_MAIN(TestSettingsWindow, QGuiApplication)
#include "test_settings_window.moc"
