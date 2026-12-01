pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// The live frame of a running node whose picture the mode hides (#297), or the answer a text node is writing (#837): drawn in the canvas's
// world just under the card, as wide as it, above every card, never in it. The card's rect and
// the wires do not move for it ("a live frame never changes layout"). It is not interactive
// (clicks pass through), and fades out over 200 ms when the node stops running or its result
// comes. The last frame is kept while it fades.
Item {
    id: live
    objectName: "liveFrame"
    required property var source // the node's row (FugueCanvas.qml's Instantiator): liveFrame, liveAspect, liveText, liveStage, runState, posX, posY, nodeWidth, nodeHeight
    required property CanvasLook look
    signal gone

    readonly property string liveFrame: source.liveFrame
    readonly property string liveText: source.liveText
    readonly property string liveStage: source.liveStage
    property string frame
    property string words
    property string stage // what is said while there are no words: "thinking", "writing"
    property real aspect: 1
    onLiveFrameChanged: {
        if (liveFrame !== "") {
            frame = liveFrame
            aspect = source.liveAspect
        }
    }
    // A model that thinks has nothing to show yet but that.
    onLiveTextChanged: takeWords()
    onLiveStageChanged: takeWords()
    function takeWords() {
        if (liveText === "" && liveStage === "") {
            // The node has ended: its last words are kept while they fade. It runs: they were taken back, and go at once.
            if (source.runState === "running")
                words = stage = ""
            return
        }
        words = liveStage !== "" ? "" : liveText
        stage = liveStage
        frame = ""
        aspect = 0.5
    }
    Component.onCompleted: {
        if (liveFrame !== "") {
            frame = liveFrame
            aspect = source.liveAspect
        }
        takeWords()
    }
    // Made when a frame comes, gone once it has faded: a node without a frame has no item at all.
    onActiveChanged: if (!active && opacity === 0) gone()
    onOpacityChanged: if (!active && opacity === 0) gone()

    readonly property bool active: liveFrame !== "" || liveText !== "" || liveStage !== ""
    readonly property real gap: Math.round(look.unit)
    // The card's rule for a picture: 0.5 to 1 of its width.
    x: source.posX
    y: source.posY + source.nodeHeight + gap
    width: source.nodeWidth
    height: Math.round(width * Math.min(Math.max(aspect, 0.5), 1))
    z: 1000000
    opacity: active ? 1 : 0
    visible: active || opacity > 0
    enabled: false // pointer events pass through
    Behavior on opacity { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }

    Rectangle {
        anchors.fill: parent
        radius: live.look.corner
        color: live.look.body
        border.width: 1
        border.color: live.look.hairline
    }
    LiveWords {
        objectName: "liveFrameWords"
        x: 2 * Math.round(live.look.unit)
        y: x
        width: parent.width - 2 * x
        height: parent.height - 2 * x
        visible: live.frame === "" && live.words !== ""
        text: live.words
        look: live.look
    }
    Text {
        anchors.centerIn: parent
        visible: live.frame === "" && live.words === ""
        text: live.stage === "thinking" ? qsTr("Thinking…") : live.stage === "writing" ? qsTr("Writing…") : ""
        textFormat: Text.PlainText
        color: live.look.label
        font.pixelSize: live.look.labelSize
    }
    Thumbnail {
        visible: live.frame !== ""
        x: Math.round(live.look.unit)
        y: x
        width: parent.width - 2 * x
        height: parent.height - 2 * x
        source: live.frame
        look: live.look
        full: false
    }
}
