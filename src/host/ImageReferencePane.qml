pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import FormaView.Images

Item {
    id: root
    required property ImageView primaryView
    required property bool showCanvasInfo
    required property string path
    clip: true

    property bool syncingView: false
    ImageSession { id: reference }
    Component.onCompleted: reference.open(path)
    Component.onDestruction: {
        if (view) view.session = null
    }
    Connections {
        target: root.primaryView
        function onViewChanged(): void { if (!root.syncingView && view && root.primaryView) view.alignWith(root.primaryView) }
    }
    Connections {
        target: root.primaryView ? root.primaryView.session : null
        function onDisplayChanged(): void { root.syncDisplay() }
    }
    Connections {
        target: reference
        function onChanged(): void { Qt.callLater(root.alignLoadedImage) }
    }
    function alignLoadedImage(): void {
        if (!reference || !primaryView || !view || !reference.available || reference.busy) return
        syncDisplay()
        view.alignWith(primaryView)
    }
    function syncDisplay(): void {
        if (!reference || !reference.available || !primaryView || !primaryView.session) return
        const display = primaryView.session.display
        for (const option of ["channel", "exposure", "background", "composite", "tiled", "displayWindow"])
            reference.setting(option, display[option])
    }
    readonly property bool missingChannel: reference.available && !!primaryView && !!primaryView.session &&
                                           reference.display.channel !== primaryView.session.display.channel
    ImageView {
        id: view; objectName: "comparisonViewport"; anchors.fill: parent
        session: reference; visible: !root.missingChannel
        Accessible.role: Accessible.Canvas
        Accessible.name: Theme.t("对比图片", "Comparison image", "對比圖片")
    }
    MouseArea {
        anchors.fill: parent
        enabled: reference.available && !reference.busy && !reference.error
        acceptedButtons: Qt.LeftButton | Qt.MiddleButton
        property point start
        property point oldPan
        onPressed: mouse => { start = Qt.point(mouse.x, mouse.y); oldPan = view.pan; if (root.primaryView) root.primaryView.forceActiveFocus() }
        onPositionChanged: mouse => {
            if (!pressed) return
            view.pan = Qt.point(oldPan.x + mouse.x - start.x, oldPan.y + mouse.y - start.y)
            if (root.primaryView) {
                root.syncingView = true
                try { root.primaryView.alignWith(view) }
                finally { root.syncingView = false }
            }
        }
        onWheel: wheel => {
            view.zoomAt(Math.pow(1.0015, wheel.angleDelta.y), wheel.x, wheel.y)
            if (root.primaryView) {
                root.syncingView = true
                try { root.primaryView.alignWith(view) }
                finally { root.syncingView = false }
            }
            wheel.accepted = true
        }
    }
    ImageCanvasLabel {
        objectName: "comparisonCanvasNotice"
        anchors.centerIn: parent
        horizontalAlignment: Text.AlignHCenter; wrapMode: Text.WrapAnywhere
        visible: reference.busy || !!reference.error || !!view.renderError || root.missingChannel
        warning: !reference.busy
        text: reference.busy ? Theme.t("正在加载…", "Loading…", "正在載入…") : (reference.error || view.renderError ||
              Theme.t("对比图缺少所选通道", "Selected channel unavailable in this image", "對比圖缺少所選通道"))
    }
    ImageCanvasLabel {
        objectName: "comparisonCanvasInfo"
        visible: root.showCanvasInfo
        anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 10
        elide: Text.ElideMiddle; maximumLineCount: 1; wrapMode: Text.NoWrap
        text: root.path.split(/[\\/]/).pop() + (reference.available ? " · " + (100 * view.pixelScale).toFixed(1) + "%" : "")
    }
}
