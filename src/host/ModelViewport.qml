pragma ComponentBehavior: Bound
import QtQuick
import FormaView.Models

FocusScope {
    id: root
    required property var session
    property bool uv: false
    property bool showGrid: false
    property bool showAxes: false
    property bool wireframe: false
    property int shadingMode: 0
    property var initialCamera: ({})
    property bool ready: false
    signal cameraSaved(var state)
    signal contextRequested(Item anchor, point position)
    function frameSourceCamera(): void { viewport.frameSourceCamera() }
    function fit(selected: bool): void { viewport.fit(selected) }
    Component.onCompleted: { viewport.restoreCamera(root.initialCamera); root.ready=true }
    readonly property bool sourceView: !uv && !!session.cameraView
    readonly property real sourceAspect: sourceView ? Number(session.cameraInfo.aspect || 0) : 0
    Rectangle { anchors.fill: parent; color: "#101419"; visible: root.sourceView }
    ModelView {
        id: viewport
        objectName: root.uv ? "uvViewport" : "modelViewport"
        anchors.centerIn: parent
        width: root.sourceAspect > 0 ? Math.min(root.width, root.height * root.sourceAspect) : root.width
        height: root.sourceAspect > 0 ? Math.min(root.height, root.width / root.sourceAspect) : root.height
        session: root.session
        backdrop: root.uv ? "#202b34" : Theme.light ? "#e7ebef" : "#24272b"
        representation: root.uv ? 1 : 0
        showGrid: !root.uv && !root.sourceView && root.showGrid
        showAxes: !root.uv && !root.sourceView && root.showAxes
        wireframe: !root.uv && root.wireframe
        shadingMode: root.uv ? 0 : root.shadingMode
        onCameraChanged: state => { if (root.ready) root.cameraSaved(state) }
        activeFocusOnTab: true
        Accessible.role: Accessible.Pane
        Accessible.name: root.uv ? Theme.t("UV 预览", "UV preview", "UV 預覽") : Theme.t("模型预览", "Model preview", "模型預覽")
        Keys.onPressed: event => {
            const action = KeyBindings.action("model", event)
            if (event.key === Qt.Key_Escape && root.sourceView) { root.session.cameraView = false; event.accepted = true }
            else if (action === "focus") { viewport.fit(true); event.accepted = true }
            else if (action === "frameAll") { viewport.fit(); event.accepted = true }
            else if (action === "anim" && !root.uv && root.session && root.session.canPlayAnimation) { root.session.togglePlay(); event.accepted = true }
        }
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
            property point last
            property point pressedAt
            property bool dragging: false
            onPressed: mouse => { viewport.forceActiveFocus(); last = Qt.point(mouse.x,mouse.y); pressedAt = last; dragging=false }
            onPositionChanged: mouse => {
                if (!pressed) return
                if (!dragging && Math.hypot(mouse.x-pressedAt.x,mouse.y-pressedAt.y)<4) return
                const dx=mouse.x-last.x, dy=mouse.y-last.y
                dragging=true
                if (root.uv || (pressedButtons & (Qt.MiddleButton|Qt.RightButton))) viewport.panBy(dx,dy)
                else if (pressedButtons & Qt.LeftButton) viewport.orbit(dx,dy)
                last=Qt.point(mouse.x,mouse.y)
            }
            onReleased: mouse => {
                if (mouse.button === Qt.LeftButton && !dragging && !(mouse.modifiers & Qt.AltModifier))
                    viewport.pickAt(mouse.x,mouse.y)
                else if (mouse.button === Qt.RightButton && !dragging)
                    root.contextRequested(viewport, Qt.point(mouse.x, mouse.y))
            }
            onDoubleClicked: viewport.fit(true)
            onWheel: wheel => { viewport.zoomBy(Math.pow(1.0015,wheel.angleDelta.y)); wheel.accepted=true }
        }
    }
}
