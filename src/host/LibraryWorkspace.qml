pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Dialogs

Item {
    id: root
    required property var controller
    property bool sidebarVisible: true
    property string collection: "directory"
    property string selectedPath: ""
    property var selectedPaths: []
    readonly property var selectedSet: new Set(selectedPaths)
    property string anchorPath: ""
    property bool selectedFolder: false
    property string selectedKind: ""
    property double selectedBytes: -1
    readonly property bool fileActionsBlocked: fileGroups.folderListFocused
    readonly property string fileActionPath: selectedPaths.length !== 1 || selectedFolder || fileGroups.folderListFocused ? "" : selectedPath
    signal trashFileRequested(var paths)
    signal renameFileRequested(string path)
    function thumbnailUrl(path: string, stamp: string): string {
        const encoded = String(Qt.btoa(Array.from(encodeURIComponent(path), c => c.charCodeAt(0))))
        return "image://thumb/" + encoded.replace(/\+/g,"-").replace(/\//g,"_").replace(/=/g,"") + "?" + stamp
    }
    function markCurrent(path: string, card): void {
        selectedPath = path
        if (card && card.path === path) {
            selectedFolder = card.folder
            selectedKind = card.kind
            selectedBytes = directoryView ? card.model.fileBytes : -1
        } else {
            const info = directoryView && path ? controller.files.details(path) : {}
            selectedFolder = !!info.folder
            selectedKind = info.kind || (path ? controller.fileKindForPath(path) : "")
            selectedBytes = info.bytes ?? -1
        }
    }
    function selectCard(card, modifiers = Qt.NoModifier): void {
        const path = card.path
        if (directoryView) {
            controller.select(card.index, modifiers, false)
            selectedPaths = (modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) ? controller.files.visibleSelection() : [path]
        } else {
            const add = !!(modifiers & Qt.ControlModifier)
            const anchor = filteredPaths.indexOf(anchorPath)
            if ((modifiers & Qt.ShiftModifier) && anchor >= 0) {
                const range = filteredPaths.slice(Math.min(anchor, card.index), Math.max(anchor, card.index) + 1)
                selectedPaths = add ? [...new Set([...selectedPaths, ...range])] : range
            } else {
                selectedPaths = add ? (selectedSet.has(path) ? selectedPaths.filter(p => p !== path) : [...selectedPaths, path]) : [path]
                anchorPath = path
            }
        }
        markCurrent(selectedSet.has(path) ? path : selectedPaths[selectedPaths.length - 1] || "", card)
    }
    function selectAllCards(): void {
        if (directoryView) controller.selectAll()
        selectedPaths = directoryView ? controller.files.visibleSelection() : filteredPaths.slice()
        const path = selectedSet.has(selectedPath) ? selectedPath : selectedPaths[0] || ""
        if (!anchorPath) anchorPath = path
        markCurrent(path, grid.currentItem)
    }
    function syncSelection(): void {
        if (directoryView) {
            selectedPaths = Array.from(controller.files.visibleSelection())
        } else {
            const available = new Set(filteredPaths)
            selectedPaths = selectedPaths.filter(path => available.has(path))
        }
        const path = selectedSet.has(selectedPath) ? selectedPath : selectedPaths[0] || ""
        markCurrent(path, grid.currentItem)
        if (path) grid.currentIndex = directoryView ? controller.files.indexOf(path) : filteredPaths.indexOf(path)
    }
    onFilteredPathsChanged: if (!directoryView) Qt.callLater(syncSelection)
    property string search: ""
    property bool listMode: false
    signal inspect(string path)
    signal chooseDirectory()
    readonly property bool directoryView: collection === "directory"
    readonly property string caption: directoryView ? Theme.t("目录", "Folder", "目錄") : collection === "added" ? Theme.t("已添加素材", "Added assets", "已加入素材") : Theme.t("收藏", "Favorites", "收藏")
    readonly property var paths: collection === "added" ? controller.addedAssets : controller.favoriteAssets
    readonly property var filteredPaths: paths.filter(path => root.basename(path).toLowerCase().includes(root.search.toLowerCase()))
    function basename(path: string): string { return path.replace(/\\/g, "/").split("/").pop() || path }
    function choose(key: string): void {
        collection = key
        selectedPaths = []
        anchorPath = ""
        markCurrent("", null)
        if (directoryView) syncSelection()
    }
    onVisibleChanged: if (visible && directoryView) Qt.callLater(syncSelection)
    function addressFocus(): void { choose("directory"); Qt.callLater(() => location.addressFocus()) }
    function openSelection(): void {
        if (!selectedPath) return
        if (selectedFolder) controller.navigate(selectedPath)
        else inspect(selectedPath)
    }
    Connections {
        target: root.controller.files
        function onModelReset() { if (root.directoryView) Qt.callLater(root.syncSelection) }
        function onRowsRemoved() { if (root.directoryView) Qt.callLater(root.syncSelection) }
    }
    Connections {
        target: root.controller
        function onSourceFileChanged(oldPath, newPath) {
            if (!root.selectedSet.has(oldPath)) return
            root.selectedPaths = root.selectedPaths.map(path => path === oldPath ? newPath : path).filter(path => !!path)
            if (root.anchorPath === oldPath) root.anchorPath = newPath
            if (root.selectedPath === oldPath) root.markCurrent(newPath || root.selectedPaths[0] || "", null)
        }
    }
    SourceFileMenu {
        id: context
        objectName: "librarySourceMenu"
        parent: root
        controller: root.controller
        onOpenRequested: path => root.inspect(path)
        onRenameFileRequested: path => root.renameFileRequested(path)
        onTrashFileRequested: path => root.trashFileRequested(path)
    }
    FrostFileDialog {
        parentWindow: root.Window.window
        id: addDialog
        fileMode: FileDialog.OpenFiles
        onAccepted: {
            root.controller.addLibraryFiles(selectedFiles)
            root.choose("added")
        }
    }
    component Surface: GlassPanel {}
    RowLayout {
        anchors.fill: parent; anchors.margins: 10; spacing: 10
        Surface {
            objectName: "libraryFileSidebar"; visible: root.sidebarVisible
            Layout.preferredWidth: root.width < 900 ? 156 : 205; Layout.fillHeight: true
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 12; spacing: 6
                Label { text: Theme.t("文件","Files","檔案"); color: Theme.text; font.bold: true; font.pixelSize: 16; Layout.bottomMargin: 10 }
                Repeater {
                    model: ["directory","added","favorites"]
                    Tool {
                        required property string modelData
                        objectName: "collection-" + modelData
                        Layout.fillWidth: true; quiet: !checked; checked: root.collection === modelData
                        iconName: modelData === "directory" ? "folder" : modelData === "added" ? "assets" : "save"
                        text: modelData === "directory" ? Theme.t("当前目录","Current folder","目前目錄") : modelData === "added" ? Theme.t("已添加素材","Added assets","已加入素材") : Theme.t("收藏","Favorites","收藏")
                        onClicked: root.choose(modelData)
                    }
                }
                Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: Theme.line; Layout.topMargin: 8; Layout.bottomMargin: 8 }
                LibraryFileGroups {
                    id: fileGroups
                    Layout.fillWidth: true; Layout.fillHeight: true
                    controller: root.controller; collection: root.collection; search: root.search; selectedPath: root.selectedPath
                    onNavigateFolder: path => { root.choose("directory"); root.controller.navigate(path) }
                    onInspect: path => root.inspect(path)
                    onContextRequested: (path, anchor, position) => {
                        if (!root.selectedSet.has(path)) {
                            const index = root.directoryView ? root.controller.files.indexOf(path) : -1
                            if (index >= 0) root.controller.select(index, Qt.NoModifier, false)
                            root.selectedPaths = [path]
                            root.anchorPath = path
                        }
                        root.markCurrent(path, null)
                        context.present(path, anchor, position, root.selectedPaths)
                    }
                }
                Tool { Layout.fillWidth: true; iconName: "folder"; text: Theme.t("打开目录…","Open folder…","開啟目錄…"); onClicked: root.chooseDirectory() }
                Tool { objectName: "libraryAddFiles"; Layout.fillWidth: true; iconName: "file"; text: Theme.t("添加素材…","Add files…","加入素材…"); onClicked: addDialog.present() }
            }
        }
        Surface {
            Layout.fillWidth: true; Layout.fillHeight: true
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 14; spacing: 10
                FolderNavigation { id: location; visible: root.directoryView; Layout.fillWidth: true; controller: root.controller }
                RowLayout {
                    Layout.fillWidth: true
                    Label { Layout.fillWidth: true; color: Theme.text; text: root.caption; font.bold: true; font.pixelSize: 18 }
                    Field {
                        id: searchBox; Layout.preferredWidth: Math.min(220, root.width * 0.21)
                        text: root.directoryView ? root.controller.query : root.search
                        placeholderText: Theme.t("搜索素材","Search assets","搜尋素材")
                        onTextEdited: { if (root.directoryView) root.controller.filter(text,root.controller.typeFilter,root.controller.sortOrder); else root.search=text }
                    }
                    Tool { iconName: "assets"; quiet: true; text: root.listMode ? Theme.t("网格","Grid","網格") : Theme.t("列表","List","清單"); onClicked: root.listMode = !root.listMode }
                }
                Label {
                    visible: !!root.controller.error; text: root.controller.error; color: Theme.error
                    Layout.fillWidth: true; wrapMode: Text.WrapAnywhere
                }
                GridView {
                    id: grid; objectName: "libraryGrid"; Layout.fillWidth: true; Layout.fillHeight: true
                    clip: true; activeFocusOnTab: true
                    cellWidth: root.listMode ? width : width / Math.max(1,Math.floor(width / 162))
                    cellHeight: root.listMode ? 48 : 154
                    model: !root.visible ? null : root.directoryView ? root.controller.files : root.filteredPaths
                    Keys.onPressed: event => {
                        if (event.matches(StandardKey.SelectAll)) {
                            root.selectAllCards()
                            event.accepted = true
                            return
                        }
                        event.accepted = false
                        const modifiers = event.modifiers
                        if ([Qt.Key_Left, Qt.Key_Right, Qt.Key_Up, Qt.Key_Down, Qt.Key_Home, Qt.Key_End].includes(event.key))
                            Qt.callLater(() => { if (grid.activeFocus && grid.currentItem) root.selectCard(grid.currentItem, modifiers) })
                    }
                    delegate: ItemDelegate {
                        id: card
                        // Qt supplies named roles for FileList and modelData for path collections.
                        required property var model
                        required property int index
                        readonly property string path: root.directoryView ? String(model.filePath || "") : String(root.filteredPaths[index] || "")
                        readonly property bool folder: root.directoryView && !!model.isDirectory
                        readonly property string name: root.basename(path)
                        readonly property string extension: folder ? "" : (name.includes(".") ? name.split(".").pop().toUpperCase() : "")
                        readonly property string kind: root.directoryView ? (model.fileKind || "") : root.controller.fileKindForPath(path)
                        readonly property bool imageFile: kind === "image"
                        objectName: "libraryCard"; width: grid.cellWidth-6; height: grid.cellHeight-6
                        Accessible.name: name; Accessible.description: card.path; text: name; padding: 8
                        ToolTip.visible: hovered || visualFocus
                        ToolTip.delay: 600
                        ToolTip.text: card.path
                        Accessible.selectable: true
                        Accessible.selected: root.selectedSet.has(path)
                        onClicked: { grid.currentIndex = index; root.selectCard(card) }
                        MouseArea {
                            anchors.fill: parent
                            acceptedButtons: Qt.LeftButton
                            onClicked: mouse => {
                                grid.currentIndex = card.index
                                card.forceActiveFocus(Qt.MouseFocusReason)
                                root.selectCard(card, mouse.modifiers)
                            }
                            onDoubleClicked: mouse => {
                                if (!(mouse.modifiers & (Qt.ControlModifier | Qt.ShiftModifier))) {
                                    root.selectCard(card)
                                    root.openSelection()
                                }
                            }
                        }
                        Keys.onReturnPressed: { root.selectCard(card); root.openSelection() }
                        TapHandler {
                            enabled: !card.folder
                            acceptedButtons: Qt.RightButton
                            onTapped: eventPoint => {
                                grid.currentIndex = card.index
                                card.forceActiveFocus(Qt.MouseFocusReason)
                                if (!root.selectedSet.has(card.path)) root.selectCard(card)
                                context.present(card.path, card, eventPoint.position, root.selectedPaths)
                            }
                        }
                        background: Rectangle { radius: 11; color: root.selectedSet.has(card.path) ? Theme.selection : card.hovered ? Theme.hover : "transparent"; border.color: card.visualFocus ? Theme.accent : "transparent" }
                        contentItem: ColumnLayout {
                            spacing: 6
                            Rectangle {
                                visible: !root.listMode; Layout.fillWidth: true; Layout.fillHeight: true; radius: 9; clip: true; color: Theme.thumbnail
                                FileTypeIcon { objectName: "libraryFallback"; anchors.centerIn: parent; visible: thumb.status !== Image.Ready; size: 64; kind: card.kind; folder: card.folder }
                                Image { id: thumb; anchors.fill: parent; fillMode: Image.PreserveAspectFit; asynchronous: true; sourceSize: Qt.size(240,180)
                                    objectName: "libraryThumbnail"
                                    source: !root.listMode && card.imageFile ? root.thumbnailUrl(card.path, (card.model.fileModified || 0) + "-" + (card.model.fileBytes || 0)) : ""

                                }
                            }
                            Label { visible: !root.listMode && !!card.extension; text: card.extension; color: Theme.muted; font.pixelSize: 10 }
                            RowLayout {
                                Layout.fillWidth: true
                                FileTypeIcon { objectName: "libraryTypeIcon"; visible: root.listMode; kind: card.kind; folder: card.folder; size: 24 }
                                Label { Layout.fillWidth: true; text: card.name; color: Theme.text; elide: Text.ElideMiddle; verticalAlignment: Text.AlignVCenter }
                            }
                        }
                    }
                    Keys.onReturnPressed: { if(currentItem) {root.selectCard(currentItem); root.openSelection()} }
                    ScrollBar.vertical: ScrollBar {}
                    ColumnLayout {
                        visible: grid.count === 0
                        anchors.centerIn: parent
                        spacing: 12
                        readonly property bool filtering: (root.directoryView ? root.controller.query : root.search).length > 0
                        AppIcon { Layout.alignment: Qt.AlignHCenter; name: root.directoryView ? "folder" : "assets"; size: 28 }
                        Label {
                            Layout.alignment: Qt.AlignHCenter; color: Theme.text; font.pixelSize: 16
                            text: root.directoryView && root.controller.busy ? Theme.t("正在读取…","Loading…","正在讀取…")
                                : parent.filtering ? Theme.t("暂无匹配素材","No matching assets","暫無符合素材")
                                : root.directoryView ? Theme.t("当前目录没有可浏览的素材","No assets in this folder","目前目錄沒有可瀏覽的素材")
                                : root.collection === "added" ? Theme.t("尚未添加素材","No assets added yet","尚未加入素材") : Theme.t("尚无收藏","No favorites yet","尚無收藏")
                        }
                        Tool {
                            visible: !parent.filtering && !(root.directoryView && root.controller.busy)
                            Layout.alignment: Qt.AlignHCenter
                            text: root.collection === "added" ? Theme.t("添加素材…","Add files…","加入素材…") : Theme.t("选择目录…","Choose folder…","選擇目錄…")
                            onClicked: if (root.collection === "added") addDialog.present(); else root.chooseDirectory()
                        }
                    }
                }
                RowLayout {
                    Layout.fillWidth: true
                    Label {
                        objectName: "librarySelectionSummary"; Layout.fillWidth: true; Layout.minimumWidth: 0
                        text: root.selectedPaths.length > 1 ? Theme.t("已选 %1 项", "%1 selected", "已選 %1 項").arg(root.selectedPaths.length) : !inspector.visible && root.selectedPath ? root.selectedPath : grid.count + Theme.t(" 个项目"," items"," 個項目")
                        color: Theme.muted; elide: Text.ElideMiddle
                    }
                    Tool { objectName: "libraryFavorite"; enabled: root.selectedPaths.length === 1 && !root.selectedFolder; checked: root.controller.favoriteAssets.includes(root.selectedPath); text: checked ? Theme.t("取消收藏","Unfavorite","取消收藏") : Theme.t("收藏","Favorite","收藏"); onClicked: root.controller.toggleFavorite(root.selectedPath) }
                    Tool { visible: root.collection === "added"; enabled: root.selectedPaths.length > 0; text: Theme.t("移出列表","Remove","移出清單"); onClicked: { for (const path of root.selectedPaths.slice()) root.controller.removeLibraryFile(path) } }
                    Tool { objectName: "libraryInspect"; primary: true; enabled: root.selectedPaths.length === 1; text: root.selectedFolder ? Theme.t("打开目录","Open folder","開啟目錄") : Theme.t("打开检查","Inspect","開啟檢查"); onClicked: root.openSelection() }
                }
            }
        }
        Surface {
            id: inspector; visible: root.width >= 1080; Layout.preferredWidth: 238; Layout.fillHeight: true
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 18; spacing: 14
                Label { text: Theme.t("检查器","Inspector","檢查器"); font.bold: true; font.pixelSize: 16; color: Theme.text }
                Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: Theme.line }
                Rectangle {
                    visible: !!root.selectedPath && root.selectedKind === "image"
                    Layout.fillWidth: true; implicitHeight: 138; radius: 10; color: Theme.thumbnail; clip: true
                    Image { anchors.fill: parent; asynchronous: true; fillMode: Image.PreserveAspectFit; sourceSize: Qt.size(320,220)
                        source: parent.visible ? root.thumbnailUrl(root.selectedPath, String(root.selectedBytes)) : "" }
                }
                Label { visible: !!root.selectedPath && root.selectedBytes >= 0 && !root.selectedFolder
                    text: Qt.locale().formattedDataSize(root.selectedBytes); color: Theme.muted }
                Label { text: root.selectedPath ? root.basename(root.selectedPath) : root.caption; Layout.fillWidth: true; wrapMode: Text.WrapAnywhere; color: Theme.text; font.bold: true }
                Label { text: root.selectedPath || (root.directoryView ? root.controller.directory : ""); Layout.fillWidth: true; wrapMode: Text.WrapAnywhere; color: Theme.muted }
                Item { Layout.fillHeight: true }
            }
        }
    }
}
