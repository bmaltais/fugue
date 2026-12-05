// Settings (#942): a sheet over the canvas by default, and its own window (#748) from the sheet's "Open in its own window". The sheet:
// the page kept on the switch and back, its keys, and what opens over it. The window: one however often it is asked for, its size kept
// between runs, closed by Escape, Ctrl+W, Ctrl+, and its close button, usable beside the canvas, ended with the main window, and showing
// what it opens in itself. The pages are tested by test_settings_panel. Files live in the temporary folders of the test environment.

#include <QFile>
#include <QtTest>

#include "canvas_app.h"
#include "engine/paths.h"
#include "engine/providers.h"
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

QObject *sheet(App &app) { return app.window->findChild<QObject *>("settingsSheet"); }
bool sheetOpened(App &app) { return sheet(app) && sheet(app)->property("opened").toBool(); }
bool sheetGone(App &app) { return sheet(app) && !sheet(app)->property("visible").toBool(); }
QString pageOf(QObject *host) { return host->findChild<QObject *>("settingsPanel")->property("page").toString(); }
void openSheet(App &app, const QString &page = {}) {
    QMetaObject::invokeMethod(app.window, "openSettings", Q_ARG(QString, page));
    QTRY_VERIFY(sheetOpened(app));
}
void clickItem(QQuickWindow *window, QQuickItem *item) {
    QTest::mouseClick(window, Qt::LeftButton, {}, item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
}

} // namespace

class TestSettingsWindow : public QObject {
    Q_OBJECT

    static QString sizeFile() { return fugue::stateDir() + "/settings-window.json"; }

private slots:
    void init() { QFile::remove(sizeFile()); }

