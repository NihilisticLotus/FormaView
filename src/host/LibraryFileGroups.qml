pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: root
    required property var controller
    required property string collection
    required property string search
    required property string selectedPath
    signal navigateFolder(string path)
    signal inspect(string path)
    signal contextRequested(string path, Item anchor, point position)
    property var groups: ({})
    readonly property var folders: [...new Set([...(groups.folder || []), ...controller.recent])]
    readonly property bool folderListFocused: folderList.activeFocus || folderMenu.visible
    property var selectedFolders: []
    property string folderAnchor: ""
    onFoldersChanged: {
        if (!selectedFolders.length && !folderAnchor) return
        const visiblePaths = new Set(folders)
        selectedFolders = selectedFolders.filter(path => visiblePaths.has(path))
        if (!visiblePaths.has(folderAnchor)) folderAnchor = ""
    }
    function selectFolder(path: string, modifiers: int): void {
        const add = !!(modifiers & Qt.ControlModifier)
        if ((modifiers & Qt.ShiftModifier) && folderAnchor) {
            const start = folders.indexOf(folderAnchor)
            const end = folders.indexOf(path)
            const range = folders.slice(Math.min(start, end), Math.max(start, end) + 1)
            selectedFolders = add ? [...new Set([...selectedFolders, ...range])] : range
        } else {
            folderAnchor = path
            if (add && selectedFolders.includes(path))
                selectedFolders = selectedFolders.filter(value => value !== path)
            else
                selectedFolders = add ? [...selectedFolders, path] : [path]
        }
        if (!(modifiers & (Qt.ControlModifier | Qt.ShiftModifier))) navigateFolder(path)
    }
    function showFolderMenu(path: string, row: Item, position: point): void {
        if (!selectedFolders.includes(path)) {
            selectedFolders = [path]
            folderAnchor = path
        }
        folderMenu.targets = selectedFolders.slice()
        const mapped = row.mapToItem(root, position.x, position.y)
        folderMenu.popup(root, mapped.x, mapped.y)
    }
    function refresh(): void {
        if (visible) groups = controller.libraryFileGroups(collection, search)
    }
    onVisibleChanged: if (visible) Qt.callLater(refresh)
    onCollectionChanged: Qt.callLater(refresh)
    onSearchChanged: Qt.callLater(refresh)
    Component.onCompleted: Qt.callLater(refresh)
    Connections { target: root.controller.files; function onModelReset() { Qt.callLater(root.refresh) } }
    Connections { target: root.controller; function onLibraryChanged() { Qt.callLater(root.refresh) } }
    spacing: 2

    component PathList: ListView {
        id: paths
        required property bool directories
        required property string icon
        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.minimumHeight: count > 0 ? 30 : 0
        Layout.preferredHeight: Math.min(count, 4) * 30
        Layout.maximumHeight: count * 30
        clip: true
        reuseItems: true
        ScrollBar.vertical: ScrollBar {}
        delegate: ItemDelegate {
            id: row
            required property string modelData
            objectName: paths.directories ? "libraryFolderRow" : ""
            readonly property bool selected: paths.directories ? root.selectedFolders.includes(modelData) : root.selectedPath === modelData
            width: paths.width; height: 30; leftPadding: 18; rightPadding: 8
            text: row.modelData.split("/").pop() || row.modelData
            Accessible.name: paths.directories ? modelData : text
            Accessible.selectable: paths.directories
            Accessible.selected: row.selected
            contentItem: RowLayout {
                spacing: 6
                FileTypeIcon { kind: paths.icon; folder: paths.directories; size: 20 }
                Label { Layout.fillWidth: true; text: row.text; elide: Text.ElideMiddle; color: Theme.text; font.pixelSize: Theme.compactText }
            }
            background: Rectangle { radius: Theme.radius; color: row.selected ? Theme.selection : row.visualFocus || row.hovered ? Theme.hover : "transparent" }
            ToolTip.visible: hovered; ToolTip.text: modelData
            onClicked: if (paths.directories) root.selectFolder(modelData, Qt.NoModifier); else root.inspect(modelData)
            MouseArea {
                anchors.fill: parent
                enabled: paths.directories
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onClicked: mouse => {
                    paths.forceActiveFocus(Qt.MouseFocusReason)
                    if (mouse.button === Qt.RightButton)
                        root.showFolderMenu(row.modelData, row, Qt.point(mouse.x, mouse.y))
                    else
                        root.selectFolder(row.modelData, mouse.modifiers)
                }
            }
            TapHandler {
                enabled: !paths.directories
                acceptedButtons: Qt.RightButton
                onTapped: eventPoint => root.contextRequested(row.modelData, row, eventPoint.position)
            }
        }
    }
    SectionHeader {
        id: folderHeader; objectName: "libraryFoldersHeader"; Layout.fillWidth: true; checked: true
        text: Theme.t("目录","Folders","目錄")
    }
    PathList {
        id: folderList; objectName: "libraryFolderList"
        visible: folderHeader.checked && count > 0; model: root.folders; directories: true; icon: "folder"
    }
    AppPopupMenu {
        id: folderMenu
        parent: root
        property var targets: []
        AppMenuItem {
            objectName: "removeListedFoldersItem"
            text: folderMenu.targets.length > 1
                ? Theme.t("从目录列表移除 %1 项", "Remove %1 entries from folder list", "從目錄清單移除 %1 項").arg(folderMenu.targets.length)
                : Theme.t("从目录列表移除", "Remove from folder list", "從目錄清單移除")
            onTriggered: root.controller.removeListedFolders(folderMenu.targets)
        }
    }
    SectionHeader {
        id: assetHeader; objectName: "libraryAssetsHeader"; Layout.fillWidth: true; checked: true
        text: Theme.t("素材列表","Asset list","素材列表")
    }
    Repeater {
        model: ["model","image","video","other"]
        ColumnLayout {
            id: group
            required property string modelData
            readonly property var paths: root.groups[modelData] || []
            visible: assetHeader.checked && paths.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: groupHeader.checked
            Layout.maximumHeight: groupHeader.implicitHeight + (groupHeader.checked ? paths.length * 30 + spacing : 0)
            spacing: 1
            SectionHeader {
                id: groupHeader; objectName: "libraryGroup-" + group.modelData
                Layout.fillWidth: true; leftPadding: 17; checked: true
                text: (group.modelData === "model" ? Theme.t("模型与动画","Models and animation","模型與動畫")
                    : group.modelData === "image" ? Theme.t("图片","Images","圖片")
                    : group.modelData === "video" ? Theme.t("视频","Videos","影片") : Theme.t("其他","Other","其他")) + "  " + group.paths.length
            }
            PathList {
                visible: groupHeader.checked; model: group.paths; directories: false
                icon: group.modelData
            }
        }
    }
    Item { Layout.fillHeight: true; Layout.preferredHeight: 0 }
}
