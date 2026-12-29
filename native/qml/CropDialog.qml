import QtQuick
import QtQuick.Layouts
import UniKit
import "."

// Crop frame for a picked cover picture.  The crop is only applied to the
// in-memory copy on the backend; the picture file itself is never touched.
FocusScope {
    id: root
    readonly property bool isOverlay: true
    visible: false
    z: 410

    property string source: ""
    property bool square: true
    // crop rectangle in *displayed image* pixels
    property real cx: 0
    property real cy: 0
    property real cw: 0
    property real ch: 0
    readonly property real dispW: img.width
    readonly property real dispH: img.height
    readonly property bool ready: img.status === Image.Ready && dispW > 0 && dispH > 0

    // crop = [x, y, w, h] as fractions of the image, [] = whole picture
    signal accepted(string path, var crop)

    function show(path) {
        source = path;
        square = true;
        img.source = (path.indexOf("file:") === 0) ? path
                   : (path.charAt(0) === "/" ? "file://" + path : "file:///" + path.replace(/\\/g, "/"));
        visible = true;
        forceActiveFocus();
    }
    function close() { visible = false; img.source = ""; }

    function resetFrame() {
        if (!ready) return;
        if (square) {
            var s = Math.min(dispW, dispH);
            cw = s; ch = s; cx = (dispW - s) / 2; cy = (dispH - s) / 2;
        } else {
            cx = 0; cy = 0; cw = dispW; ch = dispH;
        }
    }
    function setSquare(on) {
        square = on;
        if (!ready) return;
        if (on) {
            var s = Math.min(cw, ch);
            var mx = cx + cw / 2, my = cy + ch / 2;
            cw = s; ch = s;
            cx = Math.max(0, Math.min(dispW - s, mx - s / 2));
            cy = Math.max(0, Math.min(dispH - s, my - s / 2));
        }
    }
    function confirm() {
        if (!ready) return;
        var whole = cx < 1 && cy < 1 && cw > dispW - 2 && ch > dispH - 2;
        accepted(source, whole ? [] : [cx / dispW, cy / dispH, cw / dispW, ch / dispH]);
        close();
    }
    // Move one corner (0 tl, 1 tr, 2 bl, 3 br) to the pointer, opposite corner fixed.
    function dragCorner(corner, px, py) {
        var ox = (corner === 0 || corner === 2) ? cx + cw : cx;
        var oy = (corner === 0 || corner === 1) ? cy + ch : cy;
        var dirX = (corner === 0 || corner === 2) ? -1 : 1;
        var dirY = (corner === 0 || corner === 1) ? -1 : 1;
        var maxW = dirX < 0 ? ox : dispW - ox;
        var maxH = dirY < 0 ? oy : dispH - oy;
        var w = Math.max(24, Math.min(maxW, Math.abs(px - ox)));
        var h = Math.max(24, Math.min(maxH, Math.abs(py - oy)));
        if (square) {
            var s = Math.min(Math.max(w, h), Math.min(maxW, maxH));
            w = s; h = s;
        }
        cw = w; ch = h;
        cx = dirX < 0 ? ox - w : ox;
        cy = dirY < 0 ? oy - h : oy;
    }

    onReadyChanged: if (ready) resetFrame()
    onDispWChanged: if (ready) resetFrame()

    Keys.onEscapePressed: root.close()
    Keys.onTabPressed: function (e) { e.accepted = true; }
    Keys.onBacktabPressed: function (e) { e.accepted = true; }
    Keys.onReturnPressed: root.confirm()

    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusWindow
        color: "#CC050810"
        MouseArea { anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.AllButtons; onClicked: root.close() }
    }

    Rectangle {
        id: panel
        anchors.centerIn: parent
        width: Math.min(parent.width - 48, 760)
        height: Math.min(parent.height - 48, 600)
        radius: Theme.radiusLarge
        color: "#F2101722"
        border.width: 1
        border.color: "#33FFFFFF"
        MouseArea { anchors.fill: parent }

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 18
            spacing: 12

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Text {
                    Layout.fillWidth: true
                    text: Tr.s("Область обложки")
                    color: Theme.textPrimary
                    font.family: Theme.fontFamily
                    font.pixelSize: 13
                }
                Repeater {
                    model: [{ label: Tr.s("Квадрат"), sq: true }, { label: Tr.s("Свободно"), sq: false }]
                    delegate: Rectangle {
                        required property var modelData
                        readonly property bool on: root.square === modelData.sq
                        Layout.preferredWidth: lbl.implicitWidth + 28
                        Layout.preferredHeight: 32
                        radius: 10
                        color: on ? "#33FFB45E" : (am.containsMouse ? "#22FFFFFF" : "#14FFFFFF")
                        border.width: 1
                        border.color: on ? "#80FFB45E" : "#22FFFFFF"
                        Text {
                            id: lbl
                            anchors.centerIn: parent
                            text: modelData.label
                            color: Theme.textPrimary
                            font.family: Theme.fontFamily
                            font.pixelSize: 12
                        }
                        MouseArea {
                            id: am
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: root.setSquare(modelData.sq)
                        }
                    }
                }
            }

            // Stage: the picture is fitted into this item.
            Item {
                id: stage
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: false

                Image {
                    id: img
                    anchors.centerIn: parent
                    asynchronous: true
                    cache: false
                    fillMode: Image.Stretch
                    sourceSize.width: 1800
                    sourceSize.height: 1800
                    readonly property real fit: implicitWidth > 0 && implicitHeight > 0
                        ? Math.min(stage.width / implicitWidth, stage.height / implicitHeight) : 0
                    width: implicitWidth * fit
                    height: implicitHeight * fit
                }

                // dimmed outside of the crop
                Item {
                    x: img.x; y: img.y; width: img.width; height: img.height
                    visible: root.ready
                    Rectangle { color: "#99000000"; x: 0; y: 0; width: parent.width; height: root.cy }
                    Rectangle { color: "#99000000"; x: 0; y: root.cy + root.ch; width: parent.width; height: parent.height - root.cy - root.ch }
                    Rectangle { color: "#99000000"; x: 0; y: root.cy; width: root.cx; height: root.ch }
                    Rectangle { color: "#99000000"; x: root.cx + root.cw; y: root.cy; width: parent.width - root.cx - root.cw; height: root.ch }

                    Rectangle {
                        id: frame
                        x: root.cx; y: root.cy; width: root.cw; height: root.ch
                        color: "transparent"
                        border.width: 2
                        border.color: Theme.accent
                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.SizeAllCursor
                            property real ox: 0
                            property real oy: 0
                            onPressed: function (m) { ox = m.x; oy = m.y; }
                            onPositionChanged: function (m) {
                                if (!pressed) return;
                                root.cx = Math.max(0, Math.min(root.dispW - root.cw, root.cx + m.x - ox));
                                root.cy = Math.max(0, Math.min(root.dispH - root.ch, root.cy + m.y - oy));
                            }
                        }
                    }
                    Repeater {
                        model: 4
                        delegate: Rectangle {
                            required property int index
                            width: 16; height: 16; radius: 8
                            color: Theme.accent
                            border.width: 2
                            border.color: "#1A1208"
                            x: (index % 2 === 0 ? root.cx : root.cx + root.cw) - 8
                            y: (index < 2 ? root.cy : root.cy + root.ch) - 8
                            MouseArea {
                                anchors.fill: parent
                                anchors.margins: -6
                                cursorShape: (index === 0 || index === 3) ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor
                                onPositionChanged: function (m) {
                                    if (!pressed) return;
                                    var p = mapToItem(frame.parent, m.x, m.y);
                                    root.dragCorner(index, p.x, p.y);
                                }
                            }
                        }
                    }
                }

                Text {
                    anchors.centerIn: parent
                    visible: img.status === Image.Error
                    text: Tr.s("Не удалось прочитать изображение")
                    color: "#FFB4A8"
                    font.family: Theme.fontFamily
                    font.pixelSize: 13
                }
            }

            Text {
                Layout.fillWidth: true
                text: Tr.s("Перетащите рамку или её углы. Исходный файл изображения не изменяется.")
                color: Theme.textMuted
                font.family: Theme.fontFamily
                font.pixelSize: 11
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                Item { Layout.fillWidth: true }
                Rectangle {
                    Layout.preferredWidth: 96
                    Layout.preferredHeight: 38
                    radius: 12
                    color: cm.containsMouse ? "#22FFFFFF" : "#14FFFFFF"
                    Text { anchors.centerIn: parent; text: Tr.s("Отмена"); color: Theme.textPrimary
                           font.family: Theme.fontFamily; font.pixelSize: 13 }
                    MouseArea { id: cm; anchors.fill: parent; hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor; onClicked: root.close() }
                }
                Rectangle {
                    Layout.preferredWidth: 140
                    Layout.preferredHeight: 38
                    radius: 12
                    opacity: root.ready ? 1 : 0.4
                    color: om.containsMouse && root.ready ? Theme.accentSoft : Theme.accent
                    Text { anchors.centerIn: parent; text: Tr.s("Применить"); color: "#1A1208"
                           font.family: Theme.fontFamily; font.pixelSize: 13; font.weight: Font.DemiBold }
                    MouseArea { id: om; anchors.fill: parent; hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor; onClicked: root.confirm() }
                }
            }
        }
    }
}
