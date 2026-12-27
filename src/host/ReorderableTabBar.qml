pragma ComponentBehavior: Bound
import QtQuick

ListView {
    id: bar
    orientation: ListView.Horizontal
    clip: true
    spacing: 4
    // Leave touch flicking and the wheel available; a mouse drag reorders tabs.
    acceptedButtons: Qt.NoButton
    boundsBehavior: Flickable.StopAtBounds
    currentIndex: -1
    readonly property Item draggedTab: reorder.tab
    readonly property real dragX: reorder.left
    signal moveTab(int from, int to)

    DragHandler {
        id: reorder
        target: null
        enabled: bar.count > 1
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad | PointerDevice.Stylus
        acceptedButtons: Qt.LeftButton
        yAxis.enabled: false
        cursorShape: active ? Qt.ClosedHandCursor : Qt.ArrowCursor
        property var tab: null
        property real left: 0
        property real grabX: 0
        property real pointerX: 0

        onActiveChanged: {
            if (!active) {
                tab = null
                return
            }
            // Handlers in a ListView receive positions relative to its contentItem.
            const press = centroid.pressPosition
            tab = bar.itemAt(press.x, press.y)
            if (!tab) return
            grabX = press.x - tab.x
            trackPointer()
        }
        onCentroidChanged: if (active && tab && (centroid.pressedButtons & Qt.LeftButton)) trackPointer()

        function trackPointer(): void {
            pointerX = centroid.position.x - bar.contentX
            updateOrder()
        }

        function updateOrder(): void {
            if (!tab || tab.index < 0) return
            const end = Math.min(bar.width, bar.originX + bar.contentWidth - bar.contentX)
            left = Math.max(0, Math.min(pointerX - grabX, end - tab.width))
            // Compare with each adjacent slot's midpoint, not its animated position.
            const dx = bar.contentX + left - tab.x
            const step = dx > 0 ? 1 : -1
            let remaining = Math.abs(dx)
            let to = tab.index
            while (to + step >= 0 && to + step < bar.count) {
                const neighbor = bar.itemAtIndex(to + step)
                if (!neighbor) break
                const span = neighbor.width + bar.spacing
                if (remaining <= span / 2) break
                remaining -= span
                to += step
            }
            if (to !== tab.index) {
                bar.moveTab(tab.index, to)
                bar.forceLayout()
            }
        }
    }

    moveDisplaced: Transition {
        NumberAnimation { property: "x"; duration: 120; easing.type: Easing.OutCubic }
    }
    Timer {
        interval: 16
        repeat: true
        readonly property int direction: !bar.draggedTab ? 0
            : reorder.pointerX < 24 && !bar.atXBeginning ? -1
            : reorder.pointerX > bar.width - 24 && !bar.atXEnd ? 1 : 0
        running: direction !== 0 && bar.visible
        onTriggered: {
            bar.contentX = Math.max(bar.originX,
                Math.min(bar.contentX + direction * 8, bar.originX + bar.contentWidth - bar.width))
            reorder.updateOrder()
        }
    }
}