    // Ctrl+, opens the sheet; "Open in its own window" moves it, on the same page; while the window is shown it answers every ask; closed,
    // the sheet answers again, where the window was left.
    void theSheetMovesToOneWindowAndBackOnTheSamePage() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(sheetOpened(app));
        QVERIFY(!app.settingsWindow());
        QCOMPARE(pageOf(sheet(app)), QString("general"));
        openSheet(app, "packs"); // asked again for a page: it turns to it
        QCOMPARE(pageOf(sheet(app)), QString("packs"));
        QQuickItem *popOut = nullptr;
        QTRY_VERIFY((popOut = find(app.window, "settingsPopOut")));
        clickItem(app.window, popOut);
        QTRY_VERIFY(shown(app));
        QTRY_VERIFY(sheetGone(app));
        QQuickWindow *first = app.settingsWindow();
        QCOMPARE(first->title(), QString("Fugue Settings")); // the title a window rule goes by
        QCOMPARE(first->transientParent(), app.window); // a dialog of the main window, which compositors float
        QCOMPARE(pageOf(first), QString("packs"));
        QVERIFY(!find(first, "settingsPopOut"));
        QVERIFY(QMetaObject::invokeMethod(app.window, "openSettings", Q_ARG(QString, "run")));
        app.commands.trigger("app.settings"); // no page asked: the one it had
        QCOMPARE(pageOf(first), QString("run"));
        QCOMPARE(settingsWindows(), 1);
        QVERIFY(sheetGone(app));
        first->close();
        app.commands.trigger("app.settings");
        QTRY_VERIFY(sheetOpened(app));
        QVERIFY(!first->isVisible());
        QCOMPARE(pageOf(sheet(app)), QString("run"));
        clickItem(app.window, find(app.window, "settingsPopOut")); // and out again: the same window
        QTRY_VERIFY(shown(app));
        QCOMPARE(app.settingsWindow(), first);
        QCOMPARE(settingsWindows(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void escapeCtrlWTheKeyOfSettingsAndTheCloseButtonCloseIt_data() {
        QTest::addColumn<bool>("inWindow");
        QTest::addColumn<int>("key");
        QTest::addColumn<int>("modifiers");
        for (const bool inWindow : {false, true}) {
            const QByteArray host = inWindow ? "window, " : "sheet, ";
            QTest::newRow((host + "Escape").constData()) << inWindow << int(Qt::Key_Escape) << 0;
            QTest::newRow((host + "Ctrl+W").constData()) << inWindow << int(Qt::Key_W) << int(Qt::ControlModifier);
            QTest::newRow((host + "Ctrl+,").constData()) << inWindow << int(Qt::Key_Comma) << int(Qt::ControlModifier);
            QTest::newRow((host + "the close button").constData()) << inWindow << 0 << 0;
        }
    }
    // The sheet gives the focus back to the canvas.
    void escapeCtrlWTheKeyOfSettingsAndTheCloseButtonCloseIt() {
        QFETCH(bool, inWindow);
        QFETCH(int, key);
        QFETCH(int, modifiers);
        App app(load(oneNode));
        QVERIFY(app.open());
        const QString title = app.workflows.windowTitle();
        app.canvas->forceActiveFocus();
        inWindow ? app.openSettingsWindow() : openSheet(app);
        QTRY_VERIFY(inWindow ? shown(app) : sheetOpened(app));
        QQuickWindow *host = inWindow ? app.settingsWindow() : app.window;
        QVERIFY(QTest::qWaitForWindowActive(host));
        if (key != 0) {
            QTest::keyClick(host, Qt::Key(key), Qt::KeyboardModifiers(modifiers));
        } else {
            QQuickItem *close = nullptr;
            QTRY_VERIFY((close = find(host, "heroClose")));
            clickItem(host, close);
        }
        QTRY_VERIFY(inWindow ? !host->isVisible() : sheetGone(app));
        QCOMPARE(app.model.nodes()->rowCount(), 1); // Ctrl+W closed Settings, not the workflow behind it
        QCOMPARE(app.workflows.windowTitle(), title);
        if (!inWindow)
            QTRY_VERIFY(app.canvas->hasActiveFocus());
    }

    // A field saves as the keyboard leaves it, so only the keys and the close button close the sheet; Escape puts a typed key back,
    // closing commits, and a refused value keeps the sheet with its words. The open service row goes to the window and back.
    void typedFieldsAndTheOpenRowSurviveTheSheet() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        QCOMPARE(app.settings.setProviderField(fal, "key", "good-key"), QString());
        const auto stored = [&] { return fugue::loadProviderInstances(app.settings.providersPath()).value().at(fal).key; };
        openSheet(app, "providers");
        QObject *panel = sheet(app)->findChild<QObject *>("settingsPanel");
        QVERIFY(QMetaObject::invokeMethod(panel, "openServiceRow", Q_ARG(QString, "fal.ai")));
        const auto input = [&](const QString &name) {
            QQuickItem *field = find(app.window, QStringLiteral("%1-%2").arg(name).arg(fal));
            return field ? field->property("input").value<QQuickItem *>() : nullptr;
        };
        QTRY_VERIFY(input("providerKey"));
        input("providerKey")->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_X);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, QPoint(4, app.window->height() / 2)); // the scrim
        QTest::qWait(100);
        QVERIFY(sheetOpened(app));
        QCOMPARE(stored(), QString("good-key"));
        QTest::keyClick(app.window, Qt::Key_Escape); // the typed text goes, the sheet stays
        QVERIFY(sheetOpened(app));
        QCOMPARE(input("providerKey")->property("text").toString(), QString());
        QCOMPARE(stored(), QString("good-key"));

