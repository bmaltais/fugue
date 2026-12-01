// A press on a popup never reaches the handlers behind it (modal_guard.h): a tap, a drag, a row that shares its press. A bare window with every kind of
// handler behind a modal popup; the popup's own gestures (tap, reorder, flick) still work. The app's window itself: test_canvas_layers_window.

#include <QContextMenuEvent>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QtTest>

#include "modal_guard.h"

namespace {
const char *scene = R"(
import QtQuick
import QtQuick.Controls.Basic
ApplicationWindow {
    id: win
    width: 600; height: 400; visible: true
    property string behind
    property string front
    function openAll() { lower.open(); top.open(); side.open() }
    signal nest // a tap on the nest item runs it: an event delivered inside the delivery of another
    component Catch: Item {
        id: caught
        property string name
        ContextMenu.onRequested: win.behind += caught.name + " menu "
        anchors.fill: parent
        TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: win.behind += caught.name + " tap " }
        Item { anchors.fill: parent; TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.behind += caught.name + " shared tap " } }
        Item { anchors.fill: parent; DragHandler { target: null; onActiveChanged: if (active) win.behind += caught.name + " drag " } }
    }
    Catch { name: "window"; objectName: "windowCatch" }
    Item { x: 130; y: 50; width: 60; height: 40; TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: win.behind += "spot tap " } } // under sharedTap alone
    Popup { // a modal popup behind another: its content is behind too
        id: lower
        modal: true; parent: Overlay.overlay; width: 600; height: 400; padding: 0; closePolicy: Popup.NoAutoClose
        contentItem: Item { Catch { name: "lower" } }
    }
    Popup {
        id: top
        objectName: "top"
        modal: true; parent: Overlay.overlay; x: 50; y: 50; width: 500; height: 300; padding: 0; closePolicy: Popup.CloseOnEscape
        contentItem: Item {
            Rectangle { objectName: "tap"; width: 60; height: 40; TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: win.front += "tap " } }
            Rectangle { objectName: "sharedTap"; x: 80; width: 60; height: 40; TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.front += "tap " } }
            Rectangle { objectName: "grip"; x: 160; width: 60; height: 40; DragHandler { target: null; onActiveChanged: if (active) win.front += "drag " } }
            ListView {
                objectName: "list"; x: 240; width: 80; height: 80; model: 10
                delegate: Rectangle {
                    required property int index
                    objectName: "row" + index; width: 80; height: 40
                    TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.front += "tap " }
                }
            }
            ListView {
                x: 340; width: 80; height: 80; model: 2; interactive: false
                delegate: Rectangle {
                    required property int index
                    objectName: "dragRow" + index; width: 80; height: 40
                    TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.front += "tap " }
                    DragHandler { target: null; xAxis.enabled: false; onActiveChanged: if (active) win.front += "drag " }
                }
            }
            MouseArea { objectName: "area"; y: 120; width: 60; height: 40; onClicked: win.front += "tap " }
            Button { objectName: "button"; x: 80; y: 120; width: 60; height: 40; onClicked: win.front += "tap " }
            Item { x: 0; y: 220; width: 200; height: 60; TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.behind += "top tap " } } // under `side`
            Rectangle { objectName: "nest"; x: 240; y: 120; width: 60; height: 40; TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.nest() } }
            TextField { objectName: "field"; x: 320; y: 120; width: 100; height: 40; ContextMenu.onRequested: win.front += "menu " }
            Item { objectName: "blank"; x: 160; y: 120; width: 60; height: 40 }
        }
    }
    Popup { // not modal: its own area is its own too
        id: side
        parent: Overlay.overlay; x: 50; y: 270; width: 200; height: 60; padding: 0; closePolicy: Popup.NoAutoClose
        contentItem: Item { Rectangle { objectName: "sideTap"; width: 60; height: 40; TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: win.front += "tap " } } }
    }
}
)";
} // namespace

class TestModalGuard : public QObject {
    Q_OBJECT

    QQmlApplicationEngine m_engine;
    QQuickWindow *m_window = nullptr;

