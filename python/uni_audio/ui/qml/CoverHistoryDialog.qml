import QtQuick
import QtQuick.Layouts
import UniKit
import "."

// Pictures applied as covers on this PC (those whose source file still exists).
FocusScope {
    id: root
    readonly property bool isOverlay: true
    visible: false
    z: 410

    property var items: []
    property bool canReset: false        // the current track has an original to return to
    property bool shown: false

    signal picked(string path, var crop)
    signal resetRequested()

    function show(values, resettable) {
        items = values || [];
        canReset = resettable;
        hideTimer.stop();
        visible = true;
        shown = true;
        forceActiveFocus();
    }
    function close() { shown = false; hideTimer.restart(); }
    Timer { id: hideTimer; interval: 150; onTriggered: root.visible = false }

    Keys.onEscapePressed: root.close()
    Keys.onTabPressed: function (e) { e.accepted = true; }
    Keys.onBacktabPressed: function (e) { e.accepted = true; }

    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusWindow
        color: "#CC050810"
        opacity: root.shown ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: Theme.animations ? 120 : 0 } }
        MouseArea { anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.AllButtons; onClicked: root.close() }
    }

    Rectangle {
        id: card
        readonly property int tile: 108
        readonly property int columns: Math.max(2, Math.min(5, Math.floor((root.width - 84) / (tile + 10))))
        readonly property int count: root.items.length + (root.canReset ? 1 : 0)
        anchors.centerIn: parent
        width: columns * (tile + 10) + 26
        height: col.implicitHeight + 36
        radius: Theme.radiusLarge
        color: "#F2101722"
        border.width: 1
        border.color: "#33FFFFFF"
        opacity: root.shown ? 1 : 0
        scale: root.shown ? 1 : 0.96
        Behavior on opacity { NumberAnimation { duration: Theme.animations ? 120 : 0 } }
        Behavior on scale { NumberAnimation { duration: Theme.animations ? 140 : 0; easing.type: Easing.OutCubic } }
        MouseArea { anchors.fill: parent }

        ColumnLayout {
            id: col
            anchors.fill: parent
            anchors.margins: 18
            spacing: 12

            Text {
                Layout.fillWidth: true
                text: Tr.s("Ранее применённые обложки")
                color: Theme.textPrimary
                font.family: Theme.fontFamily
                font.pixelSize: 13
            }
            Text {
                Layout.fillWidth: true
                visible: card.count === 0
                wrapMode: Text.WordWrap
                text: Tr.s("Пока пусто: здесь появятся картинки, которые вы применяли")
                color: Theme.textMuted
                font.family: Theme.fontFamily
                font.pixelSize: 11
            }

            Flickable {
                id: scroll
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(grid.implicitHeight, root.height - 150)
                visible: card.count > 0
                contentHeight: grid.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds

                Grid {
                    id: grid
                    columns: card.columns
                    spacing: 10

                    Rectangle {
                        visible: root.canReset
                        width: card.tile
                        height: card.tile
                        radius: 10
                        color: resetMouse.containsMouse ? "#22FFFFFF" : "#10FFFFFF"
                        border.width: 1
                        border.color: resetMouse.containsMouse ? Theme.accent : "#28FFFFFF"
                        Column {
                            anchors.centerIn: parent
                            spacing: 8
                            IconGlyph {
                                anchors.horizontalCenter: parent.horizontalCenter
                                width: 22
                                height: 22
                                name: "repeat"
                                color: Theme.textSecondary
                                lineWidth: 1.6
                                hovered: resetMouse.containsMouse
                            }
                            Text {
                                anchors.horizontalCenter: parent.horizontalCenter
                                text: Tr.s("Исходная")
                                color: Theme.textSecondary
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                            }
                        }
                        MouseArea {
                            id: resetMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: { root.close(); root.resetRequested(); }
                        }
                    }

                    Repeater {
                        model: root.items
                        delegate: Item {
                            id: entry
                            required property var modelData
                            readonly property var crop: modelData.crop && modelData.crop.length === 4 ? modelData.crop : null
                            width: card.tile
                            height: card.tile

                            Item {
                                anchors.fill: parent
                                clip: true
                                Image {
                                    // show the same area that was cropped when the picture was applied
                                    width: entry.crop ? card.tile / entry.crop[2] : card.tile
                                    height: entry.crop ? card.tile / entry.crop[3] : card.tile
                                    x: entry.crop ? -entry.crop[0] * width : 0
                                    y: entry.crop ? -entry.crop[1] * height : 0
                                    source: entry.modelData.url
                                    sourceSize.width: Math.min(1600, Math.round(width * 2))
                                    fillMode: entry.crop ? Image.Stretch : Image.PreserveAspectCrop
                                    asynchronous: true
                                }
                            }
                            Rectangle {
                                anchors.fill: parent
                                color: "transparent"
                                border.width: entryMouse.containsMouse ? 2 : 1
                                border.color: entryMouse.containsMouse ? Theme.accent : "#32FFFFFF"
                            }
                            MouseArea {
                                id: entryMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: { root.close(); root.picked(entry.modelData.path, entry.modelData.crop || []); }
                            }
                            HintPlate {
                                text: entry.modelData.name
                                shown: entryMouse.containsMouse
                                below: false
                                alignment: "left"
                            }
                        }
                    }
                }
            }
        }
    }
}
