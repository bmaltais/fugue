// A window that keeps its keys (#748, modal_guard.h) has them as key presses, and no window's shortcut takes them: Qt fires the shortcuts of
// a window while a window it is the transient parent of has the keyboard, which is how Settings' Tab opened the node search behind it.

#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QtTest>

#include "modal_guard.h"

namespace {
const char *scene = R"(
import QtQuick
import QtQuick.Controls.Basic
ApplicationWindow {
    id: main
    width: 300; height: 200; visible: true
    property int mainKeys: 0
    property string sideKeys
    property alias side: side
    Shortcut { sequence: "Ctrl+K"; onActivated: main.mainKeys++ }
    Window {
        id: side
        property bool ownKeys: true
        transientParent: main
        width: 200; height: 150; visible: true
        Item {
            anchors.fill: parent
            focus: true
            Keys.onPressed: event => { if (event.key !== Qt.Key_Control) main.sideKeys += (event.modifiers & Qt.ControlModifier ? "ctrl+" : "") + event.key + " " }
        }
    }
}
)";
}

class TestShortcutWindows : public QObject {
    Q_OBJECT

private slots:
    void aWindowThatKeepsItsKeysTakesThemAsPressesAndNoShortcutFires() {
        fugue::ModalGuard::install();
        QQmlApplicationEngine engine;
        engine.loadData(scene);
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *main = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        auto *side = main->property("side").value<QQuickWindow *>();
        QVERIFY(side);
        QVERIFY(QTest::qWaitForWindowExposed(main) && QTest::qWaitForWindowExposed(side));

        side->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(side));
        QTest::keyClick(side, Qt::Key_K, Qt::ControlModifier);
        QCOMPARE(main->property("mainKeys").toInt(), 0); // seen to fire without the guard (Qt's transient rule)
        QCOMPARE(main->property("sideKeys").toString(), QString("ctrl+%1 ").arg(int(Qt::Key_K)));

        main->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(main));
        QTest::keyClick(main, Qt::Key_K, Qt::ControlModifier);
        QCOMPARE(main->property("mainKeys").toInt(), 1); // and its own window still has them
    }
};

QTEST_MAIN(TestShortcutWindows)
#include "test_shortcut_windows.moc"
