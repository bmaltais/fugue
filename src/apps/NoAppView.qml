pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"

// "No app yet" (docs/ui-ergonomics.md, 2026-12-01 "The left bar"): This app was pressed on a plain graph. It says what an app is and has one
// button, Make an app from this graph, which opens the builder as File > Make app… (Ctrl+Alt+M) does. Nothing opens by itself, and the way
// back is This graph in the left bar (or Ctrl+Alt+A). It sits in the canvas's place, a kit panel like the shelf and the App page, and is made
// by Main.qml only while it is the body (apps/window_view.h), with the keyboard on its button, and by AppArea.qml in an area that shows the App.
Item {
    id: view
    objectName: "noAppView"
    readonly property bool empty: App.appShelf !== null && App.appShelf.landing // nothing to make an app of yet
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    function focusButton() { make.forceActiveFocus(Qt.OtherFocusReason) }
    readonly property real gap: look.params.areaLayout === "panes" ? 0 : look.params.areaGap * u

    KitPanel {
        anchors { fill: parent; margins: view.gap }
        look: view.look
        tone: "dusk"
        calm: true

        ColumnLayout {
            anchors.centerIn: parent
            width: Math.min(parent.width - 8 * view.u, 54 * view.u)
            spacing: 2 * view.u
            Text {
                textFormat: Text.PlainText
                objectName: "noAppTitle"
                Layout.fillWidth: true
                text: qsTr("No app yet")
                horizontalAlignment: Text.AlignHCenter
                color: view.look.text
                readonly property bool serif: view.look.params.titleFont === "serif"
                font.family: serif ? (view.look.serifFont !== "" ? view.look.serifFont : "Noto Serif") : Application.font.family
                font.pixelSize: Math.round(view.look.textSize * 8 / 3)
                font.weight: serif ? Font.Normal : Font.DemiBold
                font.variableAxes: serif ? ({ "wght": 420 }) : ({})
                Accessible.role: Accessible.Heading
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("This workflow is a graph only. An app shows a simple form: you pick which inputs it asks for and which picture it gives.")
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                color: view.look.label
                font.pixelSize: view.look.textSize
            }
            ViewButton {
                id: make
                objectName: "noAppMake"
                visible: !view.empty
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: view.u
                look: view.look
                Layout.preferredHeight: 9 * view.u
                Layout.preferredWidth: implicitWidth + 4 * view.u
                primary: true
                text: qsTr("Make an app from this graph")
                onTapped: App.commands.trigger("app.make")
            }
        }
    }
}
