pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// The slim rail of an app's own window (`fugue --app`, the layout of ComfyUI App Mode's icon rail): Apps (the shelf of apps, to pick
// another app) and Results (this app's runs and the pictures to try). Each is an icon over a short word (ComfyUI's rail is icons only and
// the owner did not find the way back to the list), reached with Tab, worked with Enter or Space, a tooltip with the key where there is
// one, and mirrored at the end edge in right-to-left like any row. The full window has no such rail: its left bar (SideTabStrip.qml)
// has Apps and Results, and This app and This graph in place of the old Graph item.
KitPanel {
    id: rail
    objectName: "appRail"
    calm: true
    signal appsRequested
    signal resultsRequested

    implicitWidth: 14 * look.unit
    component RailItem: Item {
        id: item
        required property string glyph
        required property string label
        property string tip
        signal tapped
        Layout.fillWidth: true
        Layout.leftMargin: rail.look.unit
        Layout.rightMargin: rail.look.unit
        implicitHeight: 11.5 * rail.look.unit
        activeFocusOnTab: true
        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.onPressAction: item.tapped()
        Keys.onReturnPressed: event => KitKeys.press(event, () => item.tapped())
        Keys.onEnterPressed: event => KitKeys.press(event, () => item.tapped())
        Keys.onSpacePressed: event => KitKeys.press(event, () => item.tapped())
        Rectangle {
            anchors.fill: parent
            radius: Math.min(rail.look.params.cornerChip * rail.look.unit, 0.45 * height)
            color: tap.pressed ? rail.look.menuRow : hover.hovered ? rail.look.kitChipHover : rail.look.kitChip
            border.width: item.activeFocus && FocusInput.keyboard ? 2 : 0
            border.color: rail.look.accent
            KitRaise { look: rail.look; radius: parent.radius }
        }
        Column {
            anchors.centerIn: parent
            spacing: rail.look.unit / 2
            Glyph {
                anchors.horizontalCenter: parent.horizontalCenter
                look: rail.look
                name: item.glyph
                color: item.activeFocus || hover.hovered ? rail.look.text : rail.look.label
                font.pixelSize: 18
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: item.label
                textFormat: Text.PlainText
                color: item.activeFocus || hover.hovered ? rail.look.text : rail.look.label
                font.pixelSize: rail.look.labelSize
            }
        }
        TapHandler { id: tap; gesturePolicy: TapHandler.WithinBounds; onTapped: item.tapped() }
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        ToolTip.visible: hover.hovered && item.tip !== ""
        ToolTip.delay: rail.look.tooltipDelay
        ToolTip.text: item.tip
    }
    ColumnLayout {
        anchors { fill: parent; topMargin: 2 * rail.look.unit; bottomMargin: 2 * rail.look.unit }
        spacing: rail.look.unit
        RailItem {
            objectName: "appRailApps"
            glyph: "layout-grid"
            label: qsTr("Apps")
            tip: KitKeys.withKeys(qsTr("All apps (%1)"), (App.commands.entry("app.show-all").keys ?? [])[0])
            onTapped: rail.appsRequested()
        }
        RailItem {
            objectName: "appRailResults"
            glyph: "history"
            label: qsTr("Results")
            tip: qsTr("Results and pictures")
            onTapped: rail.resultsRequested()
        }
    }
}
