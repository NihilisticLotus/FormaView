import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
Rectangle {
    id: root
    signal closeCurrentFile()
    signal trashFileRequested(string path)
    signal renameFileRequested(string path)
    required property var controller
    signal openFile()
    signal locate()
    signal toggleFocus()
    signal inspectModelSection(string section)
    Connections {
        target: root.modelPane
        function onInspectSection(section) { root.inspectModelSection(section) }
        function onContextRequested(anchor, position) { actions.present(anchor, position) }
    }
    signal unavailable()
    signal convert()
    signal exportShortcut(string preset)
    readonly property bool convertOnly: root.controller.asset.kind === "convert"
    property bool focused: false
    readonly property bool imageActive: !!controller.image && (controller.image.available || controller.image.busy || !!controller.image.error)
    readonly property bool modelActive: !!controller.model && (controller.model.available || controller.model.busy || !!controller.model.error)
    function pauseSession(): void {
        if (videoLoader.item) videoLoader.item.player.setOption("pause", "yes")
        if (controller.image && controller.image.playing) controller.image.togglePlay()
        if (controller.model && controller.model.playing) controller.model.togglePlay()
    }
    function subtitleDrop(urls) { return videoLoader.item ? videoLoader.item.subtitleDrop(urls) : false }
    readonly property Item playlistPanel: videoLoader.item ? videoLoader.item.playlistPanel : null
    function focusLayoutControl() {
        if (videoLoader.item)
            videoLoader.item.focusPlayback()
        else
            imageFocus.forceActiveFocus()
    }
    function addExternalAnimation(): void { const pane = modelPane; if (pane) pane.addExternalAnimation() }
    readonly property var modelPane: modelLoader.item
    objectName: "previewPane"
    color: Theme.glass; radius: Theme.groupRadius; border.color: Theme.glassEdge
    TapHandler {
        acceptedButtons: Qt.RightButton
        enabled: !videoLoader.active && !root.modelActive && !!root.controller.asset.path
        onTapped: eventPoint => actions.present(root, eventPoint.position)
    }
    ColumnLayout {
        anchors.fill: parent; spacing: 0
        Rectangle {
            visible: !videoLoader.active
            Layout.fillWidth: true; implicitHeight: 39; color: "transparent"
            RowLayout {
                anchors.fill: parent; anchors.leftMargin: 12; anchors.rightMargin: 8; anchors.topMargin: 2; anchors.bottomMargin: 2
                FileTypeIcon { kind: root.modelActive ? "model" : "image"; size: 24 }
                Label { Layout.fillWidth: true; font.pixelSize: Theme.compactText; font.bold: true; elide: Text.ElideMiddle; color: Theme.text; text: root.controller.asset.name || Theme.t("预览", "Preview", "預覽") }
                Item {
                    id: modelHeaderSlot
                    Layout.preferredWidth: root.modelPane && root.modelPane.inlineHeader ? root.modelPane.toolsWidth : 0
                    Layout.fillHeight: true
                    visible: Layout.preferredWidth > 0
                }
                Label { objectName: "readOnlyPreviewLabel"; visible: !root.controller.asset.path; text: Theme.t("只读预览", "Read-only preview", "唯讀預覽"); color: Theme.muted; font.pixelSize: Theme.noteText; Accessible.description: Theme.t("预览调整仅影响显示，不修改原文件。", "Preview adjustments only affect the display; source files remain unchanged.", "預覽調整僅影響顯示，不修改原始檔案。") }
                Tool { id: imageFocus; quiet: true; iconName: "fullscreen"; hint: root.focused ? Theme.t("恢复布局", "Restore layout", "還原配置") : Theme.t("专注预览", "Focus view", "專注預覽"); onClicked: root.toggleFocus() }
                Tool { id: moreButton; iconName: "more"; quiet: true; hint: Theme.t("更多", "More", "更多"); onClicked: actions.present(moreButton, Qt.point(0, moreButton.height)); AppPopupMenu { id: actions; objectName: "previewActionsMenu"
                    parent: root
                    property string targetPath: ""
                    readonly property bool manageable: visible && root.controller.canManageSourceFile(targetPath)
                    function present(anchor: Item, position: point): void {
                        targetPath = root.controller.asset.path || ""
                        const mapped = anchor.mapToItem(root, position.x, position.y)
                        popup(root, mapped.x, mapped.y)
                    }
                    AppMenuItem { text: Theme.t("打开所在位置", "Show location", "開啟所在位置"); enabled: !!root.controller.asset.path; onTriggered: root.controller.reveal(root.controller.asset.path) }
                    AppMenuItem { objectName: "quickTextureExport"; visible: root.controller.asset.kind === "image"; text: Theme.t("导出贴图…", "Export texture…", "匯出貼圖…"); onTriggered: root.exportShortcut("texture") }
                    AppMenuItem { objectName: "quickModelExport"; visible: ["model", "convert"].includes(root.controller.asset.kind); text: Theme.t("导出模型…", "Export model…", "匯出模型…"); onTriggered: root.exportShortcut("model") }
                    AppMenuItem { objectName: "quickAbcFrameExport"; visible: root.controller.asset.kind === "cache" && !!root.controller.model && root.controller.model.geometryCache; enabled: !!root.controller.model && root.controller.model.cacheInfo.framed === true && !root.controller.model.cacheInfo.loading; text: Theme.t("导出当前帧为 FBX…", "Export current frame as FBX…", "匯出目前影格為 FBX…"); onTriggered: root.exportShortcut("abcFrame") }
                    AppMenuItem { objectName: "quickAnimationExport"; visible: ["model", "animation", "convert"].includes(root.controller.asset.kind); text: Theme.t("导出动画…", "Export animation…", "匯出動畫…"); onTriggered: root.exportShortcut("animation") }
                    AppMenuItem { objectName: "previewRenameFile"; text: Theme.t("重命名…", "Rename…", "重新命名…") + KeyBindings.hint("renameFile"); enabled: actions.manageable; onTriggered: root.renameFileRequested(actions.targetPath) }
                    AppMenuItem { objectName: "previewTrashFile"; text: Theme.t("移到回收站", "Move to Recycle Bin", "移至資源回收筒") + KeyBindings.hint("trashFile"); enabled: actions.manageable; onTriggered: root.trashFileRequested(actions.targetPath) }
                    AppMenuItem { text: Theme.t("关闭当前文件", "Close current file", "關閉目前檔案"); enabled: !!root.controller.asset.path; onTriggered: root.closeCurrentFile() }
                } }
            }
        }
        Rectangle {
            visible: root.controller.error.length > 0
            Layout.fillWidth: true; implicitHeight: errorColumn.implicitHeight+24; color: Theme.light ? "#ffefed" : "#43302e"
            ColumnLayout {
                id: errorColumn
                anchors.fill: parent; anchors.margins: 12
                Label { Layout.fillWidth: true; wrapMode: Text.WrapAnywhere; color: Theme.error; text: Theme.t("无法打开：", "Unable to open: ", "無法開啟：")+root.controller.requested }
                ExplainedText { objectName: "previewOpenError"; Layout.fillWidth: true; kind: "error"; tone: Theme.text; raw: root.controller.error }
                Label { Layout.fillWidth: true; visible: !!root.controller.asset.path; wrapMode: Text.WrapAnywhere; color: Theme.muted; text: Theme.t("当前仍显示：", "Still showing: ", "目前仍顯示：")+(root.controller.asset.name || "") }
                RowLayout {
                    Tool { text: Theme.t("手动定位…", "Locate…", "手動定位…"); onClicked: root.locate() }
                    Tool { text: Theme.t("复制报告", "Copy report", "複製報告"); onClicked: root.controller.copy(root.controller.report()) }
                    Tool { text: Theme.t("关闭提示", "Dismiss", "關閉提示"); onClicked: root.controller.dismissError() }
                }
            }
        }
        Rectangle {
            Layout.fillWidth: true; Layout.fillHeight: true; color: Theme.base
            visible: !root.imageActive && !root.modelActive && !videoLoader.active
            ColumnLayout {
                anchors.centerIn: parent; width: Math.min(parent.width-48, 520); spacing: 16
                Label { Layout.fillWidth: true; horizontalAlignment: Text.AlignHCenter; text: root.controller.asset.path ? (root.controller.asset.suffix || Theme.t("文件", "File", "檔案")) : "FormaView"; color: Theme.text; font.pixelSize: 24 }
                Label { Layout.fillWidth: true; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.WordWrap; color: Theme.muted; font.pixelSize: 14; text: root.controller.asset.path ? (root.convertOnly ? Theme.t("此格式不提供预览，但可转换为 FBX\n转换时会列出无法等价保留的内容", "No preview for this format, but it can be converted to FBX\nContent that cannot be kept equivalently is listed before converting", "此格式不提供預覽，但可轉換為 FBX\n轉換時會列出無法等價保留的內容") : Theme.t("此格式暂不提供预览\n仍可查看文件信息或在资源管理器中定位", "No preview is available for this format\nYou can still inspect file details or locate it in Explorer", "此格式暫不提供預覽\n仍可檢視檔案資訊或在檔案總管中定位")) : Theme.t("打开文件或文件夹\n无需创建项目", "Open a file or folder\nNo project required", "開啟檔案或資料夾\n無需建立專案") }
                RowLayout { Layout.alignment: Qt.AlignHCenter
                    Tool { visible: root.convertOnly; primary: true; objectName: "convertOnlyAction"; iconName: "preflight"; text: Theme.t("转换为 FBX…", "Convert to FBX…", "轉換為 FBX…"); onClicked: root.convert() }
                    Tool { primary: !root.convertOnly; iconName: "file"; text: Theme.t("打开文件…", "Open file…", "開啟檔案…"); onClicked: root.openFile() }
                }
            }
        }
        Loader {
            id: videoLoader
            Layout.fillWidth: true; Layout.fillHeight: true
            active: root.controller.asset.kind === "video"; visible: active
            source: active ? "VideoPane.qml" : ""
            onLoaded: {
                item.source = Qt.binding(() => root.controller.asset.path || "")
                item.playlistController = root.controller
                item.openVideo.connect(path => root.controller.openPath(path))
                item.openAdjacent.connect(direction => root.controller.adjacentVideo(direction))
                item.closeVideo.connect(() => root.closeCurrentFile())
                item.trashFileRequested.connect(path => root.trashFileRequested(path))
            }
        }
        Loader {
            id: modelLoader
            objectName: "modelPaneLoader"
            Layout.fillWidth: true; Layout.fillHeight: true
            asynchronous: true
            active: root.modelActive; visible: active
            onActiveChanged: { if (active) setSource("ModelPane.qml", {controller: root.controller, headerSlot: modelHeaderSlot, focused: Qt.binding(() => root.focused)}) }
            Component.onCompleted: { if (active) setSource("ModelPane.qml", {controller: root.controller, headerSlot: modelHeaderSlot, focused: Qt.binding(() => root.focused)}) }
        }
        Loader {
            Layout.fillWidth: true; Layout.fillHeight: true
            active: root.imageActive; visible: active
            onActiveChanged: { if (active) setSource("ImagePane.qml", {controller: root.controller}) }
            Component.onCompleted: { if (active) setSource("ImagePane.qml", {controller: root.controller}) }
        }
    }
}
