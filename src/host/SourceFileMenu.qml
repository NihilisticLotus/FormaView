import QtQuick
import QtQuick.Controls.Basic

AppPopupMenu {
    id: menu
    required property var controller
    property string targetPath: ""
    readonly property bool manageable: visible && controller.canManageSourceFile(targetPath)
    signal openRequested(string path)
    signal renameFileRequested(string path)
    property var targets: []
    signal trashFileRequested(var paths)

    function present(path: string, anchor: Item, position: point, paths: var): void {
        targets = paths.slice()
        targetPath = path
        const mapped = anchor.mapToItem(parent, position.x, position.y)
        popup(parent, mapped.x, mapped.y)
    }

    AppMenuItem { text: Theme.t("打开", "Open", "開啟"); onTriggered: menu.openRequested(menu.targetPath) }
    AppMenuItem { text: Theme.t("复制路径", "Copy path", "複製路徑"); onTriggered: menu.controller.copy(menu.targetPath) }
    AppMenuItem { text: Theme.t("打开所在位置", "Show location", "開啟所在位置"); onTriggered: menu.controller.reveal(menu.targetPath) }
    MenuSeparator {}
    AppMenuItem {
        objectName: "sourceMenuRename"
        text: Theme.t("重命名…", "Rename…", "重新命名…") + KeyBindings.hint("renameFile")
        enabled: menu.manageable && menu.targets.length === 1
        onTriggered: menu.renameFileRequested(menu.targetPath)
    }
    AppMenuItem {
        objectName: "sourceMenuTrash"
        text: Theme.t("移到回收站", "Move to Recycle Bin", "移至資源回收筒") + KeyBindings.hint("trashFile")
        enabled: menu.manageable
        onTriggered: menu.trashFileRequested(menu.targets)
    }
}
