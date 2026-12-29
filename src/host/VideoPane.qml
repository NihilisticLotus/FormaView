pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Dialogs
import QtCore
import FormaView.Video 1.0

FocusScope {
    id: root
    objectName: "videoPlayerPane"
    property string source
    property var playlistController
    signal openVideo(string path)
    signal trashFileRequested(var paths)
    signal openAdjacent(int direction)
    signal closeVideo()
    readonly property alias player: video
    readonly property alias playlistPanel: playlist
    readonly property var stateMap: video.status
    function chapterName(entry, index): string {
        return String(entry.title ?? "").trim() || Theme.t("章节 %1", "Chapter %1", "章節 %1").arg(index + 1)
    }
    readonly property real position: Number(stateMap["visible-time"] ?? stateMap["time-pos"] ?? 0)
    readonly property real duration: Number(stateMap.duration || 0)
    readonly property real speed: Number(stateMap.speed || 1)
    readonly property bool paused: !!stateMap.pause
    readonly property string playbackMode: video.repeatCurrent ? "repeat-one"
        : VideoPreferences.loopPlaylist ? "repeat-list"
        : VideoPreferences.autoPlayNext ? "sequential" : "stop-at-end"
    function cyclePlaybackMode() {
        const current = playbackMode
        video.setOption("loop-file", current === "repeat-list" ? "inf" : "no")
        VideoPreferences.loopPlaylist = current === "sequential"
        VideoPreferences.autoPlayNext = current !== "repeat-list"
        focusPlayback()
    }
    property real a: -1
    property real b: -1
    property string notice: ""
    property string mode: "normal"
    property string modeBeforeHdr: "normal"
    property var savedWindow
    property var hdrHost
    property var host
    property bool infoShown: false
    property bool controlsShown: true
    readonly property bool playlistVisible: mode === "normal" && prefs.playlistOpen && width >= 700
    readonly property var audioTracks: video.tracks.filter(t => t.type === "audio")
    readonly property int audioIndex: audioTracks.findIndex(t => t.selected) + 1
    readonly property var audioLabels: [qsTr("关闭音轨")].concat(audioTracks.map(t =>
        [t.id, t.title, t.lang, t.codec, t["demux-channel-count"] ? qsTr("%1 声道").arg(t["demux-channel-count"]) : ""]
            .filter(v => v).join(" · ")))
    function chooseAudio(index) {
        if (index >= 0 && index <= audioTracks.length)
            video.setOption("aid", index === 0 ? "no" : audioTracks[index - 1].id)
    }
    readonly property bool canSwitchControls: mode === "normal" || mode === "full"
    readonly property bool simple: prefs.simpleControls && canSwitchControls
    function toggleControlsLayout() {
        if (!canSwitchControls) return
        prefs.simpleControls = !prefs.simpleControls
        focusPlayback()
    }
    readonly property var subtitles: video.tracks.filter(t => t.type === "sub")
    readonly property int subtitleIndex: stateMap["sub-visibility"] === false ? 0 : subtitles.findIndex(t => t.selected) + 1
    readonly property var subtitleLabels: [qsTr("关闭字幕")].concat(subtitles.map(t => {
        const name = t.title || t.lang || qsTr("字幕")
        const language = t.title && t.lang && t.lang !== t.title ? " · " + t.lang : ""
        return t.id + "  " + name + language + (t.external ? qsTr("（外挂）") : "")
    }))
    function chooseSubtitle(index) {
        if (index > 0 && index <= subtitles.length)
            video.setOption("sid", subtitles[index - 1].id)
        video.setOption("sub-visibility", index > 0 ? "yes" : "no")
    }
    function format(t) {
        const ms = Math.max(0, Math.round(t * 1000));
        return Math.floor(ms / 3600000) + ":" + String(Math.floor(ms / 60000) % 60).padStart(2, "0") + ":" + String(Math.floor(ms / 1000) % 60).padStart(2, "0") + "." + String(ms % 1000).padStart(3, "0");
    }
    function rate(delta) {
        video.setOption("speed", Math.max(0.1, Math.min(8, Math.round((speed + delta) * 10) / 10)));
    }
    function revealControls() {
        controlsShown = true
        hideTimer.restart()
    }
    Component.onCompleted: revealControls()
    function focusPlayback() {
        surface.forceActiveFocus()
    }
    function textOrPopupFocused(): bool {
        const overlay = surface.Overlay.overlay
        for (let item = surface.Window.window?.activeFocusItem; item; item = item.parent) {
            if (item === overlay || item instanceof TextInput || item instanceof TextEdit)
                return true
        }
        return false
    }
    function setEndpoint(point, seconds) {
        const minimum = 0.001
        if (point === "A")
            a = Math.max(0, Math.min(b >= 0 ? b - minimum : duration, seconds))
        else if (a >= 0 && a + minimum <= duration)
            b = Math.max(a + minimum, Math.min(duration, seconds))
        if (b > a && a >= 0)
            video.loop(a, b)
    }
    function volume(delta) {
        video.setOption("volume", Math.min(100, Math.max(0, Number(stateMap.volume ?? 100) + delta)));
    }
    function shot() {
        video.screenshot(prefs.directory, prefs.captions);
    }
    function showNotice(s) {
        notice = s;
        messageTimer.restart();
    }
    function clearSegment() {
        video.clearLoop()
        a = -1
        b = -1
    }
    function markA() {
        video.clearLoop();
        a = position;
        b = -1;
    }
    function markB() {
        if (a >= 0 && position > a) {
            b = position;
            video.loop(a, b);
        } else
            showNotice(qsTr("请先在较早位置设置 A"));
    }
    function changeMode(next) {
        setWindowMode(next, true)
    }
    function setWindowMode(next, showControls) {
        if (mode === next)
            next = "normal";
        const w = host || root.Window.window;
        if (!w)
            return;
        if (mode === "hdr") {
            mode = modeBeforeHdr;
            video.leaveHdr();
            if (next === mode) {
                focusPlayback();
                return;
            }
        }
        if (next === "hdr") {
            const output = video.prepareHdrWindow();
            if (!output)
                return;
            host = w;
            hdrHost = output;
            modeBeforeHdr = mode;
            mode = "hdr";
            hdrHost.showFullScreen();
            hdrHost.requestActivate();
            focusPlayback();
            return;
        }
        if (mode !== "normal") {
            if (mode === "mini") {
                prefs.miniWidth = w.width;
                prefs.miniHeight = w.height;
                prefs.miniX = w.x;
                prefs.miniY = w.y;
            }
            w.minimumWidth = savedWindow.minW;
            w.minimumHeight = savedWindow.minH;
            w.showNormal();
            // Leave fullscreen before reapplying the main window's frame
            // hints, otherwise the platform can restore the borderless style.
            w.flags = savedWindow.flags;
            if (!video.restoreWindowPlacement(w, savedWindow.placement)) {
                w.x = savedWindow.x;
                w.y = savedWindow.y;
                w.width = savedWindow.width;
                w.height = savedWindow.height;
                if (savedWindow.maximized)
                    w.showMaximized();
            }
            mode = "normal";
            if (next === "normal") {
                // The expanded native title bar is recreated when the frame
                // flags return. Activate the playback window after that turn.
                Qt.callLater(() => {
                    if (root.mode === "normal" && w.visible)
                        w.requestActivate();
                });
            }
        }
        if (next !== "normal") {
            host = w;
            savedWindow = ({
                    flags: w.flags,
                    minW: w.minimumWidth,
                    minH: w.minimumHeight,
                    placement: video.windowPlacement(w),
                    x: w.x,
                    y: w.y,
                    width: w.width,
                    height: w.height,
                    maximized: w.visibility === Window.Maximized
                });
            mode = next;
            if (next === "full") {
                // The main window expands its client area into the native
                // title bar. Fullscreen must cover the monitor without those
                // non-client frame margins.
                w.flags = Qt.Window | Qt.FramelessWindowHint;
                w.showFullScreen();
                w.raise();
                w.requestActivate();
            } else {
                w.showNormal();
                w.flags = w.flags | Qt.WindowStaysOnTopHint;
                w.minimumWidth = 320;
                w.minimumHeight = 180;
                w.width = prefs.miniWidth;
                w.height = prefs.miniHeight;
                if (Qt.application.screens.some(s => prefs.miniX >= s.virtualX && prefs.miniX < s.virtualX + s.width && prefs.miniY >= s.virtualY && prefs.miniY < s.virtualY + s.height)) {
                    w.x = prefs.miniX;
                    w.y = prefs.miniY;
                }
                w.show();
            }
        }
        if (showControls) revealControls();
        surface.forceActiveFocus();
    }
    function subtitleDrop(urls) {
        if (urls.length !== 1 || !/\.(srt|ass|ssa|vtt)$/i.test(String(urls[0])))
            return false;
        video.addSubtitle(urls[0]);
        return true;
    }
    onSourceChanged: {
        if (source) Qt.callLater(() => {
            if (root?.visible) {
                if (!playlist.listFocused) root.focusPlayback()
                root.revealControls()
            }
        })
        a = -1;
        b = -1;
        notice = "";
    }
    Component.onDestruction: {
        if (mode === "hdr") {
            const previousMode = modeBeforeHdr
            mode = previousMode
            if (hdrHost) hdrHost.hide()
            if (previousMode !== "normal") changeMode("normal")
        } else if (mode !== "normal") {
            changeMode("normal")
        }
    }
    Connections {
        target:root.hdrHost||null
        function onClosing(close){if(root.mode==="hdr"){close.accepted=false;root.changeMode("normal")}}
        function onScreenChanged(){if(root.mode==="hdr")root.changeMode("normal")}
    }
    Settings {
        id: prefs
        category: "Video"
        property url directory
        property bool captions: true
        property int miniX: -32768
        property int miniY: -32768
        property int miniWidth: 720
        property int miniHeight: 440
        property bool playlistOpen: true
        property bool simpleControls: false
    }
    component LayoutToggle: Tool {
        objectName: "videoLayoutToggle"
        quiet: true
        text: root.simple ? qsTr("标准") : qsTr("简易")
        hint: (root.simple ? qsTr("切换到标准界面") : qsTr("切换到简易界面")) + KeyBindings.hint("simpleControls")
        onClicked: root.toggleControlsLayout()
    }
    component PlaybackModeButton: Tool {
        objectName: "videoPlaybackModeButton"
        quiet: true
        iconName: "playback-" + root.playbackMode
        readonly property string modeName: root.playbackMode === "repeat-one"
            ? Theme.t("单文件循环", "Repeat one", "單檔循環") : root.playbackMode === "repeat-list"
            ? Theme.t("列表循环", "Repeat playlist", "清單循環") : root.playbackMode === "sequential"
            ? Theme.t("顺序播放", "Sequential playback", "順序播放") : Theme.t("播完停止", "Stop at end", "播完停止")
        hint: Theme.t("播放模式：%1（点击切换）", "Playback mode: %1 (click to switch)", "播放模式：%1（點擊切換）").arg(modeName)
        onClicked: root.cyclePlaybackMode()
    }
    component ShotButton: Tool {
        objectName: "videoShotButton"
        quiet: true
        iconName: "save"
        hint: qsTr("截图") + KeyBindings.hint("shot")
        onClicked: root.shot()
    }
    component MuteButton: Tool {
        objectName: "videoMuteButton"
        quiet: true
        iconName: root.stateMap.mute || root.stateMap.volume === 0 ? "volume-muted" : "volume"
        hint: (root.stateMap.mute ? qsTr("取消静音") : qsTr("静音")) + KeyBindings.hint("mute")
        onClicked: video.setOption("mute", root.stateMap.mute ? "no" : "yes")
    }
    component PlayerVolume: Slider {
        id: controlVolume
        objectName: "videoVolume"
        Accessible.name: qsTr("音量")
        from: 0
        to: 100
        stepSize: 1
        value: root.stateMap.volume ?? 100
        onMoved: {
            video.setOption("volume", Math.round(value))
            if (!pressed) volumeHintTimer.restart()
            root.revealControls()
        }
        Timer { id: volumeHintTimer; interval: 600 }
        Label {
            objectName: "videoVolumeHint"
            parent: controlVolume.handle
            visible: controlVolume.pressed || volumeHintTimer.running
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: root.simple ? undefined : parent.top
            anchors.bottomMargin: 5
            anchors.verticalCenter: root.simple ? parent.verticalCenter : undefined
            z: 1
            text: Math.round(controlVolume.value) + "%"
            color: "#fafafa"
            leftPadding: 7
            rightPadding: 7
            topPadding: 2
            bottomPadding: 2
            background: Rectangle { color: "#ec25272c"; border.color: "#62767a82"; radius: 5 }
        }
        background: Rectangle {
            x: controlVolume.leftPadding
            y: controlVolume.height / 2 - 2
            width: controlVolume.availableWidth
            height: 4
            radius: 2
            color: "#77777f"
            Rectangle { width: parent.width * controlVolume.visualPosition; height: parent.height; radius: 2; color: "#ffa764" }
        }
        handle: Rectangle {
            x: controlVolume.leftPadding + controlVolume.availableWidth * controlVolume.visualPosition - width / 2
            y: controlVolume.height / 2 - height / 2
            implicitWidth: 12
            implicitHeight: 12
            radius: 6
            color: "#ffad67"
            border.color: controlVolume.visualFocus ? "white" : "transparent"
        }
    }
    function alignPlayerMenu(popup) {
        const right = popup.trigger.mapToItem(popup.dock, popup.trigger.width, 0).x
        popup.x = Math.max(0, Math.min(right - popup.width, popup.dock.width - popup.width))
    }
    component PlaybackMenuSurface: Rectangle {
        radius: 14
        border.color: "#52ffffff"
        gradient: Gradient {
            GradientStop { position: 0; color: "#ef303239" }
            GradientStop { position: 1; color: "#ed191a20" }
        }
    }
    component PlaybackMenu: Menu {
        id: popup
        required property Item trigger
        required property Item dock
        property int menuWidth: 206
        parent: dock
        popupType: Popup.Item
        width: Math.min(menuWidth, dock.width)
        height: Math.min(implicitHeight, Math.max(80, dock.y - 16))
        onAboutToShow: root.alignPlayerMenu(popup)
        Connections {
            target: popup.dock
            function onWidthChanged() {
                if (popup.visible) Qt.callLater(root.alignPlayerMenu, popup)
            }
        }
        y: -height - 6
        padding: 6
        rightPadding: padding + menuBar.gutter
        contentItem: ListView {
            id: menuList
            objectName: "videoOptionsList"
            implicitHeight: contentHeight
            model: popup.contentModel
            currentIndex: popup.currentIndex
            interactive: contentHeight > height
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: AppScrollBar {
                id: menuBar
                objectName: "videoMenuScrollBar"
                parent: menuList.parent
                x: menuList.x + menuList.width
                y: menuList.y
                height: menuList.height
                darkSurface: true
            }
        }
        background: PlaybackMenuSurface {}
    }
    component PlaybackMenuItem: MenuItem {
        id: entry
        implicitHeight: 32
        height: visible ? implicitHeight : 0
        leftPadding: 12
        rightPadding: 12
        contentItem: Text {
            text: entry.text
            color: entry.enabled ? "#f5f5f7" : "#96969c"
            font.pixelSize: Theme.compactText
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
        background: Rectangle {
            radius: 8
            color: entry.down ? "#43ffffff" : entry.highlighted ? "#2affffff" : "transparent"
            border.color: entry.visualFocus ? "#ffad67" : "transparent"
        }
    }
    Timer {
        id: messageTimer
        interval: 2800
        onTriggered: root.notice = ""
    }
    Timer {
        id: hideTimer
        interval: root.mode === "normal" ? 1200 : 850
        onTriggered: {
            if (!bar.interacting && bar.activeFocus)
                root.focusPlayback()
            root.controlsShown = false
        }
    }
    VideoPlaylist {
        id: playlist
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        width: root.playlistVisible ? Math.max(220, Math.min(300, root.width * 0.21)) : 0
        visible: root.playlistVisible
        controller: root.playlistController
        currentPath: root.source
        currentDuration: root.duration > 0 ? root.format(root.duration).slice(0, -4) : ""
        onTrashRequested: path => root.trashFileRequested(path)
        onOpenVideo: path => {
            if (path !== root.source)
                root.openVideo(path)
            else if (root.paused)
                video.togglePause()
        }
        onCollapse: {
            prefs.playlistOpen = false
            root.focusPlayback()
        }
    }
    Rectangle {
        id: surface
        layer.enabled: root.mode !== "normal" && (settings.visible || jump.visible || subDialog.visible || clipDialog.visible || folder.visible)
        layer.effect: FrostEffect {}
        objectName: "videoViewport"
        parent: root.mode==="hdr" ? (root.hdrHost ? root.hdrHost.contentItem : root) : root.mode === "normal" ? root : (root.host ? root.host.contentItem : root)
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: root.mode === "normal" ? playlist.left : parent.right
        clip: true
        z: root.mode === "normal" ? 0 : 10000
        color: "#101114"
        focus: true
        Keys.onEscapePressed: event => {
            if (root.mode === "normal") { event.accepted = false; return }
            root.changeMode("normal")
            event.accepted = true
        }
        VideoSession {
            id: video
            objectName: "videoSession"
            source: root.source
            onLoopRangeChanged: (first, last) => { root.a = first; root.b = last }
            onPlaybackFinished: {
                if (!root.visible || !(VideoPreferences.autoPlayNext || VideoPreferences.loopPlaylist)
                    || video.repeatCurrent || (root.a >= 0 && root.b > root.a))
                    return
                const next = root.playlistController?.nextVideoAfterPlayback(video.source, VideoPreferences.loopPlaylist)
                if (next === video.source && next) video.togglePause()
                else if (next) root.openVideo(next)
            }
            playbackBindings: {
                const bindings = KeyBindings.mapping("video")
                if (!root.canSwitchControls) delete bindings[KeyBindings.binding("simpleControls")]
                if (!video.chapters.length) {
                    delete bindings[KeyBindings.binding("prevChapter")]
                    delete bindings[KeyBindings.binding("nextChapter")]
                }
                if (playlist.listFocused) {
                    for (const key of ["Up", "Down", "PgUp", "PgDown", "Del", "Return", "Enter"]) delete bindings[key]
                }
                if (KeyBindings.binding("info") === "Tab" && ((root.mode === "normal" && !surface.activeFocus) || bar.keyboardFocus))
                    delete bindings[KeyBindings.binding("info")]
                return bindings
            }
            onShortcutPressed: action => {
                switch (action) {
                case "play": video.togglePause(); return
                case "info": root.infoShown = !root.infoShown; return
                case "jump": jump.open(); return
                case "volumeUp": root.volume(5); break
                case "volumeDown": root.volume(-5); break
                case "seekBack": video.seek(-VideoPreferences.backward, true); break
                case "seekForward": video.seek(VideoPreferences.forward, true); break
                case "prevChapter": video.seekChapter(-1, true); return
                case "nextChapter": video.seekChapter(1, true); return
                case "prevFrame": video.step(false); return
                case "nextFrame": video.step(true); return
                case "slower": root.rate(-0.1); break
                case "faster": root.rate(0.1); break
                case "normalSpeed": video.setOption("speed", 1); break
                case "shot": root.shot(); break
                case "mute": video.setOption("mute", root.stateMap.mute ? "no" : "yes"); return
                case "captions": video.toggleSubtitles(); return
                case "full": root.setWindowMode(root.mode === "normal" ? "full" : "normal", !root.paused); return
                case "simpleControls": root.toggleControlsLayout(); return
                case "mini": root.setWindowMode("mini", !root.paused); return
                case "prevVideo": root.openAdjacent(-1); return
                case "nextVideo": root.openAdjacent(1); return
                case "playSettings": settings.open(); return
                case "loadSub": subDialog.present(); return
                case "markA": root.markA(); break
                case "markB": root.markB(); break
                case "clearAB": root.clearSegment(); break
                }
                if (!root.paused) root.revealControls()
            }
            playbackKeysEnabled: surface.visible && surface.enabled && !root.textOrPopupFocused()
                                  && !(surface.Window.window?.frostDepth > 0)
                                  && !more.visible && !rates.visible && !subtitleMenu.visible && !audioMenu.visible && !settings.visible && !playlist.menuOpen
                                  && !jump.visible && !folder.visible && !subDialog.visible && !clipDialog.visible
            onSourceChanged: {
                if (root.mode === "hdr") {
                    Qt.callLater(() => {
                        if (root && root.mode === "hdr") {
                            root.mode = root.modeBeforeHdr
                            root.changeMode("normal")
                        }
                    })
                }
            }
            anchors.fill: parent
            anchors.bottomMargin: root.canSwitchControls ? bar.height + bar.inset : 0
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: Math.max(18, parent.height * 0.09, !root.canSwitchControls && bar.visible ? bar.height + 22 : 0)
                width: parent.width * 0.9
                text: root.stateMap["review-caption"] || ""
                visible: text.length > 0
                textFormat: Text.PlainText
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                color: "white"
                style: Text.Outline
                styleColor: "black"
                font.pixelSize: Math.max(16, parent.height / 24)
            }
            onClipExportFinished: (path, start, end, error) => {
                if (error.length) root.showNotice(qsTr("片段导出失败：") + error)
                else root.showNotice(qsTr("已导出 %1–%2 秒：%3").arg(start.toFixed(3)).arg(end.toFixed(3)).arg(path))
            }
            onScreenshotSaved: path => root.showNotice(qsTr("截图已保存至 ") + path)
        }
        HoverHandler {
            blocking: false
            property point lastPosition: Qt.point(-1, -1)
            onPointChanged: {
                const p = point.position
                if (hovered && (p.x !== lastPosition.x || p.y !== lastPosition.y)) {
                    lastPosition = Qt.point(p.x, p.y)
                    root.revealControls()
                }
            }
            onHoveredChanged: {
                if (hovered) root.revealControls()
                else lastPosition = Qt.point(-1, -1)
            }
        }
        MouseArea {
            id: videoClicks
            anchors.fill: video
            acceptedButtons: root.canSwitchControls ? Qt.LeftButton | Qt.RightButton : Qt.LeftButton
            property bool pausedBeforeClick: false
            property string clickedSource
            onClicked: mouse => {
                if (mouse.button === Qt.RightButton) {
                    videoFileMenu.targetPath = root.source
                    videoFileMenu.popup(videoClicks, mouse.x, mouse.y)
                    return
                }
                pausedBeforeClick = root.paused
                clickedSource = root.source
                root.focusPlayback()
                video.togglePause()
            }
            onDoubleClicked: mouse => {
                if (mouse.button !== Qt.LeftButton) return
                // The first release has already toggled playback.
                if (clickedSource === root.source)
                    video.setOption("pause", pausedBeforeClick ? "yes" : "no")
                root.changeMode("full")
            }
        }
        AppPopupMenu {
            id: videoFileMenu
            objectName: "videoFileMenu"
            property string targetPath
            AppMenuItem {
                text: Theme.t("打开所在位置", "Show location", "開啟所在位置")
                onTriggered: if (root.playlistController) root.playlistController.reveal(videoFileMenu.targetPath)
            }
            AppMenuItem {
                objectName: "videoTrashFile"
                text: Theme.t("移到回收站", "Move to Recycle Bin", "移至資源回收筒") + KeyBindings.hint("trashFile")
                enabled: videoFileMenu.visible && !!root.playlistController && root.playlistController.canManageSourceFile(videoFileMenu.targetPath)
                onTriggered: root.trashFileRequested(videoFileMenu.targetPath)
            }
        }
        Label {
            anchors.centerIn: video
            visible: !!video.error || !!root.notice
            text: root.notice || video.error
            color: "white"
            padding: 10
            background: Rectangle {
                color: "#cf202329"
                radius: 6
            }
        }
        Tool {
            objectName: "expandVideoPlaylist"
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 12
            visible: root.mode === "normal" && !root.playlistVisible && root.width >= 700
            iconName: "files-open"
            hint: qsTr("展开播放列表")
            onClicked: {
                prefs.playlistOpen = true
                root.focusPlayback()
            }
        }
        Tool {
            objectName: "returnFromVideoMini"
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 8
            anchors.topMargin: 37
            visible: root.mode === "mini"
            iconName: "restore"
            hint: qsTr("返回主窗")
            onClicked: root.changeMode("normal")
        }
        Loader {
            id: infoLoader
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.margins: Math.min(16, surface.width * 0.03)
            active: root.infoShown && surface.visible
            width: Math.min(540, surface.width - 2 * anchors.leftMargin)
            height: Math.max(0, Math.min(item ? item.implicitHeight : 0,
                        (bar.visible ? bar.y : surface.height) - 2 * anchors.topMargin))
            sourceComponent: PlaybackInfo {
                player: video
                fileName: root.source.split(/[\\/]/).pop()
                formatTime: root.format
            }
        }
        FocusScope {
            id: bar
            objectName: "videoGlassControls"
            readonly property real inset: root.simple ? 0 : Math.min(16, surface.width * 0.03)
            readonly property bool compact: width < 640
            readonly property bool narrowMini: root.mode === "mini" && width < 860
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: inset
            height: root.simple ? Math.max(timeline.implicitHeight, Theme.controlHeight) + 4
                                : rows.implicitHeight + (compact ? 14 : 22)
            readonly property bool interacting: dockBackground.pressed || timeline.interacting || volumeSlider.pressed || simpleVolume.pressed || more.visible || rates.visible || subtitleMenu.visible || audioMenu.visible
            readonly property bool keyboardFocus: activeFocus && !!surface.Window.window?.activeFocusItem?.visualFocus
            onInteractingChanged: if (!interacting) root.revealControls()
            visible: root.controlsShown || interacting
            Loader {
                anchors.fill: parent
                active: bar.visible && !root.simple && root.mode !== "hdr" && !!root.stateMap["video-params"] && !video.error
                sourceComponent: VideoControlGlass {
                    frame: video
                    panelOrigin: Qt.point(bar.x, Math.min(bar.y, video.height - bar.height))
                }
            }
            Rectangle {
                anchors.fill: parent
                radius: root.simple ? 0 : 22
                color: root.simple ? Theme.panel : "#e5292b32"
                border.color: root.simple ? "transparent" : "#7a7d83"
                visible: root.simple || root.mode === "hdr" || !root.stateMap["video-params"] || !!video.error
            }
            MouseArea {
                id: dockBackground
                anchors.fill: parent
                onPressed: root.revealControls()
            }
            GridLayout {
                id: rows
                columns: root.simple ? 11 : 1
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: bar.compact ? 8 : 16
                anchors.rightMargin: bar.compact ? 8 : 16
                rowSpacing: bar.compact ? 2 : 5
                columnSpacing: 4
                Tool {
                    visible: root.simple
                    quiet: true
                    hint: qsTr("播放 / 暂停")
                    iconName: root.paused ? "animation-play" : "animation-pause"
                    onClicked: { video.togglePause(); root.focusPlayback() }
                }
                VideoTimeline {
                    id: timeline
                    Layout.fillWidth: true
                    duration: root.duration
                    position: root.position
                    pointA: root.a
                    pointB: root.b
                    chapters: video.chapters
                    chapterAt: seconds => video.chapterAt(seconds)
                    chapterName: (entry, index) => root.chapterName(entry, index)
                    formatTime: seconds => root.format(seconds)
                    onSeekRequested: seconds => video.seek(seconds, false)
                    onEndpointMoved: (point, seconds) => root.setEndpoint(point, seconds)
                }
                Item {
                    id: actions
                    visible: !root.simple
                    Layout.fillWidth: true
                    implicitHeight: bar.compact ? 33 : 44
                    Label {
                        id: timeLabel
                        objectName: "videoTimeReadout"
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(0, leftActions.x - 6)
                        elide: Text.ElideRight
                        font.family: "Consolas"
                        color: Theme.text
                        text: (root.paused && !bar.compact ? root.format(timeline.shownPosition) :
                            root.format(timeline.shownPosition).slice(0, -4)) + (bar.compact ? "" : " / " + root.format(root.duration).slice(0, -4))
                    }
                    RowLayout {
                        id: transport
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: bar.compact ? 0 : 6
                        Tool {
                            visible: !bar.compact
                            quiet: true
                            iconName: root.paused ? "animation-step-back" : "return"
                            hint: root.paused ? qsTr("上一帧") + KeyBindings.hint("prevFrame") : qsTr("回退 %1 秒").arg(VideoPreferences.backward)
                            onClicked: root.paused ? video.step(false) : video.seek(-VideoPreferences.backward, true)
                        }
                        Tool {
                            objectName: "videoPlayToggle"
                            quiet: true
                            Layout.preferredWidth: bar.compact ? 38 : 46
                            Layout.preferredHeight: bar.compact ? 32 : 40
                            contentItem: Item {
                                AppIcon {
                                    anchors.centerIn: parent
                                    name: root.paused ? "animation-play" : "animation-pause"
                                    size: 20
                                }
                            }
                            hint: qsTr("播放 / 暂停") + KeyBindings.hint("play")
                            background: Rectangle {
                                radius: 11
                                color: parent.down ? "#60ffffff" : parent.hovered ? "#50ffffff" : "#37ffffff"
                                border.color: parent.visualFocus ? Theme.accent : "#8cd4d4d8"
                            }
                            onClicked: { video.togglePause(); root.focusPlayback() }
                        }
                        Tool {
                            visible: !bar.compact
                            quiet: true
                            iconName: root.paused ? "animation-step-forward" : "return"
                            iconRotation: root.paused ? 0 : 180
                            hint: root.paused ? qsTr("下一帧") + KeyBindings.hint("nextFrame") : qsTr("快进 %1 秒").arg(VideoPreferences.forward)
                            onClicked: root.paused ? video.step(true) : video.seek(VideoPreferences.forward, true)
                        }
                    }
                    RowLayout {
                        id: leftActions
                        anchors.right: transport.left; anchors.rightMargin: bar.compact ? 2 : 10
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 2
                        LayoutToggle { visible: root.canSwitchControls }
                        PlaybackModeButton {}
                        ShotButton { visible: root.canSwitchControls || (root.paused && !bar.compact) }
                    }
                    RowLayout {
                        id: rightControls
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: bar.compact || bar.narrowMini ? 0 : 4
                        Tool {
                            objectName: "videoMiniButton"
                            quiet: true
                            iconName: "picture-in-picture"
                            checked: root.mode === "mini"
                            hint: (root.mode === "mini" ? qsTr("返回主窗") : qsTr("置顶小窗")) + KeyBindings.hint("mini")
                            onClicked: root.changeMode("mini")
                        }
                        MuteButton { visible: bar.width >= 360 }
                        PlayerVolume {
                            id: volumeSlider
                            visible: bar.width >= 970 || (bar.narrowMini && bar.width >= 440 && bar.width < 780)
                            Layout.preferredWidth: bar.narrowMini ? (bar.compact || bar.width >= 690 ? 52 : 40) : 72
                        }
                        Tool {
                            id: audioButton
                            objectName: "videoAudioTrackButton"
                            visible: bar.width >= 780
                            enabled: root.audioTracks.length > 0
                            quiet: true
                            text: qsTr("音轨")
                            hint: qsTr("选择音轨")
                            onClicked: audioMenu.open()
                        }
                        Tool {
                            quiet: true
                            visible: !bar.compact
                            text: "CC"
                            leftPadding: bar.narrowMini ? 7 : 12
                            hint: qsTr("显示 / 隐藏字幕") + KeyBindings.hint("captions")
                            checkable: true
                            enabled: root.subtitles.length > 0
                            checked: root.subtitleIndex > 0
                            onClicked: video.toggleSubtitles()
                        }
                        Tool {
                            id: subtitleButton
                            objectName: "videoSubtitleTrackButton"
                            quiet: true
                            visible: bar.width >= 780
                            enabled: root.subtitles.length > 0
                            iconName: "collapse"
                            hint: qsTr("选择字幕轨道")
                            onClicked: subtitleMenu.open()
                        }
                        Tool {
                            quiet: true
                            visible: !bar.compact
                            id: rateButton
                            objectName: "videoRateButton"
                            text: root.speed.toFixed(1) + "×"
                            leftPadding: bar.narrowMini ? 7 : 12
                            hint: qsTr("播放速度")
                            onClicked: rates.open()
                            Popup {
                                id: rates
                                objectName: "videoRateMenu"
                                readonly property Item dock: bar
                                readonly property Item trigger: rateButton
                                parent: dock
                                popupType: Popup.Item
                                focus: true
                                padding: 6
                                width: Math.min(146, dock.width)
                                y: -height - 6
                                onAboutToShow: root.alignPlayerMenu(rates)
                                onOpened: faster.forceActiveFocus()
                                Connections {
                                    target: bar
                                    function onWidthChanged() {
                                        if (rates.visible) root.alignPlayerMenu(rates)
                                    }
                                }
                                background: PlaybackMenuSurface {}
                                contentItem: Column {
                                    PlaybackMenuItem {
                                        id: faster
                                        width: parent.width
                                        text: qsTr("加 0.1×")
                                        highlighted: hovered
                                        KeyNavigation.down: slower
                                        onTriggered: root.rate(0.1)
                                    }
                                    PlaybackMenuItem {
                                        id: slower
                                        width: parent.width
                                        text: qsTr("减 0.1×")
                                        highlighted: hovered
                                        KeyNavigation.down: normalRate
                                        onTriggered: root.rate(-0.1)
                                    }
                                    PlaybackMenuItem {
                                        id: normalRate
                                        width: parent.width
                                        text: "1.0×"
                                        highlighted: hovered
                                        onTriggered: { video.setOption("speed", 1); rates.close() }
                                    }
                                }
                            }
                        }
                        Tool {
                            id: menuButton
                            objectName: "videoMenuButton"
                            quiet: true
                            iconName: "more"
                            hint: qsTr("播放选项")
                            onClicked: more.open()
                        }
                        Tool {
                            objectName: "videoFullscreenButton"
                            quiet: true
                            iconName: root.mode === "normal" ? "fullscreen" : "restore"
                            hint: qsTr("全屏 / 返回") + KeyBindings.hint("full")
                            onClicked: root.changeMode(root.mode === "normal" ? "full" : "normal")
                        }
                    }
                }
                Label {
                    visible: root.simple && bar.width >= 680
                    text: root.format(timeline.shownPosition).slice(0, -4) + " / " + root.format(root.duration).slice(0, -4)
                    color: Theme.text
                }
                Tool {
                    id: simpleAudio
                    objectName: "videoSimpleAudioButton"
                    visible: root.simple && bar.width >= 420
                    enabled: root.audioTracks.length > 0
                    text: qsTr("音轨")
                    hint: qsTr("选择音轨")
                    quiet: true
                    onClicked: audioMenu.open()
                }
                Tool {
                    id: simpleSub
                    visible: root.simple && bar.width >= 420
                    enabled: root.subtitles.length > 0
                    text: "CC"
                    hint: qsTr("选择字幕轨道")
                    quiet: true
                    onClicked: subtitleMenu.open()
                }
                ShotButton { visible: root.simple }
                PlaybackModeButton { visible: root.simple }
                MuteButton { visible: root.simple }
                PlayerVolume {
                    id: simpleVolume
                    visible: root.simple
                    Layout.preferredWidth: bar.width >= 540 ? 72 : 48
                }
                LayoutToggle { visible: root.simple }
                Tool {
                    id: simpleMore
                    objectName: "videoSimpleMenuButton"
                    visible: root.simple
                    quiet: true
                    iconName: "more"
                    hint: qsTr("播放选项")
                    onClicked: more.open()
                }
            }
        }
        component TrackMenu: Popup {
            id: trackMenu
            required property Item dock
            required property Item trigger
            required property var labels
            required property var tracks
            readonly property bool searchable: tracks.length >= 8
            readonly property var matches: {
                const words = search.text.trim().toLowerCase().split(/\s+/).filter(Boolean)
                return labels.map((label, index) => {
                    const track = tracks[index - 1]
                    const description = [label, track?.codec, track?.lang, track?.title].join(" ").toLowerCase()
                    return words.every(word => description.includes(word)) ? index : -1
                }).filter(index => index >= 0)
            }
            required property int selectedIndex
            required property string rowPrefix
            signal chosen(int index)
            parent: dock
            popupType: Popup.Item
            focus: true
            padding: 6
            width: Math.min(300, dock.width)
            height: Math.min(320, Math.max(80, dock.y - 16),
                             2 * padding + (searchable ? search.implicitHeight + 6 : 0) + 32 * Math.max(1, matches.length))
            y: -height - 6
            background: PlaybackMenuSurface {}
            onAboutToShow: root.alignPlayerMenu(trackMenu)
            Connections {
                target: trackMenu.dock
                function onWidthChanged() {
                    if (trackMenu.visible) Qt.callLater(root.alignPlayerMenu, trackMenu)
                }
            }
            function chooseRow(row) {
                if (row < 0 || row >= matches.length) return
                chosen(matches[row])
                close()
            }
            onOpened: {
                list.currentIndex = matches.indexOf(selectedIndex)
                if (list.currentIndex >= 0) list.positionViewAtIndex(list.currentIndex, ListView.Contain)
                if (searchable) search.forceActiveFocus()
                else list.forceActiveFocus()
            }
            onClosed: search.clear()
            contentItem: ColumnLayout {
                spacing: 6
                Label {
                    objectName: trackMenu.rowPrefix + "NoMatches"
                    Layout.fillHeight: true
                    Layout.leftMargin: 8
                    verticalAlignment: Text.AlignTop
                    visible: !trackMenu.matches.length
                    color: "#b7bac4"
                    text: Theme.t("没有匹配的轨道", "No matching tracks", "沒有相符的軌道")
                }
                ListView {
                    id: list
                    objectName: trackMenu.rowPrefix + "List"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    visible: count > 0
                    clip: true
                    model: trackMenu.matches
                    keyNavigationEnabled: true
                    boundsBehavior: Flickable.StopAtBounds
                    Keys.onReturnPressed: trackMenu.chooseRow(currentIndex)
                    Keys.onEnterPressed: trackMenu.chooseRow(currentIndex)
                    Keys.onDownPressed: event => {
                        if (currentIndex === count - 1 && trackMenu.searchable) search.forceActiveFocus()
                        else event.accepted = false
                    }
                    ScrollBar.vertical: AppScrollBar { id: trackBar; objectName: trackMenu.rowPrefix + "ScrollBar"; darkSurface: true }
                    delegate: PlaybackMenuItem {
                        required property int modelData
                        required property int index
                        width: Math.max(0, list.width - trackBar.gutter)
                        objectName: trackMenu.rowPrefix + modelData
                        text: (modelData === trackMenu.selectedIndex ? "✓   " : "     ") + trackMenu.labels[modelData]
                        Accessible.name: trackMenu.labels[modelData]
                        Accessible.checkable: true
                        Accessible.checked: modelData === trackMenu.selectedIndex
                        highlighted: hovered || (list.activeFocus && ListView.isCurrentItem)
                        focusPolicy: Qt.NoFocus
                        onClicked: trackMenu.chooseRow(index)
                    }
                }
                Field {
                    id: search
                    objectName: trackMenu.rowPrefix + "Search"
                    visible: trackMenu.searchable
                    Layout.fillWidth: true
                    placeholderText: Theme.t("搜索语言、轨道名或编码", "Search language, track or codec", "搜尋語言、軌道名稱或編碼")
                    Accessible.name: placeholderText
                    function focusResult(row) {
                        if (!list.count) return
                        list.currentIndex = row
                        list.forceActiveFocus()
                    }
                    onAccepted: {
                        if (text.trim().length) trackMenu.chooseRow(0)
                        else trackMenu.close()
                    }
                    Keys.onDownPressed: focusResult(0)
                    Keys.onUpPressed: focusResult(list.count - 1)
                }
            }
        }
        TrackMenu {
            id: subtitleMenu
            dock: bar
            trigger: root.simple ? (simpleSub.visible ? simpleSub : simpleMore) : subtitleButton.visible ? subtitleButton : menuButton
            tracks: root.subtitles
            labels: root.subtitleLabels
            selectedIndex: root.subtitleIndex
            rowPrefix: "videoSubtitleRow"
            onChosen: index => root.chooseSubtitle(index)
        }
        TrackMenu {
            id: audioMenu
            dock: bar
            trigger: root.simple ? (simpleAudio.visible ? simpleAudio : simpleMore) : audioButton.visible ? audioButton : menuButton
            tracks: root.audioTracks
            labels: root.audioLabels
            selectedIndex: root.audioIndex
            rowPrefix: "videoAudioRow"
            onChosen: index => root.chooseAudio(index)
        }
        PlaybackMenu {
            id: more
            PlaybackMenuItem {
                objectName: "videoSimpleModeAction"
                visible: root.canSwitchControls
                text: (root.simple ? qsTr("返回标准界面") : qsTr("简易界面")) + KeyBindings.hint("simpleControls")
                onTriggered: root.toggleControlsLayout()
            }
            PlaybackMenuItem {
                text: qsTr("播放信息") + KeyBindings.hint("info")
                checkable: true
                checked: root.infoShown
                onTriggered: { root.infoShown = !root.infoShown; root.focusPlayback() }
            }
            PlaybackMenuItem {text:qsTr("HDR10 全屏输出");visible:["pq","hlg"].includes(root.stateMap["video-params"]?.gamma);onTriggered:root.changeMode("hdr")}
            PlaybackMenuItem{text:qsTr("跳转到时间…") + KeyBindings.hint("jump");onTriggered:jump.open()}
            dock: bar
            trigger: root.simple ? simpleMore : menuButton
            PlaybackMenuItem {
                text: qsTr("选择音轨…")
                enabled: root.audioTracks.length > 0
                onTriggered: Qt.callLater(() => audioMenu.open())
            }
            PlaybackMenuItem {
                text: qsTr("截图") + KeyBindings.hint("shot")
                onTriggered: root.shot()
            }
            PlaybackMenuItem {
                text: qsTr("选择字幕轨道…")
                enabled: root.subtitles.length > 0
                onTriggered: Qt.callLater(() => subtitleMenu.open())
            }
            PlaybackMenuItem {
                text: qsTr("外挂字幕…") + KeyBindings.hint("loadSub")
                onTriggered: subDialog.present()
            }
            PlaybackMenuItem {
                text: qsTr("设 A  ·  ") + (root.a >= 0 ? root.format(root.a) : "—") + KeyBindings.hint("markA")
                onTriggered: root.markA()
            }
            PlaybackMenuItem {
                text: qsTr("设 B  ·  ") + (root.b >= 0 ? root.format(root.b) : "—") + KeyBindings.hint("markB")
                onTriggered: root.markB()
            }
            PlaybackMenuItem {
                objectName: "videoExportClipAction"
                text: video.clipExporting ? qsTr("正在导出片段…") : qsTr("无损导出 A–B 片段…")
                enabled: video.clipExportAvailable && !video.clipExporting && root.a >= 0 && root.b > root.a
                onTriggered: clipDialog.choose(false, false)
            }
            PlaybackMenuItem {
                objectName: "videoExportPreciseClipAction"
                text: qsTr("精确裁剪 · 无损 MKV…")
                enabled: video.clipExportAvailable && !video.clipExporting && root.a >= 0 && root.b > root.a
                onTriggered: clipDialog.choose(true, false)
            }
            PlaybackMenuItem {
                objectName: "videoExportCompactClipAction"
                text: qsTr("精确裁剪 · 紧凑 MP4…")
                enabled: video.clipExportAvailable && !video.clipExporting && root.a >= 0 && root.b > root.a
                onTriggered: clipDialog.choose(true, true)
            }
            PlaybackMenuItem {
                text: qsTr("清除片段循环") + KeyBindings.hint("clearAB")
                enabled: root.a >= 0
                onTriggered: root.clearSegment()
            }
            PlaybackMenuItem {
                text: (root.mode === "mini" ? qsTr("返回主窗") : qsTr("置顶小窗")) + KeyBindings.hint("mini")
                onTriggered: root.changeMode("mini")
            }
            PlaybackMenuItem {
                text: qsTr("上一个视频") + KeyBindings.hint("prevVideo")
                onTriggered: root.openAdjacent(-1)
            }
            PlaybackMenuItem {
                text: qsTr("下一个视频") + KeyBindings.hint("nextVideo")
                onTriggered: root.openAdjacent(1)
            }
            PlaybackMenuItem {
                text: qsTr("播放设置…") + KeyBindings.hint("playSettings")
                onTriggered: settings.open()
            }
            PlaybackMenuItem {
                visible: root.mode === "normal"
                text: qsTr("关闭当前文件")
                onTriggered: root.closeVideo()
            }
        }
        FrostDialog {
            id: settings
            objectName: "videoPlaybackSettings"
            title: qsTr("播放设置")
            anchors.centerIn: parent
            modal: true
            width: Math.min(480, surface.width - 24)
            height: Math.min(600, surface.height - 24)
            padding: 20
            background: GlassPanel { color: Theme.light ? "#e5ebf0" : "#283948"; border.color: Theme.line }
            header: Label {
                text: settings.title; color: Theme.text; font.pixelSize: Theme.formHeading; font.bold: true
                leftPadding: 20; topPadding: 16; bottomPadding: 8
            }
            footer: RowLayout {
                Item { Layout.fillWidth: true }
                Tool {
                    Layout.rightMargin: 18; Layout.bottomMargin: 14
                    text: Theme.t("关闭", "Close", "關閉"); onClicked: settings.close()
                }
            }
            contentItem: AppScrollView {
                id: videoSettingsScroll
                ColumnLayout {
                    width: videoSettingsScroll.availableWidth
                    Choice {
                        visible: count > 0
                        Layout.fillWidth: true
                        model: video.chapters.map((c, i) => root.chapterName(c, i))
                        currentIndex: settings.visible && video.chapters.length ? video.chapterAt(root.position) : -1
                        onActivated: i => video.seekChapter(i)
                    }
                    Label {
                        text: qsTr("音轨")
                    }
                    Choice {
                        Layout.fillWidth: true
                        labels: root.audioLabels
                        enabled: root.audioTracks.length > 0
                        currentIndex: root.audioIndex
                        onActivated: i => root.chooseAudio(i)
                    }
                    RowLayout {
                        Label { text: Theme.t("音频延迟（毫秒）", "Audio delay (ms)", "音訊延遲（毫秒）") }
                        NumberField {
                            objectName: "videoAudioDelay"
                            enabled: root.audioTracks.length > 0
                            from: -60000
                            to: 60000
                            stepSize: 50
                            editable: true
                            value: Math.round(Number(root.stateMap["audio-delay"] || 0) * 1000)
                            onValueModified: video.setOption("audio-delay", value / 1000)
                        }
                    }
                    Label {
                        text: qsTr("字幕")
                    }
                    Choice {
                        Layout.fillWidth: true
                        enabled: root.subtitles.length > 0
                        labels: root.subtitleLabels
                        currentIndex: root.subtitleIndex
                        onActivated: i => root.chooseSubtitle(i)
                    }
                    RowLayout {
                        Label {
                            text: qsTr("字幕延迟（毫秒）")
                        }
                        NumberField {
                            from: -60000
                            to: 60000
                            stepSize: 100
                            editable: true
                            value: Math.round(Number(root.stateMap["sub-delay"] || 0) * 1000)
                            onValueModified: video.setOption("sub-delay", value / 1000)
                        }
                    }
                    RowLayout {
                        Label {
                            text: qsTr("回退 / 快进（秒）")
                        }
                        NumberField {
                            from: 1
                            to: 600
                            value: VideoPreferences.backward
                            onValueModified: VideoPreferences.backward = value
                        }
                        NumberField {
                            from: 1
                            to: 600
                            value: VideoPreferences.forward
                            onValueModified: VideoPreferences.forward = value
                        }
                    }
                    OptionCheck {
                        text: qsTr("截图包含字幕")
                        checked: prefs.captions
                        onToggled: prefs.captions = checked
                    }
                    Tool {
                        text: qsTr("选择截图目录…")
                        onClicked: folder.present()
                    }
                    OptionCheck {
                        objectName: "videoAutoPlayNext"
                        text: Theme.t("自动播放下一个视频", "Autoplay next video", "自動播放下一部影片")
                        enabled: !VideoPreferences.loopPlaylist
                        checked: VideoPreferences.autoPlayNext || VideoPreferences.loopPlaylist
                        onToggled: VideoPreferences.autoPlayNext = checked
                    }
                    OptionCheck {
                        objectName: "videoLoopPlaylist"
                        text: Theme.t("列表循环（末项播完回到首项）", "Repeat playlist (last to first)", "清單循環（末項播完回到首項）")
                        checked: VideoPreferences.loopPlaylist
                        onToggled: VideoPreferences.loopPlaylist = checked
                    }
                    OptionCheck {
                        text: qsTr("单文件循环")
                        checked: video.repeatCurrent
                        onToggled: video.setOption("loop-file", checked ? "inf" : "no")
                    }
                    OptionCheck {
                        text: qsTr("原始大小")
                        onToggled: video.setOption("video-unscaled", checked ? "yes" : "no")
                    }
                    Repeater {
                        id: filterRows
                        model: [["brightness", qsTr("亮度")], ["contrast", qsTr("对比度")], ["saturation", qsTr("饱和度")], ["sharpen", qsTr("锐化")]]
                        RowLayout {
                            required property var modelData
                            function reset() { adjust.value = 0; video.setOption(modelData[0], 0) }
                            Label {
                                text: modelData[1]
                            }
                            Slider {
                                id: adjust
                                from: modelData[0] === "sharpen" ? 0 : -100
                                to: modelData[0] === "sharpen" ? 2 : 100
                                value: 0
                                onMoved: video.setOption(modelData[0], value)
                            }
                            Tool {
                                text: "↺"
                                onClicked: {
                                    adjust.value = 0;
                                    video.setOption(modelData[0], 0);
                                }
                            }
                        }
                    }
                    OptionCheck {
                        id: grayscale
                        text: qsTr("灰度")
                        onToggled: video.setOption("saturation", checked ? -100 : 0)
                    }
                    Tool {
                        text: qsTr("重置全部滤镜")
                        onClicked: {
                            grayscale.checked = false
                            for (let i=0; i<filterRows.count; ++i) filterRows.itemAt(i).reset()
                        }
                    }
                    OptionCheck {
                        text: qsTr("HDMI 杜比直通")
                        onToggled: video.setOption("audio-spdif", checked ? "ac3,eac3,truehd" : "")
                    }
                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        text: qsTr("视频 ") + (root.stateMap["video-params"]?.gamma || "—") + (root.stateMap["hdr-output"]?" → HDR10/PQ · ":" → SDR · ") + (root.stateMap["hwdec-current"] || "—") + "\n" + qsTr("音频 ") + (root.stateMap["audio-codec-name"] || "—") + " → " + (root.stateMap["audio-out-params"]?.format || "—")
                    }
                }
            }
        }
        FrostDialog {
            id:jump;title:qsTr("跳转到时间");anchors.centerIn:parent;modal:true
            standardButtons:Dialog.Ok|Dialog.Cancel
            onOpened:{when.text=root.position.toFixed(3);when.forceActiveFocus();when.selectAll()}
            onAccepted:{video.seek(Number(when.text),false);surface.forceActiveFocus()}
            TextField{id:when;placeholderText:qsTr("秒，例如 398.000");validator:DoubleValidator{bottom:0;locale:"C";notation:DoubleValidator.StandardNotation}
                onAccepted:if(acceptableInput)jump.accept()
            }
        }
        FrostFileDialog {
            id: clipDialog
            objectName: "videoExportClipDialog"
            parentWindow: surface.Window.window
            property string sourceAtOpen
            property real first
            property real last
            property bool precise: false
            property bool compact: false
            function choose(exact: bool, smallMp4: bool): void {
                compact = smallMp4
                precise = exact
                sourceAtOpen = video.source
                first = root.a
                last = root.b
                selectedFile = video.suggestedClipFile(exact, compact)
                present()
            }
            title: precise ? qsTr("精确裁剪（包含 A、B 两帧）") : qsTr("无损导出 A–B（MP4 隐藏起点前画面，MKV 从前一关键帧开始）")
            fileMode: FileDialog.SaveFile
            nameFilters: precise ? (compact ? ["MP4 (*.mp4)"] : ["Matroska (*.mkv)"]) : /\.(mp4|mov|m4v)$/i.test(video.source)
                         ? ["MP4 (*.mp4)", "Matroska (*.mkv)"] : ["Matroska (*.mkv)", "MP4 (*.mp4)"]
            defaultSuffix: precise ? (compact ? "mp4" : "mkv") : (selectedNameFilter.extensions[0] || "mkv")
            onAccepted: {
                if (sourceAtOpen !== video.source) { root.showNotice(qsTr("视频已切换，请重新选择片段")); return }
                video.exportClip(selectedFile, first, last, precise)
            }
        }
        FrostFileDialog {
            parentWindow: surface.Window.window
            id: subDialog
            nameFilters: ["Subtitles (*.srt *.ass *.ssa *.vtt)"]
            onAccepted: video.addSubtitle(selectedFile)
        }
        FrostFolderDialog {
            parentWindow: surface.Window.window
            id: folder
            onAccepted: prefs.directory = selectedFolder
        }
    }
}