    QPoint m_inside;
    int m_insideDone = 0;

    QQuickItem *item(const char *name) const {
        std::function<QQuickItem *(QQuickItem *)> find = [&](QQuickItem *from) -> QQuickItem * {
            for (QQuickItem *child : from->childItems()) {
                if (child->objectName() == QLatin1String(name))
                    return child;
                if (QQuickItem *found = find(child))
                    return found;
            }
            return nullptr;
        };
        return find(m_window->contentItem());
    }
    QPoint at(const char *name) const {
        const QQuickItem *found = item(name);
        return found ? found->mapToScene(QPointF(20, 20)).toPoint() : QPoint(-1, -1);
    }
    void closeAll() {
        for (QObject *popup : m_window->findChildren<QObject *>())
            if (popup->inherits("QQuickPopup"))
                QMetaObject::invokeMethod(popup, "close");
    }
    void drag(const QPoint &from, const QPoint &by) {
        QTest::mousePress(m_window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 6; ++i)
            QTest::mouseMove(m_window, from + by * i / 6);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, from + by);
    }
    QString behind() const { return m_window->property("behind").toString(); }
    QString front() const { return m_window->property("front").toString(); }

public slots:
    void pressInside() {
        ++m_insideDone;
        QTest::mouseClick(m_window, Qt::LeftButton, {}, m_inside);
    }
    void closeAndPress() {
        closeAll();
        QTRY_COMPARE(at("row0"), QPoint(-1, -1));
        QTest::mouseClick(m_window, Qt::LeftButton, {}, m_inside);
    }

