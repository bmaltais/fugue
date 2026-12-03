import QtQuick
import Fugue
import "../kit"

// "Community · by <author>" (spec 11.10): the mark of a template a user submitted to fugue-workflows, a frosted kit chip over a card's
// picture. Its tooltip says who sent it; with an issue (`url`) a press opens it in the browser, as the details' source line opens its link.
KitChip {
    id: chip
    property string author
    property string url // from a template.json: opened only when it is a plain web address (WebLink), and shown as it is opened
    readonly property string shownUrl: WebLink.address(url) // the encoded address; empty when `url` is not a web address
    frosted: true
    pill: true
    interactive: shownUrl !== "" // without an issue it is a label: no press, no focus stop, the card under it gets the tap
    text: author !== "" ? qsTr("Community · by %1").arg(author) : qsTr("Community")
    tip: shownUrl !== "" ? qsTr("Submitted by a user to the community templates. Press to open its issue: %1").arg(shownUrl)
                    : qsTr("Submitted by a user to the community templates.")
    Accessible.name: text
    Accessible.role: shownUrl !== "" ? Accessible.Button : Accessible.StaticText
    onTapped: WebLink.open(url)
}
