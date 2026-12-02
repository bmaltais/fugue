// The bars and panels in the real window (Main.qml, offscreen, #129): the Bars and panels menu lists each with
// a check, H hides all the chrome and brings it back as it was, and the menu bar's mode is kept. A menu
// bar that is not shown auto-hides (#160): a handle stays, the bar slides in over the canvas for the
// pointer, F10 and the Alt keys and slides out again.

#include <QQuickStyle>
#include <QtTest>

#include "../canvas/canvas_app.h"
#include "../test_shard.h"

using namespace canvas_test;

namespace {

const char *small = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [20, 100]}}}
})";

bool checked(App &app, const QString &id) { return app.commands.entry(id).value("checked").toBool(); }

QQuickItem *named(App &app, const QString &name) { return item(app.window->contentItem(), name); }

// Made and shown: an item the window drops, or hides, is not "there".
bool there(App &app, const QString &name) {
    const QQuickItem *found = named(app, name);
    return found && found->isVisible();
}

// Whether the menu allows the tabs is its own property: a narrow row hides them too.
bool tabsAllowed(App &app) { return named(app, "workflowTabs")->property("allowed").toBool(); }

QQuickItem *host(App &app) { return named(app, "autoHide"); }
bool pinned(App &app) { return host(app)->property("pinned").toBool(); }
qreal slide(App &app) { return host(app)->property("slide").toDouble(); }
// A top menu's popup is open.
bool isOpen(QQuickWindow *window, const QString &name) {
    auto *popup = window->findChild<QObject *>(name);
    return popup && popup->property("visible").toBool();
}
QPoint centerOf(QQuickItem *it) { return it->mapToScene(QPointF(it->width() / 2, it->height() / 2)).toPoint(); }
// The pointer to a place of the window, then away to the middle of the canvas.
// QTest sends no move to where the last one went (also in an earlier window), so a window that has
// never had the pointer would keep its hover where Qt guessed it: move off the spot first.
void pointerTo(App &app, const QPoint &at) {
    QTest::mouseMove(app.window, at + QPoint(5, 5));
    QTest::mouseMove(app.window, at);
}
void pointerAway(App &app) { pointerTo(app, QPoint(app.window->width() / 2, app.window->height() / 2)); }

} // namespace

class TestChromeWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void theWindowMenuListsEveryBarWithACheck() {
        App app(load(small));
        QVERIFY(app.open());
        const QVariantMap window = app.commands.menu("bar").at(3).toMap();
        QCOMPARE(window.value("title").toString(), QString("&Window"));
        // The bars are in the Window menu's Bars submenu, the panels beside it as rows.
        QStringList listed;
        for (const QVariant &row : window.value("items").toList()) {
            listed << row.toMap().value("command").toString();
            for (const QVariant &inner : row.toMap().value("items").toList())
                listed << inner.toMap().value("command").toString();
        }
        for (const char *id : {"panel.nodes", "panel.workflows", "panel.models", "panel.queue", "view.focus-mode"})
            QVERIFY2(listed.contains(QString::fromLatin1(id)), id);
        for (const char *id : {"view.toggle-menu-bar", "view.toggle-tabs", "view.toggle-run-toolbar", "view.toggle-selection-toolbar",
                               "view.toggle-breadcrumb", "view.toggle-run-status", "view.toggle-zoom-readout"}) {
            QVERIFY2(app.commands.contains(id), id);
            QVERIFY2(listed.contains(QString::fromLatin1(id)), id);
            QVERIFY2(checked(app, id), id);
        }
        QVERIFY(there(app, "menuBar"));
        QVERIFY(named(app, "workflowTabs"));
        QVERIFY(there(app, "zoomPill"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aHiddenBarIsGoneAndItsCheckIsOff() {
        App app(load(small));
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("view.toggle-tabs"));
        QTRY_VERIFY(!tabsAllowed(app));
        QVERIFY(!checked(app, "view.toggle-tabs"));
        QVERIFY(app.commands.trigger("view.toggle-zoom-readout"));
        QTRY_VERIFY(!there(app, "zoomPill"));
        QVERIFY(app.commands.trigger("view.toggle-tabs"));
        QTRY_VERIFY(tabsAllowed(app));
    }

    // Owner, 2026-12-01: one workflow has its tab too, so its name is always on the window.
    void oneWorkflowHasItsTab() {
        App app(load(small));
        QVERIFY(app.open());
        QCOMPARE(app.workflows.tabs().size(), 1);
        QTRY_VERIFY(there(app, "workflowTabs") && there(app, "tab-0"));
        QQuickItem *title = named(app, "tabTitle");
        QVERIFY(title && title->isVisible());
        QCOMPARE(title->property("text").toString(), app.workflows.tabs().first().toMap().value("title").toString());
        // A name too long for the tab shows whole when the pointer rests on it.
        const QString longName = "A very long template name that no tab of this bar can show whole";
        QVERIFY(app.workflows.renameTab(0, longName));
        QTRY_VERIFY(named(app, "tabTitle")->property("truncated").toBool());
        QTest::mouseMove(app.window, centerOf(named(app, "tab-0")) + QPoint(3, 0));
        QTest::mouseMove(app.window, centerOf(named(app, "tab-0")));
        QTRY_VERIFY(named(app, "tabRunTip") && named(app, "tabRunTip")->isVisible());
        QCOMPARE(named(app, "tabRunTip")->property("text").toString(), longName);
        QVERIFY(app.commands.trigger("view.toggle-tabs"));
        QTRY_VERIFY(!there(app, "workflowTabs"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void hidingTheMenuBarLeavesAHandleNotNothing() {
        App app(load(small));
        QVERIFY(app.open());
        QVERIFY(pinned(app));
        const qreal canvasTop = app.canvas->mapToScene(QPointF(0, 0)).y();
        QVERIFY(canvasTop >= 28);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QVERIFY(!checked(app, "view.toggle-menu-bar"));
        QTRY_VERIFY(!pinned(app));
        QTRY_COMPARE(slide(app), 0.0);
        // The handle and the hot edge are drawn, 28px or more, and no notice says "F10".
        QQuickItem *handle = named(app, "autoHideHandle");
        QVERIFY(handle && handle->isVisible());
        QVERIFY(handle->width() >= 28 && handle->height() >= 28);
        QQuickItem *edge = named(app, "autoHideEdge");
        QVERIFY(edge && edge->isVisible());
        QCOMPARE(edge->width(), qreal(app.window->width()));
        QVERIFY(handle->mapToScene(QPointF(0, 0)).y() >= 0);
        QVERIFY(!named(app, "chromeHint"));
        // The bar is out of the window, and the canvas took its place: only the edge is left.
        QQuickItem *bar = named(app, "menuBar");
        QVERIFY(!bar || !bar->isVisible() || bar->mapToScene(QPointF(0, bar->height())).y() <= 0);
        // (the Graph's area header, 28px, stays above it)
        QVERIFY(app.canvas->mapToScene(QPointF(0, 0)).y() < 40);
        // Checking it again pins it back.
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_VERIFY(pinned(app));
        QTRY_COMPARE(app.canvas->mapToScene(QPointF(0, 0)).y(), canvasTop);
    }

    void thePointerAtTheEdgeSlidesItInAndLeavingSlidesItOutWithoutResizingTheCanvas() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        const QRectF before(app.canvas->mapToScene(QPointF(0, 0)), QSizeF(app.canvas->width(), app.canvas->height()));
        pointerTo(app, QPoint(400, 1));
        // Not at once (a short dwell), then in; the canvas keeps its size and place all along.
        QElapsedTimer clock;
        clock.start();
        while (slide(app) < 1.0 && clock.elapsed() < 3000) {
            const QRectF now(app.canvas->mapToScene(QPointF(0, 0)), QSizeF(app.canvas->width(), app.canvas->height()));
            QCOMPARE(now, before);
            QTest::qWait(10);
        }
        QCOMPARE(slide(app), 1.0);
        QQuickItem *bar = named(app, "menuBar");
        QVERIFY(bar && bar->isVisible());
        QCOMPARE(bar->mapToScene(QPointF(0, 0)).y(), 0.0);
        pointerAway(app);
        while (slide(app) > 0.0 && clock.elapsed() < 6000) {
            const QRectF now(app.canvas->mapToScene(QPointF(0, 0)), QSizeF(app.canvas->width(), app.canvas->height()));
            QCOMPARE(now, before);
            QTest::qWait(10);
        }
        QCOMPARE(slide(app), 0.0);
        QVERIFY(!bar->isVisible());
    }

    void aClickOnTheHandleSlidesItIn() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        const QPoint at = centerOf(named(app, "autoHideHandle"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, at);
        QVERIFY(host(app)->property("revealed").toBool());
        QTRY_COMPARE(slide(app), 1.0);
    }

    void f10SlidesItInOpensTheFirstMenuAndTheMenuClosingSlidesItOut() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F10);
        QTRY_COMPARE(slide(app), 1.0);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QVERIFY(!pinned(app)); // the remembered mode did not change
        QVERIFY(!checked(app, "view.toggle-menu-bar"));
        // The menu stays under its title while it is open, however long.
        QTest::qWait(700);
        QCOMPARE(slide(app), 1.0);
        app.key(Qt::Key_Escape); // closes the menu; the bar goes with it
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QTRY_COMPARE(slide(app), 0.0);
    }

    void aCommandChosenFromTheMenuSlidesItOut() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        app.canvas->forceActiveFocus();
        const int tabs = app.workflows.tabs().size();
        app.key(Qt::Key_F10);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QTest::qWait(300);
        app.key(Qt::Key_Return); // File > New
        QTRY_VERIFY(app.workflows.tabs().size() > tabs);
        QTRY_COMPARE(slide(app), 0.0);
    }

