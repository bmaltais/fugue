import QtQuick
import Fugue

// A chunk of a Canvas view's or mask window's bar: its controls 1u apart, 3u more before it than inside it (4u from the
// chunk before, with the bar's own 1u: twice the gap inside, docs/ui-ergonomics.md Gaps); the first chunk shown has no lead.
Row {
    id: chunk
    required property CanvasLook look
    property bool lead: true
    readonly property bool mirrored: Application.layoutDirection === Qt.RightToLeft
    spacing: look.unit
    leftPadding: lead && !mirrored ? 3 * look.unit : 0
    rightPadding: lead && mirrored ? 3 * look.unit : 0
}
