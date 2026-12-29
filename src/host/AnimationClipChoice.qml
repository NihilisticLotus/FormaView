import QtQuick
import QtQuick.Controls.Basic

Choice {
    id: control
    required property var session
    model: session.clips
    textRole: "name"
    currentIndex: session.clipIndex
    // ComboBox initialization/model replacement may reset the index after the
    // session notification. Reapply its binding once that reset has completed.
    function syncIndex() { currentIndex = Qt.binding(() => session.clipIndex) }
    onModelChanged: Qt.callLater(syncIndex)
    Component.onCompleted: syncIndex()
    enabled: count > 0
    // Blender often exports every stack as "Armature|Rig|Action". In the
    // compact timeline, eliding on the right would make every entry identical.
    readonly property string sharedPrefix: {
        if (model.length < 2) return ""
        const first = model[0].name
        const prefix = first.slice(0, first.lastIndexOf("|") + 1)
        return prefix && model.every(clip => !clip.sourcePath && clip.name.startsWith(prefix)
                                     && clip.name.length > prefix.length) ? prefix : ""
    }
    labels: model.map(clip => clip.sourcePath ? clip.name + " · " + clip.sourcePath.split("/").pop()
                                               : clip.name.slice(sharedPrefix.length))
    notes: model.map(clip => clip.sourcePath || (sharedPrefix ? clip.name : ""))
    displayText: labels[currentIndex] || Theme.t("无动画片段", "No animation clips", "無動畫片段")
    Accessible.name: Theme.t("动画片段", "Animation clip", "動畫片段")
    ToolTip.visible: hovered && count > 0
    ToolTip.text: !sharedPrefix && noteAt(currentIndex) ? currentText + "\n" + noteAt(currentIndex) : currentText
    onActivated: index => {
        if (session.playing) session.togglePlay()
        session.setClipIndex(index)
    }
}
