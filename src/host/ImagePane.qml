pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs
import FormaView.Images

ColumnLayout {
    id: root; objectName: "imagePane"
    required property var controller
    readonly property var session: controller.image
    readonly property var mapping: session.info.mapping || ["", "", "", ""]
    readonly property bool fixedSample: session.samplePinned
    readonly property string primaryPath: controller.asset.path || ""
    property bool cropping: false
    property bool cropSubmitted: false
    property rect crop: Qt.rect(0, 0, 0, 0)
    readonly property int sourceWidth: session.info.dataWindow?.width || 0
    readonly property int sourceHeight: session.info.dataWindow?.height || 0
    readonly property string cropSource: JSON.stringify([primaryPath, session.requested, session.path,
                        session.selected, session.frame, session.info.sourceStamp])
    onCropSourceChanged: { cropping = false; cropSubmitted = false }
    function startCrop(): void {
        if (session.playing) session.togglePlay()
        view.fit()
        crop = Qt.rect(0, 0, sourceWidth, sourceHeight)
        cropSubmitted = false
        cropping = true
        view.forceActiveFocus()
    }
    function changeCrop(field: int, value: int): void {
        const x = field === 0 ? value : crop.x
        const y = field === 1 ? value : crop.y
        crop = Qt.rect(x, y, Math.min(field === 2 ? value : crop.width, sourceWidth - x),
                             Math.min(field === 3 ? value : crop.height, sourceHeight - y))
    }
    property bool loadingNotice: false
    Timer { id: loadingDelay; interval: 300; onTriggered: root.loadingNotice = root.session.busy }
    Connections {
        target: root.session
        function onExportChanged() {
            if (root.cropSubmitted && !root.session.exporting && !root.session.exportError) {
                root.cropSubmitted = false
                root.cropping = false
            }
        }
        function onChanged() {
            if (!root.session.busy) { loadingDelay.stop(); root.loadingNotice = false }
            else if (!loadingDelay.running && !root.loadingNotice) loadingDelay.start()
        }
    }
    Component.onCompleted: if (session.busy) loadingDelay.start()
    spacing: 4
    Flow {
        visible: !root.cropping
        Layout.fillWidth: true; Layout.preferredHeight: implicitHeight; Layout.margins: 8; spacing: 4
        Repeater {
            model: ["RGB" + KeyBindings.hint("rgb"), "R", "G", "B", "A"]
            Tool {
                required property string modelData
                required property int index
                objectName: "imageChannel" + index
                text: modelData; checked: enabled && root.session.display.channel === index - 1
                primary: checked
                enabled: index === 0 ? !!root.mapping[0] && !!root.mapping[1] && !!root.mapping[2] : !!root.mapping[index - 1]
                hint: enabled ? modelData : Theme.t("缺少源通道；可在检查区映射", "Source channel absent; map in Inspect", "缺少來源通道；可在檢查區映射")
                onClicked: { root.session.setting("channel", index - 1); view.forceActiveFocus() }
            }
        }
        Tool {
            text: Theme.t("Alpha 合成", "Composite alpha", "Alpha 合成")
            checkable: true; checked: root.session.display.composite
            enabled: root.session.display.channel === -1 && !!root.mapping[3] && root.session.display.alpha >= 2
            onClicked: root.session.setting("composite", checked)
        }
        Tool { text: Theme.t("适合", "Fit", "適合") + KeyBindings.hint("imageFit"); onClicked: view.fit() }
        Tool { text: "100%" + KeyBindings.hint("actual"); onClicked: view.actual() }
        Tool { text: Theme.t("平铺", "Tile", "平鋪") + KeyBindings.hint("tile"); checked: root.session.display.tiled; onClicked: root.session.setting("tiled", !checked) }
        ExposureSpinBox {
            objectName: "imageExposure"
            visible: root.session.channels.some(c => ["half", "float", "double"].includes(c.type))
            value: Math.round(root.session.display.exposure * 100)
            enabled: root.session.display.colour && root.session.display.channel < 0
            Accessible.name: Theme.t("曝光 EV · 仅显示", "Exposure EV · Display only", "曝光 EV · 僅顯示")
            ToolTip.visible: hovered; ToolTip.text: Accessible.name
            onValueModified: root.session.setting("exposure", realValue)
        }
        Tool {
            objectName: "imageCropButton"
            text: Theme.t("裁剪导出…", "Crop and export…", "裁剪匯出…")
            enabled: root.session.available && !root.session.busy && !root.session.error && !root.session.exporting
            onClicked: root.startCrop()
        }
        Tool {
            iconName: "more"; quiet: true; hint: Theme.t("更多", "More", "更多"); onClicked: more.open()
            AppPopupMenu {
                id: more; y: parent.height
                AppMenuItem { text: Theme.t("放大", "Zoom in", "放大"); onTriggered: view.zoomAt(1.25, view.width / 2, view.height / 2) }
                AppMenuItem { text: Theme.t("缩小", "Zoom out", "縮小"); onTriggered: view.zoomAt(.8, view.width / 2, view.height / 2) }
                AppMenuItem { text: Theme.t("向左平移", "Pan left", "向左平移"); onTriggered: view.pan = Qt.point(view.pan.x - 64, view.pan.y) }
                AppMenuItem { text: Theme.t("向右平移", "Pan right", "向右平移"); onTriggered: view.pan = Qt.point(view.pan.x + 64, view.pan.y) }
                AppMenuItem { text: Theme.t("向上平移", "Pan up", "向上平移"); onTriggered: view.pan = Qt.point(view.pan.x, view.pan.y - 64) }
                AppMenuItem { text: Theme.t("向下平移", "Pan down", "向下平移"); onTriggered: view.pan = Qt.point(view.pan.x, view.pan.y + 64) }
                AppMenuItem { text: Theme.t("使用 displayWindow", "Use displayWindow", "使用 displayWindow"); checkable: true; checked: root.session.display.displayWindow; onTriggered: { root.session.setting("displayWindow", checked); view.fit() } }
                AppPopupMenu {
                    title: Theme.t("透明合成背景", "Alpha composite background", "透明合成背景")
                    AppMenuItem { text: Theme.t("棋盘格", "Checkerboard", "棋盤格"); checkable: true; checked: root.session.display.background === 0; onTriggered: root.session.setting("background", 0) }
                    AppMenuItem { text: Theme.t("黑色", "Black", "黑色"); checkable: true; checked: root.session.display.background === 1; onTriggered: root.session.setting("background", 1) }
                    AppMenuItem { text: Theme.t("白色", "White", "白色"); checkable: true; checked: root.session.display.background === 2; onTriggered: root.session.setting("background", 2) }
                    AppMenuItem { text: Theme.t("中灰", "Mid grey", "中灰"); checkable: true; checked: root.session.display.background === 3; onTriggered: root.session.setting("background", 3) }
                }
            }
        }
    }
    Flow {
        visible: root.cropping
        Layout.fillWidth: true; Layout.preferredHeight: implicitHeight; Layout.margins: 8; spacing: 6
        Repeater {
            model: ["X", "Y", Theme.t("宽", "Width", "寬"), Theme.t("高", "Height", "高")]
            Row {
                required property int index
                required property string modelData
                spacing: 3
                Label { anchors.verticalCenter: parent.verticalCenter; text: parent.modelData; color: Theme.text }
                SpinBox {
                    objectName: "cropField" + parent.index
                    Accessible.name: parent.modelData
                    editable: true
                    from: parent.index < 2 ? 0 : 1
                    to: Math.max(from, [root.sourceWidth - 1, root.sourceHeight - 1,
                              root.sourceWidth - root.crop.x, root.sourceHeight - root.crop.y][parent.index])
                    value: [root.crop.x, root.crop.y, root.crop.width, root.crop.height][parent.index]
                    onValueModified: root.changeCrop(parent.index, value)
                }
            }
        }
        Tool {
            text: Theme.t("导出裁剪区域…", "Export selection…", "匯出裁剪區域…"); primary: true
            enabled: !root.session.exporting && !root.session.busy && !root.session.error
            onClicked: {
                cropPicker.currentFolder = root.controller.existingFolderUrl(root.controller.directory)
                cropPicker.present()
            }
        }
        Tool { text: Theme.t("取消", "Cancel", "取消"); onClicked: {
            if (root.cropSubmitted && root.session.exporting) root.session.cancelExport()
            root.cropping = false
        } }
    }
    Label {
        Layout.fillWidth: true; wrapMode: Text.Wrap; color: Theme.error
        visible: root.cropping && root.cropSubmitted && !!root.session.exportError
        text: root.session.exportError
    }
    Item {
        Layout.fillWidth: true; Layout.fillHeight: true
        ImageView {
            id: view; objectName: "imageViewport"; anchors.fill: parent; session: root.session; activeFocusOnTab: true
            Accessible.role: Accessible.Canvas
            Accessible.name: Theme.t("图片视口", "Image viewport", "影像視口")
            Keys.onPressed: event => {
                if (root.cropping) {
                    if (event.key === Qt.Key_Escape) { root.cropping = false; event.accepted = true }
                    return
                }
                const action = KeyBindings.action("image", event)
                if (event.isAutoRepeat || more.visible) return
                if (action === "imageFit") view.fit()
                else if (action === "actual") view.actual()
                else if (action === "tile") root.session.setting("tiled", !root.session.display.tiled)
                else if (action === "rgb") root.session.setting("channel", -1)
                else if (action === "R") root.session.setting("channel", 0)
                else if (action === "G") root.session.setting("channel", 1)
                else if (action === "B") root.session.setting("channel", 2)
                else if (action === "A") root.session.setting("channel", 3)
                else if (event.key === Qt.Key_Escape && root.fixedSample) root.session.setSamplePinned(false)
                else return
                event.accepted = true
            }
        }
        Rectangle { anchors.fill: parent; color: "transparent"; border.width: view.activeFocus ? 2 : 0; border.color: Theme.accent; Accessible.ignored: true }
        MouseArea {
            enabled: !root.cropping
            anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.LeftButton | Qt.MiddleButton
            property point start
            property point oldPan
            onPressed: mouse => { view.forceActiveFocus(); start = Qt.point(mouse.x, mouse.y); oldPan = view.pan }
            onClicked: mouse => {
                if (mouse.button === Qt.LeftButton) view.pinAt(mouse.x, mouse.y)
            }
            onPositionChanged: mouse => {
                if (pressedButtons & Qt.MiddleButton) view.pan = Qt.point(oldPan.x + mouse.x - start.x, oldPan.y + mouse.y - start.y)
                else if (!root.fixedSample) view.pick(mouse.x, mouse.y)
            }
            onWheel: wheel => { view.zoomAt(Math.pow(1.0015, wheel.angleDelta.y), wheel.x, wheel.y); wheel.accepted = true }
        }
        Item {
            id: cropLayer
            objectName: "imageCropLayer"; anchors.fill: parent; visible: root.cropping
            readonly property rect bounds: view.sourceRect
            Rectangle {
                x: cropLayer.bounds.x + root.crop.x * view.zoom
                y: cropLayer.bounds.y + root.crop.y * view.zoom
                width: root.crop.width * view.zoom
                height: root.crop.height * view.zoom
                color: "transparent"; border.width: 2; border.color: Theme.accent
                Rectangle { anchors.fill: parent; anchors.margins: 2; color: "transparent"; border.color: "#aa171717" }
            }
            MouseArea {
                anchors.fill: parent; cursorShape: Qt.CrossCursor
                property point first
                function sourcePoint(x: real, y: real): point {
                    return Qt.point(Math.max(0, Math.min(root.sourceWidth - 1, Math.floor((x - cropLayer.bounds.x) / view.zoom))),
                                    Math.max(0, Math.min(root.sourceHeight - 1, Math.floor((y - cropLayer.bounds.y) / view.zoom))))
                }
                function selectTo(p: point): void {
                    root.crop = Qt.rect(Math.min(first.x,p.x), Math.min(first.y,p.y),
                                        Math.abs(first.x-p.x)+1, Math.abs(first.y-p.y)+1)
                }
                onPressed: mouse => {
                    const b = cropLayer.bounds
                    if (mouse.x < b.x || mouse.x >= b.x+b.width || mouse.y < b.y || mouse.y >= b.y+b.height) {
                        mouse.accepted = false
                        return
                    }
                    view.forceActiveFocus()
                    first = sourcePoint(mouse.x, mouse.y)
                    selectTo(first)
                }
                onPositionChanged: mouse => { if (pressed) selectTo(sourcePoint(mouse.x, mouse.y)) }
            }
        }
        Rectangle {
            objectName: "imageLoadingNotice"
            anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 12
            visible: root.loadingNotice || !!root.session.error
            width: root.session.error ? Math.min(560, parent.width - 24) : Math.min(notice.implicitWidth + 24, parent.width - 24)
            height: notice.implicitHeight + 16
            color: Theme.panel; radius: Theme.radius; border.color: root.session.error ? Theme.error : Theme.line
            ColumnLayout {
                id: notice; x: 12; y: 8; width: parent.width - 24; spacing: 4
                ExplainedText { objectName: "imageErrorExplained"; Layout.fillWidth: true; kind: "error"; raw: root.session.error }
                Label {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere; color: root.session.error ? Theme.text : Theme.muted
                    text: root.session.error ? Theme.t("仍显示：", "Still showing: ", "仍顯示：") + root.session.path : Theme.t("正在加载…", "Loading…", "正在載入…")
                }
            }
        }
        Label { textFormat: Text.PlainText; anchors.centerIn: parent; width: parent.width - 40; visible: !!view.renderError; wrapMode: Text.WordWrap; color: Theme.error; text: Theme.t("图片无法在 GPU 上显示；源文件未更改。", "The GPU could not display this image; the source is unchanged.", "GPU 無法顯示此影像；來源檔案未變更。") + "\n" + view.renderError }
        Rectangle {
            visible: !root.cropping
            anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 10
            width: Math.min(parent.width - 20, hud.implicitWidth + 12); height: hud.implicitHeight + 8; color: "#dd222326"; radius: Theme.radius
            Label { textFormat: Text.PlainText; id: hud; x: 6; y: 4; width: parent.width - 12; color: Theme.text; wrapMode: Text.WordWrap; text: (view.pixelScale * 100).toFixed(1) + "% · " + (root.session.display.channel < 0 ? "RGB" : ["R", "G", "B", "A"][root.session.display.channel]) + (root.session.pixel.valid ? " · (" + root.session.pixel.x + ", " + root.session.pixel.y + ")" + (root.session.display.tiled ? " · tile (" + root.session.pixel.tileX + ", " + root.session.pixel.tileY + ")" : "") : "") + (root.fixedSample ? Theme.t(" · 固定取样", " · Pinned sample", " · 固定取樣") : "") }
        }
    }
    Rectangle {
        objectName: "gifTimeline"
        Layout.fillWidth: true
        Layout.preferredHeight: gifControls.implicitHeight + 12
        visible: root.session.animated && !root.cropping
        color: Theme.panel
        radius: Theme.radius
        ColumnLayout {
            id: gifControls
            anchors.fill: parent
            anchors.margins: 6
            spacing: 4
            RowLayout {
                Layout.fillWidth: true
                Tool { objectName: "gifPlay"; iconName: root.session.playing ? "animation-pause" : "animation-play"; quiet: true; hint: root.session.playing ? Theme.t("暂停", "Pause", "暫停") : Theme.t("播放", "Play", "播放"); onClicked: root.session.togglePlay() }
                Tool { objectName: "gifPrevious"; iconName: "animation-step-back"; quiet: true; hint: Theme.t("上一帧", "Previous frame", "上一幀"); onClicked: root.session.stepFrame(-1) }
                Tool { objectName: "gifNext"; iconName: "animation-step-forward"; quiet: true; hint: Theme.t("下一帧", "Next frame", "下一幀"); onClicked: root.session.stepFrame(1) }
                OptionCheck { objectName: "gifLoop"; text: Theme.t("循环", "Loop", "循環"); checked: root.session.loop; onToggled: root.session.setLoop(checked) }
                Label { Layout.fillWidth: true; color: Theme.muted; font.family: "Consolas"; text: Theme.t("帧 %1 / %2 · %3 ms", "Frame %1 / %2 · %3 ms", "幀 %1 / %2 · %3 ms").arg(root.session.frame + 1).arg(root.session.frameCount).arg(root.session.frameDelay) }
                Tool { objectName: "gifExportFrames"; text: Theme.t("导出逐帧 PNG…", "Export frame PNGs…", "匯出逐幀 PNG…"); enabled: !root.session.exporting; onClicked: gifFolder.present() }
            }
            Slider {
                objectName: "gifScrubber"
                Layout.fillWidth: true
                from: 0
                to: Math.max(0, root.session.frameCount - 1)
                stepSize: 1
                snapMode: Slider.SnapAlways
                value: root.session.frame
                onMoved: root.session.seekFrame(Math.round(value))
                Accessible.name: Theme.t("GIF 帧时间轴", "GIF frame timeline", "GIF 幀時間軸")
            }
            RowLayout {
                Layout.fillWidth: true
                visible: root.session.exporting || !!root.session.exportError
                ProgressBar { Layout.fillWidth: true; from: 0; to: root.session.frameCount; value: root.session.exportProgress; visible: root.session.exporting }
                Label { Layout.fillWidth: true; color: Theme.error; wrapMode: Text.Wrap; visible: !!root.session.exportError; text: root.session.exportError }
                Tool { visible: root.session.exporting; text: Theme.t("取消", "Cancel", "取消"); onClicked: root.session.cancelExport() }
            }
        }
    }
    SectionHeader { Layout.fillWidth: true; id: pixelToggle; objectName: "pixelToggle"; checkable: true; text: Theme.t("像素检查 · 原值 / 显示值", "Pixel inspection · Source / Display", "像素檢查 · 原值 / 顯示值") }
    // Keep this lightweight readout alive: a deferred inline Component can lose
    // its creation context during QML Preview updates and leave an empty panel.
    PixelPanel {
        Layout.fillWidth: true; Layout.fillHeight: false; Layout.preferredHeight: implicitHeight
        Layout.minimumHeight: 0; Layout.maximumHeight: Math.max(0, root.height * .35)
        visible: pixelToggle.checked
        controller: root.controller
    }
    FrostFileDialog {
        id: cropPicker; objectName: "imageCropPicker"
        parentWindow: root.Window.window
        title: Theme.t("导出裁剪后的贴图", "Export cropped texture", "匯出裁剪後的貼圖")
        fileMode: FileDialog.SaveFile
        readonly property bool floatSource: root.session.channels.some(c => ["half","float","uint32"].includes(c.type))
        readonly property string preferredFormat: root.session.info.format === "DDS" ? "DDS (*.dds)"
                                                 : floatSource ? "OpenEXR (*.exr)" : "PNG (*.png)"
        nameFilters: [preferredFormat, ...["PNG (*.png)", "DDS (*.dds)", "TIFF (*.tiff)", "OpenEXR (*.exr)"].filter(f => f !== preferredFormat)]
        defaultSuffix: selectedNameFilter.extensions[0] || (floatSource ? "exr" : "png")
        onAccepted: if (root.cropping) {
            root.cropSubmitted = true
            root.session.exportCrop(root.controller.localFile(selectedFile), root.crop)
        }
    }
    FrostFolderDialog {
        parentWindow: root.Window.window
        id: gifFolder
        title: Theme.t("选择逐帧 PNG 输出目录", "Choose frame PNG output folder", "選擇逐幀 PNG 輸出目錄")
        onAccepted: { gifDirectory.text = root.controller.localFile(selectedFolder); gifExportDialog.open() }
    }
    FrostDialog {
        id: gifExportDialog
        modal: true
        title: Theme.t("导出 GIF 逐帧 PNG", "Export GIF frame PNGs", "匯出 GIF 逐幀 PNG")
        footer: RowLayout {
            Tool { Layout.fillWidth: true; text: Theme.t("取消", "Cancel", "取消"); onClicked: gifExportDialog.reject() }
            Tool { Layout.fillWidth: true; primary: true; text: Theme.t("导出", "Export", "匯出"); enabled: gifPrefix.text.trim().length > 0 && (gifConflict.currentIndex !== 2 || gifOverwrite.checked); onClicked: gifExportDialog.accept() }
        }
        onAccepted: root.session.exportFrames(gifDirectory.text, gifPrefix.text, ["skip", "rename", "overwrite"][gifConflict.currentIndex])
        ColumnLayout {
            width: 420
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; text: Theme.t("每帧按合成后的完整画面无损写为 PNG，并保留透明度。源 GIF 不会被修改。", "Each fully composed frame is written losslessly as PNG with transparency. The source GIF is not modified.", "每幀依合成後的完整畫面無損寫為 PNG，並保留透明度。來源 GIF 不會被修改。") }
            TextField { id: gifDirectory; Layout.fillWidth: true; readOnly: true; Accessible.name: Theme.t("输出目录", "Output folder", "輸出目錄") }
            TextField { id: gifPrefix; Layout.fillWidth: true; text: "frame-"; placeholderText: Theme.t("文件名前缀", "File-name prefix", "檔名前綴") }
            Choice { id: gifConflict; Layout.fillWidth: true; labels: [Theme.t("跳过已有文件", "Skip existing files", "略過現有檔案"), Theme.t("自动重命名", "Rename new files", "自動重新命名"), Theme.t("覆盖已有文件", "Overwrite existing files", "覆寫現有檔案")] }
            OptionCheck { id: gifOverwrite; Layout.fillWidth: true; visible: gifConflict.currentIndex === 2; text: Theme.t("我确认覆盖上述目录内同名 PNG", "I confirm replacing same-name PNGs in this folder", "我確認覆寫上述目錄內同名 PNG") }
        }
        onOpened: gifOverwrite.checked = false
    }
}
