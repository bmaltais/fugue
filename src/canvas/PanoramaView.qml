pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../kit"
import "widgets"

// 360 View's face (spec 14.2): the view the node will cut out of its panorama, live. The picture is uploaded to the GPU once and a
// shader (shaders/panorama/panorama.frag, the kernel's own projection) looks through the selected view's camera, so a drag or the
// wheel never costs a CPU re-projection. Drag looks around (the picture follows the pointer), the wheel changes the focal length
// (Shift+wheel rolls), the arrows, + and - do the same from the keyboard. The frame has the view's aspect ratio; the focal length
// (typed or from the wheel) and the field of view along the frame's long side are shown. The views are chips: select one, Add view
// keeps the camera as a new one, the shape is a menu and a view can be removed. It knows nothing of nodes or the canvas: give it the
// views; it announces what a person does, one signal per gesture.
//
// Input:  source (the panorama's file), fallback (a smaller copy of it for a file Qt cannot read), pixels (the file's size), views
//         ([{yaw, pitch, roll, focal, aspect}]), selected, editable, problem (what is wrong with the views, said instead of the picture),
//         wheelModifiers (held to let the wheel in; Qt.KeyboardModifierMask: any), ownWheel (off on a canvas card, which gives it the wheel).
// Output: looked({yaw, pitch, roll, focal}: the numbers the gesture changed) at the end of a drag, a typed focal length, a key, and half a second after the last wheel step
//         of a run; shaped(aspect), added(), picked(index), removed(index), pressed, leave (Escape: the Graph's keys again).
// On the software renderer there is no shader to draw with: it says so, and the rest still works.
Item {
    id: root
    required property CanvasLook look
    property url source
    property url fallback
    property size pixels: Qt.size(0, 0)
    property var views: []
    property int selected: 0
    property bool editable: true
    property string problem
    property int wheelModifiers: Qt.NoModifier
    property bool ownWheel: true
    // The card showing it (CanvasNode), none off the canvas: where another card lies over this one the pointer is not its own.
    property var card: null
    containmentMask: CardTopMask { item: root; card: root.card }
    property real cornerRadius: 0

    signal looked(var camera)
    signal shaped(string aspect)
    signal added
    signal picked(int index)
    signal removed(int index)
    signal pressed
    signal leave

    // The widest the picture is given to the GPU at, and why that is enough: 4096 across a panorama is 11 pixels a degree, twice what the
    // face's frame holds at its default 24 mm (74 degrees over about 400 pixels: 5), and it is 43 MB on the GPU with its mip maps (8192:
    // 171 MB, 128 MB of it decoded again for each face). A tight zoom magnifies it; the node's saved views are made from the file itself.
    readonly property int textureCap: 4096
    readonly property bool gpu: GraphicsInfo.api !== GraphicsInfo.Software
    readonly property bool active: editable && views.length > 0

    readonly property var chosen: views[Math.min(selected, views.length - 1)] ?? ({yaw: 0, pitch: 0, roll: 0, focal: 24, aspect: "3:2"})
    // The camera as it is now: a gesture's, until it ends, else the selected view's.
    property var live: null
    property var liveBase: null // the selected view's camera when `live` began: what a gesture changed is what differs from it
    readonly property var camera: live ?? chosen
    readonly property size shape: PanoramaGeometry.ratio(chosen.aspect)
    readonly property real frameAspect: shape.height > 0 ? shape.width / shape.height : 1.5
    readonly property real fieldOfView: PanoramaGeometry.fieldOfView(camera.focal)
    readonly property var axes: PanoramaGeometry.axes(camera.yaw, camera.pitch, camera.roll)
    readonly property real band: 9 * look.unit

    Accessible.role: Accessible.Graphic
    Accessible.name: qsTr("360 view")
    Accessible.description: qsTr("Drag to look around, the wheel to zoom, Shift and the wheel to roll. The arrows look, plus and minus zoom.")
    activeFocusOnTab: true

    // The views changed under a gesture that is not announced yet (an undo, an agent's write, an edit elsewhere: the face's own writes
    // flush first): the pending run is announced now, what it changed on top of what was written. Another view shown ends it: the run
    // belongs to the view no longer shown. Later, not inside the change: the write answers with a change of the views again.
    onViewsChanged: if (live !== null) Qt.callLater(flush)
    onSelectedChanged: stopGesture()
    function stopGesture() {
        wheelTimer.stop()
        live = null
    }
    // Shows `changes` of the camera now; `flush` announces them.
    function aim(changes) {
        if (live === null)
            liveBase = {yaw: chosen.yaw, pitch: chosen.pitch, roll: chosen.roll, focal: chosen.focal}
        const next = Object.assign({yaw: camera.yaw, pitch: camera.pitch, roll: camera.roll, focal: camera.focal}, changes)
        next.pitch = Math.max(-90, Math.min(90, next.pitch))
        next.focal = Math.max(PanoramaGeometry.minFocal, Math.min(PanoramaGeometry.maxFocal, next.focal))
        live = next
    }
    function flush() {
        wheelTimer.stop()
        if (live === null)
            return
        const done = live
        live = null
        const changed = {}
        for (const key of ["yaw", "pitch", "roll", "focal"]) {
            if (done[key] !== liveBase[key])
                changed[key] = done[key]
        }
        if (Object.keys(changed).length > 0)
            root.looked(changed)
    }
    // A step (a key or the wheel) shows at once and is announced after a pause, so a run of them is one undo step.
    function step(changes) {
        aim(changes)
        wheelTimer.restart()
    }
    Timer {
        id: wheelTimer
        interval: 500
        onTriggered: root.flush()
    }

    // The wheel, from the view's own pointer or from the canvas: whether it was this view's.
    function wheelBy(event) {
        const any = root.wheelModifiers === Qt.KeyboardModifierMask
        if (!root.active || !root.enabled || event.angleDelta.y === 0 || (event.modifiers & Qt.ControlModifier)
                || (!any && (event.modifiers & root.wheelModifiers) !== root.wheelModifiers))
            return false
        const notches = event.angleDelta.y / 120
        if (event.modifiers & Qt.ShiftModifier)
            step({roll: camera.roll + notches})
        else
            step({focal: camera.focal * Math.pow(1.1, notches)})
        return true
    }

    Rectangle {
        anchors.fill: parent
        radius: root.cornerRadius
        color: root.look.canvas
    }

    // The picture: the texture the shader samples. Not drawn itself. A file is read through the "panorama" provider (panorama_provider.h),
    // which decodes it once at the texture's size and hands the same pixels to a face that is rebuilt and to a second node on the same
    // picture, so the Image does not cache its own copy.
    Image {
        id: panorama
        readonly property bool unreadable: status === Image.Error && root.source != root.fallback
        readonly property string file: String(root.source)
        visible: false
        source: unreadable ? root.fallback : file.startsWith("file:///") ? "image://panorama/" + root.textureCap + "/" + file.substring(8) : root.source
        asynchronous: true
        cache: false
        mipmap: true
        smooth: true
    }

    // The frame, at the view's aspect ratio, as large as fits between the two bands.
    Item {
        id: frame
        objectName: "panoramaFrame"
        readonly property real room: root.height - 2 * root.band - 2 * root.look.unit
        width: Math.max(0, Math.min(root.width - 2 * root.look.unit, room * root.frameAspect))
        height: root.frameAspect > 0 ? width / root.frameAspect : 0
        x: (root.width - width) / 2
        y: root.band + (root.height - 2 * root.band - height) / 2
        clip: true

        ShaderEffect {
            id: shade
            objectName: "panoramaLook"
            anchors.fill: parent
            visible: root.gpu && panorama.status === Image.Ready && root.problem === ""
            readonly property variant source: panorama
            readonly property vector3d axisRight: root.axes.right
            readonly property vector3d axisUp: root.axes.up
            readonly property vector3d axisFront: root.axes.front
            readonly property vector2d extent: root.frameAspect >= 1 ? Qt.vector2d(1, 1 / root.frameAspect) : Qt.vector2d(root.frameAspect, 1)
            readonly property real tanScale: PanoramaGeometry.sensorHalfSide / root.camera.focal
            vertexShader: "qrc:/canvas/shaders/panorama/panorama.vert.qsb"
            fragmentShader: "qrc:/canvas/shaders/panorama/panorama.frag.qsb"
        }
        Rectangle {
            anchors.fill: parent
            color: "transparent"
            border.width: 1
            border.color: Qt.rgba(1, 1, 1, 0.55)
        }
    }

    // What the face says in place of the picture.
    Text {
        objectName: "panoramaStatus"
        anchors.centerIn: frame
        width: Math.max(frame.width, root.width - 4 * root.look.unit)
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        visible: text !== ""
        color: "white"
        font.pixelSize: root.look.captionSize
        text: root.problem !== "" ? root.problem
              : !root.gpu ? qsTr("The 360 view needs a GPU.")
              : panorama.status === Image.Loading ? qsTr("Reading the 360 picture…")
              : panorama.status === Image.Error ? qsTr("The 360 picture cannot be read.")
              : ""
    }

    MouseArea {
        id: pointer
        objectName: "panoramaPointer"
        anchors.fill: parent
        enabled: root.active
        cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
        property real fromX
        property real fromY
        property var from
        property bool moved: false
        onPressed: mouse => {
            root.forceActiveFocus()
            root.pressed()
            root.flush()
            fromX = mouse.x
            fromY = mouse.y
            from = {yaw: root.camera.yaw, pitch: root.camera.pitch}
            moved = false
        }
        onPositionChanged: mouse => {
            if (!pressed)
                return
            // The picture follows the pointer: a pixel is as many degrees as the frame's long side has over its pixels (tan, at the middle).
            const longSide = Math.max(frame.width, frame.height)
            const perPixel = longSide > 0 ? 2 * PanoramaGeometry.sensorHalfSide / root.camera.focal / longSide * 180 / Math.PI : 0
            if (Math.abs(mouse.x - fromX) + Math.abs(mouse.y - fromY) > 2)
                moved = true
            if (moved)
                root.aim({yaw: from.yaw - (mouse.x - fromX) * perPixel, pitch: from.pitch + (mouse.y - fromY) * perPixel})
        }
        onReleased: root.flush()
        onCanceled: root.stopGesture()
        onWheel: wheel => wheel.accepted = root.ownWheel && root.wheelBy(wheel)
    }

    Keys.onShortcutOverride: event => {
        const chord = event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier) // those are the window's
        event.accepted = root.active && (event.key === Qt.Key_Escape || (chord === 0
                         && [Qt.Key_Left, Qt.Key_Right, Qt.Key_Up, Qt.Key_Down, Qt.Key_Plus, Qt.Key_Minus, Qt.Key_Equal].indexOf(event.key) >= 0))
    }
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape) {
            root.flush()
            root.leave()
            event.accepted = true
            return
        }
        const turn = 5 * (event.modifiers & Qt.ShiftModifier ? 0.2 : 1)
        const keys = {
            [Qt.Key_Left]: {yaw: camera.yaw - turn}, [Qt.Key_Right]: {yaw: camera.yaw + turn},
            [Qt.Key_Up]: {pitch: camera.pitch + turn}, [Qt.Key_Down]: {pitch: camera.pitch - turn},
            [Qt.Key_Plus]: {focal: camera.focal * 1.1}, [Qt.Key_Equal]: {focal: camera.focal * 1.1}, [Qt.Key_Minus]: {focal: camera.focal / 1.1}
        }
        if (!root.active || keys[event.key] === undefined)
            return
        root.step(keys[event.key])
        event.accepted = true
    }
    onActiveFocusChanged: if (!activeFocus) flush()
    Rectangle {
        anchors.fill: frame
        anchors.margins: -2
        visible: root.activeFocus && FocusInput.keyboard
        color: "transparent"
        border.width: 2
        border.color: root.look.accent
    }

    // ---- the top band: the focal length and what it sees, and the shape --------------------------------------------

    Row {
        id: lens
        objectName: "panoramaLens"
        x: root.look.unit
        y: (root.band - height) / 2
        height: 7 * root.look.unit
        spacing: root.look.unit
        Rectangle {
            id: focalBox
            readonly property bool editing: focalInput.activeFocus
            width: Math.max(10 * root.look.unit, focalInput.implicitWidth + unit.implicitWidth + 3 * root.look.unit)
            height: parent.height
            radius: root.look.smallCorner
            color: root.look.kitChip
            border.width: editing ? 1 : 0
            border.color: root.look.accent
            Accessible.role: Accessible.EditableText
            Accessible.name: qsTr("Focal length, millimetres")
            TextInput {
                id: focalInput
                objectName: "panoramaFocal"
                anchors.left: parent.left
                anchors.leftMargin: root.look.unit
                anchors.verticalCenter: parent.verticalCenter
                property bool dirty: false
                enabled: root.active
                text: shown()
                color: root.look.text
                selectionColor: Qt.alpha(root.look.text, 0.3)
                font.pixelSize: root.look.captionSize
                selectByMouse: true
                inputMethodHints: Qt.ImhFormattedNumbersOnly
                onTextEdited: dirty = true
                onActiveFocusChanged: {
                    if (activeFocus) {
                        root.pressed()
                        selectAll()
                    } else {
                        apply()
                    }
                }
                onAccepted: { apply(); root.forceActiveFocus() }
                Keys.onEscapePressed: { dirty = false; root.forceActiveFocus() }
                function shown() { return String(Math.round(root.camera.focal * 10) / 10) }
                function apply() {
                    const typed = TypedNumber.parse(text) // NaN for empty or not a number: the focal length stays as it was
                    if (dirty && isFinite(typed)) {
                        root.aim({focal: typed})
                        root.flush()
                    }
                    dirty = false
                    text = Qt.binding(shown)
                }
            }
            Text {
                id: unit
                anchors.left: focalInput.right
                anchors.leftMargin: root.look.unit / 2
                anchors.verticalCenter: parent.verticalCenter
                textFormat: Text.PlainText
                text: qsTr("mm")
                color: root.look.label
                font.pixelSize: root.look.captionSize
            }
        }
        Text {
            objectName: "panoramaFieldOfView"
            anchors.verticalCenter: parent.verticalCenter
            textFormat: Text.PlainText
            color: root.look.label
            font.pixelSize: root.look.captionSize
            // Along the long side of the frame: the width of a landscape view, the height of a portrait one.
            text: root.frameAspect >= 1 ? qsTr("%1° wide").arg(Math.round(root.fieldOfView)) : qsTr("%1° high").arg(Math.round(root.fieldOfView))
        }
        Text {
            objectName: "panoramaRoll"
            anchors.verticalCenter: parent.verticalCenter
            visible: Math.abs(root.camera.roll) >= 0.05
            textFormat: Text.PlainText
            color: root.look.label
            font.pixelSize: root.look.captionSize
            text: qsTr("roll %1°").arg(Math.round(root.camera.roll * 10) / 10)
        }
    }
    KitDropdown {
        id: aspectChoice
        objectName: "panoramaAspect"
        look: root.look
        anchors.right: parent.right
        anchors.rightMargin: root.look.unit
        y: (root.band - height) / 2
        height: 7 * root.look.unit
        text: root.chosen.aspect
        enabled: root.active
        open: aspectMenu.opened
        elide: Text.ElideRight
        Accessible.name: qsTr("Shape of the view")
        onTapped: aspectMenu.openUnder(aspectChoice)
        WidgetMenu {
            id: aspectMenu
            objectName: "panoramaAspectMenu"
            look: root.look
            parent: Overlay.overlay
            anchorWidth: Math.max(aspectChoice.width, 12 * root.look.unit)
            entries: PanoramaGeometry.aspects.map(a => ({text: a, value: a, checked: a === root.chosen.aspect}))
            onPicked: value => { root.flush(); root.shaped(value); root.forceActiveFocus() }
        }
    }

    // ---- the bottom band: the views ---------------------------------------------------------------------------------

    Row {
        id: shelf
        objectName: "panoramaViews"
        anchors.left: parent.left
        anchors.leftMargin: root.look.unit
        anchors.right: parent.right
        anchors.rightMargin: root.look.unit
        y: root.height - root.band + (root.band - height) / 2
        height: 7 * root.look.unit
        spacing: root.look.unit
        ListView {
            id: chips
            objectName: "panoramaChips"
            width: shelf.width - buttons.width - shelf.spacing
            height: parent.height
            orientation: ListView.Horizontal
            spacing: root.look.unit / 2
            clip: true
            interactive: contentWidth > width
            model: root.views.length
            currentIndex: root.selected
            onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)
            delegate: KitChip {
                required property int index
                look: root.look
                objectName: "panoramaChip" + index
                height: chips.height
                text: String(index + 1)
                success: index === root.selected // the view shown: the quiet marking alone is faint on a dark card
                enabled: root.active
                tip: qsTr("View %1: %2, %3 mm").arg(index + 1).arg(root.views[index]?.aspect ?? "").arg(Math.round((root.views[index]?.focal ?? 0) * 10) / 10)
                onTapped: { root.flush(); root.picked(index) }
            }
        }
        Row {
            id: buttons
            spacing: root.look.unit / 2
            KitChip {
                objectName: "panoramaRemove"
                look: root.look
                height: 7 * root.look.unit
                round: true
                glyph: "trash-2"
                tip: qsTr("Remove view")
                danger: true
                enabled: root.active
                dimmed: root.views.length < 2
                onTapped: if (root.views.length > 1) { root.flush(); root.removed(root.selected) }
            }
            KitChip {
                objectName: "panoramaAdd"
                look: root.look
                height: 7 * root.look.unit
                glyph: "plus"
                text: qsTr("Add view")
                tip: qsTr("Keep this camera and start another view from it")
                enabled: root.active
                dimmed: root.views.length >= PanoramaGeometry.maxViews
                onTapped: if (root.views.length < PanoramaGeometry.maxViews) { root.flush(); root.added() }
            }
        }
    }
}
