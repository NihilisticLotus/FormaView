pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

FrostDialog {
    id: root
    required property var controller
    readonly property var browser: controller.archiveBrowser
    signal previewSelected()
    objectName: "archiveContents"
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(640, parent.width - 24)
    height: Math.min(510, parent.height - 24)
    modal: true
    padding: 16
    onAboutToHide: browser.cancel()
    Connections {
        target: root.browser
        function onShowContents() { search.clear(); root.open(); search.forceActiveFocus() }
        function onHideContents() { root.close() }
        function onReady() { root.previewSelected() }
    }
    background: GlassPanel {}
    contentItem: ColumnLayout {
        spacing: 8
        RowLayout {
            Label {
                Layout.fillWidth: true
                text: root.browser.path.split("/").pop() || ""
                textFormat: Text.PlainText; elide: Text.ElideMiddle
                font.bold: true; color: Theme.text
            }
            Tool { quiet: true; iconName: "close"; hint: Theme.t("关闭","Close","關閉"); onClicked: root.close() }
        }
        Field {
            id: search; objectName: "archiveSearch"; Layout.fillWidth: true
            placeholderText: Theme.t("搜索包内路径","Search archive paths","搜尋壓縮檔路徑")
            onTextChanged: root.browser.filter(text)
            onAccepted: { if (members.count > 0) { members.currentIndex = 0; members.forceActiveFocus() } }
        }
        Label {
            visible: root.browser.busy || !!root.browser.error || !members.count
            Layout.fillWidth: true; wrapMode: Text.WrapAnywhere; textFormat: Text.PlainText
            color: root.browser.error ? Theme.error : Theme.muted
            text: root.browser.error || (root.browser.busy ? Theme.t("正在读取…","Reading…","正在讀取…")
                : search.text ? Theme.t("没有匹配的条目","No matching entries","沒有符合的項目")
                : Theme.t("压缩包为空","Empty archive","壓縮檔為空"))
        }
        ListView {
            id: members; objectName: "archiveMemberList"
            Layout.fillWidth: true; Layout.fillHeight: true
            clip: true; reuseItems: true; enabled: !root.browser.busy
            model: root.browser.rows
            ScrollBar.vertical: ScrollBar {}
            Keys.onReturnPressed: if (currentItem && currentItem.enabled) currentItem.activate()
            Keys.onRightPressed: if (currentItem && currentItem.folder && !currentItem.unfolded) currentItem.activate()
            Keys.onLeftPressed: if (currentItem && currentItem.folder && currentItem.unfolded) currentItem.activate()
            delegate: ItemDelegate {
                id: row; required property string modelData; required property int index
                objectName: "archiveEntry"
                readonly property string kind: root.controller.fileKindForPath(modelData)
                readonly property bool folder: modelData.endsWith("/")
                readonly property string relativeName: folder ? modelData.slice(0, -1) : modelData
                readonly property bool searching: search.text.trim().length > 0
                readonly property int depth: searching ? 0 : relativeName.split("/").length - 1
                property bool unfolded: false
                function refreshExpanded(): void { unfolded = folder && root.browser.expanded(modelData) }
                onModelDataChanged: refreshExpanded()
                Component.onCompleted: refreshExpanded()
                Connections { target: root.browser; function onRowsChanged() { row.refreshExpanded() } }
                function activate(): void {
                    if (folder) {
                        const path = modelData
                        root.browser.toggleFolder(path)
                        members.currentIndex = root.browser.rows.indexOf(path)
                        members.forceActiveFocus()
                    } else root.browser.preview(modelData)
                }
                width: ListView.view.width; height: 38
                leftPadding: 6 + Math.min(depth, 12) * 14
                enabled: folder || ["image","video","model","animation","cache"].includes(kind)
                Accessible.name: modelData
                onClicked: activate()
                background: Rectangle {
                    radius: 5; color: row.hovered || (members.activeFocus && members.currentIndex === row.index) ? Theme.hover : "transparent"
                }
                contentItem: RowLayout {
                    Label { Layout.preferredWidth: 12; text: row.folder ? (row.unfolded ? "▾" : "▸") : ""; color: Theme.muted }
                    Item {
                        Layout.preferredWidth: 46; Layout.preferredHeight: 32
                        FileTypeIcon { anchors.centerIn: parent; visible: thumb.status !== Image.Ready; kind: row.kind; folder: row.folder; size: 18 }
                        Image {
                            id: thumb; objectName: "archiveThumbnail"
                            anchors.fill: parent; asynchronous: true; fillMode: Image.PreserveAspectFit
                            source: root.visible && row.visible && (row.kind === "image" || row.kind === "video")
                                    ? root.browser.thumbnailUrl(row.modelData) : ""
                        }
                    }
                    Label { Layout.fillWidth: true; text: row.searching ? row.modelData : row.relativeName.split("/").pop(); textFormat: Text.PlainText; elide: Text.ElideMiddle; color: row.enabled ? Theme.text : Theme.muted }
                }
                ToolTip.visible: hovered && truncatedLabelNeeded
                readonly property bool truncatedLabelNeeded: contentItem.implicitWidth > availableWidth
                ToolTip.text: modelData
            }
        }
    }
}
