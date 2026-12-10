pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import Fugue
import "../kit"
import "widgets"

// 360 View's face (spec 14.2, #1135): the whole panorama as a map with each view's frame drawn on it as a numbered outline, and below
// it the selected view, live. On the map a click on an empty spot adds a view centred there, a click on an outline picks that view, a
// drag moves it, the wheel over it changes its focal length and the x on the picked outline (or Delete) removes it. Below, the picture
// is uploaded to the GPU once and a shader (shaders/panorama/panorama.frag, the kernel's own projection) looks through the selected
// view's camera, so a drag or the wheel never costs a CPU re-projection. Drag looks around (the picture follows the pointer), the wheel
// changes the focal length (Shift+wheel rolls), the arrows, + and - do the same from the keyboard (PageUp and PageDown pick the
// previous and next view, Insert adds one beside this one). The frame has the view's aspect ratio; the focal length (typed or from the
// wheel) and the field of view along the frame's long side are shown, and the shape is a menu. The outlines are the kernel's own
// projection too (PanoramaGeometry.footprint), and a click is found by projecting its direction into each view (viewAt), so both are
// exact across the 0/360 edge and at the poles. It knows nothing of nodes or the canvas: give it the views; it announces what a person
// does, one signal per gesture.
//
// Input:  source (the panorama's file), fallback (a smaller copy of it for a file Qt cannot read), pixels (the file's size), views
//         ([{yaw, pitch, roll, focal, aspect}]), selected, editable, problem (what is wrong with the views, said instead of the picture),
//         sizeMatch and size (how the node sizes its views: the long side the face says), wheelModifiers (held to let the wheel in; Qt.KeyboardModifierMask: any), ownWheel (off on a canvas card, which gives it the wheel).
// Output: looked({yaw, pitch, roll, focal}: the numbers the gesture changed, index: the view they belong to) at the end of a drag, a typed
//         focal length, a key, and half a second after the last wheel step of a run; shaped(aspect), added(yaw, pitch), picked(index),
//         removed(index), pressed, leave (Escape: the Graph's keys again).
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
    // How big the views come out: `size` pixels on the long side, or in match mode the panorama's own detail (0: not known yet).
    property bool sizeMatch: false
    property int size: 0
    // The card showing it (CanvasNode), none off the canvas: where another card lies over this one the pointer is not its own.
    property var card: null
    containmentMask: CardTopMask { item: root; card: root.card }
    property real cornerRadius: 0

    signal looked(var camera, int index)
    signal shaped(string aspect)
    signal added(double yaw, double pitch)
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

    // The view shown below the map: the selected one, or the one a gesture on the map is working on until it ends (it is selected then).
    property var live: null
    property int liveIndex: 0 // the view `live` belongs to
    property var liveBase: null // that view's camera when `live` began: what a gesture changed is what differs from it
    readonly property int shown: Math.max(0, Math.min(live !== null ? liveIndex : selected, views.length - 1))
    readonly property var chosen: views[shown] ?? ({yaw: 0, pitch: 0, roll: 0, focal: 24, aspect: "3:2"})
    // The camera as it is now: a gesture's, until it ends, else the shown view's.
    readonly property var camera: live ?? chosen
    readonly property size shape: PanoramaGeometry.ratio(chosen.aspect)
    readonly property real frameAspect: shape.height > 0 ? shape.width / shape.height : 1.5
    readonly property real fieldOfView: PanoramaGeometry.fieldOfView(camera.focal)
    // The shown view's long side in pixels (the panorama's width is the picture's own, `pixels`), 0 when it is not known.
    readonly property int outputSide: sizeMatch ? (pixels.width > 0 ? PanoramaGeometry.matchedSide(camera.focal, Math.round(pixels.width)) : 0) : size
    readonly property var axes: PanoramaGeometry.axes(camera.yaw, camera.pitch, camera.roll)
    readonly property real band: 9 * look.unit
    readonly property real margin: look.unit
    readonly property real mapWidth: Math.max(0, width - 2 * margin)
    readonly property real mapHeight: mapWidth / 2 // the panorama is 2:1
    readonly property real mapBottom: margin + mapHeight
    readonly property color mark: look.tabColors.length > 2 ? look.tabColors[2] : look.accent // the picked view, as a chosen chip was

    Accessible.role: Accessible.Graphic
    Accessible.name: qsTr("360 view")
    Accessible.description: qsTr("Drag to look around, the wheel to zoom, Shift and the wheel to roll. The arrows look, plus and minus zoom. Page up and down pick a view, Insert adds one, Delete removes it.")
    activeFocusOnTab: true

    // The views changed under a gesture that is not announced yet (an undo, an agent's write, an edit elsewhere: the face's own writes
    // flush first): the pending run is announced now, what it changed on top of what was written. Another view shown ends it: the run
    // belongs to the view no longer shown. Later, not inside the change: the write answers with a change of the views again.
    onViewsChanged: if (live !== null) Qt.callLater(flush)
    onSelectedChanged: stopGesture()
    // At the limit a click on an empty spot (or Insert) adds nothing: say why, for a moment.
    function limitHint() {
        hint.visible = true
        hintTimer.restart()
    }
    function stopGesture() {
        wheelTimer.stop()
        live = null
    }
    // Shows `changes` of view `index`'s camera (the shown view's when left out) now; `flush` announces them. Another view's run is announced first.
    function aim(changes, index = shown) {
        if (live !== null && index !== liveIndex)
            flush()
        const start = live ?? views[index] ?? chosen
        if (live === null) {
            liveIndex = index
            liveBase = {yaw: start.yaw, pitch: start.pitch, roll: start.roll, focal: start.focal}
        }
        const next = Object.assign({yaw: start.yaw, pitch: start.pitch, roll: start.roll, focal: start.focal}, changes)
        next.pitch = Math.max(-90, Math.min(90, next.pitch))
        next.focal = Math.max(PanoramaGeometry.minFocal, Math.min(PanoramaGeometry.maxFocal, next.focal))
        live = next
    }
    function flush() {
        wheelTimer.stop()
        if (live === null)
            return
        const done = live
        const index = liveIndex
        live = null
        const changed = {}
        for (const key of ["yaw", "pitch", "roll", "focal"]) {
            if (done[key] !== liveBase[key])
                changed[key] = done[key]
        }
        if (Object.keys(changed).length > 0)
            root.looked(changed, index)
    }
    // A step (a key or the wheel) shows at once and is announced after a pause, so a run of them is one undo step.
    function step(changes, index = shown) {
        aim(changes, index)
        wheelTimer.restart()
    }
    Timer {
        id: wheelTimer
        interval: 500
        onTriggered: root.flush()
    }

    // The view under a point of the map (the item's own coordinates), -1 for none or off the map.
    function viewAtMap(x, y) {
        if (x < 0 || y < 0 || x > map.width || y > map.height || map.width <= 0)
            return -1
        return PanoramaGeometry.viewAt(views, selected, x / map.width, y / map.height)
    }
    // The wheel, from the view's own pointer or from the canvas (`at`: the pointer in the window's coordinates): whether it was this
    // view's. Over a view's outline on the map it is that view's; anywhere else the shown view's.
    function wheelBy(event, at) {
        const local = at !== undefined ? map.mapFromItem(null, at.x, at.y) : null
        const over = local !== null ? viewAtMap(local.x, local.y) : -1
        const index = over >= 0 ? over : shown
        const any = root.wheelModifiers === Qt.KeyboardModifierMask
        if (!root.active || !root.enabled || event.angleDelta.y === 0 || (event.modifiers & Qt.ControlModifier)
                || (!any && (event.modifiers & root.wheelModifiers) !== root.wheelModifiers))
            return false
        const notches = event.angleDelta.y / 120
        const base = live !== null && index === liveIndex ? live : views[index] ?? chosen
        if (event.modifiers & Qt.ShiftModifier)
            step({roll: base.roll + notches}, index)
        else
            step({focal: base.focal * Math.pow(1.1, notches)}, index)
        return true
    }

    Rectangle {
        anchors.fill: parent
        radius: root.cornerRadius
        color: root.look.canvas
    }

    // The map: the whole panorama, 2:1, the node's width, and each view's frame on it as a numbered outline. The picture is the texture
    // the shader below samples too, so it is on the GPU once. A file is read through the "panorama" provider (panorama_provider.h), which
    // decodes it once at the texture's size and hands the same pixels to a face that is rebuilt and to a second node on the same
    // picture, so the Image does not cache its own copy. Shown at the map's size it is filtered by its mip maps.
    Item {
        id: map
        objectName: "panoramaMap"
        Accessible.role: Accessible.Graphic
        Accessible.name: qsTr("Panorama map")
        Accessible.description: qsTr("The panorama with each view's frame numbered on it. Click an empty spot to add a view there, click a frame to pick it, drag it to move it, scroll over it to zoom it.")
        x: root.margin
        y: root.margin
        width: root.mapWidth
        height: root.mapHeight
        clip: true

        Rectangle {
            anchors.fill: parent
            color: root.look.kitChip
        }
        Image {
            id: panorama
            readonly property bool unreadable: status === Image.Error && root.source != root.fallback
            readonly property string file: String(root.source)
            anchors.fill: parent
            fillMode: Image.Stretch // 2:1 whatever it is: a place on it is (u, v)
            source: unreadable ? root.fallback : file.startsWith("file:///") ? "image://panorama/" + root.textureCap + "/" + file.substring(8) : root.source
            asynchronous: true
            cache: false
            mipmap: true
            smooth: true
            opacity: root.active ? 1 : 0.6
        }

        // A view as the map draws it: the camera being worked on is the gesture's.
        function viewShown(index) {
            const view = root.views[index] ?? root.chosen
            return root.live !== null && index === root.liveIndex ? Object.assign({}, view, root.live) : view
        }
        Repeater {
            model: root.views.length
            delegate: Item {
                id: outline
                required property int index
                readonly property bool picked: index === root.shown
                readonly property var view: map.viewShown(index)
                readonly property var lines: PanoramaGeometry.footprint(view).map(line => line.map(p => Qt.point(p.x * map.width, p.y * map.height)))
                readonly property point centre: PanoramaGeometry.spot(view, 0, 0)
                objectName: "panoramaOutline" + index
                anchors.fill: parent
                z: picked ? 2 : 1

                Shape {
                    anchors.fill: parent
                    preferredRendererType: Shape.GeometryRenderer
                    ShapePath { // a dark edge under the light one, so the outline reads on sky and on ground alike
                        strokeColor: Qt.rgba(0, 0, 0, 0.55)
                        strokeWidth: outline.picked ? 4 : 3
                        fillColor: "transparent"
                        joinStyle: ShapePath.RoundJoin
                        PathMultiline { paths: outline.lines }
                    }
                    ShapePath {
                        strokeColor: outline.picked ? root.mark : Qt.rgba(1, 1, 1, 0.92)
                        strokeWidth: outline.picked ? 2 : 1
                        fillColor: outline.picked ? Qt.alpha(root.mark, 0.22) : "transparent"
                        joinStyle: ShapePath.RoundJoin
                        PathMultiline { paths: outline.lines }
                    }
                }
                Rectangle { // its number
                    id: badge
                    objectName: "panoramaNumber" + outline.index
                    readonly property real across: 5 * root.look.unit
                    width: Math.max(across, number.implicitWidth + root.look.unit)
                    height: across
                    radius: height / 2
                    x: Math.max(0, Math.min(map.width - width, outline.centre.x * map.width - width / 2))
                    y: Math.max(0, Math.min(map.height - height, outline.centre.y * map.height - height / 2))
                    color: outline.picked ? root.mark : Qt.rgba(0, 0, 0, 0.62)
                    Text {
                        id: number
                        anchors.centerIn: parent
                        textFormat: Text.PlainText
                        text: String(outline.index + 1)
                        font.pixelSize: root.look.captionSize
                        font.bold: true
                        color: outline.picked ? root.look.canvas : "white"
                    }
                }
            }
        }

        KitChip { // the picked outline's x: removes the view (a view always stays)
            objectName: "panoramaRemove"
            z: 3
            visible: root.active && root.views.length > 1
            look: root.look
            round: true
            glyph: "x"
            tip: qsTr("Remove view")
            danger: true
            height: 7 * root.look.unit
            readonly property point corner: root.views.length > 0 ? PanoramaGeometry.spot(map.viewShown(root.shown), 1, 1) : Qt.point(0, 0)
            // Its lower left on the frame's top right corner: outside the frame, so it hides none of it (inside the map at an edge).
            x: Math.max(0, Math.min(map.width - width, corner.x * map.width - width / 4))
            y: Math.max(0, Math.min(map.height - height, corner.y * map.height - height * 3 / 4))
            onTapped: { root.flush(); root.removed(root.selected) }
        }

        MouseArea {
            id: mapPointer
            objectName: "panoramaMapPointer"
            anchors.fill: parent
            enabled: root.active
            hoverEnabled: true
            property int grabbed: -1 // the view the press is on, -1 on an empty spot
            property bool moved: false
            property point pressAt
            property var from
            property int over: -1
            cursorShape: pressed && moved ? Qt.ClosedHandCursor : over >= 0 ? Qt.OpenHandCursor : Qt.CrossCursor
            function fraction(mouse) { return Qt.point(Math.max(0, Math.min(1, mouse.x / width)), Math.max(0, Math.min(1, mouse.y / height))) }
            onPressed: mouse => {
                root.forceActiveFocus()
                root.pressed()
                root.flush()
                grabbed = root.viewAtMap(mouse.x, mouse.y)
                moved = false
                pressAt = fraction(mouse)
                from = grabbed >= 0 ? root.views[grabbed] : null
            }
            onPositionChanged: mouse => {
                if (!pressed) {
                    over = root.viewAtMap(mouse.x, mouse.y)
                    return
                }
                if (grabbed < 0)
                    return
                const now = fraction(mouse)
                if (Math.abs(mouse.x - pressAt.x * width) + Math.abs(mouse.y - pressAt.y * height) > 3)
                    moved = true
                if (!moved)
                    return
                // The view's centre follows the pointer: the yaw and pitch it moved by.
                const start = PanoramaGeometry.centreAt(pressAt.x, pressAt.y), end = PanoramaGeometry.centreAt(now.x, now.y)
                root.aim({yaw: from.yaw + end.x - start.x, pitch: from.pitch + end.y - start.y}, grabbed)
            }
            onReleased: mouse => {
                if (grabbed >= 0 && moved) {
                    root.flush()
                } else if (grabbed >= 0) {
                    if (grabbed !== root.selected)
                        root.picked(grabbed)
                } else if (root.views.length < PanoramaGeometry.maxViews) {
                    const at = PanoramaGeometry.centreAt(pressAt.x, pressAt.y)
                    root.added(at.x, at.y)
                } else if (root.active) {
                    root.limitHint()
                }
                grabbed = -1
                moved = false
            }
            onCanceled: { root.stopGesture(); grabbed = -1; moved = false }
            onExited: over = -1
            onWheel: wheel => wheel.accepted = root.ownWheel && root.wheelBy(wheel, mapPointer.mapToItem(null, wheel.x, wheel.y))
        }

        // The hint at the limit of views, over the map's bottom edge; it takes no pointer.
        Rectangle {
            id: hint
            objectName: "panoramaHint"
            property alias text: hintText.text
            visible: false
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: root.look.unit
            width: hintText.implicitWidth + 2 * root.look.unit
            height: hintText.implicitHeight + root.look.unit
            radius: root.look.smallCorner
            color: root.look.canvas
            opacity: 0.9
            Text {
                id: hintText
                anchors.centerIn: parent
                textFormat: Text.PlainText
                text: qsTr("At most %1 views").arg(PanoramaGeometry.maxViews)
                color: root.look.text
                font.pixelSize: root.look.captionSize
            }
            Timer {
                id: hintTimer
                interval: 2500
                onTriggered: hint.visible = false
            }
        }
    }

    // The frame, at the view's aspect ratio, as large as fits under the lens band.
    Item {
        id: frame
        objectName: "panoramaFrame"
        readonly property real room: root.height - root.mapBottom - root.band - root.margin
        width: Math.max(0, Math.min(root.width - 2 * root.look.unit, room * root.frameAspect))
        height: root.frameAspect > 0 ? width / root.frameAspect : 0
        x: (root.width - width) / 2
        y: root.mapBottom + root.band + (room - height) / 2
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
        y: root.mapBottom
        width: root.width
        height: root.height - root.mapBottom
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
        onWheel: wheel => wheel.accepted = root.ownWheel && root.wheelBy(wheel, pointer.mapToItem(null, wheel.x, wheel.y))
    }

    Keys.onShortcutOverride: event => {
        const chord = event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier) // those are the window's
        event.accepted = root.active && (event.key === Qt.Key_Escape || (chord === 0
                         && [Qt.Key_Left, Qt.Key_Right, Qt.Key_Up, Qt.Key_Down, Qt.Key_Plus, Qt.Key_Minus, Qt.Key_Equal, Qt.Key_PageUp, Qt.Key_PageDown,
                             Qt.Key_Insert, Qt.Key_Delete].indexOf(event.key) >= 0))
    }
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape) {
            root.flush()
            root.leave()
            event.accepted = true
            return
        }
        if (root.active && (event.key === Qt.Key_PageUp || event.key === Qt.Key_PageDown)) {
            root.flush()
            const next = root.selected + (event.key === Qt.Key_PageDown ? 1 : -1)
            if (next >= 0 && next < root.views.length)
                root.picked(next)
            event.accepted = true
            return
        }
        if (root.active && event.key === Qt.Key_Delete) {
            root.flush()
            if (root.views.length > 1)
                root.removed(root.selected)
            event.accepted = true
            return
        }
        if (root.active && event.key === Qt.Key_Insert) {
            // A new view beside this one: a frame's width further round, so the views lay side by side along the horizon.
            root.flush()
            const half = Math.atan(Math.tan(root.fieldOfView * Math.PI / 360) * Math.min(1, root.frameAspect))
            if (root.views.length < PanoramaGeometry.maxViews)
                root.added(root.camera.yaw + 2 * half * 180 / Math.PI * 0.9, root.camera.pitch)
            else
                root.limitHint()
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

    // ---- the band under the map: the focal length and what it sees, and the shape --------------------------------------------

    Row {
        id: lens
        objectName: "panoramaLens"
        x: root.look.unit
        y: root.mapBottom + (root.band - height) / 2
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
            objectName: "panoramaSize"
            anchors.verticalCenter: parent.verticalCenter
            visible: root.outputSide > 0
            textFormat: Text.PlainText
            color: root.look.label
            font.pixelSize: root.look.captionSize
            // The long side the node cuts this view at (Size, or the panorama's own detail in match mode).
            text: qsTr("%1 px").arg(root.outputSide)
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
        y: root.mapBottom + (root.band - height) / 2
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
}
