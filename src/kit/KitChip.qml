pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"
import "KitTone.js" as KitTone
import "KitKeys.js" as KitKeys

// A small rounded button of the Drift kit (docs/canvas-look.md "Drift kit"): the `kitChip` fill, a Lucide `glyph`
// before the `text` or alone, 7u tall (the floor). `pill` rounds it fully, as the footer's pause and shuffle buttons are;
// a pill with only a glyph is twice as wide as tall. `current` marks a toggle that is on, in the quiet selection
// color (never the accent: the surface's one primary stays the only filled accent, docs/ui-ergonomics.md D7).
// Hover is the `kitChipHover` fill, focus the 2px accent ring; Tab reaches it, Enter and Space press it. A button
// with no text names itself through `tip`, also its tooltip. It knows nothing of what it does: `tapped` says it
// was pressed. `success` marks a choice that is on and counts (a GPU picked for a start) in the theme's green, `mark` numbers it.
Rectangle {
    id: chip
    property CanvasLook look: App.theme.look // App.theme.look unless a host gives another
    property string text
    property string glyph
    property string tip
    property bool pill: false
    property bool current: false
    // Frosted glass for a chip over a picture (KitFrost): the `backdrop` item behind it blurred, a light tint and hairline, white
    // text; without a backdrop, or on the software renderer, the tint alone.
    property bool frosted: false
    property Item backdrop: null
    property url backdropSource // the picture the backdrop shows, when it is one: a new one is measured again
    property real maxTextWidth: 0 // more than 0: a longer text is cut with an ellipsis (a project name in the window bar)
    property int textElide: Text.ElideRight
    property bool round: false // as wide as tall, fully round (a glyph button in a corner)
    property bool bordered: false // a hairline edge, for a chip that stands on its own (Cancel)
    // A button among raised choosers: no fill and no raise until hovered, a 1px edge of the text colour, so it never reads as another
    // dropdown or a disabled one, in light themes too (#941).
    property bool outlined: false
    // A filter that is on takes the window's tone (the KitPanel above, KitTone.js) as translucent colour, as a toggle does, instead of
    // the quiet selection color; with the Colour slider at 0, or no panel above, the selection color.
    property bool toned: false
    // A choice that is on and counts, not just a view setting (the GPUs a RunPod start tries): the theme's green as a mark (`tabColors[2]`,
    // the palette's green lifted to 3:1 against the chrome, as a tab's colour): the chip's fill with 24% of it (32% hovered), a 1px edge
    // of it, the ink the text colour. Never the accent: the surface's primary keeps it (docs/canvas-look.md 20.7; ui-ergonomics 2026-11-28).
    property bool success: false
    // A short text in a round badge of that green before the chip's text: the place of a choice in an order ("1", "2").
    property string mark
    readonly property color successColor: look.tabColors.length > 2 ? look.tabColors[2] : look.accent
    // The badge's number: the text colour or the card's, whichever stands further from the green in lightness.
    readonly property color successInk: Math.abs(look.text.hslLightness - successColor.hslLightness) > Math.abs(look.popup.hslLightness - successColor.hslLightness)
                                        ? look.text : look.popup
    // A node that waits for you (#1129): the attention colour in the same places a chosen chip has the green, its fill, edge and ink unchanged.
    property bool attention: false
    readonly property color chosenColor: attention ? look.attention : successColor
    // The surface's one primary action (Install, Download all, Run): the accent fill and its ink. One per surface (docs/ui-ergonomics.md D7).
    property bool primary: false
    // A removal or a cancel of work: the red tint while it can act (docs/canvas-look.md 11).
    property bool danger: false
    // Looks disabled (dimmed) but still hovers, so its `tip` can say why it does nothing (a Move up on the first row); `tapped` is the host's to ignore.
    property bool dimmed: false
    // Its place in a dialog's KitDialogButtons row: "extra", "cancel", "destructive" or "accept" (the default).
    property string dialogRole
    // In a dialog's row (KitDialogButtons sets it): the dialog button's one size, as ViewButton's in a row (7u tall, 3u each side, the
    // text size in Medium), and a destructive answer is the solid red (`dangerSolid`, white ink) instead of the tint.
    property bool dialogRow: false
    readonly property string tone: toned ? KitTone.nearest(chip) : ""
    readonly property color currentFill: tone === "" || look.params.controlColour === "accent" ? look.selectedRow
                                         : Qt.alpha(look.tone(tone).glass, 0.34)
    // False for a label that only looks like a chip (a badge with a tooltip and nothing to press): it takes no press, so the card
    // under it gets the tap, no focus stop, no hover fill, no pointing hand; the tooltip stays.
    property bool interactive: true
    signal tapped

    readonly property bool hovered: interactive && hover.hovered
    readonly property bool pressed: tap.pressed

    implicitHeight: 7 * look.unit
    implicitWidth: round ? implicitHeight : pill && text === "" ? 2 * implicitHeight
                   : Math.max(content.implicitWidth + (dialogRow ? 6 : 5) * look.unit, implicitHeight)
    width: implicitWidth
    height: implicitHeight
    radius: round || (pill && look.params.chipShape === "pill") ? height / 2 : Math.min(look.params.cornerChip * look.unit, 0.45 * height)
    readonly property bool glass: frosted && look.frost > 0.001 // the frost setting at 0 makes it the plain chip
    readonly property color ink: primary ? look.accentForeground
                                 : solidDanger ? look.dangerInk
                                 : glass && glassLoader.item ? (glassLoader.item as KitFrost).ink : glass ? "white" : look.text
    readonly property bool darkInk: glass && glassLoader.item ? (glassLoader.item as KitFrost).pale : false
    readonly property bool alarmed: danger && enabled && !primary
    readonly property bool solidDanger: alarmed && dialogRow
    color: primary ? (pressed ? Qt.darker(look.accent, 1.15) : hovered ? Qt.lighter(look.accent, 1.08) : look.accent)
         : solidDanger ? (hovered || pressed ? look.dangerSolidHover : look.dangerSolid)
         : alarmed ? (hovered || pressed ? look.dangerHover : look.dangerFill)
         : glass ? "transparent" : pressed ? look.menuRow
         : success || attention ? Qt.tint(look.kitChip, Qt.alpha(chosenColor, hovered ? 0.32 : 0.24))
         : current ? currentFill : hovered ? look.kitChipHover : outlined ? "transparent" : look.kitChip
    readonly property bool ring: activeFocus && FocusInput.keyboard // the accent ring is for the keyboard only (owner, 2026-11-25)
    // In a dialog's row the primary and the solid red answer have no ring of their own: the row draws one 3px outside them
    // (KitDialogButtons; review, 2026-11-27).
    readonly property bool ringOutside: dialogRow && (primary || solidDanger)
    readonly property bool successEdge: (success || attention) && !glass && !primary && !alarmed
    border.width: ring && !ringOutside ? 2 : successEdge || outlined || (bordered && !solidDanger) ? 1 : 0
    border.color: ring ? (primary ? look.accentForeground : alarmed ? look.error : look.accent) : successEdge ? chosenColor
                  : outlined ? Qt.alpha(look.text, 0.45) : look.hairlineStrong
    activeFocusOnTab: enabled && interactive
    opacity: enabled && !dimmed ? 1 : 0.4
    Accessible.role: Accessible.Button
    Accessible.name: text !== "" ? text : tip
    Accessible.onPressAction: chip.tapped()
    Behavior on color { ColorAnimation { duration: chip.look.params.durColor; easing.type: Easing.OutCubic } }

    KitRaise { look: chip.look; radius: chip.radius; visible: !chip.glass && !chip.outlined; under: chip.primary || chip.solidDanger }
    Loader {
        id: glassLoader
        anchors.fill: parent
        active: chip.glass
        z: -1
        sourceComponent: KitFrost {
            look: chip.look
            backdrop: chip.backdrop
            backdropSource: chip.backdropSource
            hovered: chip.hovered
            on: chip.current
            pressed: chip.pressed
            radius: chip.radius
        }
    }
    Row {
        id: content
        anchors.centerIn: parent
        spacing: 1.75 * chip.look.unit
        Rectangle {
            visible: chip.mark !== ""
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(height, markText.implicitWidth + 1.5 * chip.look.unit)
            height: 4.5 * chip.look.unit
            radius: height / 2
            color: chip.successColor
            Text {
                id: markText
                anchors.centerIn: parent
                text: chip.mark
                textFormat: Text.PlainText
                color: chip.successInk
                font.pixelSize: chip.look.labelSize
                font.weight: Font.Bold
            }
        }
        Glyph {
            visible: chip.glyph !== ""
            anchors.verticalCenter: parent.verticalCenter
            look: chip.look
            name: chip.glyph
            color: chip.ink
        }
        Text {
            visible: chip.text !== ""
            anchors.verticalCenter: parent.verticalCenter
            text: chip.text
            textFormat: Text.PlainText
            width: chip.maxTextWidth > 0 ? Math.min(implicitWidth, chip.maxTextWidth) : implicitWidth
            elide: chip.textElide
            color: chip.ink
            style: chip.glass && !chip.darkInk ? Text.Raised : Text.Normal // white ink gets a soft 1px shadow
            styleColor: Qt.rgba(0, 0, 0, 0.35)
            font.pixelSize: chip.dialogRow ? chip.look.textSize : Math.round(chip.look.textSize * 13 / 12)
            font.weight: Font.Medium
        }
    }
    TapHandler {
        id: tap
        gesturePolicy: TapHandler.WithinBounds
        enabled: chip.interactive
        onTapped: chip.tapped()
    }
    HoverHandler {
        id: hover
        cursorShape: chip.enabled && chip.interactive ? Qt.PointingHandCursor : Qt.ArrowCursor
    }
    ToolTip.visible: hover.hovered && chip.tip !== "" && chip.visible
    ToolTip.delay: chip.look.tooltipDelay
    ToolTip.text: chip.tip
    Keys.enabled: chip.interactive
    Keys.onReturnPressed: event => KitKeys.press(event, () => chip.tapped())
    Keys.onEnterPressed: event => KitKeys.press(event, () => chip.tapped())
    Keys.onSpacePressed: event => KitKeys.press(event, () => chip.tapped())
}
