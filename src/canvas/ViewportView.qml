pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit"

// A 3D view's viewport (spec 14.6): the point cloud drawn live from a camera that the mouse, the wheel and the keys
// move (ViewOrbit: Blender's navigation and the old GaussianViewer's keys), framed exactly as the node renders (the
// photo's aspect or the shape asked for, letterboxed), with the photo over it at an opacity the person sets. It knows nothing of nodes or
// the canvas: give it a cloud or a splat, the camera numbers and their limits; it announces the camera a person settles on.
//
// Input:  points (a fugue/points file) or splat (a Gaussian splat and its photo's camera, canvas/splat_data.h's
//         SplatSpec map), overlay (the photo's picture url), camera ({azimuth, ...}), limits
//         ({name: [min, max]}), shape ({aspect, width, height}; empty: the photo's), window, editable, wheelModifiers (held to let the wheel in; Qt.KeyboardModifierMask: any),
//         paint ({available, path, file, hint} of a mask painted over the view, none: no paint tools) and maskSize (its pixels; ViewportPaint.qml).
// Output: committed(camera) once per gesture (one undo step), pressed, leave (Escape: the keys go back to the
//         Graph), contextMenu(x, y) (a right click that did not drag), maskPainted(path) (the mask stored after a stroke or a shape).
// Keys go to it only while it has the focus (a press in it, or Tab); a ring says so.
Item {
    id: root
    required property CanvasLook look
    property string points
    property var splat: ({})
    property string overlay
    property var camera: ({})
    property var limits: ({})
    property var shape: ({})
    // The part of the view the node draws ({x, y, w, h}, fractions of the frame; empty or whole: all of it), outlined over the view.
    property var window: ({})
    property bool editable: true
    property var paint: ({})
    property size maskSize: Qt.size(0, 0)
    property int wheelModifiers: Qt.NoModifier
    // Off on a card of the canvas: the canvas gives it the wheel (wheelBy), and only when its card is on top there.
    property bool ownWheel: true
    // The card showing it (CanvasNode), none off the canvas: where another card lies over this one the pinch is not its own.
    property var card: null
    containmentMask: CardTopMask { item: root; card: root.card }
    property real cornerRadius: 0
    property color cornerColor: "transparent"
    // The photo over the view: shown or not (O), and how strongly.
    property bool overlayShown: false
    property real overlayAlpha: 0.5
    readonly property alias orbit: orbitModel
    readonly property alias cloud: cloudItem

    signal committed(var camera)
    signal pressed
    signal leave
    signal contextMenu(real x, real y)
    signal maskPainted(string path)

    activeFocusOnTab: true
    Accessible.role: Accessible.Graphic
    Accessible.name: qsTr("3D view")
    Accessible.description: qsTr("Drag to orbit, Shift+drag to pan, Ctrl+drag or the wheel to zoom. Home: the photo's view.")

    // The view's frame: the photo's aspect or the shape asked for, as large as fits, centred. What is outside it is not rendered.
    readonly property real aspect: {
        const s = cloudItem.sourceCamera
        return s.width > 0 && s.height > 0 ? s.width / s.height : (width > 0 && height > 0 ? width / height : 1)
    }
    Rectangle {
        anchors.fill: parent
        color: root.look.canvas
    }
    Item {
        id: frame
        objectName: "viewportFrame"
        width: Math.min(root.width, root.height * root.aspect)
        height: width / root.aspect
        x: (root.width - width) / 2
        y: (root.height - height) / 2

        PointCloudView {
            id: cloudItem
            objectName: "pointCloud"
            anchors.fill: parent
            source: root.points
            splat: root.splat
            camera: orbitModel.camera
            shape: root.shape
            smooth: orbitModel.stepped
        }
        Image {
            objectName: "viewportOverlay"
            // where the whole photo is in the frame, at the photo's own camera
            readonly property var camera: cloudItem.sourceCamera
            anchors.centerIn: parent
            width: camera.width > 0 ? frame.width * camera.photoWidth / camera.width : frame.width
            height: camera.height > 0 ? frame.height * camera.photoHeight / camera.height : frame.height
            source: root.overlay
            visible: root.overlayShown && root.overlay !== ""
            opacity: root.overlayAlpha
            asynchronous: true
            smooth: true
            fillMode: Image.Stretch // the same picture, the same place
        }
        // Where the node's window is (Render Splat, Select Splat Region): the view is drawn whole, the node draws only this part of it.
        Rectangle {
            objectName: "viewportWindow"
            readonly property bool partial: root.window.whole === false && root.window.linked !== true // a linked window has no place known
            visible: partial
            x: partial ? root.window.x * frame.width : 0
            y: partial ? root.window.y * frame.height : 0
            width: partial ? root.window.w * frame.width : 0
            height: partial ? root.window.h * frame.height : 0
            color: "transparent"
            border.width: 1
            border.color: "white"
            Rectangle {
                anchors.fill: parent
                anchors.margins: -1
                color: "transparent"
                border.width: 1
                border.color: Qt.rgba(0, 0, 0, 0.6)
            }
        }
    }

    ViewOrbit {
        id: orbitModel
        camera: root.camera
        limits: root.limits
        source: cloudItem.sourceCamera
        frameWidth: frame.width
        onCommitted: c => root.committed(c)
    }

    readonly property bool active: root.editable && cloudItem.status === "ready"
    // A painting tool is current: the mask is painted on this view, so nothing may move it (keys, wheel, pinch, the pointer).
    readonly property bool holdsStill: root.paintTools?.painting ?? false

    // A wheel, from the view's own pointer or from the canvas: whether it was this view's.
    function wheelBy(event) {
        const any = root.wheelModifiers === Qt.KeyboardModifierMask
        if (!root.active || !root.enabled || root.holdsStill || (!any && (event.modifiers & root.wheelModifiers) !== root.wheelModifiers))
            return false
        return orbitModel.wheel(event.angleDelta.y, event.pixelDelta.x, event.pixelDelta.y, event.modifiers,
                                event.phase !== Qt.NoScrollPhase)
    }

    MouseArea {
        id: pointer
        objectName: "viewportPointer"
        anchors.fill: parent
        enabled: root.active && !root.holdsStill
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
        cursorShape: orbitModel.dragging ? Qt.ClosedHandCursor : Qt.ArrowCursor
        property point at
        property bool moved: false
        onPressed: mouse => {
            // A number typed and not entered is applied by the field losing the focus, before the drag owns the camera.
            if (yawField.editing || pitchField.editing)
                root.forceActiveFocus()
            if (!orbitModel.press(mouse.button, mouse.modifiers, mouse.x, mouse.y)) {
                mouse.accepted = false
                return
            }
            root.forceActiveFocus()
            root.pressed()
            at = Qt.point(mouse.x, mouse.y)
            moved = false
        }
        onPositionChanged: mouse => {
            if (!orbitModel.dragging)
                return
            if (Math.abs(mouse.x - at.x) + Math.abs(mouse.y - at.y) > 3)
                moved = true
            orbitModel.move(mouse.x, mouse.y, mouse.modifiers)
        }
        onReleased: mouse => {
            const right = mouse.button === Qt.RightButton
            if (!orbitModel.release() && right && !moved)
                root.contextMenu(mouse.x, mouse.y)
        }
        onCanceled: orbitModel.cancel()
        onWheel: wheel => wheel.accepted = root.ownWheel && root.wheelBy(wheel)
    }
    PinchHandler {
        target: null
        enabled: root.active && !root.holdsStill && root.wheelModifiers === Qt.KeyboardModifierMask
        property real last: 1
        onActiveChanged: last = 1
        onActiveScaleChanged: {
            if (activeScale > 0 && last > 0)
                orbitModel.pinch(activeScale / last)
            last = activeScale
        }
    }

    Keys.onShortcutOverride: event => {
        // The Graph's jump keys (J, Shift+J; port.*) are not this view's and not the Graph's while it has the focus: they do nothing here.
        if (App.commands.ownerOfPress(event.key, event.modifiers).startsWith("port.")) {
            event.accepted = true
            return
        }
        event.accepted = root.active && (orbitModel.handles(event.key, event.modifiers) || event.key === Qt.Key_Escape
                                         || (event.key === Qt.Key_O && event.modifiers === Qt.NoModifier && root.overlay !== ""))
    }
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape) {
            if (root.paintTools?.cancelShape()) {
                // a frame being dragged is dropped
            } else if (orbitModel.dragging) {
                orbitModel.cancel()
            } else {
                orbitModel.flush()
                root.leave()
            }
            event.accepted = true
            return
        }
        if (event.key === Qt.Key_O && event.modifiers === Qt.NoModifier && root.overlay !== "") {
            root.overlayShown = !root.overlayShown
            event.accepted = true
            return
        }
        // The keys the view takes are taken and do nothing while a painting tool holds it still (the Graph never gets them).
        event.accepted = root.active && (root.holdsStill ? orbitModel.handles(event.key, event.modifiers) : orbitModel.key(event.key, event.modifiers))
    }
    onActiveFocusChanged: if (!activeFocus) orbitModel.flush()

    // ---- chrome: what it says, and the reset and photo controls while the pointer is over it -------------------

    Text {
        textFormat: Text.PlainText
        objectName: "viewportStatus"
        anchors.centerIn: parent
        width: parent.width - 4 * root.look.unit
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        visible: text !== ""
        color: "white"
        font.pixelSize: root.look.captionSize
        text: cloudItem.status === "loading" ? qsTr("Reading the 3D…")
              : cloudItem.status === "error" ? cloudItem.errorString
              : GraphicsInfo.api === GraphicsInfo.Software ? qsTr("The 3D view needs a GPU.") : ""
    }
    // Not over the middle: the view is still there to move.
    Text {
        textFormat: Text.PlainText
        objectName: "viewportPartial"
        anchors.top: parent.top
        anchors.topMargin: root.look.unit
        x: root.look.unit
        width: parent.width - 2 * root.look.unit
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        visible: cloudItem.partial
        color: "white"
        style: Text.Outline
        styleColor: "black"
        font.pixelSize: root.look.captionSize
        text: qsTr("Too heavy to draw whole: the furthest parts are left out.")
    }

    component Chip: Rectangle {
        id: chip
        property alias text: label.text
        property bool on: false
        signal clicked
        implicitWidth: label.implicitWidth + 2 * root.look.unit
        implicitHeight: label.implicitHeight + root.look.unit
        radius: root.look.smallCorner
        color: on ? Qt.rgba(0.1, 0.35, 0.65, 0.85) : Qt.rgba(0, 0, 0, 0.6)
        Accessible.role: Accessible.Button
        Accessible.name: text
        Text {
            id: label
            anchors.centerIn: parent
            textFormat: Text.PlainText
            color: "white"
            font.pixelSize: root.look.captionSize
        }
        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: chip.clicked()
        }
    }

    HoverHandler { id: hover }
    Row {
        objectName: "viewportChips"
        visible: root.active && (hover.hovered || root.activeFocus) && root.width >= 24 * root.look.unit
        anchors.left: parent.left
        anchors.leftMargin: root.look.unit + (root.paintTools?.stripWidth ?? 0) // beside the paint strip, when there is one
        anchors.bottom: parent.bottom
        anchors.bottomMargin: root.look.unit
        spacing: root.look.unit / 2
        z: 1
        Chip {
            objectName: "viewportReset"
            text: qsTr("Reset")
            onClicked: { orbitModel.reset(); orbitModel.flush() }
        }
        Chip {
            objectName: "viewportPhoto"
            visible: root.overlay !== ""
            text: qsTr("Photo")
            on: root.overlayShown
            onClicked: root.overlayShown = !root.overlayShown
        }
        KitSlider {
            objectName: "viewportPhotoAlpha"
            visible: root.overlayShown && root.overlay !== ""
            look: root.look
            railWidth: 14 * root.look.unit
            from: 0
            to: 1
            value: root.overlayAlpha
            text: qsTr("Photo opacity")
            onMoved: v => root.overlayAlpha = v
        }
    }

    // A camera angle as a number: what it reads now (live, also while a drag or a key moves it) and, typed, where it goes
    // (Photoshop's 3D rotation fields; Blender's number fields: Enter applies, Escape puts it back). Applying is
    // ViewOrbit.setAngle, one undo step, held where a drag is held. Nothing is written unless a digit was typed.
    component AngleField: Rectangle {
        id: field
        required property string name // "yaw" or "pitch"
        required property string title
        readonly property real value: name === "yaw" ? orbitModel.yaw : orbitModel.pitch
        property bool dirty: false
        readonly property bool editing: input.activeFocus
        function shown() { return qsTr("%1°").arg(Math.round(value * 10) / 10) }
        function revert() { dirty = false; input.text = shown() }
        function apply() {
            if (dirty) {
                dirty = false
                const stripped = input.text.replace(/[°\s]/g, "").replace(",", ".")
                const typed = Number(stripped)
                if (stripped !== "" && isFinite(typed))
                    orbitModel.setAngle(name, typed)
            }
            // Nothing typed: show the camera as it is now (an Undo or Reset while the field was not edited).
            input.text = shown()
        }
        Connections {
            target: orbitModel
            function onCameraChanged() {
                if (!input.activeFocus)
                    input.text = field.shown()
            }
        }
        implicitWidth: label.implicitWidth + input.implicitWidth + 3 * root.look.unit
        implicitHeight: Math.max(label.implicitHeight, input.implicitHeight) + root.look.unit
        radius: root.look.smallCorner
        color: input.activeFocus ? Qt.rgba(0.1, 0.35, 0.65, 0.85) : Qt.rgba(0, 0, 0, 0.6)
        Accessible.role: Accessible.EditableText
        Accessible.name: title
        Text {
            id: label
            anchors.left: parent.left
            anchors.leftMargin: root.look.unit
            anchors.verticalCenter: parent.verticalCenter
            textFormat: Text.PlainText
            text: field.title
            color: Qt.rgba(1, 1, 1, 0.7)
            font.pixelSize: root.look.captionSize
        }
        TextInput {
            id: input
            objectName: "viewport" + field.name.charAt(0).toUpperCase() + field.name.slice(1)
            anchors.left: label.right
            anchors.leftMargin: root.look.unit / 2
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(implicitWidth, 6 * root.look.unit)
            text: field.shown()
            color: "white"
            selectionColor: Qt.rgba(1, 1, 1, 0.35)
            font.pixelSize: root.look.captionSize
            selectByMouse: true
            enabled: root.active
            inputMethodHints: Qt.ImhFormattedNumbersOnly
            onTextEdited: field.dirty = true
            onAccepted: { field.apply(); root.forceActiveFocus() }
            onActiveFocusChanged: {
                if (activeFocus) {
                    root.pressed()
                    selectAll()
                } else {
                    field.apply()
                }
            }
            // The arrows are the field's, not the view's camera keys; Up and Down step the number by a degree (Shift: a tenth).
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Up || event.key === Qt.Key_Down) {
                    const step = (event.modifiers & Qt.ShiftModifier ? 0.1 : 1) * (event.key === Qt.Key_Up ? 1 : -1)
                    field.dirty = false
                    orbitModel.setAngle(field.name, Math.round((orbitModel.angle(field.name) + step) * 10) / 10)
                    input.text = field.shown()
                    input.selectAll()
                    event.accepted = true
                } else if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
                    // At the end of the text the input would let the key through to the view's pan keys: move the cursor here.
                    input.cursorPosition = Math.max(0, Math.min(input.text.length, input.cursorPosition + (event.key === Qt.Key_Left ? -1 : 1)))
                    event.accepted = true
                }
            }
            Keys.onEscapePressed: event => { field.revert(); root.forceActiveFocus(); event.accepted = true }
        }
    }

    Row {
        objectName: "viewportAngles"
        visible: root.active && root.width >= 30 * root.look.unit
                 && (hover.hovered || root.activeFocus || orbitModel.dragging || yawField.editing || pitchField.editing)
        anchors.right: parent.right
        anchors.rightMargin: root.look.unit
        anchors.top: parent.top
        anchors.topMargin: root.look.unit
        spacing: root.look.unit / 2
        z: 1
        AngleField { id: yawField; name: "yaw"; title: qsTr("Yaw") }
        AngleField { id: pitchField; name: "pitch"; title: qsTr("Pitch") }
    }

    // The mask painted over the frame (Select Splat Region's face): its tools, over the chips and the angles.
    readonly property ViewportPaint paintTools: paintLoader.item as ViewportPaint
    Loader {
        id: paintLoader
        active: root.paint.available !== undefined
        anchors.fill: parent
        z: 2
        sourceComponent: ViewportPaint {
            look: root.look
            board: frame
            paint: root.paint
            maskSize: root.maskSize
            // A step of the view still waiting to be committed lands before the first stroke, never after it.
            onPressedAt: { orbitModel.flush(); root.forceActiveFocus(); root.pressed() }
            onPaintingChanged: if (painting) orbitModel.flush()
            onPainted: path => root.maskPainted(path)
        }
    }

    // The card's rounded corners (a GPU item cannot be clipped to a radius), and the focus ring.
    ShaderEffect {
        z: 10
        visible: root.cornerRadius > 0 && GraphicsInfo.api !== GraphicsInfo.Software
        anchors.fill: parent
        readonly property size size: Qt.size(width, height)
        readonly property real radius: root.cornerRadius
        readonly property color cornerColor: root.cornerColor
        fragmentShader: "qrc:/canvas/shaders/corners.frag.qsb"
    }
    Rectangle {
        z: 11
        anchors.fill: parent
        visible: root.activeFocus
        color: "transparent"
        radius: root.cornerRadius
        border.width: 2
        border.color: root.look.accent
    }
}
