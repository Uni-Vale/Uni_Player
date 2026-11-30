import QtQuick
import "."

// A compact, low-contrast label that appears next to a control on hover or
// keyboard focus.  The component itself is an invisible zero-size anchor that
// stays inside its control; the visible plate is re-parented onto the window's
// top hint layer (Theme.hintLayer), so it is never clipped by an ancestor and
// never covered by a sibling panel.
Item {
    id: root
    property string text: ""
    property bool shown: false
    property bool below: false
    // "center" | "left" | "right" - lets buttons at the window edge keep the
    // plate inside the window.
    property string alignment: "center"

    width: 0
    height: 0
    enabled: false

    property bool dismissed: false
    property int serial: 0
    readonly property bool active: shown && !dismissed && text.length > 0 && !Theme.covered(host)
                                   && serial === Theme.hintSerial
    readonly property Item host: parent

    function place() {
        var layer = plate.parent;
        if (!host || !layer)
            return;
        var tl = host.mapToItem(layer, 0, 0);
        var w = host.width, h = host.height;
        var px = alignment === "right" ? tl.x + w - plate.width
               : (alignment === "left" ? tl.x : tl.x + (w - plate.width) / 2);
        var py = below ? tl.y + h + 6 : tl.y - plate.height - 6;
        // keep inside the window
        px = Math.max(4, Math.min(layer.width - plate.width - 4, px));
        if (py < 4)
            py = tl.y + h + 6;
        else if (py + plate.height > layer.height - 4)
            py = tl.y - plate.height - 6;
        plate.x = px;
        plate.y = py;
    }

    onActiveChanged: if (active) place()
    onTextChanged: if (active) place()
    onShownChanged: {
        if (shown) {
            dismissed = false;
            serial = ++Theme.hintSerial;
            safety.restart();
        } else {
            dismissed = false;
            safety.stop();
        }
    }
    Connections {
        target: Theme
        function onHintEpochChanged() { root.dismissed = true; }
    }
    // Safety net: a plate whose hover state went stale never stays forever.
    Timer { id: safety; interval: 7000; onTriggered: root.dismissed = true }
    // Follow the control while it moves (scrolling, collapsing sections).
    Timer { interval: 60; repeat: true; running: root.active; onTriggered: root.place() }

    Rectangle {
        id: plate
        parent: Theme.hintLayer ? Theme.hintLayer : root
        z: 1000
        width: Math.min(260, label.implicitWidth + 18)
        height: 24
        radius: 7
        color: "#F20A0F17"
        border.width: 1
        border.color: "#33FFFFFF"
        enabled: false
        opacity: root.active ? 1 : 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: Theme.animations ? 110 : 0; easing.type: Easing.OutCubic } }

        Text {
            id: label
            anchors.centerIn: parent
            width: parent.width - 12
            text: root.text
            color: Theme.textSecondary
            font.family: Theme.fontFamily
            font.pixelSize: 9
            font.letterSpacing: 0.2
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            maximumLineCount: 1
        }
    }
}
