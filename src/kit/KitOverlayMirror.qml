import QtQuick
import QtQuick.Controls
import QtQuick.Window

// Right to left, every popup of a window mirrors as the window does: made once per window (`KitOverlayMirror { window: win }`).
// A popup's item is a child of the window's overlay, not of the item that declared the popup, so it never inherits the mirroring of the
// window's root; the overlay is where every popup, menu, tooltip and dialog of the window meets, so it takes the application's direction
// there and its children inherit it. A dialog or sheet needs no LayoutMirroring of its own, and one that wants part of itself unmirrored
// (a picture, a canvas) says so on that part. Left to right nothing is set.
QtObject {
    id: mirror
    required property Window window
    readonly property Item overlay: window.contentItem.Overlay.overlay

    property Binding enabled: Binding {
        target: mirror.overlay
        property: "LayoutMirroring.enabled"
        value: Application.layoutDirection === Qt.RightToLeft
    }
    property Binding inherit: Binding {
        target: mirror.overlay
        property: "LayoutMirroring.childrenInherit"
        value: true
    }
}
