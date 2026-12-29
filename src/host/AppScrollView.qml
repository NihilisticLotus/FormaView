pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

ScrollView {
    id: view
    clip: true
    contentWidth: availableWidth
    readonly property real scrollInset: rail.gutter > 0 ? rail.gutter + 4 : 0
    leftPadding: mirrored ? scrollInset : 0
    rightPadding: mirrored ? 0 : scrollInset
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical: AppScrollBar {
        id: rail
        objectName: view.objectName ? view.objectName + "Bar" : ""
        parent: view
        x: view.mirrored ? 0 : view.width - width
        y: view.topPadding
        height: view.availableHeight
    }
}
