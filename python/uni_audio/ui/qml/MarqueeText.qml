import QtQuick
import UniKit
import "."

// One-line text that scrolls (back and forth) only when it does not fit.
// A fitting text is drawn still, so short titles never move.
Item {
    id: root
    property alias text: label.text
    property alias color: label.color
    property alias font: label.font
    property int pauseMs: 1400
    property real speed: 38          // pixels per second
    readonly property real overflow: Math.max(0, label.implicitWidth - width)
    readonly property bool scrolling: overflow > 0.5 && width > 0 && Theme.animations

    implicitHeight: label.implicitHeight
    clip: true

    Text {
        id: label
        x: 0
        width: root.scrolling ? implicitWidth : root.width
        elide: root.scrolling ? Text.ElideNone : Text.ElideRight
        wrapMode: Text.NoWrap
    }

    SequentialAnimation {
        id: anim
        running: root.scrolling && root.visible
        loops: Animation.Infinite
        onRunningChanged: if (!running) label.x = 0
        PauseAnimation { duration: root.pauseMs }
        NumberAnimation {
            target: label
            property: "x"
            from: 0
            to: -root.overflow
            duration: Math.max(600, root.overflow / root.speed * 1000)
            easing.type: Easing.InOutSine
        }
        PauseAnimation { duration: root.pauseMs }
        NumberAnimation {
            target: label
            property: "x"
            to: 0
            duration: Math.max(600, root.overflow / root.speed * 1000)
            easing.type: Easing.InOutSine
        }
    }
}
