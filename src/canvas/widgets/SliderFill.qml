import QtQuick

// A slider's share of its range (canvas-look 4.4): a fill from the left of the well, made
// only for slider widgets.
Rectangle {
    objectName: "widgetSliderFill"
    required property InputWidget host
    visible: host.editable
    anchors.left: parent.left // the start edge: the right right to left
    height: host.height
    width: visible ? host.width * host.edits.fraction(host.nodeId, host.name, host.number) : 0
    radius: host.radius
    color: host.compact ? Qt.alpha(host.toneColor, host.look.params.sliderFill * 0.4) : Qt.alpha(host.look.accent, 0.22)
}
