import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

FrostDialog {
    id: root
    objectName: "sourceFileDialog"
    required property var controller
    property string sourcePath
    property bool renaming
    property string problem
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(460, parent.width - 24)
    modal: true
    focus: true
    padding: 16
    closePolicy: Popup.CloseOnEscape
    title: renaming ? Theme.t("重命名文件", "Rename file", "重新命名檔案")
                    : Theme.t("将文件移到回收站？", "Move file to Recycle Bin?", "將檔案移至資源回收筒？")

    function present(path: string, rename: bool): void {
        if (visible || !controller.canManageSourceFile(path)) return
        sourcePath = path
        renaming = rename
        problem = ""
        nameField.text = path.split("/").pop()
        open()
    }
    function applyChange(): void {
        problem = renaming ? controller.renameSourceFile(sourcePath, nameField.text)
                           : controller.trashSourceFile(sourcePath)
        if (!problem) accept()
    }
    onOpened: {
        if (renaming) {
            nameField.forceActiveFocus()
            const dot = nameField.text.lastIndexOf(".")
            nameField.select(0, dot > 0 ? dot : nameField.text.length)
        } else {
            cancelButton.forceActiveFocus()
        }
    }
    header: Label {
        text: root.title
        leftPadding: root.padding; topPadding: root.padding
        color: Theme.text; font.bold: true; font.pixelSize: Theme.bodyText
    }
    background: Rectangle { color: Theme.panel; radius: Theme.dialogRadius; border.color: Theme.glassEdge }
    contentItem: ColumnLayout {
        spacing: 12
        Label {
            Layout.fillWidth: true
            text: root.sourcePath; textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere
            color: Theme.muted
        }
        Field {
            id: nameField
            objectName: "sourceFileName"
            visible: root.renaming; Layout.fillWidth: true; form: true
            Accessible.name: Theme.t("新文件名", "New file name", "新檔名")
            onTextEdited: root.problem = ""
            onAccepted: if (applyButton.enabled) root.applyChange()
        }
        Label {
            objectName: "sourceFileProblem"
            Layout.fillWidth: true; visible: !!root.problem
            text: root.problem; textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere; color: Theme.error
        }
        RowLayout {
            Layout.alignment: Qt.AlignRight
            Tool {
                id: cancelButton
                objectName: "sourceFileCancel"; form: true
                text: Theme.t("取消", "Cancel", "取消"); onClicked: root.reject()
            }
            Tool {
                id: applyButton
                objectName: "sourceFileApply"; form: true; primary: true
                text: root.renaming ? Theme.t("重命名", "Rename", "重新命名") : Theme.t("移到回收站", "Move to Recycle Bin", "移至資源回收筒")
                enabled: !root.renaming || !!nameField.text.trim()
                onClicked: root.applyChange()
            }
        }
    }
}