        QQuickItem *budget = nullptr;
        QTRY_VERIFY((budget = find(app.window, QStringLiteral("providerBudget-%1").arg(fal))));
        budget->property("input").value<QQuickItem *>()->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_X); // refused: not an amount
        QTest::keyClick(app.window, Qt::Key_W, Qt::ControlModifier);
        QTest::qWait(100);
        QVERIFY(sheetOpened(app));
        QTRY_VERIFY(find(app.window, "settingsError"));

        clickItem(app.window, find(app.window, "settingsPopOut"));
        QTRY_VERIFY(shown(app));
        QCOMPARE(app.settingsWindow()->property("openService").toString(), QString("fal.ai"));
        app.settingsWindow()->close();
        openSheet(app);
        QCOMPARE(sheet(app)->property("openService").toString(), QString("fal.ai"));
    }

    // The window manager's close is not a save: what was half typed is gone, also once Settings is open again.
    void aWindowManagerCloseDiscardsAHalfTypedKey_data() {
        QTest::addColumn<bool>("popOutAgain");
        QTest::newRow("the sheet again") << false;
        QTest::newRow("the window again") << true;
    }
    void aWindowManagerCloseDiscardsAHalfTypedKey() {
        QFETCH(bool, popOutAgain);
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        QCOMPARE(app.settings.setProviderField(fal, "key", "good-key"), QString());
        const auto stored = [&] { return fugue::loadProviderInstances(app.settings.providersPath()).value().at(fal).key; };
        app.openSettingsWindow("providers");
        QTRY_VERIFY(shown(app));
        QQuickWindow *window = app.settingsWindow();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QVERIFY(QMetaObject::invokeMethod(window, "openServiceRow", Q_ARG(QString, "fal.ai")));
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = find(window, QStringLiteral("providerKey-%1").arg(fal))));
        QQuickItem *input = field->property("input").value<QQuickItem *>();
        input->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_X);
        window->close(); // as the window manager does (Super+W)
        QTRY_VERIFY(!window->isVisible());
        if (popOutAgain) {
            app.openSettingsWindow();
            QTRY_VERIFY(shown(app));
        } else {
            openSheet(app);
        }
        QTest::qWait(300);
        QCOMPARE(stored(), QString("good-key"));
    }

    // Escape in a popup of either host closes the popup and not Settings. The sheet's model folder setup is the main window's, over it.
    void escapeInAPopupClosesThePopupOnly_data() {
        QTest::addColumn<bool>("inWindow");
        QTest::newRow("sheet") << false;
        QTest::newRow("window") << true;
    }
    void escapeInAPopupClosesThePopupOnly() {
        QFETCH(bool, inWindow);
        App app(load(emptyDoc));
        QVERIFY(app.open());
        inWindow ? app.openSettingsWindow() : openSheet(app);
        QTRY_VERIFY(inWindow ? shown(app) : sheetOpened(app));
        QQuickWindow *host = inWindow ? app.settingsWindow() : app.window;
        QVERIFY(QTest::qWaitForWindowActive(host));
        // As Folders' "Find model folders" asks it, in the window of the panel.
        app.settings.modelSetup()->show(false, host->findChild<QObject *>("settingsPanel")->property("setupPlace").toString());
        QObject *setup = nullptr;
        QTRY_VERIFY((setup = host->findChild<QObject *>("modelSetupSheet")) && setup->property("opened").toBool());
        QTest::keyClick(host, Qt::Key_Escape);
        QTRY_VERIFY(!setup->property("visible").toBool());
        QVERIFY(inWindow ? host->isVisible() : sheetOpened(app));
    }

    // A question that opens while the sheet is shown stacks over it and has the keyboard: Ctrl+Q here, Escape of which leaves the sheet.
    void aQuestionStacksOverTheSheet() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        openSheet(app);
        app.commands.setUnsavedWork(true);
        QTest::keyClick(app.window, Qt::Key_Q, Qt::ControlModifier);
        QQuickItem *keep = nullptr;
        QTRY_VERIFY((keep = find(app.window, "quitKeep")) && keep->hasActiveFocus());
        QVERIFY(sheetOpened(app));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "quitKeep"));
        QVERIFY(sheetOpened(app));
        app.window->close(); // refused: it asks, over the sheet
        QVERIFY(app.window->isVisible());
        QTRY_VERIFY(find(app.window, "quitKeep"));
    }

    // FUGUE_SHOT_DIR=<dir>: the sheet (also in the least main window), a question over it and the popped-out window, dark and light;
    // FUGUE_SHOT_RTL=1 for right to left.
    void pictures_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("name");
        QTest::newRow("dark") << QStringLiteral("tokyo-night") << QStringLiteral("dark");
        QTest::newRow("light") << QStringLiteral("catppuccin-latte") << QStringLiteral("light");
    }
    void pictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(QString, name);
        if (qEnvironmentVariable("FUGUE_SHOT_RTL") == "1")
            name += "-rtl";
        QDir().mkpath(out);
        App app(load(oneNode), {}, Look{theme, 12});
        QVERIFY(app.open());
        const auto save = [&](QQuickWindow *window, const QString &what) {
            QTest::qWait(500);
            QVERIFY(test_support::grab(window).save(QStringLiteral("%1/%2-%3.png").arg(out, what, name)));
        };
        app.window->resize(1280, 800);
        openSheet(app);
        save(app.window, "sheet-general");
        openSheet(app, "providers");
        save(app.window, "sheet-providers");
        app.commands.setUnsavedWork(true);
        QTest::keyClick(app.window, Qt::Key_Q, Qt::ControlModifier);
        QTRY_VERIFY(find(app.window, "quitKeep"));
        save(app.window, "sheet-question");
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "quitKeep"));
        app.commands.setUnsavedWork(false);
        app.window->resize(640, 460); // the main window's least size
        openSheet(app, "general");
        save(app.window, "sheet-smallest");
        app.openSettingsWindow();
        QTRY_VERIFY(shown(app));
        save(app.settingsWindow(), "window-general");
    }

    // The window's size is kept in the state folder and is what the next one opens at; only a resize by the person writes it.
    void itsSizeSurvivesARestart() {
        {
            App app(load(emptyDoc));
            QVERIFY(app.open());
            app.openSettingsWindow();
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
        again.openSettingsWindow();
        QTRY_VERIFY(shown(again));
        QCOMPARE(again.settingsWindow()->size(), QSize(500, 460));
    }

    // A size the compositor gave (a tiling layout, a rule, the configure of the first show) comes in the first moment and is not kept.
    void aSizeGivenWhileItOpensIsNotKept() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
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
        app.openSettingsWindow();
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
        app.openSettingsWindow();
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
        app.openSettingsWindow();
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
        app.openSettingsWindow();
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
        app.openSettingsWindow();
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
        app.openSettingsWindow();
        QTRY_VERIFY(shown(app));
        app.settings.modelSetup()->show(false, "settings");
        QTRY_VERIFY(app.settingsWindow()->findChild<QObject *>("modelSetupSheet"));
        app.settingsWindow()->close(); // as the window manager does (Super+W)
        QTRY_VERIFY(!app.settings.modelSetup()->isOpen());
        app.settings.modelSetup()->show(false);
        QTRY_VERIFY(sheetOpenInTheMainWindow(app));
        app.settings.modelSetup()->skip();
    }

    // The look shot (OMARCHY_LOOK_KEYS="Ctrl+,") takes the Settings window while it is the one shown (the sheet is in the main window).
    void theLookShotTakesTheSettingsWindowWhileItIsShown() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(fugue::lookShotWindow(app.window), app.window);
        app.openSettingsWindow();
        QTRY_VERIFY(shown(app));
        QCOMPARE(fugue::lookShotWindow(app.window), app.settingsWindow());
        app.settingsWindow()->close();
        QCOMPARE(fugue::lookShotWindow(app.window), app.window);
    }

    // Not only the questions: any modal popup that opens in the main window (here the model folder setup of Get ready) closes Settings first.
    void aModalPopupOfTheMainWindowClosesSettingsFirst() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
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
        app.openSettingsWindow();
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
        app.openSettingsWindow();
        app.commands.trigger("cache.clear-previews"); // Settings > Cache asks about the previews
        QTRY_VERIFY(shown(app));
        QTRY_VERIFY(find(app.settingsWindow(), "cacheQuestion"));
        QVERIFY(app.settingsWindow()->isVisible());
    }

    // What Settings opens shows in Settings: the model folder setup asked from Folders is not behind it, and the main window's own is there.
    void theModelFolderSetupShowsInTheWindowThatAskedForIt() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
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