private slots:
    void initTestCase() {
        fugue::ModalGuard::install();
        m_engine.loadData(scene);
        QVERIFY(!m_engine.rootObjects().isEmpty());
        m_window = qobject_cast<QQuickWindow *>(m_engine.rootObjects().constFirst());
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
    }
    void init() {
        for (const char *name : {"behind", "front"})
            m_window->setProperty(name, QString());
        QMetaObject::invokeMethod(m_window, "openAll");
        QTRY_VERIFY(at("row0").x() >= 0 && m_window->findChild<QObject *>("top")->property("opened").toBool());
    }

    void aPressOnAPopupStaysInIt_data() {
        QTest::addColumn<QByteArray>("where");
        QTest::addColumn<QString>("click");
        QTest::addColumn<QPoint>("by");
        QTest::addColumn<QString>("dragged"); // null: what its own drag does is not this test's
        QTest::newRow("a control") << QByteArray("tap") << "tap " << QPoint(0, 30) << QString();
        QTest::newRow("a shared tap") << QByteArray("sharedTap") << "tap " << QPoint(0, 30) << QString();
        QTest::newRow("a drag grip") << QByteArray("grip") << "" << QPoint(0, 60) << "drag ";
        QTest::newRow("a row of a list") << QByteArray("row0") << "tap " << QPoint(30, 0) << QString();
        QTest::newRow("a row that is dragged") << QByteArray("dragRow0") << "tap " << QPoint(0, 60) << "drag ";
        QTest::newRow("a mouse area") << QByteArray("area") << "tap " << QPoint(30, 0) << QString();
        QTest::newRow("a button") << QByteArray("button") << "tap " << QPoint(30, 0) << QString();
        QTest::newRow("a popup that is not modal") << QByteArray("sideTap") << "tap " << QPoint(0, 30) << QString();
        QTest::newRow("nothing") << QByteArray("blank") << "" << QPoint(0, 60) << QString("");
    }
    void aPressOnAPopupStaysInIt() {
        QFETCH(QByteArray, where);
        QFETCH(QString, click);
        QFETCH(QPoint, by);
        QFETCH(QString, dragged);
        const QPoint from = at(where.constData());
        QTest::mouseClick(m_window, Qt::LeftButton, {}, from);
        QCOMPARE(behind(), QString());
        QCOMPARE(front(), click);
        m_window->setProperty("front", QString());
        drag(from, by);
        QCOMPARE(behind(), QString());
        if (!dragged.isNull())
            QCOMPARE(front(), dragged);
    }

    void aTouchDragOnAPopupStaysInIt() {
        const std::unique_ptr<QPointingDevice> screen(QTest::createTouchDevice());
        const QPoint from = at("tap");
        QTest::touchEvent(m_window, screen.get()).press(0, from);
        for (int i = 1; i <= 6; ++i) {
            QTest::touchEvent(m_window, screen.get()).move(0, from + QPoint(0, 10 * i));
            QTest::qWait(5); // a touch move is delivered with the frame
        }
        QTest::touchEvent(m_window, screen.get()).release(0, from + QPoint(0, 60));
        QCOMPARE(behind(), QString());
    }

    void aRightClickOnAPopupOpensNoMenuBehind() {
        for (const char *where : {"tap", "row0", "blank"})
            QTest::mouseClick(m_window, Qt::RightButton, {}, at(where));
        QContextMenuEvent key(QContextMenuEvent::Keyboard, QPoint(), QPoint()); // at the item with the focus
        QCoreApplication::sendEvent(m_window, &key);
        QCOMPARE(behind(), QString());
        QTest::mouseClick(m_window, Qt::RightButton, {}, at("field"));
        QCOMPARE(front(), QString("menu ")); // the popup's own
    }

    // A handler may run an event loop: a press in it is guarded, and one on what a closed popup showed is not.
    void aPressInsideADeliveryIsGuardedToo() {
        const auto nest = connect(m_window, SIGNAL(nest()), this, SLOT(pressInside()));
        m_inside = at("sharedTap");
        QTest::mouseClick(m_window, Qt::LeftButton, {}, at("nest"));
        disconnect(nest);
        QCOMPARE(m_insideDone, 1);
        QCOMPARE(front(), QString("tap "));
        QCOMPARE(behind(), QString());
        // The last event's masks are gone, also after an event in an event.
        QCOMPARE(item("windowCatch")->containmentMask(), nullptr);
    }
    void aPopupClosedInsideADeliveryHidesNothingMore() {
        const auto nest = connect(m_window, SIGNAL(nest()), this, SLOT(closeAndPress()));
        m_inside = at("blank");
        QTest::mouseClick(m_window, Qt::LeftButton, {}, at("nest"));
        disconnect(nest);
        QCOMPARE(behind(), QString("window tap window shared tap "));
    }

    // A long drag on an item (a brush stroke) does not mask what is behind, move by move.
    void aMoveThatAnItemHoldsMasksNothing() {
        QTest::mousePress(m_window, Qt::LeftButton, {}, at("area"));
        QSignalSpy masks(item("windowCatch"), &QQuickItem::containmentMaskChanged);
        for (int i = 1; i <= 6; ++i)
            QTest::mouseMove(m_window, at("area") + QPoint(i, 0));
        QCOMPARE(masks.size(), 0);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, at("area") + QPoint(6, 0));
        QCOMPARE(behind(), QString());
    }

    void aListStillFlicks() {
        QObject *list = m_window->findChild<QObject *>("top")->property("contentItem").value<QQuickItem *>()->findChild<QObject *>("list");
        QVERIFY(list);
        drag(at("row1"), QPoint(0, -50));
        QTRY_VERIFY(list->property("contentY").toReal() > 0);
        QCOMPARE(behind(), QString());
    }

    // A press made before the popup opened (a long press that opens it) ends where it began.
    void aGestureBegunBeforeThePopupEnds() {
        closeAll();
        QTRY_COMPARE(at("row0"), QPoint(-1, -1));
        QTest::mousePress(m_window, Qt::LeftButton, {}, QPoint(70, 70));
        QMetaObject::invokeMethod(m_window, "openAll");
        QTRY_VERIFY(at("row0").x() >= 0);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, QPoint(70, 70));
        QCOMPARE(behind(), QString("window tap window shared tap "));
    }
};

QTEST_MAIN(TestModalGuard)
#include "test_modal_guard.moc"
