import QtQuick

// The dimmed outside of a crop frame (#73): the four strips of a picture around `rect`, drawn in the
// same window units as the picture (`originX`, `originY` its top left, `zoom` pixels to units,
// `imageSize` its pixels). CropFrame draws them under its handles at full zoom; a Crop node's face
// draws them alone over a thumbnail at the lower zoom tiers, so both dim the same area. No input.
Item {
    id: dim
    property size imageSize: Qt.size(0, 0)
    property real originX: 0
    property real originY: 0
    property real zoom: 1
    property var rect: null
    property real alpha: 0.55
    property real corner: 0 // the picture's own corner radius, so the dim never sticks out past a rounded one

    readonly property bool hasFrame: rect !== null && rect.width > 0 && rect.height > 0
    readonly property real fx: originX + (hasFrame ? rect.x : 0) * zoom
    readonly property real fy: originY + (hasFrame ? rect.y : 0) * zoom
    readonly property real fw: (hasFrame ? rect.width : 0) * zoom
    readonly property real fh: (hasFrame ? rect.height : 0) * zoom
    readonly property real iw: imageSize.width * zoom
    readonly property real ih: imageSize.height * zoom
    readonly property color color: Qt.rgba(0, 0, 0, alpha)

    // A strip reaching a corner of the picture is rounded there: the left and right ones only when no top or bottom strip does.
    readonly property bool atTop: fy <= originY
    readonly property bool atBottom: fy + fh >= originY + ih

    Rectangle { topLeftRadius: dim.corner; topRightRadius: dim.corner; objectName: "cropDimTop"; visible: dim.hasFrame; x: dim.originX; y: dim.originY; width: dim.iw; height: Math.max(0, dim.fy - dim.originY); color: dim.color }
    Rectangle { bottomLeftRadius: dim.corner; bottomRightRadius: dim.corner; objectName: "cropDimBottom"; visible: dim.hasFrame; x: dim.originX; y: dim.fy + dim.fh; width: dim.iw; height: Math.max(0, dim.originY + dim.ih - dim.fy - dim.fh); color: dim.color }
    Rectangle { topLeftRadius: dim.atTop ? dim.corner : 0; bottomLeftRadius: dim.atBottom ? dim.corner : 0; objectName: "cropDimLeft"; visible: dim.hasFrame; x: dim.originX; y: dim.fy; width: Math.max(0, dim.fx - dim.originX); height: dim.fh; color: dim.color }
    Rectangle { topRightRadius: dim.atTop ? dim.corner : 0; bottomRightRadius: dim.atBottom ? dim.corner : 0; objectName: "cropDimRight"; visible: dim.hasFrame; x: dim.fx + dim.fw; y: dim.fy; width: Math.max(0, dim.originX + dim.iw - dim.fx - dim.fw); height: dim.fh; color: dim.color }
}
