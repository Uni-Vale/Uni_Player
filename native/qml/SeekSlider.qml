import QtQuick
import UniKit
import QtQuick.Controls
import "." 

Item {
    id: root
    property real position: 0.0
    property real duration: 0.0
    property bool dragging: false
    property real dragValue: 0.0

    implicitHeight: 52
    opacity: enabled ? 1.0 : 0.4

    onPositionChanged: {
        // The Slider's value binding is broken by user interaction; keep the
        // progress in sync explicitly while the user is not dragging.
        if (!root.dragging && !slider.pressed)
            slider.value = root.position;
    }

    function fmt(seconds) {
        if (!isFinite(seconds) || seconds < 0) seconds = 0;
        var total = Math.floor(seconds + 0.5);
        var h = Math.floor(total / 3600);
        var m = Math.floor((total % 3600) / 60);
        var s = total % 60;
        var mm = (h > 0 && m < 10 ? "0" : "") + m;
        var ss = (s < 10 ? "0" : "") + s;
        return h > 0 ? h + ":" + mm + ":" + ss : m + ":" + ss;
    }

    Text {
        id: currentText
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        text: fmt(root.dragging ? root.dragValue : root.position)
        color: Theme.textPrimary
        font.family: Theme.monoFamily
        font.pixelSize: 11
    }

    Text {
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        text: fmt(root.duration)
        color: Theme.textMuted
        font.family: Theme.monoFamily
        font.pixelSize: 11
    }

    Slider {
        id: slider
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: currentText.top
        anchors.bottomMargin: 2
        from: 0
        to: root.duration > 0 ? root.duration : 1
        enabled: root.enabled && root.duration > 0
        padding: 0
        value: root.position

        onMoved: {
            root.dragging = true;
            root.dragValue = value;
        }
        onPressedChanged: {
            if (pressed) {
                root.dragging = true;
                root.dragValue = value;
            } else if (root.dragging) {
                root.dragging = false;
                bridge.seekTo(value);
            }
        }

        background: Rectangle {
            x: 0
            y: slider.topPadding + slider.availableHeight / 2 - height / 2
            width: slider.availableWidth
            height: slider.pressed ? 5 : 4
            radius: 3
            color: Theme.track
            Behavior on height { NumberAnimation { duration: Theme.animations ? 90 : 0 } }

            Rectangle {
                width: Math.max(0, Math.min(parent.width, slider.visualPosition * parent.width))
                height: parent.height
                radius: 3
                color: Theme.accent
            }
        }

        handle: Rectangle {
            x: slider.leftPadding + slider.visualPosition * (slider.availableWidth - width)
            y: slider.topPadding + slider.availableHeight / 2 - height / 2
            width: slider.pressed ? 17 : 13
            height: width
            radius: width / 2
            color: Theme.accentSoft
            border.width: 2
            border.color: "#CCFFB45E"
            opacity: slider.enabled ? 1 : 0
            Behavior on width { NumberAnimation { duration: Theme.animations ? 90 : 0 } }
        }
    }
}
