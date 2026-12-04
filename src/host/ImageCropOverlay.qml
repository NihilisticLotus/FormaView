pragma ComponentBehavior: Bound
import QtQuick

Item {
    id: overlay
    required property rect imageBounds
    required property size imageSize
    required property rect selection
    required property bool adjustable
    signal edited(rect selection)
    signal editingStarted()
    clip: true

    readonly property real scaleX: imageBounds.width / Math.max(1, imageSize.width)
    readonly property real scaleY: imageBounds.height / Math.max(1, imageSize.height)
    Rectangle {
        id: outline
        x: overlay.imageBounds.x + overlay.selection.x * overlay.scaleX
        y: overlay.imageBounds.y + overlay.selection.y * overlay.scaleY
        width: overlay.selection.width * overlay.scaleX
        height: overlay.selection.height * overlay.scaleY
        color: "transparent"; border.width: 2; border.color: Theme.accent
        Rectangle { anchors.fill: parent; anchors.margins: 2; color: "transparent"; border.color: "#aa171717" }
        Repeater {
            model: overlay.adjustable ? 9 : 0
            Rectangle {
                required property int index
                readonly property int column: index % 3
                readonly property int row: Math.floor(index / 3)
                visible: index !== 4
                x: column * outline.width / 2 - width / 2
                y: row * outline.height / 2 - height / 2
                width: Math.min(7, Math.max(2, outline.width / 3))
                height: Math.min(7, Math.max(2, outline.height / 3))
                radius: 1; color: "white"; border.color: "#444444"
            }
        }
    }
    MouseArea {
        id: drag
        anchors.fill: parent; hoverEnabled: true; preventStealing: true
        readonly property int moveSelection: -1
        property int operation: 0   // Zero draws; positive values are Qt.Edge flags.
        property point pressPoint
        property rect original
        readonly property int hoverOperation: hitTest(mouseX, mouseY)
        cursorShape: cursorFor(pressed ? operation : hoverOperation)

        function clamp(v: real, low: real, high: real): real { return Math.max(low, Math.min(high, v)) }
        function edgeAt(p: real, start: real, length: real, nearEdge: int, farEdge: int): int {
            // Keep the centre of even a small selection available for moving.
            const inset = Math.min(6, length / 4)
            if (p <= start + inset) return nearEdge
            if (p >= start + length - inset) return farEdge
            return 0
        }
        function hitTest(x: real, y: real): int {
            if (!overlay.adjustable || x < outline.x - 6 || y < outline.y - 6 ||
                    x > outline.x + outline.width + 6 || y > outline.y + outline.height + 6) return 0
            const edges = edgeAt(x, outline.x, outline.width, Qt.LeftEdge, Qt.RightEdge)
                        | edgeAt(y, outline.y, outline.height, Qt.TopEdge, Qt.BottomEdge)
            return edges || moveSelection
        }
        function cursorFor(op: int): int {
            if (op === moveSelection) return Qt.SizeAllCursor
            if (op === 0) return Qt.CrossCursor
            if (op === Qt.LeftEdge || op === Qt.RightEdge) return Qt.SizeHorCursor
            if (op === Qt.TopEdge || op === Qt.BottomEdge) return Qt.SizeVerCursor
            return op === (Qt.LeftEdge | Qt.TopEdge) || op === (Qt.RightEdge | Qt.BottomEdge)
                    ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor
        }
        function pixel(x: real, y: real): point {
            const b = overlay.imageBounds
            return Qt.point(clamp(Math.floor((x - b.x) / overlay.scaleX), 0, overlay.imageSize.width - 1),
                            clamp(Math.floor((y - b.y) / overlay.scaleY), 0, overlay.imageSize.height - 1))
        }
        function updateSelection(x: real, y: real): void {
            const w = overlay.imageSize.width, h = overlay.imageSize.height
            if (operation === 0) {
                const a = pixel(pressPoint.x, pressPoint.y), b = pixel(x, y)
                overlay.edited(Qt.rect(Math.min(a.x, b.x), Math.min(a.y, b.y),
                                       Math.abs(a.x - b.x) + 1, Math.abs(a.y - b.y) + 1))
                return
            }
            const dx = Math.round((x - pressPoint.x) / overlay.scaleX)
            const dy = Math.round((y - pressPoint.y) / overlay.scaleY)
            if (operation === moveSelection) {
                overlay.edited(Qt.rect(clamp(original.x + dx, 0, w - original.width),
                                       clamp(original.y + dy, 0, h - original.height),
                                       original.width, original.height))
                return
            }
            let l = original.x, r = l + original.width
            let t = original.y, b = t + original.height
            if (operation & Qt.LeftEdge) l = clamp(l + dx, 0, r - 1)
            if (operation & Qt.RightEdge) r = clamp(r + dx, l + 1, w)
            if (operation & Qt.TopEdge) t = clamp(t + dy, 0, b - 1)
            if (operation & Qt.BottomEdge) b = clamp(b + dy, t + 1, h)
            overlay.edited(Qt.rect(l, t, r - l, b - t))
        }
        onPressed: mouse => {
            operation = hitTest(mouse.x, mouse.y)
            const b = overlay.imageBounds
            if (overlay.scaleX <= 0 || overlay.scaleY <= 0 ||
                    (operation === 0 && (mouse.x < b.x || mouse.y < b.y || mouse.x >= b.x+b.width || mouse.y >= b.y+b.height))) {
                mouse.accepted = false
                return
            }
            overlay.editingStarted()
            original = overlay.selection
            pressPoint = Qt.point(mouse.x, mouse.y)
            if (operation === 0) updateSelection(mouse.x, mouse.y)
        }
        onPositionChanged: mouse => { if (pressed) updateSelection(mouse.x, mouse.y) }
        onReleased: mouse => updateSelection(mouse.x, mouse.y)
    }
}
