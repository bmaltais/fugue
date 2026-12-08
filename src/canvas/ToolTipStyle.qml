import QtQuick
import QtQuick.Controls
import Fugue

// The one look of every tooltip in the window (docs/ui-ergonomics.md, Tooltips). The attached
// `ToolTip.text` and `ToolTip.visible` of every control share one popup of the Material style,
// which makes a tooltip as wide as its text is long (a node's whole description was one
// 1500 px line). This item, made once by Main.qml, bounds that popup: wrapped at `maxUnits`
// theme units (80u, 320 px at the default text size: about 45 characters), never wider than the window less its margins, shown below the
// control it names with its left edge on the control's, and only after `look.tooltipDelay` of resting there (every site sets `ToolTip.delay` to it: the
// attached `ToolTip.delay` is the control's own, the shared popup does not know it).
Item {
    id: tipStyle
    required property CanvasLook look // App.theme.look
    // The engine has one tooltip for all of Fugue's windows, and the last ToolTipStyle made binds it. So the look is that of the window that holds
    // the control under the pointer: a window with a look of its own (its `look` property: the PhotoCraft panel's is PhotoCraft's) styles its
    // tooltips, any other gets `look`. Every ToolTipStyle then binds the same values, whichever was made last.
    readonly property CanvasLook shownLook: {
        const shownIn = tip.parent ? tip.parent.Window.window : null
        return shownIn && shownIn.look ? shownIn.look : look
    }
    // The width of the window that made this: the tooltip never exceeds it. The one popup of the engine is shown by whichever of the
    // application's windows holds the control, and then its width counts (Settings can be narrower than the main window, #748).
    required property real windowWidth
    readonly property real shownWidth: tip.parent && tip.parent.Window.width > 0 ? tip.parent.Window.width : windowWidth

    readonly property int maxUnits: 80
    readonly property real maxWidth: Math.min(maxUnits * look.unit, shownWidth - 2 * tip.margins)
    // The gap between the control and its tooltip.
    readonly property real gap: look.unit

    readonly property var tip: ToolTip.toolTip
    visible: false

    // No fade out: a tooltip fading for half a second under a pointer that keeps scrolling took
    // the next wheel events (it lay where the scrolled row had been). It goes at once.
    // The look of the warning card (PopupCard, the same text tokens), not Material's grey square. The background and text are made
    // once and bound to `look`, so a theme change follows live.
    Component.onCompleted: {
        tip.exit = null
        // No visual parent: the popup takes them into its own item (a parent that is hidden, like this item, would hide them);
        // the properties keep them from being collected before that.
        card = cardComponent.createObject(null, {look: Qt.binding(() => tipStyle.shownLook)})
        label = textComponent.createObject(null, {
            text: Qt.binding(() => tipStyle.tip.text),
            color: Qt.binding(() => tipStyle.shownLook.text)
        })
        label.font.pixelSize = Qt.binding(() => tipStyle.shownLook.labelSize)
        tip.background = card
        tip.contentItem = label
    }
    property Item card: null
    property Text label: null
    Component { id: cardComponent; PopupCard {} }
    Component { id: textComponent; Text { textFormat: Text.PlainText; wrapMode: Text.Wrap } }
    Binding { target: tipStyle.tip; property: "leftPadding"; value: 1.75 * tipStyle.shownLook.unit }
    Binding { target: tipStyle.tip; property: "rightPadding"; value: 1.75 * tipStyle.shownLook.unit }
    Binding { target: tipStyle.tip; property: "topPadding"; value: 1.25 * tipStyle.shownLook.unit }
    Binding { target: tipStyle.tip; property: "bottomPadding"; value: 1.25 * tipStyle.shownLook.unit }

    Binding {
        target: tipStyle.tip
        property: "implicitWidth"
        value: Math.min(tipStyle.tip.implicitContentWidth + tipStyle.tip.leftPadding + tipStyle.tip.rightPadding, tipStyle.maxWidth)
    }
    Binding { target: tipStyle.tip; property: "x"; value: 0 }
    Binding {
        target: tipStyle.tip
        property: "y"
        value: tipStyle.tip.parent ? tipStyle.tip.parent.height + tipStyle.gap : 0
    }
}
