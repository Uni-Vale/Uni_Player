import QtQuick
import "." 

Item {
    id: root
    property string icon: "folder"
    property string toolTip: ""
    property bool active: false
    property int repeatMode: 0
    property bool shuffleOn: false
    property bool hintBelow: false
    property string hintAlign: "center"
    property color accentColor: Theme.accent
    signal clicked()

    implicitWidth: 34
    implicitHeight: 34
    opacity: enabled ? 1.0 : 0.35
    activeFocusOnTab: true

    readonly property bool hot: mouse.containsMouse && root.enabled
    readonly property bool down: mouse.pressed && root.enabled

    Rectangle {
        anchors.fill: parent
        radius: 10
        color: root.active
               ? (root.hot ? "#3CFFB45E" : "#2BFFB45E")
               : (root.hot ? "#1FFFFFFF" : "#00FFFFFF")
        border.width: root.active ? 1 : 0
        border.color: "#50FFB45E"
        // The plate grows slightly on hover and dips on press.
        scale: root.down ? 0.94 : (root.hot ? 1.06 : 1.0)
        Behavior on color { ColorAnimation { duration: Theme.animations ? 140 : 0 } }
        Behavior on scale { NumberAnimation { duration: Theme.animations ? 140 : 0; easing.type: Easing.OutCubic } }
    }

    IconGlyph {
        id: glyph
        anchors.centerIn: parent
        hovered: root.hot
        width: 18
        height: 18
        name: root.icon
        repeatMode: root.repeatMode
        shuffleOn: root.shuffleOn
        color: root.active ? root.accentColor : (root.hot ? Theme.textPrimary : Theme.textSecondary)
        lineWidth: 1.8
        // iconScale redraws the glyph (stays crisp) instead of stretching a bitmap.
        iconScale: root.down ? 0.86 : (root.hot ? 1.14 : 1.0)
        Behavior on color { ColorAnimation { duration: Theme.animations ? 140 : 0 } }
        Behavior on iconScale { NumberAnimation { duration: Theme.animations ? 150 : 0; easing.type: Easing.OutBack; easing.overshoot: 1.6 } }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        enabled: root.enabled
        onClicked: {
            if (root.icon !== "shuffle") glyph.restartPulse(true);
            root.clicked();
        }
    }

    HintPlate {
        text: root.toolTip
        shown: (mouse.containsMouse || root.activeFocus) && root.enabled
        below: root.hintBelow
        alignment: root.hintAlign
    }
}
