import QtQuick
import UniKit
import "." 

Item {
    id: root
    property string icon: "play"
    property bool primary: false
    property string toolTip: ""
    property bool hintBelow: false
    property string hintAlign: "center"
    property color accentColor: Theme.accent
    property color textColor: primary ? "#17120A" : Theme.textPrimary
    signal clicked()

    implicitWidth: primary ? 62 : 42
    implicitHeight: primary ? 62 : 42
    opacity: enabled ? 1.0 : 0.35
    activeFocusOnTab: true

    Rectangle {
        id: bg
        anchors.fill: parent
        radius: width / 2
        color: root.primary
               ? (mouse.containsMouse ? Theme.accentSoft : root.accentColor)
               : (mouse.containsMouse ? "#1FFFFFFF" : "#12FFFFFF")
        border.width: root.primary ? 0 : 1
        border.color: Theme.border
        scale: mouse.pressed && root.enabled ? 0.93 : (mouse.containsMouse && root.enabled ? 1.07 : 1.0)
        Behavior on color { ColorAnimation { duration: Theme.animations ? 140 : 0 } }
        Behavior on scale { NumberAnimation { duration: Theme.animations ? 150 : 0; easing.type: Easing.OutBack; easing.overshoot: 1.4 } }
    }

    IconGlyph {
        id: glyph
        anchors.centerIn: parent
        animated: false
        width: root.primary ? 26 : 19
        height: width
        name: root.icon
        color: root.textColor
        lineWidth: root.primary ? 2.2 : 1.9
        iconScale: mouse.pressed && root.enabled ? 0.88 : (mouse.containsMouse && root.enabled ? 1.12 : 1.0)
        Behavior on iconScale { NumberAnimation { duration: Theme.animations ? 150 : 0; easing.type: Easing.OutBack; easing.overshoot: 1.6 } }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        enabled: root.enabled
        onClicked: root.clicked()
    }

    HintPlate {
        text: root.toolTip
        shown: (mouse.containsMouse || root.activeFocus) && root.enabled
        below: root.hintBelow
        alignment: root.hintAlign
    }
}
