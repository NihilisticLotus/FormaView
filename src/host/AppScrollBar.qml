pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

ScrollBar {
    id: bar
    property bool darkSurface: !Theme.light
    readonly property real gutter: size > 0 && size < 1 ? width : 0
    implicitWidth: 18
    padding: 0
    z: 2
    interactive: true
    hoverEnabled: true
    visible: gutter > 0
    minimumSize: Math.min(0.75, 38 / Math.max(1, availableHeight))

    background: Rectangle {
        radius: width / 2
        color: bar.darkSurface ? "#ffffff" : "#193852"
        opacity: bar.hovered || bar.pressed ? 0.15 : 0.06
    }

    // Keep the whole lane draggable. Only the painted thumb changes on hover.
    contentItem: Item {
        Rectangle {
            anchors.centerIn: parent
            width: bar.pressed ? 14 : bar.hovered ? 12 : 10
            height: parent.height
            radius: width / 2
            color: bar.darkSurface
                   ? (bar.pressed ? "#e3f4ff" : bar.hovered ? "#a6d2ef" : "#91aec2")
                   : (bar.pressed ? "#193f68" : bar.hovered ? "#2767a3" : "#617c94")
        }
    }
}
