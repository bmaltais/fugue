import QtQuick
import Fugue

// A picture of the run in the PhotoCraft panel (spec 4.2 Preview): PhotoCraft's canvas colour, a 1 px frame, the picture letterboxed and never
// stretched, 274 × 154 at text size 12 (as wide as the body). `waiting`: a spinner on the canvas until the first frame, never an empty box.
Rectangle {
    id: preview
    required property PhotoCraftTheme craft
    property url source
    property bool waiting: false
    property string pictureName

    implicitHeight: Math.round(width * 154 / 274)
    radius: craft.sizes.radiusSurface
    color: craft.colors.surfaceCanvas
    border.width: 1
    border.color: craft.colors.lineFrame
    Image {
        objectName: preview.pictureName
        anchors { fill: parent; margins: 1 }
        source: preview.source
        fillMode: Image.PreserveAspectFit
        cache: false
        asynchronous: true
        mirror: false
        visible: status === Image.Ready
    }
    Text {
        objectName: preview.pictureName + "Spinner"
        anchors.centerIn: parent
        visible: preview.waiting
        text: preview.craft.look.glyph("loader-circle")
        font.family: preview.craft.look.iconFont
        textFormat: Text.PlainText
        font.pixelSize: Math.round(preview.craft.sizes.iconMd * 1.25)
        color: preview.craft.colors.textMuted
        RotationAnimator on rotation {
            running: preview.waiting && preview.visible
            from: 0
            to: 360
            duration: 1000
            loops: Animation.Infinite
        }
    }
}
