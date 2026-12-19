import QtQuick
import QtQuick.Controls

Label {
    property bool warning: false
    width: Math.min(implicitWidth, Math.max(0, (parent ? parent.width : 0) - 20))
    leftPadding: 7; rightPadding: 7; topPadding: 4; bottomPadding: 4
    textFormat: Text.PlainText
    wrapMode: Text.WrapAnywhere
    font.pixelSize: Theme.compactText
    // These labels sit directly on arbitrary image content in either application theme.
    color: warning ? "#ffc0b8" : "#f5f7fa"
    background: Rectangle { color: "#dc20242a"; radius: Theme.radius }
}
