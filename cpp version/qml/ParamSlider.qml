import QtQuick
import QtQuick.Controls
import "." 

Item {
    id: root
    property string label: ""
    property real from: 0.0
    property real to: 1.0
    property real stepSize: 0.01
    property real backendValue: 0.5
    property int decimals: 0
    property real displayScale: 1.0
    property string suffix: ""
    property string toolTip: ""
    property bool compact: false
    property color accentColor: Theme.accent
    readonly property bool dragging: slider.pressed
    signal committed(real value)
    signal moved(real value)

    implicitHeight: compact ? 38 : 50
    opacity: enabled ? 1.0 : 0.38

    function syncFromBackend() {
        if (!slider.pressed && Math.abs(slider.value - root.backendValue) > 0.0001)
            slider.value = root.backendValue;
    }

    onBackendValueChanged: syncFromBackend()
    Component.onCompleted: slider.value = backendValue

    Text {
        id: labelText
        anchors.left: parent.left
        anchors.top: parent.top
        text: root.label
        color: Theme.textSecondary
        font.family: Theme.fontFamily
        font.pixelSize: root.compact ? 11 : 12
        font.letterSpacing: 0.3
    }

    MouseArea {
        id: labelHover
        anchors.fill: labelText
        hoverEnabled: true
    }

    HintPlate {
        text: root.toolTip
        shown: (labelHover.containsMouse || slider.activeFocus) && root.enabled
        below: true
        alignment: "left"
    }

    Text {
        anchors.right: parent.right
        anchors.top: parent.top
        text: (slider.value * root.displayScale).toFixed(root.decimals) + root.suffix
        color: Theme.textPrimary
        font.family: Theme.monoFamily
        font.pixelSize: root.compact ? 10 : 11
    }

    Slider {
        id: slider
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: labelText.bottom
        // Without the bottom anchor the Control has zero height: it paints the
        // groove/handle but its mouse input area is empty.  Keep this anchor so
        // the entire remaining row is draggable.
        anchors.bottom: parent.bottom
        anchors.topMargin: root.compact ? 4 : 7
        from: root.from
        to: root.to
        stepSize: root.stepSize
        enabled: root.enabled
        padding: 0

        onMoved: {
            root.moved(value);
        }
        onPressedChanged: {
            if (!pressed) root.committed(value);
        }

        background: Rectangle {
            x: 0
            y: slider.topPadding + slider.availableHeight / 2 - height / 2
            width: slider.availableWidth
            height: 4
            radius: 2
            color: Theme.track

            Rectangle {
                width: Math.max(0, Math.min(parent.width, slider.visualPosition * parent.width))
                height: parent.height
                radius: 2
                color: root.accentColor
            }
        }

        handle: Rectangle {
            x: slider.leftPadding + slider.visualPosition * (slider.availableWidth - width)
            y: slider.topPadding + slider.availableHeight / 2 - height / 2
            width: slider.pressed ? 15 : 13
            height: width
            radius: width / 2
            color: root.accentColor
            border.width: 2
            border.color: "#33FFFFFF"
            Behavior on width { NumberAnimation { duration: Theme.animations ? 80 : 0 } }
        }
    }
}