    void escapeSlidesItOutWhenNoMenuIsOpen() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        pointerTo(app, QPoint(400, 1));
        QTRY_COMPARE(slide(app), 1.0);
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_Escape);
        QTRY_COMPARE(slide(app), 0.0);
        // The pointer is still on the edge: it stays out until the pointer leaves and returns.
        QTest::qWait(400);
        QCOMPARE(slide(app), 0.0);
        pointerAway(app);
        pointerTo(app, QPoint(400, 1));
        QTRY_COMPARE(slide(app), 1.0);
    }

    void altMnemonicsWorkWhileTheBarIsOut() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        app.canvas->forceActiveFocus();
        QTest::keyClick(app.window, 'R', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QCOMPARE(named(app, "menuBar")->property("current").toInt(), 2); // Run
        QTRY_COMPARE(slide(app), 1.0);
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!isOpen(app.window, "menuDropdown"));
        QTRY_COMPARE(slide(app), 0.0);
    }

    void focusModeHidesTheHandleAndRestoresTheModeButF10StillWorks() {
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_VERIFY(there(app, "autoHideHandle"));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_H);
        QTRY_VERIFY(!there(app, "autoHideHandle"));
        QTRY_VERIFY(!there(app, "autoHideEdge"));
        QTRY_COMPARE(app.canvas->mapToScene(QPointF(0, 0)).y(), 0.0);
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_F10); // shows alone, over the canvas
        QTRY_COMPARE(slide(app), 1.0);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QCOMPARE(app.canvas->mapToScene(QPointF(0, 0)).y(), 0.0);
        app.key(Qt::Key_Escape);
        QTRY_COMPARE(slide(app), 0.0);
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_H);
        QTRY_VERIFY(there(app, "autoHideHandle")); // back as it was: auto-hide
        QVERIFY(!pinned(app));
    }

    // Pictures of the bar out (the edge and the handle), and in: skipped unless FUGUE_SHOT_DIR names a
    // folder (docs/recording-screenshots.md). Not committed; for reading.
    void picturesOfTheBarOutAndIn() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("FUGUE_SHOT_DIR names the folder for the pictures");
        App app(load(small));
        QVERIFY(app.open());
        pointerAway(app);
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QTRY_COMPARE(slide(app), 0.0);
        QTest::qWait(100);
        QVERIFY(test_support::grab(app.window).copy(0, 0, 480, 140).save(out + "/menubar-out.png"));
        // The handle under the pointer, then the bar in, then a menu open under it.
        pointerTo(app, centerOf(named(app, "autoHideHandle")));
        QTest::qWait(60);
        QVERIFY(test_support::grab(app.window).copy(0, 0, 480, 140).save(out + "/menubar-handle-hover.png"));
        QTRY_COMPARE(slide(app), 1.0);
        QTest::qWait(100);
        QVERIFY(test_support::grab(app.window).copy(0, 0, 480, 140).save(out + "/menubar-in.png"));
        app.canvas->forceActiveFocus();
        QTest::keyClick(app.window, 'E', Qt::AltModifier);
        QTRY_VERIFY(isOpen(app.window, "menuDropdown"));
        QTest::qWait(300);
        QVERIFY(test_support::grab(app.window).copy(0, 0, 480, 360).save(out + "/menubar-in-menu.png"));
    }

    void theModeIsKeptAsAWordAndResetShowsTheBar() {
        App app(load(small));
        QVERIFY(app.open());
        const auto stored = [&] {
            QFile file(app.dir.path() + "/chrome.json");
            return file.open(QIODevice::ReadOnly)
                       ? QJsonDocument::fromJson(file.readAll()).object().value("visible").toObject().value("menu-bar")
                       : QJsonValue();
        };
        QVERIFY(app.commands.trigger("view.toggle-menu-bar"));
        QCOMPARE(stored().toString(), QString("auto-hide"));
        QVERIFY(app.commands.trigger("view.reset-bars"));
        QTRY_VERIFY(pinned(app));
        QCOMPARE(stored().toString(), QString("shown"));
    }

    void hKeyHidesAllTheChromeAndBringsItBackAsItWas() {
        App app(load(small));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        app.sidePanels.setTab("nodes");
        QTRY_VERIFY(named(app, "sidePanel"));
        QVERIFY(app.commands.trigger("view.toggle-tabs")); // already hidden: stays so
        QTRY_VERIFY(!tabsAllowed(app));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_H);
        QTRY_VERIFY(!pinned(app));
        QTRY_VERIFY(!there(app, "autoHideHandle")); // focus mode hides the handle too
        QTRY_VERIFY(!named(app, "sidePanel"));
        QTRY_VERIFY(!there(app, "zoomPill"));
        QTRY_COMPARE(app.canvas->x(), 0.0);
        QTRY_VERIFY(named(app, "chromeHint"));
        app.key(Qt::Key_H);
        QTRY_VERIFY(pinned(app));
        QTRY_VERIFY(named(app, "sidePanel"));
        QTRY_VERIFY(there(app, "zoomPill"));
        QVERIFY(!tabsAllowed(app));
        QCOMPARE(app.sidePanels.tab(), QString("nodes"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aPanelOpenedInFocusModeShowsAlone() {
        App app(load(small));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_H);
        QTRY_VERIFY(!pinned(app));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_W);
        QTRY_VERIFY(named(app, "workflowsPanel"));
        QVERIFY(!pinned(app));
    }
};

FUGUE_TEST_MAIN(TestChromeWindow, QGuiApplication)
#include "test_chrome_window.moc"
