import QtQuick
import Fugue
import "../canvas"

// The large view of one result of an app (#385): the full file in the viewer every large picture uses (CompareView in its
// single mode, #73), with Fit, 100% and Escape from LargeViewDialog. `openFor(result)` takes an AppView result; `openList(items, index,
// label)` opens a list result (#785) on one item, and Left and Right (Page Up and Page Down) step through the others.
LargeViewDialog {
    id: root
    objectName: "appResultDialog"
    name: "appResult"
    look: App.theme.look
    zoomable: view

    property var items: []
    property int index: 0
    property string title

    function openFor(result) {
        items = []
        showResult(result, result.label)
        open()
    }
    function openList(list, at, label) {
        items = list
        title = label
        index = at
        showItem()
        open()
    }
    function showResult(result, label) {
        view.sourceA = result.full
        view.sizeA = Qt.size(result.width, result.height)
        view.labelA = label
        view.fit()
    }
    function showItem() {
        showResult(items[index], qsTr("%1 · %2 / %3").arg(title).arg(index + 1).arg(items.length))
    }
    // One item back or forward; false at the ends and for a single result.
    function step(delta) {
        const next = index + delta
        if (items.length < 2 || next < 0 || next >= items.length)
            return false
        index = next
        showItem()
        return true
    }
    onKeyPressed: event => {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))
            return
        const back = event.key === Qt.Key_Left || event.key === Qt.Key_PageUp
        const forward = event.key === Qt.Key_Right || event.key === Qt.Key_PageDown
        if ((back || forward) && root.step(forward ? 1 : -1))
            event.accepted = true
    }

    CompareView {
        id: view
        objectName: "appResultViewer"
        anchors.fill: parent
        look: root.look
        mode: "single"
        showZoom: true
    }
}
