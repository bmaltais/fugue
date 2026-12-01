pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../workspace"

// The App view in an area (#450, spec 12.16 and 12.17): AppPage.qml over the one AppView store (App.appView), which keeps its form,
// runs and takes per tab. The page is made only while the shown workflow is an app, so an area that shows the App over a workflow
// with no app block says No app yet (NoAppView.qml), as the one-area window does; the window's one area shows the App view as a tab mode of Main.qml, as before.
AreaView {
    id: root
    objectName: "appArea"
    readonly property bool ready: App.appView !== null && App.appView.isApp

    Loader {
        id: page
        anchors.fill: parent
        active: root.ready
        focus: true
        sourceComponent: AppPage {}
    }
    Loader {
        anchors.fill: parent
        active: !root.ready
        sourceComponent: NoAppView {}
    }
}
