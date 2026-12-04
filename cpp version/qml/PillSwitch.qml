import QtQuick
import "." 

Item {
    id: root
    property bool checked: false
    property string toolTip: ""
    property bool hintBelow: true
    property color accentColor: Theme.accent
    signal toggled()

    implicitWidth: 40
    implicitHeight: 22

    Rectangle {
        anchors.fill: parent
        radius: height / 2
        color: root.checked ? "#40FFB45E" : "#1FFFFFFF"
        border.width: 1
        border.color: root.checked ? "#80FFB45E" : "#30FFFFFF"
        Behavior on color { ColorAnimation { duration: Theme.animations ? 120 : 0 } }
    }

    Rectangle {
        width: 16
        height: 16
        radius: 8
        anchors.verticalCenter: parent.verticalCenter
        x: root.checked ? parent.width - width - 3 : 3
        color: root.checked ? root.accentColor : Theme.textMuted
        Behavior on x { NumberAnimation { duration: Theme.animations ? 140 : 0; easing.type: Easing.OutCubic } }
        Behavior on color { ColorAnimation { duration: Theme.animations ? 120 : 0 } }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: root.toggled()
    }

    HintPlate {
        text: root.toolTip
        shown: mouse.containsMouse
        below: root.hintBelow
        alignment: "right"
    }
}
