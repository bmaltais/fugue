import QtQuick
import QtMultimedia
import Fugue
import "../kit/KitKeys.js" as KitKeys

// Video Frame's face: the video arriving at its input, stepped frame by frame to pick the one the node takes. The frame shown is
// the frame picked: a step writes the node's `position` as that frame's exact fraction (FramePick, the kernel's own rule), one undo
// step a step, and a position typed in the node's row moves the face. The player is MediaView's, its bar off; the controls are
// under the picture (CanvasModel lays the slot out kFrameControlsUnits taller): a slider for a rough pick that shows the frame as it
// is dragged and writes when the press ends, then play and pause, the previous and next frame and "Frame N of M (t s)".
// Keys, once it has the focus (a press on it gives it; the face takes it, not the player, whose own arrows seek by seconds): Left and Right one frame (as seen), Shift ten, Space plays and pauses.
// A position that is linked, or set on the group the node is in, is not the face's to write: it shows that frame and steps nothing.
Item {
    id: root
    required property CanvasLook look
    required property CanvasModel canvasModel
    required property string nodeId
    property var card: null
    property var video: ({})      // {url, label, width, height, duration, frames, fps}
    property var port: ({})       // the node's `position` input as its row has it
    property bool inView: true
    property real corner: look.thumbCorner
    signal pressed

    readonly property real fps: video.fps ?? 0
    readonly property int count: FramePick.count(video.frames ?? 0, video.duration ?? 0, fps)
    // What `position` holds: its literal, else the manifest's default (the last frame).
    readonly property real position: typeof port.literal === "number" ? port.literal : (canvasModel.widgets.spec(nodeId, "position").default ?? 1)
    readonly property bool editable: port.wired !== true && port.setOnGroup !== true
    readonly property int picked: FramePick.at(position, count)
    // The frame the picture shows: the picked one, the one under a drag, or the one playing.
    property int shown: picked
    property bool dragging: false
    // The face paused the player (play's button or Space, a step, while it played): the frame it stops on is picked. A stop the
    // face did not ask for (the node panned out of view, another video, the end) picks nothing.
    property bool pausing: false
    readonly property bool playing: player.playing

    // A frame's middle, so the player's millisecond rounds onto it and not onto the frame before.
    // Set on the engine itself: MediaView.seek() holds a position inside a length not known before the file is read.
    function seekTo(frame) { if (fps > 0) player.engine.position = Math.round(FramePick.time(frame + 0.5, fps) * 1000) }
    function frameOf(ms) { return FramePick.frameAt(ms / 1000, fps, count) }
    function show(frame) {
        shown = Math.max(0, Math.min(count - 1, Math.round(frame)))
        seekTo(shown)
    }
    // The frame shown becomes the picked one: one undo step, the exact fraction, nothing written when it already is. A position
    // the face cannot write (linked, set on the group, or refused) leaves the picture on the frame that is picked.
    function pick(frame) {
        show(frame)
        if (count === 0 || shown === picked)
            return
        if (!editable || canvasModel.widgets.setValue(nodeId, "position", FramePick.position(shown, count)) !== "")
            show(picked)
    }
    function pause() {
        pausing = true
        player.pause()
    }
    function toggle() {
        if (playing)
            pause()
        else
            player.play()
    }
    // A step while it plays stops it where it is (that frame is picked); the next one steps. `by` is in frames, later ones positive.
    function step(by) {
        if (playing)
            pause()
        else if (editable)
            pick(shown + by)
    }
    // The arrows go as seen: right to left the slider runs from the right, so Left steps on.
    function stepSeen(event, by) { step((LayoutMirroring.enabled ? -by : by) * (event.modifiers & Qt.ShiftModifier ? 10 : 1)) }

    onPickedChanged: if (!playing && !dragging) show(picked)
    onPlayingChanged: {
        if (playing || dragging)
            return
        if (pausing) {
            pick(frameOf(player.position))
        } else {
            // Not from inside the player's own state change (a seek there is a binding loop on `playing`); a player with its file
            // let go seeks when it has it again (onDurationChanged).
            shown = picked
            if (player.hasSource)
                Qt.callLater(seekTo, shown)
        }
        pausing = false
    }
    activeFocusOnTab: count > 0
    // A held Space repeats: it toggles once.
    Keys.onSpacePressed: event => { if (event.isAutoRepeat) event.accepted = true; else KitKeys.press(event, () => root.toggle()) }
    Keys.onLeftPressed: event => stepSeen(event, -1)
    Keys.onRightPressed: event => stepSeen(event, 1)

    MediaView {
        id: player
        objectName: "frameVideo"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: controls.top
        anchors.bottomMargin: root.look.unit
        look: root.look
        card: root.card
        corner: root.corner
        bar: false
        kind: "video"
        label: root.video.label ?? ""
        source: root.inView ? (root.video.url ?? "") : ""
        onPressed: { root.forceActiveFocus(); root.pressed() }
        // Loaded, the player stands at its start: it goes to the frame picked once it knows the length.
        Connections {
            target: player.engine
            function onDurationChanged() { if (!root.playing) root.seekTo(root.shown) }
            // A seek before the player pauses at its start (MediaView does on load) is lost: it goes again then.
            function onPlaybackStateChanged() { if (player.engine.playbackState === MediaPlayer.PausedState && !root.dragging) root.seekTo(root.shown) }
            function onPositionChanged() { if (root.playing && !root.dragging) root.shown = root.frameOf(player.engine.position) }
        }
    }

    Column {
        id: controls
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        ValueSlider {
            id: slider
            objectName: "frameSlider"
            width: parent.width
            look: root.look
            label: qsTr("Frame")
            shown: root.count > 0 ? String(root.shown + 1) : ""
            tip: qsTr("Drag for a rough pick; Left and Right step one frame, Shift ten")
            from: 0
            to: Math.max(1, root.count - 1)
            value: root.shown
            step: 1
            wheelSteps: false // a plain wheel moves the canvas (#437)
            enabled: root.count > 0 && root.editable
            // A drag shows each frame it passes and picks the last when the pointer lets go (or the press is taken away); its keys
            // (one frame, Shift ten) pick at once.
            onMoved: v => {
                if (!slider.pressed) {
                    root.step(Math.round(v) - root.shown)
                    return
                }
                root.dragging = true
                if (root.playing)
                    player.pause()
                root.show(v)
            }
            onPressedChanged: {
                if (slider.pressed || !root.dragging)
                    return
                root.dragging = false
                root.pick(root.shown)
            }
        }
        Row {
            objectName: "frameBar"
            width: parent.width
            height: 7 * root.look.unit
            spacing: root.look.unit / 2
            ViewButton {
                objectName: "framePlay"
                anchors.verticalCenter: parent.verticalCenter
                look: root.look
                compact: true
                flat: true
                enabled: root.count > 0 && !player.failed
                glyph: root.playing ? "pause" : "play"
                tip: root.playing ? qsTr("Pause: the frame it stops on is picked") : qsTr("Play")
                onTapped: root.toggle()
            }
            ViewButton {
                objectName: "framePrevious"
                anchors.verticalCenter: parent.verticalCenter
                look: root.look
                compact: true
                flat: true
                enabled: root.count > 0 && root.editable && root.shown > 0
                glyph: "chevron-left"
                tip: qsTr("Previous frame (Left; Shift: ten)")
                onTapped: root.step(-1)
            }
            ViewButton {
                objectName: "frameNext"
                anchors.verticalCenter: parent.verticalCenter
                look: root.look
                compact: true
                flat: true
                enabled: root.count > 0 && root.editable && root.shown < root.count - 1
                glyph: "chevron-right"
                tip: qsTr("Next frame (Right; Shift: ten)")
                onTapped: root.step(1)
            }
            Text {
                objectName: "frameReadout"
                anchors.verticalCenter: parent.verticalCenter
                textFormat: Text.PlainText
                text: root.count === 0 ? qsTr("No frames to pick")
                      : root.port.wired === true || root.port.setOnGroupLinked === true ? qsTr("Position comes from a link")
                      : !root.editable ? qsTr("Frame %1 of %2: Position is set on the group").arg(root.shown + 1).arg(root.count)
                      : qsTr("Frame %1 of %2 (%3 s)").arg(root.shown + 1).arg(root.count).arg(FramePick.time(root.shown, root.fps).toFixed(2))
                color: root.look.label
                font.pixelSize: root.look.captionSize
                font.features: { "tnum": 1 }
            }
        }
    }
}
